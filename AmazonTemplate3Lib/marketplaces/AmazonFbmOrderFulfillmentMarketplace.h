#ifndef AMAZONFBMORDERFULFILLMENTMARKETPLACE_H
#define AMAZONFBMORDERFULFILLMENTMARKETPLACE_H

#pragma GCC optimize("O1")

#include "AbstractOrderFulfillmentMarketplace.h"

#include <QDateTime>
#include <QDir>
#include <QHash>
#include <QList>
#include <QString>

class QNetworkAccessManager;

// Persisted mapping AmazonOrderId -> CJ Dropshipping customer fulfillment order
// stored in {workingDir}/fbm/cj_fulfillment_orders.json so tracking sync works
// across app restarts.
struct CjFulfillmentOrderRecord {
    QString amazonOrderId;
    QString cjOrderId;
    QString storageId;
    QString fromCountryCode;
    QString logisticName;
    QString orderMode;     // "cj_inventory" | "dropshipping"
    QString createdAtUtc;

    bool isValid() const { return !amazonOrderId.trimmed().isEmpty() && !cjOrderId.trimmed().isEmpty(); }
};

class CjFulfillmentOrderStore
{
public:
    explicit CjFulfillmentOrderStore(QDir workingDir = {});

    QString filePath() const;
    bool load(QString *errorOut = nullptr);
    bool save(QString *errorOut = nullptr) const;

    bool contains(const QString &amazonOrderId) const;
    CjFulfillmentOrderRecord recordFor(const QString &amazonOrderId) const;
    void setRecord(const CjFulfillmentOrderRecord &rec);
    void removeRecord(const QString &amazonOrderId);
    const QHash<QString, CjFulfillmentOrderRecord> &all() const { return m_byOrderId; }

private:
    QDir m_workingDir;
    QHash<QString, CjFulfillmentOrderRecord> m_byOrderId;
};

// In-batch atomic CJ Private Inventory allocation pool (ported from
// WebsiteEcom/orders/cj_order_push.py). Ensures multiple orders pushed together
// never double-spend the same unit in a CJ warehouse.
class CjPrivateInventoryPool
{
public:
    struct RequiredItem {
        QString vid;
        QString cjSku;
        int     quantity = 0;
    };

    struct Deduction {
        bool    isVidBucket = true;
        QString key;
        int     quantity = 0;
    };

    struct Reservation {
        bool             ok = false;
        QString          storageId;
        QString          fromCountryCode;
        QList<Deduction> deductions;
    };

    explicit CjPrivateInventoryPool(QString defaultStorageId = {});

    void setWarehouseCountry(const QString &storageId, const QString &countryCode);
    void addStock(const QString &storageId, const QString &vid, const QString &sku, int qty);

    Reservation tryReserveOrder(const QList<RequiredItem> &items);
    void        releaseReservation(const Reservation &reservation);
    int         remainingStock(const QString &storageId,
                               const QString &vid,
                               const QString &sku) const;

private:
    QStringList _candidateStorages() const;

    QString                                 m_defaultStorageId;
    QHash<QString, QHash<QString, int>>     m_byVid;      // storageId -> {vid -> qty}
    QHash<QString, QHash<QString, int>>     m_bySkuLower; // storageId -> {skuLower -> qty}
    QHash<QString, QString>                 m_countryByStorage;
};

// Order fulfillment adapter for Amazon FBM (MFN) orders, fulfilled by
// CJ Dropshipping Private Inventory (unpaid createOrderV2 payType=3 + cart
// consolidation + tracking sync back to Amazon via SP-API confirmShipment).
class AmazonFbmOrderFulfillmentMarketplace : public AbstractOrderFulfillmentMarketplace
{
public:
    static inline const QString ID = QStringLiteral("amazon_fbm");

    QString id()                    const override { return ID; }
    QString displayName()           const override { return QStringLiteral("Amazon"); }
    QString fulfillmentSourceName() const override { return QStringLiteral("CJ Dropshipping"); }

    QString shipButtonText()        const override { return QStringLiteral("Ship orders by CJ"); }
    QString shipButtonToolTip()     const override
    {
        return QStringLiteral("Create unpaid CJ Dropshipping order(s) using CJ Private Inventory "
                              "for the selected Amazon FBM order(s)");
    }
    QString syncButtonText()        const override { return QStringLiteral("Sync orders"); }
    QString syncButtonToolTip()     const override
    {
        return QStringLiteral("Confirm shipment on Amazon with the CJ tracking number(s)");
    }

    // Strips trailing "-FBM" (case-insensitive) so FBM offer SKUs match base
    // Amazon->CJ SKU mappings stored in CjSkuMappingStore.
    static QString stripFbmSuffix(const QString &sku);

    // Test seams for offline unit tests (optional borrowed NAM + credential bypass)
    void setNetworkAccessManagerForTests(QNetworkAccessManager *nam) { m_testNam = nam; }
    void setCredentialAppForTests(const QString &app) { m_credentialApp = app; }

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

    // Delete an unpaid/in-cart CJ order via CJ API (when CREATED or IN_CART)
    // and remove the local mapping so the Amazon FBM order can be recreated.
    QCoro::Task<void> deleteUnpaidCjOrder(
        QSettings *settings,
        QDir workingDir,
        QString amazonOrderId,
        QString cjOrderId,
        bool *okOut,
        QString *messageOut);

    // Cross-continent FBM inventory sync after a CJ order is placed (e.g., an
    // order in Amazon EU already decremented EU to 0, but NA/JP still list 1).
    struct CrossRegionFbmUpdate {
        QString fbmSku;
        QString originRegionKey; // e.g. "eu" (skip this region)
        int     newQuantity = 0; // remaining CJ stock (e.g. 0)
    };

    static QList<CrossRegionFbmUpdate> collectCrossRegionFbmUpdates(
        const QList<OrderShipmentCandidate> &succeededCandidates);
    QStringList otherConfiguredContinentNames(QSettings *settings,
                                              const QString &excludeRegionKey) const;
    static QString continentLabelForRegion(const QString &regionKey);

    QCoro::Task<void> updateFbmInventoryInOtherContinents(
        QSettings *settings,
        QDir workingDir,
        QList<CrossRegionFbmUpdate> updates,
        int *updatedCountOut,
        int *failedCountOut,
        ProgressFn onProgress);

private:
    QString _lookupSecret(QSettings *settings, const QString &key) const;

    QNetworkAccessManager *m_testNam = nullptr;
    QString                m_credentialApp = QStringLiteral("AmazonTemplate3");
};

#endif // AMAZONFBMORDERFULFILLMENTMARKETPLACE_H
