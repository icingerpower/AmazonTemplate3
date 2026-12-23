#ifndef TEMUORDERFULFILLMENTMARKETPLACE_H
#define TEMUORDERFULFILLMENTMARKETPLACE_H

#pragma GCC optimize("O1")

#include "AbstractOrderFulfillmentMarketplace.h"

// Order fulfillment adapter for Temu stores, fulfilled by Amazon FBA (MCF).
class TemuOrderFulfillmentMarketplace : public AbstractOrderFulfillmentMarketplace
{
public:
    static inline const QString ID = QStringLiteral("temu");

    QString id()                    const override { return ID; }
    QString displayName()           const override { return QStringLiteral("Temu"); }
    QString fulfillmentSourceName() const override { return QStringLiteral("Amazon FBA EU"); }

    QString shipButtonText()        const override { return QStringLiteral("Ship orders by Amz"); }
    QString shipButtonToolTip()     const override
    {
        return QStringLiteral("Create an Amazon MCF fulfillment order for the selected Temu order(s), "
                              "with id marketplace-orderID (e.g. temu-PO-…)");
    }
    QString syncButtonText()        const override { return QStringLiteral("Sync orders"); }
    QString syncButtonToolTip()     const override
    {
        return QStringLiteral("Mark the Temu order(s) as shipped, adding the Amazon MCF tracking number");
    }

    QCoro::Task<void> loadOrders(QSettings *settings,
                                 QDir workingDir,
                                 QList<TableMarketplaceOrders::OrderRow> *out,
                                 ProgressFn onProgress) override;

    QCoro::Task<void> buildShipmentCandidates(
        QSettings *settings,
        QDir workingDir,
        QList<TableMarketplaceOrders::OrderRow> selectedRows,
        QList<OrderShipmentCandidate> *out,
        QStringList *errorsOut,
        ProgressFn onProgress) override;

    QCoro::Task<void> createFulfillmentOrders(
        QSettings *settings,
        QDir workingDir,
        QList<OrderShipmentCandidate> checkedCandidates,
        QStringList *resultsOut,
        ProgressFn onProgress) override;

    QCoro::Task<void> syncOrders(
        QSettings *settings,
        QDir workingDir,
        QList<TableMarketplaceOrders::OrderRow> rows,
        int *syncedOrdersOut,
        int *syncedItemsOut,
        ProgressFn onProgress) override;
};

#endif // TEMUORDERFULFILLMENTMARKETPLACE_H
