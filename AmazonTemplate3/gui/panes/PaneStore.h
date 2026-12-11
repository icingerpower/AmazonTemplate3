#ifndef PANESTORE_H
#define PANESTORE_H

#include <QDir>
#include <QHash>
#include <QList>
#include <QPixmap>
#include <QSet>
#include <QStringList>
#include <QWidget>

#include <QCoro/QCoroTask>

#include "apis/AmazonCatalogApi.h"
#include "AmazonMarketplace.h"
#include "StorePlacements.h"
#include "StoreSales.h"
#include "AbstractCli.h"
#include "../DialogGenStorefrontImage.h"

QT_BEGIN_NAMESPACE
namespace Ui { class PaneStore; }
QT_END_NAMESPACE

class TreeDeletedProducts;
class TableStoreAsin;
class TreeBrandCategories;
class QStandardItemModel;
class AbstractInventorySource;

class PaneStore : public QWidget
{
    Q_OBJECT

public:
    explicit PaneStore(QWidget *parent = nullptr);
    ~PaneStore();

    void setWorkingDir(const QDir &workingDir);
    void setAvailableClis(const QList<AbstractCli *> &clis);

private:
    friend class StoreTests;
    Ui::PaneStore          *ui;
    QDir                    m_workingDir;
    AmazonCatalogApi       *m_catalogApi     = nullptr;
    TreeBrandCategories    *m_treeModel      = nullptr;
    QStandardItemModel     *m_countriesModel = nullptr;
    TableStoreAsin         *m_storeModel     = nullptr;
    bool                    m_tableColumnsInitialized = false;
    bool                    m_exportInProgress = false;

    QList<AbstractCli *>    m_availableClis;

    QHash<QString, AmazonCatalogApi::StoreItem> m_asinToItem;
    QHash<QString, QPixmap>                     m_asinToPixmap;
    QHash<QString, QString>                     m_asinToSizingImagePath;
    QHash<QString, QString>                     m_asinToThumbImagePath;
    QList<AmazonCatalogApi::StoreItem>          m_items;

    // Orders use stable product/color group keys, with an independent list per node.
    // New products appear first; old global/ASIN order files provide a fallback.
    QStringList             m_savedOrder; // legacy fallback for nodes without their own order
    QHash<QString, QStringList> m_nodeOrders;
    TreeDeletedProducts *m_deletedProducts = nullptr;
    StorePlacements         m_placements;
    QList<QStringList>      m_customPaths; // manually added tree node paths, persisted

    QCoro::Task<void> m_retrieveTask;
    QCoro::Task<void> m_imageTask;
    QCoro::Task<void> m_stockRefreshTask;
    QCoro::Task<void> m_salesTask;
    StoreSales m_sales;
    std::shared_ptr<bool> m_salesCancelled;

    // Sales/stock cache (per SKU, lowercased), shared 24h-TTL/partial-refetch
    // convention with PaneMarketplaces' AmazonCache — see _loadStockCache/_saveStockCache.
    QHash<QString, int> m_stockAvailableBySkuLower; // -1 = unknown
    QHash<QString, int> m_stockSales90BySkuLower;   // units sold in the last 90 days, -1 = unknown
    qint64               m_stockCacheTimestampUtc = 0; // 0 = never loaded

    AmazonCatalogApi *_catalogApi();
    QString           _marketplaceId() const;

    bool eventFilter(QObject *obj, QEvent *event) override;

    void _populateCountriesList();
    void _adjustCountriesHeight();
    void _loadFromDisk(const QString &marketplaceId);
    void _saveToDisk(const QString &marketplaceId,
                     const QList<AmazonCatalogApi::StoreItem> &items);
    void _applyItems(const QList<AmazonCatalogApi::StoreItem> &items);
    QPixmap _pixmapForAsin(const QString &asin);
    void _buildTable(const QStringList &asins);
    void _onTreeSelectionChanged();
    void _onCountrySelectionChanged();
    void _updateTableActions();
    void _updateTableForCurrentSelection();
    void _onMerge();
    void _onMoveProducts();
    void _onTransferProducts(bool duplicate);
    QStringList _rawPath(const QStringList &displayPath) const;
    QStringList _orderForCurrentNode() const;
    void _onRemoveProducts();
    void _onViewDeleted();
    void _restoreDeleted(const QSet<QString> &asins);
    void _refreshAfterProductAction();
    void _onAddCategory();
    void _onRemoveCategory();
    void _onCopyAsins();

    // Row numbers with at least one selected cell in tableViewAsins, sorted
    // ascending, no duplicates — built from selectedIndexes() (all columns)
    // rather than selectionModel()->selectedRows() (column 0 only). Prefer
    // this everywhere: selectedRows() missed the last row of a large
    // selection in practice (reported for Copy ASINs and Export).
    QList<int> _selectedTableRows() const;

    // Maps every ASIN in visibleAsins to the full (product,color) group it
    // belongs to — same grouping key _buildTable() uses to build rows, so
    // Move/Remove/Duplicate act on exactly what a selected row represents.
    QHash<QString, QStringList> _buildAsinGroups(const QStringList &visibleAsins) const;

    bool            _isCurrentNodeCustom() const;
    void            _loadCustomPaths();
    void            _saveCustomPaths();
    void _onMoveToTop();
    void _onMoveUp();
    void _onMoveDown();
    void _onMoveToBottom();
    void _loadOrder();
    void _saveOrder();
    // Save order independently for the selected category path.
    void _syncSavedOrderFromVisibleRows();
    void _onSortBySales();
    void _sortByCachedSales();
    QList<QStringList> _salesRegions();
    QString _salesScope();
    QCoro::Task<void> _refreshSales(bool sortAfterwards);
    void _onOldInBottom();
    QCoro::Task<void> _moveOldProductsAfterSales();

    QStringList _currentNodePath() const;

    void _onGenStorefrontImage();
    void _loadStorefrontVersions();           // refreshes listVersionStrip + image labels
    void _onStorefrontImageGenerated(const QString &horizontalPath, const QString &squarePath);
    void _showStorefrontImage(const QString &absPath);
    void _deleteSelectedVersion();

    QCoro::Task<void> _onRetrieve();
    QCoro::Task<void> _loadImages(QStringList asins);

    void _loadStockCache();
    void _saveStockCache() const;
    // Aggregated (available, sales90d) across every SKU in groupAsins;
    // component is -1 when nothing in the group has cached data for it.
    void _aggregateStock(const QStringList &groupAsins,
                         int *availableOut, int *sales90Out) const;
    QCoro::Task<void> _onRefreshSalesStock();

    // English category names (TreeBrandCategories::ColEnglishName), persisted
    // separately from the catalog cache since they survive Retrieve/Merge/Move.
    void _loadEnglishCategoryNames();
    void _saveEnglishCategoryNames();

    // One label per distinct language across every marketplace with
    // credentials configured, e.g. "EN (GB, US, CA, IE)" — country codes
    // sharing a language are grouped under it rather than repeated per code.
    QStringList _configuredLanguageLabels();

    void _onExportProducts();
    void _onExportCountry();
    void _exportProducts(const QString &countryCode = {});
};

#endif // PANESTORE_H
