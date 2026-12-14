#pragma GCC optimize("O1")
#include "PaneStore.h"
#include "ui_PaneStore.h"
#include "SettingsTable.h"
#include "TableStoreAsin.h"
#include "TreeBrandCategories.h"
#include "TreeDeletedProducts.h"
#include "AmazonMarketplace.h"
#include "AbstractCli.h"
#include "AbstractInventorySource.h"
#include "AbstractInventorySourceFactory.h"
#include "AmazonFbaInventorySource.h"
#include "MarketplaceTypes.h"

#include "../../common/workingdirectory/WorkingDirectoryManager.h"
#include <QScopeGuard>

#include <algorithm>
#include <climits>

#include <QClipboard>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QMessageBox>
#include <QRadioButton>
#include <QRegularExpression>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QUrl>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QListWidgetItem>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QSaveFile>
#include <QScrollBar>
#include <QSet>
#include <QSettings>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QTextEdit>
#include <QInputDialog>
#include <QTimer>
#include <QTreeView>
#include <QVBoxLayout>

#include <QCoro/QCoroNetworkReply>
#include <QCoro/QCoroSignal>
#include <QCoro/QCoroTimer>

PaneStore::PaneStore(QWidget *parent)
    : QWidget(parent)
    , ui(new Ui::PaneStore)
{
    ui->setupUi(this);
    m_deletedProducts = new TreeDeletedProducts(this);
    connect(ui->buttonViewDeleted, &QPushButton::clicked, this, &PaneStore::_onViewDeleted);
    ui->splitterMain->setStretchFactor(0, 1);
    ui->splitterMain->setStretchFactor(1, 3);

    // Left: brand/category tree
    m_treeModel = new TreeBrandCategories(this);
    ui->treeViewBrandCategory->setModel(m_treeModel);
    ui->treeViewBrandCategory->header()->setStretchLastSection(true);
    ui->treeViewBrandCategory->setRootIsDecorated(true);
    ui->treeViewBrandCategory->setAlternatingRowColors(true);
    ui->treeViewBrandCategory->setSelectionMode(QAbstractItemView::ExtendedSelection);
    // Persist English-name edits (double-click the "English name" column) as
    // soon as they are made. Membership/count updates only emit DisplayRole.
    connect(m_treeModel, &QAbstractItemModel::dataChanged, this,
            [this](const QModelIndex &, const QModelIndex &, const QList<int> &roles) {
        if (roles.contains(Qt::EditRole)) _saveEnglishCategoryNames();
    });

    // Right top: horizontal countries chip-bar
    m_countriesModel = new QStandardItemModel(this);
    ui->listViewCountries->setModel(m_countriesModel);
    ui->listViewCountries->setEditTriggers(QAbstractItemView::NoEditTriggers);
    ui->listViewCountries->setSelectionMode(QAbstractItemView::SingleSelection);
    ui->listViewCountries->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    ui->listViewCountries->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    ui->listViewCountries->installEventFilter(this);

    // Right bottom: ASIN table (manual order, no column-click sort)
    m_storeModel = new TableStoreAsin(this);
    ui->tableViewAsins->setModel(m_storeModel);
    ui->tableViewAsins->horizontalHeader()->setStretchLastSection(false);
    ui->tableViewAsins->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    ui->tableViewAsins->verticalHeader()->hide();
    ui->tableViewAsins->setSelectionBehavior(QAbstractItemView::SelectRows);
    // Only the ASIN column is flagged Qt::ItemIsEditable (see TableStoreAsin::flags),
    // so this only opens a text editor there — double-click to select/copy the ASIN.
    ui->tableViewAsins->setEditTriggers(QAbstractItemView::DoubleClicked);
    ui->tableViewAsins->setAlternatingRowColors(true);
    ui->tableViewAsins->setSortingEnabled(false);
    ui->tableViewAsins->verticalHeader()->setDefaultSectionSize(58);

    // Countries chip-bar depends on m_storeModel (sets existence columns).
    _populateCountriesList();

    connect(ui->buttonRetrieve, &QPushButton::clicked, this, [this]() {
        m_retrieveTask = _onRetrieve();
    });
    connect(ui->buttonRefreshSalesStock, &QPushButton::clicked, this, [this]() {
        m_stockRefreshTask = _onRefreshSalesStock();
    });
    connect(ui->buttonSortBySales, &QPushButton::clicked, this, &PaneStore::_onSortBySales);
    connect(ui->buttonOldInBottom, &QPushButton::clicked, this, &PaneStore::_onOldInBottom);
    connect(ui->buttonOpenStorefrontFolder, &QPushButton::clicked, this, [this]() {
        m_workingDir.mkpath(QStringLiteral("stores/storefront"));
        QDesktopServices::openUrl(QUrl::fromLocalFile(
            m_workingDir.filePath(QStringLiteral("stores/storefront"))));
    });
    connect(ui->buttonExportFolder, &QPushButton::clicked, this, [this]() {
        const QString dir = QFileDialog::getExistingDirectory(
            this, tr("Select export folder"), ui->lineEditExportFolder->text());
        if (dir.isEmpty()) return;
        ui->lineEditExportFolder->setText(dir);
        WorkingDirectoryManager::instance()->settings()->setValue(
            QStringLiteral("store/exportFolder"), dir);
    });
    connect(ui->buttonExportProducts, &QPushButton::clicked, this, &PaneStore::_onExportProducts);
    connect(ui->buttonExportCountry, &QPushButton::clicked, this, &PaneStore::_onExportCountry);
    connect(ui->buttonMerge, &QPushButton::clicked, this, &PaneStore::_onMerge);
    connect(ui->buttonCopyAsins,      &QPushButton::clicked, this, &PaneStore::_onCopyAsins);
    connect(ui->buttonMoveToTop,  &QPushButton::clicked, this, &PaneStore::_onMoveToTop);
    connect(ui->buttonMoveUp,     &QPushButton::clicked, this, &PaneStore::_onMoveUp);
    connect(ui->buttonMoveDown,   &QPushButton::clicked, this, &PaneStore::_onMoveDown);
    connect(ui->buttonMoveToBottom, &QPushButton::clicked, this, &PaneStore::_onMoveToBottom);

    connect(ui->buttonGenStorefrontImage, &QPushButton::clicked,
            this, &PaneStore::_onGenStorefrontImage);
    connect(ui->buttonMoveProducts, &QPushButton::clicked,
            this, &PaneStore::_onMoveProducts);
    connect(ui->buttonDuplicateProducts, &QPushButton::clicked, this, [this]() {
        _onTransferProducts(true);
    });
    connect(ui->buttonRemoveProducts, &QPushButton::clicked,
            this, &PaneStore::_onRemoveProducts);
    connect(ui->buttonAddCategory, &QPushButton::clicked,
            this, &PaneStore::_onAddCategory);
    connect(ui->buttonRemoveCategory, &QPushButton::clicked,
            this, &PaneStore::_onRemoveCategory);
    connect(ui->listVersionStrip, &QListWidget::currentRowChanged, this, [this](int row) {
        ui->buttonDeleteVersion->setEnabled(row >= 0);
        ui->buttonCopyVersionPath->setEnabled(row >= 0);
        if (row >= 0) {
            const QString path =
                ui->listVersionStrip->item(row)->data(Qt::UserRole).toString();
            _showStorefrontImage(path);
        }
    });
    connect(ui->buttonDeleteVersion, &QPushButton::clicked, this, [this]() {
        _deleteSelectedVersion();
    });
    connect(ui->buttonCopyVersionPath, &QPushButton::clicked, this, [this]() {
        const int row = ui->listVersionStrip->currentRow();
        if (row < 0) return;
        const QString path = ui->listVersionStrip->item(row)->data(Qt::UserRole).toString();
        if (!path.isEmpty())
            QGuiApplication::clipboard()->setText(path);
    });

    // A model reset clears selection without emitting selectionChanged.
    connect(ui->tableViewAsins->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &PaneStore::_updateTableActions);
    connect(m_storeModel, &QAbstractItemModel::modelReset, this, &PaneStore::_updateTableActions);
    connect(m_treeModel, &QAbstractItemModel::modelReset, this, [this]() {
        ui->buttonAddCategory->setEnabled(false);
        ui->buttonRemoveCategory->setEnabled(false);
        ui->buttonMerge->setEnabled(false);
    });

    connect(ui->treeViewBrandCategory->selectionModel(),
            &QItemSelectionModel::currentChanged,
            this, [this](const QModelIndex &, const QModelIndex &) {
                _onTreeSelectionChanged();
                ui->buttonAddCategory->setEnabled(
                    ui->treeViewBrandCategory->currentIndex().isValid()
                    && TreeBrandCategories::depthOfIndex(ui->treeViewBrandCategory->currentIndex()) < 3);
                ui->buttonRemoveCategory->setEnabled(_isCurrentNodeCustom());
            });
    connect(ui->treeViewBrandCategory->selectionModel(),
            &QItemSelectionModel::selectionChanged,
            this, [this]() {
                const QModelIndexList sel =
                    ui->treeViewBrandCategory->selectionModel()->selectedRows(0);
                ui->buttonMerge->setEnabled(
                    sel.size() == 2
                    && sel.at(0).parent() == sel.at(1).parent());
            });
    connect(ui->listViewCountries->selectionModel(),
            &QItemSelectionModel::currentChanged,
            this, [this](const QModelIndex &, const QModelIndex &) {
                _onCountrySelectionChanged();
            });

    _updateTableActions();
}

PaneStore::~PaneStore()
{
    if (m_salesCancelled) *m_salesCancelled = true;
    delete ui;
}

void PaneStore::setWorkingDir(const QDir &workingDir)
{
    if (m_salesCancelled) *m_salesCancelled = true;
    m_workingDir = workingDir;
    m_deletedProducts->reset();
    m_placements.clear();
    m_savedOrder.clear();
    m_nodeOrders.clear();
    _applyItems({});
    m_workingDir.mkpath(QStringLiteral("stores"));
    _loadCustomPaths();
    _loadStockCache();
    m_sales.load(m_workingDir, _salesScope());
    // Must run before _loadFromDisk(), which triggers the first
    // m_treeModel->setItems() — that's when nodes pick up their English name.
    _loadEnglishCategoryNames();
    _loadFromDisk(_marketplaceId());
    _loadStorefrontVersions();

    ui->lineEditExportFolder->setText(
        WorkingDirectoryManager::instance()->settings()->value(
            QStringLiteral("store/exportFolder")).toString());
}

void PaneStore::setAvailableClis(const QList<AbstractCli *> &clis)
{
    m_availableClis = clis;

    ui->comboBoxGenCli->blockSignals(true);
    ui->comboBoxGenCli->clear();
    for (AbstractCli *cli : clis) {
        if (cli->canGenImages())
            ui->comboBoxGenCli->addItem(cli->getName(), QVariant::fromValue(cli));
    }

    int defaultIndex = 0;
    // (no filtering needed since we only added canGenImages ones)

    const QString saved = QSettings().value(QStringLiteral("store/selectedCli")).toString();
    int restoredIndex = -1;
    for (int i = 0; i < ui->comboBoxGenCli->count(); ++i) {
        if (ui->comboBoxGenCli->itemText(i) == saved) { restoredIndex = i; break; }
    }
    ui->comboBoxGenCli->setCurrentIndex(restoredIndex >= 0 ? restoredIndex : defaultIndex);
    ui->comboBoxGenCli->blockSignals(false);

    connect(ui->comboBoxGenCli, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int index) {
        if (index < 0 || index >= ui->comboBoxGenCli->count()) return;
        QSettings().setValue(QStringLiteral("store/selectedCli"),
                             ui->comboBoxGenCli->itemText(index));
    });
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

AmazonCatalogApi *PaneStore::_catalogApi()
{
    if (!m_catalogApi) {
        auto *st = SettingsTable::instance();
        m_catalogApi = new AmazonCatalogApi(
            st->value(SettingsTable::KEY_LWA_CLIENT_ID),
            st->value(SettingsTable::KEY_LWA_CLIENT_SECRET),
            st->value(SettingsTable::KEY_EU_LWA_REFRESH_TOKEN),
            st->value(SettingsTable::KEY_NA_LWA_REFRESH_TOKEN),
            st->value(SettingsTable::KEY_JP_LWA_REFRESH_TOKEN),
            st->value(SettingsTable::KEY_EU_SELLER_ID),
            st->value(SettingsTable::KEY_NA_SELLER_ID),
            st->value(SettingsTable::KEY_JP_SELLER_ID),
            st->value(SettingsTable::KEY_IMGBB_API_KEY),
            this);
        m_catalogApi->setMiddleEastCredentials(
            st->value(SettingsTable::KEY_AE_LWA_REFRESH_TOKEN),
            st->value(SettingsTable::KEY_AE_SELLER_ID),
            st->value(SettingsTable::KEY_SA_LWA_REFRESH_TOKEN),
            st->value(SettingsTable::KEY_SA_SELLER_ID));
        m_catalogApi->setImageHostConfig(st->imageHostConfig());
    } else {
        m_catalogApi->setImageHostConfig(SettingsTable::instance()->imageHostConfig());
    }
    return m_catalogApi;
}

QString PaneStore::_marketplaceId() const
{
    return QSettings().value(QStringLiteral("store/marketplaceId"),
                             QStringLiteral("A1PA6795UKMFR9")).toString();
}

void PaneStore::_loadOrder()
{
    m_savedOrder.clear();
    m_nodeOrders.clear();
    const QString path = m_workingDir.filePath(
        QStringLiteral("stores/%1_order.json").arg(_marketplaceId()));
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return;
    const auto document = QJsonDocument::fromJson(f.readAll());
    const auto legacy = document.isArray() ? document.array()
        : document.object().value(QStringLiteral("legacy")).toArray();
    for (const auto &v : legacy) {
        QString entry = v.toString();
        if (!entry.contains(QLatin1Char('\x1f'))) {
            const auto item = m_asinToItem.value(entry);
            if (!item.asin.isEmpty()) entry = TreeBrandCategories::colorGroupKey(item);
        }
        m_savedOrder.append(entry);
    }
    const auto nodes = document.object().value(QStringLiteral("nodes")).toObject();
    for (auto it = nodes.begin(); it != nodes.end(); ++it) {
        QStringList order;
        for (const auto &v : it.value().toArray()) order.append(v.toString());
        m_nodeOrders.insert(it.key(), order);
    }
}

