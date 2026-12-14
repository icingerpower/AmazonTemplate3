#pragma GCC optimize("O1")
#include "PaneAmzFbmOffer.h"
#include "CatalogFilterWidget.h"
#include "DialogConfirmFbmSync.h"
#include "PricingProgressDialog.h"
#include "SettingsTable.h"
#include "TableCurrencyRates.h"
#include "apis/AmazonCatalogApi.h"
#include "apis/AmazonInventoryApi.h"
#include "apis/AmazonPricingApi.h"
#include "apis/ReadRequestControl.h"
#include "marketplaces/AbstractApiSettingsSection.h"
#include "workingdirectory/WorkingDirectoryManager.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFocusEvent>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QSaveFile>
#include <QScopeGuard>
#include <QScrollBar>
#include <QSplitter>
#include <QTimer>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTableWidget>
#include <QTextStream>
#include <QTreeView>
#include <QVBoxLayout>
#include <QCoro/QCoroCore>

namespace {

QJsonArray defaultFbmPresets()
{
    const QJsonArray shoeTypes{
        QStringLiteral("SHOE"),    QStringLiteral("SHOES"),   QStringLiteral("BOOT"),
        QStringLiteral("SANDAL"),  QStringLiteral("SLIPPER"), QStringLiteral("SNEAKER"),
    };
    return QJsonArray{
        QJsonObject{{QStringLiteral("name"), QStringLiteral("Default")}},
        QJsonObject{
            {QStringLiteral("name"), QStringLiteral("Shoes big size (EU ≥ 44)")},
            {QStringLiteral("types"), shoeTypes},
            {QStringLiteral("from"), QStringLiteral("44")},
            {QStringLiteral("to"), QString()},
        },
        QJsonObject{
            {QStringLiteral("name"), QStringLiteral("Shoes small size (EU ≤ 36)")},
            {QStringLiteral("types"), shoeTypes},
            {QStringLiteral("from"), QString()},
            {QStringLiteral("to"), QStringLiteral("36")},
        },
    };
}

QHash<QString, QString> extractParentSkusFromRows(const QList<Pricing::Row> &rows)
{
    QHash<QString, QString> map;
    map.reserve(rows.size());
    for (const Pricing::Row &row : rows) {
        const QString skuLower = row.sku.trimmed().toLower();
        if (!skuLower.isEmpty() && !row.parentSku.isEmpty() && !map.contains(skuLower))
            map.insert(skuLower, row.parentSku);
    }
    return map;
}

class DialogAssignCjVariants : public QDialog
{
    Q_OBJECT
public:
    DialogAssignCjVariants(const TreeAmzFbmOfferModel::ColorGroupNode &group,
                           const QString &cjApiKey,
                           const QDir &workingDir,
                           QWidget *parent = nullptr)
        : QDialog(parent)
        , m_group(group)
        , m_apiKey(cjApiKey)
        , m_workingDir(workingDir)
    {
        setWindowTitle(tr("Assign CJ Variants — %1 (%2)").arg(group.cjParentSpu, group.color));
        resize(920, 480);

        auto *root = new QVBoxLayout(this);

        auto *top = new QHBoxLayout;
        top->addWidget(new QLabel(tr("CJ Parent SPU / PID:"), this));
        m_editSpu = new QLineEdit(group.cjParentSpu, this);
        m_editSpu->setPlaceholderText(tr("e.g. CJNS2564799"));
        top->addWidget(m_editSpu, 1);

        m_btnFetch = new QPushButton(tr("Fetch CJ Variants"), this);
        top->addWidget(m_btnFetch);
        root->addLayout(top);

        m_status = new QLabel(tr("Click 'Fetch CJ Variants' to load available CJ variants, or edit VID/SKU directly."), this);
        m_status->setWordWrap(true);
        root->addWidget(m_status);

        m_table = new QTableWidget(group.children.size(), 4, this);
        m_table->setHorizontalHeaderLabels({tr("Amazon FBA SKU"), tr("Size (FR)"), tr("CJ Variant"), tr("CJ VID")});
        m_table->horizontalHeader()->setStretchLastSection(true);
        m_table->setColumnWidth(0, 200);
        m_table->setColumnWidth(1, 70);
        m_table->setColumnWidth(2, 340);

        for (int r = 0; r < group.children.size(); ++r) {
            const auto &ch = group.children[r];
            auto *skuItem = new QTableWidgetItem(ch.sku);
            skuItem->setFlags(skuItem->flags() & ~Qt::ItemIsEditable);
            m_table->setItem(r, 0, skuItem);

            auto *sizeItem = new QTableWidgetItem(ch.sizeFr);
            sizeItem->setFlags(sizeItem->flags() & ~Qt::ItemIsEditable);
            m_table->setItem(r, 1, sizeItem);

            auto *combo = new QComboBox(this);
            combo->setEditable(true);
            combo->addItem(tr("(Unmapped)"), QVariant());
            if (!ch.cjVariantSku.isEmpty() || !ch.cjVid.isEmpty()) {
                const QString label = !ch.cjVariantSku.isEmpty() ? ch.cjVariantSku : ch.cjVid;
                combo->addItem(label, ch.cjVid);
                combo->setCurrentIndex(1);
            }
            m_table->setCellWidget(r, 2, combo);
            m_combos.append(combo);

            auto *vidItem = new QTableWidgetItem(ch.cjVid);
            m_table->setItem(r, 3, vidItem);

            connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this, r, combo](int idx) {
                if (idx >= 0) {
                    const QString vid = combo->itemData(idx).toString();
                    if (!vid.isEmpty() && m_table->item(r, 3))
                        m_table->item(r, 3)->setText(vid);
                }
            });
        }
        root->addWidget(m_table, 1);

        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        root->addWidget(buttons);

        connect(m_btnFetch, &QPushButton::clicked, this, [this] {
            if (!m_fetching)
                m_fetchTask = fetchVariants();
        });
    }

    ~DialogAssignCjVariants() override
    {
        m_fetchTask = {};
    }

    QList<CjSkuMapping> resultMappings() const
    {
        QList<CjSkuMapping> out;
        const QString spu = m_editSpu->text().trimmed();
        for (int r = 0; r < m_group.children.size(); ++r) {
            const auto &ch = m_group.children[r];
            auto *combo = m_combos[r];
            const QString vid = m_table->item(r, 3) ? m_table->item(r, 3)->text().trimmed() : QString();
            const int idx = combo->currentIndex();
            QString vSku;
            QString vName;
            if (idx > 0 && idx - 1 < m_variants.size() && combo->itemData(idx).toString() == vid) {
                vSku  = m_variants[idx - 1].variantSku;
                vName = m_variants[idx - 1].variantName;
            } else {
                const QString text = combo->currentText().trimmed();
                if (text != tr("(Unmapped)"))
                    vSku = text.section(QStringLiteral(" · "), 0, 0).trimmed();
            }
            if (vid.isEmpty() && vSku.isEmpty())
                continue;
            CjSkuMapping m;
            m.amazonSku    = ch.sku;
            m.cjSpu        = spu.isEmpty() ? ch.cjParentSpu : spu;
            if (idx > 0 && idx - 1 < m_variants.size() && combo->itemData(idx).toString() == vid)
                m.cjPid    = m_variants[idx - 1].pid;
            m.cjVid        = vid;
            m.cjVariantSku = vSku;
            m.variantLabel = vName;
            out.append(m);
        }
        return out;
    }

private:
    QCoro::Task<void> fetchVariants()
    {
        const QString spu = m_editSpu->text().trimmed();
        if (spu.isEmpty()) {
            m_status->setText(tr("Enter a CJ Parent SPU or PID first."));
            co_return;
        }
        if (m_apiKey.isEmpty()) {
            m_status->setText(tr("Configure your CJ Dropshipping API Key in Settings → CJ Dropshipping first."));
            co_return;
        }
        m_fetching = true;
        m_btnFetch->setEnabled(false);
        m_status->setText(tr("Fetching CJ variants for %1…").arg(spu));
        auto guard = qScopeGuard([this] {
            m_fetching = false;
            m_btnFetch->setEnabled(true);
        });

        CjDropshippingApi api(m_apiKey);
        api.setCacheDir(QDir(m_workingDir.filePath(QStringLiteral("cache/cj"))));
        QList<CjDropshippingApi::Variant> fetched;
        co_await api.fetchVariantsBySpu(spu, &fetched);
        if (!api.lastError().isEmpty()) {
            m_status->setText(tr("Failed: %1").arg(api.lastError()));
            co_return;
        }
        m_variants = fetched;
        m_status->setText(tr("Loaded %1 CJ variant(s) for %2. Review matches below and click OK to remember them.")
                              .arg(m_variants.size())
                              .arg(spu));

        for (int r = 0; r < m_group.children.size(); ++r) {
            const auto &ch = m_group.children[r];
            auto *combo = m_combos[r];
            const QSignalBlocker b(combo);
            const QString prevVid = m_table->item(r, 3) ? m_table->item(r, 3)->text().trimmed() : QString();
            combo->clear();
            combo->addItem(tr("(Unmapped)"), QVariant());

            int matchIdx = 0;
            for (int i = 0; i < m_variants.size(); ++i) {
                const auto &v = m_variants[i];
                const QString label = QStringLiteral("%1 · %2 · %3")
                                          .arg(v.variantSku, v.variantKey, v.variantName);
                combo->addItem(label, v.vid);

                if (!prevVid.isEmpty() && v.vid == prevVid) {
                    matchIdx = i + 1;
                } else if (matchIdx == 0 && !ch.sizeFr.isEmpty()) {
                    // Best-effort auto-suggestion: variantKey/Name contains size and color
                    const QString hay = (v.variantKey + QLatin1Char(' ') + v.variantName + QLatin1Char(' ') + v.variantSku).toLower();
                    const bool sizeMatch = hay.contains(ch.sizeFr.toLower());
                    const bool colorMatch = ch.color.isEmpty() || hay.contains(ch.color.toLower());
                    if (sizeMatch && colorMatch)
                        matchIdx = i + 1;
                }
            }
            combo->setCurrentIndex(matchIdx);
            if (matchIdx > 0 && m_table->item(r, 3))
                m_table->item(r, 3)->setText(m_variants[matchIdx - 1].vid);
        }
    }

    TreeAmzFbmOfferModel::ColorGroupNode m_group;
    QString m_apiKey;
    QDir m_workingDir;
    QLineEdit *m_editSpu = nullptr;
    QPushButton *m_btnFetch = nullptr;
    QLabel *m_status = nullptr;
    QTableWidget *m_table = nullptr;
    QList<QComboBox *> m_combos;
    QList<CjDropshippingApi::Variant> m_variants;
    bool m_fetching = false;
    QCoro::Task<void> m_fetchTask;
};

// Lightweight read-only overlay QLineEdit for selecting & copying SKUs on double-click
// without making ColImageSku editable or touching Qt::EditRole.
class ReadOnlyCopyLineEdit : public QLineEdit
{
public:
    explicit ReadOnlyCopyLineEdit(const QString &text, QWidget *parent = nullptr)
        : QLineEdit(text, parent)
    {
        setObjectName(QStringLiteral("lineEditCopySku"));
        setReadOnly(true);
        setFrame(true);
        selectAll();
    }

protected:
    void keyPressEvent(QKeyEvent *e) override
    {
        if (e->key() == Qt::Key_Escape || e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) {
            e->accept();
            deleteLater();
            return;
        }
        QLineEdit::keyPressEvent(e);
    }

    void focusOutEvent(QFocusEvent *e) override
    {
        QLineEdit::focusOutEvent(e);
        // Keep open while the right-click context menu ("Copy") is active.
        if (e->reason() != Qt::PopupFocusReason)
            deleteLater();
    }
};

class DialogCjOrders : public QDialog
{
    Q_OBJECT
public:
    DialogCjOrders(const QString &cjApiKey,
                   const QDir &workingDir,
                   QSettings *settings,
                   CjSkuMappingStore *mappingStore,
                   const QList<Pricing::Row> &cachedRows,
                   QWidget *parent = nullptr)
        : QDialog(parent)
        , m_apiKey(cjApiKey)
        , m_workingDir(workingDir)
        , m_settings(settings)
        , m_mappingStore(mappingStore)
    {
        setWindowTitle(tr("CJ Private Inventory Orders & Accounting CSV Export"));
        resize(1120, 680);

        for (const auto &r : cachedRows) {
            const QString sku = r.sku.trimmed();
            if (sku.isEmpty() || AmazonCatalogApi::isRefurbishedSku(sku) || TreeAmzFbmOfferModel::isFbmSku(sku))
                continue;
            const QString low = sku.toLower();
            m_amzSkuByLower.insert(low, sku);
            if (!r.title().isEmpty())
                m_amzTitleByLower.insert(low, r.title());
        }

        auto *root = new QVBoxLayout(this);

        // Top search + refresh bar
        auto *top = new QHBoxLayout;
        top->addWidget(new QLabel(tr("Search (order code / SKU):"), this));
        m_editFilter = new QLineEdit(this);
        m_editFilter->setPlaceholderText(tr("Optional SY order number or CJ SKU…"));
        top->addWidget(m_editFilter, 1);
        m_btnRefresh = new QPushButton(tr("Refresh"), this);
        top->addWidget(m_btnRefresh);
        root->addLayout(top);

        m_status = new QLabel(tr("Loading CJ Private Inventory orders…"), this);
        m_status->setWordWrap(true);
        root->addWidget(m_status);

        auto *splitter = new QSplitter(Qt::Vertical, this);

        // Upper table: Orders list
        m_ordersTable = new QTableWidget(0, 7, this);
        m_ordersTable->setHorizontalHeaderLabels({
            tr("Order Code"), tr("Date"), tr("Status"), tr("Warehouse"),
            tr("Qty"), tr("Subtotal (USD)"), tr("Total (USD)"),
        });
        m_ordersTable->setSelectionBehavior(QAbstractItemView::SelectRows);
        m_ordersTable->setSelectionMode(QAbstractItemView::SingleSelection);
        m_ordersTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
        m_ordersTable->horizontalHeader()->setStretchLastSection(true);
        m_ordersTable->setColumnWidth(0, 180);
        m_ordersTable->setColumnWidth(1, 140);
        m_ordersTable->setColumnWidth(2, 140);
        m_ordersTable->setColumnWidth(3, 210);
        m_ordersTable->setColumnWidth(4, 65);
        m_ordersTable->setColumnWidth(5, 110);
        splitter->addWidget(m_ordersTable);

        // Lower table: Line items of selected order
        m_itemsTable = new QTableWidget(0, 7, this);
        m_itemsTable->setHorizontalHeaderLabels({
            tr("CJ SKU"), tr("Amazon SKU (exported)"), tr("Title"),
            tr("Qty"), tr("Unit Weight (g)"), tr("Unit Price"), tr("Currency"),
        });
        m_itemsTable->setSelectionBehavior(QAbstractItemView::SelectRows);
        m_itemsTable->horizontalHeader()->setStretchLastSection(false);
        m_itemsTable->setColumnWidth(0, 155);
        m_itemsTable->setColumnWidth(1, 210);
        m_itemsTable->setColumnWidth(2, 340);
        m_itemsTable->setColumnWidth(3, 55);
        m_itemsTable->setColumnWidth(4, 105);
        m_itemsTable->setColumnWidth(5, 85);
        m_itemsTable->setColumnWidth(6, 70);
        splitter->addWidget(m_itemsTable);
        splitter->setSizes({240, 340});
        root->addWidget(splitter, 1);

        // Bottom export bar
        auto *bottom = new QHBoxLayout;
        bottom->addWidget(new QLabel(tr("Batch ID:"), this));
        m_editBatchId = new QLineEdit(this);
        m_editBatchId->setMinimumWidth(210);
        m_editBatchId->setMaximumWidth(280);
        bottom->addWidget(m_editBatchId);

        m_btnExport = new QPushButton(tr("Export Inventory CSV…"), this);
        m_btnExport->setEnabled(false);
        m_btnExport->setToolTip(
            tr("Exports tab-separated accounting inventory CSV (Batch ID, Title, Amazon SKU, Quantity, Unit Weight, Unit Price, USD)."));
        bottom->addWidget(m_btnExport);
        bottom->addStretch(1);

        auto *closeBox = new QDialogButtonBox(QDialogButtonBox::Close, this);
        connect(closeBox, &QDialogButtonBox::rejected, this, &QDialog::reject);
        bottom->addWidget(closeBox);
        root->addLayout(bottom);

        connect(m_btnRefresh, &QPushButton::clicked, this, [this] {
            if (!m_loading)
                m_task = loadOrders();
        });
        connect(m_editFilter, &QLineEdit::returnPressed, this, [this] {
            if (!m_loading)
                m_task = loadOrders();
        });
        connect(m_ordersTable, &QTableWidget::currentCellChanged, this, [this](int row, int, int, int) {
            onOrderRowSelected(row);
        });
        connect(m_itemsTable, &QTableWidget::cellChanged, this, [this](int row, int col) {
            onItemCellChanged(row, col);
        });
        connect(m_btnExport, &QPushButton::clicked, this, &DialogCjOrders::onExportInventoryCsv);

        QTimer::singleShot(0, this, [this] {
            if (!m_loading)
                m_task = loadOrders();
        });
    }

