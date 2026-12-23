#pragma GCC optimize("O1")
#include "TemuOrderFulfillmentMarketplace.h"

#include "AbstractInventorySource.h"
#include "AbstractInventorySourceFactory.h"
#include "AbstractTargetMarketplace.h"
#include "AbstractTargetMarketplaceFactory.h"
#include "AmazonFbaInventorySource.h"

#include <QMap>
#include <QObject>
#include <QSet>
#include <QSettings>
#include <algorithm>
#include <memory>

namespace {

AbstractTargetMarketplace *findStoreById(const QList<AbstractTargetMarketplace *> &stores,
                                         const QString &id)
{
    for (auto *m : stores) {
        if (m && m->id() == id)
            return m;
    }
    return nullptr;
}

void logMsg(const ProgressFn &onProgress, const QString &msg)
{
    if (onProgress)
        onProgress(msg);
}

} // namespace

QCoro::Task<void> TemuOrderFulfillmentMarketplace::loadOrders(
    QSettings *settings,
    QDir,
    QList<TableMarketplaceOrders::OrderRow> *out,
    ProgressFn onProgress)
{
    if (out) out->clear();
    if (!out || !settings)
        co_return;

    QList<AbstractTargetMarketplace *> stores =
        AbstractTargetMarketplaceFactory::buildAllInstances(settings);
    QList<AbstractInventorySource *> sources =
        AbstractInventorySourceFactory::buildAllInstances(settings);
    auto cleanup = qScopeGuard([&]() {
        qDeleteAll(stores);
        qDeleteAll(sources);
    });

    // Keep Temu stores (or any non-Amazon target stores handled by this adapter)
    QList<AbstractTargetMarketplace *> temuStores;
    for (auto *m : stores) {
        if (m && m->platformId() == QLatin1String("temu"))
            temuStores.append(m);
    }

    AbstractInventorySource *fbaSource =
        AbstractInventorySourceFactory::findById(sources, AmazonFbaInventorySource::ID);

    QList<MarketOrder> allOrders;
    QList<MarketOrder> returnOrdersAll;
    for (auto *mkt : temuStores) {
        logMsg(onProgress, QObject::tr("→ %1: requesting unshipped orders").arg(mkt->displayName()));
        const QList<MarketOrder> storeOrders = co_await mkt->fetchUnshippedOrders();
        if (!mkt->lastError().isEmpty()) {
            logMsg(onProgress, QObject::tr("  ✗ Failed to retrieve orders: %1").arg(mkt->lastError()));
        } else {
            logMsg(onProgress, QObject::tr("  ✓ Retrieved %1 unshipped order(s)").arg(storeOrders.size()));
            allOrders.append(storeOrders);
        }

        logMsg(onProgress, QObject::tr("→ %1: requesting fulfilled return requests").arg(mkt->displayName()));
        const QList<MarketOrder> storeReturns = co_await mkt->fetchReturnRequests();
        if (!mkt->lastError().isEmpty()) {
            logMsg(onProgress, QObject::tr("  ✗ Failed to retrieve return requests: %1").arg(mkt->lastError()));
        } else {
            logMsg(onProgress, QObject::tr("  ✓ Retrieved %1 return request(s)").arg(storeReturns.size()));
            returnOrdersAll.append(storeReturns);
        }
    }

    // Deduplicate against unshipped orders and sort return requests newest-updated first.
    QSet<QString> unshippedKeys;
    for (const MarketOrder &o : allOrders)
        unshippedKeys.insert(o.marketplaceId + QChar(u'\0') + o.itemId);

    QList<MarketOrder> filteredReturns;
    for (const MarketOrder &r : returnOrdersAll) {
        const QString key = r.marketplaceId + QChar(u'\0') + r.itemId;
        if (!unshippedKeys.contains(key))
            filteredReturns.append(r);
    }
    std::sort(filteredReturns.begin(), filteredReturns.end(),
              [](const MarketOrder &a, const MarketOrder &b) {
                  const QDateTime ta = a.returnUpdatedAt.isValid() ? a.returnUpdatedAt : a.orderDate;
                  const QDateTime tb = b.returnUpdatedAt.isValid() ? b.returnUpdatedAt : b.orderDate;
                  return ta > tb;
              });
    allOrders.append(filteredReturns);

    // Fetch MCF fulfillment tracking per parent order
    struct CachedFulfillmentTracking {
        QHash<QString, TrackingInfo> byItemId;
        TrackingInfo fallback;
        QString error;
    };
    QHash<QString, CachedFulfillmentTracking> trackingCache;
    bool authErrorLogged = false;

    for (const MarketOrder &order : allOrders) {
        AbstractTargetMarketplace *mkt = findStoreById(temuStores, order.marketplaceId);

        TableMarketplaceOrders::OrderRow row;
        row.marketplaceId        = order.marketplaceId;
        row.targetStore          = mkt ? mkt->displayName() : order.marketplaceId;
        row.parentOrderSn        = order.orderId;
        row.orderSn              = order.itemId;
        row.targetOrderId        = order.itemId;
        row.sku                  = order.sku;
        row.goodsId              = order.goodsId;
        row.skuId                = order.skuId;
        row.quantity             = order.quantity;
        row.orderDate            = order.orderDate;
        row.isReturnRequest      = order.isReturnRequest;
        row.returnState          = order.returnState;
        row.afterSalesId         = order.afterSalesId;
        row.returnReason         = order.returnReason;
        row.returnTrackingNumber = order.returnTrackingNumber;
        row.returnCarrierName    = order.returnCarrierName;
        row.returnUpdatedAt      = order.returnUpdatedAt;

        if (!fbaSource) {
            logMsg(onProgress, QObject::tr("→ %1: no Amazon FBA source configured — cannot fetch tracking")
                                   .arg(order.itemId));
            row.source = QObject::tr("None");
            if (order.isReturnRequest && !order.returnTrackingNumber.isEmpty())
                row.trackingNumber = order.returnTrackingNumber;
            out->append(row);
            continue;
        }

        const QString fulfillmentId =
            (mkt ? mkt->orderIdPrefix() : QStringLiteral("temu"))
            + QStringLiteral("-") + order.orderId;

        if (!trackingCache.contains(fulfillmentId)) {
            logMsg(onProgress, QObject::tr("→ Order %1 — fetching %2 order %3")
                                   .arg(order.itemId, fbaSource->displayName(), fulfillmentId));
            CachedFulfillmentTracking cached;
            fbaSource->clearLastError();
            co_await fbaSource->fetchTrackingByItem(fulfillmentId, &cached.byItemId, &cached.fallback);
            cached.error = fbaSource->lastError();
            trackingCache.insert(fulfillmentId, cached);
        } else {
            logMsg(onProgress, QObject::tr("→ Order %1 — reusing %2 order %3")
                                   .arg(order.itemId, fbaSource->displayName(), fulfillmentId));
        }

        const CachedFulfillmentTracking &cached = trackingCache.value(fulfillmentId);
        if (!cached.error.isEmpty()) {
            const QString &err = cached.error;
            const bool isAuth = err.contains(QLatin1String("403"));
            if (!isAuth) {
                logMsg(onProgress, QObject::tr("  ✗ %1").arg(err));
            } else if (!authErrorLogged) {
                logMsg(onProgress, QObject::tr("  ✗ %1").arg(err));
                authErrorLogged = true;
            } else {
                logMsg(onProgress, QObject::tr("  ✗ 403 — see message above"));
            }
            row.source = QObject::tr("None");
            row.sourceOrderId = QString();
            row.trackingNumber = (order.isReturnRequest && !order.returnTrackingNumber.isEmpty())
                ? order.returnTrackingNumber : QString();
            out->append(row);
            continue;
        }

        const TrackingInfo tracking = cached.byItemId.contains(order.itemId)
            ? cached.byItemId.value(order.itemId)
            : cached.fallback;

        row.source = QStringLiteral("%1 (%2)")
            .arg(fbaSource->displayName(),
                 tracking.carrierName.isEmpty() ? QStringLiteral("?") : tracking.carrierName);
        row.sourceOrderId = fulfillmentId;
        row.trackingNumber = tracking.hasTracking()
            ? tracking.trackingNumber
            : (order.isReturnRequest ? order.returnTrackingNumber : QString());

        if (!tracking.hasTracking()) {
            logMsg(onProgress, QObject::tr("  ⚠ No tracking number yet for %1.").arg(fulfillmentId));
        } else {
            logMsg(onProgress, QObject::tr("  ✓ Tracking number: %1 (carrier %2)")
                                   .arg(tracking.trackingNumber, tracking.carrierName));
        }

        out->append(row);
    }
}

