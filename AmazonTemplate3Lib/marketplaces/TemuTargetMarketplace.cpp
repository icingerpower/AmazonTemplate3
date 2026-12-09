#include "TemuTargetMarketplace.h"

#include <QDebug>
#include <QJsonObject>
#include <QSettings>

#include "../apis/TemuInventoryApi.h"
#include "AbstractTargetMarketplaceFactory.h"
#include "secrets/CredentialManager.h"

TemuTargetMarketplace::TemuTargetMarketplace(const QString &appKey, const QString &appSecret,
                                             const QString &country, const QString &label,
                                             const QString &token,
                                             const QString &proxyHost, int proxyPort,
                                             const QString &proxyUser, const QString &proxyPassword)
    : m_country(country)
    , m_label(label)
    , m_api(new TemuInventoryApi(appKey, appSecret, token,
                                 proxyHost, proxyPort, proxyUser, proxyPassword))
{
    qDebug() << "TemuTargetMarketplace created:" << id()
             << "proxy:" << (proxyHost.isEmpty() ? QStringLiteral("none") : proxyHost);
}

TemuTargetMarketplace::~TemuTargetMarketplace()
{
    delete m_api;
}

QString TemuTargetMarketplace::id() const
{
    return QStringLiteral("temu_%1_%2").arg(m_country, m_label);
}

QString TemuTargetMarketplace::displayName() const
{
    return QStringLiteral("Temu %1 – %2").arg(m_country, m_label);
}

QString TemuTargetMarketplace::lastError() const
{
    return m_api->lastError();
}

QCoro::Task<void> TemuTargetMarketplace::fetchInventory(QStringList skus, QHash<QString,int> *out)
{
    co_await m_api->fetchInventory(skus, out);
}

QHash<QString, QString> TemuTargetMarketplace::lastProductNames() const
{
    return m_api->lastProductNames();
}

QCoro::Task<void> TemuTargetMarketplace::fetchSales(QStringList skus, int days, QHash<QString,int> *out)
{
    co_await m_api->fetchSales(skus, days, out);
}

QCoro::Task<void> TemuTargetMarketplace::fetchOrderCount(QDateTime from, QDateTime to, int *out)
{
    co_await m_api->fetchOrderCount(from, to, out);
}

QCoro::Task<void> TemuTargetMarketplace::updateInventory(QHash<QString,int> qtyBySku, ProgressFn onProgress)
{
    co_await m_api->updateInventory(qtyBySku, onProgress);
}

QCoro::Task<QList<MarketOrder>> TemuTargetMarketplace::fetchUnshippedOrders()
{
    const QList<TemuInventoryApi::TemuOrder> temuOrders = co_await m_api->fetchUnshippedOrders();

    QList<MarketOrder> out;
    out.reserve(temuOrders.size());
    for (const auto &t : temuOrders) {
        MarketOrder o;
        o.marketplaceId = id();
        o.orderId       = t.parentOrderSn;
        o.itemId        = t.orderSn;
        o.sku           = t.sku;
        o.goodsId       = t.goodsId;
        o.skuId         = t.skuId;
        o.quantity      = t.quantity;
        o.status        = t.status;
        o.orderDate     = t.orderDate;
        out.append(o);
    }
    qDebug() << "TemuTargetMarketplace" << id() << "unshipped orders:" << out.size();
    co_return out;
}

QCoro::Task<QList<MarketOrder>> TemuTargetMarketplace::fetchReturnRequests()
{
    const QList<TemuInventoryApi::TemuReturnOrder> temuReturns = co_await m_api->fetchReturnRequests();

    QList<MarketOrder> out;
    out.reserve(temuReturns.size());
    for (const auto &t : temuReturns) {
        MarketOrder o;
        o.marketplaceId        = id();
        o.orderId              = t.parentOrderSn;
        o.itemId               = t.orderSn;
        o.sku                  = t.sku;
        o.goodsId              = t.goodsId;
        o.skuId                = t.skuId;
        o.quantity             = t.quantity;
        o.status               = QString::number(t.parentAfterSalesStatus);
        o.orderDate            = t.orderDate;
        o.isReturnRequest      = true;
        o.returnState          = t.stateLabel;
        o.afterSalesId         = t.parentAfterSalesSn;
        if (!t.reasonDesc.isEmpty() && !t.buyerComment.isEmpty())
            o.returnReason     = QStringLiteral("%1 — %2").arg(t.reasonDesc, t.buyerComment);
        else
            o.returnReason     = !t.reasonDesc.isEmpty() ? t.reasonDesc : t.buyerComment;
        o.returnTrackingNumber = t.returnTrackingNumber;
        o.returnCarrierName    = t.returnCarrierName;
        o.returnUpdatedAt      = t.updatedAt.isValid() ? t.updatedAt : t.createdAt;
        out.append(o);
    }
    qDebug() << "TemuTargetMarketplace" << id() << "return requests:" << out.size();
    co_return out;
}