void PaneStore::_saveOrder()
{
    QJsonObject nodes;
    for (auto it = m_nodeOrders.cbegin(); it != m_nodeOrders.cend(); ++it)
        nodes[it.key()] = QJsonArray::fromStringList(it.value());
    const QJsonObject object{{QStringLiteral("legacy"), QJsonArray::fromStringList(m_savedOrder)},
                             {QStringLiteral("nodes"), nodes}};
    const QString path = m_workingDir.filePath(
        QStringLiteral("stores/%1_order.json").arg(_marketplaceId()));
    QSaveFile sf(path);
    if (sf.open(QIODevice::WriteOnly)) {
        sf.write(QJsonDocument(object).toJson(QJsonDocument::Compact));
        sf.commit();
    }
}

QStringList PaneStore::_orderForCurrentNode() const
{
    return m_nodeOrders.value(_currentNodePath().join(QLatin1Char('\x1f')), m_savedOrder);
}

void PaneStore::_populateCountriesList()
{
    m_countriesModel->clear();
    for (const AmazonMarketplace &mp : AmazonMarketplace::all()) {
        if (_catalogApi()->sellerIdForMarketplace(mp.marketplaceId()).isEmpty()) continue;
        auto *item = new QStandardItem(
            QStringLiteral("%1 (%2)").arg(mp.countryName(), mp.countryCode()));
        item->setData(mp.marketplaceId(), Qt::UserRole);
        item->setEditable(false);
        m_countriesModel->appendRow(item);
    }

    // Build ordered mp IDs and labels for the table's sales columns
    QStringList mpIds, mpLabels;
    for (int i = 0; i < m_countriesModel->rowCount(); ++i) {
        const QModelIndex idx = m_countriesModel->index(i, 0);
        mpIds   << idx.data(Qt::UserRole).toString();
        mpLabels << AmazonMarketplace::forMarketplaceId(mpIds.last())->countryCode();
    }
    m_storeModel->setMarketplaces(mpIds, mpLabels);

    _adjustCountriesHeight();
}

QStringList PaneStore::_configuredLanguageLabels()
{
    // Same "has a seller ID configured" filter _populateCountriesList() uses
    // to build the table's per-marketplace existence columns — kept as a
    // separate small pass rather than reading m_countriesModel back out,
    // since that model's row order isn't guaranteed to match countryCode().
    // Grouped by language code so e.g. GB/US/CA/IE (all English) produce one
    // "EN (GB, US, CA, IE)" label instead of four identical translations.
    QStringList langOrder;
    QHash<QString, QStringList> countriesByLang;
    for (const AmazonMarketplace &mp : AmazonMarketplace::all()) {
        if (_catalogApi()->sellerIdForMarketplace(mp.marketplaceId()).isEmpty()) continue;
        const QString code = mp.languageCode();
        if (!countriesByLang.contains(code)) langOrder << code;
        countriesByLang[code] << mp.countryCode();
    }

    QStringList labels;
    for (const QString &code : std::as_const(langOrder))
        labels << QStringLiteral("%1 (%2)").arg(code, countriesByLang.value(code).join(QStringLiteral(", ")));
    return labels;
}

void PaneStore::_adjustCountriesHeight()
{
    // Deferred: measure after the list view has completed its layout pass.
    QTimer::singleShot(0, this, [this]() {
        QListView *lv = ui->listViewCountries;
        const int n = m_countriesModel->rowCount();
        if (n == 0) {
            lv->setFixedHeight(0);
            return;
        }
        // Use the bottom edge of the last item's visual rect as the needed height.
        const QModelIndex last = m_countriesModel->index(n - 1, 0);
        const QRect r = lv->visualRect(last);
        if (r.isValid())
            lv->setFixedHeight(r.bottom() + lv->frameWidth() + 2);
    });
}

bool PaneStore::eventFilter(QObject *obj, QEvent *event)
{
    // Re-compute height whenever the list view is resized (splitter drag changes
    // its width, which changes how items wrap and thus how many rows are needed).
    if (obj == ui->listViewCountries && event->type() == QEvent::Resize)
        _adjustCountriesHeight();
    return QWidget::eventFilter(obj, event);
}

void PaneStore::_loadFromDisk(const QString &marketplaceId)
{
    m_deletedProducts->reset();
    m_placements.clear();
    const QString path = m_workingDir.filePath(
        QStringLiteral("stores/%1.json").arg(marketplaceId));
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        _applyItems({});
        _loadOrder();
        return;
    }

    const QJsonArray arr = QJsonDocument::fromJson(f.readAll()).array();
    QList<AmazonCatalogApi::StoreItem> items;
    items.reserve(arr.size());
    QList<AmazonCatalogApi::StoreItem> deleted;
    for (const QJsonValue &v : arr) {
        const QJsonObject obj = v.toObject();
        AmazonCatalogApi::StoreItem item;
        item.asin      = obj.value(QStringLiteral("asin")).toString();
        item.sku       = obj.value(QStringLiteral("sku")).toString();
        item.title     = obj.value(QStringLiteral("title")).toString();
        item.brand     = obj.value(QStringLiteral("brand")).toString();
        item.category  = obj.value(QStringLiteral("category")).toString();
        item.gender    = obj.value(QStringLiteral("gender")).toString();
        item.age       = obj.value(QStringLiteral("age")).toString();
        item.color     = obj.value(QStringLiteral("color")).toString();
        item.sizeValue    = obj.value(QStringLiteral("sizeValue")).toString();
        item.mainImageUrl = obj.value(QStringLiteral("mainImageUrl")).toString();
        const QString dateStr = obj.value(QStringLiteral("createdDate")).toString();
        if (!dateStr.isEmpty())
            item.createdDate = QDate::fromString(dateStr, Qt::ISODate);
        item.inventory = obj.value(QStringLiteral("inventory")).toInt(0);
        for (const QJsonValue &mpv : obj.value(QStringLiteral("existsIn")).toArray())
            item.existsInMarketplaces.insert(mpv.toString());
        item.manuallyMoved = obj.value(QStringLiteral("manuallyMoved")).toBool(false);
        if (obj.value(QStringLiteral("deleted")).toBool()) {
            deleted.append(item);
            continue;
        }
        if (obj.contains(QStringLiteral("placements")))
            m_placements.load(item.asin, obj.value(QStringLiteral("placements")).toArray());
        items.append(item);
    }
    m_deletedProducts->record(deleted);
    _applyItems(items);
    _loadOrder();
}

void PaneStore::_saveToDisk(const QString &marketplaceId,
                             const QList<AmazonCatalogApi::StoreItem> &items)
{
    m_workingDir.mkpath(QStringLiteral("stores"));
    const QString path = m_workingDir.filePath(
        QStringLiteral("stores/%1.json").arg(marketplaceId));

    QJsonArray arr;
    const auto archived = m_deletedProducts->items();
    const auto allItems = items + archived;
    for (qsizetype i = 0; i < allItems.size(); ++i) {
        const auto &item = allItems.at(i);
        const bool deleted = i >= items.size();
        QJsonObject obj;
        if (deleted) obj[QStringLiteral("deleted")] = true;
        obj[QStringLiteral("asin")]      = item.asin;
        obj[QStringLiteral("sku")]       = item.sku;
        obj[QStringLiteral("title")]     = item.title;
        obj[QStringLiteral("brand")]     = item.brand;
        obj[QStringLiteral("category")]  = item.category;
        obj[QStringLiteral("gender")]    = item.gender;
        obj[QStringLiteral("age")]       = item.age;
        obj[QStringLiteral("color")]     = item.color;
        obj[QStringLiteral("sizeValue")] = item.sizeValue;
        obj[QStringLiteral("mainImageUrl")] = item.mainImageUrl;
        if (item.createdDate.isValid())
            obj[QStringLiteral("createdDate")] = item.createdDate.toString(Qt::ISODate);
        if (item.inventory > 0)
            obj[QStringLiteral("inventory")] = item.inventory;
        if (!item.existsInMarketplaces.isEmpty()) {
            QJsonArray mpArr;
            for (const QString &mpId : std::as_const(item.existsInMarketplaces))
                mpArr.append(mpId);
            obj[QStringLiteral("existsIn")] = mpArr;
        }
        if (item.manuallyMoved)
            obj[QStringLiteral("manuallyMoved")] = true;
        if (!deleted && m_placements.hasOverride(item.asin))
            obj[QStringLiteral("placements")] = m_placements.toJson(item);
        arr.append(obj);
    }

    QSaveFile sf(path);
    if (sf.open(QIODevice::WriteOnly | QIODevice::Text)) {
        sf.write(QJsonDocument(arr).toJson(QJsonDocument::Compact));
        sf.commit();
    }
}

void PaneStore::_applyItems(const QList<AmazonCatalogApi::StoreItem> &items)
{
    m_items = items;
    m_items.removeIf([&](const auto &item) {
        // Existing duplicate placements remain visible; a deleted original must
        // never fall back to the default placement on a fresh catalog entry.
        return m_deletedProducts->contains(item.asin) && !m_placements.hasOverride(item.asin);
    });
    m_asinToItem.clear();
    for (const AmazonCatalogApi::StoreItem &item : std::as_const(m_items))
        m_asinToItem.insert(item.asin, item);

    // Index cached image paths in a single directory pass; decode QPixmaps lazily
    // when rows are actually displayed or exported.
    m_asinToPixmap.clear();
    m_asinToSizingImagePath.clear();
    m_asinToThumbImagePath.clear();
    if (!m_workingDir.path().isEmpty()) {
        const QDir sizingDir(m_workingDir.filePath(QStringLiteral("sizing")));
        if (sizingDir.exists()) {
            const QStringList subDirs =
                sizingDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
            for (const QString &d : subDirs) {
                const int dash = d.indexOf(QLatin1Char('-'));
                if (dash <= 0)
                    continue;
                const QString asin = d.left(dash);
                if (m_asinToSizingImagePath.contains(asin) || !m_asinToItem.contains(asin))
                    continue;
                const QString candidate =
                    sizingDir.filePath(d + QLatin1Char('/') + asin + QStringLiteral("_main.jpg"));
                if (QFileInfo::exists(candidate))
                    m_asinToSizingImagePath.insert(asin, candidate);
            }
        }

        const QDir thumbsDir(m_workingDir.filePath(QStringLiteral("stores/thumbs")));
        QDirIterator thumbIt(thumbsDir.path(), {QStringLiteral("*.jpg")}, QDir::Files);
        while (thumbIt.hasNext()) {
            const QString fullPath = thumbIt.next();
            const QString fileName = thumbIt.fileName();
            if (fileName.size() <= 4)
                continue;
            const QString asin = fileName.chopped(4);
            if (m_asinToItem.contains(asin))
                m_asinToThumbImagePath.insert(asin, fullPath);
        }
    }

    m_treeModel->setItems(m_placements.treeItems(m_items), m_customPaths);
    m_storeModel->clear();
}

