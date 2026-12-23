#pragma GCC optimize("O1")
#include "AmazonFbmOrderFulfillmentMarketplace.h"

#include "AbstractApiSettingsSection.h"
#include "AmazonMarketplace.h"
#include "CjSkuMappingStore.h"
#include "apis/AmazonCatalogApi.h"
#include "apis/AmazonInventoryApi.h"
#include "apis/AmazonPricingApi.h"
#include "apis/CjDropshippingApi.h"
#include "secrets/CredentialManager.h"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QSaveFile>
#include <QSet>
#include <QSettings>
#include <algorithm>
#include <memory>

namespace {

const QString kCjAwaitingPaymentUrl = QStringLiteral("https://www.cjdropshipping.com/mine/dropshipping/orderList?orderType=7");
const QString kCjCartUrl            = QStringLiteral("https://www.cjdropshipping.com/mine/dropshipping/orderList?orderType=7");

void logMsg(const ProgressFn &onProgress, const QString &msg)
{
    if (onProgress)
        onProgress(msg);
}

struct AmazonRegionAccount {
    QString     regionKey;      // "eu", "na", "jp", "ae", "sa"
    QString     label;          // "Amazon EU", "Amazon NA", ...
    QString     refreshToken;
    QString     sellerId;
    QString     primaryMarketplaceId;
    QStringList marketplaceIds;
};

QList<AmazonRegionAccount> configuredAmazonRegions(
    QSettings *settings,
    const std::function<QString(const QString &)> &secretLookup)
{
    QList<AmazonRegionAccount> accounts;
    if (!settings)
        return accounts;

    struct RegionSpec {
        const char *key;
        const char *label;
    };
    static const RegionSpec kRegions[] = {
        {"eu", "Amazon EU"},
        {"na", "Amazon NA"},
        {"jp", "Amazon JP"},
        {"ae", "Amazon AE"},
        {"sa", "Amazon SA"},
    };

    for (const auto &spec : kRegions) {
        const QString key = QString::fromLatin1(spec.key);
        const QString prefix = QStringLiteral("AmazonApi/") + key + QLatin1Char('/');
        const QString token = secretLookup(prefix + QStringLiteral("lwaRefreshToken")).trimmed();
        if (token.isEmpty())
            continue;

        AmazonRegionAccount acc;
        acc.regionKey    = key;
        acc.label        = QString::fromLatin1(spec.label);
        acc.refreshToken = token;
        acc.sellerId     = settings->value(prefix + QStringLiteral("sellerId")).toString().trimmed();

        if (key == QLatin1String("ae") || key == QLatin1String("sa")) {
            if (const auto *mp = AmazonMarketplace::forCountryCode(key.toUpper())) {
                acc.primaryMarketplaceId = mp->marketplaceId();
                acc.marketplaceIds << mp->marketplaceId();
            }
        } else {
            const auto regionEnum = key == QLatin1String("eu") ? AmazonMarketplace::Region::Europe
                                  : key == QLatin1String("na") ? AmazonMarketplace::Region::NorthAmerica
                                                               : AmazonMarketplace::Region::Japan;
            for (const auto *mp : AmazonMarketplace::forRegion(regionEnum)) {
                if (acc.primaryMarketplaceId.isEmpty())
                    acc.primaryMarketplaceId = mp->marketplaceId();
                acc.marketplaceIds << mp->marketplaceId();
            }
        }

        if (!acc.marketplaceIds.isEmpty())
            accounts.append(std::move(acc));
    }
    return accounts;
}

const AmazonRegionAccount *findRegionAccount(const QList<AmazonRegionAccount> &accounts,
                                             const QString &regionKey,
                                             const QString &marketplaceId)
{
    if (!regionKey.isEmpty()) {
        for (const auto &acc : accounts) {
            if (acc.regionKey == regionKey)
                return &acc;
        }
    }
    if (!marketplaceId.isEmpty()) {
        for (const auto &acc : accounts) {
            if (acc.marketplaceIds.contains(marketplaceId))
                return &acc;
        }
        if (const auto *mp = AmazonMarketplace::forMarketplaceId(marketplaceId)) {
            const QString rk = mp->lwaRegionKey();
            for (const auto &acc : accounts) {
                if (acc.regionKey == rk)
                    return &acc;
            }
        }
    }
    return nullptr;
}

QString storeLabelForMarketplaceId(const QString &marketplaceId)
{
    if (const auto *mp = AmazonMarketplace::forMarketplaceId(marketplaceId)) {
        return QStringLiteral("%1 (%2)").arg(mp->salesChannelName(), mp->countryCode());
    }
    return marketplaceId.isEmpty() ? QStringLiteral("Amazon FBM") : marketplaceId;
}

} // namespace

// ---------------------------------------------------------------------------
// CjFulfillmentOrderStore
// ---------------------------------------------------------------------------

CjFulfillmentOrderStore::CjFulfillmentOrderStore(QDir workingDir)
    : m_workingDir(std::move(workingDir))
{
}

QString CjFulfillmentOrderStore::filePath() const
{
    return m_workingDir.filePath(QStringLiteral("fbm/cj_fulfillment_orders.json"));
}

bool CjFulfillmentOrderStore::load(QString *errorOut)
{
    if (errorOut) errorOut->clear();
    m_byOrderId.clear();

    const QString path = filePath();
    if (!QFileInfo::exists(path))
        return true;

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (errorOut) *errorOut = QStringLiteral("Cannot open %1").arg(path);
        return false;
    }

    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        if (errorOut) *errorOut = QStringLiteral("Invalid JSON in %1: %2").arg(path, pe.errorString());
        return false;
    }

    const QJsonObject ordersObj = doc.object().value(QStringLiteral("orders")).toObject();
    for (auto it = ordersObj.constBegin(); it != ordersObj.constEnd(); ++it) {
        const QJsonObject o = it.value().toObject();
        CjFulfillmentOrderRecord rec;
        rec.amazonOrderId   = o.value(QStringLiteral("amazonOrderId")).toString(it.key()).trimmed();
        rec.cjOrderId       = o.value(QStringLiteral("cjOrderId")).toString().trimmed();
        rec.storageId       = o.value(QStringLiteral("storageId")).toString().trimmed();
        rec.fromCountryCode = o.value(QStringLiteral("fromCountryCode")).toString().trimmed();
        rec.logisticName    = o.value(QStringLiteral("logisticName")).toString().trimmed();
        rec.orderMode       = o.value(QStringLiteral("orderMode")).toString().trimmed();
        rec.createdAtUtc    = o.value(QStringLiteral("createdAtUtc")).toString().trimmed();
        if (rec.isValid())
            m_byOrderId.insert(rec.amazonOrderId, rec);
    }
    return true;
}

bool CjFulfillmentOrderStore::save(QString *errorOut) const
{
    if (errorOut) errorOut->clear();
    const QString path = filePath();
    QDir().mkpath(QFileInfo(path).absolutePath());

    QJsonObject ordersObj;
    for (auto it = m_byOrderId.constBegin(); it != m_byOrderId.constEnd(); ++it) {
        const CjFulfillmentOrderRecord &rec = it.value();
        ordersObj.insert(rec.amazonOrderId, QJsonObject{
            {QStringLiteral("amazonOrderId"),   rec.amazonOrderId},
            {QStringLiteral("cjOrderId"),       rec.cjOrderId},
            {QStringLiteral("storageId"),       rec.storageId},
            {QStringLiteral("fromCountryCode"), rec.fromCountryCode},
            {QStringLiteral("logisticName"),    rec.logisticName},
            {QStringLiteral("orderMode"),       rec.orderMode},
            {QStringLiteral("createdAtUtc"),    rec.createdAtUtc},
        });
    }

    QJsonObject root{
        {QStringLiteral("version"), 1},
        {QStringLiteral("orders"),  ordersObj},
    };

    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        if (errorOut) *errorOut = QStringLiteral("Cannot write %1").arg(path);
        return false;
    }
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!f.commit()) {
        if (errorOut) *errorOut = QStringLiteral("Failed to commit %1").arg(path);
        return false;
    }
    return true;
}

bool CjFulfillmentOrderStore::contains(const QString &amazonOrderId) const
{
    return m_byOrderId.contains(amazonOrderId.trimmed());
}

CjFulfillmentOrderRecord CjFulfillmentOrderStore::recordFor(const QString &amazonOrderId) const
{
    return m_byOrderId.value(amazonOrderId.trimmed());
}

void CjFulfillmentOrderStore::setRecord(const CjFulfillmentOrderRecord &rec)
{
    if (!rec.isValid())
        return;
    CjFulfillmentOrderRecord copy = rec;
    copy.amazonOrderId = rec.amazonOrderId.trimmed();
    copy.cjOrderId     = rec.cjOrderId.trimmed();
    m_byOrderId.insert(copy.amazonOrderId, copy);
}

