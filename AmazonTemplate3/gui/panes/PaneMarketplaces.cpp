#pragma GCC optimize("O1")
#include "PaneMarketplaces.h"
#include "ui_PaneMarketplaces.h"

#include "AbstractInventorySource.h"
#include "AbstractInventorySourceFactory.h"
#include "AbstractOrderFulfillmentMarketplace.h"
#include "AmazonFbaInventorySource.h"
#include "AmazonFbmOrderFulfillmentMarketplace.h"
#include "AbstractTargetMarketplace.h"
#include "AbstractTargetMarketplaceFactory.h"
#include "MarketplaceTypes.h"
#include "MarketplaceInventoryCache.h"
#include "TableMarketplaceProducts.h"
#include "TableMarketplaceOrders.h"
#include "../DialogSuggestProducts.h"

#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QClipboard>
#include <QComboBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QShowEvent>
#include <QSpinBox>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QTableWidget>
#include <QTextEdit>
#include <QVBoxLayout>

#include "../../common/workingdirectory/WorkingDirectoryManager.h"
#include "pricing/AmazonDataCache.h"
#include <QDir>
#include <QFile>
#include <QSettings>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QSet>
#include <algorithm>

// ---------------------------------------------------------------------------
// Fulfillment source inventory/sales cache (24 h, partial — failed entries
// are re-fetched on the next Load).
// ---------------------------------------------------------------------------

static void saveAmazonCache(const QList<StockRecord> &records,
                            const QHash<QString, int> &sales,
                            bool fullSourceInventory = true)
{
    auto s = WorkingDirectoryManager::instance()->settings();
    s->setValue(QStringLiteral("AmazonCache/timestamp"), QDateTime::currentDateTimeUtc().toSecsSinceEpoch());
    s->setValue(QStringLiteral("AmazonCache/fullSourceInventory"), fullSourceInventory);

    QJsonArray invArray;
    for (const auto &item : records) {
        QJsonObject obj;
        obj.insert(QStringLiteral("sku"), item.sku);
        obj.insert(QStringLiteral("asin"), item.asin);
        obj.insert(QStringLiteral("available"), item.available);
        obj.insert(QStringLiteral("inbound"), item.inbound);
        if (!item.productName.isEmpty())
            obj.insert(QStringLiteral("productName"), item.productName);
        invArray.append(obj);
    }
    s->setValue(QStringLiteral("AmazonCache/inventory"), QString::fromUtf8(QJsonDocument(invArray).toJson(QJsonDocument::Compact)));

    QJsonObject salesObj;
    for (auto it = sales.begin(); it != sales.end(); ++it) {
        salesObj.insert(it.key(), it.value());
    }
    s->setValue(QStringLiteral("AmazonCache/sales"), QString::fromUtf8(QJsonDocument(salesObj).toJson(QJsonDocument::Compact)));
}

static bool loadAmazonCache(QList<StockRecord> *recordsOut, QHash<QString, int> *salesOut)
{
    auto s = WorkingDirectoryManager::instance()->settings();
    if (!s->contains(QStringLiteral("AmazonCache/timestamp"))) {
        return false;
    }
    // Require the full-source-inventory marker so legacy partial caches (which
    // only stored target-marketplace SKUs) are refreshed once on Load.
    if (!s->value(QStringLiteral("AmazonCache/fullSourceInventory"), false).toBool()) {
        return false;
    }

    qint64 cacheTime = s->value(QStringLiteral("AmazonCache/timestamp")).toLongLong();
    qint64 now = QDateTime::currentDateTimeUtc().toSecsSinceEpoch();
    if (now - cacheTime > 24 * 3600) { // 24 hours
        return false;
    }

    // Load inventory
    QString invStr = s->value(QStringLiteral("AmazonCache/inventory")).toString();
    QJsonParseError err;
    QJsonDocument invDoc = QJsonDocument::fromJson(invStr.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError) return false;

    recordsOut->clear();
    QJsonArray invArray = invDoc.array();
    for (const auto &val : invArray) {
        QJsonObject obj = val.toObject();
        StockRecord item;
        item.sku = obj.value(QStringLiteral("sku")).toString();
        item.asin = obj.value(QStringLiteral("asin")).toString();
        item.available = obj.value(QStringLiteral("available")).toInt();
        item.inbound = obj.value(QStringLiteral("inbound")).toInt();
        item.productName = obj.value(QStringLiteral("productName")).toString();
        recordsOut->append(item);
    }

    // Load sales
    QString salesStr = s->value(QStringLiteral("AmazonCache/sales")).toString();
    QJsonDocument salesDoc = QJsonDocument::fromJson(salesStr.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError) return false;

    salesOut->clear();
    QJsonObject salesObj = salesDoc.object();
    for (const QString &key : salesObj.keys()) {
        salesOut->insert(key, salesObj.value(key).toInt());
    }

    return true;
}

PaneMarketplaces::PaneMarketplaces(QWidget *parent)
    : QWidget(parent)
    , ui(new Ui::PaneMarketplaces)
{
    ui->setupUi(this);

    ui->tableViewProducts->horizontalHeader()->setStretchLastSection(true);
    ui->tableViewProducts->verticalHeader()->hide();

    m_ordersModel = new TableMarketplaceOrders(this);
    ui->tableViewOrders->setModel(m_ordersModel);
    ui->tableViewOrders->horizontalHeader()->setStretchLastSection(true);
    ui->tableViewOrders->verticalHeader()->hide();

    _initOrderMarketplacesList();
    ui->splitterOrders->setStretchFactor(0, 0);
    ui->splitterOrders->setStretchFactor(1, 1);
    ui->splitterOrders->setSizes({170, 630});

    // Restore sync parameters from the working directory settings.
    {
        auto s = WorkingDirectoryManager::instance()->settings();
        ui->spinBoxMaxTarget->setValue(
            s->value(QStringLiteral("MarketplacesSync/maxTarget"), 0).toInt());
        ui->spinBoxPercentageToTargetMkt->setValue(
            s->value(QStringLiteral("MarketplacesSync/pctInventory"), 90).toInt());
        ui->spinBoxMinDays->setValue(
            s->value(QStringLiteral("MarketplacesSync/minDays"), 0).toInt());
    }
    auto onSyncParamChanged = [this]() {
        auto s = WorkingDirectoryManager::instance()->settings();
        s->setValue(QStringLiteral("MarketplacesSync/maxTarget"),
                    ui->spinBoxMaxTarget->value());
        s->setValue(QStringLiteral("MarketplacesSync/pctInventory"),
                    ui->spinBoxPercentageToTargetMkt->value());
        s->setValue(QStringLiteral("MarketplacesSync/minDays"),
                    ui->spinBoxMinDays->value());
        if (m_model)
            m_model->setSyncParams(ui->spinBoxPercentageToTargetMkt->value(),
                                   ui->spinBoxMaxTarget->value(),
                                   ui->spinBoxMinDays->value());
    };
    connect(ui->spinBoxMaxTarget, &QSpinBox::valueChanged, this, onSyncParamChanged);
    connect(ui->spinBoxPercentageToTargetMkt, &QSpinBox::valueChanged, this, onSyncParamChanged);
    connect(ui->spinBoxMinDays, &QSpinBox::valueChanged, this, onSyncParamChanged);

    connect(ui->buttonLoadCache, &QPushButton::clicked,
            this, &PaneMarketplaces::_onLoadCache);

    connect(ui->buttonLoad, &QPushButton::clicked, this, [this]() {
        m_loadTask = _onLoad();
    });

    connect(ui->buttonSyncInventory, &QPushButton::clicked, this, [this]() {
        m_syncInventoryTask = _onSyncInventory();
    });

    connect(ui->buttonLoadOrders, &QPushButton::clicked, this, [this]() {
        m_loadOrdersTask = _onLoadOrders();
    });

    connect(ui->buttonSyncOrders, &QPushButton::clicked, this, [this]() {
        m_syncOrdersTask = _onSyncOrders();
    });

    ui->tableViewOrders->setSelectionBehavior(QAbstractItemView::SelectRows);
    connect(ui->buttonShipByAmz, &QPushButton::clicked, this, [this]() {
        m_shipByAmzTask = _onShipByAmazon();
    });

    // Right-click on an Amazon FBM order row with an unpaid/in-cart CJ order:
    // allow deleting it from CJ (if CREATED/IN_CART) and unlinking locally so it can be recreated.
    ui->tableViewOrders->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(ui->tableViewOrders, &QTableView::customContextMenuRequested, this,
            [this](const QPoint &pos) {
        auto *amzMkt = dynamic_cast<AmazonFbmOrderFulfillmentMarketplace *>(_selectedOrderMarketplace());
        if (!amzMkt || !m_ordersModel)
            return;
        const QModelIndex idx = ui->tableViewOrders->indexAt(pos);
        if (!idx.isValid())
            return;
        const auto rows = m_ordersModel->orders();
        if (idx.row() < 0 || idx.row() >= rows.size())
            return;
        const auto &row = rows.at(idx.row());
        if (row.sourceOrderId.isEmpty() || !row.trackingNumber.isEmpty())
            return;

        QMenu menu(this);
        QAction *actDelete = menu.addAction(
            tr("Delete unpaid CJ order (%1) & unlink").arg(row.sourceOrderId));
        if (menu.exec(ui->tableViewOrders->viewport()->mapToGlobal(pos)) == actDelete) {
            const QString amzOid = !row.parentOrderSn.isEmpty() ? row.parentOrderSn : row.targetOrderId;
            m_deleteOrderTask = _onDeleteUnpaidCjOrder(amzOid, row.sourceOrderId);
        }
    });

    connect(ui->buttonClearCache, &QPushButton::clicked, this, [this]() {
        auto s = WorkingDirectoryManager::instance()->settings();
        s->remove(QStringLiteral("AmazonCache/timestamp"));
        s->remove(QStringLiteral("AmazonCache/fullSourceInventory"));
        s->remove(QStringLiteral("AmazonCache/inventory"));
        s->remove(QStringLiteral("AmazonCache/sales"));
        MarketplaceInventoryCache::clear(WorkingDirectoryManager::instance()->workingDir());
        _refreshLoadCacheButton();
        QMessageBox::information(this, tr("Cache Cleared"), tr("Amazon data cache has been successfully cleared."));
    });

    connect(ui->buttonViewRedOnly, &QPushButton::toggled,
            this, &PaneMarketplaces::_applyRedOnlyFilter);

    ui->buttonSuggestProducts->setEnabled(false);
    _refreshLoadCacheButton();
    _refreshLatestSuggestionsButton();
    connect(ui->buttonSuggestProducts, &QPushButton::clicked,
            this, &PaneMarketplaces::_onSuggestProducts);
    connect(ui->buttonViewLatestSuggestions, &QPushButton::clicked,
            this, &PaneMarketplaces::_onViewLatestSuggestions);

    // Right-click a product row: invalidate the Amazon cache for that SKU only,
    // so the next Load re-fetches it while the rest stays cached.
    ui->tableViewProducts->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(ui->tableViewProducts, &QTableView::customContextMenuRequested, this,
            [this](const QPoint &pos) {
        if (!m_model) return;
        const QModelIndex idx = ui->tableViewProducts->indexAt(pos);
        if (!idx.isValid()) return;
        const QString sku = m_model->index(idx.row(), TableMarketplaceProducts::ColSku)
                                .data().toString();
        if (sku.isEmpty()) return;
        QMenu menu(this);
        QAction *invalidate = menu.addAction(tr("Invalidate Amazon cache for \"%1\"").arg(sku));
        if (menu.exec(ui->tableViewProducts->viewport()->mapToGlobal(pos)) == invalidate)
            _invalidateAmazonCacheForSku(sku);
    });
}

