#include "TableMarketplaceOrders.h"

#include <QBrush>

namespace {
QString extractCarrierFromSource(const QString &source)
{
    QString carrier = source;
    const int open = carrier.lastIndexOf(QLatin1Char('('));
    if (open >= 0 && carrier.endsWith(QLatin1Char(')')))
        carrier = carrier.mid(open + 1, carrier.length() - open - 2);
    return carrier.trimmed();
}
} // namespace

TableMarketplaceOrders::SyncPlan TableMarketplaceOrders::buildSyncPlan(const QList<OrderRow> &orders)
{
    SyncPlan plan;

    // Group rows by (marketplaceId, parentOrderSn), preserving first-seen order.
    QHash<QString, QList<OrderRow>> byParent;
    QStringList groupKeys;
    for (const OrderRow &row : orders) {
        if (row.isReturnRequest)
            continue; // already fulfilled — never ship-confirm a return request
        const QString effectiveParent = !row.parentOrderSn.isEmpty() ? row.parentOrderSn : row.orderSn;
        const QString key = row.marketplaceId + QChar(u'\0') + effectiveParent;
        if (!byParent.contains(key))
            groupKeys.append(key);
        byParent[key].append(row);
    }

    for (const QString &key : groupKeys) {
        const QList<OrderRow> &group = byParent[key];
        const QString effectiveParent = !group.first().parentOrderSn.isEmpty()
            ? group.first().parentOrderSn
            : group.first().orderSn;

        QList<OrderRow> tracked;
        QList<OrderRow> untracked;
        for (const OrderRow &row : group) {
            if (row.trackingNumber.trimmed().isEmpty())
                untracked.append(row);
            else
                tracked.append(row);
        }

        if (tracked.isEmpty()) {
            for (const OrderRow &row : untracked) {
                plan.skippedMessages.append(
                    tr("Skipping order %1: No tracking number found.").arg(row.orderSn));
            }
            continue;
        }

        if (!untracked.isEmpty()) {
            plan.skippedMessages.append(
                tr("Skipping order %1: waiting for tracking numbers on all items (%2/%3 ready).")
                    .arg(effectiveParent)
                    .arg(tracked.size())
                    .arg(group.size()));
            continue;
        }

        SyncBatch batch;
        batch.marketplaceId = tracked.first().marketplaceId;
        batch.parentOrderSn = effectiveParent;

        for (const OrderRow &row : tracked) {
            const QString trackingNum = row.trackingNumber.trimmed();
            const QString carrier = extractCarrierFromSource(row.source);

            MarketOrder mo;
            mo.marketplaceId = row.marketplaceId;
            mo.orderId       = effectiveParent;
            mo.itemId        = row.orderSn;
            mo.sku           = row.sku;
            mo.goodsId       = row.goodsId;
            mo.skuId         = row.skuId;
            mo.quantity      = row.quantity;
            mo.orderDate     = row.orderDate;

            int pkgIdx = -1;
            for (int i = 0; i < batch.packages.size(); ++i) {
                const TrackingInfo &existing = batch.packages[i].tracking;
                if (existing.trackingNumber == trackingNum &&
                    existing.carrierName.compare(carrier, Qt::CaseInsensitive) == 0) {
                    pkgIdx = i;
                    break;
                }
            }
            if (pkgIdx >= 0) {
                batch.packages[pkgIdx].items.append(mo);
            } else {
                ShipmentPackage pkg;
                pkg.tracking.trackingNumber = trackingNum;
                pkg.tracking.carrierName    = carrier;
                pkg.items.append(mo);
                batch.packages.append(pkg);
            }
        }

        plan.batches.append(batch);
    }

    return plan;
}

TableMarketplaceOrders::TableMarketplaceOrders(QObject *parent)
    : QAbstractTableModel(parent)
{
}

void TableMarketplaceOrders::setOrders(const QList<OrderRow> &orders)
{
    beginResetModel();
    m_orders = orders;
    endResetModel();
}

void TableMarketplaceOrders::updateTracking(int row, const QString &source, const QString &sourceOrderId, const QString &tracking)
{
    if (row < 0 || row >= m_orders.size()) return;
    m_orders[row].source = source;
    m_orders[row].sourceOrderId = sourceOrderId;
    m_orders[row].trackingNumber = tracking;
    emit dataChanged(index(row, 0), index(row, ColCount - 1));
}

int TableMarketplaceOrders::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) return 0;
    return m_orders.size();
}

int TableMarketplaceOrders::columnCount(const QModelIndex &parent) const
{
    if (parent.isValid()) return 0;
    return ColCount;
}