void CjFulfillmentOrderStore::removeRecord(const QString &amazonOrderId)
{
    m_byOrderId.remove(amazonOrderId.trimmed());
}

// ---------------------------------------------------------------------------
// CjPrivateInventoryPool
// ---------------------------------------------------------------------------

CjPrivateInventoryPool::CjPrivateInventoryPool(QString defaultStorageId)
    : m_defaultStorageId(defaultStorageId.trimmed())
{
}

void CjPrivateInventoryPool::setWarehouseCountry(const QString &storageId,
                                                 const QString &countryCode)
{
    const QString sid = storageId.trimmed();
    if (!sid.isEmpty()) {
        m_countryByStorage.insert(
            sid, CjDropshippingApi::normalizeWarehouseCountry(countryCode, QStringLiteral("CN")));
    }
}

void CjPrivateInventoryPool::addStock(const QString &storageId,
                                      const QString &vid,
                                      const QString &sku,
                                      int qty)
{
    const QString sid = !storageId.trimmed().isEmpty() ? storageId.trimmed() : m_defaultStorageId;
    if (sid.isEmpty() || qty <= 0)
        return;
    const QString v = vid.trimmed();
    const QString s = sku.trimmed().toLower();
    if (!v.isEmpty())
        m_byVid[sid][v] += qty;
    else if (!s.isEmpty())
        m_bySkuLower[sid][s] += qty;
}

QStringList CjPrivateInventoryPool::_candidateStorages() const
{
    QSet<QString> allIds;
    for (auto it = m_byVid.constBegin(); it != m_byVid.constEnd(); ++it)
        allIds.insert(it.key());
    for (auto it = m_bySkuLower.constBegin(); it != m_bySkuLower.constEnd(); ++it)
        allIds.insert(it.key());

    QStringList sorted = allIds.values();
    std::sort(sorted.begin(), sorted.end());

    QStringList ordered;
    if (!m_defaultStorageId.isEmpty() && allIds.contains(m_defaultStorageId))
        ordered.append(m_defaultStorageId);
    for (const QString &sid : sorted) {
        if (!ordered.contains(sid))
            ordered.append(sid);
    }
    return ordered;
}

CjPrivateInventoryPool::Reservation CjPrivateInventoryPool::tryReserveOrder(
    const QList<RequiredItem> &items)
{
    Reservation empty;
    if (items.isEmpty())
        return empty;

    // Aggregate required qty by (vid, skuLower) so duplicate lines check summed qty
    struct KeyQty {
        QString vid;
        QString skuLower;
        int     qty = 0;
    };
    QList<KeyQty> required;
    for (const RequiredItem &it : items) {
        if (it.quantity <= 0)
            continue;
        const QString v = it.vid.trimmed();
        const QString s = it.cjSku.trimmed().toLower();
        bool merged = false;
        for (KeyQty &kq : required) {
            if (kq.vid == v && kq.skuLower == s) {
                kq.qty += it.quantity;
                merged = true;
                break;
            }
        }
        if (!merged)
            required.append({v, s, it.quantity});
    }
    if (required.isEmpty())
        return empty;

    const QStringList storages = _candidateStorages();
    for (const QString &sid : storages) {
        QHash<QString, int> tempVid = m_byVid.value(sid);
        QHash<QString, int> tempSku = m_bySkuLower.value(sid);
        QList<Deduction> planned;
        bool canCover = true;

        for (const KeyQty &req : required) {
            if (!req.vid.isEmpty() && tempVid.value(req.vid, 0) >= req.qty) {
                tempVid[req.vid] -= req.qty;
                planned.append({true, req.vid, req.qty});
            } else if (!req.skuLower.isEmpty() && tempSku.value(req.skuLower, 0) >= req.qty) {
                tempSku[req.skuLower] -= req.qty;
                planned.append({false, req.skuLower, req.qty});
            } else {
                canCover = false;
                break;
            }
        }

        if (canCover) {
            for (const Deduction &d : planned) {
                if (d.isVidBucket)
                    m_byVid[sid][d.key] = qMax(0, m_byVid[sid].value(d.key, 0) - d.quantity);
                else
                    m_bySkuLower[sid][d.key] = qMax(0, m_bySkuLower[sid].value(d.key, 0) - d.quantity);
            }
            Reservation res;
            res.ok              = true;
            res.storageId       = sid;
            res.fromCountryCode = m_countryByStorage.value(sid, QStringLiteral("CN"));
            res.deductions      = std::move(planned);
            return res;
        }
    }
    return empty;
}

void CjPrivateInventoryPool::releaseReservation(const Reservation &reservation)
{
    if (!reservation.ok || reservation.storageId.isEmpty())
        return;
    for (const Deduction &d : reservation.deductions) {
        if (d.isVidBucket)
            m_byVid[reservation.storageId][d.key] += d.quantity;
        else
            m_bySkuLower[reservation.storageId][d.key] += d.quantity;
    }
}

int CjPrivateInventoryPool::remainingStock(const QString &storageId,
                                           const QString &vid,
                                           const QString &sku) const
{
    const QString sid = !storageId.trimmed().isEmpty() ? storageId.trimmed() : m_defaultStorageId;
    if (sid.isEmpty())
        return 0;
    const QString v = vid.trimmed();
    if (!v.isEmpty() && m_byVid.value(sid).contains(v))
        return qMax(0, m_byVid.value(sid).value(v));
    const QString s = sku.trimmed().toLower();
    if (!s.isEmpty() && m_bySkuLower.value(sid).contains(s))
        return qMax(0, m_bySkuLower.value(sid).value(s));
    return 0;
}

// ---------------------------------------------------------------------------
// AmazonFbmOrderFulfillmentMarketplace
// ---------------------------------------------------------------------------

QString AmazonFbmOrderFulfillmentMarketplace::stripFbmSuffix(const QString &sku)
{
    const QString trimmed = sku.trimmed();
    if (trimmed.endsWith(QLatin1String("-FBM"), Qt::CaseInsensitive))
        return trimmed.left(trimmed.size() - 4).trimmed();
    return trimmed;
}

QString AmazonFbmOrderFulfillmentMarketplace::_lookupSecret(QSettings *settings,
                                                            const QString &key) const
{
    if (!settings)
        return {};
    const QString fallback = settings->value(key).toString();
    if (m_credentialApp.isEmpty())
        return fallback;
    return CredentialManager::lookup(m_credentialApp, key, fallback);
}