    ~DialogCjOrders() override
    {
        m_detailTask = {};
        m_task = {};
    }

private:
    QCoro::Task<void> loadOrders()
    {
        if (m_apiKey.isEmpty()) {
            m_status->setText(tr("Configure your CJ Dropshipping API Key in Settings → CJ Dropshipping first."));
            co_return;
        }
        m_loading = true;
        ++m_detailSeq;
        m_detailLoadedOrderCodes.clear();
        m_btnRefresh->setEnabled(false);
        m_btnExport->setEnabled(false);
        m_status->setText(tr("Fetching CJ Private Inventory orders…"));
        auto guard = qScopeGuard([this] {
            m_loading = false;
            m_btnRefresh->setEnabled(true);
        });

        CjDropshippingApi api(m_apiKey);
        api.setCacheDir(QDir(m_workingDir.filePath(QStringLiteral("cache/cj"))));
        QList<CjDropshippingApi::PrivateOrder> fetched;
        co_await api.fetchPrivateInventoryOrders(m_editFilter->text().trimmed(), 1, 100, &fetched);

        if (!api.lastError().isEmpty()) {
            m_status->setText(tr("Failed to load CJ orders: %1").arg(api.lastError()));
            co_return;
        }

        m_orders = std::move(fetched);
        {
            const QSignalBlocker b(m_ordersTable);
            m_ordersTable->setRowCount(m_orders.size());
            for (int r = 0; r < m_orders.size(); ++r) {
                const auto &o = m_orders[r];
                m_ordersTable->setItem(r, 0, new QTableWidgetItem(o.orderCode));
                m_ordersTable->setItem(r, 1, new QTableWidgetItem(o.createDate));
                m_ordersTable->setItem(r, 2, new QTableWidgetItem(o.statusDesc.isEmpty() ? o.status : o.statusDesc));
                m_ordersTable->setItem(r, 3, new QTableWidgetItem(o.warehouseName.isEmpty() ? o.storageId : o.warehouseName));
                m_ordersTable->setItem(r, 4, new QTableWidgetItem(QString::number(o.orderQuantity)));
                m_ordersTable->setItem(r, 5, new QTableWidgetItem(QString::number(o.orderAmountUsd, 'f', 2)));
                m_ordersTable->setItem(r, 6, new QTableWidgetItem(QString::number(o.totalAmountUsd, 'f', 2)));
            }
            if (!m_orders.isEmpty())
                m_ordersTable->selectRow(0);
        }

        if (!m_orders.isEmpty()) {
            onOrderRowSelected(0);
        } else {
            m_selectedOrderIndex = -1;
            m_itemsTable->setRowCount(0);
            m_editBatchId->clear();
            m_status->setText(tr("No CJ Private Inventory orders found."));
        }
    }

    void onOrderRowSelected(int orderRow)
    {
        if (orderRow < 0 || orderRow >= m_orders.size()) {
            ++m_detailSeq;
            populateItemsForOrder(-1);
            return;
        }
        const auto &ord = m_orders[orderRow];
        if (m_detailLoadedOrderCodes.contains(ord.orderCode)) {
            populateItemsForOrder(orderRow);
            return;
        }

        // CJ's privateInventory/order/list truncates each order's inline preview to at most 5 items.
        // Fetch the complete order detail via order/queryOrderInfo on selection and cache it.
        m_selectedOrderIndex = orderRow;
        m_editBatchId->setText(ord.orderCode);
        m_editBatchId->setCursorPosition(0);
        m_itemsTable->setRowCount(0);
        m_btnExport->setEnabled(false);
        m_status->setText(tr("Loading complete line items for order %1 (%2 unit(s))…")
                              .arg(ord.orderCode)
                              .arg(ord.orderQuantity));
        const quint64 seq = ++m_detailSeq;
        m_detailTask = loadOrderDetail(orderRow, ord.orderCode, seq);
    }

    QCoro::Task<void> loadOrderDetail(int orderRow, QString orderCode, quint64 seq)
    {
        CjDropshippingApi api(m_apiKey);
        api.setCacheDir(QDir(m_workingDir.filePath(QStringLiteral("cache/cj"))));
        CjDropshippingApi::PrivateOrder detail;
        co_await api.fetchPrivateInventoryOrderDetail(orderCode, &detail);

        if (seq != m_detailSeq)
            co_return;

        int idx = (orderRow >= 0 && orderRow < m_orders.size() && m_orders[orderRow].orderCode == orderCode)
                      ? orderRow
                      : -1;
        if (idx < 0) {
            for (int i = 0; i < m_orders.size(); ++i) {
                if (m_orders[i].orderCode == orderCode) {
                    idx = i;
                    break;
                }
            }
        }
        if (idx < 0)
            co_return;

        if (!api.lastError().isEmpty()) {
            populateItemsForOrder(idx);
            m_status->setText(
                tr("Warning: could not fetch complete order detail for %1 (%2). Showing %3 preview item(s) only.")
                    .arg(orderCode, api.lastError())
                    .arg(m_orders[idx].items.size()));
            co_return;
        }

        if (!detail.items.isEmpty())
            m_orders[idx].items = std::move(detail.items);
        if (m_orders[idx].createDate.isEmpty() && !detail.createDate.isEmpty())
            m_orders[idx].createDate = detail.createDate;
        if (m_orders[idx].orderQuantity <= 0 && detail.orderQuantity > 0)
            m_orders[idx].orderQuantity = detail.orderQuantity;
        if (m_orders[idx].orderAmountUsd <= 0.0 && detail.orderAmountUsd > 0.0)
            m_orders[idx].orderAmountUsd = detail.orderAmountUsd;
        if (m_orders[idx].totalAmountUsd <= 0.0 && detail.totalAmountUsd > 0.0)
            m_orders[idx].totalAmountUsd = detail.totalAmountUsd;

        m_detailLoadedOrderCodes.insert(orderCode);
        populateItemsForOrder(idx);
    }

    QString resolveAmazonSku(const CjDropshippingApi::PrivateOrderItem &it) const
    {
        if (m_mappingStore) {
            const QStringList mapped = m_mappingStore->amazonSkusForCj(it.vid, it.cjSku);
            if (!mapped.isEmpty())
                return mapped.first();
        }
        // Direct match if the seller's Amazon SKU itself is the CJ SKU.
        const QString direct = m_amzSkuByLower.value(it.cjSku.trimmed().toLower());
        if (!direct.isEmpty())
            return direct;
        return {};
    }

    QString resolveTitle(const QString &amzSku, const CjDropshippingApi::PrivateOrderItem &it) const
    {
        const QString amzTitle = m_amzTitleByLower.value(amzSku.trimmed().toLower());
        if (!amzTitle.isEmpty())
            return amzTitle;
        if (!it.productName.isEmpty() && !it.variantKey.isEmpty())
            return QStringLiteral("%1 (%2)").arg(it.productName, it.variantKey);
        return !it.productName.isEmpty() ? it.productName : it.variantKey;
    }

    void populateItemsForOrder(int orderRow)
    {
        m_populatingItems = true;
        auto guard = qScopeGuard([this] { m_populatingItems = false; });

        m_itemsTable->setRowCount(0);
        m_selectedOrderIndex = -1;
        if (orderRow < 0 || orderRow >= m_orders.size()) {
            m_editBatchId->clear();
            m_btnExport->setEnabled(false);
            return;
        }
        m_selectedOrderIndex = orderRow;
        const auto &ord = m_orders[orderRow];
        m_editBatchId->setText(ord.orderCode);
        m_editBatchId->setCursorPosition(0);
        m_itemsTable->setRowCount(ord.items.size());

        int unmappedCount = 0;
        int totalUnits = 0;
        for (int r = 0; r < ord.items.size(); ++r) {
            const auto &it = ord.items[r];
            totalUnits += it.quantity;
            const QString amzSku = resolveAmazonSku(it);
            const QString title  = resolveTitle(amzSku, it);

            auto makeReadOnly = [](const QString &text) {
                auto *item = new QTableWidgetItem(text);
                item->setFlags(item->flags() & ~Qt::ItemIsEditable);
                return item;
            };

            auto *cjItem = makeReadOnly(it.cjSku);
            cjItem->setToolTip(QStringLiteral("VID: %1\nPID: %2").arg(it.vid, it.pid));
            m_itemsTable->setItem(r, 0, cjItem);

            auto *amzItem = new QTableWidgetItem(amzSku);
            if (amzSku.isEmpty()) {
                ++unmappedCount;
                amzItem->setBackground(QBrush(QColor(QStringLiteral("#78350f"))));
                amzItem->setToolTip(tr("Unmapped CJ variant — enter the Amazon SKU here before exporting (saved automatically)."));
            }
            m_itemsTable->setItem(r, 1, amzItem);

            m_itemsTable->setItem(r, 2, new QTableWidgetItem(title));

            auto *qtyItem = makeReadOnly(QString::number(it.quantity));
            if (it.allocateNum > 0 || !it.refundStatus.isEmpty() || it.stockout) {
                qtyItem->setToolTip(tr("Ordered: %1\nAllocated: %2\nRefund status: %3\nStockout: %4")
                                        .arg(it.quantity)
                                        .arg(it.allocateNum)
                                        .arg(it.refundStatus.isEmpty() ? tr("None") : it.refundStatus,
                                             it.stockout ? tr("Yes") : tr("No")));
            }
            m_itemsTable->setItem(r, 3, qtyItem);

            m_itemsTable->setItem(r, 4, new QTableWidgetItem(QString::number(it.unitWeightG, 'f', 0)));
            m_itemsTable->setItem(r, 5, makeReadOnly(QString::number(it.unitPriceUsd, 'f', 2)));
            m_itemsTable->setItem(r, 6, makeReadOnly(QStringLiteral("USD")));
        }

        m_btnExport->setEnabled(!ord.items.isEmpty());
        QString mismatchNote;
        if (ord.orderQuantity > 0 && totalUnits != ord.orderQuantity) {
            mismatchNote = tr(" [WARNING: line units %1 ≠ order Qty %2]")
                               .arg(totalUnits)
                               .arg(ord.orderQuantity);
        }
        if (unmappedCount > 0) {
            m_status->setText(
                tr("Order %1: %2 line(s), %3 unit(s) — %4 missing an Amazon SKU (highlighted in brown — fill them in before exporting).%5")
                    .arg(ord.orderCode)
                    .arg(ord.items.size())
                    .arg(totalUnits)
                    .arg(unmappedCount)
                    .arg(mismatchNote));
        } else {
            m_status->setText(
                tr("Order %1: %2 line(s), %3 unit(s), all mapped to Amazon SKUs. Ready to export accounting CSV.%4")
                    .arg(ord.orderCode)
                    .arg(ord.items.size())
                    .arg(totalUnits)
                    .arg(mismatchNote));
        }
    }

    void onItemCellChanged(int row, int col)
    {
        if (m_populatingItems || col != 1 || m_selectedOrderIndex < 0 || m_selectedOrderIndex >= m_orders.size())
            return;
        const auto &ord = m_orders[m_selectedOrderIndex];
        if (row < 0 || row >= ord.items.size())
            return;

        auto *amzItem = m_itemsTable->item(row, 1);
        if (!amzItem)
            return;
        const QString newAmzSku = amzItem->text().trimmed();
        const auto &it = ord.items[row];

        m_populatingItems = true;
        auto guard = qScopeGuard([this] { m_populatingItems = false; });

        if (newAmzSku.isEmpty()) {
            amzItem->setBackground(QBrush(QColor(QStringLiteral("#78350f"))));
        } else {
            amzItem->setBackground(QBrush());
            // Update Title from Amazon catalog if available.
            const QString amzTitle = m_amzTitleByLower.value(newAmzSku.toLower());
            if (!amzTitle.isEmpty() && m_itemsTable->item(row, 2))
                m_itemsTable->item(row, 2)->setText(amzTitle);
            // Remember this mapping in CjSkuMappingStore for future exports & stock sync.
            if (m_mappingStore && (!it.vid.isEmpty() || !it.cjSku.isEmpty())) {
                CjSkuMapping m;
                m.amazonSku    = newAmzSku;
                m.cjVid        = it.vid;
                m.cjPid        = it.pid;
                m.cjVariantSku = it.cjSku;
                m.cjSpu        = CjSkuMappingStore::extractCjSpu(it.cjSku);
                m.variantLabel = it.variantKey;
                m_mappingStore->setMapping(m);
                m_mappingStore->save();
            }
        }
    }

    void onExportInventoryCsv()
    {
        if (m_selectedOrderIndex < 0 || m_selectedOrderIndex >= m_orders.size())
            return;
        const auto &ord = m_orders[m_selectedOrderIndex];
        const QString batchId = m_editBatchId->text().trimmed().isEmpty()
                                    ? ord.orderCode
                                    : m_editBatchId->text().trimmed();

        QList<CjDropshippingApi::AccountingInventoryRow> rows;
        QStringList missingAmzSkus;
        for (int r = 0; r < ord.items.size(); ++r) {
            const QString cjSku  = m_itemsTable->item(r, 0) ? m_itemsTable->item(r, 0)->text().trimmed() : QString();
            const QString amzSku = m_itemsTable->item(r, 1) ? m_itemsTable->item(r, 1)->text().trimmed() : QString();
            const QString title  = m_itemsTable->item(r, 2) ? m_itemsTable->item(r, 2)->text().trimmed() : QString();
            const double weightG = m_itemsTable->item(r, 4) ? m_itemsTable->item(r, 4)->text().trimmed().toDouble() : ord.items[r].unitWeightG;

            if (amzSku.isEmpty()) {
                missingAmzSkus << cjSku;
                continue;
            }
            CjDropshippingApi::AccountingInventoryRow row;
            row.batchId     = batchId;
            row.title       = title;
            row.amazonSku   = amzSku;
            row.quantity    = ord.items[r].quantity;
            row.unitWeightG = weightG;
            row.unitPrice   = ord.items[r].unitPriceUsd;
            row.currency    = QStringLiteral("USD");
            rows.append(row);
        }

        if (!missingAmzSkus.isEmpty()) {
            QMessageBox::warning(
                this, tr("Missing Amazon SKUs"),
                tr("%1 item(s) still have no mapped Amazon SKU:\n%2\n\n"
                   "Fill in the 'Amazon SKU (exported)' column first so CJ SKUs are never exported into your accounting inventory file.")
                    .arg(missingAmzSkus.size())
                    .arg(missingAmzSkus.mid(0, 15).join(QLatin1String(", "))));
            return;
        }
        if (rows.isEmpty()) {
            QMessageBox::information(this, tr("Export Inventory CSV"), tr("No line items to export."));
            return;
        }

        // Default filename matching accounting convention:
        // YYYY-MM-DD__607010__stock-cj-<orderCode>__CJ__<amount>USD.csv
        QString datePart = ord.createDate.left(10);
        if (datePart.size() != 10 || datePart[4] != QLatin1Char('-'))
            datePart = QDate::currentDate().toString(Qt::ISODate);
        const double amt = (ord.totalAmountUsd > 0.0) ? ord.totalAmountUsd : ord.orderAmountUsd;
        const QString defaultFile = QStringLiteral("%1__607010__stock-cj-%2__CJ__%3USD.csv")
                                        .arg(datePart, batchId)
                                        .arg(amt, 0, 'f', 2);
        const QString lastDir = m_settings
                                    ? m_settings->value(QStringLiteral("AmzFbmOffer/lastAccountingCsvDir"),
                                                        m_workingDir.path()).toString()
                                    : m_workingDir.path();
        const QString defaultPath = QDir(lastDir).filePath(defaultFile);

        const QString path = QFileDialog::getSaveFileName(
            this, tr("Export CJ Inventory CSV (Tab-Separated)"),
            defaultPath, tr("CSV files (*.csv);;All files (*)"));
        if (path.isEmpty())
            return;

        QSaveFile f(path);
        if (!f.open(QIODevice::WriteOnly)) {
            QMessageBox::warning(this, tr("Export failed"), f.errorString());
            return;
        }
        f.write(CjDropshippingApi::exportAccountingInventoryTsv(rows).toUtf8());
        if (!f.commit()) {
            QMessageBox::warning(this, tr("Export failed"), f.errorString());
            return;
        }
        if (m_settings)
            m_settings->setValue(QStringLiteral("AmzFbmOffer/lastAccountingCsvDir"), QFileInfo(path).absolutePath());
        m_status->setText(tr("Exported %1 row(s) to %2.").arg(rows.size()).arg(path));
    }

