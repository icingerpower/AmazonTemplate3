#ifndef TABLEMARKETPLACEORDERS_H
#define TABLEMARKETPLACEORDERS_H

#include <QAbstractTableModel>
#include <QColor>
#include <QDateTime>
#include <QList>
#include <QString>
#include <QStringList>
#include <QHash>

#include "MarketplaceTypes.h"

class TableMarketplaceOrders : public QAbstractTableModel
{
    Q_OBJECT
public:
    enum Column {
        ColSource = 0,
        ColSourceOrderId = 1,
        ColTargetOrderId = 2,
        ColTracking = 3,
        ColTargetStore = 4,
        ColOrderDate = 5,
        ColType = 6,
        ColCount = 7
    };

    // Dark pink row background used for fulfilled orders that have a return request.
    static QColor returnRequestBackgroundColor() { return QColor(139, 34, 82); }

    struct OrderRow {
        // Display fields
        QString source;         // e.g. "Amazon"
        QString sourceOrderId;  // e.g. "temu-PO-..."
        QString targetOrderId;  // e.g. "PO-..."
        QString trackingNumber;
        QString targetStore;
        QDateTime orderDate;

        // Return / after-sales request fields
        bool      isReturnRequest = false;
        QString   returnState;          // e.g. "Return asked", "Return stamp sent", "Refunded"
        QString   afterSalesId;         // e.g. Temu parentAfterSalesSn
        QString   returnReason;         // buyer reason description / comment
        QString   returnTrackingNumber; // reverse-logistics tracking number, if any
        QString   returnCarrierName;    // reverse-logistics carrier name, if any
        QDateTime returnUpdatedAt;      // UTC timestamp of latest return status change

        // Hidden fulfillment fields for sync
        QString marketplaceId;  // AbstractTargetMarketplace::id() or region/store id the order belongs to
        QString parentOrderSn;  // MarketOrder::orderId (Amazon: AmazonOrderId; Temu: parentOrderSn)
        QString orderSn;        // MarketOrder::itemId  (Amazon: OrderItemId;   Temu: orderSn)
        QString sku;            // seller SKU (marketplace extCode = source SKU)
        qint64 goodsId = 0;
        qint64 skuId = 0;
        int quantity = 0;

        // Optional marketplace-specific metadata (e.g. Amazon FBM -> CJ)
        QString amazonMarketplaceId; // e.g. "ATVPDKIKX0DER" for SP-API confirmShipment
        QString amazonRegionKey;     // e.g. "na", "eu", "jp", "ae", "sa"
        QString iossNumber;          // optional EU Marketplace Facilitator IOSS number
        QString buyerEmail;
        QString productTitle;
        QString cjStatus;            // e.g. "UNPAID", "PAID", "SHIPPED"
    };

    struct SyncBatch {
        QString marketplaceId;
        QString parentOrderSn;
        QList<ShipmentPackage> packages; // grouped by (trackingNumber, carrierName)
    };
    struct SyncPlan {
        QList<SyncBatch> batches;
        QStringList skippedMessages;
    };

    // Group order rows by (marketplaceId, parentOrderSn) and merge items that
    // share the same tracking number + carrier into one ShipmentPackage.
    // Parent orders with missing or partial tracking are placed in skippedMessages.
    static SyncPlan buildSyncPlan(const QList<OrderRow> &orders);

    explicit TableMarketplaceOrders(QObject *parent = nullptr);

    void setOrders(const QList<OrderRow> &orders);
    QList<OrderRow> orders() const { return m_orders; }

    // Helpers to update tracking info
    void updateTracking(int row, const QString &source, const QString &sourceOrderId, const QString &tracking);

    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;

private:
    QList<OrderRow> m_orders;
};

#endif // TABLEMARKETPLACEORDERS_H
