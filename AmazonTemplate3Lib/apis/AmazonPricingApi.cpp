// GCC 13 ICE workaround: coroutines with non-trivially-destructible frame locals
// miscompile at -O2/-O3.
#pragma GCC optimize("O1")
#include "AmazonPricingApi.h"
#include "ReadRequestControl.h"
#include "pricing/AmazonDataCache.h"

#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QDebug>
#include <QtMath>
#include <cmath>

#include <QCoro/QCoroNetworkReply>
#include <QCoro/QCoroTimer>

// ---------------------------------------------------------------------------
// Routing helpers
// ---------------------------------------------------------------------------

QString AmazonPricingApi::endpointForMarketplace(const QString &marketplaceId)
{
    static const QStringList naIds = {
        "ATVPDKIKX0ER", "ATVPDKIKX0DER",
        "A2EUQ1WTGCTBG2", "A1AM78C64UM0Y8", "A2Q3Y263D00KWC",
    };
    if (marketplaceId == QLatin1String("A1VC38T7YXB528"))
        return QStringLiteral("sellingpartnerapi-fe.amazon.com");
    return naIds.contains(marketplaceId)
        ? QStringLiteral("sellingpartnerapi-na.amazon.com")
        : QStringLiteral("sellingpartnerapi-eu.amazon.com");
}

QString AmazonPricingApi::lwaRegionForMarketplace(const QString &marketplaceId)
{
    static const QStringList naIds = {
        "ATVPDKIKX0ER", "ATVPDKIKX0DER",
        "A2EUQ1WTGCTBG2", "A1AM78C64UM0Y8", "A2Q3Y263D00KWC",
    };
    if (marketplaceId == QLatin1String("A1VC38T7YXB528")) return QStringLiteral("JP");
    if (marketplaceId == QLatin1String("A2VIGQ35RCS4UG")) return QStringLiteral("AE");
    if (marketplaceId == QLatin1String("A17E79C6D8DWNP")) return QStringLiteral("SA");
    return naIds.contains(marketplaceId) ? QStringLiteral("NA") : QStringLiteral("EU");
}

QString AmazonPricingApi::sellerIdForMarketplace(const QString &marketplaceId) const
{
    const QString reg = lwaRegionForMarketplace(marketplaceId);
    if (reg == QLatin1String("NA")) return m_sellerIdNa;
    if (reg == QLatin1String("JP")) return m_sellerIdJp;
    if (reg == QLatin1String("AE")) return m_sellerIdAe;
    if (reg == QLatin1String("SA")) return m_sellerIdSa;
    return m_sellerIdEu;
}

void AmazonPricingApi::setMiddleEastCredentials(const QString &lwaRefreshTokenAe,
                                                const QString &sellerIdAe,
                                                const QString &lwaRefreshTokenSa,
                                                const QString &sellerIdSa)
{
    m_lwaRefreshTokenAe = lwaRefreshTokenAe;
    m_sellerIdAe        = sellerIdAe;
    m_lwaRefreshTokenSa = lwaRefreshTokenSa;
    m_sellerIdSa        = sellerIdSa;
    m_accessTokenAe.clear();
    m_accessTokenExpiryAe = QDateTime();
    m_accessTokenSa.clear();
    m_accessTokenExpirySa = QDateTime();
}

