#ifndef ABSTRACTORDERFULFILLMENTMARKETPLACE_H
#define ABSTRACTORDERFULFILLMENTMARKETPLACE_H

#pragma GCC optimize("O1")

#include <QDir>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <QCoro/QCoroTask>

#include "MarketplaceTypes.h"
#include "TableMarketplaceOrders.h"
#include "../apis/CjDropshippingApi.h"

class QSettings;

// Preview / confirmation entry for one outbound fulfillment order to be created
// for a marketplace (e.g., an Amazon MCF order for Temu, or an unpaid CJ
// Dropshipping order for Amazon FBM).
struct OrderShipmentCandidate {
    FulfillmentRequest request;
    QJsonObject        payload;           // exact JSON that will be sent to the fulfillment source
    QStringList        skus;              // display list of SKUs in this order
    QString            modeLabel;         // e.g. "Amazon MCF", "CJ Private Inventory (US)"
    QString            note;              // optional warning/status note shown in confirmation dialog
    bool               checkedByDefault = true;

    // Optional provider-specific metadata carried from preview -> create
    QString            marketplaceOrderId; // e.g. AmazonOrderId / Temu parentOrderSn
    QString            amazonRegionKey;    // e.g. "eu", "na", "jp", "ae", "sa"
    QString            amazonMarketplaceId;// e.g. "A13V1IB3VIYZZH"
    QString            cjStorageId;
    QString            cjFromCountryCode;
    QString            cjLogisticName;
    QString            cjOrderMode;        // "cj_inventory" | "dropshipping"
    QHash<QString, int> remainingCjStockBySku; // SKU -> remaining CJ stock after this order
    QList<CjDropshippingApi::FreightOption> freightOptions; // sorted available shipping choices
};

// Recorder-pattern abstraction for marketplaces whose customer orders are
// fulfilled from PaneMarketplaces (bottom orders pane):
//   - Temu  (fulfilled by Amazon FBA MCF)
//   - Amazon FBM (fulfilled by CJ Dropshipping Private Inventory)
//   - Future: TikTok Shop, ...
//
// Each concrete subclass registers itself via DECLARE_ORDER_FULFILLMENT_MARKETPLACE
// (with built-ins also explicitly listed in getMarketplaces() so the static-library
// linker cannot strip them).
class AbstractOrderFulfillmentMarketplace
{
public:
    virtual ~AbstractOrderFulfillmentMarketplace() = default;

    virtual QString id()                    const = 0; // unique, e.g. "temu", "amazon_fbm"
    virtual QString displayName()           const = 0; // shown in left QListView, e.g. "Temu", "Amazon"
    virtual QString fulfillmentSourceName() const = 0; // e.g. "Amazon FBA EU", "CJ Dropshipping"

    // Action button labels & tooltips updated when this marketplace is selected.
    virtual QString shipButtonText()        const = 0; // e.g. "Ship orders by Amz", "Ship orders by CJ"
    virtual QString shipButtonToolTip()     const = 0;
    virtual QString syncButtonText()        const = 0; // e.g. "Sync orders"
    virtual QString syncButtonToolTip()     const = 0;

    // Load unshipped orders (+ optional return requests) and their current
    // fulfillment source / tracking status into *out.
    virtual QCoro::Task<void> loadOrders(QSettings *settings,
                                         QDir workingDir,
                                         QList<TableMarketplaceOrders::OrderRow> *out,
                                         ProgressFn onProgress) = 0;

    // Resolve shipping addresses and build preview payloads for the selected
    // order rows (grouped by parent order).
    virtual QCoro::Task<void> buildShipmentCandidates(
        QSettings *settings,
        QDir workingDir,
        QList<TableMarketplaceOrders::OrderRow> selectedRows,
        QList<OrderShipmentCandidate> *out,
        QStringList *errorsOut,
        ProgressFn onProgress) = 0;

    // Create the checked fulfillment orders at the fulfillment source.
    virtual QCoro::Task<void> createFulfillmentOrders(
        QSettings *settings,
        QDir workingDir,
        QList<OrderShipmentCandidate> checkedCandidates,
        QStringList *resultsOut,
        ProgressFn onProgress) = 0;

    // Push available tracking numbers back to the marketplace to mark orders shipped.
    virtual QCoro::Task<void> syncOrders(
        QSettings *settings,
        QDir workingDir,
        QList<TableMarketplaceOrders::OrderRow> rows,
        int *syncedOrdersOut,
        int *syncedItemsOut,
        ProgressFn onProgress) = 0;

    // Count of actionable (non-return, unshipped) order rows for the left list badge.
    static int countActionableOrders(const QList<TableMarketplaceOrders::OrderRow> &rows);

    // Registry (Recorder pattern)
    static const QList<AbstractOrderFulfillmentMarketplace *> &ALL_MARKETPLACES();
    static AbstractOrderFulfillmentMarketplace *findById(const QString &id);

    class Recorder
    {
    public:
        explicit Recorder(AbstractOrderFulfillmentMarketplace *marketplace);
    };

private:
    static QList<AbstractOrderFulfillmentMarketplace *> &getMarketplaces();
};

#define DECLARE_ORDER_FULFILLMENT_MARKETPLACE(ClassName)                                         \
    static ClassName instance##ClassName;                                                        \
    static AbstractOrderFulfillmentMarketplace::Recorder recorder##ClassName{&instance##ClassName};

#endif // ABSTRACTORDERFULFILLMENTMARKETPLACE_H