QCoro::Task<void> AmazonFbmOrderFulfillmentMarketplace::loadOrders(
    QSettings *settings,
    QDir workingDir,
    QList<TableMarketplaceOrders::OrderRow> *out,
    ProgressFn onProgress)
{
    if (out) out->clear();
    if (!out || !settings)
        co_return;

    const auto secretLookup = [this, settings](const QString &k) {
        return _lookupSecret(settings, k);
    };
    const QString clientId     = secretLookup(QStringLiteral("AmazonApi/lwaClientId")).trimmed();
    const QString clientSecret = secretLookup(QStringLiteral("AmazonApi/lwaClientSecret")).trimmed();
    if (clientId.isEmpty() || clientSecret.isEmpty()) {
        logMsg(onProgress, QObject::tr("→ Amazon FBM: LWA client ID/secret not configured — skipping."));
        co_return;
    }

    const QList<AmazonRegionAccount> accounts = configuredAmazonRegions(settings, secretLookup);
    if (accounts.isEmpty()) {
        logMsg(onProgress, QObject::tr("→ Amazon FBM: no Amazon regional refresh tokens configured."));
        co_return;
    }

    struct LoadedFbmOrder {
        QString regionKey;
        AmazonInventoryApi::FbmOrder order;
    };
    QList<LoadedFbmOrder> allOrders;
    const QDateTime sinceUtc = QDateTime::currentDateTimeUtc().addDays(-30);

    for (const AmazonRegionAccount &acc : accounts) {
        logMsg(onProgress, QObject::tr("→ %1: requesting unshipped FBM (MFN) orders…").arg(acc.label));
        AmazonInventoryApi api(clientId, clientSecret, acc.refreshToken, acc.sellerId, acc.primaryMarketplaceId);
        if (m_testNam)
            api.setNetworkAccessManager(m_testNam);

        QList<AmazonInventoryApi::FbmOrder> regionOrders;
        co_await api.fetchUnshippedFbmOrders(acc.marketplaceIds, sinceUtc, &regionOrders, onProgress);
        if (!api.lastError().isEmpty()) {
            logMsg(onProgress, QObject::tr("  ✗ %1 failed: %2").arg(acc.label, api.lastError()));
            continue;
        }
        logMsg(onProgress, QObject::tr("  ✓ %1: retrieved %2 unshipped FBM order(s)")
                               .arg(acc.label).arg(regionOrders.size()));
        for (AmazonInventoryApi::FbmOrder &o : regionOrders)
            allOrders.append({acc.regionKey, std::move(o)});
    }

    if (allOrders.isEmpty())
        co_return;

    // Load local AmazonOrderId -> CJ Order ID store and check CJ tracking details
    CjFulfillmentOrderStore orderStore(workingDir);
    if (!workingDir.path().isEmpty() && workingDir.path() != QLatin1String("."))
        orderStore.load();

    const QString cjApiKey = secretLookup(CjSettingsSection::KEY_API_KEY).trimmed();
    QHash<QString, CjDropshippingApi::CustomerOrderDetail> cjDetailByAmzOrder;

    if (!cjApiKey.isEmpty()) {
        CjDropshippingApi cjApi(cjApiKey);
        if (!workingDir.path().isEmpty() && workingDir.path() != QLatin1String("."))
            cjApi.setCacheDir(QDir(workingDir.filePath(QStringLiteral("cache/cj"))));
        if (m_testNam)
            cjApi.setNetworkAccessManager(m_testNam);

        bool anyUnmapped = false;
        for (const LoadedFbmOrder &lo : allOrders) {
            if (!orderStore.contains(lo.order.amazonOrderId)) {
                anyUnmapped = true;
                break;
            }
        }

        // Fallback discovery: fetch recent CJ orders once to link any order
        // whose orderNum matches an AmazonOrderId even if not in local JSON yet.
        QHash<QString, CjDropshippingApi::CustomerOrderDetail> cjByOrderNum;
        if (anyUnmapped) {
            logMsg(onProgress, QObject::tr("→ Checking recent CJ orders for existing Amazon FBM orders…"));
            QList<CjDropshippingApi::CustomerOrderDetail> recentCj;
            co_await cjApi.fetchOrderList({}, 1, 100, &recentCj);
            if (!cjApi.lastError().isEmpty()) {
                logMsg(onProgress, QObject::tr("  ⚠ CJ order list lookup warning: %1").arg(cjApi.lastError()));
                cjApi.clearLastError();
            } else {
                for (const auto &d : recentCj) {
                    if (!d.orderNumber.isEmpty() && !CjDropshippingApi::isCancelledStatus(d.orderStatus))
                        cjByOrderNum.insert(d.orderNumber, d);
                }
            }
        }

        bool storeDirty = false;
        for (const LoadedFbmOrder &lo : allOrders) {
            const QString &amzOid = lo.order.amazonOrderId;
            QString cjOid;
            if (orderStore.contains(amzOid)) {
                cjOid = orderStore.recordFor(amzOid).cjOrderId;
            } else if (cjByOrderNum.contains(amzOid)) {
                const auto &matched = cjByOrderNum.value(amzOid);
                cjOid = matched.cjOrderId;
                CjFulfillmentOrderRecord rec;
                rec.amazonOrderId   = amzOid;
                rec.cjOrderId       = cjOid;
                rec.storageId       = matched.storageId;
                rec.fromCountryCode = matched.fromCountryCode;
                rec.logisticName    = matched.logisticName;
                rec.orderMode       = matched.storageId.isEmpty() ? QStringLiteral("dropshipping")
                                                                  : QStringLiteral("cj_inventory");
                rec.createdAtUtc    = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
                orderStore.setRecord(rec);
                storeDirty = true;
            }

            if (cjOid.isEmpty())
                continue;

            logMsg(onProgress, QObject::tr("→ Order %1 — fetching CJ order %2…").arg(amzOid, cjOid));
            CjDropshippingApi::CustomerOrderDetail detail;
            cjApi.clearLastError();
            co_await cjApi.fetchOrderDetail(cjOid, &detail);
            if (!cjApi.lastError().isEmpty()) {
                const QString err = cjApi.lastError();
                if (err.contains(QLatin1String("not found"), Qt::CaseInsensitive)
                    || err.contains(QLatin1String("does not exist"), Qt::CaseInsensitive)
                    || err.contains(QLatin1String("1600300"))) {
                    logMsg(onProgress, QObject::tr("  ℹ CJ order %1 no longer exists — unlinking so it can be recreated.")
                                           .arg(cjOid));
                    orderStore.removeRecord(amzOid);
                    storeDirty = true;
                    continue;
                }
                logMsg(onProgress, QObject::tr("  ⚠ CJ getOrderDetail(%1): %2").arg(cjOid, err));
                // Keep known cjOrderId even if detail call temporarily failed
                detail.cjOrderId = cjOid;
                if (orderStore.contains(amzOid))
                    detail.logisticName = orderStore.recordFor(amzOid).logisticName;
            } else {
                if (CjDropshippingApi::isCancelledStatus(detail.orderStatus)) {
                    logMsg(onProgress, QObject::tr("  ℹ CJ order %1 is %2 — unlinking so it can be recreated.")
                                           .arg(cjOid, detail.orderStatus));
                    orderStore.removeRecord(amzOid);
                    storeDirty = true;
                    continue;
                }
                if (detail.cjOrderId.isEmpty())
                    detail.cjOrderId = cjOid;
                else if (detail.cjOrderId != cjOid && orderStore.contains(amzOid)) {
                    // Persist CJ's canonical orderId returned by getOrderDetail (needed by deleteOrder)
                    auto rec = orderStore.recordFor(amzOid);
                    rec.cjOrderId = detail.cjOrderId;
                    orderStore.setRecord(rec);
                    storeDirty = true;
                }
                if (!detail.trackNumber.isEmpty()) {
                    logMsg(onProgress, QObject::tr("  ✓ Tracking: %1 (%2)")
                                           .arg(detail.trackNumber, detail.logisticName));
                } else {
                    logMsg(onProgress, QObject::tr("  ⚠ CJ status: %1 (no tracking yet)")
                                           .arg(detail.orderStatus.isEmpty() ? QStringLiteral("pending")
                                                                             : detail.orderStatus));
                }
            }
            cjDetailByAmzOrder.insert(amzOid, detail);
        }
        if (storeDirty && !workingDir.path().isEmpty() && workingDir.path() != QLatin1String("."))
            orderStore.save();
    } else {
        logMsg(onProgress, QObject::tr("→ CJ API key not configured — skipping CJ tracking lookup."));
    }

    // Build OrderRow list (one row per unshipped order item)
    for (const LoadedFbmOrder &lo : allOrders) {
        const auto &ord = lo.order;
        const bool hasCj = cjDetailByAmzOrder.contains(ord.amazonOrderId);
        const auto cjDet = cjDetailByAmzOrder.value(ord.amazonOrderId);
        const QString storeLabel = storeLabelForMarketplaceId(ord.marketplaceId);

        if (ord.items.isEmpty()) {
            // Still display the order even if getOrderItems failed/returned empty
            TableMarketplaceOrders::OrderRow row;
            row.marketplaceId       = ID;
            row.amazonMarketplaceId = ord.marketplaceId;
            row.amazonRegionKey     = lo.regionKey;
            row.targetStore         = storeLabel;
            row.parentOrderSn       = ord.amazonOrderId;
            row.orderSn             = ord.amazonOrderId;
            row.targetOrderId       = ord.amazonOrderId;
            row.orderDate           = ord.purchaseDateUtc;
            row.buyerEmail          = ord.buyerEmail;
            if (hasCj) {
                row.source = QStringLiteral("CJ Dropshipping (%1)")
                    .arg(cjDet.logisticName.isEmpty() ? QStringLiteral("?") : cjDet.logisticName);
                row.sourceOrderId  = cjDet.cjOrderId;
                row.trackingNumber = cjDet.trackNumber;
                row.cjStatus       = cjDet.orderStatus;
            } else {
                row.source = QObject::tr("None");
            }
            out->append(std::move(row));
            continue;
        }

        for (const auto &it : ord.items) {
            const int remainingQty = qMax(1, it.quantityOrdered - it.quantityShipped);
            TableMarketplaceOrders::OrderRow row;
            row.marketplaceId       = ID;
            row.amazonMarketplaceId = ord.marketplaceId;
            row.amazonRegionKey     = lo.regionKey;
            row.targetStore         = storeLabel;
            row.parentOrderSn       = ord.amazonOrderId;
            row.orderSn             = it.orderItemId;
            row.targetOrderId       = ord.amazonOrderId;
            row.sku                 = it.sellerSku;
            row.quantity            = remainingQty;
            row.orderDate           = ord.purchaseDateUtc;
            row.iossNumber          = it.iossNumber;
            row.buyerEmail          = ord.buyerEmail;
            row.productTitle        = it.title;

            if (hasCj) {
                row.source = QStringLiteral("CJ Dropshipping (%1)")
                    .arg(cjDet.logisticName.isEmpty() ? QStringLiteral("?") : cjDet.logisticName);
                row.sourceOrderId  = cjDet.cjOrderId;
                row.trackingNumber = cjDet.trackNumber;
                row.cjStatus       = cjDet.orderStatus;
            } else {
                row.source = QObject::tr("None");
            }
            out->append(std::move(row));
        }
    }
}

