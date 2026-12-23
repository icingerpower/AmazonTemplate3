#ifndef PANEMARKETPLACES_H
#define PANEMARKETPLACES_H

#include <QHash>
#include <QList>
#include <QPointer>
#include <QSet>
#include <QWidget>
#include <QCoro/QCoroTask>

#include "marketplaces/ProductSuggestionEngine.h"
#include "marketplaces/TableMarketplaceOrders.h"

QT_BEGIN_NAMESPACE
namespace Ui { class PaneMarketplaces; }
QT_END_NAMESPACE

class AbstractInventorySource;
class AbstractOrderFulfillmentMarketplace;
class AbstractTargetMarketplace;
class TableMarketplaceProducts;
class QDialog;
class QStandardItemModel;

class PaneMarketplaces : public QWidget
{
    Q_OBJECT
public:
    explicit PaneMarketplaces(QWidget *parent = nullptr);
    ~PaneMarketplaces();

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    friend class ProductSuggestionTests;
    friend class OrderFulfillmentTests;
    Ui::PaneMarketplaces     *ui;
    TableMarketplaceProducts *m_model = nullptr;
    TableMarketplaceOrders   *m_ordersModel = nullptr;
    QStandardItemModel       *m_orderMarketplacesModel = nullptr;

    // Loaded orders cached per AbstractOrderFulfillmentMarketplace::id().
    QHash<QString, QList<TableMarketplaceOrders::OrderRow>> m_ordersByMarketplaceId;
    QSet<QString>                                           m_loadedOrderMarketplaces;

    // Configured platforms, built by the registered factories (Recorder
    // pattern) from the working directory settings. Owned. Rebuilt on Load.
    QList<AbstractTargetMarketplace *> m_marketplaces;
    QList<AbstractInventorySource *>   m_sources;

    // Full fulfillment-source inventory and per-platform store SKU sets from
    // the latest Load, used by "Suggest product to list".
    QList<StockRecord>                 m_sourceInventory;
    QList<TargetPlatformInventory>     m_targetPlatformInventories;

    QCoro::Task<void>  m_loadTask;
    QCoro::Task<void>  m_loadOrdersTask;
    QCoro::Task<void>  m_syncOrdersTask;
    QCoro::Task<void>  m_syncInventoryTask;
    QCoro::Task<void>  m_shipByAmzTask;
    QCoro::Task<void>  m_deleteOrderTask;
    QPointer<QDialog>  m_progressDlg; // survives tab switches; null when not loading

    void _rebuildPlatforms();
    void _initOrderMarketplacesList();
    void _refreshOrderMarketplaceLabels();
    void _onSelectedOrderMarketplaceChanged();
    AbstractOrderFulfillmentMarketplace *_selectedOrderMarketplace() const;
    AbstractInventorySource   *_source() const; // first configured source, or nullptr
    AbstractTargetMarketplace *_marketplaceById(const QString &id) const;
    void                _invalidateAmazonCacheForSku(const QString &sku);
    void                _applyRedOnlyFilter();
    void                _applyLocalProductNames();
    void                _refreshLoadCacheButton();
    void                _refreshLatestSuggestionsButton();
    void                _onLoadCache();
    void                _onSuggestProducts();
    void                _onViewLatestSuggestions();
    QCoro::Task<void>   _onLoad();
    QCoro::Task<void>   _onLoadOrders();
    QCoro::Task<void>   _onSyncOrders();
    QCoro::Task<void>   _onSyncInventory();
    QCoro::Task<void>   _onShipByAmazon();
    QCoro::Task<void>   _onDeleteUnpaidCjOrder(QString amazonOrderId, QString cjOrderId);
};

#endif // PANEMARKETPLACES_H
