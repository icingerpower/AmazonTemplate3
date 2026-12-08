#ifndef AMAZONFBAINVENTORYSOURCE_H
#define AMAZONFBAINVENTORYSOURCE_H

#pragma GCC optimize("O1")

#include <QHash>

#include "AbstractInventorySource.h"
#include "AbstractInventorySourceFactory.h"

class AmazonInventoryApi;
class AmazonDataCache;

// Amazon FBA (EU pool) as fulfillment/inventory source. Created by
// AmazonFbaInventorySourceFactory from the "AmazonApi/*" settings keys.
class AmazonFbaInventorySource : public AbstractInventorySource
{
public:
    AmazonFbaInventorySource(const QString &lwaClientId, const QString &lwaClientSecret,
                             const QString &lwaRefreshToken, const QString &sellerId);
    ~AmazonFbaInventorySource() override;
    void setDataCache(AmazonDataCache *cache);

    static inline const QString ID = QStringLiteral("amazon_fba_eu");

    QString id()          const override { return ID; }
    QString displayName() const override { return QStringLiteral("Amazon FBA EU"); }
    QString lastError()   const override;
    void    clearLastError()    override;

    QCoro::Task<void> fetchAllInventory(QStringList filterSkus, QList<StockRecord> *out,
                                        ProgressFn onProgress) override;
    QCoro::Task<void> fetchInventory(QStringList skus, QList<StockRecord> *out,
                                     ProgressFn onProgress) override;
    QCoro::Task<void> fetchSalesUnits(QString sku, int days, int *out) override;

    QCoro::Task<void> fetchTracking(QString fulfillmentOrderId, TrackingInfo *out) override;
    QCoro::Task<void> fetchTrackingByItem(QString fulfillmentOrderId,
                                          QHash<QString, TrackingInfo> *byItemId,
                                          TrackingInfo *fallbackOut) override;
    static void extractTrackingFromFulfillmentOrder(const QJsonObject &detailedOrder,
                                                    QHash<QString, TrackingInfo> *byItemId,
                                                    TrackingInfo *fallbackOut);
    QJsonObject previewFulfillmentOrder(FulfillmentRequest request) const override;
    QCoro::Task<bool> createFulfillmentOrder(FulfillmentRequest request) override;

private:
    AmazonInventoryApi *m_api = nullptr; // owned
    AmazonDataCache *m_dataCache = nullptr; // owned, optional
};

// Registered explicitly in AbstractInventorySourceFactory::getFactories()
// (same pattern as AbstractFiller::ALL_FILLERS_SORTED — a static-lib linker
// drops object files whose static self-registration is never referenced).
class AmazonFbaInventorySourceFactory : public AbstractInventorySourceFactory
{
public:
    static inline const QString PLATFORM_ID = QStringLiteral("amazon_fba");

    QString platformId()          const override { return PLATFORM_ID; }
    QString platformDisplayName() const override { return QStringLiteral("Amazon FBA"); }
    QList<AbstractInventorySource *> createInstances(QSettings *settings) const override;
};

#endif // AMAZONFBAINVENTORYSOURCE_H