void AmazonPricingApi::setJapanCredentials(const QString &lwaRefreshTokenJp,
                                           const QString &sellerIdJp)
{
    m_lwaRefreshTokenJp = lwaRefreshTokenJp;
    m_sellerIdJp        = sellerIdJp;
    m_accessTokenJp.clear();
    m_accessTokenExpiryJp = QDateTime();
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

AmazonPricingApi::AmazonPricingApi(const QString &lwaClientId,
                                   const QString &lwaClientSecret,
                                   const QString &lwaRefreshTokenEu,
                                   const QString &lwaRefreshTokenNa,
                                   const QString &sellerIdEu,
                                   const QString &sellerIdNa,
                                   QObject *parent)
    : QObject(parent)
    , m_lwaClientId(lwaClientId)
    , m_lwaClientSecret(lwaClientSecret)
    , m_lwaRefreshTokenEu(lwaRefreshTokenEu)
    , m_lwaRefreshTokenNa(lwaRefreshTokenNa)
    , m_sellerIdEu(sellerIdEu)
    , m_sellerIdNa(sellerIdNa)
{
    m_rateClock.start();
}

void AmazonPricingApi::setMinIntervalMsForTests(int ms)
{
    m_minIntervalMs = qMax(0, ms);
    m_spacingMsEu = m_minIntervalMs;
    m_spacingMsNa = m_minIntervalMs;
    m_spacingMsJp = m_minIntervalMs;
    m_nextReqMsEu = 0;
    m_nextReqMsNa = 0;
    m_nextReqMsJp = 0;
}

QNetworkAccessManager *AmazonPricingApi::_nam()
{
    if (!m_nam) {
        m_nam = new QNetworkAccessManager(this);
        m_nam->setTransferTimeout(30'000);
    }
    return m_nam;
}

// ---------------------------------------------------------------------------
// LWA token (EU/NA dual-region, same pattern as AmazonWarningsApi)
// ---------------------------------------------------------------------------

QCoro::Task<void> AmazonPricingApi::_getAccessToken(QString lwaRegion, QString *out)
{
    const bool isNa = (lwaRegion == QLatin1String("NA"));
    const bool isJp = (lwaRegion == QLatin1String("JP"));
    const bool isAe = (lwaRegion == QLatin1String("AE"));
    const bool isSa = (lwaRegion == QLatin1String("SA"));
    QString   *const pToken   = isNa ? &m_accessTokenNa
                              : isJp ? &m_accessTokenJp
                              : isAe ? &m_accessTokenAe
                              : isSa ? &m_accessTokenSa : &m_accessTokenEu;
    QDateTime *const pExpiry  = isNa ? &m_accessTokenExpiryNa
                              : isJp ? &m_accessTokenExpiryJp
                              : isAe ? &m_accessTokenExpiryAe
                              : isSa ? &m_accessTokenExpirySa : &m_accessTokenExpiryEu;
    const QString *const pRefresh = isNa ? &m_lwaRefreshTokenNa
                                  : isJp ? &m_lwaRefreshTokenJp
                                  : isAe ? &m_lwaRefreshTokenAe
                                  : isSa ? &m_lwaRefreshTokenSa : &m_lwaRefreshTokenEu;

    if (!pToken->isEmpty() && pExpiry->isValid()
        && QDateTime::currentDateTimeUtc() < *pExpiry) {
        *out = *pToken;
        co_return;
    }

    if (pRefresh->isEmpty()) {
        qDebug() << "AmazonPricingApi: no refresh token for region" << lwaRegion;
        co_return;
    }

    QUrl lwaUrl(QStringLiteral("https://api.amazon.com/auth/o2/token"));
    QNetworkRequest req(lwaUrl);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");

    QUrlQuery body;
    body.addQueryItem("grant_type",    "refresh_token");
    body.addQueryItem("refresh_token", *pRefresh);
    body.addQueryItem("client_id",     m_lwaClientId);
    body.addQueryItem("client_secret", m_lwaClientSecret);
    const QByteArray payload = body.toString(QUrl::FullyEncoded).toUtf8();

    QNetworkReply *reply = _nam()->post(req, payload);
    co_await qCoro(reply).waitForFinished();
    const QByteArray data = reply->readAll();
    reply->deleteLater();

    const QJsonObject obj = QJsonDocument::fromJson(data).object();
    *pToken = obj.value("access_token").toString();
    if (pToken->isEmpty()) {
        const QString errCode = obj.value("error").toString();
        const QString errDesc = obj.value("error_description").toString();
        m_lastError = errDesc.isEmpty() ? errCode : errDesc;
        if (m_lastError.isEmpty())
            m_lastError = QStringLiteral("LWA token exchange failed");
        qWarning() << "AmazonPricingApi: LWA failed for" << lwaRegion
                   << ":" << m_lastError << QString::fromUtf8(data.left(400));
    }
    const int expiresIn = obj.value("expires_in").toInt(3600);
    const int cacheSecs = qMin(expiresIn - 300, 55 * 60);
    *pExpiry = QDateTime::currentDateTimeUtc().addSecs(qMax(cacheSecs, 60));
    *out = *pToken;
}

// ---------------------------------------------------------------------------
// Per-region adaptive rate limiter (EU and NA have independent SP-API quotas)
// ---------------------------------------------------------------------------

static QByteArray rawHeaderCI(QNetworkReply *reply, const QByteArray &name)
{
    const QByteArray lower = name.toLower();
    for (const QByteArray &h : reply->rawHeaderList()) {
        if (h.toLower() == lower)
            return reply->rawHeader(h);
    }
    return {};
}

QCoro::Task<void> AmazonPricingApi::_rateLimit(QString lwaRegion, std::shared_ptr<bool> cancelled)
{
    const bool isNa = (lwaRegion == QLatin1String("NA"));
    const bool isJp = (lwaRegion == QLatin1String("JP"));
    qint64 *const pNext = isNa ? &m_nextReqMsNa : isJp ? &m_nextReqMsJp : &m_nextReqMsEu;
    const int *const pSpacing = isNa ? &m_spacingMsNa : isJp ? &m_spacingMsJp : &m_spacingMsEu;

    while (*pNext > m_rateClock.elapsed() && !(cancelled && *cancelled)) {
        const int waitMs = static_cast<int>(qMin<qint64>(1000, *pNext - m_rateClock.elapsed()));
        co_await AmazonRead::delay(waitMs, cancelled);
    }
    if (cancelled && *cancelled)
        co_return;
    *pNext = m_rateClock.elapsed() + *pSpacing;
}

void AmazonPricingApi::_adaptRateLimit(const QString &lwaRegion, QNetworkReply *reply)
{
    const double rate = rawHeaderCI(reply, "x-amzn-RateLimit-Limit").toDouble();
    if (rate <= 0.0)
        return;
    // Target ~87% of whatever rate Amazon reports (e.g. 5.0 req/s -> 230 ms),
    // bounded below by m_minIntervalMs (default 250 ms = 4 req/s), and able to
    // recover upward when dynamic usage plans return to normal.
    const int targetMs = qMax(m_minIntervalMs, static_cast<int>(qBound(220.0, 1150.0 / rate, 60000.0)));
    if (lwaRegion == QLatin1String("NA"))
        m_spacingMsNa = targetMs;
    else if (lwaRegion == QLatin1String("JP"))
        m_spacingMsJp = targetMs;
    else
        m_spacingMsEu = targetMs;
}

void AmazonPricingApi::_pushCooldown(const QString &lwaRegion, qint64 delayMs)
{
    qint64 &next = (lwaRegion == QLatin1String("NA")) ? m_nextReqMsNa
                 : (lwaRegion == QLatin1String("JP")) ? m_nextReqMsJp : m_nextReqMsEu;
    next = qMax(next, m_rateClock.elapsed() + delayMs);
}

// ---------------------------------------------------------------------------
// fetchListingPrice
// ---------------------------------------------------------------------------

static double parseJsonAmount(const QJsonValue &v)
{
    if (v.isDouble())
        return v.toDouble(-1.0);
    if (v.isString()) {
        bool ok = false;
        const double parsed = v.toString().trimmed().toDouble(&ok);
        return ok && std::isfinite(parsed) ? parsed : -1.0;
    }
    return -1.0;
}

// Parse price and product type from Listings Items API JSON body.
// Price path priority:
//   1. offers[i].price.amount / offers[i].price.listingPrice.amount
//   2. offers[i].listingPrice.amount
//   3. attributes.purchasable_offer[j].our_price[0].schedule[0].value_with_tax
// Reference/list prices are deliberately excluded: they are not current prices.
double AmazonPricingApi::parseListingPrice(const QByteArray &json,
                                           const QString &marketplaceId,
                                           QString *productTypeOut)
{
    return parseListingPrice(QJsonDocument::fromJson(json).object(), marketplaceId, productTypeOut);
}

double AmazonPricingApi::parseListingPrice(const QJsonObject &root,
                                           const QString &marketplaceId,
                                           QString *productTypeOut)
{
    if (productTypeOut) productTypeOut->clear();

    // Product type from summaries
    if (productTypeOut) {
        for (const QJsonValue &sv : root.value("summaries").toArray()) {
            const QJsonObject s = sv.toObject();
            if (s.value("marketplaceId").toString() == marketplaceId) {
                *productTypeOut = s.value("productType").toString();
                break;
            }
        }
    }

    // 1 & 2: offers array
    for (const QJsonValue &v : root.value("offers").toArray()) {
        const QJsonObject offer = v.toObject();
        if (offer.value("marketplaceId").toString() != marketplaceId)
            continue;
        if (offer.value("offerType").toString() == "B2B") continue;
        const double direct = parseJsonAmount(offer.value("price").toObject().value("amount"));
        if (direct > 0.0) return direct;
        {
            const double amt = parseJsonAmount(offer.value("price").toObject()
                                                   .value("listingPrice").toObject()
                                                   .value("amount"));
            if (amt > 0.0) return amt;
        }
        {
            const double amt = parseJsonAmount(offer.value("listingPrice").toObject()
                                                   .value("amount"));
            if (amt > 0.0) return amt;
        }
    }

    // 3: attributes.purchasable_offer
    const QJsonObject attrs = root.value("attributes").toObject();
    for (const QJsonValue &v : attrs.value("purchasable_offer").toArray()) {
        const QJsonObject po = v.toObject();
        if (po.value("marketplace_id").toString() != marketplaceId)
            continue;
        if (!po.value("audience").toString().isEmpty() && po.value("audience").toString() != "ALL") continue;
        const double amt = parseJsonAmount(
            po.value("our_price").toArray().first().toObject()
              .value("schedule").toArray().first().toObject()
              .value("value_with_tax"));
        if (amt > 0.0) return amt;
    }

    return -1.0;
}

// Reads a named schedule-based sub-price (e.g. maximum_seller_allowed_price)
// from attributes.purchasable_offer for the given marketplace. Returns -1.0
// when absent.
static double parsePurchasableSubPrice(const QByteArray &json,
                                       const QString &marketplaceId,
                                       const char *field)
{
    const QJsonObject attrs = QJsonDocument::fromJson(json).object()
                                  .value("attributes").toObject();
    for (const QJsonValue &v : attrs.value("purchasable_offer").toArray()) {
        const QJsonObject po = v.toObject();
        if (po.value("marketplace_id").toString() != marketplaceId)
            continue;
        return parseJsonAmount(po.value(QLatin1String(field)).toArray().first().toObject()
                                 .value("schedule").toArray().first().toObject()
                                 .value("value_with_tax"));
    }
    return -1.0;
}

QCoro::Task<void> AmazonPricingApi::fetchListingPrice(QString marketplaceId, QString sku, double *priceOut,
                                                      bool *existsOut, QString *productTypeOut,
                                                      double *minPriceOut, double *maxPriceOut,
                                                      QJsonObject *listingOut,
                                                      std::shared_ptr<bool> cancelled) {
    if (listingOut)
        *listingOut = {};
    *priceOut = -1.0;
    *existsOut = false;
    if (productTypeOut)
        productTypeOut->clear();
    if (minPriceOut)
        *minPriceOut = -1.0;
    if (maxPriceOut)
        *maxPriceOut = -1.0;
    m_lastError.clear();

    if (cancelled && *cancelled)
        co_return;
    const QString cacheKey = AmazonDataCache::listingKey(marketplaceId, sku);
    if (m_dataCache) {
        const auto record = m_dataCache->read("listing", cacheKey);
        if (AmazonDataCache::fresh(record, 3600, QDateTime::currentSecsSinceEpoch())) {
            const auto cached = record.value("payload").toObject();
            const auto body = cached.value("body").toObject();
            const auto bytes = QJsonDocument(body).toJson(QJsonDocument::Compact);
            *existsOut = cached.value("exists").toBool();
            *priceOut = parseListingPrice(bytes, marketplaceId, productTypeOut);
            if (listingOut)
                *listingOut = body;
            if (minPriceOut)
                *minPriceOut = parsePurchasableSubPrice(bytes, marketplaceId, "minimum_seller_allowed_price");
            if (maxPriceOut)
                *maxPriceOut = parsePurchasableSubPrice(bytes, marketplaceId, "maximum_seller_allowed_price");
            co_return;
        }
    }
    const QString region = lwaRegionForMarketplace(marketplaceId);
    const QString endpoint = endpointForMarketplace(marketplaceId);
    const QString sellerId = sellerIdForMarketplace(marketplaceId);

    if (sellerId.isEmpty()) {
        m_lastError = QStringLiteral("No seller ID for marketplace %1").arg(marketplaceId);
        co_return;
    }

    QString token;
    co_await _getAccessToken(region, &token);
    if (token.isEmpty())
        co_return;

    QUrl url;
    url.setScheme(QStringLiteral("https"));
    url.setHost(endpoint);
    url.setPath(QStringLiteral("/listings/2021-08-01/items/%1/%2").arg(sellerId, sku));

    QUrlQuery query;
    query.addQueryItem(QStringLiteral("marketplaceIds"), marketplaceId);
    query.addQueryItem(QStringLiteral("includedData"), QStringLiteral("offers,attributes,summaries"));
    url.setQuery(query);

    QByteArray body;
    int status = 0;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (cancelled && *cancelled) {
            m_lastError = QStringLiteral("Cancelled");
            co_return;
        }
        co_await _rateLimit(region, cancelled);
        if (cancelled && *cancelled) {
            m_lastError = QStringLiteral("Cancelled");
            co_return;
        }

        QNetworkRequest req(url);
        req.setRawHeader("x-amz-access-token", token.toUtf8());
        req.setRawHeader("accept", "application/json");

        QNetworkReply *reply = _nam()->get(req);
        co_await AmazonRead::wait(reply, cancelled);
        if ((cancelled && *cancelled) || reply->error() == QNetworkReply::OperationCanceledError) {
            m_lastError = cancelled && *cancelled ? QStringLiteral("Cancelled")
                                                  : QStringLiteral("Listing request timed out");
            reply->deleteLater();
            co_return;
        }

        body = reply->readAll();
        status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray retryAfter = rawHeaderCI(reply, "Retry-After");
        _adaptRateLimit(region, reply);
        reply->deleteLater();

        if ((status == 429 || status >= 500 || status == 0) && attempt < 4) {
            qint64 delayMs = (m_minIntervalMs == 0) ? 0 : (1000LL << attempt);
            bool ok = false;
            const qint64 retrySec = retryAfter.toLongLong(&ok);
            if (ok && retrySec > 0 && m_minIntervalMs > 0)
                delayMs = qMax(delayMs, qMin<qint64>(retrySec, 60) * 1000);
            delayMs = qMin<qint64>(delayMs, 60000);
            _pushCooldown(region, delayMs);
            qWarning() << "AmazonPricingApi: HTTP" << status << "for SKU" << sku << "on" << marketplaceId
                       << "— retry" << (attempt + 2) << "/5 in" << delayMs << "ms";
            continue;
        }
        break;
    }

    if (status == 404) {
        if (m_dataCache)
            m_dataCache->write("listing", cacheKey,
                               {{"sku", sku},
                                {"marketplace", marketplaceId},
                                {"exists", false},
                                {"price", -1},
                                {"body", QJsonObject{}}},
                               QDateTime::currentSecsSinceEpoch());
        co_return; // not listed
    }
    if (status != 200) {
        const QJsonObject errObj = QJsonDocument::fromJson(body).object();
        const QJsonArray errs = errObj.value(QStringLiteral("errors")).toArray();
        const QString detail = !errs.isEmpty()
                                   ? errs.first().toObject().value(QStringLiteral("message")).toString()
                                   : QString::fromUtf8(body.left(200));
        m_lastError = detail.isEmpty()
                          ? QStringLiteral("HTTP %1 for SKU %2 on %3").arg(status).arg(sku, marketplaceId)
                          : QStringLiteral("HTTP %1 for SKU %2 on %3: %4").arg(status).arg(sku, marketplaceId, detail);
        qWarning() << "AmazonPricingApi:" << m_lastError;
        co_return;
    }

    *existsOut = true;
    const QJsonObject parsedRoot = QJsonDocument::fromJson(body).object();
    if (listingOut)
        *listingOut = parsedRoot;
    *priceOut = parseListingPrice(body, marketplaceId, productTypeOut);
    if (m_dataCache)
        m_dataCache->write("listing", cacheKey,
                           {{"sku", sku},
                            {"marketplace", marketplaceId},
                            {"exists", true},
                            {"price", *priceOut},
                            {"body", parsedRoot}},
                           QDateTime::currentSecsSinceEpoch());
    if (minPriceOut)
        *minPriceOut = parsePurchasableSubPrice(body, marketplaceId, "minimum_seller_allowed_price");
    if (maxPriceOut)
        *maxPriceOut = parsePurchasableSubPrice(body, marketplaceId, "maximum_seller_allowed_price");
}

// ---------------------------------------------------------------------------
// fetchListingsBatch — searchListingsItems (up to 20 SKUs × multi-marketplace)
// ---------------------------------------------------------------------------

QJsonObject AmazonPricingApi::filterItemForMarketplace(const QJsonObject &item,
                                                       const QString &marketplaceId,
                                                       bool *existsOut)
{
    QJsonArray summaries;
    for (const QJsonValue &v : item.value(QStringLiteral("summaries")).toArray()) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("marketplaceId")).toString() == marketplaceId)
            summaries.append(o);
    }

    QJsonArray offers;
    for (const QJsonValue &v : item.value(QStringLiteral("offers")).toArray()) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("marketplaceId")).toString() == marketplaceId)
            offers.append(o);
    }

    bool hasMarketplaceAttr = false;
    QJsonObject filteredAttrs;
    const QJsonObject attrs = item.value(QStringLiteral("attributes")).toObject();
    for (auto it = attrs.begin(); it != attrs.end(); ++it) {
        if (!it.value().isArray()) {
            filteredAttrs.insert(it.key(), it.value());
            continue;
        }
        QJsonArray kept;
        for (const QJsonValue &entryVal : it.value().toArray()) {
            if (!entryVal.isObject()) {
                kept.append(entryVal);
                continue;
            }
            const QJsonObject entry = entryVal.toObject();
            const QString mp = entry.value(QStringLiteral("marketplace_id")).toString();
            if (mp.isEmpty() || mp == marketplaceId) {
                kept.append(entry);
                if (mp == marketplaceId)
                    hasMarketplaceAttr = true;
            }
        }
        if (!kept.isEmpty())
            filteredAttrs.insert(it.key(), kept);
    }

    const bool exists = !summaries.isEmpty() || !offers.isEmpty() || hasMarketplaceAttr;
    if (existsOut)
        *existsOut = exists;
    if (!exists)
        return {};

    QJsonObject result;
    if (item.contains(QStringLiteral("sku")))
        result.insert(QStringLiteral("sku"), item.value(QStringLiteral("sku")));
    result.insert(QStringLiteral("summaries"), summaries);
    result.insert(QStringLiteral("offers"), offers);
    result.insert(QStringLiteral("attributes"), filteredAttrs);
    return result;
}

