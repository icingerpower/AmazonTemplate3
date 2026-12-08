#ifndef CJINVENTORYSOURCE_H
#define CJINVENTORYSOURCE_H

#pragma GCC optimize("O1")

#include <QDir>
#include <QString>

#include "AbstractInventorySource.h"
#include "AbstractInventorySourceFactory.h"

class CjDropshippingApi;

// CJ Dropshipping Private Inventory warehouse as an AbstractInventorySource.
class CjInventorySource : public AbstractInventorySource
{
public:
    static inline const QString ID = QStringLiteral("cj_dropshipping");

    CjInventorySource(const QString &apiKey,
                      const QString &defaultStorageId,
                      const QDir &workingDir = {});
    ~CjInventorySource() override;

    QString id()          const override { return ID; }
    QString displayName() const override { return QStringLiteral("CJ Dropshipping"); }
    QString lastError()   const override;
    void    clearLastError()    override;

    QCoro::Task<void> fetchAllInventory(QStringList filterSkus,
                                        QList<StockRecord> *out,
                                        ProgressFn onProgress) override;
    QCoro::Task<void> fetchInventory(QStringList skus,
                                     QList<StockRecord> *out,
                                     ProgressFn onProgress) override;
    QCoro::Task<void> fetchSalesUnits(QString sku, int days, int *out) override;

    QCoro::Task<void> fetchTracking(QString fulfillmentOrderId,
                                    TrackingInfo *out) override;
    QJsonObject previewFulfillmentOrder(FulfillmentRequest request) const override;
    QCoro::Task<bool> createFulfillmentOrder(FulfillmentRequest request) override;

private:
    CjDropshippingApi *m_api = nullptr; // owned
    QString            m_storageId;
    QDir               m_workingDir;
    QString            m_lastError;
};

class CjInventorySourceFactory : public AbstractInventorySourceFactory
{
public:
    static inline const QString PLATFORM_ID = QStringLiteral("cj_dropshipping");

    QString platformId()          const override { return PLATFORM_ID; }
    QString platformDisplayName() const override { return QStringLiteral("CJ Dropshipping"); }
    QList<AbstractInventorySource *> createInstances(QSettings *settings) const override;
};

#endif // CJINVENTORYSOURCE_H
