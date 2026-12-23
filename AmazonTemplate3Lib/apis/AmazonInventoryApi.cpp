// GCC 13 ICE workaround: coroutines with non-trivially-destructible locals in
// the frame trigger a bug in build_special_member_call (cp/call.cc:11096).
// Forcing O1 avoids the affected code path in the coroutine lowering pass.
// In addition, every coroutine in this translation unit returns
// QCoro::Task<void> and communicates its result via an output parameter, to
// avoid co_awaiting a Task<T> whose T is non-trivially destructible (another
// form of the same GCC 13 bug).
#pragma GCC optimize("O1")
#include "AmazonInventoryApi.h"
#include "ReadRequestControl.h"
#include "pricing/AmazonDataCache.h"
#include "AmazonMarketplace.h"

#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QUrl>
#include <QUrlQuery>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonValue>
#include <QDateTime>
#include <QFile>
#include <QPair>
#include <QRegularExpression>
#include <QSet>
#include <QTimeZone>
#include <QTimer>
#include <QDebug>

#include <QCoro/QCoroNetworkReply>
#include <QCoro/QCoroTimer>

#include <zlib.h>
#include <functional>

static QByteArray gunzip(const QByteArray &data)
{
    if (data.isEmpty()) return {};
    z_stream zs{};
    if (inflateInit2(&zs, 15 + 32) != Z_OK)
        return {};
    zs.next_in  = reinterpret_cast<Bytef *>(const_cast<char *>(data.data()));
    zs.avail_in = static_cast<uInt>(data.size());
    QByteArray out;
    QByteArray buf(65536, '\0');
    int ret = Z_OK;
    do {
        zs.next_out  = reinterpret_cast<Bytef *>(buf.data());
        zs.avail_out = static_cast<uInt>(buf.size());
        ret = inflate(&zs, Z_NO_FLUSH);
        out.append(buf.data(), buf.size() - static_cast<int>(zs.avail_out));
    } while (ret == Z_OK);
    inflateEnd(&zs);
    return out;
}

// ---------------------------------------------------------------------------
// Regional endpoint
// ---------------------------------------------------------------------------