QCoro::Task<void> AmazonPricingApi::fetchListingsBatch(
    QStringList marketplaceIds, QStringList skus,
    QHash<QString, QHash<QString, BatchListingResult>> *out,
    std::shared_ptr<bool> cancelled,
    std::function<void(const QString &)> log)
{
    out->clear();
    m_lastError.clear();
    if (marketplaceIds.isEmpty() || skus.isEmpty() || (cancelled && *cancelled))
        co_return;

    const QString primaryMp = marketplaceIds.first();
    const QString region = lwaRegionForMarketplace(primaryMp);
    const QString endpoint = endpointForMarketplace(primaryMp);
    const QString sellerId = sellerIdForMarketplace(primaryMp);
    if (sellerId.isEmpty()) {
        m_lastError = QStringLiteral("No seller ID for marketplace %1").arg(primaryMp);
        co_return;
    }

    // Separate SKUs that cannot safely be passed in comma-delimited `identifiers`.
    QStringList singleOnly;
    QList<QStringList> chunks;
    QStringList currentChunk;
    int currentEncodedLen = 0;
    for (const QString &sku : skus) {
        if (sku.isEmpty())
            continue;
        if (sku.contains(QLatin1Char(','))) {
            singleOnly.append(sku);
            continue;
        }
        const int encodedLen = QUrl::toPercentEncoding(sku).size() + 1;
        if (!currentChunk.isEmpty() && (currentChunk.size() >= 20 || currentEncodedLen + encodedLen > 1600)) {
            chunks.append(currentChunk);
            currentChunk.clear();
            currentEncodedLen = 0;
        }
        currentChunk.append(sku);
        currentEncodedLen += encodedLen;
    }
    if (!currentChunk.isEmpty())
        chunks.append(currentChunk);

    const QString mpParam = marketplaceIds.join(QLatin1Char(','));

    for (const QStringList &chunk : chunks) {
        if (cancelled && *cancelled)
            co_return;

        QString token;
        co_await _getAccessToken(region, &token);
        if (token.isEmpty())
            co_return;

        QString nextToken;
        bool batchOk = true;
        QHash<QString, QJsonObject> itemsBySku;
        int pageGuard = 0;

        do {
            if (cancelled && *cancelled)
                co_return;
            if (++pageGuard > 10)
                break;

            QUrl url;
            url.setScheme(QStringLiteral("https"));
            url.setHost(endpoint);
            url.setPath(QStringLiteral("/listings/2021-08-01/items/%1").arg(sellerId));

            QUrlQuery query;
            query.addQueryItem(QStringLiteral("marketplaceIds"), mpParam);
            query.addQueryItem(QStringLiteral("identifiers"), chunk.join(QLatin1Char(',')));
            query.addQueryItem(QStringLiteral("identifiersType"), QStringLiteral("SKU"));
            query.addQueryItem(QStringLiteral("pageSize"), QStringLiteral("20"));
            query.addQueryItem(QStringLiteral("includedData"), QStringLiteral("offers,attributes,summaries"));
            if (!nextToken.isEmpty())
                query.addQueryItem(QStringLiteral("pageToken"), nextToken);
            url.setQuery(query);

            QByteArray body;
            int status = 0;
            for (int attempt = 0; attempt < 5; ++attempt) {
                if (cancelled && *cancelled)
                    co_return;
                co_await _rateLimit(region, cancelled);
                if (cancelled && *cancelled)
                    co_return;

                QNetworkRequest req(url);
                req.setRawHeader("x-amz-access-token", token.toUtf8());
                req.setRawHeader("accept", "application/json");

                QNetworkReply *reply = _nam()->get(req);
                co_await AmazonRead::wait(reply, cancelled);
                if ((cancelled && *cancelled) || reply->error() == QNetworkReply::OperationCanceledError) {
                    m_lastError = cancelled && *cancelled ? QStringLiteral("Cancelled")
                                                          : QStringLiteral("Listing batch request timed out");
                    reply->deleteLater();
                    if (cancelled && *cancelled)
                        co_return;
                    status = 0;
                    break;
                }

                body = reply->readAll();
                status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                const QByteArray retryAfter = rawHeaderCI(reply, "Retry-After");
                _adaptRateLimit(region, reply);
                reply->deleteLater();

                if ((status == 429 || status >= 500 || status == 0) && attempt < 4) {
                    qint64 delayMs = (m_minIntervalMs == 0) ? 0 : (1000LL << attempt);
                    bool ok = false;
                    const qint64 retrySec = retryAfter.toLongLong(&ok);
                    if (ok && retrySec > 0 && m_minIntervalMs > 0)
                        delayMs = qMax(delayMs, qMin<qint64>(retrySec, 60) * 1000);
                    delayMs = qMin<qint64>(delayMs, 60000);
                    _pushCooldown(region, delayMs);
                    if (log)
                        log(QStringLiteral("Listings batch throttled (HTTP %1); retry %2/5 in %3s")
                                .arg(status).arg(attempt + 2).arg((delayMs + 999) / 1000));
                    continue;
                }
                break;
            }

            if (status != 200) {
                batchOk = false;
                const QJsonObject errObj = QJsonDocument::fromJson(body).object();
                const QJsonArray errs = errObj.value(QStringLiteral("errors")).toArray();
                const QString detail = !errs.isEmpty()
                                           ? errs.first().toObject().value(QStringLiteral("message")).toString()
                                           : QString::fromUtf8(body.left(200));
                m_lastError = detail.isEmpty()
                                  ? QStringLiteral("Listings batch HTTP %1; falling back to single-SKU reads").arg(status)
                                  : QStringLiteral("Listings batch HTTP %1 (%2); falling back to single-SKU reads")
                                        .arg(status)
                                        .arg(detail);
                if (log)
                    log(m_lastError);
                break;
            }

            const QJsonObject root = QJsonDocument::fromJson(body).object();
            for (const QJsonValue &iv : root.value(QStringLiteral("items")).toArray()) {
                const QJsonObject item = iv.toObject();
                const QString itemSku = item.value(QStringLiteral("sku")).toString();
                if (!itemSku.isEmpty())
                    itemsBySku.insert(itemSku, item);
            }
            nextToken = root.value(QStringLiteral("pagination")).toObject()
                            .value(QStringLiteral("nextToken")).toString();
        } while (!nextToken.isEmpty());

        if (!batchOk) {
            // Safe fallback: query every SKU in this chunk individually so no price is dropped.
            for (const QString &sku : chunk)
                singleOnly.append(sku);
            continue;
        }

        m_lastError.clear();
        for (const QString &sku : chunk) {
            const auto itemIt = itemsBySku.constFind(sku);
            for (const QString &mpId : marketplaceIds) {
                BatchListingResult res;
                if (itemIt != itemsBySku.constEnd()) {
                    bool exists = false;
                    res.body = filterItemForMarketplace(itemIt.value(), mpId, &exists);
                    res.exists = exists;
                    if (exists) {
                        res.price = parseListingPrice(res.body, mpId);
                    }
                }
                (*out)[sku][mpId] = std::move(res);
            }
        }
    }

    // Fallback for comma-containing SKUs and any chunk that failed batch lookup.
    // Abort early if the marketplace rejects single-SKU calls with HTTP 400/401/403 (e.g.
    // mismatched sellerId or unauthorized region) instead of hammering all remaining SKUs.
    int consecutiveFatalClientErrors = 0;
    for (const QString &sku : singleOnly) {
        for (const QString &mpId : marketplaceIds) {
            if (cancelled && *cancelled)
                co_return;
            double price = -1.0;
            bool exists = false;
            QJsonObject body;
            co_await fetchListingPrice(mpId, sku, &price, &exists, nullptr, nullptr, nullptr, &body, cancelled);
            if (cancelled && *cancelled)
                co_return;
            if (!m_lastError.isEmpty()) {
                if (log)
                    log(m_lastError);
                if (m_lastError.startsWith(QLatin1String("HTTP 400"))
                    || m_lastError.startsWith(QLatin1String("HTTP 401"))
                    || m_lastError.startsWith(QLatin1String("HTTP 403"))) {
                    if (++consecutiveFatalClientErrors >= 2) {
                        if (log)
                            log(QStringLiteral("Aborting remaining single-SKU lookups after repeated %1")
                                    .arg(m_lastError.left(8)));
                        co_return;
                    }
                }
                continue;
            }
            consecutiveFatalClientErrors = 0;
            (*out)[sku][mpId] = BatchListingResult{exists, price, std::move(body)};
        }
    }
}