void PaneMarketplaces::_invalidateAmazonCacheForSku(const QString &sku)
{
    auto s = WorkingDirectoryManager::instance()->settings();

    QJsonArray inv = QJsonDocument::fromJson(
        s->value(QStringLiteral("AmazonCache/inventory")).toString().toUtf8()).array();
    QJsonArray newInv;
    for (const QJsonValue &v : inv)
        if (v.toObject().value(QStringLiteral("sku")).toString()
                .compare(sku, Qt::CaseInsensitive) != 0)
            newInv.append(v);
    s->setValue(QStringLiteral("AmazonCache/inventory"),
                QString::fromUtf8(QJsonDocument(newInv).toJson(QJsonDocument::Compact)));

    QJsonObject sales = QJsonDocument::fromJson(
        s->value(QStringLiteral("AmazonCache/sales")).toString().toUtf8()).object();
    const QStringList keys = sales.keys();
    for (const QString &key : keys)
        if (key.compare(sku, Qt::CaseInsensitive) == 0)
            sales.remove(key);
    s->setValue(QStringLiteral("AmazonCache/sales"),
                QString::fromUtf8(QJsonDocument(sales).toJson(QJsonDocument::Compact)));

    // Keep the offline Load-cache snapshot consistent with the invalidated SKU.
    const QDir workDir = WorkingDirectoryManager::instance()->workingDir();
    MarketplaceInventorySnapshot snap;
    if (MarketplaceInventoryCache::load(workDir, &snap)) {
        snap.sourceInventory.removeIf([&sku](const StockRecord &rec) {
            return rec.sku.compare(sku, Qt::CaseInsensitive) == 0;
        });
        const QStringList salesKeys = snap.sourceSales90dBySku.keys();
        for (const QString &k : salesKeys) {
            if (k.compare(sku, Qt::CaseInsensitive) == 0)
                snap.sourceSales90dBySku.remove(k);
        }
        MarketplaceInventoryCache::save(workDir, snap);
    }

    QMessageBox::information(this, tr("Cache invalidated"),
        tr("Amazon cache invalidated for \"%1\".\nClick Load to re-fetch it (other SKUs stay cached).")
            .arg(sku));
}

PaneMarketplaces::~PaneMarketplaces()
{
    qDeleteAll(m_marketplaces);
    qDeleteAll(m_sources);
    delete ui;
}

void PaneMarketplaces::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    _refreshLoadCacheButton();
    _refreshLatestSuggestionsButton();
    if (m_progressDlg)
        m_progressDlg->show();
}

void PaneMarketplaces::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    if (m_progressDlg)
        m_progressDlg->hide();
}

// Rebuild the configured platforms from the working directory settings via
// the registered factories (Recorder pattern) — picks up new stores/sources
// added in Settings without restarting the app.
void PaneMarketplaces::_rebuildPlatforms()
{
    qDeleteAll(m_marketplaces);
    m_marketplaces.clear();
    qDeleteAll(m_sources);
    m_sources.clear();

    auto s = WorkingDirectoryManager::instance()->settings();
    m_marketplaces = AbstractTargetMarketplaceFactory::buildAllInstances(s.data());
    m_sources      = AbstractInventorySourceFactory::buildAllInstances(s.data());

    QStringList mktNames, srcNames;
    for (const auto *m : m_marketplaces) mktNames << m->displayName();
    for (const auto *src : m_sources)    srcNames << src->displayName();
    qDebug() << "PaneMarketplaces::_rebuildPlatforms: marketplaces =" << mktNames
             << "sources =" << srcNames;
}

AbstractInventorySource *PaneMarketplaces::_source() const
{
    return AbstractInventorySourceFactory::findById(m_sources, AmazonFbaInventorySource::ID);
}

AbstractTargetMarketplace *PaneMarketplaces::_marketplaceById(const QString &id) const
{
    for (auto *m : m_marketplaces)
        if (m->id() == id)
            return m;
    return nullptr;
}

void PaneMarketplaces::_initOrderMarketplacesList()
{
    m_orderMarketplacesModel = new QStandardItemModel(this);
    const auto &all = AbstractOrderFulfillmentMarketplace::ALL_MARKETPLACES();
    for (auto *mkt : all) {
        auto *item = new QStandardItem(mkt->displayName());
        item->setData(mkt->id(), Qt::UserRole);
        item->setEditable(false);
        m_orderMarketplacesModel->appendRow(item);
    }
    ui->listViewOrderMarketplaces->setModel(m_orderMarketplacesModel);
    if (ui->listViewOrderMarketplaces->selectionModel()) {
        connect(ui->listViewOrderMarketplaces->selectionModel(),
                &QItemSelectionModel::currentRowChanged,
                this, [this](const QModelIndex &, const QModelIndex &) {
                    _onSelectedOrderMarketplaceChanged();
                });
    }
    if (m_orderMarketplacesModel->rowCount() > 0) {
        ui->listViewOrderMarketplaces->setCurrentIndex(m_orderMarketplacesModel->index(0, 0));
    }
    _onSelectedOrderMarketplaceChanged();
}

void PaneMarketplaces::_refreshOrderMarketplaceLabels()
{
    if (!m_orderMarketplacesModel)
        return;
    for (int r = 0; r < m_orderMarketplacesModel->rowCount(); ++r) {
        QStandardItem *item = m_orderMarketplacesModel->item(r);
        if (!item)
            continue;
        const QString id = item->data(Qt::UserRole).toString();
        auto *mkt = AbstractOrderFulfillmentMarketplace::findById(id);
        if (!mkt)
            continue;

        if (m_loadedOrderMarketplaces.contains(id)) {
            const int count = AbstractOrderFulfillmentMarketplace::countActionableOrders(
                m_ordersByMarketplaceId.value(id));
            item->setText(QStringLiteral("%1 (%2)").arg(mkt->displayName()).arg(count));
            QFont f = item->font();
            f.setBold(count > 0);
            item->setFont(f);
        } else {
            item->setText(mkt->displayName());
            QFont f = item->font();
            f.setBold(false);
            item->setFont(f);
        }
    }
}

AbstractOrderFulfillmentMarketplace *PaneMarketplaces::_selectedOrderMarketplace() const
{
    if (!m_orderMarketplacesModel)
        return nullptr;
    QModelIndex idx = ui->listViewOrderMarketplaces->currentIndex();
    if (!idx.isValid() && m_orderMarketplacesModel->rowCount() > 0)
        idx = m_orderMarketplacesModel->index(0, 0);
    if (!idx.isValid())
        return nullptr;
    const QString id = idx.data(Qt::UserRole).toString();
    return AbstractOrderFulfillmentMarketplace::findById(id);
}

void PaneMarketplaces::_onSelectedOrderMarketplaceChanged()
{
    auto *mkt = _selectedOrderMarketplace();
    if (!mkt) {
        ui->buttonSyncOrders->setEnabled(false);
        ui->buttonShipByAmz->setEnabled(false);
        m_ordersModel->setOrders({});
        return;
    }

    ui->buttonSyncOrders->setEnabled(true);
    ui->buttonSyncOrders->setText(mkt->syncButtonText());
    ui->buttonSyncOrders->setToolTip(mkt->syncButtonToolTip());

    ui->buttonShipByAmz->setEnabled(true);
    ui->buttonShipByAmz->setText(mkt->shipButtonText());
    ui->buttonShipByAmz->setToolTip(mkt->shipButtonToolTip());

    m_ordersModel->setOrders(m_ordersByMarketplaceId.value(mkt->id()));
    ui->tableViewOrders->resizeColumnsToContents();
}

void PaneMarketplaces::_applyRedOnlyFilter()
{
    if (!m_model)
        return;
    const bool redOnly = ui->buttonViewRedOnly->isChecked();
    const int rows = m_model->rowCount();
    for (int r = 0; r < rows; ++r) {
        ui->tableViewProducts->setRowHidden(r, redOnly && !m_model->hasRedInRow(r));
    }
    const int cols = m_model->columnCount();
    for (int c = 0; c < TableMarketplaceProducts::k_fixedCols && c < cols; ++c) {
        ui->tableViewProducts->setColumnHidden(c, false);
    }
    const int stores = m_model->storeCount();
    for (int si = 0; si < stores; ++si) {
        const bool hideStore = redOnly && !m_model->hasRedInStore(si);
        const int baseCol = TableMarketplaceProducts::k_fixedCols + si * 3;
        for (int sub = 0; sub < 3; ++sub) {
            if (baseCol + sub < cols)
                ui->tableViewProducts->setColumnHidden(baseCol + sub, hideStore);
        }
    }
}