QCoro::Task<void> TemuOrderFulfillmentMarketplace::buildShipmentCandidates(
    QSettings *settings,
    QDir,
    QList<TableMarketplaceOrders::OrderRow> selectedRows,
    QList<OrderShipmentCandidate> *out,
    QStringList *errorsOut,
    ProgressFn onProgress)
{
    if (out) out->clear();
    if (errorsOut) errorsOut->clear();
    if (!out || !settings)
        co_return;

    QList<AbstractTargetMarketplace *> stores =
        AbstractTargetMarketplaceFactory::buildAllInstances(settings);
    QList<AbstractInventorySource *> sources =
        AbstractInventorySourceFactory::buildAllInstances(settings);
    auto cleanup = qScopeGuard([&]() {
        qDeleteAll(stores);
        qDeleteAll(sources);
    });

    AbstractInventorySource *fbaSource =
        AbstractInventorySourceFactory::findById(sources, AmazonFbaInventorySource::ID);
    if (!fbaSource) {
        if (errorsOut) {
            errorsOut->append(QObject::tr(
                "No Amazon FBA fulfillment source is configured — check API credentials in Settings."));
        }
        co_return;
    }

    QMap<QString, QList<TableMarketplaceOrders::OrderRow>> byParent;
    QStringList parentOrder;
    int skippedReturnRows = 0;
    for (const auto &order : selectedRows) {
        if (order.isReturnRequest) {
            ++skippedReturnRows;
            continue;
        }
        if (!byParent.contains(order.parentOrderSn))
            parentOrder.append(order.parentOrderSn);
        byParent[order.parentOrderSn].append(order);
    }
    if (parentOrder.isEmpty()) {
        if (skippedReturnRows > 0 && errorsOut) {
            errorsOut->append(QObject::tr(
                "Return request orders are already fulfilled and cannot be shipped again."));
        }
        co_return;
    }

    for (const QString &parentSn : parentOrder) {
        const auto &group = byParent[parentSn];
        AbstractTargetMarketplace *mkt = nullptr;
        bool groupValid = true;
        for (const auto &order : group) {
            if (!mkt)
                mkt = findStoreById(stores, order.marketplaceId);
            if (!mkt) {
                if (errorsOut) {
                    errorsOut->append(QObject::tr(
                        "Order %1 belongs to marketplace \"%2\" which is not configured anymore.")
                        .arg(order.orderSn, order.marketplaceId));
                }
                groupValid = false;
                break;
            }
            if (order.sku.isEmpty()) {
                if (errorsOut) {
                    errorsOut->append(QObject::tr("Order %1 has no SKU — reload orders first.")
                                          .arg(order.orderSn));
                }
                groupValid = false;
                break;
            }
        }
        if (!groupValid)
            continue;

        logMsg(onProgress, QObject::tr("→ Fetching address for Temu order %1…").arg(parentSn));
        ShippingAddress address;
        co_await mkt->fetchOrderAddress(parentSn, &address);
        if (!mkt->lastError().isEmpty() || !address.isValid()) {
            if (errorsOut) {
                errorsOut->append(QObject::tr("Could not fetch the shipping address of order %1: %2")
                                      .arg(parentSn, mkt->lastError()));
            }
            continue;
        }

        FulfillmentRequest request;
        request.fulfillmentOrderId = mkt->orderIdPrefix() + QStringLiteral("-") + parentSn;
        request.comment            = QStringLiteral("%1 order %2").arg(mkt->displayName(), parentSn);
        request.address            = address;

        OrderShipmentCandidate c;
        c.marketplaceOrderId = parentSn;
        c.modeLabel          = fbaSource->displayName();
        bool hasTracking = false;
        for (const auto &order : group) {
            FulfillmentItem item;
            item.sku      = order.sku;
            item.itemId   = order.orderSn;
            item.quantity = order.quantity;
            request.items.append(item);
            c.skus.append(order.sku);
            if (!order.trackingNumber.isEmpty())
                hasTracking = true;
        }

        c.request          = request;
        c.payload          = fbaSource->previewFulfillmentOrder(request);
        c.checkedByDefault = !hasTracking;
        if (hasTracking)
            c.note = QObject::tr("⚠ already has tracking number");
        out->append(std::move(c));
    }
}