QCoro::Task<void> TemuTargetMarketplace::fetchOrderAddress(QString orderId, ShippingAddress *out)
{
    *out = ShippingAddress{};
    QJsonObject addr;
    co_await m_api->fetchOrderAddress(orderId, &addr);
    if (!m_api->lastError().isEmpty() || addr.isEmpty())
        co_return;

    out->name         = addr.value(QStringLiteral("receiptName")).toString();
    out->addressLine1 = addr.value(QStringLiteral("addressLine1")).toString();
    out->addressLine2 = addr.value(QStringLiteral("addressLine2")).toString();
    out->city         = addr.value(QStringLiteral("regionName3")).toString();
    out->region       = addr.value(QStringLiteral("regionName2")).toString();
    out->postalCode   = addr.value(QStringLiteral("postCode")).toString();
    out->countryCode  = m_country; // regionName1 is a localized name; store country is ISO
    out->phone        = addr.value(QStringLiteral("mobile")).toString();
    co_return;
}

QCoro::Task<bool> TemuTargetMarketplace::confirmShipment(QList<ShipmentPackage> packages,
                                                         ProgressFn onProgress)
{
    QList<TemuInventoryApi::ShipmentPackage> temuPackages;
    temuPackages.reserve(packages.size());
    for (const ShipmentPackage &pkg : packages) {
        TemuInventoryApi::ShipmentPackage tp;
        tp.trackingNumber = pkg.tracking.trackingNumber;
        tp.carrierName    = pkg.tracking.carrierName;
        tp.items.reserve(pkg.items.size());
        for (const MarketOrder &order : pkg.items) {
            TemuInventoryApi::ShipmentItem item;
            item.parentOrderSn = order.orderId;
            item.orderSn       = order.itemId;
            item.goodsId       = order.goodsId;
            item.skuId         = order.skuId;
            item.quantity      = order.quantity;
            tp.items.append(item);
        }
        temuPackages.append(tp);
    }
    const bool ok = co_await m_api->shipPackages(temuPackages, m_country, onProgress);
    co_return ok;
}

// ---------------------------------------------------------------------------
// Factory — one instance per configured store in the "TemuApi/stores" array.
// ---------------------------------------------------------------------------

QList<AbstractTargetMarketplace *> TemuTargetMarketplaceFactory::createInstances(QSettings *settings) const
{
        QList<AbstractTargetMarketplace *> out;
        const QString appKey    = settings->value(QStringLiteral("TemuApi/appKey")).toString();
        // Secret from the keychain; ini value is only a legacy fallback.
        const QString appSecret = CredentialManager::lookup(QStringLiteral("AmazonTemplate3"),
            QStringLiteral("TemuApi/appSecret"),
            settings->value(QStringLiteral("TemuApi/appSecret")).toString());
        if (appKey.isEmpty() || appSecret.isEmpty()) {
            qDebug() << "TemuTargetMarketplaceFactory: no app key/secret configured — 0 stores";
            return out;
        }

        const int size = settings->beginReadArray(QStringLiteral("TemuApi/stores"));
        for (int i = 0; i < size; ++i) {
            settings->setArrayIndex(i);
            // Per-store token keyed by 1-based index, matching the migration.
            const QString token = CredentialManager::lookup(QStringLiteral("AmazonTemplate3"),
                QStringLiteral("TemuApi/stores/%1/token").arg(i + 1),
                settings->value(QStringLiteral("token")).toString());
            if (token.isEmpty()) {
                qDebug() << "TemuTargetMarketplaceFactory: store" << i << "has no token — skipped";
                continue;
            }
            out.append(new TemuTargetMarketplace(
                appKey, appSecret,
                settings->value(QStringLiteral("country")).toString(),
                settings->value(QStringLiteral("label")).toString(),
                token,
                settings->value(QStringLiteral("proxyHost")).toString(),
                settings->value(QStringLiteral("proxyPort")).toInt(),
                settings->value(QStringLiteral("proxyUser")).toString(),
                settings->value(QStringLiteral("proxyPassword")).toString()));
        }
        settings->endArray();
        qDebug() << "TemuTargetMarketplaceFactory: created" << out.size() << "store(s)";
        return out;
}