void PaneMarketplaces::_applyLocalProductNames()
{
    if (!m_model)
        return;
    const QDir workDir = WorkingDirectoryManager::instance()->workingDir();
    if (workDir.path().isEmpty())
        return;

    static const QList<QPair<QString, QString>> kMarketplaces = {
        {QStringLiteral("A1F83G8C2ARO7P"), QStringLiteral("GB")},
        {QStringLiteral("ATVPDKIKX0DER"),  QStringLiteral("US")},
        {QStringLiteral("A2EUQ1WTGCTBG2"), QStringLiteral("CA")},
        {QStringLiteral("A39IBJ37TRP1C6"), QStringLiteral("AU")},
        {QStringLiteral("A13V1IB3VIYZZH"), QStringLiteral("FR")},
        {QStringLiteral("AMEN7PMS3EDWL"),  QStringLiteral("BE")},
        {QStringLiteral("A1PA6795UKMFR9"), QStringLiteral("DE")},
        {QStringLiteral("APJ6JRA9NG5V4"),  QStringLiteral("IT")},
        {QStringLiteral("A1RKKUPIHCS9HS"), QStringLiteral("ES")},
        {QStringLiteral("A1805IZSGTT6HS"), QStringLiteral("NL")},
        {QStringLiteral("A2NODRKZP88ZB9"), QStringLiteral("SE")},
        {QStringLiteral("A1C3SOZRARQ6R3"), QStringLiteral("PL")},
        {QStringLiteral("A2VIGQ35RCS4UG"), QStringLiteral("AE")},
        {QStringLiteral("A17E79C6D8DWNP"), QStringLiteral("SA")},
    };

    // 1. Read local store catalog files (stores/{marketplaceId}.json)
    for (const auto &[mpId, country] : kMarketplaces) {
        QFile f(workDir.filePath(QStringLiteral("stores/%1.json").arg(mpId)));
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QJsonArray arr = QJsonDocument::fromJson(f.readAll()).array();
        QHash<QString, QString> bySku;
        QHash<QString, QString> byAsin;
        for (const QJsonValue &v : arr) {
            const QJsonObject o = v.toObject();
            const QString title = o.value(QStringLiteral("title")).toString().trimmed();
            if (title.isEmpty())
                continue;
            const QString sku  = o.value(QStringLiteral("sku")).toString().trimmed();
            const QString asin = o.value(QStringLiteral("asin")).toString().trimmed();
            if (!sku.isEmpty())
                bySku.insert(sku, title);
            if (!asin.isEmpty())
                byAsin.insert(asin, title);
        }
        m_model->applyProductNames(bySku, country);
        m_model->applyProductNamesByAsin(byAsin, country);
    }

    // 2. Read cached per-marketplace SP-API listings from AmazonDataCache for the table SKUs
    auto s = WorkingDirectoryManager::instance()->settings();
    const QString sellerId   = s->value(QStringLiteral("AmazonApi/eu/sellerId")).toString();
    const QString naSellerId = s->value(QStringLiteral("AmazonApi/na/sellerId")).toString();
    AmazonDataCache dataCache(workDir, sellerId + QLatin1Char('|') + naSellerId);

    const QStringList tableSkus = m_model->skus();
    for (const auto &[mpId, country] : kMarketplaces) {
        QHash<QString, QString> summaryNames;
        for (const QString &sku : tableSkus) {
            const QJsonObject rec = dataCache.read(
                QStringLiteral("listing"), AmazonDataCache::listingKey(mpId, sku));
            if (rec.isEmpty())
                continue;
            const QJsonObject body = rec.value(QStringLiteral("payload")).toObject()
                                        .value(QStringLiteral("body")).toObject();
            for (const QJsonValue &sv : body.value(QStringLiteral("summaries")).toArray()) {
                const QJsonObject sum = sv.toObject();
                if (sum.value(QStringLiteral("marketplaceId")).toString() == mpId) {
                    const QString itemName = sum.value(QStringLiteral("itemName")).toString().trimmed();
                    if (!itemName.isEmpty())
                        summaryNames.insert(sku, itemName);
                }
            }
            const QJsonArray itemNames = body.value(QStringLiteral("attributes")).toObject()
                                            .value(QStringLiteral("item_name")).toArray();
            for (const QJsonValue &iv : itemNames) {
                const QJsonObject io = iv.toObject();
                const QString val  = io.value(QStringLiteral("value")).toString().trimmed();
                const QString lang = io.value(QStringLiteral("language_tag")).toString().trimmed();
                if (!val.isEmpty())
                    m_model->applyProductNames({{sku, val}}, lang.isEmpty() ? country : lang);
            }
        }
        if (!summaryNames.isEmpty())
            m_model->applyProductNames(summaryNames, country);
    }
}