QPixmap PaneStore::_pixmapForAsin(const QString &asin)
{
    if (asin.isEmpty())
        return {};
    const auto cached = m_asinToPixmap.constFind(asin);
    if (cached != m_asinToPixmap.constEnd())
        return cached.value();

    const QString sizingPath = m_asinToSizingImagePath.value(asin);
    if (!sizingPath.isEmpty()) {
        QPixmap px(sizingPath);
        if (!px.isNull()) {
            const QPixmap scaled =
                px.scaled(54, 54, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            m_asinToPixmap.insert(asin, scaled);
            return scaled;
        }
    }

    const QString thumbPath = m_asinToThumbImagePath.value(asin);
    if (!thumbPath.isEmpty()) {
        QPixmap px(thumbPath);
        if (!px.isNull()) {
            if (px.width() > 54 || px.height() > 54)
                px = px.scaled(54, 54, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            m_asinToPixmap.insert(asin, px);
            return px;
        }
    }

    return {};
}

QStringList PaneStore::_currentNodePath() const
{
    QStringList path;
    QModelIndex idx = ui->treeViewBrandCategory->currentIndex();
    while (idx.isValid()) {
        path.prepend(m_treeModel->nodeNameForIndex(idx));
        idx = idx.parent();
    }
    return path;
}

QStringList PaneStore::_rawPath(const QStringList &displayPath) const
{
    QStringList result = displayPath;
    const QStringList unknowns = {TreeBrandCategories::tr("(unknown brand)"),
                                 TreeBrandCategories::tr("(unknown category)"),
                                 TreeBrandCategories::tr("(unknown gender)"),
                                 TreeBrandCategories::tr("(unknown age)")};
    for (int i = 0; i < result.size() && i < unknowns.size(); ++i)
        if (result[i] == unknowns[i]) result[i].clear();
    return result;
}

void PaneStore::_onTreeSelectionChanged()
{
    // Restore last-used country for Copy ASINs context (does not filter the table).
    const QString lastCountry = QSettings().value(
        QStringLiteral("store/lastSelectedCountry")).toString();

    for (int i = 0; i < m_countriesModel->rowCount(); ++i) {
        const QModelIndex idx = m_countriesModel->index(i, 0);
        if (idx.data(Qt::UserRole).toString() == lastCountry) {
            ui->listViewCountries->setCurrentIndex(idx);
            break;
        }
    }
    if (!ui->listViewCountries->currentIndex().isValid()
            && m_countriesModel->rowCount() > 0)
        ui->listViewCountries->setCurrentIndex(m_countriesModel->index(0, 0));

    _updateTableForCurrentSelection();
    _loadStorefrontVersions();
}

void PaneStore::_updateTableActions()
{
    const int count = _selectedTableRows().size();
    const bool hasSelection = count > 0;
    for (auto *button : {ui->buttonMoveToTop, ui->buttonMoveUp, ui->buttonMoveDown,
                         ui->buttonMoveToBottom, ui->buttonMoveProducts,
                         ui->buttonDuplicateProducts, ui->buttonRemoveProducts})
        button->setEnabled(hasSelection);
    ui->buttonExportProducts->setEnabled(hasSelection && !m_exportInProgress);
    ui->buttonExportCountry->setEnabled(hasSelection && !m_exportInProgress);
    ui->labelSelectedRows->setText(count > 0 ? tr("%n row(s) selected", "", count) : QString());
}

void PaneStore::_onCountrySelectionChanged()
{
    const QModelIndex idx = ui->listViewCountries->currentIndex();
    if (!idx.isValid()) return;
    QSettings().setValue(QStringLiteral("store/lastSelectedCountry"),
                         idx.data(Qt::UserRole).toString());
    // Does NOT refresh the table — the table shows all countries regardless.
}

void PaneStore::_updateTableForCurrentSelection()
{
    const QModelIndex treeIdx = ui->treeViewBrandCategory->currentIndex();
    const QStringList asins   = m_treeModel->asinsForIndex(treeIdx);
    if (asins.isEmpty()) { m_storeModel->clear(); return; }
    _buildTable(asins);
}

void PaneStore::_onMerge()
{
    const QModelIndexList sel =
        ui->treeViewBrandCategory->selectionModel()->selectedRows(0);
    if (sel.size() != 2 || sel.at(0).parent() != sel.at(1).parent()) return;

    const QModelIndex idx0 = sel.at(0);
    const QModelIndex idx1 = sel.at(1);

    const QString name0  = m_treeModel->nodeNameForIndex(idx0);
    const QString name1  = m_treeModel->nodeNameForIndex(idx1);
    const int     count0 = m_treeModel->colorCountForIndex(idx0);
    const int     count1 = m_treeModel->colorCountForIndex(idx1);
    const int     depth  = TreeBrandCategories::depthOfIndex(idx0);

    static const char *kDimNames[] = {"brand", "category", "gender", "age"};
    const QString dimLabel = (depth >= 0 && depth <= 3)
        ? QString::fromLatin1(kDimNames[depth]) : QStringLiteral("value");

    QDialog dlg(this);
    dlg.setWindowTitle(tr("Merge %1 nodes").arg(dimLabel));
    auto *layout = new QVBoxLayout(&dlg);
    layout->addWidget(new QLabel(
        tr("Which node should receive all items? (the other is removed)"), &dlg));

    auto *rb0 = new QRadioButton(
        QStringLiteral("%1  (%2)").arg(name0).arg(count0), &dlg);
    auto *rb1 = new QRadioButton(
        QStringLiteral("%1  (%2)").arg(name1).arg(count1), &dlg);
    (count0 >= count1 ? rb0 : rb1)->setChecked(true);

    layout->addWidget(rb0);
    layout->addWidget(rb1);

    auto *btns = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    layout->addWidget(btns);
    connect(btns, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

    if (dlg.exec() != QDialog::Accepted) return;

    const QString loser      = rb0->isChecked() ? name1 : name0;
    const QModelIndex winIdx = rb0->isChecked() ? idx0  : idx1;

    // Build a name-based path for the winner so we can re-locate it after rebuild.
    // (Row indices shift when the loser node is removed.)
    auto namePath = [&](QModelIndex idx) -> QStringList {
        QStringList parts;
        while (idx.isValid()) {
            parts.prepend(m_treeModel->nodeNameForIndex(idx));
            idx = idx.parent();
        }
        return parts;
    };
    const QStringList winnerPath = namePath(winIdx);

    // Save expansion state as a set of name-paths.
    QSet<QString> expanded;
    std::function<void(QModelIndex)> saveExpanded = [&](QModelIndex parent) {
        for (int i = 0; i < m_treeModel->rowCount(parent); ++i) {
            const QModelIndex child = m_treeModel->index(i, 0, parent);
            if (ui->treeViewBrandCategory->isExpanded(child)) {
                expanded.insert(namePath(child).join(QLatin1Char('\0')));
                saveExpanded(child);
            }
        }
    };
    saveExpanded({});
    // Ensure the winner's ancestors stay expanded.
    for (QModelIndex p = winIdx.parent(); p.isValid(); p = p.parent())
        expanded.insert(namePath(p).join(QLatin1Char('\0')));

    QStringList loserPath = winnerPath;
    loserPath.last() = loser;
    QSet<QString> allAsins;
    for (const auto &item : std::as_const(m_items)) allAsins.insert(item.asin);
    m_placements.transfer(m_items, allAsins, _rawPath(loserPath), _rawPath(winnerPath), false);
    for (auto &path : m_customPaths) {
        if (!StorePlacements::within(path, loserPath)) continue;
        path = winnerPath + path.mid(loserPath.size());
    }
    QList<QStringList> uniquePaths;
    for (const auto &path : std::as_const(m_customPaths))
        if (!uniquePaths.contains(path)) uniquePaths.append(path);
    m_customPaths = uniquePaths;
    _saveCustomPaths();

    auto names = m_treeModel->englishNames();
    const auto previousNames = names;
    for (auto it = previousNames.cbegin(); it != previousNames.cend(); ++it) {
        const auto path = it.key().split(QLatin1Char('\x1f'));
        if (!StorePlacements::within(path, loserPath)) continue;
        const auto newKey = (winnerPath + path.mid(loserPath.size())).join(QLatin1Char('\x1f'));
        if (names.value(newKey).isEmpty()) names[newKey] = it.value();
        names.remove(it.key());
    }
    m_treeModel->setEnglishNames(names);
    _saveEnglishCategoryNames();
    const auto previousOrders = m_nodeOrders;
    for (auto it = previousOrders.cbegin(); it != previousOrders.cend(); ++it) {
        const auto path = it.key().split(QLatin1Char('\x1f'));
        if (!StorePlacements::within(path, loserPath)) continue;
        const auto newKey = (winnerPath + path.mid(loserPath.size())).join(QLatin1Char('\x1f'));
        auto &order = m_nodeOrders[newKey];
        for (const auto &key : it.value()) if (!order.contains(key)) order.append(key);
        m_nodeOrders.remove(it.key());
    }
    _saveOrder();

    // Rebuild (sales cache preserved intentionally).
    m_asinToItem.clear();
    for (const AmazonCatalogApi::StoreItem &item : m_items)
        m_asinToItem.insert(item.asin, item);
    m_treeModel->setItems(m_placements.treeItems(m_items), m_customPaths);
    m_storeModel->clear();
    _saveToDisk(_marketplaceId(), m_items);

    // Restore expansion state.
    std::function<void(QModelIndex)> restoreExpanded = [&](QModelIndex parent) {
        for (int i = 0; i < m_treeModel->rowCount(parent); ++i) {
            const QModelIndex child = m_treeModel->index(i, 0, parent);
            if (expanded.contains(namePath(child).join(QLatin1Char('\0')))) {
                ui->treeViewBrandCategory->setExpanded(child, true);
                restoreExpanded(child);
            }
        }
    };
    restoreExpanded({});

    // Re-locate the winner node and select it (triggers table refresh).
    std::function<QModelIndex(QModelIndex, const QStringList &, int)> findNode =
        [&](QModelIndex parent, const QStringList &path, int lvl) -> QModelIndex {
        if (lvl == path.size()) return parent;
        for (int i = 0; i < m_treeModel->rowCount(parent); ++i) {
            const QModelIndex child = m_treeModel->index(i, 0, parent);
            if (m_treeModel->nodeNameForIndex(child) == path.at(lvl))
                return findNode(child, path, lvl + 1);
        }
        return {};
    };
    const QModelIndex newWinner = findNode({}, winnerPath, 0);
    if (newWinner.isValid())
        ui->treeViewBrandCategory->setCurrentIndex(newWinner);

    ui->buttonMerge->setEnabled(false);
}

// ---------------------------------------------------------------------------
// _buildAsinGroups — maps every ASIN in visibleAsins to the full (product,color)
// group it belongs to (same key _buildTable() groups rows by), so Move/Remove/
// Duplicate expand a selected representative ASIN to ALL its sibling sizes/ASINs
// instead of just the one shown in the table.
// ---------------------------------------------------------------------------

QHash<QString, QStringList> PaneStore::_buildAsinGroups(const QStringList &visibleAsins) const
{
    QHash<QString, QStringList> groupsByKey;
    QHash<QString, QString> keyByAsin;
    for (const QString &asin : visibleAsins) {
        const QString key = TreeBrandCategories::colorGroupKey(m_asinToItem.value(asin));
        groupsByKey[key].append(asin);
        keyByAsin.insert(asin, key);
    }

    QHash<QString, QStringList> asinToGroup;
    for (const QString &asin : visibleAsins)
        asinToGroup.insert(asin, groupsByKey.value(keyByAsin.value(asin)));
    return asinToGroup;
}

void PaneStore::_onMoveProducts()
{
    _onTransferProducts(false);
}

void PaneStore::_onTransferProducts(bool duplicate)
{
    // Collect selected representative ASINs from the table.
    const QList<int> tableSel = _selectedTableRows();
    if (tableSel.isEmpty()) return;

    QStringList repAsins;
    for (int row : tableSel)
        repAsins << m_storeModel->data(
            m_storeModel->index(row, TableStoreAsin::ColAsin)).toString();

    // Expand each rep ASIN to its full (product,color) group within the current
    // visible ASIN list — a selected row can represent several sibling ASINs.
    const QModelIndex treeIdx    = ui->treeViewBrandCategory->currentIndex();
    const QStringList visibleAsins = m_treeModel->asinsForIndex(treeIdx);
    const QHash<QString, QStringList> groups = _buildAsinGroups(visibleAsins);

    QSet<QString> asinsToMove;
    for (const QString &repAsin : std::as_const(repAsins)) {
        const QStringList group = groups.value(repAsin);
        if (group.isEmpty())
            asinsToMove.insert(repAsin);
        else
            for (const QString &a : group) asinsToMove.insert(a);
    }

    // Restrict destinations to the actual product brand, including every size
    // represented by the selected rows. Keep the shared tree model read-only.
    const QString brand = m_asinToItem.value(repAsins.first()).brand;
    for (const QString &asin : std::as_const(asinsToMove)) {
        if (m_asinToItem.value(asin).brand != brand) {
            QMessageBox::information(this, tr("Select products"),
                                     tr("Select products from a single brand."));
            return;
        }
    }
    QModelIndex brandIndex;
    for (int row = 0; row < m_treeModel->rowCount({}); ++row) {
        const auto index = m_treeModel->index(row, 0, {});
        if (_rawPath({m_treeModel->nodeNameForIndex(index)}).first() == brand) {
            brandIndex = index;
            break;
        }
    }
    if (!brandIndex.isValid()) return;

    // Build dialog.
    QDialog dlg(this);
    dlg.setWindowTitle(duplicate
        ? tr("Duplicate %n product(s) to…", "", repAsins.size())
        : tr("Move %n product(s) to…", "", repAsins.size()));
    dlg.resize(650, 500);
    auto *layout = new QVBoxLayout(&dlg);
    layout->addWidget(new QLabel(tr("Select a destination within %1:")
                                    .arg(m_treeModel->nodeNameForIndex(brandIndex)), &dlg));

    auto *destTree = new QTreeView(&dlg);
    destTree->setModel(m_treeModel);
    destTree->setRootIndex(brandIndex);
    destTree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    destTree->setSelectionMode(QAbstractItemView::SingleSelection);
    destTree->setRootIsDecorated(true);
    destTree->setAlternatingRowColors(true);
    destTree->header()->setStretchLastSection(true);
    destTree->setColumnWidth(TreeBrandCategories::ColName, 320);
    destTree->expandAll();
    layout->addWidget(destTree, 1);

    auto *warningLabel = new QLabel(&dlg);
    warningLabel->setStyleSheet(QStringLiteral("color: red;"));
    warningLabel->hide();
    layout->addWidget(warningLabel);

    auto *btns = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    layout->addWidget(btns);
    connect(btns, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    connect(btns, &QDialogButtonBox::accepted, &dlg, [&]() {
        if (destTree->selectionModel()->selectedIndexes().isEmpty()) {
            warningLabel->setText(tr("Please select a destination node first."));
            warningLabel->show();
            return;
        }
        const QModelIndex destination = destTree->currentIndex().siblingAtColumn(0);
        QModelIndex destinationBrand = destination;
        while (destinationBrand.parent().isValid()) destinationBrand = destinationBrand.parent();
        if (destinationBrand != brandIndex || destination == brandIndex
                || TreeBrandCategories::depthOfIndex(destination) > 3) {
            warningLabel->setText(tr("Select a category, gender or age within this product's brand."));
            warningLabel->show();
            return;
        }
        dlg.accept();
    });

    if (dlg.exec() != QDialog::Accepted) return;

    const QModelIndexList destSel = destTree->selectionModel()->selectedIndexes();
    if (destSel.isEmpty()) return;
    const QModelIndex destIdx   = destSel.first();

    // Build the name path from root to the selected node.
    auto namePath = [&](QModelIndex idx) -> QStringList {
        QStringList parts;
        while (idx.isValid()) {
            parts.prepend(m_treeModel->nodeNameForIndex(idx));
            idx = idx.parent();
        }
        return parts;
    };
    const QStringList destPath = namePath(destIdx);

    m_placements.transfer(m_items, asinsToMove, _rawPath(_currentNodePath()),
                          _rawPath(destPath), duplicate);

    _refreshAfterProductAction();
}

void PaneStore::_onRemoveProducts()
{
    const QList<int> tableSel = _selectedTableRows();
    if (tableSel.isEmpty()) return;

    QStringList repAsins;
    for (int row : tableSel)
        repAsins << m_storeModel->data(
            m_storeModel->index(row, TableStoreAsin::ColAsin)).toString();

    // Expand each rep ASIN to its full (product,color) group within the current
    // visible ASIN list — a selected row can represent several sibling ASINs.
    const QStringList visibleAsins =
        m_treeModel->asinsForIndex(ui->treeViewBrandCategory->currentIndex());
    const QHash<QString, QStringList> groups = _buildAsinGroups(visibleAsins);

    QSet<QString> asinsToRemove;
    for (const QString &repAsin : std::as_const(repAsins)) {
        const QStringList group = groups.value(repAsin);
        if (group.isEmpty())
            asinsToRemove.insert(repAsin);
        else
            for (const QString &a : group) asinsToRemove.insert(a);
    }

    const auto res = QMessageBox::question(
        this, tr("Remove products"),
        tr("Remove %n product/color group(s), including all %2 size variants, from this node?\n"
           "Each row displays one representative size for the whole group.\n"
           "Original products can be restored using View deleted. Duplicate placements are removed permanently.\n"
           "Other categories and Amazon listings are unchanged.",
           "", repAsins.size()).arg(asinsToRemove.size()),
        QMessageBox::Yes | QMessageBox::Cancel);
    if (res != QMessageBox::Yes) return;

    const auto scope = _rawPath(_currentNodePath());
    QList<AmazonCatalogApi::StoreItem> deleted;
    for (const auto &item : std::as_const(m_items)) {
        if (!asinsToRemove.contains(item.asin)) continue;
        for (const auto &placement : m_placements.placements(item)) {
            if (!placement.duplicate && StorePlacements::within(placement.path, scope))
                deleted.append(item);
        }
    }
    m_deletedProducts->record(deleted);
    m_placements.remove(m_items, asinsToRemove, scope);

    _refreshAfterProductAction();
}

void PaneStore::_refreshAfterProductAction()
{
    auto *tree = ui->treeViewBrandCategory;
    const int verticalPosition = tree->verticalScrollBar()->value();
    const int horizontalPosition = tree->horizontalScrollBar()->value();
    m_asinToItem.clear();
    for (const auto &item : std::as_const(m_items)) m_asinToItem.insert(item.asin, item);
    // Keep existing nodes and QModelIndexes alive: no reset, collapse, reorder,
    // or navigation to the destination. Empty categories stay available here.
    m_treeModel->setItems(m_placements.treeItems(m_items), m_customPaths, true);
    _updateTableForCurrentSelection();
    tree->doItemsLayout();
    tree->verticalScrollBar()->setValue(verticalPosition);
    tree->horizontalScrollBar()->setValue(horizontalPosition);
    _saveToDisk(_marketplaceId(), m_items);
}

// ---------------------------------------------------------------------------
// Custom path helpers
// ---------------------------------------------------------------------------

void PaneStore::_loadCustomPaths()
{
    m_customPaths.clear();
    QFile f(m_workingDir.filePath(QStringLiteral("stores/custom_paths.json")));
    if (!f.open(QIODevice::ReadOnly)) return;
    const QJsonArray arr = QJsonDocument::fromJson(f.readAll()).array();
    for (const QJsonValue &v : arr) {
        QStringList path;
        for (const QJsonValue &s : v.toArray())
            path << s.toString();
        if (!path.isEmpty()) m_customPaths.append(path);
    }
}

void PaneStore::_saveCustomPaths()
{
    QJsonArray arr;
    for (const QStringList &path : std::as_const(m_customPaths)) {
        QJsonArray pa;
        for (const QString &s : path) pa.append(s);
        arr.append(pa);
    }
    QSaveFile sf(m_workingDir.filePath(QStringLiteral("stores/custom_paths.json")));
    if (sf.open(QIODevice::WriteOnly)) {
        sf.write(QJsonDocument(arr).toJson(QJsonDocument::Compact));
        sf.commit();
    }
}

// ---------------------------------------------------------------------------
// English category names (TreeBrandCategories::ColEnglishName) — stored as
// {path:[...], name:"..."} entries rather than a flat map keyed by the
// '\x1f'-joined path, so the file stays readable/editable outside the app.
// ---------------------------------------------------------------------------

void PaneStore::_loadEnglishCategoryNames()
{
    QHash<QString, QString> names;
    QFile f(m_workingDir.filePath(QStringLiteral("stores/category_english_names.json")));
    if (f.open(QIODevice::ReadOnly)) {
        const QJsonArray arr = QJsonDocument::fromJson(f.readAll()).array();
        for (const QJsonValue &v : arr) {
            const QJsonObject obj = v.toObject();
            QStringList path;
            for (const QJsonValue &s : obj.value(QStringLiteral("path")).toArray())
                path << s.toString();
            const QString name = obj.value(QStringLiteral("name")).toString();
            if (!path.isEmpty() && !name.isEmpty())
                names.insert(path.join(QLatin1Char('\x1f')), name);
        }
    }
    m_treeModel->setEnglishNames(names);
}

void PaneStore::_saveEnglishCategoryNames()
{
    QJsonArray arr;
    const QHash<QString, QString> names = m_treeModel->englishNames();
    for (auto it = names.cbegin(); it != names.cend(); ++it) {
        if (it.value().isEmpty()) continue;
        QJsonObject obj;
        QJsonArray pathArr;
        for (const QString &part : it.key().split(QLatin1Char('\x1f')))
            pathArr.append(part);
        obj[QStringLiteral("path")] = pathArr;
        obj[QStringLiteral("name")] = it.value();
        arr.append(obj);
    }
    QSaveFile sf(m_workingDir.filePath(QStringLiteral("stores/category_english_names.json")));
    if (sf.open(QIODevice::WriteOnly)) {
        sf.write(QJsonDocument(arr).toJson(QJsonDocument::Compact));
        sf.commit();
    }
}

bool PaneStore::_isCurrentNodeCustom() const
{
    const QModelIndex idx = ui->treeViewBrandCategory->currentIndex();
    if (!idx.isValid()) return false;
    QStringList path;
    QModelIndex cur = idx;
    while (cur.isValid()) {
        path.prepend(m_treeModel->nodeNameForIndex(cur));
        cur = cur.parent();
    }
    return m_customPaths.contains(path);
}

// ---------------------------------------------------------------------------
// Add / Remove category
// ---------------------------------------------------------------------------

void PaneStore::_onAddCategory()
{
    const QModelIndex current = ui->treeViewBrandCategory->currentIndex();
    if (!current.isValid() || TreeBrandCategories::depthOfIndex(current) >= 3) return;

    // New node is a child of the selected node.
    auto namePath = [&](QModelIndex idx) -> QStringList {
        QStringList parts;
        while (idx.isValid()) {
            parts.prepend(m_treeModel->nodeNameForIndex(idx));
            idx = idx.parent();
        }
        return parts;
    };

    const QStringList selectedPath = namePath(current);

    bool ok = false;
    const QString name = QInputDialog::getText(
        this, tr("Add category"),
        tr("New node name (under \"%1\"):").arg(selectedPath.last()),
        QLineEdit::Normal, {}, &ok);
    if (!ok || name.trimmed().isEmpty()) return;

    QStringList newPath = selectedPath;
    newPath << name.trimmed();

    if (m_customPaths.contains(newPath)) {
        QMessageBox::information(this, tr("Add category"),
                                 tr("A node with this name already exists at this level."));
        return;
    }

    m_customPaths.append(newPath);
    _saveCustomPaths();
    m_treeModel->setItems(m_placements.treeItems(m_items), m_customPaths);

    // Select the new node.
    std::function<QModelIndex(QModelIndex, const QStringList &, int)> findNode =
        [&](QModelIndex parent, const QStringList &path, int lvl) -> QModelIndex {
        if (lvl == static_cast<int>(path.size())) return parent;
        for (int i = 0; i < m_treeModel->rowCount(parent); ++i) {
            const QModelIndex child = m_treeModel->index(i, 0, parent);
            if (m_treeModel->nodeNameForIndex(child) == path[lvl])
                return findNode(child, path, lvl + 1);
        }
        return {};
    };
    const QModelIndex newNode = findNode({}, newPath, 0);
    if (newNode.isValid()) {
        ui->treeViewBrandCategory->expand(newNode.parent());
        ui->treeViewBrandCategory->setCurrentIndex(newNode);
    }
}

void PaneStore::_onRemoveCategory()
{
    if (!_isCurrentNodeCustom()) return;

    const QModelIndex current = ui->treeViewBrandCategory->currentIndex();
    auto namePath = [&](QModelIndex idx) -> QStringList {
        QStringList parts;
        while (idx.isValid()) {
            parts.prepend(m_treeModel->nodeNameForIndex(idx));
            idx = idx.parent();
        }
        return parts;
    };
    const QStringList path = namePath(current);

    const QStringList asinsInNode = m_treeModel->asinsForIndex(current);

    QString msg = asinsInNode.isEmpty()
        ? tr("Remove custom category \"%1\"?").arg(path.last())
        : tr("Remove custom category \"%1\"?\n"
             "%2 ASIN(s): original placements will be reassigned to \"(unknown)\"; "
             "duplicate placements will be removed.")
          .arg(path.last()).arg(asinsInNode.size());

    if (QMessageBox::question(this, tr("Remove category"), msg,
                              QMessageBox::Yes | QMessageBox::Cancel) != QMessageBox::Yes)
        return;

    m_placements.removeCategory(m_items, _rawPath(path));
    m_asinToItem.clear();
    for (const auto &item : std::as_const(m_items)) m_asinToItem.insert(item.asin, item);
    _saveToDisk(_marketplaceId(), m_items);
    auto names = m_treeModel->englishNames();
    for (auto it = names.begin(); it != names.end();) {
        if (StorePlacements::within(it.key().split(QLatin1Char('\x1f')), path)) it = names.erase(it);
        else ++it;
    }
    m_treeModel->setEnglishNames(names);
    _saveEnglishCategoryNames();
    for (auto it = m_nodeOrders.begin(); it != m_nodeOrders.end();) {
        if (StorePlacements::within(it.key().split(QLatin1Char('\x1f')), path)) it = m_nodeOrders.erase(it);
        else ++it;
    }
    _saveOrder();

    // Remove the path and any child custom paths under it.
    m_customPaths.removeIf([&](const QStringList &p) {
        if (p.size() < path.size()) return false;
        return p.mid(0, path.size()) == path;
    });
    _saveCustomPaths();
    m_treeModel->removeSubtree(current.siblingAtColumn(0));
    _refreshAfterProductAction();
}

QList<int> PaneStore::_selectedTableRows() const
{
    if (!ui || !ui->tableViewAsins || !ui->tableViewAsins->selectionModel())
        return {};
    QSet<int> rows;
    for (const QModelIndex &idx : ui->tableViewAsins->selectionModel()->selectedIndexes())
        rows.insert(idx.row());
    QList<int> sorted(rows.cbegin(), rows.cend());
    std::sort(sorted.begin(), sorted.end());
    return sorted;
}

void PaneStore::_onCopyAsins()
{
    // One ASIN per selected row — each row already represents one (product,color)
    // group, so copying its representative ASIN is exactly "one per color/design".
    // Do NOT expand to the full group here (unlike Move/Remove): that would paste
    // every sibling size too, which is not what this button is for.
    QStringList asins;
    for (int row : _selectedTableRows())
        asins << m_storeModel->data(
            m_storeModel->index(row, TableStoreAsin::ColAsin)).toString();

    QGuiApplication::clipboard()->setText(asins.join(QLatin1Char(',')));
}

// ---------------------------------------------------------------------------
// Each category keeps its own order, even when products appear in several nodes.
// ---------------------------------------------------------------------------
void PaneStore::_syncSavedOrderFromVisibleRows()
{
    QStringList order;
    for (const auto &row : m_storeModel->rows())
        order.append(TreeBrandCategories::colorGroupKey(m_asinToItem.value(row.asin)));
    m_nodeOrders[_currentNodePath().join(QLatin1Char('\x1f'))] = order;
    _saveOrder();
}

void PaneStore::_onMoveToTop()
{
    const QList<int> sel = _selectedTableRows();
    if (sel.isEmpty()) return;
    QList<QPersistentModelIndex> selected;
    for (int row : sel)
        selected.append(m_storeModel->index(row, 0));
    // Move from last to first so the selected products retain their order.
    bool moved = false;
    for (auto it = selected.crbegin(); it != selected.crend(); ++it)
        moved = m_storeModel->moveRowToTop(it->row()) || moved;
    if (!moved) return;

    _syncSavedOrderFromVisibleRows();

    auto *selection = ui->tableViewAsins->selectionModel();
    selection->select(QItemSelection(m_storeModel->index(0, 0),
                                    m_storeModel->index(sel.size() - 1, 0)),
                      QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    selection->setCurrentIndex(m_storeModel->index(0, 0), QItemSelectionModel::NoUpdate);
}

void PaneStore::_onMoveUp()
{
    const QList<int> sel = _selectedTableRows();
    if (sel.isEmpty()) return;
    const int row = sel.first();
    if (!m_storeModel->moveRowUp(row)) return;

    _syncSavedOrderFromVisibleRows();

    // Keep selection on the moved row
    ui->tableViewAsins->selectionModel()->setCurrentIndex(
        m_storeModel->index(row - 1, 0), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
}

void PaneStore::_onMoveDown()
{
    const QList<int> sel = _selectedTableRows();
    if (sel.isEmpty()) return;
    const int row = sel.first();
    if (!m_storeModel->moveRowDown(row)) return;

    _syncSavedOrderFromVisibleRows();

    ui->tableViewAsins->selectionModel()->setCurrentIndex(
        m_storeModel->index(row + 1, 0), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
}

void PaneStore::_onMoveToBottom()
{
    const QList<int> sel = _selectedTableRows();
    if (sel.isEmpty()) return;
    QList<QPersistentModelIndex> selected;
    for (int row : sel)
        selected.append(m_storeModel->index(row, 0));
    // Persistent indexes follow the remaining products as earlier rows move.
    bool moved = false;
    for (const auto &index : selected)
        moved = m_storeModel->moveRowToBottom(index.row()) || moved;
    if (!moved) return;

    _syncSavedOrderFromVisibleRows();

    auto *selection = ui->tableViewAsins->selectionModel();
    const int last = m_storeModel->rowCount() - 1;
    selection->select(QItemSelection(m_storeModel->index(last - sel.size() + 1, 0),
                                    m_storeModel->index(last, 0)),
                      QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    selection->setCurrentIndex(m_storeModel->index(last, 0), QItemSelectionModel::NoUpdate);
}

// ---------------------------------------------------------------------------
// _onRetrieve — coroutine: fetch all SKUs then per-SKU attributes
// ---------------------------------------------------------------------------

QCoro::Task<void> PaneStore::_onRetrieve()
{
    const QString marketplaceId = _marketplaceId();

    auto *progressDlg = new QDialog(parentWidget());
    progressDlg->setAttribute(Qt::WA_DeleteOnClose);
    progressDlg->setWindowTitle(tr("Retrieving store data… [%1]").arg(marketplaceId));
    progressDlg->resize(560, 400);
    auto *pLayout = new QVBoxLayout(progressDlg);

    auto *statusLabel = new QLabel(tr("Starting…"), progressDlg);
    QFont boldFont = statusLabel->font(); boldFont.setBold(true);
    statusLabel->setFont(boldFont);
    pLayout->addWidget(statusLabel);

    auto *progressBar = new QProgressBar(progressDlg);
    progressBar->setRange(0, 0);
    pLayout->addWidget(progressBar);

    auto *logEdit = new QTextEdit(progressDlg);
    logEdit->setReadOnly(true);
    logEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    pLayout->addWidget(logEdit);

    auto *btnLayout = new QHBoxLayout();
    auto *copyBtn   = new QPushButton(tr("Copy log"), progressDlg);
    btnLayout->addWidget(copyBtn);
    btnLayout->addStretch();
    auto *closeBtns = new QDialogButtonBox(QDialogButtonBox::Close, progressDlg);
    QPushButton *closeBtn = closeBtns->button(QDialogButtonBox::Close);
    if (closeBtn) closeBtn->setEnabled(false);
    btnLayout->addWidget(closeBtns);
    pLayout->addLayout(btnLayout);

    QPointer<QLabel>       statusLabelPtr(statusLabel);
    QPointer<QProgressBar> progressBarPtr(progressBar);
    QPointer<QTextEdit>    logEditPtr(logEdit);
    QPointer<QPushButton>  closeBtnPtr(closeBtn);

    auto appendLog = [logEditPtr](const QString &line) {
        if (!logEditPtr) return;
        const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
        logEditPtr->append(QStringLiteral("[%1] %2").arg(ts, line));
    };
    connect(copyBtn, &QPushButton::clicked, progressDlg, [logEditPtr]() {
        if (logEditPtr) QGuiApplication::clipboard()->setText(logEditPtr->toPlainText());
    });
    connect(closeBtns, &QDialogButtonBox::rejected, progressDlg, &QDialog::close);

    progressDlg->show();
    setEnabled(false);

    // Keep the primary catalog/cache, but discover NA and JP listings separately.
    // Each ASIN has one canonical item, even when countries use different SKUs.
    QStringList discoveryMpIds{marketplaceId};
    for (const QString &country : {QStringLiteral("US"), QStringLiteral("CA"), QStringLiteral("JP")}) {
        const QString id = AmazonMarketplace::forCountryCode(country)->marketplaceId();
        if (!discoveryMpIds.contains(id)) discoveryMpIds.append(id);
    }
    struct ListingSource {
        QString marketplaceId;
        QString sku;
        int inventory;
    };
    QHash<QString, QList<ListingSource>> asinSources;
    QStringList asins;
    bool incomplete = false;
    for (const QString &sourceMpId : std::as_const(discoveryMpIds)) {
        if (!_catalogApi()->isConfiguredForMarketplace(sourceMpId)) {
            appendLog(tr("⚠ Skipping %1: regional credentials are not configured.").arg(sourceMpId));
            incomplete = true;
            continue;
        }
        appendLog(tr("Fetching merchant listings report for %1…").arg(sourceMpId));
        if (statusLabelPtr) statusLabelPtr->setText(tr("Fetching SKU list: %1…").arg(sourceMpId));
        QHash<QString, QString> reportSkus;
        QHash<QString, int> reportInventory;
        _catalogApi()->clearLastError();
        co_await _catalogApi()->fetchAllSkusViaReport(sourceMpId, &reportSkus, &reportInventory);
        if (!_catalogApi()->lastError().isEmpty()) {
            appendLog(tr("⚠ Report failed for %1: %2").arg(sourceMpId, _catalogApi()->lastError()));
            incomplete = true;
            continue;
        }
        QStringList reportAsins = reportSkus.keys();
        reportAsins.sort();
        for (const QString &asin : std::as_const(reportAsins)) {
            if (!asinSources.contains(asin)) asins.append(asin);
            asinSources[asin].append({sourceMpId, reportSkus.value(asin), reportInventory.value(asin)});
        }
        appendLog(tr("%1: %2 listings; %3 unique ASINs so far.")
                  .arg(sourceMpId).arg(reportSkus.size()).arg(asins.size()));
    }

    if (asins.isEmpty()) {
        appendLog(tr("⚠ No listings retrieved. The saved catalog has been kept."));
        if (statusLabelPtr) statusLabelPtr->setText(tr("Failed — no listings found."));
        if (closeBtnPtr)    closeBtnPtr->setEnabled(true);
        setEnabled(true);
        co_return;
    }

    const int total = asins.size();
    appendLog(tr("Found %1 listing(s). Fetching attributes…").arg(total));
    if (progressBarPtr) { progressBarPtr->setRange(0, total); progressBarPtr->setValue(0); }

    QList<AmazonCatalogApi::StoreItem> items;
    items.reserve(total);
    int emptyBrandCount = 0;
    int parentCount = 0;

    for (int i = 0; i < asins.size(); ++i) {
        const QString &asin = asins.at(i);
        const AmazonCatalogApi::StoreItem prev = m_asinToItem.value(asin);
        auto sources = asinSources.value(asin);
        // Keep the existing SKU when it is still present, so saved grouping/order
        // remains stable when an ASIN first becomes available in another country.
        const auto previousSource = std::find_if(sources.begin(), sources.end(), [&](const auto &source) {
            return source.sku == prev.sku;
        });
        if (previousSource != sources.end()) std::rotate(sources.begin(), previousSource, previousSource + 1);
        AmazonCatalogApi::StoreItem item;
        item.asin      = asin;
        // Report membership is also evidence of availability, across regions.
        for (const auto &source : std::as_const(sources))
            item.existsInMarketplaces.insert(source.marketplaceId);
        item.sku = sources.first().sku;
        // Do not sum quantities: US/CA reports can describe shared stock.
        item.inventory = sources.first().inventory;
        for (const auto &source : std::as_const(sources)) {
            QStringList sameRegionMpIds;
            if (const auto *mp = AmazonMarketplace::forMarketplaceId(source.marketplaceId)) {
                for (const auto *rmp : AmazonMarketplace::forRegion(mp->region())) {
                    if (_catalogApi()->isConfiguredForMarketplace(rmp->marketplaceId()))
                        sameRegionMpIds.append(rmp->marketplaceId());
                }
            }
            co_await _catalogApi()->fetchListingAttributes(source.marketplaceId, source.sku, &item, sameRegionMpIds);
            if (item.isParent || !item.title.isEmpty() || !item.brand.isEmpty() || !item.category.isEmpty())
                break;
        }
        const bool attributesMissing = item.brand.isEmpty() && item.category.isEmpty() && item.title.isEmpty();
        if (incomplete) item.existsInMarketplaces.unite(prev.existsInMarketplaces);

        // If the user manually moved this item, keep their placement regardless of what
        // the API returns — only update fields that don't affect tree position.
        if (prev.manuallyMoved) {
            item.brand         = prev.brand;
            item.category      = prev.category;
            item.gender        = prev.gender;
            item.age           = prev.age;
            item.manuallyMoved = true;
        }

        // If the whole call came back empty (API error / rate-limit), restore all
        // previously-cached fields so the item stays correctly categorised.
        if (attributesMissing) {
            if (!prev.asin.isEmpty()) {
                ++emptyBrandCount;
                item.brand    = prev.brand;
                item.category = prev.category;
                item.gender   = prev.gender;
                item.age      = prev.age;
                item.color    = prev.color;
                item.sizeValue = prev.sizeValue;
                item.title    = prev.title;
                item.mainImageUrl = prev.mainImageUrl;
                item.createdDate  = prev.createdDate;
                item.existsInMarketplaces.unite(prev.existsInMarketplaces);
                if (emptyBrandCount <= 5)
                    appendLog(tr("  ⚠ [%1/%2] %3 — API returned nothing, kept cached data (brand=%4)")
                              .arg(i + 1).arg(total).arg(item.sku, item.brand));
            }
        } else if (!item.manuallyMoved && item.brand.isEmpty()) {
            // Brand alone missing — partial API response.
            ++emptyBrandCount;
            if (!prev.brand.isEmpty())
                item.brand = prev.brand;
            if (emptyBrandCount <= 5)
                appendLog(tr("  ⚠ [%1/%2] %3 — brand empty from API (title=%4, kept prev=%5)")
                          .arg(i + 1).arg(total).arg(item.sku, item.title, item.brand));
        }

        if (progressBarPtr) progressBarPtr->setValue(i + 1);
        if (statusLabelPtr)
            statusLabelPtr->setText(tr("[%1/%2] %3").arg(i + 1).arg(total).arg(item.sku));
        if ((i + 1) % 20 == 0 || (i + 1) == total)
            appendLog(tr("[%1/%2] %3 — brand=%4 category=%5 gender=%6 color=%7 parent=%8")
                      .arg(i + 1).arg(total)
                      .arg(item.sku, item.brand, item.category, item.gender, item.color)
                      .arg(item.isParent ? QStringLiteral("yes") : QStringLiteral("no")));
        if (item.isParent) {
            ++parentCount;
            continue; // variation parents have no color/size — skip them
        }
        if (item.color.isEmpty())
            appendLog(tr("  ⚠ [%1/%2] %3 (ASIN %4) — color empty, title: %5")
                      .arg(i + 1).arg(total).arg(item.sku, item.asin, item.title));

        items.append(item);

        if (i + 1 < total) {
            QTimer pause; pause.setSingleShot(true); pause.start(200);
            co_await qCoro(&pause).waitForTimeout();
        }
    }

    appendLog(tr("Skipped %1 variation parent(s), kept %2 child listing(s).")
              .arg(parentCount).arg(total - parentCount));
    if (emptyBrandCount > 0)
        appendLog(tr("⚠ %1/%2 item(s) had empty brand — possible API error or rate limit.")
                  .arg(emptyBrandCount).arg(total));

    if (incomplete) {
        int retained = 0;
        for (const auto &previous : std::as_const(m_items)) {
            if (!asinSources.contains(previous.asin)) {
                items.append(previous);
                ++retained;
            }
        }
        appendLog(tr("⚠ Retrieval was incomplete; retained %1 additional cached product(s).").arg(retained));
    }
    _applyItems(items);
    // Invalidate stale disk thumbnails so _loadImages always re-downloads fresh images
    // after a retrieve (avoids serving a wrong cached thumb for a newly-fetched ASIN).
    for (const auto &item : std::as_const(items)) {
        m_asinToPixmap.remove(item.asin);
        m_asinToSizingImagePath.remove(item.asin);
        m_asinToThumbImagePath.remove(item.asin);
    }
    _saveToDisk(marketplaceId, m_items);
    appendLog(tr("Saved %1 item(s) to stores/%2.json.").arg(m_items.size()).arg(marketplaceId));

    if (statusLabelPtr) statusLabelPtr->setText(incomplete ? tr("Done with warnings — some marketplaces were unavailable.") : tr("Done."));
    if (closeBtnPtr)    closeBtnPtr->setEnabled(true);
    setEnabled(true);
}

// ---------------------------------------------------------------------------
// _buildTable — build color-grouped rows from the given ASIN list, apply
// saved order (new items first), and populate the table synchronously.
// ---------------------------------------------------------------------------

void PaneStore::_buildTable(const QStringList &asins)
{
    // Choose a representative within each group; this must never change its
    // membership or the stable group keys used by saved ordering and removal.
    auto extractSizeInt = [](const QString &raw) -> int {
        static const QRegularExpression re(QStringLiteral(R"(\b(\d+)\b)"));
        const auto m = re.match(raw);
        return m.hasMatch() ? m.captured(1).toInt() : 0;
    };
    auto shoeSize = [](const AmazonCatalogApi::StoreItem &item) -> double {
        // Catalog sizeValue can be UK/US (e.g. 10 for a SKU ending in EU 45).
        // Prefer an explicit EU-sized SKU suffix over that regional value.
        static const QRegularExpression skuSize(
            QStringLiteral(R"([-_](?:EU[-_ ]?)?((?:[34]\d|50)(?:[.,]\d+)?)$)"),
            QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression rawSize(
            QStringLiteral(R"(^(?:EU[- ]*)?((?:[34]\d|50)(?:[.,]\d+)?)(?:\s*EU)?$)"),
            QRegularExpression::CaseInsensitiveOption);
        // Opaque dropship SKUs often have no catalog size, but their title ends
        // in e.g. "(Black, EU-45)". Do not mistake heel heights for shoe sizes.
        static const QRegularExpression titleSize(
            QStringLiteral(R"([,(]\s*(?:EU[- ]*)?((?:[34]\d|50)(?:[.,]\d+)?)\s*\)\s*$)"),
            QRegularExpression::CaseInsensitiveOption);
        for (const auto &match : {skuSize.match(item.sku),
                                  rawSize.match(item.sizeValue.trimmed()),
                                  titleSize.match(item.title)}) {
            if (match.hasMatch()) return match.captured(1).replace(',', '.').toDouble();
        }
        return 0;
    };

    // Grouping key: shared with TreeBrandCategories (whose tree counts must match
    // these table rows) and with _buildAsinGroups() (Move/Remove/Duplicate) —
    // see TreeBrandCategories::colorGroupKey for why color alone isn't enough.
    QHash<QString, QStringList> colorGroups;
    QStringList colorOrder;
    for (const QString &asin : std::as_const(asins)) {
        const AmazonCatalogApi::StoreItem &it = m_asinToItem.value(asin);
        const QString key = TreeBrandCategories::colorGroupKey(it);
        if (!colorGroups.contains(key)) colorOrder.append(key);
        colorGroups[key].append(asin);
    }

    const QStringList currentScope = _rawPath(_currentNodePath());
    // Build raw rows (one per color group)
    QList<TableStoreAsin::Row> unsortedRows;
    unsortedRows.reserve(colorGroups.size());

    for (const QString &colorKey : std::as_const(colorOrder)) {
        const QStringList &group = colorGroups.value(colorKey);
        if (group.isEmpty()) continue;

        const AmazonCatalogApi::StoreItem &first = m_asinToItem.value(group.first());
        const QString catUp = first.category.toUpper();
        const bool isShoes  = catUp.contains(QLatin1String("SHOE"))
                           || catUp.contains(QLatin1String("BOOT"))
                           || catUp.contains(QLatin1String("SANDAL"))
                           || catUp.contains(QLatin1String("FOOTWEAR"))
                           || catUp.contains(QLatin1String("HEEL"))
                           || catUp.contains(QLatin1String("PUMP"))
                           || catUp.contains(QLatin1String("SNEAKER"))
                           || catUp.contains(QLatin1String("PLATFORM"));
        const QString genLo = first.gender.toLower();
        const bool isWomen  = !isShoes
                           && (genLo.contains(QLatin1String("female"))
                            || genLo.contains(QLatin1String("women")));

        QStringList candidates;
        for (const QString &asin : group) {
            const auto &item = m_asinToItem.value(asin);
            if (m_stockAvailableBySkuLower.value(item.sku.toLower(), -1) > 0)
                candidates.append(asin);
        }
        if (candidates.isEmpty()) candidates = group;

        auto findSize = [&](int target) -> QString {
            for (const QString &a : candidates) {
                const auto &item = m_asinToItem.value(a);
                if ((isShoes ? shoeSize(item) : extractSizeInt(item.sizeValue)) == target)
                    return a;
            }
            return {};
        };

        QString picked;
        if (isShoes) {
            picked = findSize(45);
            if (picked.isEmpty()) picked = findSize(44);
            if (picked.isEmpty()) picked = findSize(39);
        } else if (isWomen) {
            picked = findSize(38);
            if (picked.isEmpty()) {
                int smallest = INT_MAX;
                for (const QString &a : candidates) {
                    const int n = extractSizeInt(m_asinToItem.value(a).sizeValue);
                    if (n > 0 && n < smallest) { smallest = n; picked = a; }
                }
            }
        }
        if (picked.isEmpty()) picked = candidates.first();

        const AmazonCatalogApi::StoreItem &si = m_asinToItem.value(picked);

        TableStoreAsin::Row row;
        row.asin                  = picked;
        row.title                 = si.title;
        row.duplicate = std::all_of(group.cbegin(), group.cend(), [&](const QString &asin) {
            return m_placements.isDuplicate(m_asinToItem.value(asin), currentScope);
        });
        row.image                 = _pixmapForAsin(picked);
        row.createdDate           = si.createdDate;
        if (!row.createdDate.isValid()) {
            for (const QString &asin : group) {
                const auto &it = m_asinToItem.value(asin);
                if (it.createdDate.isValid()) {
                    row.createdDate = it.createdDate;
                    break;
                }
            }
        }
        row.existsInMarketplaces  = si.existsInMarketplaces;

        int available = -1, sales90 = -1;
        _aggregateStock(group, &available, &sales90);
        const auto sales = m_sales.total(group);
        row.salesYear      = sales.units;
        row.salesComplete  = sales.complete;
        row.stockDays      = estimatedDaysOfSupply(available, sales90, 90);
        row.stockAvailable = available;
        row.recommended4mo = recommendedInventoryForDays(sales90, 90, kFourMonthCoverageDays);

        unsortedRows.append(row);
    }

    const QStringList savedOrder = _orderForCurrentNode();
    // Apply saved order: new rows (not in savedOrder) go first, then known order.
    // Matched by the stable (product,color) group key, not the representative
    // ASIN, which can change with category/gender size-picking heuristics.
    const QSet<QString> savedSet(savedOrder.cbegin(), savedOrder.cend());
    QList<TableStoreAsin::Row> newRows, orderedRows;
    newRows.reserve(unsortedRows.size());
    orderedRows.resize(savedOrder.size()); // slots, some may stay default-constructed

    QHash<QString, int> savedPos;
    for (int i = 0; i < savedOrder.size(); ++i)
        savedPos.insert(savedOrder.at(i), i);

    for (const TableStoreAsin::Row &r : std::as_const(unsortedRows)) {
        const QString key = TreeBrandCategories::colorGroupKey(m_asinToItem.value(r.asin));
        if (savedSet.contains(key))
            orderedRows[savedPos.value(key)] = r;
        else
            newRows.append(r);
    }
    // Remove placeholder slots that have no matching row (ASIN was removed after last order save)
    QList<TableStoreAsin::Row> finalRows = newRows;
    for (const TableStoreAsin::Row &r : std::as_const(orderedRows))
        if (!r.asin.isEmpty())
            finalRows.append(r);

    m_storeModel->setRows(finalRows);

    // Size once when products first appear; subsequent rebuilds keep the widths
    // chosen by dragging or double-clicking the column header boundaries.
    if (!m_tableColumnsInitialized && !finalRows.isEmpty()) {
        ui->tableViewAsins->resizeColumnsToContents();
        ui->tableViewAsins->setColumnWidth(TableStoreAsin::ColImage, 58);
        ui->tableViewAsins->setColumnWidth(TableStoreAsin::ColTitle,
            qBound(240, ui->tableViewAsins->columnWidth(TableStoreAsin::ColTitle), 600));
        m_tableColumnsInitialized = true;
    }

    // Kick off async image loading for ASINs without cached images
    QStringList needImages;
    for (const TableStoreAsin::Row &r : std::as_const(finalRows))
        if (r.image.isNull() && !m_asinToItem.value(r.asin).mainImageUrl.isEmpty())
            needImages.append(r.asin);
    if (!needImages.isEmpty())
        m_imageTask = _loadImages(needImages);
}

// ---------------------------------------------------------------------------
// Sales/stock cache — mirrors PaneMarketplaces' AmazonCache convention (24h
// TTL, partial refetch of whatever's missing/failed) under its own key prefix
// so the two caches never collide (PaneMarketplaces' universe is target-store
// SKUs; this one is the catalog SKUs currently visible in the Store tab).
// ---------------------------------------------------------------------------

void PaneStore::_aggregateStock(const QStringList &groupAsins,
                                 int *availableOut, int *sales90Out) const
{
    int available = -1, sales90 = -1;
    QSet<QString> seenSkus;
    for (const QString &asin : groupAsins) {
        const QString sku = m_asinToItem.value(asin).sku.toLower();
        if (sku.isEmpty() || seenSkus.contains(sku)) continue;
        seenSkus.insert(sku);

        const int a = m_stockAvailableBySkuLower.value(sku, -1);
        if (a >= 0) available = (available < 0 ? 0 : available) + a;
        const int s90 = m_stockSales90BySkuLower.value(sku, -1);
        if (s90 >= 0) sales90 = (sales90 < 0 ? 0 : sales90) + s90;
    }
    if (availableOut) *availableOut = available;
    if (sales90Out)   *sales90Out   = sales90;
}

void PaneStore::_loadStockCache()
{
    auto s = WorkingDirectoryManager::instance()->settings();
    m_stockCacheTimestampUtc = s->value(QStringLiteral("PaneStoreStockCache/timestamp")).toLongLong();

    auto loadIntMap = [&](const QString &key, QHash<QString, int> *out) {
        out->clear();
        const QJsonObject obj = QJsonDocument::fromJson(
            s->value(key).toString().toUtf8()).object();
        for (auto it = obj.begin(); it != obj.end(); ++it)
            out->insert(it.key(), it.value().toInt(-1));
    };
    loadIntMap(QStringLiteral("PaneStoreStockCache/available"), &m_stockAvailableBySkuLower);
    loadIntMap(QStringLiteral("PaneStoreStockCache/sales90"),   &m_stockSales90BySkuLower);
}

void PaneStore::_saveStockCache() const
{
    auto s = WorkingDirectoryManager::instance()->settings();
    s->setValue(QStringLiteral("PaneStoreStockCache/timestamp"), m_stockCacheTimestampUtc);

    auto saveIntMap = [&](const QString &key, const QHash<QString, int> &map) {
        QJsonObject obj;
        for (auto it = map.begin(); it != map.end(); ++it)
            obj.insert(it.key(), it.value());
        s->setValue(key, QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact)));
    };
    saveIntMap(QStringLiteral("PaneStoreStockCache/available"), m_stockAvailableBySkuLower);
    saveIntMap(QStringLiteral("PaneStoreStockCache/sales90"),   m_stockSales90BySkuLower);
}

// ---------------------------------------------------------------------------
// _onRefreshSalesStock — global annual sales, followed by source-specific
// inventory and 90-day demand. Global sales must not drive EU stock coverage.
// Fetches Amazon FBA qty + 90d sales for every SKU
// in the currently selected tree node, via the same AbstractInventorySource
// abstraction PaneMarketplaces uses (so "days of supply" here can never
// silently disagree with the number driving the Temu sync there — both call
// estimatedDaysOfSupply() in MarketplaceTypes.h). Scoped to the current
// selection rather than the whole catalog: fetchSalesUnits is one Orders-API
// call per SKU, too slow/rate-limited to run against thousands of ASINs.
// ---------------------------------------------------------------------------

QCoro::Task<void> PaneStore::_onRefreshSalesStock()
{
    const QModelIndex treeIdx = ui->treeViewBrandCategory->currentIndex();
    const QStringList asins   = m_treeModel->asinsForIndex(treeIdx);
    if (asins.isEmpty()) {
        QMessageBox::information(this, tr("Refresh sales & stock"),
            tr("Select a node in the Brand/Category tree first — refresh is scoped "
               "to what's currently shown (fetching sales for the whole catalog would "
               "be far too slow)."));
        co_return;
    }

    QStringList skus;
    QSet<QString> seenLower;
    for (const QString &asin : asins) {
        const QString sku = m_asinToItem.value(asin).sku;
        if (sku.isEmpty() || seenLower.contains(sku.toLower())) continue;
        seenLower.insert(sku.toLower());
        skus << sku;
    }
    if (skus.isEmpty()) co_return;

    QPointer<PaneStore> self(this);
    co_await _refreshSales(false);
    if (!self || (m_salesCancelled && *m_salesCancelled)) co_return;

    auto *progressDlg = new QDialog(parentWidget());
    progressDlg->setAttribute(Qt::WA_DeleteOnClose);
    progressDlg->setWindowTitle(tr("Refreshing sales & stock…"));
    progressDlg->resize(560, 400);
    auto *pLayout = new QVBoxLayout(progressDlg);

    auto *statusLabel = new QLabel(tr("Starting…"), progressDlg);
    QFont boldFont = statusLabel->font(); boldFont.setBold(true);
    statusLabel->setFont(boldFont);
    pLayout->addWidget(statusLabel);

    auto *progressBar = new QProgressBar(progressDlg);
    progressBar->setRange(0, skus.size());
    pLayout->addWidget(progressBar);

    auto *logEdit = new QTextEdit(progressDlg);
    logEdit->setReadOnly(true);
    logEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    pLayout->addWidget(logEdit);

    auto *closeBtns = new QDialogButtonBox(QDialogButtonBox::Close, progressDlg);
    QPushButton *closeBtn = closeBtns->button(QDialogButtonBox::Close);
    if (closeBtn) closeBtn->setEnabled(false);
    pLayout->addWidget(closeBtns);

    QPointer<QLabel>       statusLabelPtr(statusLabel);
    QPointer<QProgressBar> progressBarPtr(progressBar);
    QPointer<QTextEdit>    logEditPtr(logEdit);
    QPointer<QPushButton>  closeBtnPtr(closeBtn);
    QPointer<QDialog>      dlgPtr(progressDlg);

    auto appendLog = [logEditPtr](const QString &line) {
        if (!logEditPtr) return;
        const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
        logEditPtr->append(QStringLiteral("[%1] %2").arg(ts, line));
    };
    connect(closeBtns, &QDialogButtonBox::rejected, progressDlg, &QDialog::close);
    progressDlg->show();
    setEnabled(false);

    std::unique_ptr<AbstractInventorySource> source(
        AbstractInventorySourceFactory::createSourceById(
            WorkingDirectoryManager::instance()->settings().data(),
            AmazonFbaInventorySource::ID));

    if (!source) {
        appendLog(tr("✗ No fulfillment source configured — check API credentials in Settings."));
        if (statusLabelPtr) statusLabelPtr->setText(tr("Failed — no source configured."));
        if (closeBtnPtr)    closeBtnPtr->setEnabled(true);
        setEnabled(true);
        co_return;
    }

    // 24h TTL on the whole cache, like PaneMarketplaces' AmazonCache: once stale,
    // every SKU is treated as missing and re-fetched.
    const qint64 nowUtc = QDateTime::currentDateTimeUtc().toSecsSinceEpoch();
    const bool cacheStale = (nowUtc - m_stockCacheTimestampUtc) > 24 * 3600;

    appendLog(tr("→ %1: fetching inventory for %2 SKU(s)").arg(source->displayName()).arg(skus.size()));
    if (statusLabelPtr) statusLabelPtr->setText(tr("Fetching inventory…"));
    QList<StockRecord> records;
    co_await source->fetchAllInventory(skus, &records, appendLog);
    if (!dlgPtr) { setEnabled(true); co_return; }

    for (const StockRecord &r : std::as_const(records))
        m_stockAvailableBySkuLower.insert(r.sku.toLower(), r.available);

    for (int i = 0; i < skus.size(); ++i) {
        if (!dlgPtr) { setEnabled(true); co_return; }
        const QString sku      = skus.at(i);
        const QString skuLower = sku.toLower();
        if (progressBarPtr) progressBarPtr->setValue(i + 1);

        const bool needSales90  = cacheStale || m_stockSales90BySkuLower.value(skuLower, -1) < 0;
        if (!needSales90) continue;

        if (statusLabelPtr)
            statusLabelPtr->setText(tr("SKU %1/%2: %3 — fetching sales…").arg(i + 1).arg(skus.size()).arg(sku));

        if (needSales90) {
            int units = -1;
            co_await source->fetchSalesUnits(sku, 90, &units);
            if (!dlgPtr) { setEnabled(true); co_return; }
            m_stockSales90BySkuLower.insert(skuLower, units);
        }
        appendLog(tr("  %1: inventory-source sales (90d)=%2").arg(sku)
                  .arg(m_stockSales90BySkuLower.value(skuLower, -1)));
    }

    m_stockCacheTimestampUtc = nowUtc;
    _saveStockCache();

    _updateTableForCurrentSelection();

    appendLog(tr("Done."));
    if (statusLabelPtr) statusLabelPtr->setText(tr("Done."));
    if (closeBtnPtr)    closeBtnPtr->setEnabled(true);
    setEnabled(true);
}

// ---------------------------------------------------------------------------
// _onSortBySales — reorders the currently visible node's rows by Sales (12mo),
// highest first, and persists it as the manual display order (same mechanism
// as drag/move-up-down) so it sticks and feeds the storefront ordering.
// Rows with no fetched sales data (-1) sort last, not first.
// ---------------------------------------------------------------------------

void PaneStore::_onSortBySales()
{
    if (m_storeModel->rowCount() == 0) return;
    m_salesTask = _refreshSales(true);
}

QList<QStringList> PaneStore::_salesRegions()
{
    QList<QStringList> result;
    const QStringList lwaOrder = {
        QStringLiteral("EU"), QStringLiteral("AE"), QStringLiteral("SA"),
        QStringLiteral("NA"), QStringLiteral("JP"),
    };
    QHash<QString, QStringList> grouped;
    for (const auto &mp : AmazonMarketplace::all()) {
        if (_catalogApi()->isConfiguredForMarketplace(mp.marketplaceId()))
            grouped[AmazonCatalogApi::lwaRegionForMarketplace(mp.marketplaceId())].append(mp.marketplaceId());
    }
    for (const QString &key : lwaOrder) {
        const QStringList ids = grouped.value(key);
        if (!ids.isEmpty())
            result.append(ids);
    }
    return result;
}

QString PaneStore::_salesScope()
{
    QStringList parts;
    for (const auto &ids : _salesRegions())
        for (const auto &id : ids) parts.append(id + ':' + _catalogApi()->sellerIdForMarketplace(id));
    parts.sort();
    return QString::fromLatin1(QCryptographicHash::hash(parts.join('|').toUtf8(), QCryptographicHash::Sha256).toHex());
}

QCoro::Task<void> PaneStore::_refreshSales(bool sortAfterwards)
{
    m_salesCancelled = std::make_shared<bool>(false);
    const auto regions = _salesRegions();
    m_sales.load(m_workingDir, _salesScope());
    bool forceRefresh = false;
    if (m_sales.total({}).complete) {
        if (m_sales.refreshSuggested()) {
            const int daysOld = int(m_sales.endTime().secsTo(QDateTime::currentDateTimeUtc()) / 86400);
            forceRefresh = QMessageBox::question(this, tr("Refresh sales data?"),
                tr("The cached sales data is %1 days old. Refresh it now?\n\n"
                   "Choose No to use the cached totals. Data older than 30 days is refreshed automatically.")
                    .arg(daysOld), QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
        }
        if (!forceRefresh) {
            _updateTableForCurrentSelection();
            if (sortAfterwards) _sortByCachedSales();
            co_return;
        }
    }
    auto *dialog = new QDialog(parentWidget());
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(tr("Counting Amazon sales — all configured countries"));
    dialog->resize(650, 400);
    auto *layout = new QVBoxLayout(dialog);
    auto *label = new QLabel(tr("Counting the last 365 days, including Middle East, Canada, US and Japan when configured…"), dialog);
    label->setWordWrap(true);
    layout->addWidget(label);
    auto *progressBar = new QProgressBar(dialog);
    progressBar->setObjectName(QStringLiteral("storeSalesProgress"));
    progressBar->setRange(0, 1);
    progressBar->setValue(0);
    progressBar->setFormat(tr("%v / %m report periods complete (%p%)"));
    layout->addWidget(progressBar);
    auto *log = new QTextEdit(dialog);
    log->setReadOnly(true);
    layout->addWidget(log);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, dialog);
    layout->addWidget(buttons);
    const auto cancelled = m_salesCancelled;
    const auto finishedConnection = connect(dialog, &QDialog::finished, dialog, [cancelled] { *cancelled = true; });
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    QPointer<QDialog> dlg(dialog);
    QPointer<QLabel> status(label);
    QPointer<QTextEdit> logPtr(log);
    QPointer<QProgressBar> progressPtr(progressBar);
    QPointer<PaneStore> self(this);
    const QDir salesDirectory = m_workingDir;
    auto sales = std::make_shared<StoreSales>(m_sales);
    // The job owns its API and cache across awaits, even if the pane is closed.
    std::unique_ptr<AmazonCatalogApi> api(_catalogApi());
    api->setParent(nullptr);
    m_catalogApi = nullptr;
    setEnabled(false);
    dialog->show();
    co_await sales->refresh(api.get(), regions, cancelled, [status, logPtr](const QString &message) {
        if (status) status->setText(message);
        if (logPtr) logPtr->append(message);
    }, [progressPtr](int completed, int total) {
        if (!progressPtr) return;
        progressPtr->setRange(0, total);
        progressPtr->setValue(completed);
    }, forceRefresh);
    if (!self) { if (dlg) dlg->close(); co_return; }
    if (!m_catalogApi) {
        m_catalogApi = api.release();
        m_catalogApi->setParent(this);
    }
    if (m_workingDir != salesDirectory) {
        if (dlg) dlg->close();
        setEnabled(true);
        co_return;
    }
    m_sales = *sales;
    _updateTableForCurrentSelection();
    if (sortAfterwards && !*cancelled) _sortByCachedSales();
    const bool complete = m_sales.total({}).complete;
    if (status) status->setText(complete ? tr("Done — sales include all configured Amazon countries.")
        : tr("Incomplete sales totals are marked with *. Retry to fetch the missing periods."));
    if (logPtr && !m_sales.error().isEmpty()) logPtr->append(m_sales.error());
    if (dlg) {
        buttons->setStandardButtons(QDialogButtonBox::Close);
        // Close after completion must not cancel a subsequent inventory refresh.
        disconnect(finishedConnection);
        if (complete) dlg->close();
    }
    setEnabled(true);
}

void PaneStore::_sortByCachedSales()
{
    QList<TableStoreAsin::Row> rows = m_storeModel->rows();
    if (rows.isEmpty()) return;

    std::stable_sort(rows.begin(), rows.end(),
                     [](const TableStoreAsin::Row &a, const TableStoreAsin::Row &b) {
        return a.salesYear > b.salesYear;
    });

    m_storeModel->setRows(rows);
    _syncSavedOrderFromVisibleRows();
}

// ---------------------------------------------------------------------------
// _onOldInBottom — moves older products (> 2 years old) with no sales and no
// inventory to the bottom of the visible category, preserving the relative
// order of all other products (stable partition), and saves the new order.
// ---------------------------------------------------------------------------

void PaneStore::_onOldInBottom()
{
    if (m_storeModel->rowCount() == 0) return;
    m_salesTask = _moveOldProductsAfterSales();
}

QCoro::Task<void> PaneStore::_moveOldProductsAfterSales()
{
    const QPointer<PaneStore> self(this);
    const QDir directory = m_workingDir;
    const QStringList path = _currentNodePath();
    co_await _refreshSales(false);
    if (!self || m_workingDir != directory || _currentNodePath() != path
        || (m_salesCancelled && *m_salesCancelled)) co_return;
    if (!m_sales.total({}).complete) {
        QMessageBox::information(this, tr("Old in bottom"),
            tr("The order has not been changed because sales totals are still incomplete.\n\n"
               "A value of 0* does not confirm zero sales. Complete the missing sales periods "
               "and try again to move older products with no sales and no inventory to the bottom."));
        co_return;
    }

    QList<TableStoreAsin::Row> rows = m_storeModel->rows();
    if (rows.isEmpty()) co_return;

    const QDate twoYearsAgo = QDate::currentDate().addYears(-2);
    auto isOldDead = [&](const TableStoreAsin::Row &r) {
        const bool isOld = r.createdDate.isValid() && r.createdDate < twoYearsAgo;
        const bool noSale = r.salesComplete && r.salesYear == 0;
        const bool noInventory = (r.stockAvailable <= 0 && r.stockDays <= 0);
        return isOld && noSale && noInventory;
    };

    std::stable_partition(rows.begin(), rows.end(),
                          [&](const TableStoreAsin::Row &r) {
        return !isOldDead(r);
    });

    m_storeModel->setRows(rows);
    _syncSavedOrderFromVisibleRows();
}

// ---------------------------------------------------------------------------
// _loadImages — async download of CDN thumbnails for ASINs lacking a cached image
// ---------------------------------------------------------------------------

QCoro::Task<void> PaneStore::_loadImages(QStringList asins)
{
    // Thumbnail URL transform: strip any existing qualifiers and add ._SL96_
    auto thumbUrl = [](const QString &url) -> QString {
        if (url.isEmpty()) return {};
        static const QRegularExpression re(
            QStringLiteral(R"(/images/I/([^./]+)(?:\.[^/]*)?\.(jpg|png|gif)$)"),
            QRegularExpression::CaseInsensitiveOption);
        const auto m = re.match(url);
        if (!m.hasMatch()) return url;
        const QString base = url.left(m.capturedStart(1));
        return base + m.captured(1) + QStringLiteral("._SL96_.") + m.captured(2);
    };

    QNetworkAccessManager nam;

    for (const QString &asin : std::as_const(asins)) {
        if (!_pixmapForAsin(asin).isNull()) continue; // already loaded

        const QString url = thumbUrl(m_asinToItem.value(asin).mainImageUrl);
        if (url.isEmpty()) continue;

        QNetworkReply *reply = nam.get(QNetworkRequest{QUrl(url)});
        co_await qCoro(reply).waitForFinished();
        const QByteArray data = reply->readAll();
        reply->deleteLater();

        if (!data.isEmpty()) {
            QPixmap px;
            if (px.loadFromData(data)) {
                const QPixmap thumb = px.scaled(
                    54, 54, Qt::KeepAspectRatio, Qt::SmoothTransformation);
                m_asinToPixmap.insert(asin, thumb);
                m_storeModel->updateImage(asin, thumb);

                // Persist for future sessions so _applyItems can reload without network.
                if (!m_workingDir.path().isEmpty()) {
                    m_workingDir.mkpath(QStringLiteral("stores/thumbs"));
                    const QString thumbPath = m_workingDir.filePath(
                        QStringLiteral("stores/thumbs/") + asin + QStringLiteral(".jpg"));
                    thumb.save(thumbPath);
                    m_asinToThumbImagePath.insert(asin, thumbPath);
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Storefront image generation
// ---------------------------------------------------------------------------

void PaneStore::_onGenStorefrontImage()
{
    // Collect representative ASINs: selected rows, else all visible rows (up to 8).
    QStringList asins;
    const QList<int> sel = _selectedTableRows();
    if (!sel.isEmpty()) {
        for (int row : sel)
            asins << m_storeModel->data(
                m_storeModel->index(row, TableStoreAsin::ColAsin)).toString();
    } else {
        const int n = qMin(m_storeModel->rowCount(), 8);
        for (int i = 0; i < n; ++i)
            asins << m_storeModel->data(
                m_storeModel->index(i, TableStoreAsin::ColAsin)).toString();
    }

    if (asins.size() < 3) {
        QMessageBox::warning(this, tr("Gen image"),
                             tr("Select at least 3 products."));
        return;
    }
    if (asins.size() > 8) {
        QMessageBox::warning(this, tr("Gen image"),
                             tr("Select at most 8 products."));
        return;
    }

    QList<AmazonCatalogApi::StoreItem> items;
    items.reserve(asins.size());
    for (const QString &asin : std::as_const(asins)) {
        items.append(m_asinToItem.value(asin));
        _pixmapForAsin(asin);
    }

    AbstractCli *cli = ui->comboBoxGenCli->currentData().value<AbstractCli *>();
    if (!cli) {
        QMessageBox::warning(this, tr("Gen image"),
                             tr("No CLI with image generation support is available."));
        return;
    }

    auto *dlg = new DialogGenStorefrontImage(m_workingDir, items, m_asinToPixmap,
                                              cli, _currentNodePath(), this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    connect(dlg, &DialogGenStorefrontImage::imageGenerated,
            this, &PaneStore::_onStorefrontImageGenerated);
    dlg->show();
}

void PaneStore::_onStorefrontImageGenerated(const QString &horizontalPath,
                                            const QString &squarePath)
{
    Q_UNUSED(horizontalPath);
    Q_UNUSED(squarePath);
    _loadStorefrontVersions();
}

void PaneStore::_loadStorefrontVersions()
{
    ui->listVersionStrip->clear();
    ui->labelImage->setText(tr("(no image)"));
    ui->labelImage->setPixmap(QPixmap());

    if (m_workingDir.path().isEmpty()) return;

    const QString jsonPath =
        m_workingDir.filePath(QStringLiteral("stores/storefront/versions.json"));
    QFile f(jsonPath);
    if (!f.open(QIODevice::ReadOnly)) return;
    const QJsonArray rawArr = QJsonDocument::fromJson(f.readAll()).array();
    f.close();

    QList<QJsonObject> versions;
    versions.reserve(rawArr.size());
    for (const QJsonValue &v : rawArr)
        versions.append(v.toObject());
    std::sort(versions.begin(), versions.end(),
              [](const QJsonObject &a, const QJsonObject &b) {
                  return a.value(QStringLiteral("ts")).toVariant().toLongLong()
                       > b.value(QStringLiteral("ts")).toVariant().toLongLong();
              });

    const QDir sfDir(m_workingDir.filePath(QStringLiteral("stores/storefront")));
    const QStringList currentPath = _currentNodePath();

    // One strip item per image file — "Both" versions produce two items.
    auto addItem = [&](const QJsonObject &obj, const QString &fname, const QString &label) {
        const qint64 ts = obj.value(QStringLiteral("ts")).toVariant().toLongLong();
        const QString dateStr =
            QDateTime::fromSecsSinceEpoch(ts).toString(QStringLiteral("MM-dd HH:mm"));
        auto *li = new QListWidgetItem(ui->listVersionStrip);
        li->setText(QStringLiteral("%1\n%2").arg(dateStr, label));
        li->setData(Qt::UserRole,     sfDir.filePath(fname));  // abs path for display
        li->setData(Qt::UserRole + 1, static_cast<qlonglong>(ts)); // ts for delete
        QPixmap px(sfDir.filePath(fname));
        if (!px.isNull())
            li->setIcon(QIcon(px.scaled(100, 60, Qt::KeepAspectRatio,
                                        Qt::SmoothTransformation)));
    };

    // An image belongs here if its stored nodePath is a prefix of (or equal to) the
    // current selection — so images generated for "female" also show for "female > Adult".
    // Images with no nodePath (generated before this feature) are shown everywhere.
    auto nodePathVisible = [](const QStringList &stored, const QStringList &current) {
        if (stored.isEmpty()) return true;
        if (current.size() < stored.size()) return false;
        for (int i = 0; i < stored.size(); ++i)
            if (current[i] != stored[i]) return false;
        return true;
    };

    for (const QJsonObject &obj : std::as_const(versions)) {
        QStringList nodePath;
        for (const QJsonValue &v : obj.value(QStringLiteral("nodePath")).toArray())
            nodePath.append(v.toString());
        if (!nodePathVisible(nodePath, currentPath)) continue;

        QString horizontal = obj.value(QStringLiteral("horizontal")).toString();
        if (horizontal.isEmpty())
            horizontal = obj.value(QStringLiteral("desktop")).toString();

        QString square = obj.value(QStringLiteral("square")).toString();
        if (square.isEmpty())
            square = obj.value(QStringLiteral("mobile")).toString();

        if (!horizontal.isEmpty()) addItem(obj, horizontal, tr("Horizontal (3:1)"));
        if (!square.isEmpty())     addItem(obj, square,     tr("Square (1:1 1920×1920)"));
    }

    if (ui->listVersionStrip->count() > 0) {
        ui->listVersionStrip->setCurrentRow(0);
    }
}

void PaneStore::_showStorefrontImage(const QString &absPath)
{
    if (absPath.isEmpty()) {
        ui->labelImage->setPixmap(QPixmap());
        ui->labelImage->setText(tr("(no image)"));
        return;
    }
    QPixmap px(absPath);
    if (px.isNull()) {
        ui->labelImage->setPixmap(QPixmap());
        ui->labelImage->setText(tr("(no image)"));
        return;
    }
    const QSize target = ui->labelImage->size();
    ui->labelImage->setPixmap(px.scaled(target.isEmpty() ? px.size() : target,
                                        Qt::KeepAspectRatio, Qt::SmoothTransformation));
}

void PaneStore::_deleteSelectedVersion()
{
    const int row = ui->listVersionStrip->currentRow();
    if (row < 0) return;

    const qint64 victimTs =
        ui->listVersionStrip->item(row)->data(Qt::UserRole + 1).toLongLong();
    if (victimTs == 0) return;

    const QString jsonPath =
        m_workingDir.filePath(QStringLiteral("stores/storefront/versions.json"));
    QFile f(jsonPath);
    if (!f.open(QIODevice::ReadOnly)) return;
    const QJsonArray rawArr = QJsonDocument::fromJson(f.readAll()).array();
    f.close();

    // Find victim entry by ts.
    QJsonObject victim;
    for (const QJsonValue &v : rawArr) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("ts")).toVariant().toLongLong() == victimTs) {
            victim = o;
            break;
        }
    }
    if (victim.isEmpty()) return;

    const QDir sfDir(m_workingDir.filePath(QStringLiteral("stores/storefront")));
    for (const char *key : {"horizontal", "square", "desktop", "mobile"}) {
        const QString fname = victim.value(QLatin1String(key)).toString();
        if (!fname.isEmpty())
            QFile::remove(sfDir.filePath(fname));
    }

    QJsonArray newArr;
    for (const QJsonValue &v : rawArr) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("ts")).toVariant().toLongLong() == victimTs)
            continue;
        newArr.append(o);
    }

    QSaveFile sf(jsonPath);
    if (sf.open(QIODevice::WriteOnly)) {
        sf.write(QJsonDocument(newArr).toJson(QJsonDocument::Compact));
        sf.commit();
    }

    _loadStorefrontVersions();
}

// ---------------------------------------------------------------------------
// _onExportProducts — copies the currently selected storefront desktop image
// and an ASINS.txt (selected ASINs, preceded by the category name translated
// per configured marketplace) into exportFolder/{brand}/{cat1_cat2_...}/.
// ---------------------------------------------------------------------------

void PaneStore::_onExportProducts()
{
    _exportProducts();
}

void PaneStore::_onExportCountry()
{
    if (m_exportInProgress || _selectedTableRows().isEmpty()) return;
    QStringList labels, codes;
    for (const auto &mp : AmazonMarketplace::all()) {
        codes.append(mp.countryCode());
        labels.append(tr("%1 — %2 (%3)").arg(mp.countryCode(), mp.countryName(), mp.salesChannelName()));
    }
    auto settings = WorkingDirectoryManager::instance()->settings();
    const QString previous = settings->value(QStringLiteral("store/exportCountry"), QStringLiteral("US")).toString();
    bool accepted = false;
    const QString selected = QInputDialog::getItem(this, tr("Export country"),
        tr("Country for the text file (exports exactly the selected ASINs):"),
        labels, qMax(0, codes.indexOf(previous)), false, &accepted);
    if (!accepted) return;
    const int index = labels.indexOf(selected);
    if (index < 0) return;
    settings->setValue(QStringLiteral("store/exportCountry"), codes[index]);
    _exportProducts(codes[index]);
}

void PaneStore::_exportProducts(const QString &countryCode)
{
    if (m_exportInProgress) return;
    const bool countryExport = !countryCode.isEmpty();
    const auto *country = AmazonMarketplace::forCountryCode(countryCode);
    if (countryExport && !country) return;
    const QList<int> sel = _selectedTableRows();
    if (sel.isEmpty()) {
        QMessageBox::warning(this, tr("Export"), tr("Select at least one product first."));
        return;
    }
    // One ASIN per row — same semantics as Copy ASINs (not the full size group).
    QStringList asins;
    for (int row : sel)
        asins << m_storeModel->data(
            m_storeModel->index(row, TableStoreAsin::ColAsin)).toString();

    if (asins.size() > 60) {
        const auto res = QMessageBox::question(
            this, tr("Export products"),
            tr("You selected %1 products to export (more than 60).\n\n"
               "Do you want to proceed and force export of more than 60 products?").arg(asins.size()),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No);
        if (res != QMessageBox::Yes)
            return;
    }

    const QString exportRoot = ui->lineEditExportFolder->text();
    if (exportRoot.isEmpty()) {
        QMessageBox::warning(this, tr("Export"), tr("Pick an export folder first."));
        return;
    }

    const QModelIndex treeIdx = ui->treeViewBrandCategory->currentIndex();
    const QStringList nodePath = _currentNodePath();
    if (nodePath.isEmpty()) {
        QMessageBox::warning(this, tr("Export"), tr("Select a category in the tree first."));
        return;
    }
    const QString englishName = m_treeModel->englishNameForIndex(treeIdx).trimmed();
    if (englishName.isEmpty()) {
        QMessageBox::warning(this, tr("Export"),
            tr("Fill in the \"English name\" column for this category first "
               "(double-click its cell in the tree)."));
        return;
    }

    AbstractCli *cli = ui->comboBoxGenCli->currentData().value<AbstractCli *>();
    if (!cli) {
        QMessageBox::warning(this, tr("Export"),
            tr("Select a CLI to translate the category text first."));
        return;
    }

    const QString versionsJsonPath =
        m_workingDir.filePath(QStringLiteral("stores/storefront/versions.json"));
    const QDir sfDir(m_workingDir.filePath(QStringLiteral("stores/storefront")));

    auto nodePathVisible = [](const QStringList &stored, const QStringList &current) {
        if (stored.isEmpty()) return true;
        if (current.size() < stored.size()) return false;
        for (int i = 0; i < stored.size(); ++i)
            if (current[i] != stored[i]) return false;
        return true;
    };

    QStringList imageFilesToExport;
    if (!countryExport) {
        QFile f(versionsJsonPath);
        if (f.open(QIODevice::ReadOnly)) {
            const QJsonArray rawArr = QJsonDocument::fromJson(f.readAll()).array();
            f.close();
            for (const QJsonValue &v : rawArr) {
                const QJsonObject o = v.toObject();
                QStringList storedPath;
                for (const QJsonValue &pv : o.value(QStringLiteral("nodePath")).toArray())
                    storedPath.append(pv.toString());
                if (!nodePathVisible(storedPath, nodePath)) continue;

                for (const char *key : {"horizontal", "square", "desktop", "mobile"}) {
                    const QString fname = o.value(QLatin1String(key)).toString();
                    if (!fname.isEmpty() && !imageFilesToExport.contains(fname)) {
                        if (QFile::exists(sfDir.filePath(fname)))
                            imageFilesToExport.append(fname);
                    }
                }
            }
        }
    }

    if (!countryExport && imageFilesToExport.isEmpty()) {
        QMessageBox::warning(this, tr("Export"),
            tr("No generated images available for this category — generate images first."));
        return;
    }

    // Destination: exportRoot/{brand}/{cat1_cat2_...} (skip the second level
    // when the tree selection is just the brand, with nothing underneath it).
    QDir dest(exportRoot);
    if (!dest.mkpath(nodePath.first()) || !dest.cd(nodePath.first())) {
        QMessageBox::warning(this, tr("Export"),
            tr("Could not create folder: %1").arg(dest.filePath(nodePath.first())));
        return;
    }
    if (nodePath.size() > 1) {
        const QString subName = nodePath.mid(1).join(QLatin1Char('_'));
        if (!dest.mkpath(subName) || !dest.cd(subName)) {
            QMessageBox::warning(this, tr("Export"),
                tr("Could not create folder: %1").arg(dest.filePath(subName)));
            return;
        }
    }

    QStringList copiedImages;
    for (const QString &fname : std::as_const(imageFilesToExport)) {
        const QString srcPath = sfDir.filePath(fname);
        const QString destPath = dest.filePath(fname);
        QFile::remove(destPath); // QFile::copy refuses to overwrite an existing file
        if (QFile::copy(srcPath, destPath)) {
            copiedImages.append(destPath);
        } else {
            qWarning() << "Failed to copy image to" << destPath;
        }
    }

    if (!countryExport && copiedImages.isEmpty()) {
        QMessageBox::warning(this, tr("Export"),
            tr("Failed to copy generated images to %1").arg(dest.absolutePath()));
        return;
    }

    const QStringList languageLabels = countryExport
        ? QStringList{QStringLiteral("%1 (%2)").arg(country->languageCode(), country->countryCode())}
        : _configuredLanguageLabels();
    const QString asinsPath = dest.filePath(countryExport
        ? QStringLiteral("ASINS_%1.txt").arg(country->countryCode()) : QStringLiteral("ASINS.txt"));
    QFile::remove(asinsPath); // guarantee a clean write, same reasoning as the image above

    QString prompt = tr(
        "Write a UTF-8 text file at the exact absolute path below. Do not create "
        "any other files, and do not print anything else.\n\n"
        "Path: %1\n\n"
        "For each of the following language entries, in this exact order, translate "
        "the category name \"%2\" into that language, phrased as a PLURAL collection "
        "of several products, not a single item (for EN, keep the name unchanged but "
        "still plural). Each entry is labeled \"<language code> (<country codes that "
        "use it>)\" — use the language code/country codes to decide the language, "
        "but write ONLY the entry's exact label text as given (do not translate or "
        "alter the label itself). Then, in that SAME language, write a one-sentence "
        "meta-description, ALSO phrased for the plural collection (not one product): "
        "naturally work in 3-4 relevant SEO keywords for this category, and end the "
        "sentence with a plain, neutral invitation to browse/shop the collection "
        "(e.g. \"discover the full range\", \"available in several sizes and "
        "colors\", \"explore the collection\") — an invitation only, not a claim. "
        "Avoid ANY claim, promise, or subjective/performance adjective that Amazon's "
        "content policies could prohibit or flag: no quality, comfort, durability, "
        "performance, craftsmanship, or superiority adjectives; no price/discount/"
        "deal/value-for-money claims; no medical or health claims; no "
        "unsubstantiated superlatives (\"best\", \"#1\", \"guaranteed\"); no false "
        "urgency or scarcity claims; no comparisons to other sellers or brands; and "
        "no other trust- or desirability-building assertion of any kind — in any "
        "language. Stick to the category itself, its typical occasions/uses, and "
        "the neutral browse invitation. Write each entry as four lines: the label, "
        "the translated (plural) category name, the meta-description sentence, then "
        "a blank line. Entries, in order: %3. Write NOTHING else in the file — no "
        "ASINs, no extra commentary, nothing after the last entry's blank line.")
        .arg(asinsPath, englishName, languageLabels.join(QStringLiteral("; ")));

    m_exportInProgress = true;
    _updateTableActions();
    auto *exportButton = countryExport ? ui->buttonExportCountry : ui->buttonExportProducts;
    const QString origText = exportButton->text();
    exportButton->setText(tr("Exporting…"));

    // The ASIN line is appended by US, never by the CLI: reproducing a long
    // exact token list verbatim is exactly the kind of task LLMs sometimes
    // corrupt (drop/reorder/substitute one ASIN), which is why the file's
    // last ASIN could end up not matching the actual selection. Writing it
    // ourselves from the `asins` QStringList we already built guarantees it's
    // always correct, regardless of what the CLI did with the translations.
    // Two trailing blank lines are added after the ASIN line, so it's easy to
    // select/copy without also grabbing the end of the file.
    const QString asinsLine = asins.join(QLatin1Char(','));
    auto appendAsinsLine = [asinsPath, asinsLine]() -> bool {
        QString existing;
        QFile f(asinsPath);
        if (f.exists() && f.open(QIODevice::ReadOnly | QIODevice::Text)) {
            existing = QString::fromUtf8(f.readAll());
            f.close();
        }
        while (existing.endsWith(QLatin1Char('\n')) || existing.endsWith(QLatin1Char('\r')))
            existing.chop(1);
        if (!existing.isEmpty()) existing += QStringLiteral("\n\n");
        existing += asinsLine + QStringLiteral("\n\n\n");

        QSaveFile sf(asinsPath);
        const QByteArray data = existing.toUtf8();
        return sf.open(QIODevice::WriteOnly | QIODevice::Text)
            && sf.write(data) == data.size() && sf.commit();
    };

    const QString destDirPath = dest.absolutePath();
    const int copiedCount = copiedImages.size();
    cli->runPromptAsync(prompt, destDirPath, this,
        [this, asinsPath, destDirPath, copiedCount, origText, exportButton, countryExport, cli, appendAsinsLine](CliRunResult result)
    {
        exportButton->setText(origText);
        m_exportInProgress = false;
        _updateTableActions();

        // ASINs are guaranteed regardless of translation success — a translation
        // failure shouldn't cost the user the (already-correct) ASIN export.
        if (!appendAsinsLine()) {
            QMessageBox::warning(this, tr("Export"), tr("Could not save the ASIN text file:\n%1").arg(asinsPath));
            return;
        }

        if (!result.processStarted) {
            QMessageBox::warning(this, tr("Export"),
                tr("Category translations failed — CLI not found: %1.\n"
                   "ASINs were still saved to %2.").arg(cli->getExecutable(), asinsPath));
            return;
        }
        if (result.exitCode != 0) {
            QMessageBox::warning(this, tr("Export"),
                tr("Category translations failed (ASINs were still saved).\n\n%1")
                    .arg(result.errorOutput.trimmed()));
            return;
        }
        QMessageBox::information(this, tr("Export"),
            countryExport ? tr("Exported country text file to:\n%1").arg(asinsPath)
                          : tr("Exported %n image(s) and ASINS.txt to:\n%1", "", copiedCount).arg(destDirPath));
    });
}

void PaneStore::_restoreDeleted(const QSet<QString> &asins)
{
    for (const auto &archived : m_deletedProducts->items()) {
        if (!asins.contains(archived.asin)) continue;
        auto it = std::find_if(m_items.begin(), m_items.end(), [&](const auto &item) {
            return item.asin == archived.asin;
        });
        QJsonArray placements;
        if (it != m_items.end()) placements = m_placements.toJson(*it);
        else { m_items.append(archived); it = std::prev(m_items.end()); }
        it->brand = archived.brand;
        it->category = archived.category;
        it->gender = archived.gender;
        it->age = archived.age;
        it->manuallyMoved = true;
        placements.append(QJsonObject{
            {QStringLiteral("path"), QJsonArray::fromStringList(StorePlacements::path(archived))},
            {QStringLiteral("duplicate"), false}});
        m_placements.load(archived.asin, placements);
    }
    m_deletedProducts->forget(asins);
    _refreshAfterProductAction();
}

void PaneStore::_onViewDeleted()
{
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Deleted products"));
    dialog.resize(800, 550);
    auto *layout = new QVBoxLayout(&dialog);
    layout->addWidget(new QLabel(tr("Select products or categories to cancel their deletion."), &dialog));
    auto *tree = new QTreeView(&dialog);
    tree->setModel(m_deletedProducts);
    tree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    tree->setSelectionBehavior(QAbstractItemView::SelectRows);
    tree->expandAll();
    tree->setColumnWidth(0, 450);
    layout->addWidget(tree);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    auto *restore = buttons->addButton(tr("Cancel deletion"), QDialogButtonBox::ActionRole);
    restore->setObjectName(QStringLiteral("buttonRestoreDeleted"));
    restore->setEnabled(false);
    connect(tree->selectionModel(), &QItemSelectionModel::selectionChanged, &dialog, [=, this] {
        restore->setEnabled(!m_deletedProducts->asinsForIndexes(tree->selectionModel()->selectedRows()).isEmpty());
    });
    connect(restore, &QPushButton::clicked, &dialog, [=, this] {
        _restoreDeleted(m_deletedProducts->asinsForIndexes(tree->selectionModel()->selectedRows()));
        tree->expandAll();
        restore->setEnabled(false);
    });
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.exec();
}