QVariant TableMarketplaceOrders::data(const QModelIndex &index, int role) const
{
    if (!index.isValid()) return {};
    int row = index.row();
    int col = index.column();
    if (row < 0 || row >= m_orders.size()) return {};

    const auto &order = m_orders[row];

    if (role == Qt::BackgroundRole && order.isReturnRequest) {
        return QBrush(returnRequestBackgroundColor());
    }

    if (role == Qt::ToolTipRole) {
        if (order.isReturnRequest) {
            QStringList lines;
            lines << (order.returnState.isEmpty()
                          ? tr("Return request")
                          : tr("Return request (%1)").arg(order.returnState));
            if (!order.afterSalesId.isEmpty())
                lines << tr("After-sales ID: %1").arg(order.afterSalesId);
            if (order.returnUpdatedAt.isValid())
                lines << tr("Updated: %1").arg(order.returnUpdatedAt.toLocalTime()
                                                   .toString(QStringLiteral("yyyy-MM-dd HH:mm")));
            if (!order.returnTrackingNumber.isEmpty()) {
                lines << (order.returnCarrierName.isEmpty()
                              ? tr("Return tracking: %1").arg(order.returnTrackingNumber)
                              : tr("Return tracking: %1 (%2)").arg(order.returnTrackingNumber,
                                                                   order.returnCarrierName));
            }
            if (!order.returnReason.isEmpty())
                lines << tr("Reason: %1").arg(order.returnReason);
            return lines.join(QLatin1Char('\n'));
        }
        QStringList lines;
        if (!order.sku.isEmpty())
            lines << tr("SKU: %1 (qty %2)").arg(order.sku).arg(order.quantity);
        if (!order.productTitle.isEmpty())
            lines << order.productTitle;
        if (!order.orderSn.isEmpty() && order.orderSn != order.targetOrderId)
            lines << tr("Order Item ID: %1").arg(order.orderSn);
        if (!order.cjStatus.isEmpty())
            lines << tr("CJ Status: %1").arg(order.cjStatus);
        if (!lines.isEmpty())
            return lines.join(QLatin1Char('\n'));
    }

    if (role == Qt::DisplayRole || role == Qt::EditRole) {
        switch (col) {
            case ColSource:         return order.source;
            case ColSourceOrderId:  return order.sourceOrderId;
            case ColTargetOrderId:  return order.targetOrderId;
            case ColTracking:       return order.trackingNumber;
            case ColTargetStore:    return order.targetStore;
            case ColOrderDate:
                if (role == Qt::EditRole) return order.orderDate;
                return order.orderDate.isValid()
                    ? order.orderDate.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm"))
                    : QString();
            case ColType:
                if (!order.isReturnRequest) {
                    if (!order.cjStatus.isEmpty())
                        return tr("Unshipped (CJ: %1)").arg(order.cjStatus);
                    return tr("Unshipped");
                }
                return order.returnState.isEmpty()
                    ? tr("Return request")
                    : tr("Return request (%1)").arg(order.returnState);
            default: break;
        }
    }
    return {};
}

QVariant TableMarketplaceOrders::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation == Qt::Horizontal && role == Qt::DisplayRole) {
        switch (section) {
            case ColSource:         return tr("Source");
            case ColSourceOrderId:  return tr("Source Order ID");
            case ColTargetOrderId:  return tr("Target Order ID");
            case ColTracking:       return tr("Tracking Number");
            case ColTargetStore:    return tr("Target Store");
            case ColOrderDate:      return tr("Order Date");
            case ColType:           return tr("Type");
            default: break;
        }
    }
    if (orientation == Qt::Horizontal && role == Qt::ToolTipRole) {
        switch (section) {
            case ColSource:         return tr("Fulfillment source and carrier handling the order");
            case ColSourceOrderId:  return tr("Fulfillment order ID at the fulfillment source");
            case ColTargetOrderId:  return tr("Order item ID on the target marketplace");
            case ColTracking:       return tr("Carrier tracking number from the fulfillment source");
            case ColTargetStore:    return tr("Target marketplace store where the order was placed");
            case ColOrderDate:      return tr("Date and time when the order was placed (local time)");
            case ColType:           return tr("Order type (Unshipped order or Return request with its current state)");
            default: break;
        }
    }
    return {};
}

Qt::ItemFlags TableMarketplaceOrders::flags(const QModelIndex &index) const
{
    if (!index.isValid()) return Qt::NoItemFlags;
    return Qt::ItemIsSelectable | Qt::ItemIsEnabled | Qt::ItemIsEditable;
}
