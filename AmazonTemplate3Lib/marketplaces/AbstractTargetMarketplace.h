#ifndef ABSTRACTTARGETMARKETPLACE_H
#define ABSTRACTTARGETMARKETPLACE_H

#pragma GCC optimize("O1")

#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>
#include <QCoro/QCoroTask>

#include "MarketplaceTypes.h"
#include "AbstractSalesChannel.h"

// A target marketplace (Temu store, …) where products are listed and orders
// arrive. Implementations are produced by an AbstractTargetMarketplaceFactory
// registered via DECLARE_TARGET_MARKETPLACE_FACTORY (Recorder pattern).
class AbstractTargetMarketplace : public AbstractSalesChannel
{
public:
    virtual ~AbstractTargetMarketplace() = default;

    virtual QString id()            const = 0; // unique, e.g. "temu_FR_Icinger"
    virtual QString displayName()   const = 0; // e.g. "Temu FR – Icinger"
    virtual QString countryCode()   const = 0; // e.g. "FR"
    // Platform-level identifier and display name shared across stores of the
    // same marketplace (e.g. "temu" / "Temu", "tiktok_shop" / "TikTok Shop").
    virtual QString platformId()          const { return orderIdPrefix(); }
    virtual QString platformDisplayName() const { return displayName(); }
    // Prefix of fulfillment order ids created from this marketplace's orders:
    // fulfillmentOrderId = orderIdPrefix() + "-" + MarketOrder::orderId.
    virtual QString orderIdPrefix() const = 0; // e.g. "temu"
    virtual QString lastError()     const = 0;

    // ── Inventory & sales ───────────────────────────────────────────────
    // SKU → available quantity. Empty `skus` = every SKU listed in the store.
    virtual QCoro::Task<void> fetchInventory(QStringList skus,
                                             QHash<QString,int> *out) = 0;
    // SKU → localized product title captured by the store (if any).
    virtual QHash<QString, QString> lastProductNames() const { return {}; }
    // SKU → units sold over the last `days` days.
    virtual QCoro::Task<void> fetchSales(QStringList skus, int days,
                                         QHash<QString,int> *out) = 0;
    // Push SKU → desired quantity to the store.
    virtual QCoro::Task<void> updateInventory(QHash<QString,int> qtyBySku,
                                              ProgressFn onProgress) = 0;

    // ── Orders ──────────────────────────────────────────────────────────
    virtual QCoro::Task<QList<MarketOrder>> fetchUnshippedOrders() = 0;
    // Fulfilled orders that have an active (or recently refunded) return /
    // after-sales request. Default implementation returns an empty list.
    virtual QCoro::Task<QList<MarketOrder>> fetchReturnRequests();
    virtual QCoro::Task<void> fetchOrderAddress(QString orderId,
                                                ShippingAddress *out) = 0;
    // Mark one or more order items shipped on the marketplace. Packages for the
    // same parent order are passed together so marketplaces like Temu receive
    // all items sharing a tracking number in one confirmation call (and split
    // packages as one multi-package confirmation).
    virtual QCoro::Task<bool> confirmShipment(QList<ShipmentPackage> packages,
                                              ProgressFn onProgress) = 0;
};

#endif // ABSTRACTTARGETMARKETPLACE_H