QCoro::Task<void> AmazonFbmOrderFulfillmentMarketplace::buildShipmentCandidates(
    QSettings *settings,
    QDir workingDir,
    QList<TableMarketplaceOrders::OrderRow> selectedRows,
    QList<OrderShipmentCandidate> *out,
    QStringList *errorsOut,
    ProgressFn onProgress)
{
    if (out) out->clear();
    if (errorsOut) errorsOut->clear();
    if (!out || !settings)
        co_return;

    const auto secretLookup = [this, settings](const QString &k) {
        return _lookupSecret(settings, k);
    };
    const QString cjApiKey = secretLookup(CjSettingsSection::KEY_API_KEY).trimmed();
    if (cjApiKey.isEmpty()) {
        if (errorsOut) {
            errorsOut->append(QObject::tr(
                "CJ Dropshipping API key is not configured — set it in Settings."));
        }
        co_return;
    }

    const QString clientId     = secretLookup(QStringLiteral("AmazonApi/lwaClientId")).trimmed();
    const QString clientSecret = secretLookup(QStringLiteral("AmazonApi/lwaClientSecret")).trimmed();
    const QList<AmazonRegionAccount> accounts = configuredAmazonRegions(settings, secretLookup);
    if (clientId.isEmpty() || clientSecret.isEmpty() || accounts.isEmpty()) {
        if (errorsOut) {
            errorsOut->append(QObject::tr(
                "Amazon SP-API credentials are not configured — check Settings."));
        }
        co_return;
    }

    // Group selected rows by AmazonOrderId
    QMap<QString, QList<TableMarketplaceOrders::OrderRow>> byOrder;
    QStringList orderSequence;
    for (const auto &row : selectedRows) {
        if (row.isReturnRequest)
            continue;
        const QString oid = !row.parentOrderSn.isEmpty() ? row.parentOrderSn : row.targetOrderId;
        if (oid.isEmpty())
            continue;
        if (!byOrder.contains(oid))
            orderSequence.append(oid);
        byOrder[oid].append(row);
    }
    if (orderSequence.isEmpty())
        co_return;

    CjDropshippingApi cjApi(cjApiKey);
    if (!workingDir.path().isEmpty() && workingDir.path() != QLatin1String("."))
        cjApi.setCacheDir(QDir(workingDir.filePath(QStringLiteral("cache/cj"))));
    if (m_testNam)
        cjApi.setNetworkAccessManager(m_testNam);

    // 1. Load CJ SKU mappings
    CjSkuMappingStore skuMappings(workingDir);
    if (!workingDir.path().isEmpty() && workingDir.path() != QLatin1String("."))
        skuMappings.load();
    bool skuMappingsDirty = false;

    // 2. Build live CJ Private Inventory pool (exact WebsiteEcom two-case allocation)
    const QString defaultStorageId =
        settings->value(CjSettingsSection::KEY_STORAGE_ID).toString().trimmed();
    CjPrivateInventoryPool pool(defaultStorageId);

    logMsg(onProgress, QObject::tr("→ Fetching CJ warehouses…"));
    QList<CjDropshippingApi::Warehouse> warehouses;
    co_await cjApi.fetchWarehouses(&warehouses);
    if (!cjApi.lastError().isEmpty()) {
        logMsg(onProgress, QObject::tr("  ⚠ CJ warehouse list warning: %1").arg(cjApi.lastError()));
        cjApi.clearLastError();
    } else {
        for (const auto &wh : warehouses)
            pool.setWarehouseCountry(wh.storageId, wh.countryCode);
    }

    logMsg(onProgress, QObject::tr("→ Fetching live CJ Private Inventory…"));
    QList<CjDropshippingApi::PrivateStock> privStock;
    co_await cjApi.fetchPrivateInventory(defaultStorageId, {}, &privStock);
    if (!cjApi.lastError().isEmpty()) {
        logMsg(onProgress, QObject::tr("  ⚠ CJ private inventory warning: %1").arg(cjApi.lastError()));
        cjApi.clearLastError();
    } else {
        QSet<QString> seenUids;
        for (const auto &ps : privStock) {
            if (!ps.uid.isEmpty()) {
                if (seenUids.contains(ps.uid))
                    continue;
                seenUids.insert(ps.uid);
            }
            if (ps.available > 0)
                pool.addStock(ps.storageId, ps.vid, ps.sku, ps.available);
        }
        logMsg(onProgress, QObject::tr("  ✓ Loaded %1 CJ private stock record(s)").arg(privStock.size()));
    }

    // 3. Process each Amazon FBM order
    for (const QString &amzOid : orderSequence) {
        const auto &group = byOrder[amzOid];
        const auto &firstRow = group.first();

        const AmazonRegionAccount *acc =
            findRegionAccount(accounts, firstRow.amazonRegionKey, firstRow.amazonMarketplaceId);
        if (!acc) {
            if (errorsOut) {
                errorsOut->append(QObject::tr(
                    "Order %1: no configured Amazon SP-API credentials for region '%2' / marketplace '%3'.")
                    .arg(amzOid, firstRow.amazonRegionKey, firstRow.amazonMarketplaceId));
            }
            continue;
        }

        // 3a. Fetch shipping address via SP-API RDT
        logMsg(onProgress, QObject::tr("→ Fetching shipping address for Amazon order %1…").arg(amzOid));
        AmazonInventoryApi amzApi(clientId, clientSecret, acc->refreshToken, acc->sellerId,
                                  !firstRow.amazonMarketplaceId.isEmpty() ? firstRow.amazonMarketplaceId
                                                                          : acc->primaryMarketplaceId);
        if (m_testNam)
            amzApi.setNetworkAccessManager(m_testNam);

        AmazonInventoryApi::FbmOrderAddress amzAddr;
        QString buyerEmail = firstRow.buyerEmail;
        co_await amzApi.fetchFbmOrderAddress(amzOid, &amzAddr, &buyerEmail);
        if (!amzApi.lastError().isEmpty()) {
            if (errorsOut) {
                errorsOut->append(QObject::tr("Order %1: %2").arg(amzOid, amzApi.lastError()));
            }
            continue;
        }

        ShippingAddress addr;
        addr.name         = amzAddr.name;
        addr.addressLine1 = amzAddr.addressLine1;
        addr.addressLine2 = amzAddr.addressLine2;
        addr.city         = amzAddr.city;
        addr.region       = amzAddr.stateOrRegion;
        addr.postalCode   = amzAddr.postalCode;
        addr.countryCode  = amzAddr.countryCode;
        addr.phone        = amzAddr.phone;
        if (!addr.isValid()) {
            if (errorsOut) {
                errorsOut->append(QObject::tr(
                    "Order %1: incomplete shipping address returned by Amazon (name/address/postal missing).")
                    .arg(amzOid));
            }
            continue;
        }

        // 3b. Resolve each Amazon SKU -> CJ vid
        QList<CjDropshippingApi::CustomerOrderProduct> cjProducts;
        QList<CjPrivateInventoryPool::RequiredItem> poolItems;
        QStringList skusDisplay;
        QString iossNumber;
        bool missingMapping = false;
        bool alreadyHasCjOrTracking = false;

        for (const auto &row : group) {
            if (!row.sourceOrderId.isEmpty() || !row.trackingNumber.isEmpty())
                alreadyHasCjOrTracking = true;
            if (iossNumber.isEmpty() && !row.iossNumber.trimmed().isEmpty())
                iossNumber = row.iossNumber.trimmed();

            const QString rawSku = row.sku.trimmed();
            const QString baseSku = stripFbmSuffix(rawSku);
            skusDisplay.append(rawSku);

            CjSkuMapping mapping = skuMappings.mappingFor(rawSku);
            if (!mapping.isValid() && baseSku != rawSku)
                mapping = skuMappings.mappingFor(baseSku);

            QString cjVid = mapping.cjVid.trimmed();
            QString cjSku = mapping.cjVariantSku.trimmed();

            // Auto-resolve missing vid from cjVariantSku or directly from baseSku
            if (cjVid.isEmpty()) {
                const QString lookupSku = !cjSku.isEmpty() ? cjSku : baseSku;
                if (!lookupSku.isEmpty()) {
                    logMsg(onProgress, QObject::tr("  Resolving CJ variant for SKU %1…").arg(lookupSku));
                    CjDropshippingApi::Variant resolved;
                    cjApi.clearLastError();
                    co_await cjApi.fetchVariantBySku(lookupSku, &resolved);
                    if (!resolved.vid.isEmpty()) {
                        cjVid = resolved.vid;
                        if (cjSku.isEmpty())
                            cjSku = resolved.variantSku.isEmpty() ? lookupSku : resolved.variantSku;
                        CjSkuMapping updated = mapping;
                        updated.amazonSku    = baseSku;
                        updated.cjVid        = cjVid;
                        updated.cjVariantSku = cjSku;
                        if (updated.cjPid.isEmpty())
                            updated.cjPid = resolved.pid;
                        if (updated.cjSpu.isEmpty())
                            updated.cjSpu = CjSkuMappingStore::extractCjSpu(cjSku);
                        if (updated.variantLabel.isEmpty())
                            updated.variantLabel = resolved.variantKey;
                        skuMappings.setMapping(updated);
                        skuMappingsDirty = true;
                    }
                }
            }

            if (cjVid.isEmpty()) {
                if (errorsOut) {
                    errorsOut->append(QObject::tr(
                        "Order %1: could not resolve CJ variant (vid) for SKU '%2' (map it in 'Amz FBM offer' tab).")
                        .arg(amzOid, rawSku));
                }
                missingMapping = true;
                break;
            }

            const int qty = qMax(1, row.quantity);
            cjProducts.append({cjVid, qty, row.orderSn});
            poolItems.append({cjVid, cjSku, qty});
        }

        if (missingMapping || cjProducts.isEmpty())
            continue;

        // 3c. Reserve from live CJ Private Inventory pool (Case 1 vs Case 2)
        const CjPrivateInventoryPool::Reservation reservation = pool.tryReserveOrder(poolItems);
        const bool usesPrivateInventory = reservation.ok;
        const QString storageId = usesPrivateInventory ? reservation.storageId : QString();
        const QString fromCc    = usesPrivateInventory ? reservation.fromCountryCode : QStringLiteral("CN");
        const QString orderMode = usesPrivateInventory ? QStringLiteral("cj_inventory")
                                                       : QStringLiteral("dropshipping");

        // 3d. Calculate freight from origin warehouse -> customer country
        const int maxShippingDays =
            settings->value(CjSettingsSection::KEY_MAX_SHIPPING_DAYS, 15).toInt();
        const QString preferredLogistic =
            settings->value(CjSettingsSection::KEY_PREFERRED_LOGISTIC).toString().trimmed();

        logMsg(onProgress, QObject::tr("  Calculating CJ freight (%1 → %2, target ≤%3d) for %4…")
                               .arg(fromCc, addr.countryCode)
                               .arg(maxShippingDays > 0 ? maxShippingDays : 15)
                               .arg(amzOid));
        QList<CjDropshippingApi::FreightOption> freightOptions;
        cjApi.clearLastError();
        co_await cjApi.calculateFreight(fromCc, addr.countryCode, cjProducts, &freightOptions);
        if (!cjApi.lastError().isEmpty()) {
            logMsg(onProgress, QObject::tr("  ⚠ CJ freightCalculate warning: %1").arg(cjApi.lastError()));
            cjApi.clearLastError();
        }
        const QList<CjDropshippingApi::FreightOption> sortedFreight =
            CjDropshippingApi::sortFreightOptions(freightOptions, preferredLogistic, maxShippingDays);
        double estPostageUsd = 0.0;
        QString estAging;
        const QString chosenLogistic =
            CjDropshippingApi::pickLogisticName(sortedFreight, preferredLogistic,
                                                &estPostageUsd, maxShippingDays, &estAging);

        // 3e. EU IOSS resolution (applies only on non-EU -> EU-27 imports)
        const bool needsEuImportIoss =
            CjDropshippingApi::isEuMemberState(addr.countryCode)
            && !CjDropshippingApi::isEuMemberState(fromCc);
        const int configuredIossType =
            settings->value(CjSettingsSection::KEY_IOSS_TYPE, 0).toInt();
        const QString configuredIossNumber =
            settings->value(CjSettingsSection::KEY_IOSS_NUMBER).toString().trimmed().toUpper();

        int effectiveIossType = 0;
        QString effectiveIossNumber;
        QString iossLabel;
        if (needsEuImportIoss) {
            if (configuredIossType == 2) {
                effectiveIossType = 2;
                effectiveIossNumber = !configuredIossNumber.isEmpty() ? configuredIossNumber : iossNumber;
                if (effectiveIossNumber.isEmpty()) {
                    if (errorsOut) {
                        errorsOut->append(QObject::tr(
                            "Order %1 (to %2): CJ EU IOSS Mode is set to 'Own IOSS (2)', "
                            "but 'EU IOSS Number' is empty in Settings → CJ Dropshipping.")
                            .arg(amzOid, addr.countryCode));
                    }
                    pool.releaseReservation(reservation);
                    continue;
                }
                iossLabel = !configuredIossNumber.isEmpty()
                    ? QObject::tr("Own IOSS (%1)").arg(effectiveIossNumber)
                    : QObject::tr("Amazon IOSS (%1)").arg(effectiveIossNumber);
            } else if (configuredIossType == 1) {
                effectiveIossType = 1;
                iossLabel = QObject::tr("No IOSS");
            } else if (configuredIossType == 3) {
                effectiveIossType = 3;
                iossLabel = QObject::tr("CJ IOSS");
            } else {
                // Auto (0): prefer Amazon order's deemed-supplier IOSS if present, else configured Own IOSS
                if (!iossNumber.isEmpty()) {
                    effectiveIossType = 2;
                    effectiveIossNumber = iossNumber;
                    iossLabel = QObject::tr("Amazon IOSS (%1)").arg(effectiveIossNumber);
                } else if (!configuredIossNumber.isEmpty()) {
                    effectiveIossType = 2;
                    effectiveIossNumber = configuredIossNumber;
                    iossLabel = QObject::tr("Own IOSS (%1)").arg(effectiveIossNumber);
                }
            }
        }

        // 3f. Build exact createOrderV2 JSON (payType=3 ALWAYS, unpaid)
        const QJsonObject payload = CjDropshippingApi::buildCustomerOrderV2Payload(
            amzOid,
            addr.name,
            addr.addressLine1,
            addr.addressLine2,
            addr.city,
            addr.region,
            addr.postalCode,
            addr.countryCode,
            addr.phone,
            buyerEmail,
            cjProducts,
            chosenLogistic,
            storageId,
            fromCc,
            QStringLiteral("Amazon FBM order %1").arg(amzOid),
            effectiveIossType,
            effectiveIossNumber);

        FulfillmentRequest request;
        request.fulfillmentOrderId = amzOid;
        request.comment            = QStringLiteral("Amazon FBM order %1").arg(amzOid);
        request.address            = addr;
        for (const auto &row : group) {
            request.items.append({row.sku, row.orderSn, qMax(1, row.quantity)});
        }

        OrderShipmentCandidate c;
        c.request             = request;
        c.payload             = payload;
        c.skus                = skusDisplay;
        c.marketplaceOrderId  = amzOid;
        c.amazonRegionKey     = acc->regionKey;
        c.amazonMarketplaceId = firstRow.amazonMarketplaceId;
        c.cjStorageId         = storageId;
        c.cjFromCountryCode   = fromCc;
        c.cjLogisticName      = chosenLogistic;
        c.cjOrderMode         = orderMode;
        c.freightOptions      = sortedFreight;

        for (int idx = 0; idx < group.size() && idx < poolItems.size(); ++idx) {
            const QString &sku = group.at(idx).sku;
            const auto &pi = poolItems.at(idx);
            const int rem = usesPrivateInventory
                ? pool.remainingStock(storageId, pi.vid, pi.cjSku)
                : 0;
            c.remainingCjStockBySku.insert(sku, rem);
        }

        QStringList notes;
        if (usesPrivateInventory) {
            c.modeLabel = QObject::tr("CJ Private Inventory (%1)").arg(fromCc);
        } else {
            c.modeLabel = QObject::tr("CJ Dropshipping (CN)");
            notes << QObject::tr("⚠ Not in CJ private inventory (CN dropshipping fallback)");
        }
        if (!iossLabel.isEmpty())
            notes << iossLabel;
        if (sortedFreight.isEmpty()) {
            notes << (estPostageUsd > 0.0
                      ? QObject::tr("%1 (~$%2)").arg(chosenLogistic).arg(estPostageUsd, 0, 'f', 2)
                      : chosenLogistic);
        }
        if (alreadyHasCjOrTracking)
            notes << QObject::tr("⚠ already has CJ order / tracking");

        c.note             = notes.join(QStringLiteral(" · "));
        c.checkedByDefault = usesPrivateInventory && !alreadyHasCjOrTracking;
        out->append(std::move(c));
    }

    if (skuMappingsDirty && !workingDir.path().isEmpty() && workingDir.path() != QLatin1String("."))
        skuMappings.save();
}