void PaneMarketplaces::_refreshLoadCacheButton()
{
    const QDir workDir = WorkingDirectoryManager::instance()->workingDir();
    const bool hasCache = MarketplaceInventoryCache::hasCache(workDir);
    ui->buttonLoadCache->setEnabled(hasCache);
    if (hasCache) {
        const QDateTime ts = MarketplaceInventoryCache::savedAtUtc(workDir);
        if (ts.isValid()) {
            ui->buttonLoadCache->setToolTip(
                tr("Load the last cached marketplace and source inventory without API calls\n"
                   "Last saved: %1")
                    .arg(ts.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm"))));
        } else {
            ui->buttonLoadCache->setToolTip(
                tr("Load the last cached marketplace and source inventory without API calls"));
        }
    } else {
        ui->buttonLoadCache->setToolTip(
            tr("No cached inventory yet — click Load first to populate the cache"));
    }
}

void PaneMarketplaces::_refreshLatestSuggestionsButton()
{
    const QDir workDir = WorkingDirectoryManager::instance()->workingDir();
    ui->buttonViewLatestSuggestions->setEnabled(
        ProductSuggestionEngine::hasSavedSnapshot(workDir));
}

void PaneMarketplaces::_onLoadCache()
{
    const QDir workDir = WorkingDirectoryManager::instance()->workingDir();
    MarketplaceInventorySnapshot snap;
    QString error;
    if (!MarketplaceInventoryCache::load(workDir, &snap, &error)) {
        _refreshLoadCacheButton();
        QMessageBox::warning(
            this, tr("Load cache"),
            tr("Could not load cached inventory:\n%1").arg(error));
        return;
    }

    QList<TableMarketplaceProducts::MarketplaceStore> stores;
    QMap<QString, QString> skuByLower;
    stores.reserve(snap.stores.size());
    for (const CachedStoreSnapshot &st : snap.stores) {
        stores.append({st.storeId, st.storeLabel});
        for (auto it = st.qtyBySku.constBegin(); it != st.qtyBySku.constEnd(); ++it) {
            const QString lower = it.key().toLower();
            if (!skuByLower.contains(lower))
                skuByLower.insert(lower, it.key());
        }
    }

    const QStringList allSkus = skuByLower.values();
    delete m_model;
    m_model = new TableMarketplaceProducts(allSkus, stores, this);
    m_model->setSyncParams(ui->spinBoxPercentageToTargetMkt->value(),
                           ui->spinBoxMaxTarget->value(),
                           ui->spinBoxMinDays->value());
    connect(m_model, &QAbstractItemModel::dataChanged,
            this, &PaneMarketplaces::_applyRedOnlyFilter);
    connect(m_model, &QAbstractItemModel::modelReset,
            this, &PaneMarketplaces::_applyRedOnlyFilter);
    ui->tableViewProducts->setModel(m_model);

    for (const CachedStoreSnapshot &st : snap.stores) {
        m_model->applyStoreInventory(st.storeId, st.qtyBySku);
        if (!st.sales90dBySku.isEmpty())
            m_model->applyStoreSales(st.storeId, st.sales90dBySku);
        if (!st.productNamesBySku.isEmpty())
            m_model->applyProductNames(st.productNamesBySku, st.countryCode);
    }

    m_model->applyInventory(snap.sourceInventory);
    for (auto it = snap.sourceSales90dBySku.constBegin();
         it != snap.sourceSales90dBySku.constEnd(); ++it) {
        if (it.value() >= 0)
            m_model->applySales(it.key(), it.value());
    }

    _applyLocalProductNames();
    _applyRedOnlyFilter();

    m_sourceInventory = snap.sourceInventory;
    m_targetPlatformInventories = MarketplaceInventoryCache::buildTargetPlatforms(snap.stores);
    ui->buttonSuggestProducts->setEnabled(!m_sourceInventory.isEmpty());
}

void PaneMarketplaces::_onSuggestProducts()
{
    if (m_sourceInventory.isEmpty()) {
        QMessageBox::information(
            this, tr("Inventory not retrieved"),
            tr("Please click Load first to retrieve inventory."));
        return;
    }

    DialogSuggestProducts dlg(WorkingDirectoryManager::instance()->workingDir(),
                              m_sourceInventory,
                              m_targetPlatformInventories,
                              this);
    connect(&dlg, &DialogSuggestProducts::resultsSaved,
            this, &PaneMarketplaces::_refreshLatestSuggestionsButton);
    dlg.exec();
}

void PaneMarketplaces::_onViewLatestSuggestions()
{
    const QDir workDir = WorkingDirectoryManager::instance()->workingDir();
    SavedSuggestionSnapshot snap;
    QString error;
    if (!ProductSuggestionEngine::loadSnapshot(workDir, &snap, &error)) {
        _refreshLatestSuggestionsButton();
        QMessageBox::warning(
            this, tr("View latest results"),
            tr("Could not load saved suggestion results:\n%1").arg(error));
        return;
    }

    DialogSuggestProducts dlg(workDir, snap, this);
    dlg.exec();
}

QCoro::Task<void> PaneMarketplaces::_onLoad()
{
    _rebuildPlatforms();
    m_sourceInventory.clear();
    m_targetPlatformInventories.clear();
    ui->buttonSuggestProducts->setEnabled(false);

    QList<TableMarketplaceProducts::MarketplaceStore> stores;
    for (const auto *mkt : m_marketplaces) {
        TableMarketplaceProducts::MarketplaceStore ms;
        ms.id    = mkt->id();
        ms.label = mkt->displayName();
        stores.append(ms);
    }

    // --- Progress dialog ---
    auto *dlg = new QDialog(this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->setWindowTitle(tr("Loading marketplace data…"));
    dlg->resize(560, 400);

    auto *vLayout = new QVBoxLayout(dlg);

    auto *statusLabel = new QLabel(tr("Starting…"), dlg);
    QFont boldFont = statusLabel->font();
    boldFont.setBold(true);
    statusLabel->setFont(boldFont);
    vLayout->addWidget(statusLabel);

    auto *progressBar = new QProgressBar(dlg);
    progressBar->setRange(0, 0); // indeterminate spinner
    vLayout->addWidget(progressBar);

    auto *logEdit = new QTextEdit(dlg);
    logEdit->setReadOnly(true);
    logEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    vLayout->addWidget(logEdit);

    auto *hLayout  = new QHBoxLayout();
    auto *copyBtn  = new QPushButton(tr("Copy log"), dlg);
    hLayout->addWidget(copyBtn);
    hLayout->addStretch();
    auto *closeBtns = new QDialogButtonBox(QDialogButtonBox::Close, dlg);
    QPushButton *closeBtn = closeBtns->button(QDialogButtonBox::Close);
    if (closeBtn) closeBtn->setEnabled(false);
    hLayout->addWidget(closeBtns);
    vLayout->addLayout(hLayout);

    QPointer<QLabel>       statusPtr(statusLabel);
    QPointer<QProgressBar> barPtr(progressBar);
    QPointer<QTextEdit>    logPtr(logEdit);
    QPointer<QPushButton>  closeBtnPtr(closeBtn);

    auto appendLog = [logPtr](const QString &msg) {
        if (!logPtr) return;
        const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
        logPtr->append(QStringLiteral("[%1] %2").arg(ts, msg));
    };
    auto setStatus = [statusPtr](const QString &msg) {
        if (statusPtr) statusPtr->setText(msg);
    };

    connect(copyBtn, &QPushButton::clicked, dlg, [logPtr]() {
        if (logPtr) QGuiApplication::clipboard()->setText(logPtr->toPlainText());
    });
    connect(closeBtns, &QDialogButtonBox::rejected, dlg, &QDialog::close);

    QPointer<QDialog> dlgPtr(dlg);
    m_progressDlg = dlg;
    dlg->show();
    setEnabled(false);

    // Configuration summary — which platforms are active for this run.
    {
        QStringList mktNames;
        for (const auto *m : m_marketplaces) mktNames << m->displayName();
        appendLog(tr("→ %1 target marketplace(s): %2")
                  .arg(m_marketplaces.size())
                  .arg(mktNames.isEmpty() ? tr("none — add stores in Settings")
                                          : mktNames.join(QStringLiteral(", "))));
        appendLog(tr("→ Fulfillment source: %1")
                  .arg(_source() ? _source()->displayName()
                                 : tr("none configured — check API credentials in Settings")));
    }

    // --- Discover SKUs from the target marketplaces (rows = union of store
    //     SKUs; a SKU existing only at the fulfillment source is not shown) ---
    QHash<QString, QHash<QString,int>> storeQtyByStoreId; // marketplace id → (sku → qty)
    QMap<QString, QString> skuByLower;                     // lower → original casing (sorted)
    QHash<QString, int> platformIdxById;
    for (auto *mkt : m_marketplaces) {
        if (!dlgPtr) { setEnabled(true); co_return; }
        setStatus(tr("Listing SKUs of %1…").arg(mkt->displayName()));
        appendLog(tr("→ %1: listing store SKUs").arg(mkt->displayName()));

        QHash<QString, int> qtyBySku;
        co_await mkt->fetchInventory({}, &qtyBySku); // empty filter = all SKUs
        if (!dlgPtr) { setEnabled(true); co_return; }

        if (!mkt->lastError().isEmpty()) {
            appendLog(tr("  ✗ Failed to list SKUs: %1").arg(mkt->lastError()));
            continue;
        }
        appendLog(tr("  ✓ %1 SKU(s) in store").arg(qtyBySku.size()));
        storeQtyByStoreId.insert(mkt->id(), qtyBySku);

        TargetPlatformInventory::StoreListing sl;
        sl.storeId     = mkt->id();
        sl.storeLabel  = mkt->displayName();
        sl.countryCode = mkt->countryCode();
        for (auto it = qtyBySku.begin(); it != qtyBySku.end(); ++it) {
            const QString lower = it.key().toLower();
            sl.skusLower.insert(lower);
            if (!skuByLower.contains(lower))
                skuByLower.insert(lower, it.key());
        }

        const QString platId = mkt->platformId();
        if (!platformIdxById.contains(platId)) {
            platformIdxById.insert(platId, m_targetPlatformInventories.size());
            TargetPlatformInventory plat;
            plat.platformId          = platId;
            plat.platformDisplayName = mkt->platformDisplayName();
            m_targetPlatformInventories.append(std::move(plat));
        }
        m_targetPlatformInventories[platformIdxById.value(platId)].stores.append(std::move(sl));
    }

    const QStringList allSkus = skuByLower.values();
    QSet<QString> allSkusLower;
    for (const QString &sku : allSkus)
        allSkusLower.insert(sku.toLower());
    appendLog(tr("→ %1 unique SKU(s) across all target marketplaces").arg(allSkus.size()));

    delete m_model;
    m_model = new TableMarketplaceProducts(allSkus, stores, this);
    m_model->setSyncParams(ui->spinBoxPercentageToTargetMkt->value(),
                           ui->spinBoxMaxTarget->value(),
                           ui->spinBoxMinDays->value());
    connect(m_model, &QAbstractItemModel::dataChanged,
            this, &PaneMarketplaces::_applyRedOnlyFilter);
    connect(m_model, &QAbstractItemModel::modelReset,
            this, &PaneMarketplaces::_applyRedOnlyFilter);
    ui->tableViewProducts->setModel(m_model);

    for (auto it = storeQtyByStoreId.begin(); it != storeQtyByStoreId.end(); ++it)
        m_model->applyStoreInventory(it.key(), it.value());
    for (const auto *mkt : m_marketplaces)
        m_model->applyProductNames(mkt->lastProductNames(), mkt->countryCode());
    _applyLocalProductNames();
    _applyRedOnlyFilter();

    if (allSkus.isEmpty() && !_source()) {
        appendLog(tr("→ No SKU found in any target marketplace and no fulfillment source configured."));
        if (barPtr) { barPtr->setRange(0, 1); barPtr->setValue(1); }
        setStatus(tr("Done."));
        if (closeBtnPtr) closeBtnPtr->setEnabled(true);
        setEnabled(true);
        co_return;
    }

    // --- Fulfillment source data: retains FULL source inventory (so "Suggest
    //     product to list" sees unlisted SKUs too), while keeping the sync
    //     table & 90d per-SKU sales queries scoped to target-store SKUs. ---
    QList<StockRecord> records;
    QHash<QString, int> cachedSales;
    const bool hasCache = loadAmazonCache(&records, &cachedSales);
    bool isFullSourceInventory = hasCache;

    // Which table SKUs have no cached inventory data?
    QSet<QString> cachedInvLower;
    for (const auto &s : records)
        cachedInvLower.insert(s.sku.toLower());
    QStringList missingInv;
    for (const QString &sku : allSkus)
        if (!cachedInvLower.contains(sku.toLower()))
            missingInv.append(sku);

    if (hasCache) {
        appendLog(tr("→ Loading %1 data from cache (valid for 24h)")
                  .arg(_source() ? _source()->displayName() : QStringLiteral("Amazon")));
        m_model->applyInventory(records);
        appendLog(tr("  ✓ %1 SKU(s) found in cache").arg(records.size()));
        for (auto it = cachedSales.begin(); it != cachedSales.end(); ++it) {
            if (it.value() < 0)
                continue; // failed last time — will be re-fetched below
            m_model->applySales(it.key(), it.value());
        }
        if (!missingInv.isEmpty())
            appendLog(tr("  ⚠ %1 SKU(s) missing from cache — fetching from the source: %2")
                      .arg(missingInv.size()).arg(missingInv.join(QStringLiteral(", "))));
    }

    if (!_source()) {
        appendLog(tr("→ No fulfillment source configured — skipping source inventory/sales."));
    } else if (hasCache && !missingInv.isEmpty()) {
        // Partial refresh: fetch only the missing SKUs via the source's live
        // API — fresher than the bulk report and not subject to the
        // report-generation quota (repeated Amazon reports return FATAL).
        setStatus(tr("Fetching %1 missing SKU(s) from %2…")
                  .arg(missingInv.size()).arg(_source()->displayName()));
        appendLog(tr("→ %1 live API: fetching %2 missing SKU(s)")
                  .arg(_source()->displayName()).arg(missingInv.size()));

        QList<StockRecord> liveMissing;
        _source()->clearLastError();
        co_await _source()->fetchInventory(missingInv, &liveMissing, appendLog);
        if (!dlgPtr) { setEnabled(true); co_return; }

        if (!_source()->lastError().isEmpty())
            appendLog(tr("  ✗ %1").arg(_source()->lastError()));
        appendLog(tr("  ✓ %1 SKU(s) retrieved").arg(liveMissing.size()));
        for (const auto &s : liveMissing) {
            appendLog(QStringLiteral("    %1 → %2 | avail %3")
                          .arg(s.sku, s.asin).arg(s.available));
            records.append(s);
        }
        m_model->applyInventory(liveMissing);
    } else if (!hasCache) {
        // Cold start: bulk fetch with empty filterSkus so ALL fulfillment-source
        // SKUs are captured (including products not yet listed on target stores).
        while (true) {
            if (!dlgPtr) { setEnabled(true); co_return; }
            records.clear();
            isFullSourceInventory = false;
            setStatus(tr("Requesting %1 bulk inventory…").arg(_source()->displayName()));
            appendLog(tr("→ %1: requesting bulk inventory").arg(_source()->displayName()));
            appendLog(tr("  (may take 1–2 minutes)"));

            co_await _source()->fetchAllInventory({}, &records, appendLog);

            if (!dlgPtr) { setEnabled(true); co_return; }
            if (!records.isEmpty()) {
                isFullSourceInventory = true;
                // Re-verify zero/missing target-marketplace SKUs against the live
                // API so FC-transfer stock is never under-counted in Sync Qty.
                QHash<QString, int> idxBySkuLower;
                for (int i = 0; i < records.size(); ++i)
                    idxBySkuLower.insert(records.at(i).sku.toLower(), i);
                QStringList toCrossCheck;
                for (const QString &storeSku : allSkus) {
                    const auto it = idxBySkuLower.constFind(storeSku.toLower());
                    if (it == idxBySkuLower.constEnd() || records.at(it.value()).available == 0)
                        toCrossCheck.append(storeSku);
                }
                if (!toCrossCheck.isEmpty()) {
                    appendLog(tr("  Cross-checking %1 zero/missing target SKU(s) against live API…")
                                  .arg(toCrossCheck.size()));
                    QList<StockRecord> liveCheck;
                    _source()->clearLastError();
                    co_await _source()->fetchInventory(toCrossCheck, &liveCheck, appendLog);
                    if (!dlgPtr) { setEnabled(true); co_return; }
                    for (const StockRecord &ls : liveCheck) {
                        const auto it = idxBySkuLower.constFind(ls.sku.toLower());
                        if (it == idxBySkuLower.constEnd()) {
                            if (ls.available > 0 || ls.inbound > 0) {
                                idxBySkuLower.insert(ls.sku.toLower(), records.size());
                                records.append(ls);
                            }
                        } else if (ls.available != records.at(it.value()).available) {
                            records[it.value()].available = ls.available;
                            records[it.value()].inbound   = qMax(records[it.value()].inbound, ls.inbound);
                            if (records[it.value()].productName.isEmpty() && !ls.productName.isEmpty())
                                records[it.value()].productName = ls.productName;
                        }
                    }
                    _source()->clearLastError();
                }
                break; // success
            }

            const QString err = _source()->lastError();
            appendLog(err.isEmpty()
                      ? tr("  ✗ No inventory data returned")
                      : tr("  ✗ %1").arg(err));

            // Bulk fetch failed (often the report generation quota) — fall back
            // to the live API for the known target-marketplace SKUs.
            if (!allSkus.isEmpty()) {
                appendLog(tr("→ Bulk fetch failed — falling back to the live API"));
                _source()->clearLastError();
                co_await _source()->fetchInventory(allSkus, &records, appendLog);
                if (!dlgPtr) { setEnabled(true); co_return; }
                if (!records.isEmpty())
                    break;
            }

            const int answer = QMessageBox::question(
                this,
                tr("Retry?"),
                tr("Failed to retrieve %1 inventory (bulk and live API).\n\n%2\n\nRetry?")
                    .arg(_source()->displayName(),
                         _source()->lastError().isEmpty() ? err : _source()->lastError()),
                QMessageBox::Yes | QMessageBox::No);
            if (answer != QMessageBox::Yes)
                break;

            appendLog(tr("─── Retrying… ───"));
        }

        if (!dlgPtr) { setEnabled(true); co_return; }
        m_model->applyInventory(records);
        if (!records.isEmpty()) {
            appendLog(tr("  ✓ %1 source SKU(s) retrieved").arg(records.size()));
            for (const auto &s : records) {
                if (allSkusLower.contains(s.sku.toLower())) {
                    appendLog(QStringLiteral("    %1 → %2 | avail %3")
                                  .arg(s.sku, s.asin).arg(s.available));
                }
            }
        }
    }

    m_sourceInventory = records;
    ui->buttonSuggestProducts->setEnabled(!m_sourceInventory.isEmpty());

    // --- Source sales (Amazon: one call per SKU × EU marketplace) — scoped to
    //     target-marketplace SKUs displayed in m_model, and only those without
    //     a valid cached value. ---
    QHash<QString, int> finalSourceSales = cachedSales;
    if (_source() && !records.isEmpty()) {
        QHash<QString, int> cachedSalesLower;
        for (auto it = cachedSales.begin(); it != cachedSales.end(); ++it)
            cachedSalesLower.insert(it.key().toLower(), it.value());

        QStringList salesToFetch;
        for (const auto &s : records) {
            if (!allSkusLower.contains(s.sku.toLower()))
                continue;
            if (cachedSalesLower.value(s.sku.toLower(), -1) < 0)
                salesToFetch.append(s.sku);
        }

        for (int i = 0; i < salesToFetch.size(); ++i) {
            if (!dlgPtr) { setEnabled(true); co_return; }
            const QString sku = salesToFetch[i];
            setStatus(tr("Fetching sales 90d (%1/%2): %3").arg(i + 1).arg(salesToFetch.size()).arg(sku));
            appendLog(tr("→ Sales 90d: %1").arg(sku));

            int units = -1;
            co_await _source()->fetchSalesUnits(sku, 90, &units);
            if (!dlgPtr) { setEnabled(true); co_return; }
            m_model->applySales(sku, units);
            finalSourceSales.insert(sku, units); // -1 on failure → re-fetched next Load

            if (units < 0)
                appendLog(tr("  ✗ Failed to retrieve sales data"));
            else
                appendLog(tr("  ✓ %1 units sold in 90 days").arg(units));
        }

        if (!hasCache || !missingInv.isEmpty() || !salesToFetch.isEmpty())
            saveAmazonCache(records, finalSourceSales, isFullSourceInventory);
    } else {
        appendLog(tr("→ Skipping source sales queries (no source inventory data)"));
    }

    // --- Marketplace sales 90d (inventory already applied at discovery) ---
    QHash<QString, QHash<QString, int>> storeSalesByStoreId;
    for (auto *mkt : m_marketplaces) {
        if (!dlgPtr) { setEnabled(true); co_return; }
        setStatus(tr("Fetching %1 sales…").arg(mkt->displayName()));
        appendLog(tr("→ %1: fetching sales").arg(mkt->displayName()));

        QHash<QString, int> salesBySku;
        co_await mkt->fetchSales(allSkus, 90, &salesBySku);
        if (!dlgPtr) { setEnabled(true); co_return; }

        if (!mkt->lastError().isEmpty()) {
            appendLog(tr("  ✗ Failed to retrieve sales: %1").arg(mkt->lastError()));
        } else {
            appendLog(tr("  ✓ Sales retrieved successfully."));
            storeSalesByStoreId.insert(mkt->id(), salesBySku);
            m_model->applyStoreSales(mkt->id(), salesBySku);
            m_model->applyProductNames(mkt->lastProductNames(), mkt->countryCode());
        }
    }

    _applyLocalProductNames();
    _applyRedOnlyFilter();

    // Persist full snapshot (source + target marketplaces) so "Load cache"
    // restores everything instantaneously on restart without API calls.
    if (!records.isEmpty() || !storeQtyByStoreId.isEmpty()) {
        MarketplaceInventorySnapshot cacheSnap;
        cacheSnap.savedAtUtc          = QDateTime::currentDateTimeUtc();
        cacheSnap.sourceInventory     = records;
        cacheSnap.sourceSales90dBySku = finalSourceSales;
        for (const auto *mkt : m_marketplaces) {
            if (!storeQtyByStoreId.contains(mkt->id()))
                continue;
            CachedStoreSnapshot cs;
            cs.storeId             = mkt->id();
            cs.storeLabel          = mkt->displayName();
            cs.countryCode         = mkt->countryCode();
            cs.platformId          = mkt->platformId();
            cs.platformDisplayName = mkt->platformDisplayName();
            cs.qtyBySku            = storeQtyByStoreId.value(mkt->id());
            cs.sales90dBySku       = storeSalesByStoreId.value(mkt->id());
            cs.productNamesBySku   = mkt->lastProductNames();
            cacheSnap.stores.append(std::move(cs));
        }
        QString cacheErr;
        if (MarketplaceInventoryCache::save(WorkingDirectoryManager::instance()->workingDir(),
                                            cacheSnap, &cacheErr)) {
            appendLog(tr("→ Saved inventory cache for fast reload on restart."));
        } else if (!cacheErr.isEmpty()) {
            appendLog(tr("  ⚠ Could not save inventory cache: %1").arg(cacheErr));
        }
        _refreshLoadCacheButton();
    }

    // --- Done ---
    if (barPtr) { barPtr->setRange(0, 1); barPtr->setValue(1); }
    setStatus(tr("Done."));
    appendLog(tr("─── Load complete ───"));
    if (closeBtnPtr) closeBtnPtr->setEnabled(true);

    setEnabled(true);
}

QCoro::Task<void> PaneMarketplaces::_onSyncInventory()
{
    if (!m_model) {
        QMessageBox::information(this, tr("No data"),
            tr("Please load marketplace data first (click Load)."));
        co_return;
    }
    if (m_marketplaces.isEmpty())
        _rebuildPlatforms();

    const int pct     = ui->spinBoxPercentageToTargetMkt->value();
    const int maxVal  = ui->spinBoxMaxTarget->value();
    const int minDays = ui->spinBoxMinDays->value();
    m_model->setSyncParams(pct, maxVal, minDays);

    // --- Progress dialog ---
    auto *dlg = new QDialog(this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->setWindowTitle(tr("Syncing inventory to target marketplaces…"));
    dlg->resize(560, 420);

    auto *vLayout = new QVBoxLayout(dlg);

    auto *statusLabel = new QLabel(tr("Computing targets…"), dlg);
    QFont boldFont = statusLabel->font();
    boldFont.setBold(true);
    statusLabel->setFont(boldFont);
    vLayout->addWidget(statusLabel);

    auto *progressBar = new QProgressBar(dlg);
    progressBar->setRange(0, 0);
    vLayout->addWidget(progressBar);

    auto *logEdit = new QTextEdit(dlg);
    logEdit->setReadOnly(true);
    logEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    vLayout->addWidget(logEdit);

    auto *hLayout  = new QHBoxLayout();
    auto *copyBtn  = new QPushButton(tr("Copy log"), dlg);
    hLayout->addWidget(copyBtn);
    hLayout->addStretch();
    auto *closeBtns = new QDialogButtonBox(QDialogButtonBox::Close, dlg);
    QPushButton *closeBtn = closeBtns->button(QDialogButtonBox::Close);
    if (closeBtn) closeBtn->setEnabled(false);
    hLayout->addWidget(closeBtns);
    vLayout->addLayout(hLayout);

    QPointer<QLabel>       statusPtr(statusLabel);
    QPointer<QProgressBar> barPtr(progressBar);
    QPointer<QTextEdit>    logPtr(logEdit);
    QPointer<QPushButton>  closeBtnPtr(closeBtn);

    auto appendLog = [logPtr](const QString &msg) {
        if (!logPtr) return;
        const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
        logPtr->append(QStringLiteral("[%1] %2").arg(ts, msg));
    };
    auto setStatus = [statusPtr](const QString &msg) {
        if (statusPtr) statusPtr->setText(msg);
    };

    connect(copyBtn, &QPushButton::clicked, dlg, [logPtr]() {
        if (logPtr) QGuiApplication::clipboard()->setText(logPtr->toPlainText());
    });
    connect(closeBtns, &QDialogButtonBox::rejected, dlg, &QDialog::close);

    QPointer<QDialog> dlgPtr(dlg);
    dlg->show();
    setEnabled(false);

    // --- Compute target qty per SKU from the fulfillment source data ---
    // The computation lives in TableMarketplaceProducts::targetQtyForSku so the
    // "Sync Qty" table columns always show exactly what would be uploaded.
    appendLog(tr("→ Computing target inventory"));
    appendLog(tr("  % of Amazon qty: %1% — Max: %2 — Min days: %3")
              .arg(pct)
              .arg(maxVal > 0 ? QString::number(maxVal) : tr("∞ (no limit)"))
              .arg(minDays > 0 ? QString::number(minDays) : tr("off")));

    QHash<QString, int> targetQtyBySku;
    const QStringList modelSkus = m_model->skus();
    for (const QString &sku : modelSkus) {
        const int amazonQty = m_model->amazonQtyForSku(sku);
        if (amazonQty < 0) {
            appendLog(tr("  ⚠ %1: Amazon qty not loaded, skipping").arg(sku));
            continue;
        }
        const int estDays = m_model->estDaysForSku(sku);
        const int target  = m_model->targetQtyForSku(sku);

        QString detail;
        if (minDays > 0 && estDays >= 0)
            detail = tr(" (est. %1 days, counting beyond %2)").arg(estDays).arg(minDays);
        appendLog(tr("  %1: Amazon %2%3 × %4% → %5%6")
                  .arg(sku).arg(amazonQty).arg(detail).arg(pct).arg(target)
                  .arg(maxVal > 0 && target == maxVal
                       ? QStringLiteral(" (capped at max %1)").arg(maxVal) : QString()));
        targetQtyBySku.insert(sku, target);
    }
    appendLog(tr("  → %1 SKU(s) with known Amazon qty").arg(targetQtyBySku.size()));

    if (targetQtyBySku.isEmpty()) {
        appendLog(tr("  Nothing to sync — load inventory first."));
        if (barPtr) { barPtr->setRange(0, 1); barPtr->setValue(1); }
        setStatus(tr("Nothing to sync."));
        if (closeBtnPtr) closeBtnPtr->setEnabled(true);
        setEnabled(true);
        co_return;
    }

    // --- Push to each configured target marketplace ---
    if (m_marketplaces.isEmpty())
        appendLog(tr("→ No target marketplace configured — add stores in Settings"));

    for (auto *mkt : m_marketplaces) {
        if (!dlgPtr) { setEnabled(true); co_return; }
        setStatus(tr("Syncing %1…").arg(mkt->displayName()));
        appendLog(tr("─── %1 ───").arg(mkt->displayName()));

        QHash<QString, int> storeTargets = targetQtyBySku;
        for (auto it = storeTargets.begin(); it != storeTargets.end(); ++it) {
            const int target = m_model->targetQtyForSku(it.key(), mkt->id());
            if (target != it.value())
                appendLog(tr("  %1: manual Sync Qty %2 (automatic %3)")
                          .arg(it.key()).arg(target).arg(it.value()));
            it.value() = target;
        }
        co_await mkt->updateInventory(storeTargets, appendLog);
        if (!dlgPtr) { setEnabled(true); co_return; }

        if (!mkt->lastError().isEmpty())
            appendLog(tr("  ✗ Store-level error: %1").arg(mkt->lastError()));
    }

    // --- Done ---
    if (barPtr) { barPtr->setRange(0, 1); barPtr->setValue(1); }
    setStatus(tr("Done."));
    appendLog(tr("─── Sync complete ───"));
    if (closeBtnPtr) closeBtnPtr->setEnabled(true);
    setEnabled(true);
}

QCoro::Task<void> PaneMarketplaces::_onLoadOrders()
{
    _rebuildPlatforms();

    setEnabled(false);

    // --- Progress dialog ---
    auto *dlg = new QDialog(this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->setWindowTitle(tr("Loading marketplace orders…"));
    dlg->resize(560, 400);

    auto *vLayout = new QVBoxLayout(dlg);

    auto *statusLabel = new QLabel(tr("Starting…"), dlg);
    QFont boldFont = statusLabel->font();
    boldFont.setBold(true);
    statusLabel->setFont(boldFont);
    vLayout->addWidget(statusLabel);

    auto *progressBar = new QProgressBar(dlg);
    progressBar->setRange(0, 0);
    vLayout->addWidget(progressBar);

    auto *logEdit = new QTextEdit(dlg);
    logEdit->setReadOnly(true);
    logEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    vLayout->addWidget(logEdit);

    auto *hLayout  = new QHBoxLayout();
    auto *copyBtn  = new QPushButton(tr("Copy log"), dlg);
    hLayout->addWidget(copyBtn);
    hLayout->addStretch();
    auto *closeBtns = new QDialogButtonBox(QDialogButtonBox::Close, dlg);
    QPushButton *closeBtn = closeBtns->button(QDialogButtonBox::Close);
    if (closeBtn) closeBtn->setEnabled(false);
    hLayout->addWidget(closeBtns);
    vLayout->addLayout(hLayout);

    QPointer<QLabel>       statusPtr(statusLabel);
    QPointer<QProgressBar> barPtr(progressBar);
    QPointer<QTextEdit>    logPtr(logEdit);
    QPointer<QPushButton>  closeBtnPtr(closeBtn);

    auto appendLog = [logPtr](const QString &msg) {
        if (!logPtr) return;
        const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
        logPtr->append(QStringLiteral("[%1] %2").arg(ts, msg));
    };
    auto setStatus = [statusPtr](const QString &msg) {
        if (statusPtr) statusPtr->setText(msg);
    };

    connect(copyBtn, &QPushButton::clicked, dlg, [logPtr]() {
        if (logPtr) QGuiApplication::clipboard()->setText(logPtr->toPlainText());
    });
    connect(closeBtns, &QDialogButtonBox::rejected, dlg, &QDialog::close);

    QPointer<QDialog> dlgPtr(dlg);
    dlg->show();

    auto settings = WorkingDirectoryManager::instance()->settings();
    const QDir workDir = WorkingDirectoryManager::instance()->workingDir();

    const auto &allOrderMarketplaces = AbstractOrderFulfillmentMarketplace::ALL_MARKETPLACES();
    for (auto *mkt : allOrderMarketplaces) {
        if (!dlgPtr) { setEnabled(true); co_return; }
        setStatus(tr("Loading %1 orders…").arg(mkt->displayName()));
        appendLog(tr("═══ %1 (%2) ═══").arg(mkt->displayName(), mkt->fulfillmentSourceName()));

        QList<TableMarketplaceOrders::OrderRow> rows;
        co_await mkt->loadOrders(settings.data(), workDir, &rows, appendLog);
        if (!dlgPtr) { setEnabled(true); co_return; }

        m_ordersByMarketplaceId.insert(mkt->id(), rows);
        m_loadedOrderMarketplaces.insert(mkt->id());
        _refreshOrderMarketplaceLabels();

        if (_selectedOrderMarketplace() == mkt) {
            m_ordersModel->setOrders(rows);
            ui->tableViewOrders->resizeColumnsToContents();
        }
    }

    _onSelectedOrderMarketplaceChanged();

    if (barPtr) { barPtr->setRange(0, 1); barPtr->setValue(1); }
    setStatus(tr("Done."));
    appendLog(tr("─── Order load complete ───"));
    if (closeBtnPtr) closeBtnPtr->setEnabled(true);

    setEnabled(true);
}

QCoro::Task<void> PaneMarketplaces::_onSyncOrders()
{
    auto *mkt = _selectedOrderMarketplace();
    if (!mkt) {
        QMessageBox::information(this, tr("No marketplace selected"),
            tr("Select a marketplace in the list on the left first."));
        co_return;
    }

    setEnabled(false);

    auto *dlg = new QDialog(this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->setWindowTitle(tr("Syncing %1 tracking numbers…").arg(mkt->displayName()));
    dlg->resize(560, 400);

    auto *vLayout = new QVBoxLayout(dlg);
    auto *statusLabel = new QLabel(tr("Starting…"), dlg);
    vLayout->addWidget(statusLabel);

    auto *progressBar = new QProgressBar(dlg);
    progressBar->setRange(0, 0);
    vLayout->addWidget(progressBar);

    auto *logEdit = new QTextEdit(dlg);
    logEdit->setReadOnly(true);
    logEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    vLayout->addWidget(logEdit);

    auto *hLayout  = new QHBoxLayout();
    auto *copyBtn  = new QPushButton(tr("Copy log"), dlg);
    hLayout->addWidget(copyBtn);
    hLayout->addStretch();
    auto *closeBtns = new QDialogButtonBox(QDialogButtonBox::Close, dlg);
    QPushButton *closeBtn = closeBtns->button(QDialogButtonBox::Close);
    if (closeBtn) closeBtn->setEnabled(false);
    hLayout->addWidget(closeBtns);
    vLayout->addLayout(hLayout);

    QPointer<QLabel>       statusPtr(statusLabel);
    QPointer<QProgressBar> barPtr(progressBar);
    QPointer<QTextEdit>    logPtr(logEdit);
    QPointer<QPushButton>  closeBtnPtr(closeBtn);

    auto appendLog = [logPtr](const QString &msg) {
        if (!logPtr) return;
        const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
        logPtr->append(QStringLiteral("[%1] %2").arg(ts, msg));
    };

    connect(copyBtn, &QPushButton::clicked, dlg, [logPtr]() {
        if (logPtr) QGuiApplication::clipboard()->setText(logPtr->toPlainText());
    });
    connect(closeBtns, &QDialogButtonBox::rejected, dlg, &QDialog::close);

    QPointer<QDialog> dlgPtr(dlg);
    dlg->show();

    auto settings = WorkingDirectoryManager::instance()->settings();
    const QDir workDir = WorkingDirectoryManager::instance()->workingDir();
    int successOrderCount = 0;
    int successItemCount = 0;

    if (statusPtr)
        statusPtr->setText(tr("Syncing %1 orders…").arg(mkt->displayName()));
    co_await mkt->syncOrders(settings.data(), workDir, m_ordersModel->orders(),
                             &successOrderCount, &successItemCount, appendLog);
    if (!dlgPtr) { setEnabled(true); co_return; }

    if (barPtr) { barPtr->setRange(0, 1); barPtr->setValue(1); }
    if (statusPtr) statusPtr->setText(tr("Done."));
    appendLog(tr("─── Sync complete. %1 item(s) across %2 order(s) successfully synced. ───")
              .arg(successItemCount)
              .arg(successOrderCount));
    if (closeBtnPtr) closeBtnPtr->setEnabled(true);

    setEnabled(true);
}

QCoro::Task<void> PaneMarketplaces::_onShipByAmazon()
{
    auto *mkt = _selectedOrderMarketplace();
    if (!mkt) {
        QMessageBox::information(this, tr("No marketplace selected"),
            tr("Select a marketplace in the list on the left first."));
        co_return;
    }

    QModelIndexList selected;
    if (ui->tableViewOrders->selectionModel())
        selected = ui->tableViewOrders->selectionModel()->selectedRows();
    if (selected.isEmpty()) {
        QMessageBox::information(this, tr("No selection"),
            tr("Select the order(s) to ship in the orders table first (Load orders, then click a row)."));
        co_return;
    }

    const auto orders = m_ordersModel->orders();
    QList<TableMarketplaceOrders::OrderRow> selectedRows;
    for (const QModelIndex &idx : selected) {
        if (idx.row() >= 0 && idx.row() < orders.size())
            selectedRows.append(orders.at(idx.row()));
    }
    if (selectedRows.isEmpty())
        co_return;

    auto settings = WorkingDirectoryManager::instance()->settings();
    const QDir workDir = WorkingDirectoryManager::instance()->workingDir();

    // --- Phase 1: build shipment candidates (addresses, inventory checks, freight) ---
    setEnabled(false);
    auto *prepDlg = new QDialog(this);
    prepDlg->setAttribute(Qt::WA_DeleteOnClose);
    prepDlg->setWindowTitle(tr("Preparing %1 shipment(s)…").arg(mkt->fulfillmentSourceName()));
    prepDlg->resize(520, 320);
    auto *prepLayout = new QVBoxLayout(prepDlg);
    auto *prepStatus = new QLabel(tr("Fetching addresses and preparing order payload(s)…"), prepDlg);
    prepLayout->addWidget(prepStatus);
    auto *prepBar = new QProgressBar(prepDlg);
    prepBar->setRange(0, 0);
    prepLayout->addWidget(prepBar);
    auto *prepLog = new QTextEdit(prepDlg);
    prepLog->setReadOnly(true);
    prepLog->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    prepLayout->addWidget(prepLog);

    QPointer<QDialog> prepDlgPtr(prepDlg);
    QPointer<QTextEdit> prepLogPtr(prepLog);
    auto appendPrepLog = [prepLogPtr](const QString &msg) {
        if (!prepLogPtr) return;
        const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
        prepLogPtr->append(QStringLiteral("[%1] %2").arg(ts, msg));
    };
    prepDlg->show();

    QList<OrderShipmentCandidate> candidates;
    QStringList prepErrors;
    co_await mkt->buildShipmentCandidates(settings.data(), workDir, selectedRows,
                                          &candidates, &prepErrors, appendPrepLog);
    if (prepDlgPtr)
        prepDlgPtr->close();
    setEnabled(true);

    if (!prepErrors.isEmpty()) {
        QMessageBox::warning(this, tr("Order preparation warnings"),
                             prepErrors.join(QStringLiteral("\n\n")));
    }
    if (candidates.isEmpty())
        co_return;

    // --- Phase 2: confirmation dialog, one checkable line per order ---
    QDialog dlg(this);
    dlg.setWindowTitle(tr("Ship by %1 — confirmation").arg(mkt->fulfillmentSourceName()));
    dlg.resize(1120, 580);
    auto *vLayout = new QVBoxLayout(&dlg);
    vLayout->addWidget(new QLabel(
        tr("These %1 order(s) will be created. Uncheck a line to skip it.")
            .arg(mkt->fulfillmentSourceName()), &dlg));

    bool hasShippingChoices = false;
    for (const auto &c : candidates) {
        if (!c.freightOptions.isEmpty()) {
            hasShippingChoices = true;
            break;
        }
    }

    const int colCount = hasShippingChoices ? 9 : 8;
    auto *table = new QTableWidget(candidates.size(), colCount, &dlg);
    QStringList headers = {tr("Order ID"), tr("SKU"), tr("Qty"), tr("Mode")};
    if (hasShippingChoices)
        headers << tr("Shipping");
    headers << tr("Recipient") << tr("Phone") << tr("Address") << tr("Note");
    table->setHorizontalHeaderLabels(headers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->verticalHeader()->hide();

    auto *payloadView = new QTextEdit(&dlg);
    payloadView->setReadOnly(true);
    payloadView->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    payloadView->setPlaceholderText(tr("Click a line to preview the exact payload sent to the source."));
    payloadView->setMaximumHeight(170);

    int phoneColIdx = hasShippingChoices ? 6 : 5;
    for (int i = 0; i < candidates.size(); ++i) {
        const OrderShipmentCandidate &c = candidates.at(i);

        auto *idItem = new QTableWidgetItem(c.request.fulfillmentOrderId);
        idItem->setFlags(idItem->flags() | Qt::ItemIsUserCheckable);
        idItem->setCheckState(c.checkedByDefault ? Qt::Checked : Qt::Unchecked);
        table->setItem(i, 0, idItem);
        table->setItem(i, 1, new QTableWidgetItem(c.skus.join(QStringLiteral(", "))));
        int totalQty = 0;
        for (const FulfillmentItem &it : c.request.items) totalQty += it.quantity;
        table->setItem(i, 2, new QTableWidgetItem(QString::number(totalQty)));
        table->setItem(i, 3, new QTableWidgetItem(c.modeLabel));

        int nextCol = 4;
        if (hasShippingChoices) {
            if (!c.freightOptions.isEmpty()) {
                auto *combo = new QComboBox(table);
                int selectedIdx = 0;
                for (int fi = 0; fi < c.freightOptions.size(); ++fi) {
                    const auto &opt = c.freightOptions.at(fi);
                    QString label = opt.logisticName;
                    QStringList meta;
                    if (!opt.logisticAging.isEmpty())
                        meta << (opt.logisticAging + QStringLiteral("d"));
                    if (opt.logisticPriceUsd > 0.0)
                        meta << QStringLiteral("$%1").arg(opt.logisticPriceUsd, 0, 'f', 2);
                    if (!meta.isEmpty())
                        label += QStringLiteral(" — ") + meta.join(QStringLiteral(" "));
                    combo->addItem(label, opt.logisticName);
                    if (opt.logisticName.compare(c.cjLogisticName, Qt::CaseInsensitive) == 0)
                        selectedIdx = fi;
                }
                combo->setCurrentIndex(selectedIdx);
                connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), &dlg,
                        [i, combo, table, payloadView, &candidates](int idx) {
                    if (idx < 0 || i < 0 || i >= candidates.size())
                        return;
                    const QString chosen = combo->itemData(idx).toString();
                    candidates[i].cjLogisticName = chosen;
                    candidates[i].payload.insert(QStringLiteral("logisticName"), chosen);
                    if (table->currentRow() == i) {
                        payloadView->setPlainText(QString::fromUtf8(
                            QJsonDocument(candidates.at(i).payload).toJson(QJsonDocument::Indented)));
                    }
                });
                table->setCellWidget(i, nextCol, combo);
            } else {
                table->setItem(i, nextCol, new QTableWidgetItem(c.cjLogisticName));
            }
            ++nextCol;
        }

        table->setItem(i, nextCol, new QTableWidgetItem(c.request.address.name));

        // Phone: read-only when retrieved from the marketplace, editable when missing
        const QString retrievedPhone = c.request.address.phone.trimmed();
        if (!retrievedPhone.isEmpty()) {
            table->setItem(i, nextCol + 1, new QTableWidgetItem(retrievedPhone));
        } else {
            auto *phoneEdit = new QLineEdit(table);
            phoneEdit->setObjectName(QStringLiteral("editMissingPhone_%1").arg(i));
            phoneEdit->setPlaceholderText(tr("Missing (0000000000)"));
            phoneEdit->setToolTip(tr("Phone was not returned by the marketplace API. "
                                     "Paste the customer phone here or leave blank to use 0000000000."));
            connect(phoneEdit, &QLineEdit::textChanged, &dlg,
                    [i, table, payloadView, &candidates](const QString &text) {
                if (i < 0 || i >= candidates.size())
                    return;
                const QString trimmed = text.trimmed();
                candidates[i].request.address.phone = trimmed;
                if (candidates[i].payload.contains(QStringLiteral("shippingPhone"))) {
                    candidates[i].payload.insert(
                        QStringLiteral("shippingPhone"),
                        trimmed.isEmpty() ? QStringLiteral("0000000000") : trimmed);
                } else if (candidates[i].payload.contains(QStringLiteral("destinationAddress"))) {
                    QJsonObject dest = candidates[i].payload.value(QStringLiteral("destinationAddress")).toObject();
                    if (trimmed.isEmpty())
                        dest.remove(QStringLiteral("phone"));
                    else
                        dest.insert(QStringLiteral("phone"), trimmed);
                    candidates[i].payload.insert(QStringLiteral("destinationAddress"), dest);
                }
                if (table->currentRow() == i) {
                    payloadView->setPlainText(QString::fromUtf8(
                        QJsonDocument(candidates.at(i).payload).toJson(QJsonDocument::Indented)));
                }
            });
            table->setCellWidget(i, nextCol + 1, phoneEdit);
        }

        table->setItem(i, nextCol + 2, new QTableWidgetItem(QStringLiteral("%1, %2 %3 (%4)")
            .arg(c.request.address.addressLine1,
                 c.request.address.postalCode,
                 c.request.address.city,
                 c.request.address.countryCode)));
        table->setItem(i, nextCol + 3, new QTableWidgetItem(c.note));
    }
    table->resizeColumnsToContents();
    if (hasShippingChoices)
        table->setColumnWidth(4, qMax(table->columnWidth(4), 250));
    table->setColumnWidth(phoneColIdx, qMax(table->columnWidth(phoneColIdx), 150));
    table->horizontalHeader()->setStretchLastSection(true);
    vLayout->addWidget(table, 1);
    vLayout->addWidget(payloadView);
    connect(table, &QTableWidget::currentCellChanged, &dlg,
            [payloadView, &candidates](int row, int, int, int) {
        if (row >= 0 && row < candidates.size())
            payloadView->setPlainText(QString::fromUtf8(
                QJsonDocument(candidates.at(row).payload).toJson(QJsonDocument::Indented)));
    });
    if (!candidates.isEmpty())
        table->selectRow(0);

    auto *btns = new QDialogButtonBox(QDialogButtonBox::Yes | QDialogButtonBox::No, &dlg);
    connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    vLayout->addWidget(btns);

    if (dlg.exec() != QDialog::Accepted)
        co_return;

    // --- Phase 3: create the checked orders ---
    QList<OrderShipmentCandidate> checkedCandidates;
    for (int i = 0; i < candidates.size(); ++i) {
        if (table->item(i, 0)->checkState() == Qt::Checked)
            checkedCandidates.append(candidates.at(i));
    }
    if (checkedCandidates.isEmpty()) {
        QMessageBox::information(this, tr("Nothing sent"),
            tr("All lines were unchecked — no order was created."));
        co_return;
    }

    setEnabled(false);
    QStringList results;
    co_await mkt->createFulfillmentOrders(settings.data(), workDir, checkedCandidates,
                                          &results, nullptr);
    setEnabled(true);

    QMessageBox resBox(QMessageBox::Information,
                       tr("Ship by %1 — results").arg(mkt->fulfillmentSourceName()),
                       results.join(QStringLiteral("\n"))
                           + tr("\n\nUse \"Load\" then \"Sync orders\" once the source generates the tracking numbers."),
                       QMessageBox::Ok, this);
    resBox.setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::LinksAccessibleByMouse);
    resBox.exec();

    // After creating CJ order(s) for Amazon FBM, offer to decrement the same FBM SKU(s)
    // in other configured Amazon continents (e.g. America / Japan when ordered in Europe).
    if (auto *amzMkt = dynamic_cast<AmazonFbmOrderFulfillmentMarketplace *>(mkt)) {
        QList<OrderShipmentCandidate> succeededCandidates;
        for (const OrderShipmentCandidate &c : checkedCandidates) {
            const QString okPrefix = QStringLiteral("✓ %1 ").arg(c.marketplaceOrderId);
            for (const QString &line : results) {
                if (line.startsWith(okPrefix)) {
                    succeededCandidates.append(c);
                    break;
                }
            }
        }

        const auto crossUpdates =
            AmazonFbmOrderFulfillmentMarketplace::collectCrossRegionFbmUpdates(succeededCandidates);
        if (!crossUpdates.isEmpty()) {
            QSet<QString> otherContinentsSet;
            QStringList summaryLines;
            for (const auto &u : crossUpdates) {
                const QStringList others =
                    amzMkt->otherConfiguredContinentNames(settings.data(), u.originRegionKey);
                for (const QString &n : others)
                    otherContinentsSet.insert(n);
                summaryLines << tr("  • %1 → set qty to %2 (ordered in %3)")
                                    .arg(u.fbmSku)
                                    .arg(u.newQuantity)
                                    .arg(AmazonFbmOrderFulfillmentMarketplace::continentLabelForRegion(
                                        u.originRegionKey));
            }
            if (!otherContinentsSet.isEmpty()) {
                QStringList otherContinents = otherContinentsSet.values();
                std::sort(otherContinents.begin(), otherContinents.end());
                const auto answer = QMessageBox::question(
                    this,
                    tr("Update FBM inventory in other continents?"),
                    tr("The ordered Amazon region already decremented its FBM quantity automatically, "
                       "but other continents (%1) may still show the previous stock:\n\n%2\n\n"
                       "Do you want to check and update FBM inventory in those other continents now?")
                        .arg(otherContinents.join(QStringLiteral(", ")),
                             summaryLines.join(QLatin1Char('\n'))),
                    QMessageBox::Yes | QMessageBox::No,
                    QMessageBox::Yes);

                if (answer == QMessageBox::Yes) {
                    setEnabled(false);
                    auto *updDlg = new QDialog(this);
                    updDlg->setAttribute(Qt::WA_DeleteOnClose);
                    updDlg->setWindowTitle(tr("Updating FBM inventory in other continents…"));
                    updDlg->resize(600, 380);
                    auto *uLay = new QVBoxLayout(updDlg);
                    auto *uStatus = new QLabel(tr("Checking & updating FBM listings…"), updDlg);
                    uLay->addWidget(uStatus);
                    auto *uBar = new QProgressBar(updDlg);
                    uBar->setRange(0, 0);
                    uLay->addWidget(uBar);
                    auto *uLog = new QTextEdit(updDlg);
                    uLog->setReadOnly(true);
                    uLog->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
                    uLay->addWidget(uLog);
                    auto *uBtns = new QDialogButtonBox(QDialogButtonBox::Close, updDlg);
                    QPushButton *uClose = uBtns->button(QDialogButtonBox::Close);
                    if (uClose) uClose->setEnabled(false);
                    connect(uBtns, &QDialogButtonBox::rejected, updDlg, &QDialog::close);
                    uLay->addWidget(uBtns);

                    QPointer<QDialog> uDlgPtr(updDlg);
                    QPointer<QTextEdit> uLogPtr(uLog);
                    QPointer<QLabel> uStatusPtr(uStatus);
                    QPointer<QProgressBar> uBarPtr(uBar);
                    QPointer<QPushButton> uClosePtr(uClose);
                    auto appendUpdLog = [uLogPtr](const QString &msg) {
                        if (!uLogPtr) return;
                        const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
                        uLogPtr->append(QStringLiteral("[%1] %2").arg(ts, msg));
                    };
                    updDlg->show();

                    int updatedCount = 0;
                    int failedCount = 0;
                    co_await amzMkt->updateFbmInventoryInOtherContinents(
                        settings.data(), workDir, crossUpdates,
                        &updatedCount, &failedCount, appendUpdLog);

                    if (uDlgPtr) {
                        if (uBarPtr) { uBarPtr->setRange(0, 1); uBarPtr->setValue(1); }
                        if (uStatusPtr) {
                            uStatusPtr->setText(tr("Done — %1 marketplace(s) updated, %2 failed.")
                                                    .arg(updatedCount).arg(failedCount));
                        }
                        appendUpdLog(tr("─── Cross-continent FBM sync complete (%1 updated, %2 failed) ───")
                                         .arg(updatedCount).arg(failedCount));
                        if (uClosePtr) uClosePtr->setEnabled(true);
                    }
                    setEnabled(true);
                } else {
                    QMessageBox::information(
                        this,
                        tr("How to update FBM inventory later"),
                        tr("No other-continent inventory was changed.\n\n"
                           "If you clicked No by accident, you can sync all FBM quantities at any time "
                           "from the \"Amz FBM offer\" tab using \"Retrieve CJ Stock & Create/Update FBM Offers\":\n"
                           "it checks live CJ stock AND existing <sku>-FBM offers across all enabled marketplaces, "
                           "and updates any listing whose Amazon quantity is higher than CJ stock (including setting "
                           "out-of-stock SKUs down to 0)."));
                }
            }
        }
    }
    co_return;
}

QCoro::Task<void> PaneMarketplaces::_onDeleteUnpaidCjOrder(QString amazonOrderId, QString cjOrderId)
{
    auto *amzMkt = dynamic_cast<AmazonFbmOrderFulfillmentMarketplace *>(
        AbstractOrderFulfillmentMarketplace::findById(AmazonFbmOrderFulfillmentMarketplace::ID));
    if (!amzMkt)
        co_return;

    const auto ans = QMessageBox::question(
        this,
        tr("Delete unpaid CJ order"),
        tr("Delete unpaid CJ order %1 (if still in Created / Cart status) and unlink it from Amazon order %2 "
           "so you can recreate it?").arg(cjOrderId, amazonOrderId),
        QMessageBox::Yes | QMessageBox::No);
    if (ans != QMessageBox::Yes)
        co_return;

    auto settings = WorkingDirectoryManager::instance()->settings();
    const QDir workDir = WorkingDirectoryManager::instance()->workingDir();
    setEnabled(false);
    bool ok = false;
    QString msg;
    co_await amzMkt->deleteUnpaidCjOrder(settings.data(), workDir, amazonOrderId, cjOrderId, &ok, &msg);
    setEnabled(true);

    if (!ok) {
        QMessageBox::warning(this, tr("Cannot delete CJ order"), msg);
        co_return;
    }

    // Clear CJ order fields from cached rows for this Amazon order immediately
    auto rows = m_ordersByMarketplaceId.value(AmazonFbmOrderFulfillmentMarketplace::ID);
    for (auto &r : rows) {
        const QString oid = !r.parentOrderSn.isEmpty() ? r.parentOrderSn : r.targetOrderId;
        if (oid == amazonOrderId) {
            r.source = tr("None");
            r.sourceOrderId.clear();
            r.cjStatus.clear();
            r.trackingNumber.clear();
        }
    }
    m_ordersByMarketplaceId.insert(AmazonFbmOrderFulfillmentMarketplace::ID, rows);
    _onSelectedOrderMarketplaceChanged();

    QMessageBox::information(this, tr("CJ order unlinked"),
        msg + tr("\n\nYou can now select the order and click \"Ship orders by CJ\" to recreate it."));
}