    QString m_apiKey;
    QDir m_workingDir;
    QSettings *m_settings = nullptr;
    CjSkuMappingStore *m_mappingStore = nullptr;
    QHash<QString, QString> m_amzSkuByLower;
    QHash<QString, QString> m_amzTitleByLower;

    QLineEdit *m_editFilter = nullptr;
    QPushButton *m_btnRefresh = nullptr;
    QLabel *m_status = nullptr;
    QTableWidget *m_ordersTable = nullptr;
    QTableWidget *m_itemsTable = nullptr;
    QLineEdit *m_editBatchId = nullptr;
    QPushButton *m_btnExport = nullptr;

    QList<CjDropshippingApi::PrivateOrder> m_orders;
    QSet<QString> m_detailLoadedOrderCodes;
    int m_selectedOrderIndex = -1;
    quint64 m_detailSeq = 0;
    bool m_loading = false;
    bool m_populatingItems = false;
    QCoro::Task<void> m_task;
    QCoro::Task<void> m_detailTask;
};

} // namespace

PaneAmzFbmOffer::PaneAmzFbmOffer(QWidget *parent)
    : PaneAmzFbmOffer(WorkingDirectoryManager::instance()->workingDir(), parent)
{
}

PaneAmzFbmOffer::PaneAmzFbmOffer(const QDir &workingDir, QWidget *parent)
    : QWidget(parent)
    , m_working(workingDir)
    , m_settings(workingDir.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat)
    , m_mappingStore(workingDir)
    , m_model(new TreeAmzFbmOfferModel(this))
    , m_proxy(new AmzFbmOfferViewProxy(this))
{
    setObjectName(QStringLiteral("PaneAmzFbmOffer"));
    m_proxy->setSourceModel(m_model);

    auto *root = new QVBoxLayout(this);

    // 1. Shared CatalogFilterWidget
    m_filterWidget = new CatalogFilterWidget(this);
    m_filterWidget->configurePersistence(&m_settings, QStringLiteral("amzFbmOffer"), defaultFbmPresets());

    auto *btnRefreshFba = new QPushButton(tr("Refresh FBA stock"), this);
    btnRefreshFba->setObjectName(QStringLiteral("buttonRefreshFbaStock"));
    btnRefreshFba->setToolTip(
        tr("Fast parallel bulk MYI reports (~20–40 s) refreshing NA & EU FBA available and inbound stock."));
    m_filterWidget->insertTopBarWidgetBeforeRetrieve(btnRefreshFba);

    // Extra row inside Filtering group: Max FBA stock + Check all / Uncheck all / Expand / Collapse + counter
    auto *extraRow = new QHBoxLayout;
    extraRow->addWidget(new QLabel(tr("Max FBA stock"), this));
    m_spinMaxFbaStock = new QSpinBox(this);
    m_spinMaxFbaStock->setObjectName(QStringLiteral("spinBoxMaxFbaStock"));
    m_spinMaxFbaStock->setRange(-1, 100000);
    m_spinMaxFbaStock->setSpecialValueText(tr("Any"));
    m_spinMaxFbaStock->setValue(-1);
    m_spinMaxFbaStock->setToolTip(tr("Keep only variations with FBA stock ≤ this value (e.g. 0 for out-of-stock sizes)."));
    extraRow->addWidget(m_spinMaxFbaStock);

    extraRow->addSpacing(12);
    auto *btnCheckAll = new QPushButton(tr("Check all"), this);
    btnCheckAll->setObjectName(QStringLiteral("buttonCheckAll"));
    auto *btnUncheckAll = new QPushButton(tr("Uncheck all"), this);
    btnUncheckAll->setObjectName(QStringLiteral("buttonUncheckAll"));
    auto *btnSpecialCheck = new QPushButton(tr("Special check…"), this);
    btnSpecialCheck->setObjectName(QStringLiteral("buttonSpecialCheck"));
    btnSpecialCheck->setToolTip(tr("Check only variations matching selected conditions (e.g. color with sales, no FBA stock)."));
    auto *btnExpandAll = new QPushButton(tr("Expand all"), this);
    auto *btnCollapseAll = new QPushButton(tr("Collapse all"), this);
    extraRow->addWidget(btnCheckAll);
    extraRow->addWidget(btnUncheckAll);
    extraRow->addWidget(btnSpecialCheck);
    extraRow->addWidget(btnExpandAll);
    extraRow->addWidget(btnCollapseAll);

    extraRow->addSpacing(12);
    m_checkHideUnselected = new QCheckBox(tr("Hide unselected"), this);
    m_checkHideUnselected->setObjectName(QStringLiteral("checkHideUnselected"));
    m_checkHideUnselected->setChecked(false); // Always unchecked by default at startup
    m_checkHideUnselected->setToolTip(
        tr("Hide unchecked variations (parent color groups stay visible as long as at least one child is checked)."));
    extraRow->addWidget(m_checkHideUnselected);

    extraRow->addSpacing(12);
    auto *sortGroup = new QButtonGroup(this);
    m_radioSortSmart = new QRadioButton(tr("Smart sorting"), this);
    m_radioSortSmart->setObjectName(QStringLiteral("radioSortSmart"));
    m_radioSortSmart->setChecked(true); // Always checked by default at startup
    m_radioSortSmart->setToolTip(tr("Group by CJ parent and rank by best-selling color (90-day NA + EU + JP sales)."));
    m_radioSortRecent = new QRadioButton(tr("Recent first"), this);
    m_radioSortRecent->setObjectName(QStringLiteral("radioSortRecent"));
    m_radioSortRecent->setToolTip(tr("Sort products by most recent creation date first."));
    sortGroup->addButton(m_radioSortSmart);
    sortGroup->addButton(m_radioSortRecent);
    extraRow->addWidget(m_radioSortSmart);
    extraRow->addWidget(m_radioSortRecent);

    extraRow->addSpacing(12);
    m_labelSelection = new QLabel(this);
    extraRow->addWidget(m_labelSelection);
    extraRow->addStretch(1);
    m_filterWidget->extraRowsLayout()->addLayout(extraRow);

    m_filterWidget->setExtraPresetHooks(
        [this](QJsonObject &o) {
            o[QStringLiteral("maxFbaStock")] = m_spinMaxFbaStock->value();
        },
        [this](const QJsonObject &o) {
            const QSignalBlocker b(m_spinMaxFbaStock);
            m_spinMaxFbaStock->setValue(o.value(QStringLiteral("maxFbaStock")).toInt(-1));
        });

    root->addWidget(m_filterWidget);

    // 2. CJ & FBM rules bar
    auto *rulesBox = new QGroupBox(tr("CJ Pre-Inventory & Amazon FBM Settings"), this);
    auto *rulesLayout = new QVBoxLayout(rulesBox);

    auto *rulesRow1 = new QHBoxLayout;
    rulesRow1->addWidget(new QLabel(tr("CJ Buy Qty:"), this));
    m_spinOrderQty = new QSpinBox(this);
    m_spinOrderQty->setObjectName(QStringLiteral("spinBoxOrderQty"));
    m_spinOrderQty->setRange(0, 999);
    m_spinOrderQty->setValue(m_settings.value(QStringLiteral("AmzFbmOffer/orderQty"), 1).toInt());
    rulesRow1->addWidget(m_spinOrderQty);

    rulesRow1->addWidget(new QLabel(tr("Buy when CJ stock ≤"), this));
    m_spinTriggerMaxStock = new QSpinBox(this);
    m_spinTriggerMaxStock->setObjectName(QStringLiteral("spinBoxTriggerMaxStock"));
    m_spinTriggerMaxStock->setRange(0, 999);
    m_spinTriggerMaxStock->setValue(m_settings.value(QStringLiteral("AmzFbmOffer/triggerMaxStock"), 0).toInt());
    rulesRow1->addWidget(m_spinTriggerMaxStock);

    auto *btnPriceDeltas = new QPushButton(tr("Price Deltas (+EUR by type)…"), this);
    btnPriceDeltas->setObjectName(QStringLiteral("buttonEditPriceDeltas"));
    rulesRow1->addWidget(btnPriceDeltas);

    m_btnAssignCj = new QPushButton(tr("Assign CJ Variants…"), this);
    m_btnAssignCj->setObjectName(QStringLiteral("buttonAssignCjVariants"));
    m_btnAssignCj->setToolTip(tr("Fetch CJ variants for the selected (Parent, Color) group and map each size."));
    rulesRow1->addWidget(m_btnAssignCj);

    m_labelPriceDeltas = new QLabel(this);
    m_labelPriceDeltas->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    rulesRow1->addWidget(m_labelPriceDeltas, 1);
    rulesLayout->addLayout(rulesRow1);

    // Target FBM marketplaces row
    loadMarkets();
    auto *marketsRow = new QHBoxLayout;
    marketsRow->addWidget(new QLabel(tr("Target FBM Markets:"), this));
    for (const Pricing::Market &m : m_markets) {
        auto *cb = new QCheckBox(m.country, this);
        cb->setObjectName(QStringLiteral("checkFbmMarket_") + m.id);
        cb->setToolTip(QStringLiteral("%1 (%2, rate=%3)")
                           .arg(m.id, m.currency)
                           .arg(m.rate > 0 ? QString::number(m.rate, 'g', 6) : tr("missing")));
        const bool defChecked = (m.continent == QLatin1String("Europe") && m.currency == QLatin1String("EUR"));
        cb->setChecked(m_settings.value(QStringLiteral("AmzFbmOffer/fbmMarkets/") + m.id, defChecked).toBool());
        connect(cb, &QCheckBox::toggled, this, [this, id = m.id](bool checked) {
            m_settings.setValue(QStringLiteral("AmzFbmOffer/fbmMarkets/") + id, checked);
        });
        m_fbmMarketChecks.insert(m.id, cb);
        marketsRow->addWidget(cb);
    }
    marketsRow->addStretch(1);
    rulesLayout->addLayout(marketsRow);
    root->addWidget(rulesBox);

    // 3. Tree view
    m_treeView = new QTreeView(this);
    m_treeView->setObjectName(QStringLiteral("treeAmzFbmOffer"));
    m_treeView->setModel(m_proxy);
    m_treeView->setAlternatingRowColors(true);
    m_treeView->setExpandsOnDoubleClick(false);
    m_treeView->setIconSize(QSize(42, 42));
    m_treeView->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_treeView->setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed);
    connect(m_treeView, &QTreeView::doubleClicked, this, [this](const QModelIndex &proxyIdx) {
        if (!proxyIdx.isValid() || proxyIdx.column() != TreeAmzFbmOfferModel::ColImageSku)
            return;
        const bool isGroup = proxyIdx.data(TreeAmzFbmOfferModel::IsGroupRole).toBool();
        const QString text = isGroup
                                 ? proxyIdx.data(TreeAmzFbmOfferModel::CjParentSpuRole).toString()
                                 : proxyIdx.data(TreeAmzFbmOfferModel::SkuRole).toString();
        if (text.isEmpty())
            return;
        // Close any previous copy overlay first.
        if (auto *existing = m_treeView->viewport()->findChild<QLineEdit *>(QStringLiteral("lineEditCopySku")))
            existing->deleteLater();
        auto *copyEdit = new ReadOnlyCopyLineEdit(text, m_treeView->viewport());
        copyEdit->setGeometry(m_treeView->visualRect(proxyIdx));
        copyEdit->show();
        copyEdit->setFocus(Qt::MouseFocusReason);
        copyEdit->selectAll();
        connect(m_treeView->verticalScrollBar(), &QScrollBar::valueChanged, copyEdit, &QObject::deleteLater);
        connect(m_treeView->horizontalScrollBar(), &QScrollBar::valueChanged, copyEdit, &QObject::deleteLater);
    });
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColImageSku, 250);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColColorSize, 110);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColSalesNa, 58);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColSalesEu, 58);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColSalesJp, 58);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColSalesTotal, 68);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColCreated, 88);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColCjVariant, 155);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColFbaNa, 62);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColInbNa, 58);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColFbaEu, 62);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColInbEu, 58);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColCjStock, 64);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColBuyQty, 60);
    m_treeView->setColumnWidth(TreeAmzFbmOfferModel::ColFbmStatus, 235);
    root->addWidget(m_treeView, 1);

    // 4. Bottom action bar + status
    auto *actionBar = new QHBoxLayout;
    m_btnCreateCjOrder = new QPushButton(tr("Create CJ Pre-Inventory Order (Unpaid)"), this);
    m_btnCreateCjOrder->setObjectName(QStringLiteral("buttonCreateCjOrder"));
    m_btnCreateCjOrder->setToolTip(
        tr("Creates an UNPAID CJ private inventory order for checked rows with Buy Qty > 0. Never pays automatically."));
    actionBar->addWidget(m_btnCreateCjOrder);

    m_btnViewCjOrders = new QPushButton(tr("View CJ Orders…"), this);
    m_btnViewCjOrders->setObjectName(QStringLiteral("buttonViewCjOrders"));
    m_btnViewCjOrders->setToolTip(
        tr("Inspect your CJ Private Inventory (SY) orders and export tab-separated accounting inventory CSVs using Amazon SKUs."));
    actionBar->addWidget(m_btnViewCjOrders);

    m_btnExportCjCsv = new QPushButton(tr("Export CJ Order CSV"), this);
    m_btnExportCjCsv->setObjectName(QStringLiteral("buttonExportCjCsv"));
    actionBar->addWidget(m_btnExportCjCsv);

    actionBar->addSpacing(16);
    m_btnSyncCjAndFbm = new QPushButton(tr("Retrieve CJ Stock && Create/Update FBM Offers"), this);
    m_btnSyncCjAndFbm->setObjectName(QStringLiteral("buttonSyncCjAndFbm"));
    m_btnSyncCjAndFbm->setToolTip(
        tr("Retrieves all CJ private inventory stock, then previews every CJ SKU (and existing <sku>-FBM offers) to create new FBM offers (PUT LISTING_OFFER_ONLY) or update quantities (PATCH)."));
    actionBar->addWidget(m_btnSyncCjAndFbm);
    actionBar->addStretch(1);
    root->addLayout(actionBar);

    m_labelStatus = new QLabel(this);
    m_labelStatus->setWordWrap(true);
    root->addWidget(m_labelStatus);

    // Wire model & controls
    m_mappingStore.load();
    m_model->setMappingStore(&m_mappingStore);
    m_model->setMarkets(m_markets);
    loadPriceDeltas();
    m_model->setOrderRules(m_spinOrderQty->value(), m_spinTriggerMaxStock->value());
    loadCachedRegionalSales();
    loadCachedRegionalInventory();
    loadCachedCjStock();
    loadCachedCatalogAndSales();

    m_filterWidget->loadCurrentPreset();

    connect(m_filterWidget, &CatalogFilterWidget::filterChanged, this, &PaneAmzFbmOffer::applyFilter);
    connect(m_filterWidget, &CatalogFilterWidget::retrieveRequested, this, [this] {
        if (!m_busy)
            m_task = retrieveCatalogAndSales();
    });
    connect(btnRefreshFba, &QPushButton::clicked, this, [this] {
        if (!m_busy)
            m_task = refreshFbaStockOnly();
    });
    connect(m_spinMaxFbaStock, qOverload<int>(&QSpinBox::valueChanged), this, &PaneAmzFbmOffer::applyFilter);
    connect(m_spinOrderQty, qOverload<int>(&QSpinBox::valueChanged), this, [this](int val) {
        m_settings.setValue(QStringLiteral("AmzFbmOffer/orderQty"), val);
        m_model->setOrderRules(m_spinOrderQty->value(), m_spinTriggerMaxStock->value());
        m_treeView->expandAll();
    });
    connect(m_spinTriggerMaxStock, qOverload<int>(&QSpinBox::valueChanged), this, [this](int val) {
        m_settings.setValue(QStringLiteral("AmzFbmOffer/triggerMaxStock"), val);
        m_model->setOrderRules(m_spinOrderQty->value(), m_spinTriggerMaxStock->value());
        m_treeView->expandAll();
    });

    connect(btnCheckAll, &QPushButton::clicked, m_model, &TreeAmzFbmOfferModel::checkAll);
    connect(btnUncheckAll, &QPushButton::clicked, m_model, &TreeAmzFbmOfferModel::uncheckAll);
    connect(btnSpecialCheck, &QPushButton::clicked, this, &PaneAmzFbmOffer::onSpecialCheck);
    connect(btnExpandAll, &QPushButton::clicked, m_treeView, &QTreeView::expandAll);
    connect(btnCollapseAll, &QPushButton::clicked, m_treeView, &QTreeView::collapseAll);
    connect(m_model, &TreeAmzFbmOfferModel::selectionSummaryChanged, this, [this] {
        m_proxy->refreshFilter();
        updateSelectionSummary();
        if (m_proxy->hideUnselected())
            m_treeView->expandAll();
    });
    connect(m_checkHideUnselected, &QCheckBox::toggled, this, [this](bool hide) {
        m_proxy->setHideUnselected(hide);
        m_treeView->expandAll();
    });
    connect(m_radioSortSmart, &QRadioButton::toggled, this, [this](bool checked) {
        if (checked) {
            m_model->setSortMode(TreeAmzFbmOfferModel::SortMode::Smart);
            m_treeView->expandAll();
        }
    });
    connect(m_radioSortRecent, &QRadioButton::toggled, this, [this](bool checked) {
        if (checked) {
            m_model->setSortMode(TreeAmzFbmOfferModel::SortMode::RecentFirst);
            m_treeView->expandAll();
        }
    });

    connect(btnPriceDeltas, &QPushButton::clicked, this, &PaneAmzFbmOffer::onEditPriceDeltas);
    connect(m_btnAssignCj, &QPushButton::clicked, this, &PaneAmzFbmOffer::onAssignCjVariants);
    connect(m_btnViewCjOrders, &QPushButton::clicked, this, &PaneAmzFbmOffer::onViewCjOrders);
    connect(m_btnExportCjCsv, &QPushButton::clicked, this, &PaneAmzFbmOffer::onExportCjCsv);
    connect(m_btnCreateCjOrder, &QPushButton::clicked, this, [this] {
        if (!m_busy)
            m_task = createCjPreInventoryOrder();
    });
    connect(m_btnSyncCjAndFbm, &QPushButton::clicked, this, [this] {
        if (!m_busy)
            m_task = retrieveCjStockAndSyncFbm();
    });

    m_loading = false;
    applyFilter();
}