QCoro::Task<void> TemuOrderFulfillmentMarketplace::createFulfillmentOrders(
    QSettings *settings,
    QDir,
    QList<OrderShipmentCandidate> checkedCandidates,
    QStringList *resultsOut,
    ProgressFn onProgress)
{
    if (resultsOut) resultsOut->clear();
    if (!resultsOut || !settings)
        co_return;

    QList<AbstractInventorySource *> sources =
        AbstractInventorySourceFactory::buildAllInstances(settings);
    auto cleanup = qScopeGuard([&]() { qDeleteAll(sources); });

    AbstractInventorySource *fbaSource =
        AbstractInventorySourceFactory::findById(sources, AmazonFbaInventorySource::ID);
    if (!fbaSource) {
        resultsOut->append(QObject::tr("✗ No Amazon FBA fulfillment source configured."));
        co_return;
    }

    for (const OrderShipmentCandidate &c : checkedCandidates) {
        logMsg(onProgress, QObject::tr("→ Creating Amazon MCF order %1…")
                               .arg(c.request.fulfillmentOrderId));
        fbaSource->clearLastError();
        const bool ok = co_await fbaSource->createFulfillmentOrder(c.request);
        resultsOut->append(ok
            ? QObject::tr("✓ %1 created").arg(c.request.fulfillmentOrderId)
            : QObject::tr("✗ %1 failed: %2").arg(c.request.fulfillmentOrderId, fbaSource->lastError()));
    }
}