QString AmazonInventoryApi::endpointForMarketplace(const QString &marketplaceId)
{
    static const QStringList naIds = {
        QStringLiteral("ATVPDKIKX0DER"),  // US
        QStringLiteral("A2EUQ1WTGCTBG2"), // CA
        QStringLiteral("A1AM78C64UM0Y8"), // MX
        QStringLiteral("A2Q3Y263D00KWC"), // BR
    };
    static const QStringList feIds = {
        QStringLiteral("A1VC38T7YXB528"), // JP
        QStringLiteral("A39IBJ37TRP1C6"), // AU
    };
    if (naIds.contains(marketplaceId))
        return QStringLiteral("sellingpartnerapi-na.amazon.com");
    if (feIds.contains(marketplaceId))
        return QStringLiteral("sellingpartnerapi-fe.amazon.com");
    return QStringLiteral("sellingpartnerapi-eu.amazon.com"); // EU default
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

AmazonInventoryApi::AmazonInventoryApi(const QString &lwaClientId,
                                       const QString &lwaClientSecret,
                                       const QString &lwaRefreshToken,
                                       const QString &sellerId,
                                       const QString &marketplaceId,
                                       QObject *parent)
    : QObject(parent)
    , m_lwaClientId(lwaClientId)
    , m_lwaClientSecret(lwaClientSecret)
    , m_lwaRefreshToken(lwaRefreshToken)
    , m_sellerId(sellerId)
    , m_marketplaceId(marketplaceId)
{
}

QNetworkAccessManager *AmazonInventoryApi::_nam()
{
    if (!m_nam) {
        m_nam = new QNetworkAccessManager(this);
        m_nam->setTransferTimeout(30'000); // 30 s — aborts silently-hanging requests
    }
    return m_nam;
}

// ---------------------------------------------------------------------------
// LWA access token (single-region EU variant)
// ---------------------------------------------------------------------------

QCoro::Task<void> AmazonInventoryApi::_getAccessToken(QString *out) {
    if (readCancelled())
        co_return;
    if (!m_accessToken.isEmpty() && m_accessTokenExpiry.isValid() &&
        QDateTime::currentDateTimeUtc() < m_accessTokenExpiry) {
        *out = m_accessToken;
        co_return;
    }

    if (m_lwaRefreshToken.isEmpty()) {
        qDebug() << "AmazonInventoryApi: no refresh token configured - skipping";
        co_return; // *out stays empty
    }

    QUrl url(QStringLiteral("https://api.amazon.com/auth/o2/token"));
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");

    QUrlQuery body;
    body.addQueryItem("grant_type", "refresh_token");
    body.addQueryItem("refresh_token", m_lwaRefreshToken);
    body.addQueryItem("client_id", m_lwaClientId);
    body.addQueryItem("client_secret", m_lwaClientSecret);
    const QByteArray payload = body.toString(QUrl::FullyEncoded).toUtf8();

    QNetworkReply *reply = _nam()->post(req, payload);
    co_await AmazonRead::wait(reply, m_cancelled);
    if (readCancelled() || reply->error() != QNetworkReply::NoError) {
        m_lastError = readCancelled() ? QStringLiteral("Cancelled") : reply->errorString();
        // HTTP error replies (e.g. 429) still go through the bounded retry path.
        const int responseStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (readCancelled() || responseStatus == 0 ||
            reply->error() == QNetworkReply::OperationCanceledError) {
            reply->deleteLater();
            co_return;
        }
    }

    const QByteArray data = reply->readAll();
    reply->deleteLater();

    const QJsonDocument doc = QJsonDocument::fromJson(data);
    const QJsonObject obj = doc.object();
    m_accessToken = obj.value("access_token").toString();
    if (m_accessToken.isEmpty()) {
        const QString errCode = obj.value("error").toString();
        const QString errDesc = obj.value("error_description").toString();
        m_lastError = errDesc.isEmpty() ? errCode : errDesc;
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("LWA token exchange failed");
        qWarning() << "AmazonInventoryApi: LWA token exchange failed:" << m_lastError
                   << "Response:" << QString::fromUtf8(data.left(500));
    } else {
        qDebug() << "AmazonInventoryApi: LWA token obtained, expires_in =" << obj.value("expires_in").toInt();
    }
    const int expiresIn = obj.value("expires_in").toInt(3600);
    const int cacheSecs = qMin(expiresIn - 300, 55 * 60);
    m_accessTokenExpiry = QDateTime::currentDateTimeUtc().addSecs(qMax(cacheSecs, 60));
    *out = m_accessToken;
    co_return;
}

// ---------------------------------------------------------------------------
// FBA inventory
// ---------------------------------------------------------------------------

QCoro::Task<void> AmazonInventoryApi::fetchFbaInventory(QStringList skus, QList<InventorySummary> *out,
                                                        std::function<void(const QString &)> onProgress) {
    auto progress = [&onProgress](const QString &msg) {
        if (onProgress)
            onProgress(msg);
    };

    m_lastError.clear();
    if (readCancelled())
        co_return;
    if (skus.isEmpty())
        co_return;

    QString token;
    co_await _getAccessToken(&token);
    if (token.isEmpty()) {
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("No LWA access token available");
        qWarning() << "AmazonInventoryApi::fetchFbaInventory:" << m_lastError;
        co_return;
    }

    static const int kChunk = 50; // API limit per call
    for (int start = 0; start < skus.size(); start += kChunk) {
        if (readCancelled())
            co_return;
        const QStringList chunk = skus.mid(start, kChunk);

        QUrl url(QStringLiteral("https://%1/fba/inventory/v1/summaries")
                     .arg(endpointForMarketplace(m_marketplaceId)));
        QUrlQuery query;
        query.addQueryItem("details", "true");
        query.addQueryItem("granularityType", "Marketplace");
        query.addQueryItem("granularityId", m_marketplaceId);
        query.addQueryItem("marketplaceIds", m_marketplaceId); // required by the API
        // SP-API list parameters are comma-separated, NOT repeated: with
        // repeated sellerSkus params Amazon silently reads only the first one.
        query.addQueryItem("sellerSkus", chunk.join(QLatin1Char(',')));
        url.setQuery(query);

        for (int attempt = 0; attempt < 5; ++attempt) {
            QNetworkRequest req(url);
            req.setRawHeader("x-amz-access-token", token.toUtf8());
            req.setRawHeader("Accept", "application/json");

            QNetworkReply *reply = _nam()->get(req);
            co_await AmazonRead::wait(reply, m_cancelled);
            if (readCancelled() || reply->error() != QNetworkReply::NoError) {
                m_lastError = readCancelled() ? QStringLiteral("Cancelled") : reply->errorString();
                // HTTP error replies (e.g. 429) still go through the bounded retry path.
                const int responseStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                if (readCancelled() || responseStatus == 0 ||
                    reply->error() == QNetworkReply::OperationCanceledError) {
                    reply->deleteLater();
                    co_return;
                }
            }

            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray data = reply->readAll();
            const auto retryAfter = reply->rawHeader("Retry-After");
            reply->deleteLater();

            if (status == 429) {
                qint64 delayMs = 2000LL << attempt;
                bool secondsValid = false;
                const qint64 seconds = retryAfter.toLongLong(&secondsValid);
                if (secondsValid && seconds > 0)
                    delayMs = qMax(delayMs, qMin<qint64>(seconds, 86400) * 1000);
                qWarning() << "AmazonInventoryApi::fetchFbaInventory: 429 throttled, attempt"
                           << (attempt + 1) << "delay:" << delayMs << "ms";
                if (attempt < 4) {
                    if (m_readProgress)
                        m_readProgress(QStringLiteral("Amazon throttled the request; retry %1/5 in %2 seconds")
                                           .arg(attempt + 2).arg((delayMs + 999) / 1000));
                    co_await AmazonRead::delay(static_cast<int>(delayMs), m_cancelled);
                    if (readCancelled())
                        co_return;
                    continue;
                }
                m_lastError = QStringLiteral("FBA inventory throttled (429)");
                co_return;
            }

            if (status != 200) {
                const QString body = QString::fromUtf8(data.left(800));
                m_lastError = QStringLiteral("HTTP %1 — %2").arg(status).arg(body);
                qWarning() << "AmazonInventoryApi::fetchFbaInventory: HTTP" << status << "Response:" << body;
                co_return;
            }

            m_lastError.clear();
            const QJsonDocument doc = QJsonDocument::fromJson(data);
            const QJsonObject payload = doc.object().value("payload").toObject();
            const QJsonArray summaries = payload.value("inventorySummaries").toArray();
            for (const QJsonValue &v : summaries) {
                const QJsonObject o = v.toObject();
                InventorySummary s;
                s.sku = o.value("sellerSku").toString();
                s.asin = o.value("asin").toString();
                s.productName = o.value("productName").toString().trimmed();
                const QJsonObject det = o.value("inventoryDetails").toObject();
                const QJsonObject res = det.value("reservedQuantity").toObject();
                const int fulfillable = det.value("fulfillableQuantity").toInt();
                const int fcTransfer = res.value("pendingTransshipmentQuantity").toInt();
                const int custOrders = res.value("pendingCustomerOrderQuantity").toInt();
                const int fcProcessing = res.value("fcProcessingQuantity").toInt();
                const int researching =
                    det.value("researchingQuantity").toObject().value("totalResearchingQuantity").toInt();
                // FC-transfer units stay sellable (they're only moving between
                // fulfillment centres), so count them as available.
                s.available = fulfillable + fcTransfer;
                s.inbound = det.value("inboundWorkingQuantity").toInt() +
                            det.value("inboundShippedQuantity").toInt() +
                            det.value("inboundReceivingQuantity").toInt();
                if (fcTransfer > 0 || custOrders > 0 || fcProcessing > 0 || researching > 0)
                    progress(QStringLiteral("    %1: fulfillable %2 + FC transfer %3 = %4 "
                                            "(customer orders %5, FC processing %6, researching %7)")
                                 .arg(s.sku)
                                 .arg(fulfillable)
                                 .arg(fcTransfer)
                                 .arg(s.available)
                                 .arg(custOrders)
                                 .arg(fcProcessing)
                                 .arg(researching));
                out->append(s);
            }
            break; // chunk done
        }
    }
    cacheInventory(*out);
    co_return;
}

// ---------------------------------------------------------------------------
// FBA inventory via Reports API
// ---------------------------------------------------------------------------

QCoro::Task<void> AmazonInventoryApi::fetchFbaInventoryReport(
    QStringList filterSkus,
    QList<InventorySummary> *out,
    std::function<void(const QString &)> onProgress)
{
    auto progress = [&onProgress](const QString &msg) {
        if (onProgress) onProgress(msg);
    };

    // Steps 1+2: create report and poll, with up to 3 attempts total.
    // Amazon occasionally returns FATAL transiently; we retry after 30 s.
    m_lastError.clear();
    if (readCancelled())
        co_return;
    QString token;
    co_await _getAccessToken(&token);
    if (readCancelled())
        co_return;
    if (token.isEmpty()) {
        if (m_lastError.isEmpty()) m_lastError = QStringLiteral("No LWA access token");
        co_return;
    }

    QString reportDocumentId;
    static const int kMaxReportAttempts = 3;
    for (int outerAttempt = 0; outerAttempt < kMaxReportAttempts; ++outerAttempt) {
        if (readCancelled())
            co_return;
        if (outerAttempt > 0) {
            progress(QStringLiteral("  Retrying report creation in 30 s… (attempt %1/%2)")
                .arg(outerAttempt + 1).arg(kMaxReportAttempts));
            co_await AmazonRead::delay(30000, m_cancelled);
            if (readCancelled())
                co_return;
            co_await _getAccessToken(&token);
            if (readCancelled())
                co_return;
        }

        // Step 1: create report
        QUrl createUrl(QStringLiteral("https://%1/reports/2021-06-30/reports").arg(endpointForMarketplace(m_marketplaceId)));
        QNetworkRequest createReq(createUrl);
        createReq.setRawHeader("x-amz-access-token", token.toUtf8());
        createReq.setRawHeader("Accept", "application/json");
        createReq.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

        const QJsonDocument bodyDoc(QJsonObject{
            {QStringLiteral("reportType"),     QStringLiteral("GET_FBA_MYI_UNSUPPRESSED_INVENTORY_DATA")},
            {QStringLiteral("marketplaceIds"), QJsonArray{m_marketplaceId}}
        });
        QNetworkReply *createReply = _nam()->post(createReq, bodyDoc.toJson());
        co_await AmazonRead::wait(createReply, m_cancelled);
        const int createStatus = createReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray createData = createReply->readAll();
        createReply->deleteLater();
        if (readCancelled())
            co_return;

        if (createStatus != 202) {
            m_lastError = QStringLiteral("Report create HTTP %1 — %2")
                .arg(createStatus).arg(QString::fromUtf8(createData.left(500)));
            co_return;
        }

        const QString reportId = QJsonDocument::fromJson(createData).object()
            .value(QStringLiteral("reportId")).toString();
        if (reportId.isEmpty()) {
            m_lastError = QStringLiteral("Report create: no reportId in response");
            co_return;
        }
        progress(QStringLiteral("  Report created (id: %1), polling…").arg(reportId));

        // Step 2: poll until DONE (max ~5 min per attempt)
        bool shouldRetry = false;
        QUrl pollUrl(QStringLiteral("https://%1/reports/2021-06-30/reports/%2")
                     .arg(endpointForMarketplace(m_marketplaceId), reportId));
        for (int attempt = 0; attempt < 30; ++attempt) {
            co_await AmazonRead::delay(10000, m_cancelled);
            if (readCancelled())
                co_return;

            co_await _getAccessToken(&token);
            if (readCancelled())
                co_return;
            QNetworkRequest pollReq(pollUrl);
            pollReq.setRawHeader("x-amz-access-token", token.toUtf8());
            pollReq.setRawHeader("Accept", "application/json");

            QNetworkReply *pollReply = _nam()->get(pollReq);
            co_await AmazonRead::wait(pollReply, m_cancelled);
            const QByteArray pollData = pollReply->readAll();
            pollReply->deleteLater();
            if (readCancelled())
                co_return;

            const QJsonObject reportObj = QJsonDocument::fromJson(pollData).object();
            const QString ps = reportObj.value(QStringLiteral("processingStatus")).toString();

            if (ps == QStringLiteral("DONE")) {
                reportDocumentId = reportObj.value(QStringLiteral("reportDocumentId")).toString();
                break;
            }
            if (ps == QStringLiteral("DONE_NO_DATA")) {
                m_lastError.clear();
                progress(QStringLiteral("  Report DONE_NO_DATA (0 FBA items in this marketplace)"));
                co_return;
            }
            if (ps == QStringLiteral("FATAL") || ps == QStringLiteral("CANCELLED")) {
                progress(QStringLiteral("  Report returned %1").arg(ps));
                // FATAL reports usually carry an error document explaining why
                // (e.g. generation quota exceeded) — fetch and log it.
                const QString errDocId = reportObj.value(QStringLiteral("reportDocumentId")).toString();
                if (!errDocId.isEmpty()) {
                    QUrl errDocUrl(QStringLiteral("https://%1/reports/2021-06-30/documents/%2")
                                   .arg(endpointForMarketplace(m_marketplaceId), errDocId));
                    QNetworkRequest errDocReq(errDocUrl);
                    errDocReq.setRawHeader("x-amz-access-token", token.toUtf8());
                    errDocReq.setRawHeader("Accept", "application/json");
                    QNetworkReply *errDocReply = _nam()->get(errDocReq);
                    co_await qCoro(errDocReply).waitForFinished();
                    const QJsonObject errDocObj = QJsonDocument::fromJson(errDocReply->readAll()).object();
                    errDocReply->deleteLater();
                    const QString errUrl = errDocObj.value(QStringLiteral("url")).toString();
                    if (!errUrl.isEmpty()) {
                        QUrl errDlUrl(errUrl);
                        QNetworkRequest errDlReq(errDlUrl);
                        QNetworkReply *errDlReply = _nam()->get(errDlReq);
                        co_await qCoro(errDlReply).waitForFinished();
                        QByteArray errContent = errDlReply->readAll();
                        errDlReply->deleteLater();
                        if (errDocObj.value(QStringLiteral("compressionAlgorithm")).toString()
                                .compare(QStringLiteral("GZIP"), Qt::CaseInsensitive) == 0)
                            errContent = gunzip(errContent);
                        progress(QStringLiteral("  FATAL details: %1")
                                 .arg(QString::fromUtf8(errContent.left(400))));
                    }
                }
                m_lastError = QStringLiteral("Report ended with status: %1").arg(ps);
                shouldRetry = (ps == QStringLiteral("FATAL")); // CANCELLED is final
                break;
            }
            progress(QStringLiteral("  Report %1, polling… (%2/30)").arg(ps).arg(attempt + 1));
        }

        if (!reportDocumentId.isEmpty()) break; // success
        if (!shouldRetry) co_return;            // CANCELLED or HTTP error — give up
    }

    if (reportDocumentId.isEmpty()) {
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("Report timed out or failed after %1 attempts")
                .arg(kMaxReportAttempts);
        co_return;
    }

    // Step 3: get download URL
    co_await _getAccessToken(&token);
    const QUrl docUrl(QStringLiteral("https://%1/reports/2021-06-30/documents/%2")
                      .arg(endpointForMarketplace(m_marketplaceId), reportDocumentId));
    QNetworkRequest docReq(docUrl);
    docReq.setRawHeader("x-amz-access-token", token.toUtf8());
    docReq.setRawHeader("Accept", "application/json");

    QNetworkReply *docReply = _nam()->get(docReq);
    co_await qCoro(docReply).waitForFinished();
    const QByteArray docMeta = docReply->readAll();
    docReply->deleteLater();

    const QJsonObject docObj = QJsonDocument::fromJson(docMeta).object();
    const QString downloadUrl     = docObj.value(QStringLiteral("url")).toString();
    const QString compressionAlgo = docObj.value(QStringLiteral("compressionAlgorithm")).toString();

    if (downloadUrl.isEmpty()) {
        m_lastError = QStringLiteral("Report document: no download URL");
        co_return;
    }
    progress(QStringLiteral("  Downloading report document…"));

    // Step 4: download (no auth header — URL is pre-signed)
    // Two-statement form avoids GCC 13 coroutine frame "most vexing parse" ICE.
    QUrl dlUrl(downloadUrl);
    QNetworkRequest dlReq(dlUrl);
    QNetworkReply *dlReply = _nam()->get(dlReq);
    co_await qCoro(dlReply).waitForFinished();
    QByteArray content = dlReply->readAll();
    dlReply->deleteLater();

    if (compressionAlgo.compare(QStringLiteral("GZIP"), Qt::CaseInsensitive) == 0)
        content = gunzip(content);

    // Diagnostic dump: keep the raw TSV so missing-SKU issues can be inspected.
    {
        const QString dumpPath = QStringLiteral("/tmp/fba-myi-report-%1.tsv")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")));
        QFile dumpFile(dumpPath);
        if (dumpFile.open(QIODevice::WriteOnly)) {
            dumpFile.write(content);
            dumpFile.close();
            progress(QStringLiteral("  Raw report saved to %1").arg(dumpPath));
        }
    }

    // Step 5: parse TSV
    const QStringList lines = QString::fromUtf8(content).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    if (lines.isEmpty()) {
        m_lastError = QStringLiteral("Report document: empty content");
        co_return;
    }

    const QStringList headers = lines.first().split(QLatin1Char('\t'));
    // Amazon uses "sku" in this report; try both just in case
    int skuCol  = headers.indexOf(QStringLiteral("sku"));
    if (skuCol < 0) skuCol = headers.indexOf(QStringLiteral("seller-sku"));
    const int asinCol = headers.indexOf(QStringLiteral("asin"));
    const int nameCol = headers.indexOf(QStringLiteral("product-name"));
    const int qtyCol  = headers.indexOf(QStringLiteral("afn-fulfillable-quantity"));
    // Full quantity breakdown, for the Inbound column and diagnostics.
    const int warehouseCol   = headers.indexOf(QStringLiteral("afn-warehouse-quantity"));
    const int reservedCol    = headers.indexOf(QStringLiteral("afn-reserved-quantity"));
    const int unsellableCol  = headers.indexOf(QStringLiteral("afn-unsellable-quantity"));
    const int researchingCol = headers.indexOf(QStringLiteral("afn-researching-quantity"));
    const int inbWorkingCol  = headers.indexOf(QStringLiteral("afn-inbound-working-quantity"));
    const int inbShippedCol  = headers.indexOf(QStringLiteral("afn-inbound-shipped-quantity"));
    const int inbReceivingCol = headers.indexOf(QStringLiteral("afn-inbound-receiving-quantity"));

    if (skuCol < 0 || asinCol < 0) {
        m_lastError = QStringLiteral("Report TSV: unexpected column layout (headers: %1)")
            .arg(lines.first().left(200));
        co_return;
    }

    // Case-insensitive filter: the whitelist may come from Temu SKU listings
    // whose casing can differ from the Amazon seller SKU.
    QSet<QString> filterSet;
    for (const QString &s : filterSkus)
        filterSet.insert(s.toLower());
    const int maxCol = qMax(skuCol, qMax(asinCol, qtyCol));

    for (int i = 1; i < lines.size(); ++i) {
        const QStringList cols = lines[i].split(QLatin1Char('\t'));
        if (cols.size() <= maxCol) continue;

        const QString sku = cols[skuCol].trimmed();
        if (!filterSet.isEmpty() && !filterSet.contains(sku.toLower())) continue;

        auto colInt = [&cols](int c) {
            return (c >= 0 && c < cols.size()) ? cols[c].trimmed().toInt() : 0;
        };

        InventorySummary s;
        s.sku       = sku;
        s.asin      = cols[asinCol].trimmed();
        if (nameCol >= 0 && nameCol < cols.size())
            s.productName = cols[nameCol].trimmed();
        s.available = colInt(qtyCol);
        s.inbound   = colInt(inbWorkingCol) + colInt(inbShippedCol) + colInt(inbReceivingCol);

        // Diagnostic: Seller Central's "On-hand" is afn-warehouse-quantity,
        // which includes reserved/unsellable/researching units. When nothing
        // is fulfillable but on-hand stock exists, show where the units are.
        const int warehouse = colInt(warehouseCol);
        if (s.available == 0 && (warehouse > 0 || s.inbound > 0)) {
            progress(QStringLiteral("  ℹ %1: fulfillable 0 — on-hand %2 (reserved %3, "
                                    "unsellable %4, researching %5), inbound %6 "
                                    "(reserved = pending orders / FC transfer / FC processing)")
                     .arg(sku).arg(warehouse)
                     .arg(colInt(reservedCol)).arg(colInt(unsellableCol))
                     .arg(colInt(researchingCol)).arg(s.inbound));
        }
        out->append(s);
    }
    progress(QStringLiteral("  Parsed %1 row(s) from report (%2 total rows)")
             .arg(out->size()).arg(lines.size() - 1));

    // Diagnose whitelist SKUs absent from the report: exact match failed, so
    // scan every row case-insensitively to distinguish "not in report at all"
    // from "present but the SKU string differs".
    QSet<QString> foundSkus;
    for (const auto &s : *out)
        foundSkus.insert(s.sku.toLower());
    for (const QString &wanted : filterSkus) {
        if (foundSkus.contains(wanted.toLower())) continue;
        QString nearMiss;
        for (int i = 1; i < lines.size(); ++i) {
            const QStringList cols = lines[i].split(QLatin1Char('\t'));
            if (cols.size() <= skuCol) continue;
            const QString rowSku = cols[skuCol].trimmed();
            if (rowSku.compare(wanted, Qt::CaseInsensitive) == 0
                || rowSku.contains(wanted, Qt::CaseInsensitive)
                || wanted.contains(rowSku, Qt::CaseInsensitive)) {
                nearMiss = rowSku;
                break;
            }
        }
        if (nearMiss.isEmpty())
            progress(QStringLiteral("  ⚠ %1: NOT in the report at all").arg(wanted));
        else
            progress(QStringLiteral("  ⚠ %1: not matched exactly, but report has similar SKU \"%2\"")
                     .arg(wanted, nearMiss));
    }

    // Live cross-check: the MYI report lags reality — notably during FC
    // transfers every afn-* column reads 0 while Seller Central shows stock.
    // Re-verify every whitelist SKU the report shows as 0 or missing against
    // the live FBA Inventory API and prefer its numbers.
    if (!filterSkus.isEmpty()) {
        QHash<QString, int> idxBySkuLower;
        for (int i = 0; i < out->size(); ++i)
            idxBySkuLower.insert(out->at(i).sku.toLower(), i);

        QStringList toCheck;
        for (const QString &wanted : filterSkus) {
            const auto it = idxBySkuLower.constFind(wanted.toLower());
            if (it == idxBySkuLower.constEnd() || out->at(it.value()).available == 0)
                toCheck.append(wanted);
        }

        if (!toCheck.isEmpty()) {
            progress(QStringLiteral("  Cross-checking %1 zero/missing SKU(s) against the live FBA Inventory API…")
                     .arg(toCheck.size()));
            const QString savedError = m_lastError;
            m_lastError.clear();
            QList<InventorySummary> live;
            co_await fetchFbaInventory(toCheck, &live, onProgress);
            for (const auto &ls : live) {
                const auto it = idxBySkuLower.constFind(ls.sku.toLower());
                if (it == idxBySkuLower.constEnd()) {
                    if (ls.available > 0 || ls.inbound > 0) {
                        progress(QStringLiteral("  ℹ %1: not in report — live API says avail %2, inbound %3 (using live)")
                                 .arg(ls.sku).arg(ls.available).arg(ls.inbound));
                        out->append(ls);
                    }
                } else if (ls.available != out->at(it.value()).available) {
                    InventorySummary &s = (*out)[it.value()];
                    progress(QStringLiteral("  ℹ %1: report said avail %2, live API says %3 (using live)")
                             .arg(ls.sku).arg(s.available).arg(ls.available));
                    s.available = ls.available;
                    s.inbound   = qMax(s.inbound, ls.inbound);
                    if (s.productName.isEmpty() && !ls.productName.isEmpty())
                        s.productName = ls.productName;
                }
            }
            // A cross-check failure must not fail the whole report load.
            m_lastError = savedError;
        }
    }
    cacheInventory(*out, false);
    co_return;
}

// ---------------------------------------------------------------------------
// Generic report runner: create → poll → download → decompress.
// Extracted from the report machinery so age/health reports don't duplicate it.
// ---------------------------------------------------------------------------

QCoro::Task<void> AmazonInventoryApi::_runReport(
    QString reportType,
    QByteArray *outContent,
    std::function<void(const QString &)> onProgress)
{
    auto progress = [&onProgress](const QString &msg) {
        if (onProgress) onProgress(msg);
    };

    QString token;
    co_await _getAccessToken(&token);
    if (token.isEmpty()) {
        if (m_lastError.isEmpty()) m_lastError = QStringLiteral("No LWA access token");
        co_return;
    }

    QString reportDocumentId;
    static const int kMaxReportAttempts = 3;
    for (int outerAttempt = 0; outerAttempt < kMaxReportAttempts; ++outerAttempt) {
        if (outerAttempt > 0) {
            progress(QStringLiteral("  Retrying report creation in 30 s… (attempt %1/%2)")
                .arg(outerAttempt + 1).arg(kMaxReportAttempts));
            QTimer retryTimer;
            retryTimer.setSingleShot(true);
            retryTimer.start(30000);
            co_await qCoro(&retryTimer).waitForTimeout();
            co_await _getAccessToken(&token);
        }

        // Step 1: create report
        QUrl createUrl(QStringLiteral("https://%1/reports/2021-06-30/reports").arg(endpointForMarketplace(m_marketplaceId)));
        QNetworkRequest createReq(createUrl);
        createReq.setRawHeader("x-amz-access-token", token.toUtf8());
        createReq.setRawHeader("Accept", "application/json");
        createReq.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

        const QJsonDocument bodyDoc(QJsonObject{
            {QStringLiteral("reportType"),     reportType},
            {QStringLiteral("marketplaceIds"), QJsonArray{m_marketplaceId}}
        });
        QNetworkReply *createReply = _nam()->post(createReq, bodyDoc.toJson());
        co_await qCoro(createReply).waitForFinished();

        const int createStatus = createReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray createData = createReply->readAll();
        createReply->deleteLater();

        if (createStatus != 202) {
            m_lastError = QStringLiteral("Report create HTTP %1 — %2")
                .arg(createStatus).arg(QString::fromUtf8(createData.left(500)));
            co_return;
        }

        const QString reportId = QJsonDocument::fromJson(createData).object()
            .value(QStringLiteral("reportId")).toString();
        if (reportId.isEmpty()) {
            m_lastError = QStringLiteral("Report create: no reportId in response");
            co_return;
        }
        progress(QStringLiteral("  Report created (id: %1), polling…").arg(reportId));

        // Step 2: poll until DONE (max ~5 min per attempt)
        bool shouldRetry = false;
        QUrl pollUrl(QStringLiteral("https://%1/reports/2021-06-30/reports/%2")
                     .arg(endpointForMarketplace(m_marketplaceId), reportId));
        for (int attempt = 0; attempt < 30; ++attempt) {
            QTimer pollTimer;
            pollTimer.setSingleShot(true);
            pollTimer.start(10000);
            co_await qCoro(&pollTimer).waitForTimeout();

            co_await _getAccessToken(&token);
            QNetworkRequest pollReq(pollUrl);
            pollReq.setRawHeader("x-amz-access-token", token.toUtf8());
            pollReq.setRawHeader("Accept", "application/json");

            QNetworkReply *pollReply = _nam()->get(pollReq);
            co_await qCoro(pollReply).waitForFinished();
            const QByteArray pollData = pollReply->readAll();
            pollReply->deleteLater();

            const QJsonObject reportObj = QJsonDocument::fromJson(pollData).object();
            const QString ps = reportObj.value(QStringLiteral("processingStatus")).toString();

            if (ps == QStringLiteral("DONE")) {
                reportDocumentId = reportObj.value(QStringLiteral("reportDocumentId")).toString();
                break;
            }
            if (ps == QStringLiteral("FATAL") || ps == QStringLiteral("CANCELLED")) {
                progress(QStringLiteral("  Report returned %1").arg(ps));
                const QString errDocId = reportObj.value(QStringLiteral("reportDocumentId")).toString();
                if (!errDocId.isEmpty()) {
                    QUrl errDocUrl(QStringLiteral("https://%1/reports/2021-06-30/documents/%2")
                                   .arg(endpointForMarketplace(m_marketplaceId), errDocId));
                    QNetworkRequest errDocReq(errDocUrl);
                    errDocReq.setRawHeader("x-amz-access-token", token.toUtf8());
                    errDocReq.setRawHeader("Accept", "application/json");
                    QNetworkReply *errDocReply = _nam()->get(errDocReq);
                    co_await qCoro(errDocReply).waitForFinished();
                    const QJsonObject errDocObj = QJsonDocument::fromJson(errDocReply->readAll()).object();
                    errDocReply->deleteLater();
                    const QString errUrl = errDocObj.value(QStringLiteral("url")).toString();
                    if (!errUrl.isEmpty()) {
                        QUrl errDlUrl(errUrl);
                        QNetworkRequest errDlReq(errDlUrl);
                        QNetworkReply *errDlReply = _nam()->get(errDlReq);
                        co_await qCoro(errDlReply).waitForFinished();
                        QByteArray errContent = errDlReply->readAll();
                        errDlReply->deleteLater();
                        if (errDocObj.value(QStringLiteral("compressionAlgorithm")).toString()
                                .compare(QStringLiteral("GZIP"), Qt::CaseInsensitive) == 0)
                            errContent = gunzip(errContent);
                        progress(QStringLiteral("  FATAL details: %1")
                                 .arg(QString::fromUtf8(errContent.left(400))));
                    }
                }
                m_lastError = QStringLiteral("Report ended with status: %1").arg(ps);
                shouldRetry = (ps == QStringLiteral("FATAL")); // CANCELLED is final
                break;
            }
            progress(QStringLiteral("  Report %1, polling… (%2/30)").arg(ps).arg(attempt + 1));
        }

        if (!reportDocumentId.isEmpty()) break; // success
        if (!shouldRetry) co_return;            // CANCELLED or HTTP error — give up
    }

    if (reportDocumentId.isEmpty()) {
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("Report timed out or failed after %1 attempts")
                .arg(kMaxReportAttempts);
        co_return;
    }

    // Step 3: get download URL
    co_await _getAccessToken(&token);
    const QUrl docUrl(QStringLiteral("https://%1/reports/2021-06-30/documents/%2")
                      .arg(endpointForMarketplace(m_marketplaceId), reportDocumentId));
    QNetworkRequest docReq(docUrl);
    docReq.setRawHeader("x-amz-access-token", token.toUtf8());
    docReq.setRawHeader("Accept", "application/json");

    QNetworkReply *docReply = _nam()->get(docReq);
    co_await qCoro(docReply).waitForFinished();
    const QByteArray docMeta = docReply->readAll();
    docReply->deleteLater();

    const QJsonObject docObj = QJsonDocument::fromJson(docMeta).object();
    const QString downloadUrl     = docObj.value(QStringLiteral("url")).toString();
    const QString compressionAlgo = docObj.value(QStringLiteral("compressionAlgorithm")).toString();

    if (downloadUrl.isEmpty()) {
        m_lastError = QStringLiteral("Report document: no download URL");
        co_return;
    }
    progress(QStringLiteral("  Downloading report document…"));

    // Step 4: download (no auth header — URL is pre-signed)
    QUrl dlUrl(downloadUrl);
    QNetworkRequest dlReq(dlUrl);
    QNetworkReply *dlReply = _nam()->get(dlReq);
    co_await qCoro(dlReply).waitForFinished();
    QByteArray content = dlReply->readAll();
    dlReply->deleteLater();

    if (compressionAlgo.compare(QStringLiteral("GZIP"), Qt::CaseInsensitive) == 0)
        content = gunzip(content);

    *outContent = content;
    co_return;
}

// ---------------------------------------------------------------------------
// Inventory age / health report (GET_FBA_INVENTORY_PLANNING_DATA)
// ---------------------------------------------------------------------------

QCoro::Task<void> AmazonInventoryApi::fetchInventoryAgeReport(
    QStringList filterSkus,
    QList<InventoryAge> *out,
    std::function<void(const QString &)> onProgress)
{
    auto progress = [&onProgress](const QString &msg) {
        if (onProgress) onProgress(msg);
    };

    QByteArray content;
    co_await _runReport(QStringLiteral("GET_FBA_INVENTORY_PLANNING_DATA"),
                        &content, onProgress);
    if (content.isEmpty()) {
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("Inventory planning report: empty content");
        co_return;
    }

    // Diagnostic dump so column-layout surprises can be inspected.
    {
        const QString dumpPath = QStringLiteral("/tmp/fba-inventory-planning-%1.tsv")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")));
        QFile dumpFile(dumpPath);
        if (dumpFile.open(QIODevice::WriteOnly)) {
            dumpFile.write(content);
            dumpFile.close();
            progress(QStringLiteral("  Raw report saved to %1").arg(dumpPath));
        }
    }

    const QStringList lines = QString::fromUtf8(content).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    if (lines.isEmpty()) {
        m_lastError = QStringLiteral("Inventory planning report: empty content");
        co_return;
    }

    const QStringList headers = lines.first().split(QLatin1Char('\t'));

    // Resolve a column by trying several candidate header names (returns -1 if none).
    auto findCol = [&headers](std::initializer_list<const char *> names) {
        for (const char *n : names) {
            const int c = headers.indexOf(QLatin1String(n));
            if (c >= 0) return c;
        }
        return -1;
    };

    int skuCol = findCol({"sku", "seller-sku", "merchant-sku"});
    const int asinCol   = findCol({"asin"});
    const int nameCol   = findCol({"product-name"});
    const int availCol  = findCol({"available", "afn-fulfillable-quantity", "quantity-available"});
    const int dosCol    = findCol({"days-of-supply"});
    const int sold90Col = findCol({"sales-shipped-last-90-days", "units-shipped-t90",
                                   "units-shipped-last-90-days"});

    if (skuCol < 0 || asinCol < 0) {
        m_lastError = QStringLiteral("Inventory planning report: unexpected column layout (headers: %1)")
            .arg(lines.first().left(300));
        co_return;
    }

    // Age buckets. The report carries TWO OVERLAPPING sets of inv-age-* columns:
    // the canonical coarse set (0-to-90, 91-to-180, 181-to-270, 271-to-365,
    // 366-to-455, 456-plus) AND a partial fine/alternate set (0-to-30, 31-to-60,
    // 61-to-90, 181-to-330, 331-to-365). Summing every inv-age-* column double-
    // counts (e.g. 181-to-270 AND 181-to-330 both hold the same unit), which made
    // "aged" exceed available. So use ONLY the canonical coarse columns by name.
    const int c0_90    = findCol({"inv-age-0-to-90-days"});
    const int c91_180  = findCol({"inv-age-91-to-180-days"});
    const int c181_270 = findCol({"inv-age-181-to-270-days"});
    const int c271_365 = findCol({"inv-age-271-to-365-days"});
    const int c366_455 = findCol({"inv-age-366-to-455-days"});
    const int c456p    = findCol({"inv-age-456-plus-days"});
    const int c365p    = findCol({"inv-age-365-plus-days"}); // older single 365+ column

    // Fallback for stores whose report lacks the coarse set: discover fine
    // inv-age-* columns by lower bound (no overlap when the coarse set is absent).
    enum Bucket { B_0_90, B_91_180, B_181_270, B_271_365, B_365P, B_NONE };
    QList<QPair<int, Bucket>> fineCols;
    const bool haveCoarse = c0_90 >= 0 || c91_180 >= 0 || c181_270 >= 0
                            || c271_365 >= 0 || c366_455 >= 0 || c456p >= 0 || c365p >= 0;
    if (!haveCoarse) {
        static const QRegularExpression kInvAgeRe(QStringLiteral("^inv-age-(\\d+)"));
        for (int c = 0; c < headers.size(); ++c) {
            const QString h = headers.at(c);
            if (!h.startsWith(QStringLiteral("inv-age-"))) continue;
            Bucket b = B_NONE;
            if (h.contains(QStringLiteral("plus"))) {
                b = B_365P;
            } else {
                const auto m = kInvAgeRe.match(h);
                const int low = m.hasMatch() ? m.captured(1).toInt() : -1;
                if (low < 0)         b = B_NONE;
                else if (low <= 90)  b = B_0_90;
                else if (low <= 180) b = B_91_180;
                else if (low <= 270) b = B_181_270;
                else if (low <= 365) b = B_271_365;
                else                 b = B_365P;
            }
            if (b != B_NONE) fineCols.append({c, b});
        }
        if (fineCols.isEmpty())
            progress(QStringLiteral("  ⚠ No inv-age-* columns found — age buckets will be 0"));
    }

    QSet<QString> filterSet;
    for (const QString &s : filterSkus)
        filterSet.insert(s.toLower());

    for (int i = 1; i < lines.size(); ++i) {
        const QStringList cols = lines[i].split(QLatin1Char('\t'));
        if (cols.size() <= skuCol || cols.size() <= asinCol) continue;

        const QString sku = cols[skuCol].trimmed();
        if (!filterSet.isEmpty() && !filterSet.contains(sku.toLower())) continue;

        auto colInt = [&cols](int c) {
            return (c >= 0 && c < cols.size()) ? cols[c].trimmed().toInt() : 0;
        };
        auto colStr = [&cols](int c) {
            return (c >= 0 && c < cols.size()) ? cols[c].trimmed() : QString();
        };

        InventoryAge a;
        a.sku         = sku;
        a.asin        = cols[asinCol].trimmed();
        a.productName = colStr(nameCol);
        a.available   = colInt(availCol);
        a.daysOfSupply = (dosCol >= 0 && dosCol < cols.size())
                             ? static_cast<int>(cols[dosCol].trimmed().toDouble()) : -1;
        a.unitsSold90  = (sold90Col >= 0 && sold90Col < cols.size())
                             ? cols[sold90Col].trimmed().toInt() : -1;

        if (haveCoarse) {
            a.age0_90    = colInt(c0_90);
            a.age91_180  = colInt(c91_180);
            a.age181_270 = colInt(c181_270);
            a.age271_365 = colInt(c271_365);
            a.age365plus = colInt(c366_455) + colInt(c456p) + colInt(c365p);
        } else {
            for (const auto &pc : fineCols) {
                const int units = colInt(pc.first);
                switch (pc.second) {
                case B_0_90:    a.age0_90    += units; break;
                case B_91_180:  a.age91_180  += units; break;
                case B_181_270: a.age181_270 += units; break;
                case B_271_365: a.age271_365 += units; break;
                case B_365P:    a.age365plus += units; break;
                case B_NONE:    break;
                }
            }
        }
        out->append(a);
    }

    progress(QStringLiteral("  Parsed %1 SKU(s) from inventory planning report (%2 total rows)")
             .arg(out->size()).arg(lines.size() - 1));
    co_return;
}

// ---------------------------------------------------------------------------
// Sales units
// ---------------------------------------------------------------------------

int AmazonInventoryApi::parseOrderCount(const QByteArray &body)
{
    const auto doc = QJsonDocument::fromJson(body);
    if (!doc.isObject() || !doc.object().value("payload").isArray()
        || !doc.object().value("errors").toArray().isEmpty())
        return -1;
    const auto payload = doc.object().value("payload").toArray();
    // A Total query must return exactly one metric, even for zero orders.
    if (payload.size() != 1)
        return -1;
    const auto count = payload.first().toObject().value("orderCount");
    const int value = count.toInt(-1);
    return count.isDouble() && value >= 0 && count.toDouble() == value ? value : -1;
}

namespace {
// Shared by all sales API instances in the same SP-API region (EU / NA / FE),
// including retries and subsequent refreshes. Accessed on the Qt GUI/network
// thread. Use monotonic time.
struct SalesRequestGate {
    QElapsedTimer clock;
    qint64 nextRequest = 0;
    int baseSpacingMs = 2100;
    int spacingMs = 2100;
    int consecutiveFailures = 0;
    SalesRequestGate() { clock.start(); }
};
QHash<QString, SalesRequestGate> &salesRequestGates()
{
    static QHash<QString, SalesRequestGate> gates;
    return gates;
}
SalesRequestGate &salesRequestGate(const QString &marketplaceId = {})
{
    const QString endpoint = marketplaceId.isEmpty()
        ? QStringLiteral("sellingpartnerapi-eu.amazon.com")
        : AmazonInventoryApi::endpointForMarketplace(marketplaceId);
    auto &gates = salesRequestGates();
    if (!gates.contains(endpoint)) {
        SalesRequestGate g;
        if (!gates.isEmpty()) {
            // Inherit configured test spacing if resetSalesRequestGateForTests was called.
            const int base = gates.cbegin().value().baseSpacingMs;
            g.baseSpacingMs = base;
            g.spacingMs = base;
        }
        gates.insert(endpoint, g);
    }
    return gates[endpoint];
}

void adaptSalesGateRate(SalesRequestGate &gate, double rate)
{
    if (rate <= 0)
        return;
    // Adapt in BOTH directions so a transient dynamic usage-plan dip does not
    // permanently lock spacingMs for the rest of the process lifetime.
    const int prevSpacing = gate.spacingMs;
    const int targetMs = qMax(gate.baseSpacingMs, int(qMin(3600000.0, 1050.0 / rate)));
    gate.spacingMs = targetMs;
    if (rate < 0.5 || targetMs > prevSpacing)
        gate.nextRequest = qMax(gate.nextRequest, gate.clock.elapsed() + gate.spacingMs);
    else if (targetMs < prevSpacing && gate.consecutiveFailures == 0)
        gate.nextRequest = qMin(gate.nextRequest, gate.clock.elapsed() + gate.spacingMs);
}

qint64 calculateThrottleDelay(SalesRequestGate &gate, int attempt, const QByteArray &retryAfter, qint64 baseMs = 3000)
{
    gate.consecutiveFailures++;
    // Exponential backoff within the retry loop + escalating base for consecutive failures across requests
    const int failureShift = qMin(gate.consecutiveFailures > 1 ? gate.consecutiveFailures - 1 : 0, 4);
    const int totalShift = qMin(attempt + failureShift, 5);
    qint64 delayMs = baseMs << totalShift;
    bool secondsValid = false;
    const qint64 seconds = retryAfter.toLongLong(&secondsValid);
    if (secondsValid && seconds > 0)
        delayMs = qMax(delayMs, qMin<qint64>(seconds, 86400) * 1000);
    else {
        const auto date = QDateTime::fromString(QString::fromLatin1(retryAfter), Qt::RFC2822Date);
        if (date.isValid())
            delayMs = qMax(delayMs, QDateTime::currentDateTimeUtc().msecsTo(date));
    }
    delayMs = qMin<qint64>(delayMs, 120000); // cap at 2 minutes
    gate.nextRequest = qMax(gate.nextRequest, gate.clock.elapsed() + delayMs);
    return delayMs;
}
}

void AmazonInventoryApi::resetSalesRequestGateForTests(int spacingMs)
{
    auto &gates = salesRequestGates();
    gates.clear();
    for (const QString &ep : {QStringLiteral("sellingpartnerapi-eu.amazon.com"),
                              QStringLiteral("sellingpartnerapi-na.amazon.com"),
                              QStringLiteral("sellingpartnerapi-fe.amazon.com")}) {
        SalesRequestGate g;
        g.baseSpacingMs = spacingMs;
        g.spacingMs = spacingMs;
        gates.insert(ep, g);
    }
}

QList<int> AmazonInventoryApi::parseMonthlyOrderCounts(const QByteArray &body,
                                                       const QList<QDate> &months,
                                                       const QDateTime &until)
{
    QList<int> counts(months.size(), -1);
    const auto doc = QJsonDocument::fromJson(body);
    if (!doc.isObject() || !doc.object().value("payload").isArray()
        || !doc.object().value("errors").toArray().isEmpty())
        return counts;
    QSet<int> seen;
    for (const auto &value : doc.object().value("payload").toArray()) {
        const auto item = value.toObject();
        const auto interval = item.value("interval").toString().split("--");
        if (interval.size() != 2) continue;
        const auto from = QDateTime::fromString(interval[0], Qt::ISODate).toUTC();
        const auto to = QDateTime::fromString(interval[1], Qt::ISODate).toUTC();
        if (!from.isValid() || !to.isValid() || from >= to)
            continue;
        const int index = months.indexOf(from.date());
        if (index < 0) continue; // Retry may request only selected missing months.
        if (seen.contains(index)) {
            counts[index] = -1; // Ambiguous month, but keep other sound months.
            continue;
        }
        seen.insert(index);
        const auto calendarEnd = months[index].addMonths(1).startOfDay(QTimeZone::UTC);
        const auto expectedEnd = qMin(calendarEnd, until);
        // Amazon can label a partial current-month aggregate with the full
        // calendar bucket (Oct 1--Nov 1 for a query ending Oct 10). Accept
        // either that label or the clipped request boundary, not arbitrary
        // ranges. The query's end still defines the counted period.
        if (from != months[index].startOfDay(QTimeZone::UTC) || expectedEnd <= from
            || (to != expectedEnd && to != calendarEnd))
            continue;
        const auto count = item.value("orderCount");
        const int n = count.toInt(-1);
        if (count.isDouble() && n >= 0 && count.toDouble() == n)
            counts[index] = n;
    }
    return counts;
}

QCoro::Task<void> AmazonInventoryApi::fetchMonthlyOrderCounts(QList<QDate> months,
                                                             QDateTime until, QList<int> *out)
{
    *out = QList<int>(months.size(), -1);
    m_lastError.clear();
    if (months.isEmpty()) co_return;
    for (int i = 0; i < months.size(); ++i) {
        if (!months[i].isValid() || months[i].day() != 1 || (i && months[i] <= months[i-1])) {
            m_lastError = QStringLiteral("Invalid sales months");
            co_return;
        }
    }
    // Match the seconds precision sent to Amazon, including the partial month.
    until = QDateTime::fromSecsSinceEpoch(until.toSecsSinceEpoch(), QTimeZone::UTC);
    const auto end = qMin(months.last().addMonths(1).startOfDay(QTimeZone::UTC), until);
    QByteArray body;
    co_await _fetchOrderMetrics(months.first().startOfDay(QTimeZone::UTC), end, "Month", &body);
    if (!m_lastError.isEmpty()) co_return;
    *out = parseMonthlyOrderCounts(body, months, until);
    if (out->contains(-1))
        m_lastError = QStringLiteral("Amazon request succeeded, but %1 monthly counts were missing or invalid")
            .arg(out->count(-1));
}

QCoro::Task<void> AmazonInventoryApi::fetchOrderCount(QDateTime from, QDateTime to, int *out)
{
    *out = -1;
    QByteArray body;
    co_await _fetchOrderMetrics(from, to, "Total", &body);
    if (!m_lastError.isEmpty()) co_return;
    *out = parseOrderCount(body);
    if (*out < 0)
        m_lastError = QStringLiteral("Missing or invalid orderCount in Amazon response");
}

QCoro::Task<void> AmazonInventoryApi::_fetchOrderMetrics(QDateTime from, QDateTime to,
                                                        QString granularity, QByteArray *out)
{
    out->clear();
    m_lastError.clear();
    if (!from.isValid() || !to.isValid() || from >= to) {
        m_lastError = QStringLiteral("Invalid order-count interval");
        co_return;
    }
    auto &gate = salesRequestGate(m_marketplaceId);
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (readCancelled()) { m_lastError = QStringLiteral("Cancelled"); co_return; }
        QString token;
        co_await _getAccessToken(&token);
        if (token.isEmpty()) {
            if (m_lastError.isEmpty()) m_lastError = QStringLiteral("No LWA access token available");
            co_return;
        }
        // Recheck after every await so overlapping callers cannot reserve the
        // same slot. Cancellation also interrupts long server-requested delays.
        while (gate.nextRequest > gate.clock.elapsed() && !readCancelled())
            co_await AmazonRead::delay(int(qMin<qint64>(1000, gate.nextRequest - gate.clock.elapsed())), m_cancelled);
        if (readCancelled()) { m_lastError = QStringLiteral("Cancelled"); co_return; }
        gate.nextRequest = gate.clock.elapsed() + gate.spacingMs;
        QUrl url(QStringLiteral("https://%1/sales/v1/orderMetrics")
                     .arg(endpointForMarketplace(m_marketplaceId)));
        QUrlQuery query;
        query.addQueryItem("marketplaceIds", m_marketplaceId);
        query.addQueryItem("interval", from.toUTC().toString(Qt::ISODate) + "--" + to.toUTC().toString(Qt::ISODate));
        query.addQueryItem("granularity", granularity);
        query.addQueryItem("granularityTimeZone", "UTC");
        url.setQuery(query);
        QNetworkRequest request(url);
        request.setTransferTimeout(30000);
        request.setRawHeader("x-amz-access-token", token.toUtf8());
        request.setRawHeader("Accept", "application/json");
        auto *reply = _nam()->get(request);
        co_await AmazonRead::wait(reply, m_cancelled);
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto error = reply->error();
        const auto errorText = reply->errorString();
        const auto body = reply->readAll();
        const auto retryAfter = reply->rawHeader("Retry-After");
        const auto requestId = reply->rawHeader("x-amzn-RequestId");
        const double rate = reply->rawHeader("x-amzn-RateLimit-Limit").toDouble();
        adaptSalesGateRate(gate, rate);
        reply->deleteLater();
        if (readCancelled()) { m_lastError = QStringLiteral("Cancelled"); co_return; }
        if (status == 429 || status >= 500 || status == 0) {
            const qint64 delayMs = calculateThrottleDelay(gate, attempt, retryAfter, 2000);
            if (attempt < 4 && m_readProgress) {
                const int delaySec = int((delayMs + 999) / 1000);
                if (gate.consecutiveFailures > 1) {
                    m_readProgress(QStringLiteral("HTTP %1; consecutive failure %2, retry %3/5 in %4 seconds")
                        .arg(status).arg(gate.consecutiveFailures).arg(attempt + 2).arg(delaySec));
                } else {
                    m_readProgress(QStringLiteral("HTTP %1; retry %2/5 in %3 seconds")
                        .arg(status).arg(attempt + 2).arg(delaySec));
                }
            }
            // Keep the cooldown for other marketplaces even after this one's
            // final attempt fails.
            if (attempt < 4) continue;
        }
        if (status != 200 || error != QNetworkReply::NoError) {
            const auto errors = QJsonDocument::fromJson(body).object().value("errors").toArray();
            const auto detail = errors.isEmpty() ? QJsonObject() : errors.first().toObject();
            m_lastError = QStringLiteral("Order count failed: HTTP %1 — %2 %3")
                .arg(status).arg(detail.value("code").toString(), detail.value("message").toString(errorText));
            if (!requestId.isEmpty()) m_lastError += QStringLiteral(" (request %1)").arg(QString::fromLatin1(requestId));
            co_return;
        }
        gate.consecutiveFailures = 0;
        *out = body;
        co_return;
    }
}

int AmazonInventoryApi::parseSalesUnits(const QByteArray &body)
{
    QJsonParseError error;
    const auto doc=QJsonDocument::fromJson(body,&error);
    if(error.error!=QJsonParseError::NoError || !doc.isObject() || !doc.object().value("payload").isArray())return -1;
    const auto payload=doc.object().value("payload").toArray();
    if(payload.isEmpty())return 0;
    const auto value=payload.first().toObject().value("unitCount");
    if(!value.isDouble() || value.toDouble()<0 || value.toDouble()>2147483647.0 || value.toDouble()!=double(value.toInt(-1)))return -1;
    return value.toInt();
}

void AmazonInventoryApi::cacheInventory(const QList<InventorySummary> &rows, bool live) const
{
    if (!m_dataCache) return;
    const auto *market = AmazonMarketplace::forMarketplaceId(m_marketplaceId);
    const QString pool = market && market->sharesMainlandEuFbaPool()
        ? QStringLiteral("eu-mainland") : m_marketplaceId;
    for (const auto &r : rows) m_dataCache->write(live ? "inventory" : "inventoryReport", AmazonDataCache::listingKey(pool,r.sku),
        {{"available",r.available},{"inbound",r.inbound},{"asin",r.asin}},QDateTime::currentSecsSinceEpoch());
}

QCoro::Task<void> AmazonInventoryApi::fetchSalesUnits(QString sku, int days, QStringList marketplaceIds,
                                                      int *out) {
    *out = -1;
    m_lastError.clear();
    if (readCancelled())
        co_return;

    if (marketplaceIds.isEmpty())
        marketplaceIds = QStringList{m_marketplaceId};

    QString token;
    co_await _getAccessToken(&token);
    if (token.isEmpty()) {
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("No LWA access token available");
        co_return;
    }

    const QDateTime endDt = QDateTime::currentDateTimeUtc();
    const QDateTime startDt = endDt.addDays(-days);
    const QString fmt = QStringLiteral("yyyy-MM-ddThh:mm:ssZ");
    const QString interval = startDt.toString(fmt) + QStringLiteral("--") + endDt.toString(fmt);

    int total = 0;
    bool anyOk = false;
    auto &gate = salesRequestGate(m_marketplaceId);

    for (const QString &mpId : marketplaceIds) {
        if (readCancelled())
            co_return;
        int status = 0;
        QByteArray data;

        for (int attempt = 0; attempt < 5; ++attempt) {
            if (readCancelled()) {
                m_lastError = QStringLiteral("Cancelled");
                co_return;
            }
            co_await _getAccessToken(&token);
            if (token.isEmpty()) {
                if (m_lastError.isEmpty())
                    m_lastError = QStringLiteral("No LWA access token available");
                co_return;
            }

            while (gate.nextRequest > gate.clock.elapsed() && !readCancelled())
                co_await AmazonRead::delay(int(qMin<qint64>(1000, gate.nextRequest - gate.clock.elapsed())), m_cancelled);
            if (readCancelled()) {
                m_lastError = QStringLiteral("Cancelled");
                co_return;
            }
            gate.nextRequest = gate.clock.elapsed() + gate.spacingMs;

            QUrl url(QStringLiteral("https://%1/sales/v1/orderMetrics")
                         .arg(endpointForMarketplace(m_marketplaceId)));
            QUrlQuery query;
            query.addQueryItem("marketplaceIds", mpId);
            query.addQueryItem("interval", interval);
            query.addQueryItem("granularity", "Total");
            query.addQueryItem("granularityTimeZone", "UTC");
            query.addQueryItem("sku", sku);
            url.setQuery(query);

            QNetworkRequest req(url);
            req.setTransferTimeout(30000);
            req.setRawHeader("x-amz-access-token", token.toUtf8());
            req.setRawHeader("Accept", "application/json");

            QNetworkReply *reply = _nam()->get(req);
            co_await AmazonRead::wait(reply, m_cancelled);
            if (readCancelled() || reply->error() != QNetworkReply::NoError) {
                m_lastError = readCancelled() ? QStringLiteral("Cancelled") : reply->errorString();
                // HTTP error replies (e.g. 429) still go through the bounded retry path.
                const int responseStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                if (readCancelled() || responseStatus == 0 ||
                    reply->error() == QNetworkReply::OperationCanceledError) {
                    reply->deleteLater();
                    co_return;
                }
            }

            status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            data = reply->readAll();
            const auto retryAfter = reply->rawHeader("Retry-After");
            const double rate = reply->rawHeader("x-amzn-RateLimit-Limit").toDouble();
            adaptSalesGateRate(gate, rate);
            reply->deleteLater();

            if (readCancelled()) {
                m_lastError = QStringLiteral("Cancelled");
                co_return;
            }

            if (status == 429 || status >= 500 || status == 0) {
                const qint64 delayMs = calculateThrottleDelay(gate, attempt, retryAfter, 3000);
                qWarning() << "AmazonInventoryApi::fetchSalesUnits: HTTP" << status << "throttled for" << mpId
                           << "attempt" << (attempt + 1) << "consecutive failures:" << gate.consecutiveFailures
                           << "delay:" << delayMs << "ms";
                if (attempt < 4) {
                    if (m_readProgress) {
                        const int delaySec = int((delayMs + 999) / 1000);
                        if (gate.consecutiveFailures > 1) {
                            m_readProgress(QStringLiteral("Amazon throttled the request; consecutive failure %1, retry %2/5 in %3 seconds")
                                               .arg(gate.consecutiveFailures).arg(attempt + 2).arg(delaySec));
                        } else {
                            m_readProgress(QStringLiteral("Amazon throttled the request; retry %1/5 in %2 seconds")
                                               .arg(attempt + 2).arg(delaySec));
                        }
                    }
                    continue;
                }
                break;
            }

            gate.consecutiveFailures = 0;
            break;
        }

        if (status != 200) {
            m_lastError = QStringLiteral("Sales request failed: HTTP %1 for %2").arg(status).arg(mpId);
            qWarning() << "AmazonInventoryApi::fetchSalesUnits: HTTP" << status << "for" << mpId
                       << QString::fromUtf8(data.left(200));
            continue; // skip this marketplace, try the rest
        }

        m_lastError.clear();
        const int units = parseSalesUnits(data);
        if (units < 0) {
            m_lastError = QStringLiteral("Malformed sales response for %1").arg(mpId);
            continue;
        }
        if (m_dataCache && days == 90)
            m_dataCache->write("sales90", AmazonDataCache::listingKey(mpId, sku),
                               {{"units", units},
                                {"days", 90},
                                {"metric", "orderUnits"},
                                {"startUtc", startDt.toString(Qt::ISODate)},
                                {"endUtc", endDt.toString(Qt::ISODate)}},
                               QDateTime::currentSecsSinceEpoch());
        total += units;
        anyOk = true;
    }

    if (anyOk)
        *out = total;
    co_return;
}

QCoro::Task<QJsonArray> AmazonInventoryApi::fetchFulfillmentOrders(const QDateTime &startDateTime)
{
    QString token;
    co_await _getAccessToken(&token);
    if (token.isEmpty()) {
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("No LWA access token available");
        qWarning() << "AmazonInventoryApi::fetchFulfillmentOrders:" << m_lastError;
        co_return {};
    }

    QUrl url(QStringLiteral("https://%1/fba/outbound/2020-07-01/fulfillmentOrders").arg(endpointForMarketplace(m_marketplaceId)));
    QUrlQuery query;
    query.addQueryItem("queryStartDate", startDateTime.toString(Qt::ISODate));
    url.setQuery(query);

    for (int attempt = 0; attempt < 5; ++attempt) {
        QNetworkRequest req(url);
        req.setRawHeader("x-amz-access-token", token.toUtf8());
        req.setRawHeader("Accept", "application/json");

        QNetworkReply *reply = _nam()->get(req);
        co_await qCoro(reply).waitForFinished();

        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        reply->deleteLater();

        if (status == 429) {
            const int delayMs = 2000 << attempt;
            qWarning() << "AmazonInventoryApi::fetchFulfillmentOrders: 429 throttled, attempt"
                       << (attempt + 1) << "delay:" << delayMs << "ms";
            if (attempt < 4) {
                QTimer timer;
                timer.setSingleShot(true);
                timer.start(delayMs);
                co_await qCoro(&timer).waitForTimeout();
                continue;
            }
            m_lastError = QStringLiteral("Fulfillment orders list throttled (429)");
            co_return {};
        }

        if (status != 200) {
            const QString body = QString::fromUtf8(data.left(800));
            if (status == 403) {
                m_lastError = QStringLiteral(
                    "MCF Outbound API returned 403 — the refresh token lacks the "
                    "'Amazon Fulfillment' SP-API role. Fix: 1) check the 'Amazon Fulfillment' "
                    "role in the developer profile AND the app's role list in "
                    "solutionproviderportal.amazon.com, 2) re-authorise the app for the EU "
                    "region to get a new refresh token, 3) update it in Settings.");
            } else {
                m_lastError = QStringLiteral("HTTP %1 — %2").arg(status).arg(body);
            }
            qWarning() << "AmazonInventoryApi::fetchFulfillmentOrders: HTTP" << status
                       << "Response:" << body;
            co_return {};
        }

        const QJsonDocument doc = QJsonDocument::fromJson(data);
        const QJsonObject obj = doc.object();
        const QJsonObject payload = obj.value(QStringLiteral("payload")).toObject();
        co_return payload.value(QStringLiteral("fulfillmentOrders")).toArray();
    }

    co_return {};
}

QCoro::Task<bool> AmazonInventoryApi::createFulfillmentOrder(const QJsonObject &payload)
{
    m_lastError.clear();
    QString token;
    co_await _getAccessToken(&token);
    if (token.isEmpty()) {
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("No LWA access token available");
        qWarning() << "AmazonInventoryApi::createFulfillmentOrder:" << m_lastError;
        co_return false;
    }

    QUrl url(QStringLiteral("https://%1/fba/outbound/2020-07-01/fulfillmentOrders").arg(endpointForMarketplace(m_marketplaceId)));
    const QByteArray body = QJsonDocument(payload).toJson(QJsonDocument::Compact);

    for (int attempt = 0; attempt < 5; ++attempt) {
        QNetworkRequest req(url);
        req.setRawHeader("x-amz-access-token", token.toUtf8());
        req.setRawHeader("Accept", "application/json");
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

        QNetworkReply *reply = _nam()->post(req, body);
        co_await qCoro(reply).waitForFinished();

        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        reply->deleteLater();

        if (status == 429) {
            const int delayMs = 2000 << attempt;
            qWarning() << "AmazonInventoryApi::createFulfillmentOrder: 429 throttled, attempt"
                       << (attempt + 1) << "delay:" << delayMs << "ms";
            if (attempt < 4) {
                QTimer timer;
                timer.setSingleShot(true);
                timer.start(delayMs);
                co_await qCoro(&timer).waitForTimeout();
                continue;
            }
            m_lastError = QStringLiteral("Create fulfillment order throttled (429)");
            co_return false;
        }

        if (status != 200) {
            const QString respBody = QString::fromUtf8(data.left(800));
            m_lastError = QStringLiteral("HTTP %1 — %2").arg(status).arg(respBody);
            qWarning() << "AmazonInventoryApi::createFulfillmentOrder: HTTP" << status
                       << "Response:" << respBody;
            co_return false;
        }

        co_return true;
    }
    co_return false;
}

QCoro::Task<QJsonObject> AmazonInventoryApi::getFulfillmentOrder(const QString &sellerFulfillmentOrderId)
{
    QString token;
    co_await _getAccessToken(&token);
    if (token.isEmpty()) {
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("No LWA access token available");
        qWarning() << "AmazonInventoryApi::getFulfillmentOrder:" << m_lastError;
        co_return {};
    }

    QUrl url(QStringLiteral("https://%1/fba/outbound/2020-07-01/fulfillmentOrders/%2")
                 .arg(endpointForMarketplace(m_marketplaceId))
                 .arg(QString::fromUtf8(QUrl::toPercentEncoding(sellerFulfillmentOrderId))));

    for (int attempt = 0; attempt < 5; ++attempt) {
        QNetworkRequest req(url);
        req.setRawHeader("x-amz-access-token", token.toUtf8());
        req.setRawHeader("Accept", "application/json");

        QNetworkReply *reply = _nam()->get(req);
        co_await qCoro(reply).waitForFinished();

        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        reply->deleteLater();

        if (status == 429) {
            const int delayMs = 2000 << attempt;
            qWarning() << "AmazonInventoryApi::getFulfillmentOrder: 429 throttled, attempt"
                       << (attempt + 1) << "delay:" << delayMs << "ms";
            if (attempt < 4) {
                QTimer timer;
                timer.setSingleShot(true);
                timer.start(delayMs);
                co_await qCoro(&timer).waitForTimeout();
                continue;
            }
            m_lastError = QStringLiteral("Get fulfillment order throttled (429)");
            co_return {};
        }

        if (status != 200) {
            const QString body = QString::fromUtf8(data.left(800));
            if (status == 403) {
                m_lastError = QStringLiteral(
                    "MCF Outbound API returned 403 — the refresh token lacks the "
                    "'Amazon Fulfillment' SP-API role. Fix: 1) check the 'Amazon Fulfillment' "
                    "role in the developer profile AND the app's role list in "
                    "solutionproviderportal.amazon.com, 2) re-authorise the app for the EU "
                    "region to get a new refresh token, 3) update it in Settings.");
            } else {
                m_lastError = QStringLiteral("HTTP %1 — %2").arg(status).arg(body);
            }
            qWarning() << "AmazonInventoryApi::getFulfillmentOrder: HTTP" << status
                       << "Response:" << body;
            co_return {};
        }

        const QJsonDocument doc = QJsonDocument::fromJson(data);
        const QJsonObject obj = doc.object();
        co_return obj.value(QStringLiteral("payload")).toObject();
    }

    co_return {};
}

// ---------------------------------------------------------------------------
// Amazon FBM (MFN) Orders API v0 + RDT PII + Confirm Shipment
// ---------------------------------------------------------------------------

void AmazonInventoryApi::mapCarrierForAmazon(const QString &rawCarrier,
                                             QString *carrierCodeOut,
                                             QString *carrierNameOut)
{
    const QString trimmed = rawCarrier.trimmed();
    const QString low = trimmed.toLower();

    struct CarrierRule {
        const char *needle;
        const char *code;
    };
    static const CarrierRule kRules[] = {
        {"usps",        "USPS"},
        {"ups",         "UPS"},
        {"fedex",       "FedEx"},
        {"dhl express", "DHL"},
        {"dhl",         "DHL"},
        {"dpd",         "DPD"},
        {"colissimo",   "Colissimo"},
        {"chronopost",  "Chronopost"},
        {"la poste",    "La Poste"},
        {"royal mail",  "Royal Mail"},
        {"evri",        "Evri"},
        {"hermes",      "Hermes"},
        {"gls",         "GLS"},
        {"canada post", "Canada Post"},
        {"japan post",  "Japan Post"},
        {"australia post", "Australia Post"},
        {"yunexpress",  "YunExpress"},
        {"yun express", "YunExpress"},
        {"yanwen",      "Yanwen"},
        {"4px",         "4PX"},
        {"cainiao",     "Cainiao"},
        {"sf express",  "SF Express"},
        {"china post",  "China Post"},
        {"ems",         "EMS"},
        {"ontrac",      "OnTrac"},
        {"lasership",   "LaserShip"},
        {"uniuni",      "UniUni"},
        {"gofo",        "GOFO"},
        {"speedx",      "SpeedX"},
        {"aramex",      "Aramex"},
        {"correos",     "Correos"},
        {"poste italiane", "Poste Italiane"},
        {"postnl",      "PostNL"},
        {"bpost",       "BPost"},
        {"postnord",    "PostNord"},
        {"inpost",      "InPost"},
    };

    for (const auto &rule : kRules) {
        if (low.contains(QLatin1String(rule.needle))) {
            if (carrierCodeOut) *carrierCodeOut = QString::fromLatin1(rule.code);
            if (carrierNameOut) carrierNameOut->clear();
            return;
        }
    }

    if (carrierCodeOut) *carrierCodeOut = QStringLiteral("Other");
    if (carrierNameOut) *carrierNameOut = trimmed.isEmpty() ? QStringLiteral("CJ Logistics") : trimmed;
}

QJsonObject AmazonInventoryApi::buildConfirmShipmentPayload(
    const QString &marketplaceId,
    const QString &packageReferenceId,
    const QString &carrierCode,
    const QString &carrierName,
    const QString &shippingMethod,
    const QString &trackingNumber,
    const QDateTime &shipDateUtc,
    const QList<ShipmentConfirmItem> &items)
{
    QJsonArray itemArr;
    for (const ShipmentConfirmItem &it : items) {
        if (it.orderItemId.trimmed().isEmpty() || it.quantity <= 0)
            continue;
        itemArr.append(QJsonObject{
            {QStringLiteral("orderItemId"), it.orderItemId.trimmed()},
            {QStringLiteral("quantity"), it.quantity},
        });
    }

    const QString effectiveCode = carrierCode.trimmed().isEmpty()
        ? QStringLiteral("Other")
        : carrierCode.trimmed();
    QJsonObject pkg;
    pkg.insert(QStringLiteral("packageReferenceId"),
               packageReferenceId.trimmed().isEmpty() ? QStringLiteral("1") : packageReferenceId.trimmed());
    pkg.insert(QStringLiteral("carrierCode"), effectiveCode);
    if (effectiveCode.compare(QLatin1String("Other"), Qt::CaseInsensitive) == 0) {
        pkg.insert(QStringLiteral("carrierName"),
                   carrierName.trimmed().isEmpty() ? QStringLiteral("CJ Logistics") : carrierName.trimmed());
    }
    if (!shippingMethod.trimmed().isEmpty())
        pkg.insert(QStringLiteral("shippingMethod"), shippingMethod.trimmed());
    pkg.insert(QStringLiteral("trackingNumber"), trackingNumber.trimmed());
    const QDateTime dt = shipDateUtc.isValid() ? shipDateUtc.toUTC() : QDateTime::currentDateTimeUtc();
    pkg.insert(QStringLiteral("shipDate"), dt.toString(Qt::ISODate));
    pkg.insert(QStringLiteral("orderItems"), itemArr);

    return QJsonObject{
        {QStringLiteral("marketplaceId"), marketplaceId.trimmed()},
        {QStringLiteral("packageDetail"), pkg},
    };
}

QCoro::Task<void> AmazonInventoryApi::fetchUnshippedFbmOrders(
    QStringList marketplaceIds,
    QDateTime createdAfterUtc,
    QList<FbmOrder> *out,
    std::function<void(const QString &)> onProgress)
{
    if (out) out->clear();
    m_lastError.clear();
    if (!out || marketplaceIds.isEmpty())
        co_return;

    QString token;
    co_await _getAccessToken(&token);
    if (token.isEmpty()) {
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("No LWA access token available");
        co_return;
    }

    const QString host = endpointForMarketplace(m_marketplaceId);
    const QDateTime since = createdAfterUtc.isValid()
        ? createdAfterUtc.toUTC()
        : QDateTime::currentDateTimeUtc().addDays(-30);

    // 1. Paginate GET /orders/v0/orders with FulfillmentChannels=MFN
    QList<FbmOrder> rawOrders;
    QString nextToken;
    for (int page = 0; page < 20; ++page) {
        if (readCancelled())
            co_return;

        QUrl url(QStringLiteral("https://%1/orders/v0/orders").arg(host));
        QUrlQuery q;
        if (nextToken.isEmpty()) {
            q.addQueryItem(QStringLiteral("MarketplaceIds"), marketplaceIds.join(QLatin1Char(',')));
            q.addQueryItem(QStringLiteral("FulfillmentChannels"), QStringLiteral("MFN"));
            q.addQueryItem(QStringLiteral("OrderStatuses"), QStringLiteral("Unshipped,PartiallyShipped"));
            q.addQueryItem(QStringLiteral("CreatedAfter"), since.toString(Qt::ISODate));
        } else {
            q.addQueryItem(QStringLiteral("NextToken"), nextToken);
        }
        url.setQuery(q);

        QJsonObject payload;
        bool pageOk = false;
        for (int attempt = 0; attempt < 5; ++attempt) {
            QNetworkRequest req(url);
            req.setRawHeader("x-amz-access-token", token.toUtf8());
            req.setRawHeader("Accept", "application/json");

            QNetworkReply *reply = _nam()->get(req);
            co_await qCoro(reply).waitForFinished();

            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray data = reply->readAll();
            reply->deleteLater();

            if (status == 429) {
                const int delayMs = 2000 << attempt;
                if (attempt < 4) {
                    QTimer timer;
                    timer.setSingleShot(true);
                    timer.start(delayMs);
                    co_await qCoro(&timer).waitForTimeout();
                    continue;
                }
                m_lastError = QStringLiteral("Amazon getOrders throttled (429)");
                co_return;
            }

            if (status != 200) {
                m_lastError = QStringLiteral("Amazon getOrders HTTP %1 — %2")
                                  .arg(status)
                                  .arg(QString::fromUtf8(data.left(600)));
                co_return;
            }

            payload = QJsonDocument::fromJson(data).object().value(QStringLiteral("payload")).toObject();
            pageOk = true;
            break;
        }
        if (!pageOk)
            co_return;

        const QJsonArray ordersArr = payload.value(QStringLiteral("Orders")).toArray();
        for (const QJsonValue &ov : ordersArr) {
            const QJsonObject oo = ov.toObject();
            const QString orderId = oo.value(QStringLiteral("AmazonOrderId")).toString().trimmed();
            if (orderId.isEmpty())
                continue;
            FbmOrder ord;
            ord.amazonOrderId   = orderId;
            ord.marketplaceId   = oo.value(QStringLiteral("MarketplaceId")).toString().trimmed();
            ord.orderStatus     = oo.value(QStringLiteral("OrderStatus")).toString().trimmed();
            ord.purchaseDateUtc = QDateTime::fromString(
                oo.value(QStringLiteral("PurchaseDate")).toString().trimmed(), Qt::ISODate).toUTC();
            ord.buyerEmail      = oo.value(QStringLiteral("BuyerInfo")).toObject()
                                    .value(QStringLiteral("BuyerEmail")).toString().trimmed();
            rawOrders.append(std::move(ord));
        }

        nextToken = payload.value(QStringLiteral("NextToken")).toString().trimmed();
        if (nextToken.isEmpty() || ordersArr.isEmpty())
            break;
    }

    // 2. For each MFN order, fetch line items via GET /orders/v0/orders/{orderId}/orderItems
    for (int i = 0; i < rawOrders.size(); ++i) {
        if (readCancelled())
            co_return;

        FbmOrder &ord = rawOrders[i];
        if (onProgress) {
            onProgress(QStringLiteral("  Fetching items for Amazon order %1 (%2/%3)…")
                           .arg(ord.amazonOrderId).arg(i + 1).arg(rawOrders.size()));
        }

        QString itemNextToken;
        for (int ipage = 0; ipage < 10; ++ipage) {
            QUrl url(QStringLiteral("https://%1/orders/v0/orders/%2/orderItems")
                         .arg(host, QString::fromUtf8(QUrl::toPercentEncoding(ord.amazonOrderId))));
            if (!itemNextToken.isEmpty()) {
                QUrlQuery q;
                q.addQueryItem(QStringLiteral("NextToken"), itemNextToken);
                url.setQuery(q);
            }

            QJsonObject itemPayload;
            bool ok = false;
            for (int attempt = 0; attempt < 5; ++attempt) {
                QNetworkRequest req(url);
                req.setRawHeader("x-amz-access-token", token.toUtf8());
                req.setRawHeader("Accept", "application/json");

                QNetworkReply *reply = _nam()->get(req);
                co_await qCoro(reply).waitForFinished();

                const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                const QByteArray data = reply->readAll();
                reply->deleteLater();

                if (status == 429) {
                    const int delayMs = 2000 << attempt;
                    if (attempt < 4) {
                        QTimer timer;
                        timer.setSingleShot(true);
                        timer.start(delayMs);
                        co_await qCoro(&timer).waitForTimeout();
                        continue;
                    }
                    m_lastError = QStringLiteral("Amazon getOrderItems throttled (429) for %1")
                                      .arg(ord.amazonOrderId);
                    break;
                }

                if (status != 200) {
                    m_lastError = QStringLiteral("Amazon getOrderItems HTTP %1 for %2 — %3")
                                      .arg(status)
                                      .arg(ord.amazonOrderId, QString::fromUtf8(data.left(400)));
                    break;
                }

                itemPayload = QJsonDocument::fromJson(data).object()
                                  .value(QStringLiteral("payload")).toObject();
                ok = true;
                break;
            }
            if (!ok)
                break;

            const QJsonArray itemsArr = itemPayload.value(QStringLiteral("OrderItems")).toArray();
            for (const QJsonValue &iv : itemsArr) {
                const QJsonObject io = iv.toObject();
                FbmOrderItem it;
                it.orderItemId     = io.value(QStringLiteral("OrderItemId")).toString().trimmed();
                it.sellerSku       = io.value(QStringLiteral("SellerSKU")).toString().trimmed();
                it.asin            = io.value(QStringLiteral("ASIN")).toString().trimmed();
                it.title           = io.value(QStringLiteral("Title")).toString().trimmed();
                it.quantityOrdered = io.value(QStringLiteral("QuantityOrdered")).toInt(0);
                it.quantityShipped = io.value(QStringLiteral("QuantityShipped")).toInt(0);
                it.iossNumber      = io.value(QStringLiteral("IossNumber")).toString().trimmed();
                if (!it.orderItemId.isEmpty() && it.quantityOrdered > it.quantityShipped)
                    ord.items.append(std::move(it));
            }

            itemNextToken = itemPayload.value(QStringLiteral("NextToken")).toString().trimmed();
            if (itemNextToken.isEmpty() || itemsArr.isEmpty())
                break;
        }
    }

    *out = std::move(rawOrders);
}

QCoro::Task<void> AmazonInventoryApi::fetchRestrictedDataToken(QJsonArray restrictedResources,
                                                               QString *rdtOut)
{
    if (rdtOut) rdtOut->clear();
    m_lastError.clear();
    if (!rdtOut || restrictedResources.isEmpty())
        co_return;

    QString token;
    co_await _getAccessToken(&token);
    if (token.isEmpty()) {
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("No LWA access token available");
        co_return;
    }

    const QString host = endpointForMarketplace(m_marketplaceId);
    QUrl url(QStringLiteral("https://%1/tokens/2021-03-01/restrictedDataToken").arg(host));
    const QJsonObject bodyObj{
        {QStringLiteral("restrictedResources"), restrictedResources},
    };
    const QByteArray body = QJsonDocument(bodyObj).toJson(QJsonDocument::Compact);

    for (int attempt = 0; attempt < 5; ++attempt) {
        QNetworkRequest req(url);
        req.setRawHeader("x-amz-access-token", token.toUtf8());
        req.setRawHeader("Accept", "application/json");
        req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));

        QNetworkReply *reply = _nam()->post(req, body);
        co_await qCoro(reply).waitForFinished();

        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        reply->deleteLater();

        if (status == 429) {
            const int delayMs = 2000 << attempt;
            if (attempt < 4) {
                QTimer timer;
                timer.setSingleShot(true);
                timer.start(delayMs);
                co_await qCoro(&timer).waitForTimeout();
                continue;
            }
            m_lastError = QStringLiteral("Amazon RDT throttled (429)");
            co_return;
        }

        if (status != 200) {
            m_lastError = QStringLiteral("Amazon RDT HTTP %1 — %2")
                              .arg(status)
                              .arg(QString::fromUtf8(data.left(500)));
            co_return;
        }

        const QJsonObject obj = QJsonDocument::fromJson(data).object();
        *rdtOut = obj.value(QStringLiteral("restrictedDataToken")).toString().trimmed();
        if (rdtOut->isEmpty())
            m_lastError = QStringLiteral("Amazon RDT response did not contain restrictedDataToken.");
        co_return;
    }
}