PaneAmzFbmOffer::~PaneAmzFbmOffer()
{
    if (m_cancelled)
        *m_cancelled = true;
    m_task = {};
}

void PaneAmzFbmOffer::loadMarkets()
{
    m_markets.clear();
    TableCurrencyRates rates;
    QSettings legacyRates;
    for (const auto &entry : rates.entries()) {
        const QString continent = (entry.country == QLatin1String("US") || entry.country == QLatin1String("CA")
                                   || entry.country == QLatin1String("MX") || entry.country == QLatin1String("BR"))
                                      ? QStringLiteral("Americas")
                                      : (entry.country == QLatin1String("AE") || entry.country == QLatin1String("SA"))
                                            ? QStringLiteral("Middle East")
                                            : QStringLiteral("Europe");
        Pricing::Market m{entry.marketplaceId, entry.country, entry.currency, continent};
        const QString rateKey = QStringLiteral("pricingEditor/rates/") + m.id;
        m.rate = (m.currency == QLatin1String("EUR"))
                     ? 1.0
                     : m_settings.value(rateKey, legacyRates.value(QStringLiteral("pricing/rates/") + m.id + QStringLiteral("/rate"), -1)).toDouble();
        m.enabled = true;
        m_markets << m;
    }
    m_markets << Pricing::Market{
        QStringLiteral("A1VC38T7YXB528"), QStringLiteral("JP"), QStringLiteral("JPY"), QStringLiteral("Asia"),
        m_settings.value(QStringLiteral("pricingEditor/rates/A1VC38T7YXB528"), -1.0).toDouble(), true};
}

void PaneAmzFbmOffer::loadPriceDeltas()
{
    m_priceDeltasEur.clear();
    m_settings.beginGroup(QStringLiteral("AmzFbmOffer/priceDeltaEur"));
    const QStringList keys = m_settings.childKeys();
    for (const QString &k : keys)
        m_priceDeltasEur.insert(k.trimmed().toUpper(), qMax(0.0, m_settings.value(k).toDouble()));
    m_settings.endGroup();

    if (m_priceDeltasEur.isEmpty()) {
        m_priceDeltasEur.insert(QStringLiteral("SHOE"), 10.0);
        m_priceDeltasEur.insert(QStringLiteral("SHOES"), 10.0);
        m_priceDeltasEur.insert(QStringLiteral("BOOT"), 15.0);
        savePriceDeltas();
    }
    m_model->setPriceDeltaEurByProductType(m_priceDeltasEur);
    updatePriceDeltasSummary();
}

void PaneAmzFbmOffer::savePriceDeltas()
{
    m_settings.beginGroup(QStringLiteral("AmzFbmOffer/priceDeltaEur"));
    m_settings.remove(QString());
    for (auto it = m_priceDeltasEur.cbegin(); it != m_priceDeltasEur.cend(); ++it)
        m_settings.setValue(it.key().trimmed().toUpper(), it.value());
    m_settings.endGroup();
    m_settings.sync();
    m_model->setPriceDeltaEurByProductType(m_priceDeltasEur);
    updatePriceDeltasSummary();
}

void PaneAmzFbmOffer::updatePriceDeltasSummary()
{
    QStringList parts;
    QStringList keys = m_priceDeltasEur.keys();
    keys.sort();
    for (const QString &k : keys)
        parts << QStringLiteral("%1 +%2€").arg(k).arg(m_priceDeltasEur.value(k), 0, 'f', 0);
    m_labelPriceDeltas->setText(parts.isEmpty() ? tr("No type deltas (+0€)") : parts.join(QStringLiteral(", ")));
}

void PaneAmzFbmOffer::loadCachedRegionalSales()
{
    m_regionalSalesBySkuLower.clear();
    QFile f(m_working.filePath(QStringLiteral("fbm/regional_sales_90d.json")));
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
    const QJsonObject skus = root.value(QStringLiteral("skus")).toObject();
    for (auto it = skus.constBegin(); it != skus.constEnd(); ++it) {
        const QJsonObject o = it.value().toObject();
        TreeAmzFbmOfferModel::RegionalSales rs;
        rs.na = o.value(QStringLiteral("na")).toInt(0);
        rs.eu = o.value(QStringLiteral("eu")).toInt(0);
        rs.jp = o.value(QStringLiteral("jp")).toInt(0);
        m_regionalSalesBySkuLower.insert(it.key().toLower(), rs);
    }
}