QCoro::Task<void> AmazonFbmOrderFulfillmentMarketplace::createFulfillmentOrders(
    QSettings *settings,
    QDir workingDir,
    QList<OrderShipmentCandidate> checkedCandidates,
    QStringList *resultsOut,
    ProgressFn onProgress)
{
    if (resultsOut) resultsOut->clear();
    if (!resultsOut || !settings || checkedCandidates.isEmpty())
        co_return;

    const auto secretLookup = [this, settings](const QString &k) {
        return _lookupSecret(settings, k);
    };
    const QString cjApiKey = secretLookup(CjSettingsSection::KEY_API_KEY).trimmed();
    if (cjApiKey.isEmpty()) {
        resultsOut->append(QObject::tr("✗ CJ Dropshipping API key is not configured."));
        co_return;
    }

    CjDropshippingApi cjApi(cjApiKey);
    if (!workingDir.path().isEmpty() && workingDir.path() != QLatin1String("."))
        cjApi.setCacheDir(QDir(workingDir.filePath(QStringLiteral("cache/cj"))));
    if (m_testNam)
        cjApi.setNetworkAccessManager(m_testNam);

    CjFulfillmentOrderStore orderStore(workingDir);
    if (!workingDir.path().isEmpty() && workingDir.path() != QLatin1String("."))
        orderStore.load();

    QStringList createdCjIds;
    QStringList invCjIds;
    QStringList dsCjIds;
    bool storeDirty = false;

    for (const OrderShipmentCandidate &c : checkedCandidates) {
        logMsg(onProgress, QObject::tr("→ Creating unpaid CJ order for %1 (%2)…")
                               .arg(c.marketplaceOrderId, c.modeLabel));
        QJsonObject payload = c.payload;
        CjDropshippingApi::CustomerOrderResult res;
        cjApi.clearLastError();
        co_await cjApi.createUnpaidOrderV2(payload, &res);

        // If CJ rejects because a cancelled order previously used this exact orderNumber,
        // retry once with a short unique suffix (e.g. "403-...-R2").
        if (!res.success) {
            const QString errLow = (!res.message.isEmpty() ? res.message : cjApi.lastError()).toLower();
            if (errLow.contains(QLatin1String("exist"))
                || errLow.contains(QLatin1String("duplicate"))
                || errLow.contains(QLatin1String("repeat"))) {
                const QString suffixed = payload.value(QStringLiteral("orderNumber")).toString()
                    + QStringLiteral("-R") + QDateTime::currentDateTimeUtc().toString(QStringLiteral("HHmmss"));
                payload.insert(QStringLiteral("orderNumber"), suffixed);
                logMsg(onProgress, QObject::tr("  ↻ Order number already used in CJ; retrying as %1…").arg(suffixed));
                cjApi.clearLastError();
                res = {};
                co_await cjApi.createUnpaidOrderV2(payload, &res);
            }
        }

        if (!res.success || res.cjOrderId.isEmpty()) {
            const QString err = !res.message.isEmpty() ? res.message : cjApi.lastError();
            resultsOut->append(QObject::tr("✗ %1 failed: %2").arg(c.marketplaceOrderId, err));
            continue;
        }

        createdCjIds.append(res.cjOrderId);
        if (c.cjOrderMode == QLatin1String("cj_inventory"))
            invCjIds.append(res.cjOrderId);
        else
            dsCjIds.append(res.cjOrderId);

        CjFulfillmentOrderRecord rec;
        rec.amazonOrderId   = c.marketplaceOrderId;
        rec.cjOrderId       = res.cjOrderId;
        rec.storageId       = c.cjStorageId;
        rec.fromCountryCode = c.cjFromCountryCode;
        rec.logisticName    = c.cjLogisticName;
        rec.orderMode       = c.cjOrderMode;
        rec.createdAtUtc    = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        orderStore.setRecord(rec);
        storeDirty = true;

        resultsOut->append(QObject::tr("✓ %1 → CJ order %2 (%3, UNPAID)")
                               .arg(c.marketplaceOrderId, res.cjOrderId, c.modeLabel));
    }

    if (storeDirty && !workingDir.path().isEmpty() && workingDir.path() != QLatin1String("."))
        orderStore.save();

    // Consolidate created unpaid CJ orders into CJ Cart / Parent Payment Order
    // (exact WebsiteEcom addCart -> addCartConfirm -> saveGenerateParentOrder flow,
    // splitting inventory vs dropshipping automatically if CJ rejects mixing them).
    auto consolidateGroup = [&cjApi, &onProgress](const QStringList &ids,
                                                  const QString &label,
                                                  QString *summaryOut) -> QCoro::Task<bool> {
        if (ids.isEmpty())
            co_return true;
        logMsg(onProgress, QObject::tr("→ Adding %1 CJ order(s) (%2) to cart…").arg(ids.size()).arg(label));
        cjApi.clearLastError();
        co_await cjApi.addOrdersToCart(ids);
        if (!cjApi.lastError().isEmpty()) {
            if (summaryOut) *summaryOut = cjApi.lastError();
            co_return false;
        }
        QString shipmentsId;
        cjApi.clearLastError();
        co_await cjApi.confirmCartOrders(ids, &shipmentsId);
        if (!cjApi.lastError().isEmpty()) {
            if (summaryOut) *summaryOut = cjApi.lastError();
            co_return false;
        }
        QString parentOrderId;
        if (!shipmentsId.isEmpty()) {
            cjApi.clearLastError();
            co_await cjApi.generateParentOrder(shipmentsId, &parentOrderId);
            if (!cjApi.lastError().isEmpty()) {
                if (summaryOut) *summaryOut = cjApi.lastError();
                co_return false;
            }
        }
        if (summaryOut) {
            *summaryOut = parentOrderId.isEmpty()
                ? QObject::tr("Added to CJ Cart (%1)").arg(kCjCartUrl)
                : QObject::tr("CJ Parent Payment Order: %1 (%2)").arg(parentOrderId, kCjAwaitingPaymentUrl);
        }
        co_return true;
    };

    if (!createdCjIds.isEmpty()) {
        QString cartMsg;
        const bool okAll = co_await consolidateGroup(createdCjIds, QStringLiteral("combined"), &cartMsg);
        if (okAll) {
            resultsOut->append(QString());
            resultsOut->append(QObject::tr("UNPAID — review & pay in CJ dashboard:\n%1").arg(cartMsg));
        } else if (!invCjIds.isEmpty() && !dsCjIds.isEmpty()) {
            QString invMsg, dsMsg;
            const bool okInv = co_await consolidateGroup(invCjIds, QStringLiteral("private inventory"), &invMsg);
            const bool okDs  = co_await consolidateGroup(dsCjIds, QStringLiteral("dropshipping"), &dsMsg);
            resultsOut->append(QString());
            resultsOut->append(QObject::tr("CJ required separate carts (Inventory vs Dropshipping):"));
            resultsOut->append(QObject::tr("  Inventory: %1").arg(okInv ? invMsg : (QStringLiteral("warning: ") + invMsg)));
            resultsOut->append(QObject::tr("  Dropshipping: %1").arg(okDs ? dsMsg : (QStringLiteral("warning: ") + dsMsg)));
        } else {
            resultsOut->append(QString());
            resultsOut->append(QObject::tr("Note: orders were created UNPAID in CJ, but cart consolidation reported: %1\n"
                                           "Review & pay at: %2")
                                   .arg(cartMsg, kCjAwaitingPaymentUrl));
        }
    }
}