QCoro::Task<void> TemuOrderFulfillmentMarketplace::syncOrders(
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

    QList<AbstractTargetMarketplace *> stores =
        AbstractTargetMarketplaceFactory::buildAllInstances(settings);
    auto cleanup = qScopeGuard([&]() { qDeleteAll(stores); });

    const TableMarketplaceOrders::SyncPlan syncPlan = TableMarketplaceOrders::buildSyncPlan(rows);
    for (const QString &msg : syncPlan.skippedMessages)
        logMsg(onProgress, msg);

    int successOrderCount = 0;
    int successItemCount = 0;

    for (int i = 0; i < syncPlan.batches.size(); ++i) {
        const auto &batch = syncPlan.batches[i];

        QStringList itemIds;
        QStringList trackingNums;
        for (const ShipmentPackage &pkg : batch.packages) {
            trackingNums.append(pkg.tracking.trackingNumber);
            for (const MarketOrder &item : pkg.items)
                itemIds.append(item.itemId);
        }

        AbstractTargetMarketplace *mkt = findStoreById(stores, batch.marketplaceId);
        if (!mkt) {
            logMsg(onProgress, QObject::tr("Skipping order %1: marketplace \"%2\" is not configured anymore.")
                                   .arg(batch.parentOrderSn, batch.marketplaceId));
            continue;
        }

        logMsg(onProgress, QObject::tr("→ Shipping order %1 (%2 item(s): %3) on %4 with tracking %5…")
                               .arg(batch.parentOrderSn)
                               .arg(itemIds.size())
                               .arg(itemIds.join(QStringLiteral(", ")),
                                    mkt->displayName(),
                                    trackingNums.join(QStringLiteral(", "))));

        const bool ok = co_await mkt->confirmShipment(batch.packages,
            [onProgress](const QString &msg) {
                if (onProgress)
                    onProgress(QStringLiteral("  ") + msg);
            });

        if (ok) {
            logMsg(onProgress, QObject::tr("  ✓ Successfully shipped order %1 (%2 item(s)) on %3.")
                                   .arg(batch.parentOrderSn)
                                   .arg(itemIds.size())
                                   .arg(mkt->displayName()));
            ++successOrderCount;
            successItemCount += itemIds.size();
        } else {
            logMsg(onProgress, QObject::tr("  ✗ Failed to ship order %1: %2")
                                   .arg(batch.parentOrderSn, mkt->lastError()));
        }
    }

    if (syncedOrdersOut) *syncedOrdersOut = successOrderCount;
    if (syncedItemsOut)  *syncedItemsOut  = successItemCount;
}
