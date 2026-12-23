#pragma GCC optimize("O1")
#include "CjDropshippingApi.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSaveFile>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>

#include <QCoro/QCoroNetworkReply>

namespace {

const QString kCjBaseUrl = QStringLiteral("https://developers.cjdropshipping.com");

QDateTime parseCjTimestamp(const QJsonValue &val)
{
    if (val.isString()) {
        const QString s = val.toString().trimmed();
        QDateTime dt = QDateTime::fromString(s, Qt::ISODate);
        if (!dt.isValid())
            dt = QDateTime::fromString(s, QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        if (dt.isValid())
            return dt.toUTC();
    }
    if (val.isDouble()) {
        const qint64 num = static_cast<qint64>(val.toDouble());
        if (num > 1'000'000'000'000LL)
            return QDateTime::fromMSecsSinceEpoch(num, QTimeZone::utc());
        if (num > 1'000'000'000LL)
            return QDateTime::fromSecsSinceEpoch(num, QTimeZone::utc());
    }
    return {};
}

QString firstNonEmptyStr(const QJsonObject &obj, const QStringList &keys)
{
    for (const QString &k : keys) {
        const QJsonValue v = obj.value(k);
        if (v.isString()) {
            const QString s = v.toString().trimmed();
            if (!s.isEmpty()) return s;
        } else if (v.isDouble()) {
            return QString::number(static_cast<qint64>(v.toDouble()));
        }
    }
    return {};
}

int firstInt(const QJsonObject &obj, const QStringList &keys, int fallback = 0)
{
    for (const QString &k : keys) {
        const QJsonValue v = obj.value(k);
        if (v.isDouble())
            return static_cast<int>(v.toDouble());
        if (v.isString()) {
            bool ok = false;
            const int n = v.toString().trimmed().toInt(&ok);
            if (ok) return n;
        }
    }
    return fallback;
}

double firstDouble(const QJsonObject &obj, const QStringList &keys, double fallback = 0.0)
{
    for (const QString &k : keys) {
        const QJsonValue v = obj.value(k);
        if (v.isDouble())
            return v.toDouble();
        if (v.isString()) {
            bool ok = false;
            const double d = v.toString().trimmed().toDouble(&ok);
            if (ok) return d;
        }
    }
    return fallback;
}

QString csvEscape(const QString &s)
{
    if (!s.contains(QLatin1Char(',')) && !s.contains(QLatin1Char('"'))
        && !s.contains(QLatin1Char('\n')) && !s.contains(QLatin1Char('\r'))) {
        return s;
    }
    QString out = s;
    out.replace(QLatin1Char('"'), QStringLiteral("\"\""));
    return QLatin1Char('"') + out + QLatin1Char('"');
}

} // namespace

CjDropshippingApi::CjDropshippingApi(QString apiKey, QObject *parent)
    : QObject(parent)
    , m_apiKey(apiKey.trimmed())
{
}

QNetworkAccessManager *CjDropshippingApi::_nam()
{
    if (m_nam)
        return m_nam;
    if (!m_ownedNam) {
        m_ownedNam = new QNetworkAccessManager(this);
        m_ownedNam->setTransferTimeout(30'000);
    }
    return m_ownedNam;
}

QString CjDropshippingApi::_tokenCachePath() const
{
    if (m_cacheDir.path().isEmpty() || m_cacheDir.path() == QLatin1String("."))
        return {};
    return m_cacheDir.filePath(QStringLiteral("cj_token_cache.json"));
}

void CjDropshippingApi::_loadTokenCache()
{
    if (!m_accessToken.isEmpty())
        return;
    const QString path = _tokenCachePath();
    if (path.isEmpty())
        return;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QJsonObject obj = QJsonDocument::fromJson(f.readAll()).object();
    m_accessToken           = obj.value(QStringLiteral("accessToken")).toString();
    m_accessTokenExpiryUtc  = parseCjTimestamp(obj.value(QStringLiteral("accessTokenExpiryUtc")));
    m_refreshToken          = obj.value(QStringLiteral("refreshToken")).toString();
    m_refreshTokenExpiryUtc = parseCjTimestamp(obj.value(QStringLiteral("refreshTokenExpiryUtc")));
}

void CjDropshippingApi::_saveTokenCache() const
{
    const QString path = _tokenCachePath();
    if (path.isEmpty())
        return;
    QDir().mkpath(m_cacheDir.absolutePath());
    QJsonObject obj;
    obj.insert(QStringLiteral("accessToken"), m_accessToken);
    obj.insert(QStringLiteral("accessTokenExpiryUtc"), m_accessTokenExpiryUtc.toString(Qt::ISODate));
    obj.insert(QStringLiteral("refreshToken"), m_refreshToken);
    obj.insert(QStringLiteral("refreshTokenExpiryUtc"), m_refreshTokenExpiryUtc.toString(Qt::ISODate));
    QSaveFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(QJsonDocument(obj).toJson(QJsonDocument::Compact));
        f.commit();
    }
}

QCoro::Task<void> CjDropshippingApi::_sendJson(QString method,
                                               QString path,
                                               QJsonObject body,
                                               bool requireAuth,
                                               QJsonObject *respOut)
{
    if (respOut) *respOut = {};
    m_lastError.clear();

    QString token;
    if (requireAuth) {
        co_await ensureAccessToken(&token);
        if (token.isEmpty())
            co_return;
    }

    QUrl url(kCjBaseUrl + path);
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    req.setRawHeader("Accept", "application/json");
    if (requireAuth)
        req.setRawHeader("CJ-Access-Token", token.toUtf8());

    QNetworkReply *reply = nullptr;
    if (method == QLatin1String("GET")) {
        reply = _nam()->get(req);
    } else if (method == QLatin1String("DELETE")) {
        reply = _nam()->deleteResource(req);
    } else {
        const QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
        reply = _nam()->post(req, payload);
    }
    co_await qCoro(reply).waitForFinished();

    const QByteArray raw = reply->readAll();
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QNetworkReply::NetworkError netErr = reply->error();
    const QString netErrStr = reply->errorString();
    reply->deleteLater();

    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        m_lastError = QStringLiteral("CJ HTTP %1 (%2): %3")
                          .arg(status)
                          .arg(netErr != QNetworkReply::NoError ? netErrStr : QStringLiteral("invalid JSON"))
                          .arg(QString::fromUtf8(raw.left(300)));
        co_return;
    }

    const QJsonObject root = doc.object();
    const int code = root.value(QStringLiteral("code")).toInt(status);
    const bool ok = root.value(QStringLiteral("result")).toBool(code == 200) && code == 200;
    if (!ok) {
        const QString msg = root.value(QStringLiteral("message")).toString();
        m_lastError = QStringLiteral("CJ API error %1 (HTTP %2): %3")
                          .arg(code).arg(status)
                          .arg(!msg.isEmpty() ? msg : QString::fromUtf8(raw.left(200)));
        co_return;
    }

    if (respOut) *respOut = root;
}

QCoro::Task<void> CjDropshippingApi::ensureAccessToken(QString *tokenOut)
{
    if (tokenOut) tokenOut->clear();
    _loadTokenCache();

    const QDateTime now = QDateTime::currentDateTimeUtc();
    if (!m_accessToken.isEmpty() && m_accessTokenExpiryUtc.isValid()
        && m_accessTokenExpiryUtc > now.addSecs(300)) {
        if (tokenOut) *tokenOut = m_accessToken;
        co_return;
    }

    // Try refreshAccessToken first if we have a valid refresh token.
    if (!m_refreshToken.isEmpty() && m_refreshTokenExpiryUtc.isValid()
        && m_refreshTokenExpiryUtc > now.addSecs(300)) {
        QJsonObject refreshBody;
        refreshBody.insert(QStringLiteral("refreshToken"), m_refreshToken);
        QJsonObject resp;
        co_await _sendJson(QStringLiteral("POST"),
                           QStringLiteral("/api2.0/v1/authentication/refreshAccessToken"),
                           refreshBody, false, &resp);
        const QJsonObject data = resp.value(QStringLiteral("data")).toObject();
        const QString tok = data.value(QStringLiteral("accessToken")).toString().trimmed();
        if (!tok.isEmpty()) {
            m_accessToken           = tok;
            m_accessTokenExpiryUtc  = parseCjTimestamp(data.value(QStringLiteral("accessTokenExpiryDate")));
            if (!m_accessTokenExpiryUtc.isValid())
                m_accessTokenExpiryUtc = now.addDays(14);
            const QString rt = data.value(QStringLiteral("refreshToken")).toString().trimmed();
            if (!rt.isEmpty()) {
                m_refreshToken          = rt;
                m_refreshTokenExpiryUtc = parseCjTimestamp(data.value(QStringLiteral("refreshTokenExpiryDate")));
            }
            _saveTokenCache();
            if (tokenOut) *tokenOut = m_accessToken;
            co_return;
        }
    }

    if (m_apiKey.isEmpty()) {
        m_lastError = QStringLiteral("CJ Dropshipping API key is not configured.");
        co_return;
    }

    QJsonObject authBody;
    authBody.insert(QStringLiteral("apiKey"), m_apiKey);
    QJsonObject resp;
    co_await _sendJson(QStringLiteral("POST"),
                       QStringLiteral("/api2.0/v1/authentication/getAccessToken"),
                       authBody, false, &resp);
    if (!m_lastError.isEmpty())
        co_return;

    const QJsonObject data = resp.value(QStringLiteral("data")).toObject();
    const QString tok = data.value(QStringLiteral("accessToken")).toString().trimmed();
    if (tok.isEmpty()) {
        m_lastError = QStringLiteral("CJ getAccessToken succeeded but returned empty accessToken.");
        co_return;
    }

    m_accessToken           = tok;
    m_accessTokenExpiryUtc  = parseCjTimestamp(data.value(QStringLiteral("accessTokenExpiryDate")));
    if (!m_accessTokenExpiryUtc.isValid())
        m_accessTokenExpiryUtc = now.addDays(14);
    m_refreshToken          = data.value(QStringLiteral("refreshToken")).toString().trimmed();
    m_refreshTokenExpiryUtc = parseCjTimestamp(data.value(QStringLiteral("refreshTokenExpiryDate")));
    if (!m_refreshToken.isEmpty() && !m_refreshTokenExpiryUtc.isValid())
        m_refreshTokenExpiryUtc = now.addDays(170);

    _saveTokenCache();
    if (tokenOut) *tokenOut = m_accessToken;
}

QCoro::Task<void> CjDropshippingApi::fetchWarehouses(QList<Warehouse> *out)
{
    if (out) out->clear();
    QJsonObject resp;
    co_await _sendJson(QStringLiteral("GET"),
                       QStringLiteral("/api2.0/v1/warehouse/list"),
                       {}, true, &resp);
    if (!m_lastError.isEmpty() || !out)
        co_return;

    const QJsonValue dataVal = resp.value(QStringLiteral("data"));
    QJsonArray arr;
    if (dataVal.isArray())
        arr = dataVal.toArray();
    else if (dataVal.isObject())
        arr = dataVal.toObject().value(QStringLiteral("list")).toArray();

    for (const QJsonValue &v : arr) {
        const QJsonObject o = v.toObject();
        Warehouse w;
        w.storageId   = firstNonEmptyStr(o, {QStringLiteral("storageId"), QStringLiteral("id"),
                                             QStringLiteral("warehouseId"), QStringLiteral("areaId")});
        w.name        = firstNonEmptyStr(o, {QStringLiteral("name"), QStringLiteral("warehouseName"),
                                             QStringLiteral("areaEn"), QStringLiteral("storageName")});
        w.countryCode = firstNonEmptyStr(o, {QStringLiteral("countryCode"), QStringLiteral("country")});
        if (!w.storageId.isEmpty())
            out->append(w);
    }
}

QCoro::Task<void> CjDropshippingApi::fetchVariantsBySpu(QString spuOrPid, QList<Variant> *out)
{
    if (out) out->clear();
    const QString cleaned = spuOrPid.trimmed();
    if (cleaned.isEmpty() || !out)
        co_return;

    // Query product/query first (works with productSku like CJNS2564799 or pid).
    QUrlQuery q;
    const bool looksLikeUuid = cleaned.contains(QLatin1Char('-')) && cleaned.size() >= 32;
    q.addQueryItem(looksLikeUuid ? QStringLiteral("pid") : QStringLiteral("productSku"), cleaned);

    QJsonObject resp;
    co_await _sendJson(QStringLiteral("GET"),
                       QStringLiteral("/api2.0/v1/product/query?") + q.toString(QUrl::FullyEncoded),
                       {}, true, &resp);
    if (!m_lastError.isEmpty())
        co_return;

    const QJsonObject data = resp.value(QStringLiteral("data")).toObject();
    const QString pid = firstNonEmptyStr(data, {QStringLiteral("pid")});
    QJsonArray varArr = data.value(QStringLiteral("variants")).toArray();

    // Fall back to /product/variant/query?pid=... if product/query omitted variants.
    if (varArr.isEmpty() && !pid.isEmpty()) {
        QUrlQuery vq;
        vq.addQueryItem(QStringLiteral("pid"), pid);
        QJsonObject vResp;
        co_await _sendJson(QStringLiteral("GET"),
                           QStringLiteral("/api2.0/v1/product/variant/query?") + vq.toString(QUrl::FullyEncoded),
                           {}, true, &vResp);
        if (m_lastError.isEmpty()) {
            const QJsonValue dv = vResp.value(QStringLiteral("data"));
            if (dv.isArray())
                varArr = dv.toArray();
        }
    }

    for (const QJsonValue &v : varArr) {
        const QJsonObject o = v.toObject();
        Variant var;
        var.vid         = firstNonEmptyStr(o, {QStringLiteral("vid"), QStringLiteral("id")});
        var.pid         = firstNonEmptyStr(o, {QStringLiteral("pid")});
        if (var.pid.isEmpty()) var.pid = pid;
        var.variantSku  = firstNonEmptyStr(o, {QStringLiteral("variantSku"), QStringLiteral("sku")});
        var.variantName = firstNonEmptyStr(o, {QStringLiteral("variantNameEn"), QStringLiteral("variantName")});
        var.variantKey  = firstNonEmptyStr(o, {QStringLiteral("variantKey"), QStringLiteral("variantStandard")});
        var.imageUrl    = firstNonEmptyStr(o, {QStringLiteral("variantImage"), QStringLiteral("image")});
        var.sellPrice   = firstDouble(o, {QStringLiteral("variantSellPrice"), QStringLiteral("sellPrice")});
        if (!var.vid.isEmpty() || !var.variantSku.isEmpty())
            out->append(var);
    }
}

QCoro::Task<void> CjDropshippingApi::fetchVariantBySku(QString variantSku, Variant *out)
{
    if (out) *out = {};
    const QString cleaned = variantSku.trimmed();
    if (cleaned.isEmpty() || !out)
        co_return;

    QUrlQuery q;
    q.addQueryItem(QStringLiteral("variantSku"), cleaned);
    QJsonObject resp;
    co_await _sendJson(QStringLiteral("GET"),
                       QStringLiteral("/api2.0/v1/product/query?") + q.toString(QUrl::FullyEncoded),
                       {}, true, &resp);
    if (m_lastError.isEmpty()) {
        const QJsonObject data = resp.value(QStringLiteral("data")).toObject();
        const QString pid = firstNonEmptyStr(data, {QStringLiteral("pid")});
        const QJsonArray varArr = data.value(QStringLiteral("variants")).toArray();
        for (const QJsonValue &v : varArr) {
            const QJsonObject o = v.toObject();
            const QString vSku = firstNonEmptyStr(o, {QStringLiteral("variantSku"), QStringLiteral("sku")});
            if (vSku.compare(cleaned, Qt::CaseInsensitive) != 0)
                continue;
            out->vid         = firstNonEmptyStr(o, {QStringLiteral("vid"), QStringLiteral("id")});
            out->pid         = firstNonEmptyStr(o, {QStringLiteral("pid")});
            if (out->pid.isEmpty()) out->pid = pid;
            out->variantSku  = vSku;
            out->variantName = firstNonEmptyStr(o, {QStringLiteral("variantNameEn"), QStringLiteral("variantName")});
            out->variantKey  = firstNonEmptyStr(o, {QStringLiteral("variantKey"), QStringLiteral("variantStandard")});
            out->imageUrl    = firstNonEmptyStr(o, {QStringLiteral("variantImage"), QStringLiteral("image")});
            out->sellPrice   = firstDouble(o, {QStringLiteral("variantSellPrice"), QStringLiteral("sellPrice")});
            if (!out->vid.isEmpty())
                co_return;
        }
    }

    // Fallback: /api2.0/v1/product/variant/queryBySku?sku=...
    QUrlQuery q2;
    q2.addQueryItem(QStringLiteral("sku"), cleaned);
    QJsonObject resp2;
    co_await _sendJson(QStringLiteral("GET"),
                       QStringLiteral("/api2.0/v1/product/variant/queryBySku?") + q2.toString(QUrl::FullyEncoded),
                       {}, true, &resp2);
    if (!m_lastError.isEmpty())
        co_return;
    const QJsonObject o = resp2.value(QStringLiteral("data")).toObject();
    out->vid         = firstNonEmptyStr(o, {QStringLiteral("vid"), QStringLiteral("id")});
    out->pid         = firstNonEmptyStr(o, {QStringLiteral("pid")});
    out->variantSku  = firstNonEmptyStr(o, {QStringLiteral("variantSku"), QStringLiteral("sku")});
    if (out->variantSku.isEmpty()) out->variantSku = cleaned;
    out->variantName = firstNonEmptyStr(o, {QStringLiteral("variantNameEn"), QStringLiteral("variantName")});
    out->variantKey  = firstNonEmptyStr(o, {QStringLiteral("variantKey"), QStringLiteral("variantStandard")});
}

QCoro::Task<void> CjDropshippingApi::fetchPrivateInventory(QString storageId,
                                                           QString skuOrSpuFilter,
                                                           QList<PrivateStock> *out)
{
    if (out) out->clear();
    if (!out)
        co_return;

    const QString cleanedStorage = storageId.trimmed();
    const QString cleanedFilter  = skuOrSpuFilter.trimmed();
    if (cleanedStorage.isEmpty()) {
        m_lastError = QStringLiteral("CJ Default Warehouse ID (storageId) is not configured in Settings.");
        co_return;
    }

    auto appendFromResponse = [&](const QJsonObject &resp, QSet<QString> &seenUids) {
        const QJsonValue dataVal = resp.value(QStringLiteral("data"));
        QJsonArray arr;
        if (dataVal.isArray()) {
            arr = dataVal.toArray();
        } else if (dataVal.isObject()) {
            const QJsonObject dobj = dataVal.toObject();
            arr = dobj.contains(QStringLiteral("list"))
                ? dobj.value(QStringLiteral("list")).toArray()
                : dobj.value(QStringLiteral("records")).toArray();
        }
        for (const QJsonValue &v : arr) {
            const QJsonObject o = v.toObject();
            const QString uid = firstNonEmptyStr(o, {QStringLiteral("uid"), QStringLiteral("id")});
            if (!uid.isEmpty() && seenUids.contains(uid))
                continue;
            if (!uid.isEmpty())
                seenUids.insert(uid);

            PrivateStock ps;
            ps.uid            = uid;
            ps.privateOrderId = firstNonEmptyStr(o, {QStringLiteral("privateOrderId")});
            ps.vid            = firstNonEmptyStr(o, {QStringLiteral("stanProductId"), QStringLiteral("vid"),
                                                     QStringLiteral("variantId"), QStringLiteral("id")});
            ps.pid            = firstNonEmptyStr(o, {QStringLiteral("productId"), QStringLiteral("pid")});
            ps.sku            = firstNonEmptyStr(o, {QStringLiteral("sku"), QStringLiteral("variantSku")});
            ps.storageId      = firstNonEmptyStr(o, {QStringLiteral("storageId"), QStringLiteral("warehouseId")});
            if (ps.storageId.isEmpty())
                ps.storageId = cleanedStorage;
            ps.available      = firstInt(o, {QStringLiteral("availableQuantity"), QStringLiteral("storageNum"),
                                             QStringLiteral("availableNum"), QStringLiteral("privateInventory"),
                                             QStringLiteral("inventory"), QStringLiteral("quantity")}, 0);
            ps.lockQuantity   = firstInt(o, {QStringLiteral("lockQuantity")}, 0);
            ps.productName    = firstNonEmptyStr(o, {QStringLiteral("productName"), QStringLiteral("name"),
                                                     QStringLiteral("productNameEn")});
            QStringList vals;
            for (const QString &vk : {QStringLiteral("value1"), QStringLiteral("value2"), QStringLiteral("value3")}) {
                const QString s = firstNonEmptyStr(o, {vk});
                if (!s.isEmpty())
                    vals << s;
            }
            if (vals.isEmpty()) {
                const QString vk = firstNonEmptyStr(o, {QStringLiteral("variantKey")});
                if (!vk.isEmpty())
                    vals << vk;
            }
            ps.variantKey     = vals.join(QStringLiteral(" / "));
            ps.imageUrl       = firstNonEmptyStr(o, {QStringLiteral("productImg"), QStringLiteral("image"),
                                                     QStringLiteral("bigImg")});
            if (!ps.vid.isEmpty() || !ps.sku.isEmpty())
                out->append(ps);
        }
    };

    QSet<QString> seenUids;

    // Official CJ 8.3 outbound/product/query requires `storageId` AND at least one of
    // `skuOrSpu` or `privateOrderId`.
    if (!cleanedFilter.isEmpty()) {
        QJsonObject body;
        body.insert(QStringLiteral("storageId"), cleanedStorage);
        body.insert(QStringLiteral("skuOrSpu"), cleanedFilter);

        QJsonObject resp;
        co_await _sendJson(QStringLiteral("POST"),
                           QStringLiteral("/api2.0/v1/shopping/privateInventory/outbound/product/query"),
                           body, true, &resp);
        if (!m_lastError.isEmpty())
            co_return;
        appendFromResponse(resp, seenUids);
        co_return;
    }

    // No skuOrSpu keyword given: discover all private-inventory order numbers via 7.10 order/list
    // (orderType=2, paginated) and query outbound/product/query for each orderCode.
    QStringList orderCodes;
    constexpr int kPageSize = 200;
    constexpr int kMaxPages = 20;
    for (int pageNum = 1; pageNum <= kMaxPages; ++pageNum) {
        QJsonObject listReq;
        listReq.insert(QStringLiteral("pageNum"), pageNum);
        listReq.insert(QStringLiteral("pageSize"), kPageSize);
        listReq.insert(QStringLiteral("orderType"), 2);

        QJsonObject listResp;
        co_await _sendJson(QStringLiteral("POST"),
                           QStringLiteral("/api2.0/v1/shopping/privateInventory/order/list"),
                           listReq, true, &listResp);
        if (!m_lastError.isEmpty())
            co_return;

        const QJsonObject dataObj = listResp.value(QStringLiteral("data")).toObject();
        const QJsonArray orders = dataObj.value(QStringLiteral("content")).toArray();
        for (const QJsonValue &ov : orders) {
            const QJsonObject oo = ov.toObject();
            const QString orderCode = firstNonEmptyStr(oo, {QStringLiteral("orderCode"), QStringLiteral("orderId")});
            const QString ordStorage = firstNonEmptyStr(oo, {QStringLiteral("storageId")});
            if (orderCode.isEmpty())
                continue;
            if (!ordStorage.isEmpty() && ordStorage != cleanedStorage)
                continue;
            if (!orderCodes.contains(orderCode))
                orderCodes.append(orderCode);
        }

        const int totalPages = firstInt(dataObj, {QStringLiteral("totalPages")}, 0);
        if (orders.size() < kPageSize || (totalPages > 0 && pageNum >= totalPages))
            break;
    }

    for (const QString &orderCode : orderCodes) {
        QJsonObject qBody;
        qBody.insert(QStringLiteral("storageId"), cleanedStorage);
        qBody.insert(QStringLiteral("privateOrderId"), orderCode);
        QJsonObject qResp;
        co_await _sendJson(QStringLiteral("POST"),
                           QStringLiteral("/api2.0/v1/shopping/privateInventory/outbound/product/query"),
                           qBody, true, &qResp);
        if (!m_lastError.isEmpty()) {
            // Unpaid or non-stocked orders may have no outboundable stock yet; continue scanning others.
            m_lastError.clear();
            continue;
        }
        appendFromResponse(qResp, seenUids);
    }
}

QCoro::Task<void> CjDropshippingApi::fetchStockByVid(QString vid, QList<PrivateStock> *out)
{
    if (out) out->clear();
    const QString cleaned = vid.trimmed();
    if (cleaned.isEmpty() || !out)
        co_return;

    QUrlQuery q;
    q.addQueryItem(QStringLiteral("vid"), cleaned);
    QJsonObject resp;
    co_await _sendJson(QStringLiteral("GET"),
                       QStringLiteral("/api2.0/v1/product/stock/queryByVid?") + q.toString(QUrl::FullyEncoded),
                       {}, true, &resp);
    if (!m_lastError.isEmpty())
        co_return;

    const QJsonArray arr = resp.value(QStringLiteral("data")).toArray();
    for (const QJsonValue &v : arr) {
        const QJsonObject o = v.toObject();
        PrivateStock ps;
        ps.vid       = cleaned;
        ps.storageId = firstNonEmptyStr(o, {QStringLiteral("areaId"), QStringLiteral("storageId"),
                                            QStringLiteral("countryCode")});
        ps.available = firstInt(o, {QStringLiteral("cjInventory"), QStringLiteral("totalInventory")}, 0);
        out->append(ps);
    }
}

QCoro::Task<void> CjDropshippingApi::createUnpaidPrivateInventoryOrder(QString storageId,
                                                                       QList<PreOrderItem> items,
                                                                       PreOrderResult *out)
{
    if (out) *out = {};
    const QString cleanedStorageId = storageId.trimmed();
    if (cleanedStorageId.isEmpty()) {
        m_lastError = QStringLiteral("CJ Default Warehouse ID (storageId) is not configured in Settings.");
        if (out) out->message = m_lastError;
        co_return;
    }
    if (items.isEmpty()) {
        m_lastError = QStringLiteral("No items selected for CJ pre-inventory order.");
        if (out) out->message = m_lastError;
        co_return;
    }

    // Validate items and build official CJ v2.0 Direct Mode arrays.
    QJsonArray variantInfoList;
    QJsonArray productList;
    QStringList missingPidSkus;
    for (const PreOrderItem &it : items) {
        if (it.quantity <= 0 || it.vid.trimmed().isEmpty())
            continue;
        if (it.pid.trimmed().isEmpty()) {
            missingPidSkus << (!it.variantSku.trimmed().isEmpty() ? it.variantSku.trimmed() : it.amazonSku);
            continue;
        }
        variantInfoList.append(QJsonObject{
            {QStringLiteral("id"),       it.vid.trimmed()},
            {QStringLiteral("quantity"), it.quantity},
        });
        productList.append(QJsonObject{
            {QStringLiteral("variantId"), it.vid.trimmed()},
            {QStringLiteral("productId"), it.pid.trimmed()},
            {QStringLiteral("sku"),       it.variantSku.trimmed()},
            {QStringLiteral("quantity"),  it.quantity},
        });
    }
    if (!missingPidSkus.isEmpty()) {
        m_lastError = QStringLiteral("Missing CJ Product ID (pid) for: %1").arg(missingPidSkus.join(QLatin1String(", ")));
        if (out) out->message = m_lastError;
        co_return;
    }
    if (productList.isEmpty()) {
        m_lastError = QStringLiteral("Selected items are missing CJ Variant IDs (vid) or positive quantities.");
        if (out) out->message = m_lastError;
        co_return;
    }

    // Step 1 (Official CJ 7.5): Query available logistics for the chosen warehouse & variants.
    QJsonObject logReq;
    logReq.insert(QStringLiteral("storageId"), cleanedStorageId);
    logReq.insert(QStringLiteral("variantInfoList"), variantInfoList);

    QJsonObject logResp;
    co_await _sendJson(QStringLiteral("POST"),
                       QStringLiteral("/api2.0/v1/shopping/privateInventory/logistics/list"),
                       logReq, true, &logResp);
    if (!m_lastError.isEmpty()) {
        if (out) out->message = m_lastError;
        co_return;
    }

    QString chosenLogistic;
    const QJsonObject logData = logResp.value(QStringLiteral("data")).toObject();
    const QJsonArray availLogistics = logData.value(QStringLiteral("availableLogisticList")).toArray();
    double bestCost = 1e18;
    for (const QJsonValue &lv : availLogistics) {
        const QJsonObject lo = lv.toObject();
        const QString name = firstNonEmptyStr(lo, {QStringLiteral("logisticName"), QStringLiteral("displayName")});
        if (name.isEmpty())
            continue;
        if (lo.value(QStringLiteral("selected")).toBool(false)) {
            chosenLogistic = name;
            break;
        }
        const double cost = firstDouble(lo, {QStringLiteral("shippingCost")}, 1e17);
        if (chosenLogistic.isEmpty() || cost < bestCost) {
            bestCost = cost;
            chosenLogistic = name;
        }
    }
    if (chosenLogistic.isEmpty())
        chosenLogistic = logData.value(QStringLiteral("selectedLogisticName")).toString().trimmed();
    if (chosenLogistic.isEmpty()) {
        const QString infoMsg = logData.value(QStringLiteral("logisticInfoMessage")).toString().trimmed();
        m_lastError = infoMsg.isEmpty()
            ? QStringLiteral("CJ returned no available logistics for warehouse '%1'. Check that the selected warehouse supports private inventory for these products.").arg(cleanedStorageId)
            : QStringLiteral("CJ logistics unavailable for warehouse '%1': %2").arg(cleanedStorageId, infoMsg);
        if (out) out->message = m_lastError;
        co_return;
    }

    // Step 2 (Official CJ 7.8): Create UNPAID private inventory order with payType=1 (page payment).
    // Intentionally NEVER calls /shopping/pay/payBalanceV2.
    QJsonObject createBody;
    createBody.insert(QStringLiteral("productList"), productList);
    createBody.insert(QStringLiteral("logisticName"), chosenLogistic);
    createBody.insert(QStringLiteral("storageId"), cleanedStorageId);
    createBody.insert(QStringLiteral("payType"), 1);

    QJsonObject orderResp;
    co_await _sendJson(QStringLiteral("POST"),
                       QStringLiteral("/api2.0/v1/shopping/privateInventory/createOrder"),
                       createBody, true, &orderResp);
    if (!m_lastError.isEmpty()) {
        if (out) out->message = m_lastError;
        co_return;
    }

    const QJsonValue od = orderResp.value(QStringLiteral("data"));
    QString orderId;
    QString payUrl;
    double priceUsd = 0.0;
    if (od.isString()) {
        orderId = od.toString().trimmed();
    } else if (od.isObject()) {
        const QJsonObject o = od.toObject();
        // Check orderability rejection returned inside a 200 payload.
        const QJsonObject chk = o.value(QStringLiteral("checkPlaceOrderInfo")).toObject();
        if (chk.contains(QStringLiteral("confirmStatus")) && !chk.value(QStringLiteral("confirmStatus")).toBool(true)) {
            QStringList reasons;
            for (const QJsonValue &pv : chk.value(QStringLiteral("productInfoVOList")).toArray()) {
                const QJsonObject po = pv.toObject();
                const QString sku = firstNonEmptyStr(po, {QStringLiteral("sku"), QStringLiteral("variantId")});
                const QString reason = firstNonEmptyStr(po, {QStringLiteral("reason"), QStringLiteral("message"),
                                                             QStringLiteral("failReason"), QStringLiteral("unavailableReason")});
                reasons << (sku.isEmpty() ? reason : QStringLiteral("%1: %2").arg(sku, reason));
            }
            m_lastError = QStringLiteral("CJ rejected orderability check: %1")
                              .arg(reasons.isEmpty() ? QString::fromUtf8(QJsonDocument(chk).toJson(QJsonDocument::Compact))
                                                     : reasons.join(QStringLiteral("; ")));
            if (out) {
                out->message = m_lastError;
                out->rawResponse = orderResp;
            }
            co_return;
        }
        orderId  = firstNonEmptyStr(o, {QStringLiteral("orderId"), QStringLiteral("orderCode"),
                                        QStringLiteral("orderNum"), QStringLiteral("privateOrderId"),
                                        QStringLiteral("id")});
        payUrl   = firstNonEmptyStr(o, {QStringLiteral("cjPayUrl"), QStringLiteral("payUrl")});
        priceUsd = firstDouble(o, {QStringLiteral("price"), QStringLiteral("totalAmount")}, 0.0);
    }

    if (out) {
        out->success      = true;
        out->orderId      = orderId;
        out->payUrl       = payUrl;
        out->logisticName = chosenLogistic;
        out->priceUsd     = priceUsd;
        out->message      = orderId.isEmpty()
            ? QStringLiteral("Unpaid CJ pre-inventory order created (logistics: %1).").arg(chosenLogistic)
            : QStringLiteral("Unpaid CJ pre-inventory order created: %1 (logistics: %2%3)")
                  .arg(orderId, chosenLogistic,
                       priceUsd > 0.0 ? QStringLiteral(", $%1 USD").arg(priceUsd, 0, 'f', 2) : QString());
        out->rawResponse  = orderResp;
    }
}

QString CjDropshippingApi::exportOrderCsv(const QList<PreOrderItem> &items)
{
    QStringList lines;
    lines << QStringLiteral("Amazon SKU,CJ Variant SKU,CJ VID,Quantity");
    for (const PreOrderItem &it : items) {
        if (it.quantity <= 0)
            continue;
        lines << QStringList{
            csvEscape(it.amazonSku),
            csvEscape(it.variantSku),
            csvEscape(it.vid),
            QString::number(it.quantity),
        }.join(QLatin1Char(','));
    }
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

namespace {

QString formatCjVariantKey(QString raw)
{
    raw = raw.trimmed();
    if (raw.startsWith(QLatin1Char('[')) && raw.endsWith(QLatin1Char(']'))) {
        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(raw.toUtf8(), &err);
        if (err.error == QJsonParseError::NoError && doc.isArray()) {
            QStringList parts;
            for (const QJsonValue &v : doc.array()) {
                const QString s = v.toString().trimmed();
                if (!s.isEmpty())
                    parts << s;
            }
            if (!parts.isEmpty())
                return parts.join(QStringLiteral(" / "));
        }
    }
    return raw;
}

void parseCjVariantArray(const QJsonArray &varArr,
                         const QString &fallbackPid,
                         QList<CjDropshippingApi::PrivateOrderItem> &dest)
{
    for (const QJsonValue &vv : varArr) {
        const QJsonObject vo = vv.toObject();
        CjDropshippingApi::PrivateOrderItem it;
        it.vid          = firstNonEmptyStr(vo, {QStringLiteral("stanProductId"), QStringLiteral("variantId"),
                                                QStringLiteral("vid"), QStringLiteral("id")});
        it.pid          = firstNonEmptyStr(vo, {QStringLiteral("cjProductId"), QStringLiteral("productId"),
                                                QStringLiteral("pid")});
        if (it.pid.isEmpty())
            it.pid = fallbackPid;
        it.cjSku        = firstNonEmptyStr(vo, {QStringLiteral("sku"), QStringLiteral("variantSku"),
                                                QStringLiteral("originalSku")});
        it.productName  = firstNonEmptyStr(vo, {QStringLiteral("cjProductName"), QStringLiteral("productName"),
                                                QStringLiteral("cjProductNameEn"), QStringLiteral("nameEn")});
        it.variantKey   = formatCjVariantKey(firstNonEmptyStr(vo, {QStringLiteral("variantKey"),
                                                                   QStringLiteral("property")}));
        it.quantity     = firstInt(vo, {QStringLiteral("quantity"), QStringLiteral("itemCount")}, 0);
        it.allocateNum  = firstInt(vo, {QStringLiteral("allocateNum")}, 0);
        it.unitWeightG  = firstDouble(vo, {QStringLiteral("weight"), QStringLiteral("packWeight")}, 0.0);
        it.unitPriceUsd = firstDouble(vo, {QStringLiteral("price"), QStringLiteral("originalPrice")}, 0.0);
        it.refundStatus = firstNonEmptyStr(vo, {QStringLiteral("refundStatus")});
        it.stockout     = vo.value(QStringLiteral("stockout")).toBool(false);
        if (!it.cjSku.isEmpty() || !it.vid.isEmpty())
            dest.append(it);
    }
}

CjDropshippingApi::PrivateOrder parseCjPrivateOrderObject(const QJsonObject &oo)
{
    CjDropshippingApi::PrivateOrder ord;
    ord.orderCode      = firstNonEmptyStr(oo, {QStringLiteral("orderCode"), QStringLiteral("orderId")});
    // queryOrderInfo returns epoch ms in `createDate` and human ISO timestamp in `createDateStr`.
    ord.createDate     = firstNonEmptyStr(oo, {QStringLiteral("createDateStr"), QStringLiteral("createDate")});
    ord.paymentDate    = firstNonEmptyStr(oo, {QStringLiteral("paymentDateStr"), QStringLiteral("paymentDate")});
    ord.status         = firstNonEmptyStr(oo, {QStringLiteral("status")});
    ord.statusDesc     = firstNonEmptyStr(oo, {QStringLiteral("statusDesc")});
    ord.storageId      = firstNonEmptyStr(oo, {QStringLiteral("storageId")});
    ord.warehouseName  = firstNonEmptyStr(oo, {QStringLiteral("storageNo2Name"), QStringLiteral("storageName")});
    ord.logisticName   = firstNonEmptyStr(oo, {QStringLiteral("logisticName")});
    ord.orderQuantity  = firstInt(oo, {QStringLiteral("orderQuantity"), QStringLiteral("productQuantity")}, 0);
    ord.orderAmountUsd = firstDouble(oo, {QStringLiteral("orderAmount")}, 0.0);
    ord.postageUsd     = firstDouble(oo, {QStringLiteral("postage")}, 0.0);
    ord.serviceFeeUsd  = firstDouble(oo, {QStringLiteral("serviceFee")}, 0.0);
    ord.totalAmountUsd = firstDouble(oo, {QStringLiteral("amount"), QStringLiteral("orderAmount")}, 0.0);

    const QJsonArray suppliers = oo.value(QStringLiteral("supplierList")).toArray();
    for (const QJsonValue &sv : suppliers) {
        const QJsonArray prodList = sv.toObject().value(QStringLiteral("productList")).toArray();
        for (const QJsonValue &pv : prodList) {
            const QJsonObject po = pv.toObject();
            const QString pid = firstNonEmptyStr(po, {QStringLiteral("productId"), QStringLiteral("cjProductId"),
                                                      QStringLiteral("pid")});
            const QJsonArray varArr = po.value(QStringLiteral("productVariantListList")).toArray();
            if (!varArr.isEmpty()) {
                // privateInventory/order/list nests variants under productVariantListList[]
                parseCjVariantArray(varArr, pid, ord.items);
            } else {
                // order/queryOrderInfo places each variant directly in supplierList[].productList[]
                parseCjVariantArray(QJsonArray{po}, pid, ord.items);
            }
        }
    }
    // Fallback if productList sits directly on the order object.
    if (ord.items.isEmpty()) {
        const QJsonArray directProd = oo.value(QStringLiteral("productList")).toArray();
        for (const QJsonValue &pv : directProd) {
            const QJsonObject po = pv.toObject();
            const QString pid = firstNonEmptyStr(po, {QStringLiteral("productId"), QStringLiteral("cjProductId"),
                                                      QStringLiteral("pid")});
            const QJsonArray varArr = po.value(QStringLiteral("productVariantListList")).toArray();
            if (!varArr.isEmpty())
                parseCjVariantArray(varArr, pid, ord.items);
            else
                parseCjVariantArray(QJsonArray{po}, pid, ord.items);
        }
    }
    return ord;
}

} // namespace

QCoro::Task<void> CjDropshippingApi::fetchPrivateInventoryOrders(QString orderContentFilter,
                                                                 int pageNum,
                                                                 int pageSize,
                                                                 QList<PrivateOrder> *out)
{
    if (out) out->clear();
    if (!out)
        co_return;

    QJsonObject req;
    req.insert(QStringLiteral("pageNum"), qMax(1, pageNum));
    req.insert(QStringLiteral("pageSize"), qBound(1, pageSize, 200));
    req.insert(QStringLiteral("orderType"), 2);
    const QString trimmedFilter = orderContentFilter.trimmed();
    if (!trimmedFilter.isEmpty())
        req.insert(QStringLiteral("orderContent"), trimmedFilter);

    QJsonObject resp;
    co_await _sendJson(QStringLiteral("POST"),
                       QStringLiteral("/api2.0/v1/shopping/privateInventory/order/list"),
                       req, true, &resp);
    if (!m_lastError.isEmpty())
        co_return;

    const QJsonArray content = resp.value(QStringLiteral("data")).toObject()
                                   .value(QStringLiteral("content")).toArray();
    for (const QJsonValue &ov : content) {
        PrivateOrder ord = parseCjPrivateOrderObject(ov.toObject());
        if (!ord.orderCode.isEmpty())
            out->append(std::move(ord));
    }
}

QCoro::Task<void> CjDropshippingApi::fetchPrivateInventoryOrderDetail(QString orderCode,
                                                                      PrivateOrder *out)
{
    if (out) *out = PrivateOrder{};
    const QString trimmed = orderCode.trimmed();
    if (trimmed.isEmpty() || !out)
        co_return;

    QJsonObject req;
    req.insert(QStringLiteral("orderCode"), trimmed);

    QJsonObject resp;
    co_await _sendJson(QStringLiteral("POST"),
                       QStringLiteral("/api2.0/v1/shopping/order/queryOrderInfo"),
                       req, true, &resp);
    if (!m_lastError.isEmpty())
        co_return;

    const QJsonObject dataObj = resp.value(QStringLiteral("data")).toObject();
    if (dataObj.isEmpty()) {
        m_lastError = QStringLiteral("CJ returned empty order detail for '%1'.").arg(trimmed);
        co_return;
    }
    *out = parseCjPrivateOrderObject(dataObj);
    if (out->orderCode.isEmpty())
        out->orderCode = trimmed;
}

QString CjDropshippingApi::exportAccountingInventoryTsv(const QList<AccountingInventoryRow> &rows)
{
    auto cleanTsv = [](QString s) {
        s.replace(QLatin1Char('\t'), QLatin1Char(' '));
        s.replace(QLatin1Char('\r'), QLatin1Char(' '));
        s.replace(QLatin1Char('\n'), QLatin1Char(' '));
        return s.trimmed();
    };
    auto formatNum = [](double v) {
        if (v < 0.0) v = 0.0;
        QString s = QString::number(v, 'f', 2);
        while (s.endsWith(QLatin1Char('0')))
            s.chop(1);
        if (s.endsWith(QLatin1Char('.')))
            s.chop(1);
        return s;
    };

    QStringList lines;
    lines << QStringLiteral("Batch ID\tTitle\tSKU\tQuantity\tUnit Weight\tUnit Price\tCurrency");
    for (const AccountingInventoryRow &r : rows) {
        if (r.quantity <= 0)
            continue;
        lines << QStringList{
            cleanTsv(r.batchId),
            cleanTsv(r.title),
            cleanTsv(r.amazonSku),
            QString::number(r.quantity),
            formatNum(r.unitWeightG),
            formatNum(r.unitPrice),
            cleanTsv(r.currency.isEmpty() ? QStringLiteral("USD") : r.currency),
        }.join(QLatin1Char('\t'));
    }
    return lines.join(QLatin1Char('\n'));
}

// ---------------------------------------------------------------------------
// Outbound customer fulfillment (createOrderV2 + cart + tracking)
// ---------------------------------------------------------------------------

QString CjDropshippingApi::normalizeWarehouseCountry(const QString &raw,
                                                     const QString &fallback)
{
    const QString cleaned = raw.trimmed();
    if (cleaned.isEmpty())
        return fallback;
    static const QHash<QString, QString> kMap = {
        {QStringLiteral("china"), QStringLiteral("CN")},
        {QStringLiteral("cn"), QStringLiteral("CN")},
        {QStringLiteral("united states"), QStringLiteral("US")},
        {QStringLiteral("usa"), QStringLiteral("US")},
        {QStringLiteral("us"), QStringLiteral("US")},
        {QStringLiteral("germany"), QStringLiteral("DE")},
        {QStringLiteral("de"), QStringLiteral("DE")},
        {QStringLiteral("france"), QStringLiteral("FR")},
        {QStringLiteral("fr"), QStringLiteral("FR")},
        {QStringLiteral("united kingdom"), QStringLiteral("GB")},
        {QStringLiteral("uk"), QStringLiteral("GB")},
        {QStringLiteral("gb"), QStringLiteral("GB")},
        {QStringLiteral("poland"), QStringLiteral("PL")},
        {QStringLiteral("pl"), QStringLiteral("PL")},
        {QStringLiteral("italy"), QStringLiteral("IT")},
        {QStringLiteral("it"), QStringLiteral("IT")},
        {QStringLiteral("spain"), QStringLiteral("ES")},
        {QStringLiteral("es"), QStringLiteral("ES")},
        {QStringLiteral("australia"), QStringLiteral("AU")},
        {QStringLiteral("au"), QStringLiteral("AU")},
        {QStringLiteral("canada"), QStringLiteral("CA")},
        {QStringLiteral("ca"), QStringLiteral("CA")},
        {QStringLiteral("thailand"), QStringLiteral("TH")},
        {QStringLiteral("th"), QStringLiteral("TH")},
        {QStringLiteral("indonesia"), QStringLiteral("ID")},
        {QStringLiteral("id"), QStringLiteral("ID")},
        {QStringLiteral("japan"), QStringLiteral("JP")},
        {QStringLiteral("jp"), QStringLiteral("JP")},
    };
    const QString low = cleaned.toLower();
    if (kMap.contains(low))
        return kMap.value(low);
    if (cleaned.size() == 2 && cleaned.at(0).isLetter() && cleaned.at(1).isLetter())
        return cleaned.toUpper();
    return fallback;
}

bool CjDropshippingApi::isEuMemberState(const QString &iso2)
{
    static const QSet<QString> kEu27 = {
        QStringLiteral("AT"), QStringLiteral("BE"), QStringLiteral("BG"),
        QStringLiteral("HR"), QStringLiteral("CY"), QStringLiteral("CZ"),
        QStringLiteral("DK"), QStringLiteral("EE"), QStringLiteral("FI"),
        QStringLiteral("FR"), QStringLiteral("DE"), QStringLiteral("GR"),
        QStringLiteral("HU"), QStringLiteral("IE"), QStringLiteral("IT"),
        QStringLiteral("LV"), QStringLiteral("LT"), QStringLiteral("LU"),
        QStringLiteral("MT"), QStringLiteral("NL"), QStringLiteral("PL"),
        QStringLiteral("PT"), QStringLiteral("RO"), QStringLiteral("SK"),
        QStringLiteral("SI"), QStringLiteral("ES"), QStringLiteral("SE"),
    };
    return kEu27.contains(iso2.trimmed().toUpper());
}

void CjDropshippingApi::parseAgingDays(const QString &aging, int *minDaysOut, int *maxDaysOut)
{
    if (minDaysOut) *minDaysOut = 0;
    if (maxDaysOut) *maxDaysOut = 0;
    static const QRegularExpression kNumRe(QStringLiteral("(\\d+)"));
    QList<int> nums;
    auto it = kNumRe.globalMatch(aging);
    while (it.hasNext()) {
        const auto m = it.next();
        bool ok = false;
        const int v = m.captured(1).toInt(&ok);
        if (ok && v > 0)
            nums.append(v);
    }
    if (nums.isEmpty())
        return;
    const int minD = nums.first();
    const int maxD = nums.size() >= 2 ? qMax(minD, nums.at(1)) : minD;
    if (minDaysOut) *minDaysOut = minD;
    if (maxDaysOut) *maxDaysOut = maxD;
}

QList<CjDropshippingApi::FreightOption> CjDropshippingApi::sortFreightOptions(
    const QList<FreightOption> &options,
    const QString &preferredName,
    int maxShippingDays)
{
    QList<FreightOption> valid;
    for (const FreightOption &opt : options) {
        if (!opt.logisticName.trimmed().isEmpty())
            valid.append(opt);
    }
    const QString pref = preferredName.trimmed();
    const int limit = maxShippingDays > 0 ? maxShippingDays : 0;

    auto speedBucket = [limit](int maxDays) -> int {
        if (limit > 0) {
            if (maxDays > 0 && maxDays <= limit)
                return 0; // meets target speed (e.g. <= 15 days)
            if (maxDays > 0 && maxDays <= limit + 5)
                return 1; // close to target (e.g. 16-20 days)
            if (maxDays > 0 && maxDays <= 25)
                return 2; // acceptable air (<= 25 days)
            if (maxDays > 0)
                return 3; // slow line (e.g. 30-50 days)
            return 4;     // unknown transit time
        }
        return 0;
    };

    std::stable_sort(valid.begin(), valid.end(),
                     [&](const FreightOption &a, const FreightOption &b) {
        if (!pref.isEmpty()) {
            const bool aPref = a.logisticName.trimmed().compare(pref, Qt::CaseInsensitive) == 0;
            const bool bPref = b.logisticName.trimmed().compare(pref, Qt::CaseInsensitive) == 0;
            if (aPref != bPref)
                return aPref;
        }
        int aMin = 0, aMax = 0, bMin = 0, bMax = 0;
        parseAgingDays(a.logisticAging, &aMin, &aMax);
        parseAgingDays(b.logisticAging, &bMin, &bMax);
        const int aBucket = speedBucket(aMax);
        const int bBucket = speedBucket(bMax);
        if (aBucket != bBucket)
            return aBucket < bBucket;

        const double aPrice = a.logisticPriceUsd > 0.0 ? a.logisticPriceUsd : 1e17;
        const double bPrice = b.logisticPriceUsd > 0.0 ? b.logisticPriceUsd : 1e17;
        if (!qFuzzyCompare(aPrice + 1.0, bPrice + 1.0))
            return aPrice < bPrice;

        if (aMax != bMax)
            return (aMax > 0 ? aMax : 9999) < (bMax > 0 ? bMax : 9999);
        return (aMin > 0 ? aMin : 9999) < (bMin > 0 ? bMin : 9999);
    });
    return valid;
}

QString CjDropshippingApi::pickLogisticName(const QList<FreightOption> &options,
                                            const QString &preferredName,
                                            double *priceOut,
                                            int maxShippingDays,
                                            QString *agingOut)
{
    if (priceOut) *priceOut = 0.0;
    if (agingOut) agingOut->clear();

    const QList<FreightOption> sorted = sortFreightOptions(options, preferredName, maxShippingDays);
    if (!sorted.isEmpty()) {
        const FreightOption &best = sorted.first();
        if (priceOut) *priceOut = best.logisticPriceUsd;
        if (agingOut) *agingOut = best.logisticAging.trimmed();
        return best.logisticName.trimmed();
    }
    const QString pref = preferredName.trimmed();
    return !pref.isEmpty() ? pref : QStringLiteral("CJPacket Ordinary");
}

QJsonObject CjDropshippingApi::buildCustomerOrderV2Payload(
    const QString &orderNumber,
    const QString &customerName,
    const QString &addressLine1,
    const QString &addressLine2,
    const QString &city,
    const QString &province,
    const QString &postalCode,
    const QString &countryCode,
    const QString &phone,
    const QString &email,
    const QList<CustomerOrderProduct> &products,
    const QString &logisticName,
    const QString &storageId,
    const QString &fromCountryCode,
    const QString &remark,
    int iossType,
    const QString &iossNumber)
{
    const QString destCc = countryCode.trimmed().toUpper().left(2);
    const QString originCc = normalizeWarehouseCountry(fromCountryCode, QStringLiteral("CN"));
    const QString cleanedProvince = !province.trimmed().isEmpty()
        ? province.trimmed()
        : (!city.trimmed().isEmpty() ? city.trimmed() : destCc);
    const QString cleanedPhone = !phone.trimmed().isEmpty()
        ? phone.trimmed()
        : QStringLiteral("0000000000");

    QJsonArray prodArr;
    for (const CustomerOrderProduct &p : products) {
        if (p.vid.trimmed().isEmpty() || p.quantity <= 0)
            continue;
        QJsonObject po;
        po.insert(QStringLiteral("vid"), p.vid.trimmed());
        po.insert(QStringLiteral("quantity"), p.quantity);
        if (!p.storeLineItemId.trimmed().isEmpty())
            po.insert(QStringLiteral("storeLineItemId"), p.storeLineItemId.trimmed());
        prodArr.append(po);
    }

    QJsonObject payload;
    payload.insert(QStringLiteral("orderNumber"), orderNumber.trimmed());
    payload.insert(QStringLiteral("shippingZip"), postalCode.trimmed());
    payload.insert(QStringLiteral("shippingCountryCode"), destCc);
    payload.insert(QStringLiteral("shippingCountry"), destCc);
    payload.insert(QStringLiteral("shippingProvince"), cleanedProvince);
    payload.insert(QStringLiteral("shippingCity"), city.trimmed());
    payload.insert(QStringLiteral("shippingAddress"), addressLine1.trimmed());
    payload.insert(QStringLiteral("shippingAddress2"), addressLine2.trimmed());
    payload.insert(QStringLiteral("shippingCustomerName"),
                   !customerName.trimmed().isEmpty() ? customerName.trimmed() : QStringLiteral("Customer"));
    payload.insert(QStringLiteral("shippingPhone"), cleanedPhone);
    payload.insert(QStringLiteral("email"), email.trimmed());
    payload.insert(QStringLiteral("fromCountryCode"), originCc);
    payload.insert(QStringLiteral("logisticName"),
                   !logisticName.trimmed().isEmpty() ? logisticName.trimmed() : QStringLiteral("CJPacket Ordinary"));
    payload.insert(QStringLiteral("payType"), 3); // Hard guard: create-only UNPAID
    if (!remark.trimmed().isEmpty())
        payload.insert(QStringLiteral("remark"), remark.trimmed());
    payload.insert(QStringLiteral("products"), prodArr);

    if (!storageId.trimmed().isEmpty())
        payload.insert(QStringLiteral("storageId"), storageId.trimmed());

    // EU IOSS applies only to imports from outside EU27 into EU27.
    if (iossType > 0 && isEuMemberState(destCc) && !isEuMemberState(originCc)) {
        payload.insert(QStringLiteral("iossType"), iossType);
        if (iossType == 2 && !iossNumber.trimmed().isEmpty())
            payload.insert(QStringLiteral("iossNumber"), iossNumber.trimmed().toUpper());
    }
    return payload;
}

QCoro::Task<void> CjDropshippingApi::calculateFreight(QString startCountryCode,
                                                      QString endCountryCode,
                                                      QList<CustomerOrderProduct> products,
                                                      QList<FreightOption> *out)
{
    if (out) out->clear();
    if (!out || products.isEmpty())
        co_return;

    QJsonArray prodArr;
    for (const CustomerOrderProduct &p : products) {
        if (p.vid.trimmed().isEmpty() || p.quantity <= 0)
            continue;
        prodArr.append(QJsonObject{
            {QStringLiteral("vid"), p.vid.trimmed()},
            {QStringLiteral("quantity"), p.quantity},
        });
    }
    if (prodArr.isEmpty())
        co_return;

    QJsonObject req;
    req.insert(QStringLiteral("startCountryCode"),
               normalizeWarehouseCountry(startCountryCode, QStringLiteral("CN")));
    req.insert(QStringLiteral("endCountryCode"),
               endCountryCode.trimmed().isEmpty() ? QStringLiteral("US")
                                                  : endCountryCode.trimmed().toUpper().left(2));
    req.insert(QStringLiteral("products"), prodArr);

    QJsonObject resp;
    co_await _sendJson(QStringLiteral("POST"),
                       QStringLiteral("/api2.0/v1/logistic/freightCalculate"),
                       req, true, &resp);
    if (!m_lastError.isEmpty())
        co_return;

    const QJsonArray arr = resp.value(QStringLiteral("data")).toArray();
    for (const QJsonValue &v : arr) {
        const QJsonObject o = v.toObject();
        FreightOption opt;
        opt.logisticName     = firstNonEmptyStr(o, {QStringLiteral("logisticName")});
        opt.logisticAging    = firstNonEmptyStr(o, {QStringLiteral("logisticAging")});
        opt.logisticPriceUsd = firstDouble(o, {QStringLiteral("logisticPrice"), QStringLiteral("totalPostageFee")}, 0.0);
        if (!opt.logisticName.isEmpty())
            out->append(std::move(opt));
    }
}

QCoro::Task<void> CjDropshippingApi::createUnpaidOrderV2(QJsonObject payloadBody,
                                                         CustomerOrderResult *out)
{
    if (out) *out = CustomerOrderResult{};
    // Hard guard: NEVER allow automatic wallet payment (payType=2).
    payloadBody.insert(QStringLiteral("payType"), 3);

    QJsonObject resp;
    co_await _sendJson(QStringLiteral("POST"),
                       QStringLiteral("/api2.0/v1/shopping/order/createOrderV2"),
                       payloadBody, true, &resp);
    if (!m_lastError.isEmpty()) {
        if (out) {
            out->success = false;
            out->message = m_lastError;
            out->rawResponse = resp;
        }
        co_return;
    }

    const QJsonObject data = resp.value(QStringLiteral("data")).toObject();
    const QString cjOid = firstNonEmptyStr(data, {QStringLiteral("orderId"), QStringLiteral("cjOrderId")});
    if (cjOid.isEmpty()) {
        m_lastError = QStringLiteral("CJ createOrderV2 succeeded but returned no orderId.");
        if (out) {
            out->success = false;
            out->message = m_lastError;
            out->rawResponse = resp;
        }
        co_return;
    }

    if (out) {
        out->success          = true;
        out->cjOrderId        = cjOid;
        out->orderNumber      = payloadBody.value(QStringLiteral("orderNumber")).toString();
        out->productAmountUsd = firstDouble(data, {QStringLiteral("productAmount"), QStringLiteral("orderAmount")}, 0.0);
        out->postageUsd       = firstDouble(data, {QStringLiteral("postageAmount")}, 0.0);
        out->message          = firstNonEmptyStr(resp, {QStringLiteral("message")});
        out->rawResponse      = resp;
    }
}

QCoro::Task<void> CjDropshippingApi::addOrdersToCart(QStringList cjOrderIds, QJsonObject *respOut)
{
    if (respOut) *respOut = {};
    QJsonArray idArr;
    for (const QString &id : cjOrderIds) {
        if (!id.trimmed().isEmpty())
            idArr.append(id.trimmed());
    }
    if (idArr.isEmpty())
        co_return;

    QJsonObject req;
    req.insert(QStringLiteral("cjOrderIdList"), idArr);

    QJsonObject resp;
    co_await _sendJson(QStringLiteral("POST"),
                       QStringLiteral("/api2.0/v1/shopping/order/addCart"),
                       req, true, &resp);
    if (respOut)
        *respOut = resp;
}

QCoro::Task<void> CjDropshippingApi::confirmCartOrders(QStringList cjOrderIds, QString *shipmentsIdOut)
{
    if (shipmentsIdOut) shipmentsIdOut->clear();
    QJsonArray idArr;
    for (const QString &id : cjOrderIds) {
        if (!id.trimmed().isEmpty())
            idArr.append(id.trimmed());
    }
    if (idArr.isEmpty())
        co_return;

    QJsonObject req;
    req.insert(QStringLiteral("cjOrderIdList"), idArr);

    QJsonObject resp;
    co_await _sendJson(QStringLiteral("POST"),
                       QStringLiteral("/api2.0/v1/shopping/order/addCartConfirm"),
                       req, true, &resp);
    if (!m_lastError.isEmpty())
        co_return;

    const QJsonObject data = resp.value(QStringLiteral("data")).toObject();
    if (shipmentsIdOut)
        *shipmentsIdOut = firstNonEmptyStr(data, {QStringLiteral("shipmentsId")});
}

QCoro::Task<void> CjDropshippingApi::generateParentOrder(QString shipmentsId, QString *parentOrderIdOut)
{
    if (parentOrderIdOut) parentOrderIdOut->clear();
    const QString sid = shipmentsId.trimmed();
    if (sid.isEmpty())
        co_return;

    QJsonObject req;
    req.insert(QStringLiteral("shipmentOrderId"), sid);

    QJsonObject resp;
    co_await _sendJson(QStringLiteral("POST"),
                       QStringLiteral("/api2.0/v1/shopping/order/saveGenerateParentOrder"),
                       req, true, &resp);
    if (!m_lastError.isEmpty())
        co_return;

    const QJsonValue dataVal = resp.value(QStringLiteral("data"));
    if (parentOrderIdOut) {
        if (dataVal.isObject()) {
            const QJsonObject po = dataVal.toObject();
            *parentOrderIdOut = firstNonEmptyStr(po, {QStringLiteral("shipmentOrderId"),
                                                      QStringLiteral("parentOrderId"),
                                                      QStringLiteral("payId")});
        } else if (dataVal.isString()) {
            *parentOrderIdOut = dataVal.toString().trimmed();
        }
        if (parentOrderIdOut->isEmpty())
            *parentOrderIdOut = sid;
    }
}

namespace {
CjDropshippingApi::CustomerOrderDetail parseCustomerOrderDetail(const QJsonObject &o)
{
    CjDropshippingApi::CustomerOrderDetail d;
    d.cjOrderId       = firstNonEmptyStr(o, {QStringLiteral("orderId"), QStringLiteral("cjOrderId")});
    d.orderNumber     = firstNonEmptyStr(o, {QStringLiteral("orderNum"), QStringLiteral("orderNumber")});
    d.orderStatus     = firstNonEmptyStr(o, {QStringLiteral("orderStatus"), QStringLiteral("status")});
    d.trackNumber     = firstNonEmptyStr(o, {QStringLiteral("trackNumber"), QStringLiteral("trackingNumber")});
    d.logisticName    = firstNonEmptyStr(o, {QStringLiteral("logisticName")});
    d.fromCountryCode = firstNonEmptyStr(o, {QStringLiteral("fromCountryCode")});
    d.storageId       = firstNonEmptyStr(o, {QStringLiteral("storageId")});
    d.raw             = o;
    return d;
}
} // namespace

QCoro::Task<void> CjDropshippingApi::fetchOrderDetail(QString cjOrderId, CustomerOrderDetail *out)
{
    if (out) *out = CustomerOrderDetail{};
    const QString oid = cjOrderId.trimmed();
    if (oid.isEmpty() || !out)
        co_return;

    QUrlQuery q;
    q.addQueryItem(QStringLiteral("orderId"), oid);
    const QString path = QStringLiteral("/api2.0/v1/shopping/order/getOrderDetail?") + q.toString(QUrl::FullyEncoded);

    QJsonObject resp;
    co_await _sendJson(QStringLiteral("GET"), path, {}, true, &resp);
    if (!m_lastError.isEmpty())
        co_return;

    const QJsonObject data = resp.value(QStringLiteral("data")).toObject();
    if (!data.isEmpty())
        *out = parseCustomerOrderDetail(data);
}

QCoro::Task<void> CjDropshippingApi::fetchOrderList(QString orderNumberFilter,
                                                    int pageNum,
                                                    int pageSize,
                                                    QList<CustomerOrderDetail> *out)
{
    if (out) out->clear();
    if (!out)
        co_return;

    QUrlQuery q;
    q.addQueryItem(QStringLiteral("pageNum"), QString::number(qMax(1, pageNum)));
    q.addQueryItem(QStringLiteral("pageSize"), QString::number(qBound(1, pageSize, 100)));
    const QString filter = orderNumberFilter.trimmed();
    if (!filter.isEmpty())
        q.addQueryItem(QStringLiteral("orderIds"), filter);

    const QString path = QStringLiteral("/api2.0/v1/shopping/order/list?") + q.toString(QUrl::FullyEncoded);

    QJsonObject resp;
    co_await _sendJson(QStringLiteral("GET"), path, {}, true, &resp);
    if (!m_lastError.isEmpty())
        co_return;

    const QJsonObject data = resp.value(QStringLiteral("data")).toObject();
    const QJsonArray list = data.value(QStringLiteral("list")).toArray();
    for (const QJsonValue &v : list) {
        CustomerOrderDetail d = parseCustomerOrderDetail(v.toObject());
        if (!d.cjOrderId.isEmpty() || !d.orderNumber.isEmpty())
            out->append(std::move(d));
    }
}

QCoro::Task<void> CjDropshippingApi::deleteOrder(QString cjOrderId, bool *okOut)
{
    if (okOut) *okOut = false;
    const QString oid = cjOrderId.trimmed();
    if (oid.isEmpty()) {
        m_lastError = QStringLiteral("CJ orderId is empty.");
        co_return;
    }

    QUrlQuery q;
    q.addQueryItem(QStringLiteral("orderId"), oid);
    const QString path = QStringLiteral("/api2.0/v1/shopping/order/deleteOrder?") + q.toString(QUrl::FullyEncoded);

    QJsonObject resp;
    co_await _sendJson(QStringLiteral("DELETE"), path, {}, true, &resp);
    if (!m_lastError.isEmpty())
        co_return;
    if (okOut)
        *okOut = true;
}

bool CjDropshippingApi::isCancelledStatus(const QString &orderStatus)
{
    const QString s = orderStatus.trimmed().toUpper();
    return s == QLatin1String("CANCELLED")
        || s == QLatin1String("CANCELED")
        || s == QLatin1String("TRASH")
        || s == QLatin1String("DELETED")
        || s == QLatin1String("CLOSED");
}