QCoro::Task<void> AmazonFbmOrderFulfillmentMarketplace::syncOrders(
    QSettings *settings,
    QDir,
    QList<TableMarketplaceOrders::OrderRow> rows,
    int *syncedOrdersOut,
    int *syncedItemsOut,
    ProgressFn onProgress)
{
    if (syncedOrdersOut) *syncedOrdersOut = 0;
    if (syncedItemsOut)  *syncedItemsOut  = 0;
    if (!settings)
        co_return;

    const auto secretLookup = [this, settings](const QString &k) {
        return _lookupSecret(settings, k);
    };
    const QString clientId     = secretLookup(QStringLiteral("AmazonApi/lwaClientId")).trimmed();
    const QString clientSecret = secretLookup(QStringLiteral("AmazonApi/lwaClientSecret")).trimmed();
    const QList<AmazonRegionAccount> accounts = configuredAmazonRegions(settings, secretLookup);
    if (clientId.isEmpty() || clientSecret.isEmpty() || accounts.isEmpty()) {
        logMsg(onProgress, QObject::tr("✗ Amazon SP-API credentials are not configured."));
        co_return;
    }

    // Index metadata (amazonMarketplaceId, amazonRegionKey) per parentOrderSn
    QHash<QString, TableMarketplaceOrders::OrderRow> metaByParent;
    for (const auto &r : rows) {
        const QString key = !r.parentOrderSn.isEmpty() ? r.parentOrderSn : r.targetOrderId;
        if (!key.isEmpty() && !metaByParent.contains(key))
            metaByParent.insert(key, r);
    }

    const TableMarketplaceOrders::SyncPlan syncPlan = TableMarketplaceOrders::buildSyncPlan(rows);
    for (const QString &msg : syncPlan.skippedMessages)
        logMsg(onProgress, msg);

    int successOrders = 0;
    int successItems  = 0;

    for (const auto &batch : syncPlan.batches) {
        const auto meta = metaByParent.value(batch.parentOrderSn);
        const AmazonRegionAccount *acc =
            findRegionAccount(accounts, meta.amazonRegionKey, meta.amazonMarketplaceId);
        if (!acc || meta.amazonMarketplaceId.isEmpty()) {
            logMsg(onProgress, QObject::tr("Skipping Amazon order %1: missing marketplaceId or regional SP-API credentials.")
                                   .arg(batch.parentOrderSn));
            continue;
        }

        AmazonInventoryApi amzApi(clientId, clientSecret, acc->refreshToken, acc->sellerId,
                                  meta.amazonMarketplaceId);
        if (m_testNam)
            amzApi.setNetworkAccessManager(m_testNam);

        bool allPackagesOk = true;
        int orderItemsCount = 0;
        const QDateTime shipDateUtc = QDateTime::currentDateTimeUtc();

        for (int pkgIdx = 0; pkgIdx < batch.packages.size(); ++pkgIdx) {
            const ShipmentPackage &pkg = batch.packages.at(pkgIdx);
            QString carrierCode;
            QString carrierName;
            AmazonInventoryApi::mapCarrierForAmazon(pkg.tracking.carrierName,
                                                    &carrierCode, &carrierName);

            QList<AmazonInventoryApi::ShipmentConfirmItem> confirmItems;
            for (const MarketOrder &mo : pkg.items)
                confirmItems.append({mo.itemId, qMax(1, mo.quantity)});

            logMsg(onProgress, QObject::tr("→ Confirming Amazon FBM order %1 (%2 item(s)) on %3: tracking %4 (carrier: %5%6)…")
                                   .arg(batch.parentOrderSn)
                                   .arg(confirmItems.size())
                                   .arg(storeLabelForMarketplaceId(meta.amazonMarketplaceId),
                                        pkg.tracking.trackingNumber,
                                        carrierCode,
                                        carrierName.isEmpty() ? QString()
                                                              : QStringLiteral(" / ") + carrierName));

            bool ok = false;
            co_await amzApi.confirmFbmShipment(
                batch.parentOrderSn,
                meta.amazonMarketplaceId,
                QString::number(pkgIdx + 1),
                carrierCode,
                carrierName,
                pkg.tracking.carrierName,
                pkg.tracking.trackingNumber,
                shipDateUtc,
                confirmItems,
                &ok);

            if (ok) {
                orderItemsCount += confirmItems.size();
            } else {
                allPackagesOk = false;
                logMsg(onProgress, QObject::tr("  ✗ Failed to confirm Amazon order %1: %2")
                                       .arg(batch.parentOrderSn, amzApi.lastError()));
            }
        }

        if (allPackagesOk && orderItemsCount > 0) {
            logMsg(onProgress, QObject::tr("  ✓ Confirmed shipment for Amazon order %1 (%2 item(s)).")
                                   .arg(batch.parentOrderSn).arg(orderItemsCount));
            ++successOrders;
            successItems += orderItemsCount;
        }
    }

    if (syncedOrdersOut) *syncedOrdersOut = successOrders;
    if (syncedItemsOut)  *syncedItemsOut  = successItems;
}