QCoro::Task<void> AmazonInventoryApi::fetchFbmOrderAddress(QString amazonOrderId,
                                                           FbmOrderAddress *addressOut,
                                                           QString *buyerEmailOut)
{
    if (addressOut) *addressOut = FbmOrderAddress{};
    if (buyerEmailOut) buyerEmailOut->clear();
    m_lastError.clear();

    const QString oid = amazonOrderId.trimmed();
    if (oid.isEmpty() || !addressOut)
        co_return;

    const QString host = endpointForMarketplace(m_marketplaceId);
    const QString addrPath = QStringLiteral("/orders/v0/orders/%1/address").arg(oid);
    const QString buyerPath = QStringLiteral("/orders/v0/orders/%1/buyerInfo").arg(oid);

    // 1. Obtain RDT for address (+ buyerInfo when caller wants email)
    QString rdt;
    QString rdtError;
    if (buyerEmailOut) {
        QJsonArray resources{
            QJsonObject{{QStringLiteral("method"), QStringLiteral("GET")}, {QStringLiteral("path"), addrPath}},
            QJsonObject{{QStringLiteral("method"), QStringLiteral("GET")}, {QStringLiteral("path"), buyerPath}},
        };
        co_await fetchRestrictedDataToken(resources, &rdt);
        if (rdt.isEmpty())
            rdtError = m_lastError;
    }
    if (rdt.isEmpty()) {
        QJsonArray addrOnly{
            QJsonObject{{QStringLiteral("method"), QStringLiteral("GET")}, {QStringLiteral("path"), addrPath}},
        };
        co_await fetchRestrictedDataToken(addrOnly, &rdt);
        if (rdt.isEmpty())
            rdtError = m_lastError;
    }

    QString authToken = rdt;
    if (authToken.isEmpty()) {
        // Fallback to standard LWA token (Amazon may still return city/postal/country
        // or 403 if Direct-to-Consumer Shipping PII role is missing).
        co_await _getAccessToken(&authToken);
        if (authToken.isEmpty()) {
            if (m_lastError.isEmpty())
                m_lastError = !rdtError.isEmpty() ? rdtError : QStringLiteral("No LWA access token available");
            co_return;
        }
    }

    // 2. GET /orders/v0/orders/{orderId}/address
    m_lastError.clear();
    QUrl addrUrl(QStringLiteral("https://%1%2").arg(host, addrPath));
    for (int attempt = 0; attempt < 5; ++attempt) {
        QNetworkRequest req(addrUrl);
        req.setRawHeader("x-amz-access-token", authToken.toUtf8());
        req.setRawHeader("Accept", "application/json");

        QNetworkReply *reply = _nam()->get(req);
        co_await qCoro(reply).waitForFinished();

        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        reply->deleteLater();

        if (status == 429) {
            const int delayMs = 2000 << attempt;
            if (attempt < 4) {
                QTimer timer;
                timer.setSingleShot(true);
                timer.start(delayMs);
                co_await qCoro(&timer).waitForTimeout();
                continue;
            }
            m_lastError = QStringLiteral("Amazon getOrderAddress throttled (429)");
            co_return;
        }

        if (status != 200) {
            m_lastError = QStringLiteral("Amazon getOrderAddress HTTP %1 — %2")
                              .arg(status)
                              .arg(QString::fromUtf8(data.left(500)));
            if (!rdtError.isEmpty())
                m_lastError += QStringLiteral(" (RDT error: %1)").arg(rdtError);
            co_return;
        }

        const QJsonObject addr = QJsonDocument::fromJson(data).object()
                                     .value(QStringLiteral("payload")).toObject()
                                     .value(QStringLiteral("ShippingAddress")).toObject();
        addressOut->name          = addr.value(QStringLiteral("Name")).toString().trimmed();
        addressOut->addressLine1  = addr.value(QStringLiteral("AddressLine1")).toString().trimmed();
        QString line2             = addr.value(QStringLiteral("AddressLine2")).toString().trimmed();
        const QString line3       = addr.value(QStringLiteral("AddressLine3")).toString().trimmed();
        if (!line3.isEmpty())
            line2 = line2.isEmpty() ? line3 : (line2 + QStringLiteral(", ") + line3);
        addressOut->addressLine2  = line2;
        addressOut->city          = addr.value(QStringLiteral("City")).toString().trimmed();
        addressOut->stateOrRegion = addr.value(QStringLiteral("StateOrRegion")).toString().trimmed();
        addressOut->postalCode    = addr.value(QStringLiteral("PostalCode")).toString().trimmed();
        addressOut->countryCode   = addr.value(QStringLiteral("CountryCode")).toString().trimmed();
        addressOut->phone         = addr.value(QStringLiteral("Phone")).toString().trimmed();

        if (addressOut->name.isEmpty() || addressOut->addressLine1.isEmpty()) {
            m_lastError = QStringLiteral(
                "Amazon redacted recipient Name/AddressLine1 for order %1. "
                "Your SP-API app needs the 'Direct-to-Consumer Shipping' (PII) role and a fresh RDT/refresh token.%2")
                              .arg(oid, rdtError.isEmpty() ? QString()
                                                           : QStringLiteral(" [RDT: %1]").arg(rdtError));
            co_return;
        }
        break;
    }

    // 3. Best-effort phone fallback via Orders API v2026-01-01 (when v0 omitted Phone)
    if (addressOut->phone.isEmpty()) {
        QString lwaToken;
        co_await _getAccessToken(&lwaToken);
        if (!lwaToken.isEmpty()) {
            QUrl v26Url(QStringLiteral("https://%1/orders/2026-01-01/orders/%2?includedData=RECIPIENT")
                            .arg(host, QString::fromUtf8(QUrl::toPercentEncoding(oid))));
            QNetworkRequest req(v26Url);
            req.setRawHeader("x-amz-access-token", lwaToken.toUtf8());
            req.setRawHeader("Accept", "application/json");
            QNetworkReply *reply = _nam()->get(req);
            co_await qCoro(reply).waitForFinished();
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray data = reply->readAll();
            reply->deleteLater();
            if (status == 200) {
                const QJsonObject delivery = QJsonDocument::fromJson(data).object()
                                                 .value(QStringLiteral("order")).toObject()
                                                 .value(QStringLiteral("recipient")).toObject()
                                                 .value(QStringLiteral("deliveryAddress")).toObject();
                const QString v26Phone = delivery.value(QStringLiteral("phone")).toString().trimmed();
                if (!v26Phone.isEmpty())
                    addressOut->phone = v26Phone;
            }
        }
    }

    // 4. Best-effort buyer email (non-fatal)
    if (buyerEmailOut && !rdt.isEmpty()) {
        QUrl buyerUrl(QStringLiteral("https://%1%2").arg(host, buyerPath));
        QNetworkRequest req(buyerUrl);
        req.setRawHeader("x-amz-access-token", rdt.toUtf8());
        req.setRawHeader("Accept", "application/json");
        QNetworkReply *reply = _nam()->get(req);
        co_await qCoro(reply).waitForFinished();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        reply->deleteLater();
        if (status == 200) {
            const QJsonObject payload = QJsonDocument::fromJson(data).object()
                                            .value(QStringLiteral("payload")).toObject();
            *buyerEmailOut = payload.value(QStringLiteral("BuyerEmail")).toString().trimmed();
        }
    }
}