void PaneAmzFbmOffer::saveCachedRegionalSales() const
{
    const QString path = m_working.filePath(QStringLiteral("fbm/regional_sales_90d.json"));
    QDir().mkpath(QFileInfo(path).absolutePath());
    QJsonObject skus;
    for (auto it = m_regionalSalesBySkuLower.cbegin(); it != m_regionalSalesBySkuLower.cend(); ++it) {
        skus.insert(it.key(), QJsonObject{
            {QStringLiteral("na"), it.value().na},
            {QStringLiteral("eu"), it.value().eu},
            {QStringLiteral("jp"), it.value().jp},
        });
    }
    QJsonObject root{
        {QStringLiteral("updatedUtc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
        {QStringLiteral("skus"), skus},
    };
    QSaveFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        f.commit();
    }
}

void PaneAmzFbmOffer::loadCachedRegionalInventory()
{
    m_regionalInvBySkuLower.clear();
    QFile f(m_working.filePath(QStringLiteral("fbm/regional_inventory.json")));
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
    const QJsonObject skus = root.value(QStringLiteral("skus")).toObject();
    for (auto it = skus.constBegin(); it != skus.constEnd(); ++it) {
        const QJsonObject o = it.value().toObject();
        TreeAmzFbmOfferModel::RegionalInventory inv;
        inv.naAvail   = o.value(QStringLiteral("naAvail")).toInt(-1);
        inv.naInbound = o.value(QStringLiteral("naInb")).toInt(-1);
        inv.euAvail   = o.value(QStringLiteral("euAvail")).toInt(-1);
        inv.euInbound = o.value(QStringLiteral("euInb")).toInt(-1);
        inv.jpAvail   = o.value(QStringLiteral("jpAvail")).toInt(-1);
        inv.jpInbound = o.value(QStringLiteral("jpInb")).toInt(-1);
        m_regionalInvBySkuLower.insert(it.key().toLower(), inv);
    }
}

void PaneAmzFbmOffer::saveCachedRegionalInventory() const
{
    const QString path = m_working.filePath(QStringLiteral("fbm/regional_inventory.json"));
    QDir().mkpath(QFileInfo(path).absolutePath());
    QJsonObject skus;
    for (auto it = m_regionalInvBySkuLower.cbegin(); it != m_regionalInvBySkuLower.cend(); ++it) {
        skus.insert(it.key(), QJsonObject{
            {QStringLiteral("naAvail"), it.value().naAvail},
            {QStringLiteral("naInb"),   it.value().naInbound},
            {QStringLiteral("euAvail"), it.value().euAvail},
            {QStringLiteral("euInb"),   it.value().euInbound},
            {QStringLiteral("jpAvail"), it.value().jpAvail},
            {QStringLiteral("jpInb"),   it.value().jpInbound},
        });
    }
    QJsonObject root{
        {QStringLiteral("updatedUtc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
        {QStringLiteral("skus"), skus},
    };
    QSaveFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        f.commit();
    }
}

void PaneAmzFbmOffer::loadCachedCjStock()
{
    m_cjStockBySkuLower.clear();
    m_cachedCjStockVariants.clear();
    QFile f(m_working.filePath(QStringLiteral("fbm/cj_stock_cache.json")));
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
    const QJsonArray varArr = root.value(QStringLiteral("variants")).toArray();
    for (const QJsonValue &v : varArr) {
        const QJsonObject o = v.toObject();
        CjDropshippingApi::PrivateStock ps;
        ps.uid            = o.value(QStringLiteral("uid")).toString();
        ps.privateOrderId = o.value(QStringLiteral("privateOrderId")).toString();
        ps.vid            = o.value(QStringLiteral("vid")).toString();
        ps.pid            = o.value(QStringLiteral("pid")).toString();
        ps.sku            = o.value(QStringLiteral("sku")).toString();
        ps.storageId      = o.value(QStringLiteral("storageId")).toString();
        ps.available      = o.value(QStringLiteral("available")).toInt(0);
        ps.lockQuantity   = o.value(QStringLiteral("lockQuantity")).toInt(0);
        ps.productName    = o.value(QStringLiteral("productName")).toString();
        ps.variantKey     = o.value(QStringLiteral("variantKey")).toString();
        ps.imageUrl       = o.value(QStringLiteral("imageUrl")).toString();
        if (ps.available > 0 && (!ps.vid.isEmpty() || !ps.sku.isEmpty()))
            m_cachedCjStockVariants.append(std::move(ps));
    }

    if (!m_cachedCjStockVariants.isEmpty()) {
        // Recompute stock index cleanly from aggregated variants so updated mappings take effect immediately.
        const auto agg = TreeAmzFbmOfferModel::aggregateCjPrivateStock(m_cachedCjStockVariants, &m_mappingStore);
        m_cjStockBySkuLower = agg.stockByKeyLower;
    } else {
        const QJsonObject stock = root.value(QStringLiteral("stock")).toObject();
        for (auto it = stock.constBegin(); it != stock.constEnd(); ++it)
            m_cjStockBySkuLower.insert(it.key().toLower(), it.value().toInt(0));
    }
    m_model->setCjStockBySkuLower(m_cjStockBySkuLower);
}

void PaneAmzFbmOffer::saveCachedCjStock() const
{
    const QString path = m_working.filePath(QStringLiteral("fbm/cj_stock_cache.json"));
    QDir().mkpath(QFileInfo(path).absolutePath());
    QJsonObject stock;
    for (auto it = m_cjStockBySkuLower.cbegin(); it != m_cjStockBySkuLower.cend(); ++it)
        stock.insert(it.key(), it.value());
    QJsonArray variants;
    for (const auto &ps : m_cachedCjStockVariants) {
        variants.append(QJsonObject{
            {QStringLiteral("uid"),            ps.uid},
            {QStringLiteral("privateOrderId"), ps.privateOrderId},
            {QStringLiteral("vid"),            ps.vid},
            {QStringLiteral("pid"),            ps.pid},
            {QStringLiteral("sku"),            ps.sku},
            {QStringLiteral("storageId"),      ps.storageId},
            {QStringLiteral("available"),      ps.available},
            {QStringLiteral("lockQuantity"),   ps.lockQuantity},
            {QStringLiteral("productName"),    ps.productName},
            {QStringLiteral("variantKey"),     ps.variantKey},
            {QStringLiteral("imageUrl"),       ps.imageUrl},
        });
    }
    QJsonObject root{
        {QStringLiteral("version"),    2},
        {QStringLiteral("updatedUtc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
        {QStringLiteral("stock"),      stock},
        {QStringLiteral("variants"),   variants},
    };
    QSaveFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        f.commit();
    }
}

void PaneAmzFbmOffer::loadCachedCatalogAndSales()
{
    AmazonPricingRepository repo(m_working, pricingCredentials(false));
    m_cachedRows = repo.cachedRows(m_markets);
    m_parentSkuBySkuLower = extractParentSkusFromRows(m_cachedRows);

    // 1. Hydrate per-region FBA available + inbound stock.
    //    Priority 1: fbm/regional_inventory.json (NA & EU available + inbound)
    //    Priority 2: AmazonCache/inventory (EU available + inbound from Marketplaces tab)
    //    Priority 3: rowStats / PaneStoreStockCache/available (legacy EU available fallback)
    QHash<QString, TreeAmzFbmOfferModel::RegionalInventory> effectiveInv = m_regionalInvBySkuLower;
    QStringList invSources;
    if (!effectiveInv.isEmpty())
        invSources << tr("fbm/regional_inventory.json");

    const QJsonArray amzCacheInv =
        QJsonDocument::fromJson(m_settings.value(QStringLiteral("AmazonCache/inventory")).toString().toUtf8()).array();
    int euFromAmzCache = 0;
    for (const QJsonValue &v : amzCacheInv) {
        const QJsonObject o = v.toObject();
        const QString skuLower = o.value(QStringLiteral("sku")).toString().trimmed().toLower();
        if (skuLower.isEmpty())
            continue;
        auto &dest = effectiveInv[skuLower];
        if (dest.euAvail < 0 && o.contains(QStringLiteral("available"))) {
            dest.euAvail = o.value(QStringLiteral("available")).toInt(0);
            ++euFromAmzCache;
        }
        if (dest.euInbound < 0 && o.contains(QStringLiteral("inbound")))
            dest.euInbound = o.value(QStringLiteral("inbound")).toInt(0);
    }
    if (euFromAmzCache > 0)
        invSources << tr("AmazonCache/inventory (EU)");

    const QJsonObject legacyAvail =
        QJsonDocument::fromJson(m_settings.value(QStringLiteral("PaneStoreStockCache/available")).toString().toUtf8()).object();
    for (auto &row : m_cachedRows) {
        const QString skuLower = row.sku.trimmed().toLower();
        auto invIt = effectiveInv.find(skuLower);
        if (invIt != effectiveInv.end() && invIt->totalKnownAvailable() >= 0) {
            row.available = invIt->totalKnownAvailable();
            continue;
        }
        if (row.available >= 0)
            continue;
        if (row.anyScopeAvailable >= 0) {
            row.available = row.anyScopeAvailable;
        } else if (legacyAvail.contains(skuLower)) {
            row.available = legacyAvail.value(skuLower).toInt(-1);
        }
    }
    m_invSourceSummary = invSources.isEmpty()
                             ? tr("FBA stock: click Refresh FBA stock")
                             : tr("FBA stock: %1").arg(invSources.join(QStringLiteral(" + ")));

    // 2. Build effective 90-day regional sales (NA / EU / JP) from cached sources:
    //    Priority 1: fbm/regional_sales_90d.json (explicit Retrieve data on this tab)
    //    Priority 2: AmazonDataCache "sales90Report" (bulk regional reports from Pricing)
    //    Priority 3: stores/sales_v2.json (Store tab 30-day regional slices across NA / EU / JP)
    //    Priority 4: PaneStoreStockCache/sales90 (legacy EU 90d sales by SKU)
    QHash<QString, TreeAmzFbmOfferModel::RegionalSales> effectiveSales = m_regionalSalesBySkuLower;
    QStringList sourcesUsed;
    if (!effectiveSales.isEmpty())
        sourcesUsed << tr("fbm/regional_sales_90d.json");

    if (effectiveSales.isEmpty()) {
        // Priority 2: sales90Report records from AmazonDataCache
        bool anyReport = false;
        for (const QJsonObject &rec : repo.cache().all(QStringLiteral("sales90Report"))) {
            const QJsonObject counts = rec.value(QStringLiteral("payload")).toObject().value(QStringLiteral("counts")).toObject();
            for (auto mpIt = counts.constBegin(); mpIt != counts.constEnd(); ++mpIt) {
                const QString region = AmazonCatalogApi::lwaRegionForMarketplace(mpIt.key());
                const QJsonObject bySku = mpIt.value().toObject();
                for (auto sIt = bySku.constBegin(); sIt != bySku.constEnd(); ++sIt) {
                    const int units = sIt.value().toInt(0);
                    if (units <= 0)
                        continue;
                    const QString skuLower = sIt.key().trimmed().toLower();
                    auto &rs = effectiveSales[skuLower];
                    if (region == QLatin1String("NA"))      rs.na += units;
                    else if (region == QLatin1String("JP")) rs.jp += units;
                    else                                    rs.eu += units;
                    anyReport = true;
                }
            }
        }
        if (anyReport)
            sourcesUsed << tr("Pricing 90d report cache");

        // Priority 3: stores/sales_v2.json (NA / EU / JP ASIN slices — mapped to primary base SKU to avoid double-counting)
        QFile sv2(m_working.filePath(QStringLiteral("stores/sales_v2.json")));
        if (sv2.open(QIODevice::ReadOnly)) {
            QString endIso;
            const auto byAsin = TreeAmzFbmOfferModel::parseStoreSalesV2Last90Days(sv2.readAll(), &endIso);
            if (!byAsin.isEmpty()) {
                QHash<QString, QString> primaryBaseSkuByAsinUpper;
                for (const auto &row : m_cachedRows) {
                    const QString sku = row.sku.trimmed();
                    const QString asinUpper = row.asin.trimmed().toUpper();
                    if (sku.isEmpty() || asinUpper.isEmpty()
                        || AmazonCatalogApi::isRefurbishedSku(sku)
                        || TreeAmzFbmOfferModel::isFbmSku(sku)) {
                        continue;
                    }
                    if (!primaryBaseSkuByAsinUpper.contains(asinUpper))
                        primaryBaseSkuByAsinUpper.insert(asinUpper, sku.toLower());
                }
                int mappedAsins = 0;
                for (auto it = byAsin.constBegin(); it != byAsin.constEnd(); ++it) {
                    const QString skuLower = primaryBaseSkuByAsinUpper.value(it.key());
                    if (skuLower.isEmpty())
                        continue;
                    auto &dest = effectiveSales[skuLower];
                    if (dest.na == 0) dest.na = it.value().na;
                    if (dest.eu == 0) dest.eu = it.value().eu;
                    if (dest.jp == 0) dest.jp = it.value().jp;
                    ++mappedAsins;
                }
                if (mappedAsins > 0) {
                    sourcesUsed << (endIso.isEmpty() ? tr("stores/sales_v2.json")
                                                     : tr("stores/sales_v2.json (through %1)").arg(endIso));
                }
            }
        }

        // Priority 4: PaneStoreStockCache/sales90 (EU fallback for any SKU still missing EU sales)
        const QJsonObject legacySales =
            QJsonDocument::fromJson(m_settings.value(QStringLiteral("PaneStoreStockCache/sales90")).toString().toUtf8()).object();
        if (!legacySales.isEmpty()) {
            int filledLegacy = 0;
            for (const auto &row : m_cachedRows) {
                const QString skuLower = row.sku.trimmed().toLower();
                if (skuLower.isEmpty() || AmazonCatalogApi::isRefurbishedSku(row.sku))
                    continue;
                const int eu90 = legacySales.value(skuLower).toInt(0);
                if (eu90 > 0 && effectiveSales.value(skuLower).eu == 0) {
                    effectiveSales[skuLower].eu = eu90;
                    ++filledLegacy;
                }
            }
            if (filledLegacy > 0)
                sourcesUsed << tr("PaneStoreStockCache/sales90");
        }
    }

    m_salesSourceSummary = sourcesUsed.isEmpty()
                               ? tr("No cached 90d sales found — click Retrieve data.")
                               : tr("90d sales loaded from: %1").arg(sourcesUsed.join(QStringLiteral(" + ")));

    rebuildFilterChoices();
    m_model->setCatalogData(m_cachedRows, m_parentSkuBySkuLower, effectiveSales, effectiveInv);
    m_treeView->expandAll();
}

void PaneAmzFbmOffer::rebuildFilterChoices()
{
    QSet<QString> brands, types;
    for (const auto &r : m_cachedRows) {
        if (!r.brand.isEmpty())
            brands.insert(r.brand);
        if (!r.productType.isEmpty())
            types.insert(r.productType);
    }
    m_filterWidget->setAvailableChoices(brands, types);
}

void PaneAmzFbmOffer::applyFilter()
{
    if (m_loading)
        return;
    m_model->setFilter(m_filterWidget->currentFilter(), m_spinMaxFbaStock->value());
    m_filterWidget->saveCurrentPreset();
    m_treeView->expandAll();
    updateSelectionSummary();
}

void PaneAmzFbmOffer::updateSelectionSummary()
{
    const int checked = m_model->checkedVariationCount();
    const int total   = m_model->totalVariationCount();
    const int groups  = m_model->groups().size();
    m_labelSelection->setText(tr("%1 / %2 variations checked (%3 color groups)").arg(checked).arg(total).arg(groups));
    m_labelStatus->setText(
        tr("Showing %1 color group(s), %2 variation(s) (%3 checked). %4 · %5")
            .arg(groups)
            .arg(total)
            .arg(checked)
            .arg(m_salesSourceSummary, m_invSourceSummary));
}

QList<Pricing::Market> PaneAmzFbmOffer::enabledFbmMarkets() const
{
    QList<Pricing::Market> out;
    for (Pricing::Market m : m_markets) {
        const auto *cb = m_fbmMarketChecks.value(m.id, nullptr);
        m.enabled = cb && cb->isChecked();
        if (m.enabled)
            out.append(m);
    }
    return out;
}

QList<CjDropshippingApi::PreOrderItem>
PaneAmzFbmOffer::buildCheckedPreOrderItems(QStringList *missingVidSkus) const
{
    QList<CjDropshippingApi::PreOrderItem> items;
    const auto checked = m_model->checkedVariations();
    for (const auto &v : checked) {
        if (v.suggestedBuyQty <= 0)
            continue;
        if ((v.cjVid.trimmed().isEmpty() || v.cjPid.trimmed().isEmpty()) && missingVidSkus)
            missingVidSkus->append(v.sku);
        CjDropshippingApi::PreOrderItem it;
        it.amazonSku  = v.sku;
        it.pid        = v.cjPid.trimmed();
        it.vid        = v.cjVid.trimmed();
        it.variantSku = v.cjVariantSku.trimmed();
        it.quantity   = v.suggestedBuyQty;
        items.append(it);
    }
    return items;
}

QString PaneAmzFbmOffer::cjApiKey() const
{
    return SettingsTable::instance()->value(CjSettingsSection::KEY_API_KEY).trimmed();
}

QString PaneAmzFbmOffer::cjStorageId() const
{
    return SettingsTable::instance()->value(CjSettingsSection::KEY_STORAGE_ID).trimmed();
}

AmazonPricingRepository::Credentials PaneAmzFbmOffer::pricingCredentials(bool includeSecrets) const
{
    AmazonPricingRepository::Credentials c;
    c.sellerEu = m_settings.value(SettingsTable::KEY_EU_SELLER_ID).toString();
    c.sellerNa = m_settings.value(SettingsTable::KEY_NA_SELLER_ID).toString();
    c.sellerAe = m_settings.value(SettingsTable::KEY_AE_SELLER_ID).toString();
    c.sellerSa = m_settings.value(SettingsTable::KEY_SA_SELLER_ID).toString();
    if (includeSecrets) {
        const auto *s = SettingsTable::instance();
        c.client  = s->value(SettingsTable::KEY_LWA_CLIENT_ID);
        c.secret  = s->value(SettingsTable::KEY_LWA_CLIENT_SECRET);
        c.tokenEu = s->value(SettingsTable::KEY_EU_LWA_REFRESH_TOKEN);
        c.tokenNa = s->value(SettingsTable::KEY_NA_LWA_REFRESH_TOKEN);
        c.tokenAe = s->value(SettingsTable::KEY_AE_LWA_REFRESH_TOKEN);
        c.tokenSa = s->value(SettingsTable::KEY_SA_LWA_REFRESH_TOKEN);
    }
    return c;
}

std::unique_ptr<AmazonCatalogApi> PaneAmzFbmOffer::createCatalogApi() const
{
    const auto *s = SettingsTable::instance();
    auto api = std::make_unique<AmazonCatalogApi>(
        s->value(SettingsTable::KEY_LWA_CLIENT_ID),
        s->value(SettingsTable::KEY_LWA_CLIENT_SECRET),
        s->value(SettingsTable::KEY_EU_LWA_REFRESH_TOKEN),
        s->value(SettingsTable::KEY_NA_LWA_REFRESH_TOKEN),
        s->value(SettingsTable::KEY_JP_LWA_REFRESH_TOKEN),
        m_settings.value(SettingsTable::KEY_EU_SELLER_ID).toString(),
        m_settings.value(SettingsTable::KEY_NA_SELLER_ID).toString(),
        m_settings.value(SettingsTable::KEY_JP_SELLER_ID).toString());
    api->setMiddleEastCredentials(
        s->value(SettingsTable::KEY_AE_LWA_REFRESH_TOKEN),
        m_settings.value(SettingsTable::KEY_AE_SELLER_ID).toString(),
        s->value(SettingsTable::KEY_SA_LWA_REFRESH_TOKEN),
        m_settings.value(SettingsTable::KEY_SA_SELLER_ID).toString());
    return api;
}

void PaneAmzFbmOffer::onSpecialCheck()
{
    QDialog dlg(this);
    dlg.setWindowTitle(tr("Special check"));
    dlg.setMinimumWidth(360);

    auto *lay = new QVBoxLayout(&dlg);
    lay->addWidget(new QLabel(
        tr("Check only variations matching ALL selected flags (others will be unchecked):"),
        &dlg));

    auto *cbColorSales = new QCheckBox(tr("Color with sales only"), &dlg);
    cbColorSales->setObjectName(QStringLiteral("checkSpecialColorWithSales"));
    cbColorSales->setToolTip(tr("Parent color group has 90-day total sales > 0 across all sizes."));
    cbColorSales->setChecked(
        m_settings.value(QStringLiteral("AmzFbmOffer/specialCheck/colorWithSalesOnly"), true).toBool());
    lay->addWidget(cbColorSales);

    auto *cbNoFbaNa = new QCheckBox(tr("No FBA NA inventory"), &dlg);
    cbNoFbaNa->setObjectName(QStringLiteral("checkSpecialNoFbaNa"));
    cbNoFbaNa->setToolTip(tr("Variation has no NA FBA available stock (FBA NA is 0 or —)."));
    cbNoFbaNa->setChecked(
        m_settings.value(QStringLiteral("AmzFbmOffer/specialCheck/noFbaNaOnly"), false).toBool());
    lay->addWidget(cbNoFbaNa);

    auto *cbNoInbNa = new QCheckBox(tr("No FBA NA inbound"), &dlg);
    cbNoInbNa->setObjectName(QStringLiteral("checkSpecialNoInbNa"));
    cbNoInbNa->setToolTip(tr("Variation has no NA FBA inbound stock (Inb NA is 0 or —)."));
    cbNoInbNa->setChecked(
        m_settings.value(QStringLiteral("AmzFbmOffer/specialCheck/noInbNaOnly"), false).toBool());
    lay->addWidget(cbNoInbNa);

    auto *cbNoFbaEu = new QCheckBox(tr("No FBA EU inventory"), &dlg);
    cbNoFbaEu->setObjectName(QStringLiteral("checkSpecialNoFbaEu"));
    cbNoFbaEu->setToolTip(tr("Variation has no EU FBA available stock (FBA EU is 0 or —)."));
    cbNoFbaEu->setChecked(
        m_settings.value(QStringLiteral("AmzFbmOffer/specialCheck/noFbaEuOnly"), true).toBool());
    lay->addWidget(cbNoFbaEu);

    auto *cbNoInbEu = new QCheckBox(tr("No FBA EU inbound"), &dlg);
    cbNoInbEu->setObjectName(QStringLiteral("checkSpecialNoInbEu"));
    cbNoInbEu->setToolTip(tr("Variation has no EU FBA inbound stock (Inb EU is 0 or —)."));
    cbNoInbEu->setChecked(
        m_settings.value(QStringLiteral("AmzFbmOffer/specialCheck/noInbEuOnly"), true).toBool());
    lay->addWidget(cbNoInbEu);

    auto *previewLbl = new QLabel(&dlg);
    previewLbl->setStyleSheet(QStringLiteral("color: #aaa; margin-top: 6px;"));
    lay->addWidget(previewLbl);

    auto *box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    auto *okBtn = box->button(QDialogButtonBox::Ok);
    connect(box, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    lay->addWidget(box);

    auto currentCriteria = [&]() {
        TreeAmzFbmOfferModel::SpecialCheckCriteria c;
        c.colorWithSalesOnly = cbColorSales->isChecked();
        c.noFbaNaOnly        = cbNoFbaNa->isChecked();
        c.noInbNaOnly        = cbNoInbNa->isChecked();
        c.noFbaEuOnly        = cbNoFbaEu->isChecked();
        c.noInbEuOnly        = cbNoInbEu->isChecked();
        return c;
    };
    auto updatePreview = [&]() {
        const auto c = currentCriteria();
        const bool anySelected = c.anyEnabled();
        if (okBtn)
            okBtn->setEnabled(anySelected);
        if (!anySelected) {
            previewLbl->setText(tr("Select at least one flag."));
        } else {
            const int matches = m_model->countMatchingSpecialCheck(c);
            previewLbl->setText(tr("Matches %1 / %2 visible variation(s).")
                                    .arg(matches)
                                    .arg(m_model->totalVariationCount()));
        }
    };
    for (auto *cb : {cbColorSales, cbNoFbaNa, cbNoInbNa, cbNoFbaEu, cbNoInbEu})
        connect(cb, &QCheckBox::toggled, &dlg, updatePreview);
    updatePreview();

    if (dlg.exec() != QDialog::Accepted)
        return;

    const auto criteria = currentCriteria();
    m_settings.setValue(QStringLiteral("AmzFbmOffer/specialCheck/colorWithSalesOnly"), criteria.colorWithSalesOnly);
    m_settings.setValue(QStringLiteral("AmzFbmOffer/specialCheck/noFbaNaOnly"), criteria.noFbaNaOnly);
    m_settings.setValue(QStringLiteral("AmzFbmOffer/specialCheck/noInbNaOnly"), criteria.noInbNaOnly);
    m_settings.setValue(QStringLiteral("AmzFbmOffer/specialCheck/noFbaEuOnly"), criteria.noFbaEuOnly);
    m_settings.setValue(QStringLiteral("AmzFbmOffer/specialCheck/noInbEuOnly"), criteria.noInbEuOnly);
    m_model->applySpecialCheck(criteria);
}

void PaneAmzFbmOffer::onEditPriceDeltas()
{
    QDialog dlg(this);
    dlg.setWindowTitle(tr("FBM Price Deltas (+EUR by Product Type)"));
    dlg.resize(420, 360);
    auto *lay = new QVBoxLayout(&dlg);
    lay->addWidget(new QLabel(
        tr("Added to each FBA SKU's local price (converted via ECB EUR exchange rates for non-EUR countries) "
           "when creating a new <sku>-FBM offer:"),
        &dlg));

    auto *table = new QTableWidget(&dlg);
    table->setColumnCount(2);
    table->setHorizontalHeaderLabels({tr("Product Type (e.g. SHOE, BOOT)"), tr("+Delta (EUR)")});
    table->horizontalHeader()->setStretchLastSection(true);
    table->setColumnWidth(0, 220);

    QStringList keys = m_priceDeltasEur.keys();
    keys.sort();
    table->setRowCount(keys.size());
    for (int r = 0; r < keys.size(); ++r) {
        table->setItem(r, 0, new QTableWidgetItem(keys[r]));
        table->setItem(r, 1, new QTableWidgetItem(QString::number(m_priceDeltasEur.value(keys[r]), 'f', 2)));
    }
    lay->addWidget(table, 1);

    auto *btnRow = new QHBoxLayout;
    auto *btnAdd = new QPushButton(tr("Add type"), &dlg);
    auto *btnRemove = new QPushButton(tr("Remove selected"), &dlg);
    btnRow->addWidget(btnAdd);
    btnRow->addWidget(btnRemove);
    btnRow->addStretch(1);
    lay->addLayout(btnRow);

    connect(btnAdd, &QPushButton::clicked, &dlg, [table] {
        const int r = table->rowCount();
        table->insertRow(r);
        table->setItem(r, 0, new QTableWidgetItem(QStringLiteral("SANDAL")));
        table->setItem(r, 1, new QTableWidgetItem(QStringLiteral("10.00")));
        table->setCurrentCell(r, 0);
    });
    connect(btnRemove, &QPushButton::clicked, &dlg, [table] {
        const int r = table->currentRow();
        if (r >= 0)
            table->removeRow(r);
    });

    auto *box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(box, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    lay->addWidget(box);

    if (dlg.exec() != QDialog::Accepted)
        return;

    QHash<QString, double> updated;
    for (int r = 0; r < table->rowCount(); ++r) {
        const QString type = table->item(r, 0) ? table->item(r, 0)->text().trimmed().toUpper() : QString();
        bool ok = false;
        const double val = table->item(r, 1) ? table->item(r, 1)->text().trimmed().toDouble(&ok) : 0.0;
        if (!type.isEmpty() && ok && val >= 0.0)
            updated.insert(type, val);
    }
    m_priceDeltasEur = updated;
    savePriceDeltas();
}

void PaneAmzFbmOffer::onAssignCjVariants()
{
    const QModelIndex srcIdx = m_proxy->mapToSource(m_treeView->currentIndex());
    const auto *group = m_model->groupForIndex(srcIdx);
    if (!group) {
        QMessageBox::information(this, tr("Assign CJ Variants"),
                                 tr("Select a product/color group (or any size inside it) first."));
        return;
    }
    DialogAssignCjVariants dlg(*group, cjApiKey(), m_working, this);
    if (dlg.exec() != QDialog::Accepted)
        return;
    for (const auto &m : dlg.resultMappings())
        m_mappingStore.setMapping(m);
    m_mappingStore.save();
    m_model->refreshFromMappingStore();
}

void PaneAmzFbmOffer::onViewCjOrders()
{
    DialogCjOrders dlg(cjApiKey(), m_working, &m_settings, &m_mappingStore, m_cachedRows, this);
    dlg.exec();
    m_model->refreshFromMappingStore();
}

void PaneAmzFbmOffer::onExportCjCsv()
{
    const auto items = buildCheckedPreOrderItems();
    if (items.isEmpty()) {
        QMessageBox::information(this, tr("Export CJ Order CSV"),
                                 tr("No checked variations have Buy Qty > 0."));
        return;
    }
    const QString defaultName = m_working.filePath(
        QStringLiteral("cj-preorder-%1.csv").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"))));
    const QString path = QFileDialog::getSaveFileName(this, tr("Export CJ Pre-Inventory Order CSV"),
                                                      defaultName, tr("CSV files (*.csv)"));
    if (path.isEmpty())
        return;
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        QMessageBox::warning(this, tr("Export failed"), f.errorString());
        return;
    }
    f.write(CjDropshippingApi::exportOrderCsv(items).toUtf8());
    if (!f.commit()) {
        QMessageBox::warning(this, tr("Export failed"), f.errorString());
        return;
    }
    m_labelStatus->setText(tr("Exported %1 CJ pre-order line(s) to %2.").arg(items.size()).arg(path));
}

QCoro::Task<void> PaneAmzFbmOffer::retrieveCatalogAndSales()
{
    const QStringList filterSummary = m_filterWidget->activeFilterSummaryLines();
    const QString message = filterSummary.isEmpty()
        ? tr("Retrieve Amazon catalog data and 90-day NA / EU / JP sales reports?")
        : tr("Retrieve Amazon catalog data (scoped to current filter) and 90-day NA / EU / JP sales?\n\n%1")
              .arg(filterSummary.join(QLatin1Char('\n')));
    if (QMessageBox::question(this, tr("Retrieve data"), message, QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::Yes) != QMessageBox::Yes)
        co_return;

    m_busy = true;
    setEnabled(false);
    m_cancelled = std::make_shared<bool>(false);
    auto guard = qScopeGuard([this] {
        m_busy = false;
        setEnabled(true);
        loadMarkets();
        m_model->setMarkets(m_markets);
        loadCachedCatalogAndSales();
        applyFilter();
    });

    QPointer<PricingProgressDialog> dialog = new PricingProgressDialog(this, m_cancelled);
    dialog->setEnabled(true);
    dialog->show();
    auto log = [dialog](const QString &text) {
        if (dialog)
            dialog->appendLog(text);
    };

    // Step A: Refresh pricing/catalog/FBA cache via AmazonPricingRepository
    QString failure;
    try {
        AmazonPricingRepository repo(m_working, pricingCredentials(true));
        co_await repo.retrieve(
            m_markets, m_filterWidget->currentFilter(), m_cancelled, log,
            [](const Pricing::Row &) {},
            [dialog](const QString &phase, int done, int total, const QString &detail) {
                if (dialog)
                    dialog->progress(phase, done, total, detail);
            });
    } catch (const std::exception &e) {
        failure = QString::fromUtf8(e.what());
    } catch (...) {
        failure = tr("Unexpected catalog retrieval error.");
    }

    // Step B: Fetch 90-day regional sales (NA / EU / JP) in 3 x 30-day windows per configured region
    if (!*m_cancelled) {
        auto api = createCatalogApi();
        QStringList euMps, naMps, jpMps;
        for (const auto &m : m_markets) {
            if (m.continent == QLatin1String("Americas"))
                naMps << m.id;
            else if (m.continent == QLatin1String("Asia"))
                jpMps << m.id;
            else
                euMps << m.id;
        }

        struct RegionBatch {
            QString label;
            QStringList mps;
        };
        const QList<RegionBatch> batches{
            {QStringLiteral("EU"), euMps},
            {QStringLiteral("NA"), naMps},
            {QStringLiteral("JP"), jpMps},
        };

        const QDateTime nowUtc = QDateTime::currentDateTimeUtc();
        QHash<QString, TreeAmzFbmOfferModel::RegionalSales> freshSales = m_regionalSalesBySkuLower;

        for (const auto &batch : batches) {
            if (*m_cancelled || batch.mps.isEmpty())
                continue;
            if (!api->isConfiguredForMarketplace(batch.mps.first())) {
                log(tr("Skipping %1 90-day sales report (credentials not configured).").arg(batch.label));
                continue;
            }
            // Reset this region's counts before accumulating the 3 windows.
            for (auto it = freshSales.begin(); it != freshSales.end(); ++it) {
                if (batch.label == QLatin1String("NA")) it->na = 0;
                else if (batch.label == QLatin1String("EU")) it->eu = 0;
                else if (batch.label == QLatin1String("JP")) it->jp = 0;
            }
            bool regionOk = true;
            for (int w = 0; w < 3 && !*m_cancelled; ++w) {
                const QDateTime endDt   = nowUtc.addDays(-30 * w);
                const QDateTime startDt = nowUtc.addDays(-30 * (w + 1));
                log(tr("Fetching %1 sales report window %2/3 (%3 → %4)…")
                        .arg(batch.label)
                        .arg(w + 1)
                        .arg(startDt.date().toString(Qt::ISODate), endDt.date().toString(Qt::ISODate)));
                QHash<QString, QHash<QString, int>> mpToSkuUnits;
                co_await api->fetchSalesReportBySku(batch.mps, startDt, endDt, &mpToSkuUnits, m_cancelled, log);
                if (!api->lastError().isEmpty()) {
                    log(tr("%1 sales window %2 warning: %3").arg(batch.label).arg(w + 1).arg(api->lastError()));
                    regionOk = false;
                    break;
                }
                for (auto mpIt = mpToSkuUnits.cbegin(); mpIt != mpToSkuUnits.cend(); ++mpIt) {
                    for (auto skuIt = mpIt.value().cbegin(); skuIt != mpIt.value().cend(); ++skuIt) {
                        const QString skuLower = skuIt.key().trimmed().toLower();
                        if (skuLower.isEmpty())
                            continue;
                        if (batch.label == QLatin1String("NA"))
                            freshSales[skuLower].na += skuIt.value();
                        else if (batch.label == QLatin1String("EU"))
                            freshSales[skuLower].eu += skuIt.value();
                        else if (batch.label == QLatin1String("JP"))
                            freshSales[skuLower].jp += skuIt.value();
                    }
                }
            }
            if (regionOk) {
                m_regionalSalesBySkuLower = freshSales;
                saveCachedRegionalSales();
            }
        }
    }

    // Step C: Also refresh per-region FBA available + inbound via parallel bulk MYI reports
    if (!*m_cancelled) {
        co_await fetchRegionalFbaInventory(
            {},
            log,
            [dialog](const QString &phase, int done, int total, const QString &detail) {
                if (dialog)
                    dialog->progress(phase, done, total, detail);
            });
    }

    if (dialog) {
        const QString result =
            *m_cancelled         ? tr("Retrieval cancelled. Completed records were kept.")
            : !failure.isEmpty() ? tr("Finished with error: %1").arg(failure)
                                 : tr("Catalog, 90-day sales & FBA available/inbound retrieval finished.");
        dialog->finish(result, !*m_cancelled && failure.isEmpty());
    }
}

QCoro::Task<void> PaneAmzFbmOffer::refreshFbaStockOnly()
{
    const auto creds = pricingCredentials(true);
    const bool hasEu = !creds.tokenEu.isEmpty() && !creds.sellerEu.isEmpty();
    const bool hasNa = !creds.tokenNa.isEmpty() && !creds.sellerNa.isEmpty();

    struct CountryOption {
        QString label;
        QString marketplaceId;
        bool configured;
    };
    const QList<CountryOption> options{
        {tr("EU — FR / Pan-EU Mainland"), QStringLiteral("A13V1IB3VIYZZH"), hasEu},
        {tr("EU — UK"),                   QStringLiteral("A1F83G8C2ARO7P"), hasEu},
        {tr("NA — US"),                   QStringLiteral("ATVPDKIKX0DER"),  hasNa},
        {tr("NA — CA"),                   QStringLiteral("A2EUQ1WTGCTBG2"), hasNa},
        {tr("NA — MX"),                   QStringLiteral("A1AM78C64UM0Y8"), hasNa},
    };

    QDialog pickDlg(this);
    pickDlg.setWindowTitle(tr("Refresh FBA Stock"));
    pickDlg.setMinimumWidth(340);
    auto *lay = new QVBoxLayout(&pickDlg);
    lay->addWidget(new QLabel(
        tr("Select which countries/pools to refresh (FBA available + inbound via bulk MYI reports):"),
        &pickDlg));

    QList<QPair<QString, QCheckBox *>> checks;
    for (const auto &opt : options) {
        auto *cb = new QCheckBox(opt.configured ? opt.label : (opt.label + tr(" (not configured)")), &pickDlg);
        cb->setObjectName(QStringLiteral("checkRefreshFba_") + opt.marketplaceId);
        cb->setEnabled(opt.configured);
        cb->setChecked(opt.configured); // All configured countries selected by default
        lay->addWidget(cb);
        checks.append({opt.marketplaceId, cb});
    }

    auto *quickRow = new QHBoxLayout;
    auto *btnAll = new QPushButton(tr("Select all"), &pickDlg);
    auto *btnNone = new QPushButton(tr("Unselect all"), &pickDlg);
    quickRow->addWidget(btnAll);
    quickRow->addWidget(btnNone);
    quickRow->addStretch(1);
    lay->addLayout(quickRow);

    auto *box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &pickDlg);
    auto *okBtn = box->button(QDialogButtonBox::Ok);
    connect(box, &QDialogButtonBox::accepted, &pickDlg, &QDialog::accept);
    connect(box, &QDialogButtonBox::rejected, &pickDlg, &QDialog::reject);
    lay->addWidget(box);

    auto updateOk = [&]() {
        bool any = false;
        for (const auto &p : checks) {
            if (p.second->isEnabled() && p.second->isChecked()) {
                any = true;
                break;
            }
        }
        if (okBtn)
            okBtn->setEnabled(any);
    };
    connect(btnAll, &QPushButton::clicked, &pickDlg, [&]() {
        for (const auto &p : checks)
            if (p.second->isEnabled())
                p.second->setChecked(true);
    });
    connect(btnNone, &QPushButton::clicked, &pickDlg, [&]() {
        for (const auto &p : checks)
            if (p.second->isEnabled())
                p.second->setChecked(false);
    });
    for (const auto &p : checks)
        connect(p.second, &QCheckBox::toggled, &pickDlg, updateOk);
    updateOk();

    if (pickDlg.exec() != QDialog::Accepted)
        co_return;

    QSet<QString> selectedMps;
    for (const auto &p : checks) {
        if (p.second->isEnabled() && p.second->isChecked())
            selectedMps.insert(p.first);
    }
    if (selectedMps.isEmpty())
        co_return;

    m_busy = true;
    setEnabled(false);
    m_cancelled = std::make_shared<bool>(false);
    auto guard = qScopeGuard([this] {
        m_busy = false;
        setEnabled(true);
        loadCachedCatalogAndSales();
        applyFilter();
    });

    QPointer<PricingProgressDialog> dialog = new PricingProgressDialog(this, m_cancelled);
    dialog->setWindowTitle(tr("Refresh FBA Stock (Available + Inbound)"));
    dialog->setEnabled(true);
    dialog->show();
    auto log = [dialog](const QString &text) {
        if (dialog)
            dialog->appendLog(text);
    };

    co_await fetchRegionalFbaInventory(
        selectedMps,
        log,
        [dialog](const QString &phase, int done, int total, const QString &detail) {
            if (dialog)
                dialog->progress(phase, done, total, detail);
        });

    if (dialog) {
        dialog->finish(
            *m_cancelled ? tr("FBA stock refresh cancelled.")
                         : tr("Selected FBA available + inbound stock refresh complete."),
            !*m_cancelled);
    }
}

QCoro::Task<void> PaneAmzFbmOffer::fetchRegionalFbaInventory(
    QSet<QString> selectedMarketplaceIds,
    std::function<void(const QString &)> log,
    std::function<void(const QString &, int, int, const QString &)> progress)
{
    const auto creds = pricingCredentials(true);
    struct PoolSpec {
        QString region; // "EU" or "NA" (JP skipped for now)
        QString label;
        QString marketplaceId;
        QString refreshToken;
        QString sellerId;
    };

    auto wantPool = [&](const QString &mpId) {
        return selectedMarketplaceIds.isEmpty() || selectedMarketplaceIds.contains(mpId);
    };

    QList<PoolSpec> pools;
    if (!creds.tokenEu.isEmpty() && !creds.sellerEu.isEmpty()) {
        if (wantPool(QStringLiteral("A13V1IB3VIYZZH")))
            pools << PoolSpec{QStringLiteral("EU"), QStringLiteral("EU (FR/Pan-EU)"), QStringLiteral("A13V1IB3VIYZZH"), creds.tokenEu, creds.sellerEu};
        if (wantPool(QStringLiteral("A1F83G8C2ARO7P")))
            pools << PoolSpec{QStringLiteral("EU"), QStringLiteral("EU (UK)"),        QStringLiteral("A1F83G8C2ARO7P"), creds.tokenEu, creds.sellerEu};
    } else if (log && (wantPool(QStringLiteral("A13V1IB3VIYZZH")) || wantPool(QStringLiteral("A1F83G8C2ARO7P")))) {
        log(tr("Skipping EU FBA stock report (EU credentials not configured)."));
    }
    if (!creds.tokenNa.isEmpty() && !creds.sellerNa.isEmpty()) {
        if (wantPool(QStringLiteral("ATVPDKIKX0DER")))
            pools << PoolSpec{QStringLiteral("NA"), QStringLiteral("NA (US)"), QStringLiteral("ATVPDKIKX0DER"),  creds.tokenNa, creds.sellerNa};
        if (wantPool(QStringLiteral("A2EUQ1WTGCTBG2")))
            pools << PoolSpec{QStringLiteral("NA"), QStringLiteral("NA (CA)"), QStringLiteral("A2EUQ1WTGCTBG2"), creds.tokenNa, creds.sellerNa};
        if (wantPool(QStringLiteral("A1AM78C64UM0Y8")))
            pools << PoolSpec{QStringLiteral("NA"), QStringLiteral("NA (MX)"), QStringLiteral("A1AM78C64UM0Y8"), creds.tokenNa, creds.sellerNa};
    } else if (log && (wantPool(QStringLiteral("ATVPDKIKX0DER")) || wantPool(QStringLiteral("A2EUQ1WTGCTBG2")) || wantPool(QStringLiteral("A1AM78C64UM0Y8")))) {
        log(tr("Skipping NA FBA stock report (NA credentials not configured)."));
    }

    if (pools.isEmpty())
        co_return;

    struct PoolResult {
        PoolSpec spec;
        bool ok = false;
        QList<AmazonInventoryApi::InventorySummary> rows;
    };
    QList<PoolResult> results;
    results.resize(pools.size());
    int completed = 0;
    const int total = pools.size();

    auto runOnePool = [&](int idx) -> QCoro::Task<void> {
        const PoolSpec spec = pools[idx];
        results[idx].spec = spec;
        if (*m_cancelled)
            co_return;
        if (log)
            log(tr("Requesting FBA MYI inventory report for %1…").arg(spec.label));
        if (progress)
            progress(tr("FBA stock (MYI reports)"), completed, total, spec.label);

        AmazonInventoryApi invApi(creds.client, creds.secret, spec.refreshToken, spec.sellerId, spec.marketplaceId);
        invApi.setReadCancellation(m_cancelled);
        QList<AmazonInventoryApi::InventorySummary> rows;
        co_await invApi.fetchFbaInventoryReport(
            {}, &rows,
            [&](const QString &msg) {
                if (log)
                    log(QStringLiteral("[%1] %2").arg(spec.label, msg));
            });
        if (*m_cancelled)
            co_return;
        if (!invApi.lastError().isEmpty()) {
            if (log)
                log(tr("[%1] FBA MYI report warning: %2").arg(spec.label, invApi.lastError()));
        } else {
            results[idx].ok = true;
            results[idx].rows = std::move(rows);
            if (log)
                log(tr("[%1] Loaded %2 FBA SKU(s) (available + inbound).").arg(spec.label).arg(results[idx].rows.size()));
        }
        ++completed;
        if (progress)
            progress(tr("FBA stock (MYI reports)"), completed, total, spec.label);
    };

    // Run all pools concurrently (EU + NA hosts in parallel; each MYI report polls in ~15–30s).
    std::vector<QCoro::Task<void>> tasks;
    tasks.reserve(pools.size());
    for (int i = 0; i < pools.size(); ++i)
        tasks.push_back(runOnePool(i));
    co_await AmazonRead::runAll(std::move(tasks));

    if (*m_cancelled)
        co_return;

    bool anyEuOk = false, anyNaOk = false;
    for (const auto &r : results) {
        if (!r.ok)
            continue;
        if (r.spec.region == QLatin1String("EU")) anyEuOk = true;
        if (r.spec.region == QLatin1String("NA")) anyNaOk = true;
    }
    if (!anyEuOk && !anyNaOk)
        co_return;

    // Reset refreshed regions before summing pools, and seed 0 for SKUs listed in that region.
    QHash<QString, TreeAmzFbmOfferModel::RegionalInventory> updated = m_regionalInvBySkuLower;
    for (auto it = updated.begin(); it != updated.end(); ++it) {
        if (anyEuOk) { it->euAvail = -1; it->euInbound = -1; }
        if (anyNaOk) { it->naAvail = -1; it->naInbound = -1; }
    }
    for (const auto &row : m_cachedRows) {
        const QString skuLower = row.sku.trimmed().toLower();
        if (skuLower.isEmpty() || AmazonCatalogApi::isRefurbishedSku(row.sku))
            continue;
        bool inEu = false, inNa = false;
        for (const auto &m : m_markets) {
            if (!row.listings.value(m.id).exists)
                continue;
            if (m.continent == QLatin1String("Americas"))
                inNa = true;
            else if (m.continent != QLatin1String("Asia"))
                inEu = true;
        }
        if (anyEuOk && inEu) {
            updated[skuLower].euAvail   = 0;
            updated[skuLower].euInbound = 0;
        }
        if (anyNaOk && inNa) {
            updated[skuLower].naAvail   = 0;
            updated[skuLower].naInbound = 0;
        }
    }

    for (const auto &r : results) {
        if (!r.ok)
            continue;
        for (const auto &s : r.rows) {
            const QString skuLower = s.sku.trimmed().toLower();
            if (skuLower.isEmpty())
                continue;
            auto &dest = updated[skuLower];
            if (r.spec.region == QLatin1String("EU")) {
                dest.euAvail   = qMax(0, dest.euAvail) + s.available;
                dest.euInbound = qMax(0, dest.euInbound) + s.inbound;
            } else if (r.spec.region == QLatin1String("NA")) {
                dest.naAvail   = qMax(0, dest.naAvail) + s.available;
                dest.naInbound = qMax(0, dest.naInbound) + s.inbound;
            }
        }
    }

    m_regionalInvBySkuLower = std::move(updated);
    saveCachedRegionalInventory();
    m_model->setRegionalInventory(m_regionalInvBySkuLower);
}

QCoro::Task<void> PaneAmzFbmOffer::createCjPreInventoryOrder()
{
    QStringList missingVids;
    auto items = buildCheckedPreOrderItems(&missingVids);
    if (items.isEmpty()) {
        QMessageBox::information(this, tr("Create CJ Pre-Inventory Order"),
                                 tr("No checked variations have Buy Qty > 0."));
        co_return;
    }

    const QString apiKey = cjApiKey();
    const QString storageId = cjStorageId();
    if (apiKey.isEmpty() || storageId.isEmpty()) {
        QMessageBox::warning(
            this, tr("CJ Settings Incomplete"),
            tr("Configure both CJ API Key and Default Warehouse ID in Settings → CJ Dropshipping first."));
        co_return;
    }

    // Automatically resolve missing CJ VIDs whenever a CJ Variant SKU (e.g. CJNS273415116PK)
    // was typed in the CJ Variant column or the Amazon SKU itself is a compact CJ variant SKU.
    if (!missingVids.isEmpty()) {
        m_busy = true;
        setEnabled(false);
        m_labelStatus->setText(tr("Looking up CJ Variant IDs (vid) from CJ Dropshipping…"));
        auto resolveGuard = qScopeGuard([this] {
            m_busy = false;
            setEnabled(true);
        });

        CjDropshippingApi lookupApi(apiKey);
        lookupApi.setCacheDir(QDir(m_working.filePath(QStringLiteral("cache/cj"))));
        QHash<QString, QList<CjDropshippingApi::Variant>> spuCache;
        bool mappingUpdated = false;
        QStringList lookupErrors;

        for (auto &it : items) {
            if (!it.vid.isEmpty() && !it.pid.isEmpty())
                continue;
            QString candidateSku = it.variantSku.trimmed();
            if (candidateSku.isEmpty()
                && !it.amazonSku.contains(QLatin1Char('-'))
                && !CjSkuMappingStore::extractCjSpu(it.amazonSku).isEmpty()) {
                candidateSku = it.amazonSku.trimmed();
            }
            if (candidateSku.isEmpty())
                continue;

            CjDropshippingApi::Variant matched;
            const QString spu = CjSkuMappingStore::extractCjSpu(candidateSku);
            if (!spu.isEmpty()) {
                if (!spuCache.contains(spu)) {
                    QList<CjDropshippingApi::Variant> list;
                    co_await lookupApi.fetchVariantsBySpu(spu, &list);
                    spuCache.insert(spu, list);
                }
                for (const auto &v : spuCache.value(spu)) {
                    if (v.variantSku.compare(candidateSku, Qt::CaseInsensitive) == 0 && !v.vid.isEmpty()) {
                        matched = v;
                        break;
                    }
                }
            }
            if (matched.vid.isEmpty() || matched.pid.isEmpty()) {
                co_await lookupApi.fetchVariantBySku(candidateSku, &matched);
                if ((matched.vid.isEmpty() || matched.pid.isEmpty()) && !lookupApi.lastError().isEmpty())
                    lookupErrors << QStringLiteral("%1 (%2): %3").arg(it.amazonSku, candidateSku, lookupApi.lastError());
            }
            if (!matched.vid.isEmpty()) {
                it.vid = matched.vid;
                if (!matched.pid.isEmpty())
                    it.pid = matched.pid;
                if (!matched.variantSku.isEmpty())
                    it.variantSku = matched.variantSku;
                CjSkuMapping m = m_mappingStore.mappingFor(it.amazonSku);
                m.amazonSku    = it.amazonSku;
                m.cjVid        = matched.vid;
                m.cjVariantSku = it.variantSku;
                if (!matched.pid.isEmpty()) m.cjPid = matched.pid;
                if (!spu.isEmpty())         m.cjSpu = spu;
                if (!matched.variantName.isEmpty()) m.variantLabel = matched.variantName;
                m_mappingStore.setMapping(m);
                mappingUpdated = true;
            }
        }
        if (mappingUpdated) {
            m_mappingStore.save();
            m_model->refreshFromMappingStore();
        }

        missingVids.clear();
        for (const auto &it : items) {
            if (it.vid.trimmed().isEmpty() || it.pid.trimmed().isEmpty())
                missingVids << (it.variantSku.isEmpty()
                                    ? it.amazonSku
                                    : QStringLiteral("%1 (CJ SKU: %2)").arg(it.amazonSku, it.variantSku));
        }
        if (!missingVids.isEmpty()) {
            QString msg = tr("%1 checked SKU(s) still have no CJ Variant ID (vid):\n%2\n\n"
                             "CJ's API needs an internal Variant ID (vid) to add items to your private-inventory cart. "
                             "Either type the exact CJ Variant SKU (e.g. CJNS273415116PK) in the 'CJ Variant' column "
                             "(its VID will be looked up automatically), or click 'Assign CJ Variants…' for the product group.")
                              .arg(missingVids.size())
                              .arg(missingVids.mid(0, 15).join(QLatin1String(", ")));
            if (!lookupErrors.isEmpty())
                msg += QStringLiteral("\n\nCJ lookup details:\n") + lookupErrors.mid(0, 5).join(QLatin1Char('\n'));
            QMessageBox::warning(this, tr("Missing CJ Variant IDs"), msg);
            co_return;
        }
    }

    int totalUnits = 0;
    QStringList lines;
    for (const auto &it : items) {
        totalUnits += it.quantity;
        lines << QStringLiteral("%1 | CJ=%2 | VID=%3 | Qty=%4")
                     .arg(it.amazonSku, it.variantSku, it.vid)
                     .arg(it.quantity);
    }

    QMessageBox confirm(
        QMessageBox::Question, tr("Create Unpaid CJ Pre-Inventory Order"),
        tr("Create an UNPAID CJ Dropshipping private-inventory order for %1 SKU(s) (%2 total unit(s)) "
           "in warehouse '%3'?\n\nPayment will NOT be triggered automatically — you will review and pay "
           "manually on CJ.")
            .arg(items.size())
            .arg(totalUnits)
            .arg(storageId),
        QMessageBox::Yes | QMessageBox::No, this);
    confirm.setDetailedText(lines.join(QLatin1Char('\n')));
    confirm.setDefaultButton(QMessageBox::No);
    if (confirm.exec() != QMessageBox::Yes)
        co_return;

    m_busy = true;
    setEnabled(false);
    auto guard = qScopeGuard([this] {
        m_busy = false;
        setEnabled(true);
    });

    CjDropshippingApi api(apiKey);
    api.setCacheDir(QDir(m_working.filePath(QStringLiteral("cache/cj"))));
    CjDropshippingApi::PreOrderResult res;
    co_await api.createUnpaidPrivateInventoryOrder(storageId, items, &res);

    if (!res.success) {
        QMessageBox::warning(this, tr("CJ Order Failed"), res.message);
        m_labelStatus->setText(tr("CJ pre-inventory order failed: %1").arg(res.message));
        co_return;
    }

    QString doneText = tr("%1\n\nRemember: the order is UNPAID. Complete review & payment inside your CJ Dropshipping dashboard.")
                           .arg(res.message);
    if (!res.payUrl.isEmpty())
        doneText += QStringLiteral("\n\nPayment page URL:\n%1").arg(res.payUrl);
    QMessageBox infoBox(QMessageBox::Information, tr("CJ Pre-Inventory Order Created"), doneText, QMessageBox::Ok, this);
    infoBox.setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::LinksAccessibleByMouse);
    infoBox.exec();
    m_labelStatus->setText(res.message);
}

QCoro::Task<void> PaneAmzFbmOffer::fetchMissingListingsForStockedCjSkus(
    QList<Pricing::Market> targetMarkets,
    QList<CjDropshippingApi::PrivateStock> cjStockVariants)
{
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const auto allBatches = m_model->collectListingRefreshPlan(targetMarkets, cjStockVariants, now);
    if (allBatches.isEmpty())
        co_return;

    const auto *s = SettingsTable::instance();
    const QString client   = s->value(SettingsTable::KEY_LWA_CLIENT_ID);
    const QString secret   = s->value(SettingsTable::KEY_LWA_CLIENT_SECRET);
    const QString tokenEu  = s->value(SettingsTable::KEY_EU_LWA_REFRESH_TOKEN);
    const QString tokenNa  = s->value(SettingsTable::KEY_NA_LWA_REFRESH_TOKEN);
    const QString tokenJp  = s->value(SettingsTable::KEY_JP_LWA_REFRESH_TOKEN);
    const QString tokenAe  = s->value(SettingsTable::KEY_AE_LWA_REFRESH_TOKEN);
    const QString tokenSa  = s->value(SettingsTable::KEY_SA_LWA_REFRESH_TOKEN);
    const QString sellerEu = m_settings.value(SettingsTable::KEY_EU_SELLER_ID).toString();
    const QString sellerNa = m_settings.value(SettingsTable::KEY_NA_SELLER_ID).toString();
    const QString sellerJp = m_settings.value(SettingsTable::KEY_JP_SELLER_ID).toString();
    const QString sellerAe = m_settings.value(SettingsTable::KEY_AE_SELLER_ID).toString();
    const QString sellerSa = m_settings.value(SettingsTable::KEY_SA_SELLER_ID).toString();

    if (client.isEmpty() || secret.isEmpty())
        co_return;

    auto regionConfigured = [&](const QString &acct) {
        if (acct == QLatin1String("EU")) return !tokenEu.isEmpty() && !sellerEu.isEmpty();
        if (acct == QLatin1String("NA")) return !tokenNa.isEmpty() && !sellerNa.isEmpty();
        if (acct == QLatin1String("JP")) return !tokenJp.isEmpty() && !sellerJp.isEmpty();
        if (acct == QLatin1String("AE")) return !tokenAe.isEmpty() && !sellerAe.isEmpty();
        if (acct == QLatin1String("SA")) return !tokenSa.isEmpty() && !sellerSa.isEmpty();
        return false;
    };

    QList<TreeAmzFbmOfferModel::ListingRefreshBatch> configuredBatches;
    for (const auto &b : allBatches) {
        if (regionConfigured(b.accountKey))
            configuredBatches.append(b);
    }
    if (configuredBatches.isEmpty())
        co_return;

    QPointer<PricingProgressDialog> progressDlg = new PricingProgressDialog(this, m_cancelled);
    progressDlg->setWindowTitle(tr("Fetching Missing Amazon FBA Prices & FBM Status"));
    progressDlg->setEnabled(true);
    progressDlg->show();
    auto closeProgress = qScopeGuard([progressDlg] {
        if (progressDlg) {
            // Mark finished BEFORE closing so PricingProgressDialog::closeEvent()
            // does NOT treat the programmatic close as a user cancellation (*m_cancelled = true)!
            progressDlg->finish(tr("On-demand listing lookup finished."), true);
            progressDlg->close();
        }
    });

    auto log = [progressDlg](const QString &msg) {
        if (progressDlg)
            progressDlg->appendLog(msg);
    };

    const int totalRegions = configuredBatches.size();
    int doneRegions = 0;
    QList<QHash<QString, QHash<QString, AmazonPricingApi::BatchListingResult>>> regionResults(totalRegions);
    AmazonDataCache cache(m_working, sellerEu + QLatin1Char('|') + sellerNa);

    auto runRegion = [&](int idx) -> QCoro::Task<void> {
        const auto batch = configuredBatches[idx];
        if (*m_cancelled)
            co_return;

        QStringList mpIds;
        QStringList mpCountries;
        for (const auto &m : batch.markets) {
            mpIds << m.id;
            mpCountries << m.country;
        }
        log(tr("[%1] Fetching live prices and FBM status for %2 SKU(s) across %3…")
                .arg(batch.accountKey)
                .arg(batch.skus.size())
                .arg(mpCountries.join(QStringLiteral(", "))));
        if (progressDlg)
            progressDlg->progress(tr("Amazon Listings (on-demand)"), doneRegions, totalRegions, batch.accountKey);

        AmazonPricingApi api(client, secret, tokenEu, tokenNa, sellerEu, sellerNa);
        api.setMiddleEastCredentials(tokenAe, sellerAe, tokenSa, sellerSa);
        api.setJapanCredentials(tokenJp, sellerJp);

        QHash<QString, QHash<QString, AmazonPricingApi::BatchListingResult>> out;
        co_await api.fetchListingsBatch(
            mpIds, batch.skus, &out, m_cancelled,
            [&](const QString &line) {
                log(QStringLiteral("[%1] %2").arg(batch.accountKey, line));
            });
        if (*m_cancelled)
            co_return;

        const qint64 fetchedUtc = QDateTime::currentSecsSinceEpoch();
        int pricedCount = 0;
        for (auto skuIt = out.cbegin(); skuIt != out.cend(); ++skuIt) {
            for (auto mpIt = skuIt.value().cbegin(); mpIt != skuIt.value().cend(); ++mpIt) {
                const auto &res = mpIt.value();
                if (res.exists && Pricing::validPrice(res.price))
                    ++pricedCount;
                const QString key = AmazonDataCache::listingKey(mpIt.key(), skuIt.key());
                cache.write(QStringLiteral("listing"), key,
                            QJsonObject{
                                {QStringLiteral("sku"),         skuIt.key()},
                                {QStringLiteral("marketplace"), mpIt.key()},
                                {QStringLiteral("price"),       res.price},
                                {QStringLiteral("exists"),      res.exists},
                                {QStringLiteral("body"),        res.body},
                            },
                            fetchedUtc);
            }
        }
        regionResults[idx] = std::move(out);
        ++doneRegions;
        log(tr("[%1] Done — %2 active price(s) loaded.").arg(batch.accountKey).arg(pricedCount));
        if (progressDlg)
            progressDlg->progress(tr("Amazon Listings (on-demand)"), doneRegions, totalRegions, batch.accountKey);
    };

    std::vector<QCoro::Task<void>> tasks;
    tasks.reserve(totalRegions);
    for (int i = 0; i < totalRegions; ++i)
        tasks.push_back(runRegion(i));
    co_await AmazonRead::runAll(std::move(tasks));

    if (*m_cancelled)
        co_return;

    QHash<QString, QHash<QString, AmazonPricingApi::BatchListingResult>> merged;
    for (const auto &regMap : regionResults) {
        for (auto skuIt = regMap.cbegin(); skuIt != regMap.cend(); ++skuIt) {
            auto &dest = merged[skuIt.key()];
            for (auto mpIt = skuIt.value().cbegin(); mpIt != skuIt.value().cend(); ++mpIt)
                dest.insert(mpIt.key(), mpIt.value());
        }
    }
    if (!merged.isEmpty()) {
        m_model->upsertCatalogListings(targetMarkets, merged, QDateTime::currentSecsSinceEpoch());
        m_treeView->expandAll();
    }
}

QCoro::Task<void> PaneAmzFbmOffer::retrieveCjStockAndSyncFbm()
{
    const auto targetMarkets = enabledFbmMarkets();
    if (targetMarkets.isEmpty()) {
        QMessageBox::warning(this, tr("No Target Marketplaces"),
                             tr("Select at least one target FBM marketplace checkbox first."));
        co_return;
    }

    m_busy = true;
    setEnabled(false);
    m_cancelled = std::make_shared<bool>(false);
    auto guard = qScopeGuard([this] {
        m_busy = false;
        setEnabled(true);
    });

    // Step 1: Retrieve ALL live CJ private inventory stock for the warehouse
    // (always full warehouse scan via order/list -> outbound/product/query so no CJ SKU is
    // missed due to the buying tree's active filter or checkboxes).
    const QString apiKey = cjApiKey();
    const QString storageId = cjStorageId();
    if (!apiKey.isEmpty()) {
        if (storageId.isEmpty()) {
            QMessageBox::warning(
                this, tr("CJ Warehouse Missing"),
                tr("Configure your Default Warehouse ID in Settings → CJ Dropshipping first."));
            co_return;
        }
        m_labelStatus->setText(tr("Fetching all CJ Dropshipping private inventory stock…"));
        CjDropshippingApi cjApi(apiKey);
        cjApi.setCacheDir(QDir(m_working.filePath(QStringLiteral("cache/cj"))));

        QList<CjDropshippingApi::PrivateStock> cjStockList;
        co_await cjApi.fetchPrivateInventory(storageId, QString(), &cjStockList);
        const QString fetchErr = cjApi.lastError();

        if (!fetchErr.isEmpty()) {
            const auto ans = QMessageBox::question(
                this, tr("CJ Stock Retrieval Failed"),
                tr("Could not retrieve live CJ private inventory:\n%1\n\nContinue using cached CJ stock values?")
                    .arg(fetchErr),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (ans != QMessageBox::Yes)
                co_return;
        } else {
            const auto agg = TreeAmzFbmOfferModel::aggregateCjPrivateStock(cjStockList, &m_mappingStore);
            m_cachedCjStockVariants = agg.variants;
            m_cjStockBySkuLower = agg.stockByKeyLower;
            saveCachedCjStock();
            m_model->setCjStockBySkuLower(m_cjStockBySkuLower);
            m_treeView->expandAll();
        }
    }

    // Step 1.5: Automatically fetch missing/stale live Amazon FBA prices & <sku>-FBM status
    // for stocked CJ SKUs across enabled target marketplaces (EU, NA, JP, AE, SA in parallel).
    co_await fetchMissingListingsForStockedCjSkus(targetMarkets, m_cachedCjStockVariants);
    if (*m_cancelled)
        co_return;

    // Step 2: Build full-catalog FBM sync plan for every CJ stocked SKU + existing -FBM offers
    QStringList warnings;
    const auto syncRows = m_model->buildFbmSyncPlan(targetMarkets, m_cachedCjStockVariants, &warnings);
    if (syncRows.isEmpty()) {
        QString msg = tr("No CJ private inventory stock or existing <sku>-FBM offers were found to sync.\n\n"
                         "Note: new <sku>-FBM offers are created once your CJ pre-inventory order is paid "
                         "and stocked in the warehouse (availableQuantity > 0).");
        if (!warnings.isEmpty())
            msg += QStringLiteral("\n\n") + warnings.mid(0, 10).join(QLatin1Char('\n'));
        QMessageBox::information(this, tr("FBM Offer Sync"), msg);
        co_return;
    }

    DialogConfirmFbmSync confirm(syncRows, m_working, this);
    confirm.setEnabled(true);
    if (confirm.exec() != QDialog::Accepted)
        co_return;

    const auto actions = confirm.selectedActions();
    if (actions.isEmpty())
        co_return;

    // Step 3: Execute with progress dialog + timestamped audit log
    const QString logDir = m_working.filePath(QStringLiteral("fbm-update-logs"));
    QDir().mkpath(logDir);
    const QString logPath = logDir + QStringLiteral("/fbm-%1.log")
                                         .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")));
    QFile auditFile(logPath);
    auditFile.open(QIODevice::WriteOnly | QIODevice::Text);
    QTextStream audit(&auditFile);

    QPointer<PricingProgressDialog> dialog = new PricingProgressDialog(this, m_cancelled, true);
    dialog->setEnabled(true);
    dialog->show();
    auto logLine = [&](const QString &line) {
        audit << line << '\n';
        audit.flush();
        if (dialog)
            dialog->appendLog(line);
    };

    auto api = createCatalogApi();
    const auto creds = pricingCredentials(false);
    AmazonDataCache fbmCache(m_working, creds.sellerEu + QLatin1Char('|') + creds.sellerNa);
    int done = 0, succeeded = 0, failed = 0;

    for (const auto &a : actions) {
        if (*m_cancelled)
            break;
        bool ok = false;
        QString detail;
        if (a.kind == TreeAmzFbmOfferModel::FbmOfferAction::CreateOfferPut) {
            co_await api->putListingOfferOnly(a.marketplaceId, a.fbmSku, a.asin, a.productType,
                                              a.currency, a.fbmLocalPrice, a.targetQuantity, &ok, &detail);
            if (ok) {
                m_model->markFbmOfferExists(a.baseSku, a.marketplaceId);
                const QJsonObject summaryObj{
                    {QStringLiteral("marketplaceId"), a.marketplaceId},
                    {QStringLiteral("asin"),          a.asin},
                    {QStringLiteral("productType"),   a.productType},
                };
                const QJsonObject bodyObj{
                    {QStringLiteral("sku"),       a.fbmSku},
                    {QStringLiteral("summaries"), QJsonArray{summaryObj}},
                };
                fbmCache.write(QStringLiteral("listing"),
                               AmazonDataCache::listingKey(a.marketplaceId, a.fbmSku),
                               QJsonObject{
                                   {QStringLiteral("sku"),         a.fbmSku},
                                   {QStringLiteral("marketplace"), a.marketplaceId},
                                   {QStringLiteral("price"),       a.fbmLocalPrice},
                                   {QStringLiteral("exists"),      true},
                                   {QStringLiteral("body"),        bodyObj},
                               },
                               QDateTime::currentSecsSinceEpoch());
            }
        } else {
            co_await api->patchListingFbmQuantity(a.marketplaceId, a.fbmSku, a.productType,
                                                  a.targetQuantity, &ok, &detail);
        }
        ++done;
        if (ok) ++succeeded; else ++failed;
        const QString op = (a.kind == TreeAmzFbmOfferModel::FbmOfferAction::CreateOfferPut) ? QStringLiteral("PUT") : QStringLiteral("PATCH");
        const QString line = QStringLiteral("[%1] %2 %3 (%4) qty=%5 → %6")
                                 .arg(ok ? QStringLiteral("OK") : QStringLiteral("FAIL"), op, a.fbmSku, a.country)
                                 .arg(a.targetQuantity)
                                 .arg(detail);
        logLine(line);
        if (dialog)
            dialog->progress(tr("Amazon FBM Sync"), done, actions.size(), a.fbmSku + QLatin1Char(' ') + a.country);
    }

    if (dialog) {
        dialog->finish(
            tr("FBM sync finished: %1 succeeded, %2 failed. Audit log: %3")
                .arg(succeeded)
                .arg(failed)
                .arg(logPath),
            failed == 0 && !*m_cancelled);
    }
    m_labelStatus->setText(
        tr("FBM sync finished: %1 OK, %2 failed (log: %3).").arg(succeeded).arg(failed).arg(logPath));
}

#include "PaneAmzFbmOffer.moc"