QCoro::Task<void> AmazonFbmOrderFulfillmentMarketplace::deleteUnpaidCjOrder(
    QSettings *settings,
    QDir workingDir,
    QString amazonOrderId,
    QString cjOrderId,
    bool *okOut,
    QString *messageOut)
{
    if (okOut) *okOut = false;
    if (messageOut) messageOut->clear();

    const QString amzOid = amazonOrderId.trimmed();
    QString targetCjId = cjOrderId.trimmed();

    CjFulfillmentOrderStore orderStore(workingDir);
    if (!workingDir.path().isEmpty() && workingDir.path() != QLatin1String("."))
        orderStore.load();
    if (targetCjId.isEmpty() && orderStore.contains(amzOid))
        targetCjId = orderStore.recordFor(amzOid).cjOrderId;

    const auto secretLookup = [this, settings](const QString &k) {
        return _lookupSecret(settings, k);
    };
    const QString cjApiKey = secretLookup(CjSettingsSection::KEY_API_KEY).trimmed();

    QString statusNote;
    if (!cjApiKey.isEmpty() && !targetCjId.isEmpty()) {
        CjDropshippingApi cjApi(cjApiKey);
        if (!workingDir.path().isEmpty() && workingDir.path() != QLatin1String("."))
            cjApi.setCacheDir(QDir(workingDir.filePath(QStringLiteral("cache/cj"))));
        if (m_testNam)
            cjApi.setNetworkAccessManager(m_testNam);

        // Fetch current status & canonical numeric orderId first
        CjDropshippingApi::CustomerOrderDetail detail;
        co_await cjApi.fetchOrderDetail(targetCjId, &detail);
        const QString status = detail.orderStatus.trimmed().toUpper();
        const QString canonicalId = !detail.cjOrderId.isEmpty() ? detail.cjOrderId : targetCjId;

        if (!detail.trackNumber.isEmpty()
            || status == QLatin1String("PAID")
            || status == QLatin1String("UNSHIPPED")
            || status == QLatin1String("SHIPPED")
            || status == QLatin1String("DELIVERED")) {
            if (messageOut) {
                *messageOut = QObject::tr(
                    "Refusing to delete CJ order %1 because its status is '%2' (already paid/shipped).")
                    .arg(canonicalId, status);
            }
            co_return;
        }

        if (status == QLatin1String("CREATED") || status == QLatin1String("IN_CART")) {
            bool delOk = false;
            cjApi.clearLastError();
            co_await cjApi.deleteOrder(canonicalId, &delOk);
            if (!delOk && canonicalId != targetCjId) {
                cjApi.clearLastError();
                co_await cjApi.deleteOrder(targetCjId, &delOk);
            }
            if (delOk) {
                statusNote = QObject::tr("Deleted CJ order %1 (was %2) from CJ Dropshipping.")
                                 .arg(canonicalId, status);
            } else {
                statusNote = QObject::tr("Unlinked locally (CJ deleteOrder returned: %1).")
                                 .arg(cjApi.lastError());
            }
        } else if (CjDropshippingApi::isCancelledStatus(status)) {
            statusNote = QObject::tr("CJ order %1 was already %2 — unlinked locally.")
                             .arg(canonicalId, status);
        } else {
            statusNote = QObject::tr("Unlinked CJ order %1 locally (CJ status: %2).")
                             .arg(canonicalId, status.isEmpty() ? QStringLiteral("unknown") : status);
        }
    } else {
        statusNote = QObject::tr("Unlinked local CJ order record for %1.").arg(amzOid);
    }

    orderStore.removeRecord(amzOid);
    if (!workingDir.path().isEmpty() && workingDir.path() != QLatin1String("."))
        orderStore.save();

    if (okOut) *okOut = true;
    if (messageOut) *messageOut = statusNote;
}

QString AmazonFbmOrderFulfillmentMarketplace::continentLabelForRegion(const QString &regionKey)
{
    if (regionKey == QLatin1String("eu")) return QStringLiteral("Europe (EU)");
    if (regionKey == QLatin1String("na")) return QStringLiteral("America (NA)");
    if (regionKey == QLatin1String("jp")) return QStringLiteral("Japan (JP)");
    if (regionKey == QLatin1String("ae")) return QStringLiteral("UAE (AE)");
    if (regionKey == QLatin1String("sa")) return QStringLiteral("Saudi Arabia (SA)");
    return regionKey.toUpper();
}