QCoro::Task<void> AmazonInventoryApi::confirmFbmShipment(
    QString amazonOrderId,
    QString marketplaceId,
    QString packageReferenceId,
    QString carrierCode,
    QString carrierName,
    QString shippingMethod,
    QString trackingNumber,
    QDateTime shipDateUtc,
    QList<ShipmentConfirmItem> items,
    bool *okOut)
{
    if (okOut) *okOut = false;
    m_lastError.clear();

    const QString oid = amazonOrderId.trimmed();
    if (oid.isEmpty() || marketplaceId.trimmed().isEmpty() || trackingNumber.trimmed().isEmpty() || items.isEmpty()) {
        m_lastError = QStringLiteral("Missing required parameters for Amazon confirmShipment.");
        co_return;
    }

    QString token;
    co_await _getAccessToken(&token);
    if (token.isEmpty()) {
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("No LWA access token available");
        co_return;
    }

    const QString host = endpointForMarketplace(marketplaceId);
    QUrl url(QStringLiteral("https://%1/orders/v0/orders/%2/shipmentConfirmation")
                 .arg(host, QString::fromUtf8(QUrl::toPercentEncoding(oid))));
    const QJsonObject payload = buildConfirmShipmentPayload(
        marketplaceId, packageReferenceId, carrierCode, carrierName,
        shippingMethod, trackingNumber, shipDateUtc, items);
    const QByteArray body = QJsonDocument(payload).toJson(QJsonDocument::Compact);

    for (int attempt = 0; attempt < 5; ++attempt) {
        QNetworkRequest req(url);
        req.setRawHeader("x-amz-access-token", token.toUtf8());
        req.setRawHeader("Accept", "application/json");
        req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));

        QNetworkReply *reply = _nam()->post(req, body);
        co_await qCoro(reply).waitForFinished();

        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        reply->deleteLater();

        if (status == 429) {
            const int delayMs = 2000 << attempt;
            if (attempt < 4) {
                QTimer timer;
                timer.setSingleShot(true);
                timer.start(delayMs);
                co_await qCoro(&timer).waitForTimeout();
                continue;
            }
            m_lastError = QStringLiteral("Amazon confirmShipment throttled (429) for %1").arg(oid);
            co_return;
        }

        if (status != 204 && status != 200) {
            m_lastError = QStringLiteral("Amazon confirmShipment HTTP %1 for %2 — %3")
                              .arg(status).arg(oid, QString::fromUtf8(data.left(600)));
            co_return;
        }

        if (okOut) *okOut = true;
        co_return;
    }
}