// ---------------------------------------------------------------------------
// patchListingPrice
// ---------------------------------------------------------------------------

QJsonArray AmazonPricingApi::priceOffers(const QString &marketplaceId, const QString &currency,
    double newPrice, const QJsonArray &existingOffers, QString *error)
{
    if (error) error->clear();
    if (!std::isfinite(newPrice) || newPrice <= 0 || newPrice > 100000000) {
        if (error) *error = QStringLiteral("Invalid price"); return {};
    }
    // Round to 2 decimal places (all currencies we support use cents)
    const double rounded = std::round(newPrice * 100.0) / 100.0;

    const QJsonObject offerValue{
        {QStringLiteral("audience"),       QStringLiteral("ALL")},
        {QStringLiteral("currency"),       currency},
        {QStringLiteral("marketplace_id"), marketplaceId},
        {QStringLiteral("our_price"), QJsonArray{
            QJsonObject{{QStringLiteral("schedule"), QJsonArray{
                QJsonObject{{QStringLiteral("value_with_tax"), rounded}}
            }}}
        }}
    };

    // The new editor passes the freshly read full attribute to preserve sale
    // schedules, B2B offers, and price bounds. Existing callers retain behavior.
    QJsonArray updatedOffers{offerValue};
    if (!existingOffers.isEmpty()) {
        updatedOffers = existingOffers;
        bool found = false;
        for (int i = 0; i < updatedOffers.size(); ++i) {
            auto offer = updatedOffers[i].toObject();
            const QString audience = offer.value("audience").toString();
            if (offer.value("marketplace_id").toString() != marketplaceId || (!audience.isEmpty() && audience != "ALL")) continue;
            if (!offer.value("currency").toString().isEmpty() && offer.value("currency").toString() != currency) {
                if (error) *error = QStringLiteral("Listing currency differs from proposed currency"); return {};
            }
            offer["our_price"] = offerValue.value("our_price");
            offer["currency"] = currency;
            updatedOffers[i] = offer; found = true;
        }
        if (!found) { if (error) *error = QStringLiteral("No B2C purchasable offer to update"); return {}; }
    }
    return updatedOffers;
}