QList<AmazonFbmOrderFulfillmentMarketplace::CrossRegionFbmUpdate>
AmazonFbmOrderFulfillmentMarketplace::collectCrossRegionFbmUpdates(
    const QList<OrderShipmentCandidate> &succeededCandidates)
{
    // Group by (fbmSku.toLower(), originRegionKey) keeping the lowest remaining stock.
    QHash<QString, CrossRegionFbmUpdate> byKey;
    QStringList orderKeys;
    for (const OrderShipmentCandidate &c : succeededCandidates) {
        if (c.amazonRegionKey.isEmpty())
            continue;
        for (auto it = c.remainingCjStockBySku.constBegin();
             it != c.remainingCjStockBySku.constEnd(); ++it) {
            const QString sku = it.key().trimmed();
            if (sku.isEmpty())
                continue;
            const QString key = sku.toLower() + QChar(u'\0') + c.amazonRegionKey;
            if (!byKey.contains(key)) {
                orderKeys.append(key);
                byKey.insert(key, {sku, c.amazonRegionKey, qMax(0, it.value())});
            } else {
                byKey[key].newQuantity = qMin(byKey[key].newQuantity, qMax(0, it.value()));
            }
        }
    }
    QList<CrossRegionFbmUpdate> out;
    for (const QString &k : orderKeys)
        out.append(byKey.value(k));
    return out;
}

QStringList AmazonFbmOrderFulfillmentMarketplace::otherConfiguredContinentNames(
    QSettings *settings,
    const QString &excludeRegionKey) const
{
    const auto secretLookup = [this, settings](const QString &k) {
        return _lookupSecret(settings, k);
    };
    const QList<AmazonRegionAccount> accounts = configuredAmazonRegions(settings, secretLookup);
    QStringList names;
    for (const auto &acc : accounts) {
        if (acc.regionKey != excludeRegionKey && !acc.sellerId.isEmpty())
            names << continentLabelForRegion(acc.regionKey);
    }
    return names;
}

namespace {
int extractFbmDefaultQuantity(const QJsonObject &listingBody)
{
    // 1. attributes.fulfillment_availability[]
    const QJsonArray attrFa = listingBody.value(QStringLiteral("attributes")).toObject()
                                  .value(QStringLiteral("fulfillment_availability")).toArray();
    for (const QJsonValue &v : attrFa) {
        const QJsonObject o = v.toObject();
        const QString ch = o.value(QStringLiteral("fulfillment_channel_code")).toString();
        if (ch.isEmpty() || ch == QLatin1String("DEFAULT")) {
            if (o.contains(QStringLiteral("quantity")))
                return o.value(QStringLiteral("quantity")).toInt(-1);
        }
    }
    // 2. top-level fulfillmentAvailability[]
    const QJsonArray topFa = listingBody.value(QStringLiteral("fulfillmentAvailability")).toArray();
    for (const QJsonValue &v : topFa) {
        const QJsonObject o = v.toObject();
        const QString ch = o.value(QStringLiteral("fulfillmentChannelCode")).toString();
        if (ch.isEmpty() || ch == QLatin1String("DEFAULT")) {
            if (o.contains(QStringLiteral("quantity")))
                return o.value(QStringLiteral("quantity")).toInt(-1);
        }
    }
    return -1;
}
} // namespace

QCoro::Task<void> AmazonFbmOrderFulfillmentMarketplace::updateFbmInventoryInOtherContinents(
    QSettings *settings,
    QDir,
    QList<CrossRegionFbmUpdate> updates,
    int *updatedCountOut,
    int *failedCountOut,
    ProgressFn onProgress)
{
    if (updatedCountOut) *updatedCountOut = 0;
    if (failedCountOut)  *failedCountOut  = 0;
    if (!settings || updates.isEmpty())
        co_return;

    const auto secretLookup = [this, settings](const QString &k) {
        return _lookupSecret(settings, k);
    };
    const QString clientId     = secretLookup(QStringLiteral("AmazonApi/lwaClientId")).trimmed();
    const QString clientSecret = secretLookup(QStringLiteral("AmazonApi/lwaClientSecret")).trimmed();
    const QString tokenEu      = secretLookup(QStringLiteral("AmazonApi/eu/lwaRefreshToken")).trimmed();
    const QString tokenNa      = secretLookup(QStringLiteral("AmazonApi/na/lwaRefreshToken")).trimmed();
    const QString tokenJp      = secretLookup(QStringLiteral("AmazonApi/jp/lwaRefreshToken")).trimmed();
    const QString tokenAe      = secretLookup(QStringLiteral("AmazonApi/ae/lwaRefreshToken")).trimmed();
    const QString tokenSa      = secretLookup(QStringLiteral("AmazonApi/sa/lwaRefreshToken")).trimmed();
    const QString sellerEu     = settings->value(QStringLiteral("AmazonApi/eu/sellerId")).toString().trimmed();
    const QString sellerNa     = settings->value(QStringLiteral("AmazonApi/na/sellerId")).toString().trimmed();
    const QString sellerJp     = settings->value(QStringLiteral("AmazonApi/jp/sellerId")).toString().trimmed();
    const QString sellerAe     = settings->value(QStringLiteral("AmazonApi/ae/sellerId")).toString().trimmed();
    const QString sellerSa     = settings->value(QStringLiteral("AmazonApi/sa/sellerId")).toString().trimmed();

    if (clientId.isEmpty() || clientSecret.isEmpty()) {
        logMsg(onProgress, QObject::tr("✗ Amazon LWA client credentials not configured."));
        co_return;
    }

    AmazonPricingApi pricingApi(clientId, clientSecret, tokenEu, tokenNa, sellerEu, sellerNa);
    pricingApi.setMiddleEastCredentials(tokenAe, sellerAe, tokenSa, sellerSa);
    pricingApi.setJapanCredentials(tokenJp, sellerJp);
    if (m_testNam) {
        pricingApi.setNetworkAccessManager(m_testNam);
        pricingApi.setMinIntervalMsForTests(0);
    }

    AmazonCatalogApi catalogApi(clientId, clientSecret, tokenEu, tokenNa, tokenJp,
                                sellerEu, sellerNa, sellerJp);
    catalogApi.setMiddleEastCredentials(tokenAe, sellerAe, tokenSa, sellerSa);
    if (m_testNam)
        catalogApi.setBorrowedNetworkAccessManager(m_testNam, true);

    const QList<AmazonRegionAccount> accounts = configuredAmazonRegions(settings, secretLookup);
    int updated = 0;
    int failed  = 0;

    for (const CrossRegionFbmUpdate &upd : updates) {
        logMsg(onProgress, QObject::tr("═══ %1 → target FBM qty %2 (ordered in %3) ═══")
                               .arg(upd.fbmSku)
                               .arg(upd.newQuantity)
                               .arg(continentLabelForRegion(upd.originRegionKey)));

        for (const AmazonRegionAccount &acc : accounts) {
            if (acc.regionKey == upd.originRegionKey || acc.sellerId.isEmpty())
                continue;

            for (const QString &mpId : acc.marketplaceIds) {
                const auto *mp = AmazonMarketplace::forMarketplaceId(mpId);
                const QString cc = mp ? mp->countryCode() : mpId;

                double price = -1.0;
                bool exists = false;
                QString productType;
                QJsonObject listingBody;
                co_await pricingApi.fetchListingPrice(mpId, upd.fbmSku, &price, &exists,
                                                      &productType, nullptr, nullptr, &listingBody);
                if (!exists) {
                    logMsg(onProgress, QObject::tr("  %1 (%2): not listed — skipped").arg(upd.fbmSku, cc));
                    continue;
                }

                const int currentQty = extractFbmDefaultQuantity(listingBody);
                if (currentQty >= 0 && currentQty <= upd.newQuantity) {
                    logMsg(onProgress, QObject::tr("  %1 (%2): already qty %3 (≤ %4) — skipped")
                                           .arg(upd.fbmSku, cc).arg(currentQty).arg(upd.newQuantity));
                    continue;
                }

                if (productType.isEmpty())
                    productType = QStringLiteral("PRODUCT");

                bool ok = false;
                QString details;
                co_await catalogApi.patchListingFbmQuantity(mpId, upd.fbmSku, productType,
                                                            upd.newQuantity, &ok, &details);
                if (ok) {
                    ++updated;
                    logMsg(onProgress, QObject::tr("  ✓ PATCH %1 (%2): qty %3 → %4")
                                           .arg(upd.fbmSku, cc)
                                           .arg(currentQty >= 0 ? QString::number(currentQty) : QStringLiteral("?"))
                                           .arg(upd.newQuantity));
                } else {
                    ++failed;
                    logMsg(onProgress, QObject::tr("  ✗ PATCH %1 (%2) failed: %3")
                                           .arg(upd.fbmSku, cc, details));
                }
            }
        }
    }

    if (updatedCountOut) *updatedCountOut = updated;
    if (failedCountOut)  *failedCountOut  = failed;
}
