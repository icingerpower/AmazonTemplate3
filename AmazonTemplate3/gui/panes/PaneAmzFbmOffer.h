#ifndef PANEAMZFBMOFFER_H
#define PANEAMZFBMOFFER_H

#pragma GCC optimize("O1")

#include "apis/CjDropshippingApi.h"
#include "marketplaces/CjSkuMappingStore.h"
#include "marketplaces/TreeAmzFbmOfferModel.h"
#include "pricing/AmazonPricingRepository.h"
#include <QCoro/QCoroTask>
#include <QDir>
#include <QHash>
#include <QSettings>
#include <QWidget>
#include <memory>

class CatalogFilterWidget;
class QCheckBox;
class QLabel;
class QPushButton;
class QRadioButton;
class QSpinBox;
class QTreeView;

class PaneAmzFbmOffer : public QWidget
{
    Q_OBJECT
public:
    explicit PaneAmzFbmOffer(QWidget *parent = nullptr);
    explicit PaneAmzFbmOffer(const QDir &workingDir, QWidget *parent = nullptr);
    ~PaneAmzFbmOffer() override;

    TreeAmzFbmOfferModel *model() const { return m_model; }
    AmzFbmOfferViewProxy *proxyModel() const { return m_proxy; }
    CatalogFilterWidget *filterWidget() const { return m_filterWidget; }

private:
    void loadMarkets();
    void loadPriceDeltas();
    void savePriceDeltas();
    void updatePriceDeltasSummary();
    void loadCachedCatalogAndSales();
    void loadCachedRegionalSales();
    void saveCachedRegionalSales() const;
    void loadCachedRegionalInventory();
    void saveCachedRegionalInventory() const;
    void loadCachedCjStock();
    void saveCachedCjStock() const;
    void rebuildFilterChoices();
    void applyFilter();
    void updateSelectionSummary();

    void onSpecialCheck();
    void onEditPriceDeltas();
    void onAssignCjVariants();
    void onViewCjOrders();
    void onExportCjCsv();

    QList<Pricing::Market> enabledFbmMarkets() const;
    QList<CjDropshippingApi::PreOrderItem> buildCheckedPreOrderItems(QStringList *missingVidSkus = nullptr) const;
    QString cjApiKey() const;
    QString cjStorageId() const;
    AmazonPricingRepository::Credentials pricingCredentials(bool includeSecrets) const;
    std::unique_ptr<AmazonCatalogApi> createCatalogApi() const;

    QCoro::Task<void> retrieveCatalogAndSales();
    QCoro::Task<void> refreshFbaStockOnly();
    QCoro::Task<void> fetchRegionalFbaInventory(QSet<QString> selectedMarketplaceIds,
                                                std::function<void(const QString &)> log,
                                                std::function<void(const QString &, int, int, const QString &)> progress);
    QCoro::Task<void> createCjPreInventoryOrder();
    QCoro::Task<void> fetchMissingListingsForStockedCjSkus(
        QList<Pricing::Market> targetMarkets,
        QList<CjDropshippingApi::PrivateStock> cjStockVariants);
    QCoro::Task<void> retrieveCjStockAndSyncFbm();

    QDir m_working;
    QSettings m_settings;
    CjSkuMappingStore m_mappingStore;
    TreeAmzFbmOfferModel *m_model = nullptr;
    AmzFbmOfferViewProxy *m_proxy = nullptr;

    CatalogFilterWidget *m_filterWidget = nullptr;
    QSpinBox *m_spinMaxFbaStock = nullptr;
    QCheckBox *m_checkHideUnselected = nullptr;
    QRadioButton *m_radioSortSmart = nullptr;
    QRadioButton *m_radioSortRecent = nullptr;
    QSpinBox *m_spinOrderQty = nullptr;
    QSpinBox *m_spinTriggerMaxStock = nullptr;
    QLabel *m_labelPriceDeltas = nullptr;
    QLabel *m_labelSelection = nullptr;
    QLabel *m_labelStatus = nullptr;
    QTreeView *m_treeView = nullptr;

    QPushButton *m_btnCreateCjOrder = nullptr;
    QPushButton *m_btnViewCjOrders = nullptr;
    QPushButton *m_btnExportCjCsv = nullptr;
    QPushButton *m_btnSyncCjAndFbm = nullptr;
    QPushButton *m_btnAssignCj = nullptr;

    QList<Pricing::Market> m_markets;
    QHash<QString, QCheckBox *> m_fbmMarketChecks;
    QHash<QString, double> m_priceDeltasEur;
    QList<Pricing::Row> m_cachedRows;
    QHash<QString, QString> m_parentSkuBySkuLower;
    QHash<QString, TreeAmzFbmOfferModel::RegionalSales> m_regionalSalesBySkuLower;
    QHash<QString, TreeAmzFbmOfferModel::RegionalInventory> m_regionalInvBySkuLower;
    QHash<QString, int> m_cjStockBySkuLower;
    QList<CjDropshippingApi::PrivateStock> m_cachedCjStockVariants;
    QString m_salesSourceSummary;
    QString m_invSourceSummary;

    bool m_loading = true;
    bool m_busy = false;
    std::shared_ptr<bool> m_cancelled;
    QCoro::Task<void> m_task;
};

#endif // PANEAMZFBMOFFER_H