QCoro::Task<void> AmazonPricingApi::patchListingPrice(
    QString marketplaceId, QString sku,
    QString productType, QString currency,
    double newPrice, bool *success, QJsonArray existingOffers, std::shared_ptr<bool> cancelled)
{
    *success = false;
    m_lastError.clear();

    if (productType.isEmpty()) {
        m_lastError = QStringLiteral("Cannot PATCH SKU %1: product type is unknown").arg(sku);
        qWarning() << "AmazonPricingApi:" << m_lastError;
        co_return;
    }

    const QString region   = lwaRegionForMarketplace(marketplaceId);
    const QString endpoint = endpointForMarketplace(marketplaceId);
    const QString sellerId = sellerIdForMarketplace(marketplaceId);

    if (sellerId.isEmpty()) {
        m_lastError = QStringLiteral("No seller ID for marketplace %1").arg(marketplaceId);
        co_return;
    }

    QString token;
    co_await _getAccessToken(region, &token);
    if (token.isEmpty()) co_return;

    co_await _rateLimit(region, cancelled);

    const QJsonArray updatedOffers = priceOffers(marketplaceId,currency,newPrice,existingOffers,&m_lastError);
    if (updatedOffers.isEmpty()) co_return;
    const QJsonObject patchBody{
        {QStringLiteral("productType"), productType},
        {QStringLiteral("patches"), QJsonArray{
            QJsonObject{
                {QStringLiteral("op"),    QStringLiteral("replace")},
                {QStringLiteral("path"),  QStringLiteral("/attributes/purchasable_offer")},
                {QStringLiteral("value"), updatedOffers}
            }
        }}
    };
    const QByteArray jsonBody = QJsonDocument(patchBody).toJson(QJsonDocument::Compact);

    QUrl url;
    url.setScheme(QStringLiteral("https"));
    url.setHost(endpoint);
    url.setPath(QStringLiteral("/listings/2021-08-01/items/%1/%2").arg(sellerId, sku));

    QUrlQuery query;
    query.addQueryItem(QStringLiteral("marketplaceIds"), marketplaceId);
    url.setQuery(query);

    QNetworkRequest req(url);
    req.setRawHeader("x-amz-access-token", token.toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    req.setRawHeader("accept", "application/json");

    qDebug() << "AmazonPricingApi: PATCH" << sku << marketplaceId
             << "price=" << (std::round(newPrice * 100.0) / 100.0) << currency;

    // Cancel may arrive during authentication or rate limiting. Once sent, wait
    // for the response so the audit retains the result of the in-flight write.
    if (cancelled && *cancelled) {
        m_lastError = QStringLiteral("Cancelled before submission");
        co_return;
    }
    QNetworkReply *reply = _nam()->sendCustomRequest(req, "PATCH", jsonBody);
    co_await qCoro(reply).waitForFinished();

    const QByteArray respData = reply->readAll();
    const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    reply->deleteLater();

    qDebug() << "AmazonPricingApi: PATCH response HTTP" << httpStatus
             << QString::fromUtf8(respData.left(400));

    if (httpStatus != 200 && httpStatus != 202) {
        m_lastError = QStringLiteral("HTTP %1").arg(httpStatus);
        const QJsonObject errObj = QJsonDocument::fromJson(respData).object();
        const QString errMsg = errObj.value("message").toString();
        if (!errMsg.isEmpty())
            m_lastError += QStringLiteral(": ") + errMsg;
        co_return;
    }

    // Amazon can return HTTP 200 with "status":"INVALID" on validation failure
    const QJsonObject respObj = QJsonDocument::fromJson(respData).object();
    if (respObj.value("status").toString() == QStringLiteral("INVALID")) {
        const QJsonArray issues = respObj.value("issues").toArray();
        QStringList msgs;
        for (const QJsonValue &iv : issues)
            msgs << iv.toObject().value("message").toString();
        m_lastError = QStringLiteral("INVALID: ") + msgs.join("; ");
        co_return;
    }

    *success = true;
    if (m_dataCache) m_dataCache->invalidate("listing", AmazonDataCache::listingKey(marketplaceId,sku));
}

// ---------------------------------------------------------------------------
// patchListingDiscount — schedule a time-boxed sale price (our_price kept,
// discounted_price added with a start/end schedule).
// ---------------------------------------------------------------------------

QCoro::Task<void> AmazonPricingApi::patchListingDiscount(
    QString marketplaceId, QString sku,
    QString productType, QString currency,
    double listPrice, double discountedPrice,
    QDateTime startAt, QDateTime endAt,
    bool *success)
{
    *success = false;
    m_lastError.clear();

    if (productType.isEmpty()) {
        m_lastError = QStringLiteral("Cannot PATCH SKU %1: product type is unknown").arg(sku);
        qWarning() << "AmazonPricingApi:" << m_lastError;
        co_return;
    }
    if (discountedPrice <= 0.0 || listPrice <= 0.0 || discountedPrice >= listPrice) {
        m_lastError = QStringLiteral("Invalid discount for SKU %1: list=%2 discounted=%3")
            .arg(sku).arg(listPrice).arg(discountedPrice);
        co_return;
    }

    const QString region   = lwaRegionForMarketplace(marketplaceId);
    const QString endpoint = endpointForMarketplace(marketplaceId);
    const QString sellerId = sellerIdForMarketplace(marketplaceId);

    if (sellerId.isEmpty()) {
        m_lastError = QStringLiteral("No seller ID for marketplace %1").arg(marketplaceId);
        co_return;
    }

    QString token;
    co_await _getAccessToken(region, &token);
    if (token.isEmpty()) co_return;

    co_await _rateLimit(region);

    const double roundedList = qRound(listPrice * 100.0) / 100.0;
    const double roundedDisc = qRound(discountedPrice * 100.0) / 100.0;

    // SP-API expects ISO 8601 UTC timestamps for the discount schedule.
    const QString startIso = startAt.toUTC().toString(QStringLiteral("yyyy-MM-ddTHH:mm:ssZ"));
    const QString endIso   = endAt.toUTC().toString(QStringLiteral("yyyy-MM-ddTHH:mm:ssZ"));

    // purchasable_offer is one of the two attributes that support the "merge"
    // op. Per Amazon's docs, a sub-attribute is REMOVED by merging an explicit
    // null (omitting it in a replace does NOT delete it — it is kept). So we
    // merge our_price + discounted_price and set minimum/maximum_seller_allowed_price
    // to null to erase any existing floor/ceiling.
    const QJsonObject offerValue{
        {QStringLiteral("audience"),       QStringLiteral("ALL")},
        {QStringLiteral("currency"),       currency},
        {QStringLiteral("marketplace_id"), marketplaceId},
        {QStringLiteral("our_price"), QJsonArray{
            QJsonObject{{QStringLiteral("schedule"), QJsonArray{
                QJsonObject{{QStringLiteral("value_with_tax"), roundedList}}
            }}}
        }},
        {QStringLiteral("discounted_price"), QJsonArray{
            QJsonObject{{QStringLiteral("schedule"), QJsonArray{
                QJsonObject{
                    {QStringLiteral("value_with_tax"), roundedDisc},
                    {QStringLiteral("start_at"),       startIso},
                    {QStringLiteral("end_at"),         endIso}
                }
            }}}
        }},
        {QStringLiteral("minimum_seller_allowed_price"), QJsonValue(QJsonValue::Null)},
        {QStringLiteral("maximum_seller_allowed_price"), QJsonValue(QJsonValue::Null)},
    };

    const QJsonObject patchBody{
        {QStringLiteral("productType"), productType},
        {QStringLiteral("patches"), QJsonArray{
            QJsonObject{
                {QStringLiteral("op"),    QStringLiteral("merge")},
                {QStringLiteral("path"),  QStringLiteral("/attributes/purchasable_offer")},
                {QStringLiteral("value"), QJsonArray{offerValue}}
            }
        }}
    };
    const QByteArray jsonBody = QJsonDocument(patchBody).toJson(QJsonDocument::Compact);

    QUrl url;
    url.setScheme(QStringLiteral("https"));
    url.setHost(endpoint);
    url.setPath(QStringLiteral("/listings/2021-08-01/items/%1/%2").arg(sellerId, sku));

    QUrlQuery query;
    query.addQueryItem(QStringLiteral("marketplaceIds"), marketplaceId);
    url.setQuery(query);

    QNetworkRequest req(url);
    req.setRawHeader("x-amz-access-token", token.toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    req.setRawHeader("accept", "application/json");

    qDebug() << "AmazonPricingApi: PATCH discount" << sku << marketplaceId
             << "list=" << roundedList << "disc=" << roundedDisc << currency
             << startIso << "→" << endIso;

    QNetworkReply *reply = _nam()->sendCustomRequest(req, "PATCH", jsonBody);
    co_await qCoro(reply).waitForFinished();

    const QByteArray respData = reply->readAll();
    const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    reply->deleteLater();

    qDebug() << "AmazonPricingApi: PATCH discount response HTTP" << httpStatus
             << QString::fromUtf8(respData.left(400));

    // Diagnostic dump so we can inspect exactly what was sent/returned
    // (esp. whether min/max removal was accepted). Attach to Amazon cases.
    {
        const QString dumpPath = QStringLiteral("/tmp/sp-api-discount-%1-%2-%3.txt")
            .arg(sku, marketplaceId,
                 QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")));
        QFile f(dumpPath);
        if (f.open(QIODevice::WriteOnly | QIODevice::Text)) {
            f.write("PATCH ");     f.write(url.toString().toUtf8());          f.write("\n\n");
            f.write("REQUEST BODY:\n"); f.write(jsonBody);                    f.write("\n\n");
            f.write(QStringLiteral("RESPONSE HTTP %1:\n").arg(httpStatus).toUtf8());
            f.write(respData);
            f.close();
            qDebug() << "AmazonPricingApi: discount dump saved to" << dumpPath;
        }
    }

    if (httpStatus != 200 && httpStatus != 202) {
        m_lastError = QStringLiteral("HTTP %1").arg(httpStatus);
        const QJsonObject errObj = QJsonDocument::fromJson(respData).object();
        const QString errMsg = errObj.value("message").toString();
        if (!errMsg.isEmpty())
            m_lastError += QStringLiteral(": ") + errMsg;
        co_return;
    }

    const QJsonObject respObj = QJsonDocument::fromJson(respData).object();
    if (respObj.value("status").toString() == QStringLiteral("INVALID")) {
        const QJsonArray issues = respObj.value("issues").toArray();
        QStringList msgs;
        for (const QJsonValue &iv : issues)
            msgs << iv.toObject().value("message").toString();
        m_lastError = QStringLiteral("INVALID: ") + msgs.join("; ");
        co_return;
    }

    *success = true;
    if (m_dataCache) m_dataCache->invalidate("listing", AmazonDataCache::listingKey(marketplaceId,sku));
}
