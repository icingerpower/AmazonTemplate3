#pragma GCC optimize("O1")
#include "DialogSuggestProducts.h"

#include "../../common/workingdirectory/WorkingDirectoryManager.h"
#include "marketplaces/TableSuggestedProducts.h"

#include <QAbstractItemView>
#include <QClipboard>
#include <QCoro/QCoroNetworkReply>
#include <QDateTime>
#include <QFont>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTableView>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QUrl>
#include <QVBoxLayout>

namespace {

QString amazonThumbnailUrl(const QString &url)
{
    if (url.isEmpty())
        return {};
    static const QRegularExpression re(
        QStringLiteral(R"(/images/I/([^./]+)(?:\.[^/]*)?\.(jpg|png|gif)$)"),
        QRegularExpression::CaseInsensitiveOption);
    const auto m = re.match(url);
    if (!m.hasMatch())
        return url;
    const QString base = url.left(m.capturedStart(1));
    return base + m.captured(1) + QStringLiteral("._SL96_.") + m.captured(2);
}

QString formatRulesSummary(const QList<ProductTypeRule> &rules)
{
    QStringList parts;
    parts.reserve(rules.size());
    for (const ProductTypeRule &r : rules) {
        parts.append(QStringLiteral("%1 (≥%2 sizes, ≥%3 qty)")
                         .arg(r.productType)
                         .arg(r.minSizes)
                         .arg(r.minUnits));
    }
    return parts.join(QStringLiteral(", "));
}

} // namespace

// ---------------------------------------------------------------------------
// Constructors & Destructor
// ---------------------------------------------------------------------------

DialogSuggestProducts::DialogSuggestProducts(
    const QDir &workingDir,
    const QList<StockRecord> &sourceInventory,
    const QList<TargetPlatformInventory> &targetPlatforms,
    QWidget *parent)
    : QDialog(parent)
    , m_viewSavedMode(false)
    , m_workingDir(workingDir)
    , m_sourceInventory(sourceInventory)
    , m_targetPlatforms(targetPlatforms)
    , m_cancelled(std::make_shared<bool>(false))
{
    setWindowTitle(tr("Suggest product to list"));
    resize(1020, 660);
    _buildUi();
    m_stack->setCurrentIndex(0);
    _updateNavigationButtons();

    m_metaTask = _initStep1Metadata();
}

DialogSuggestProducts::DialogSuggestProducts(
    const QDir &workingDir,
    const SavedSuggestionSnapshot &savedSnapshot,
    QWidget *parent)
    : QDialog(parent)
    , m_viewSavedMode(true)
    , m_workingDir(workingDir)
    , m_lastComputedRules(savedSnapshot.rules)
    , m_cancelled(std::make_shared<bool>(false))
{
    setWindowTitle(tr("Latest suggested products"));
    resize(1020, 660);
    _buildUi();

    m_stack->setCurrentIndex(2);
    m_step3ProgressBar->hide();
    m_resultsModel->setProducts(savedSnapshot.products);

    const QString localTs = savedSnapshot.savedAtUtc.isValid()
                                ? savedSnapshot.savedAtUtc.toLocalTime()
                                      .toString(QStringLiteral("yyyy-MM-dd HH:mm"))
                                : tr("unknown date");
    int unlistedCount = 0;
    for (const SuggestedProduct &p : savedSnapshot.products) {
        if (p.listedPlatformIds.isEmpty())
            ++unlistedCount;
    }
    m_step3SummaryLabel->setText(
        tr("Saved on %1 — %2 product(s) (%3 not listed on other marketplaces) — Rules: %4")
            .arg(localTs)
            .arg(savedSnapshot.products.size())
            .arg(unlistedCount)
            .arg(formatRulesSummary(savedSnapshot.rules)));

    _updateNavigationButtons();
    m_imageTask = _loadMissingThumbnails(savedSnapshot.products);
}

DialogSuggestProducts::~DialogSuggestProducts()
{
    if (m_cancelled)
        *m_cancelled = true;
}

void DialogSuggestProducts::done(int result)
{
    if (m_cancelled)
        *m_cancelled = true;
    QDialog::done(result);
}

// ---------------------------------------------------------------------------
// UI construction
// ---------------------------------------------------------------------------

void DialogSuggestProducts::_buildUi()
{
    auto *mainLayout = new QVBoxLayout(this);

    m_stepTitleLabel = new QLabel(this);
    QFont titleFont = m_stepTitleLabel->font();
    titleFont.setBold(true);
    titleFont.setPointSize(titleFont.pointSize() + 1);
    m_stepTitleLabel->setFont(titleFont);
    mainLayout->addWidget(m_stepTitleLabel);

    m_stack = new QStackedWidget(this);
    _buildStep1Page();
    _buildStep2Page();
    _buildStep3Page();
    mainLayout->addWidget(m_stack, 1);

    auto *footerLayout = new QHBoxLayout();
    m_backBtn        = new QPushButton(tr("< Back"), this);
    m_nextBtn        = new QPushButton(tr("Next >"), this);
    m_saveResultsBtn = new QPushButton(tr("Save results"), this);
    m_closeBtn       = new QPushButton(tr("Close"), this);

    m_nextBtn->setDefault(true);

    footerLayout->addWidget(m_backBtn);
    footerLayout->addWidget(m_nextBtn);
    footerLayout->addStretch();
    footerLayout->addWidget(m_saveResultsBtn);
    footerLayout->addWidget(m_closeBtn);
    mainLayout->addLayout(footerLayout);

    connect(m_backBtn,        &QPushButton::clicked, this, &DialogSuggestProducts::_onBack);
    connect(m_nextBtn,        &QPushButton::clicked, this, &DialogSuggestProducts::_onNext);
    connect(m_saveResultsBtn, &QPushButton::clicked, this, &DialogSuggestProducts::_onSaveResults);
    connect(m_closeBtn,       &QPushButton::clicked, this, &DialogSuggestProducts::reject);
}

void DialogSuggestProducts::_buildStep1Page()
{
    auto *page = new QWidget(m_stack);
    auto *layout = new QVBoxLayout(page);

    m_step1StatusLabel = new QLabel(
        tr("Select one or more product types to include:"), page);
    m_step1StatusLabel->setWordWrap(true);
    layout->addWidget(m_step1StatusLabel);

    m_step1ProgressBar = new QProgressBar(page);
    m_step1ProgressBar->hide();
    layout->addWidget(m_step1ProgressBar);

    auto *filterBar = new QHBoxLayout();
    m_typeFilterEdit = new QLineEdit(page);
    m_typeFilterEdit->setPlaceholderText(tr("Filter product types (e.g. SANDAL, BOOT)…"));
    m_typeFilterEdit->setClearButtonEnabled(true);
    filterBar->addWidget(m_typeFilterEdit, 1);

    auto *selectAllBtn = new QPushButton(tr("Select visible"), page);
    auto *clearAllBtn  = new QPushButton(tr("Clear all"), page);
    filterBar->addWidget(selectAllBtn);
    filterBar->addWidget(clearAllBtn);
    layout->addLayout(filterBar);

    m_typesTable = new QTableWidget(0, 3, page);
    m_typesTable->setHorizontalHeaderLabels(
        {tr("Product Type"), tr("Products"), tr("In-Stock SKUs")});
    m_typesTable->verticalHeader()->hide();
    m_typesTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_typesTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_typesTable->setAlternatingRowColors(true);
    m_typesTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_typesTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_typesTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    layout->addWidget(m_typesTable, 1);

    connect(m_typeFilterEdit, &QLineEdit::textChanged,
            this, &DialogSuggestProducts::_applyTypeFilter);

    connect(selectAllBtn, &QPushButton::clicked, this, [this]() {
        const QSignalBlocker blocker(m_typesTable);
        for (int r = 0; r < m_typesTable->rowCount(); ++r) {
            if (!m_typesTable->isRowHidden(r)) {
                if (auto *it = m_typesTable->item(r, 0))
                    it->setCheckState(Qt::Checked);
            }
        }
        _updateNavigationButtons();
    });

    connect(clearAllBtn, &QPushButton::clicked, this, [this]() {
        const QSignalBlocker blocker(m_typesTable);
        for (int r = 0; r < m_typesTable->rowCount(); ++r) {
            if (auto *it = m_typesTable->item(r, 0))
                it->setCheckState(Qt::Unchecked);
        }
        _updateNavigationButtons();
    });

    connect(m_typesTable, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *item) {
        if (item && item->column() == 0)
            _updateNavigationButtons();
    });

    // Clicking anywhere on a row toggles its checkbox when not clicking the checkbox indicator directly
    connect(m_typesTable, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
        if (auto *it = m_typesTable->item(row, 0)) {
            it->setCheckState(it->checkState() == Qt::Checked ? Qt::Unchecked : Qt::Checked);
        }
    });

    m_stack->addWidget(page);
}

void DialogSuggestProducts::_buildStep2Page()
{
    auto *page = new QWidget(m_stack);
    auto *layout = new QVBoxLayout(page);

    auto *desc = new QLabel(
        tr("For each selected product type, set the minimum number of sizes that must have at "
           "least the minimum unit quantity in stock within a single color."),
        page);
    desc->setWordWrap(true);
    layout->addWidget(desc);

    auto *quickBar = new QHBoxLayout();
    quickBar->addWidget(new QLabel(tr("Quick set — Min sizes:"), page));
    m_defaultMinSizesSpin = new QSpinBox(page);
    m_defaultMinSizesSpin->setRange(1, 99);
    m_defaultMinSizesSpin->setValue(5);
    quickBar->addWidget(m_defaultMinSizesSpin);

    quickBar->addWidget(new QLabel(tr("Min units in stock:"), page));
    m_defaultMinUnitsSpin = new QSpinBox(page);
    m_defaultMinUnitsSpin->setRange(1, 9999);
    m_defaultMinUnitsSpin->setValue(2);
    quickBar->addWidget(m_defaultMinUnitsSpin);

    auto *applyAllBtn = new QPushButton(tr("Apply to all"), page);
    quickBar->addWidget(applyAllBtn);
    quickBar->addStretch();
    layout->addLayout(quickBar);

    m_rulesTable = new QTableWidget(0, 3, page);
    m_rulesTable->setHorizontalHeaderLabels(
        {tr("Product Type"), tr("Min Sizes (in ≥1 color)"), tr("Min Units per Size")});
    m_rulesTable->verticalHeader()->hide();
    m_rulesTable->setSelectionMode(QAbstractItemView::NoSelection);
    m_rulesTable->setAlternatingRowColors(true);
    m_rulesTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_rulesTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_rulesTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    layout->addWidget(m_rulesTable, 1);

    connect(applyAllBtn, &QPushButton::clicked, this, [this]() {
        const int sz  = m_defaultMinSizesSpin->value();
        const int qty = m_defaultMinUnitsSpin->value();
        for (int r = 0; r < m_rulesTable->rowCount(); ++r) {
            if (auto *s1 = qobject_cast<QSpinBox *>(m_rulesTable->cellWidget(r, 1)))
                s1->setValue(sz);
            if (auto *s2 = qobject_cast<QSpinBox *>(m_rulesTable->cellWidget(r, 2)))
                s2->setValue(qty);
        }
    });

    m_stack->addWidget(page);
}

void DialogSuggestProducts::_buildStep3Page()
{
    auto *page = new QWidget(m_stack);
    auto *layout = new QVBoxLayout(page);

    m_step3SummaryLabel = new QLabel(page);
    m_step3SummaryLabel->setWordWrap(true);
    layout->addWidget(m_step3SummaryLabel);

    m_step3ProgressBar = new QProgressBar(page);
    m_step3ProgressBar->setRange(0, 0);
    m_step3ProgressBar->hide();
    layout->addWidget(m_step3ProgressBar);

    m_resultsModel = new TableSuggestedProducts(this);
    m_resultsView  = new QTableView(page);
    m_resultsView->setModel(m_resultsModel);
    m_resultsView->verticalHeader()->hide();
    m_resultsView->verticalHeader()->setDefaultSectionSize(60);
    m_resultsView->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_resultsView->setSelectionMode(QAbstractItemView::SingleSelection);
    m_resultsView->setAlternatingRowColors(true);
    m_resultsView->setEditTriggers(QAbstractItemView::DoubleClicked);
    m_resultsView->horizontalHeader()->setStretchLastSection(false);
    m_resultsView->horizontalHeader()->setSectionResizeMode(
        TableSuggestedProducts::ColImage, QHeaderView::Fixed);
    m_resultsView->setColumnWidth(TableSuggestedProducts::ColImage, 64);
    m_resultsView->horizontalHeader()->setSectionResizeMode(
        TableSuggestedProducts::ColProduct, QHeaderView::Stretch);
    m_resultsView->horizontalHeader()->setSectionResizeMode(
        TableSuggestedProducts::ColSizes, QHeaderView::ResizeToContents);
    m_resultsView->horizontalHeader()->setSectionResizeMode(
        TableSuggestedProducts::ColMonthlySales, QHeaderView::ResizeToContents);
    m_resultsView->horizontalHeader()->setSectionResizeMode(
        TableSuggestedProducts::ColMarketplaces, QHeaderView::ResizeToContents);

    m_resultsView->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_resultsView, &QTableView::customContextMenuRequested,
            this, &DialogSuggestProducts::_showResultsContextMenu);

    layout->addWidget(m_resultsView, 1);
    m_stack->addWidget(page);
}

// ---------------------------------------------------------------------------
// Step navigation & helpers
// ---------------------------------------------------------------------------

void DialogSuggestProducts::_updateNavigationButtons()
{
    if (m_viewSavedMode) {
        m_stepTitleLabel->setText(tr("Latest Saved Product Suggestions"));
        m_backBtn->hide();
        m_nextBtn->hide();
        m_saveResultsBtn->hide();
        m_closeBtn->setEnabled(true);
        return;
    }

    const int step = m_stack->currentIndex();
    if (step == 0) {
        m_stepTitleLabel->setText(tr("Step 1 of 3 — Select Product Types"));
        m_backBtn->setEnabled(false);
        m_nextBtn->setVisible(true);
        m_nextBtn->setText(tr("Next >"));
        m_nextBtn->setEnabled(!m_busy && _checkedProductTypeCount() > 0);
        m_saveResultsBtn->hide();
    } else if (step == 1) {
        m_stepTitleLabel->setText(tr("Step 2 of 3 — Minimum Sizes & Stock Thresholds"));
        m_backBtn->setEnabled(!m_busy);
        m_nextBtn->setVisible(true);
        m_nextBtn->setText(tr("Find Products >"));
        m_nextBtn->setEnabled(!m_busy && m_rulesTable->rowCount() > 0);
        m_saveResultsBtn->hide();
    } else {
        m_stepTitleLabel->setText(tr("Step 3 of 3 — Suggested Products"));
        m_backBtn->setEnabled(!m_busy);
        m_nextBtn->hide();
        m_saveResultsBtn->setVisible(true);
        m_saveResultsBtn->setEnabled(!m_busy);
    }
}

void DialogSuggestProducts::_populateProductTypeTable(const QList<ProductTypeSummary> &summaries)
{
    auto settings = WorkingDirectoryManager::instance()->settings();
    const QStringList savedTypes =
        settings->value(QStringLiteral("SuggestProducts/selectedTypes")).toStringList();
    QSet<QString> savedUpper;
    for (const QString &t : savedTypes)
        savedUpper.insert(t.trimmed().toUpper());

    const QSignalBlocker blocker(m_typesTable);
    m_typesTable->setRowCount(summaries.size());
    for (int r = 0; r < summaries.size(); ++r) {
        const ProductTypeSummary &s = summaries.at(r);

        auto *typeItem = new QTableWidgetItem(s.productType);
        typeItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
        typeItem->setCheckState(savedUpper.contains(s.productType.toUpper())
                                    ? Qt::Checked : Qt::Unchecked);
        m_typesTable->setItem(r, 0, typeItem);

        auto *prodCountItem = new QTableWidgetItem(QString::number(s.productCount));
        prodCountItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        prodCountItem->setTextAlignment(Qt::AlignCenter);
        m_typesTable->setItem(r, 1, prodCountItem);

        auto *skuCountItem = new QTableWidgetItem(QString::number(s.inStockSkuCount));
        skuCountItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        skuCountItem->setTextAlignment(Qt::AlignCenter);
        m_typesTable->setItem(r, 2, skuCountItem);
    }

    _applyTypeFilter(m_typeFilterEdit->text());
    _updateNavigationButtons();
}

void DialogSuggestProducts::_applyTypeFilter(const QString &filterText)
{
    const QString needle = filterText.trimmed();
    for (int r = 0; r < m_typesTable->rowCount(); ++r) {
        const QTableWidgetItem *it = m_typesTable->item(r, 0);
        const bool match = needle.isEmpty()
                           || (it && it->text().contains(needle, Qt::CaseInsensitive));
        m_typesTable->setRowHidden(r, !match);
    }
}

QStringList DialogSuggestProducts::_checkedProductTypes() const
{
    QStringList out;
    for (int r = 0; r < m_typesTable->rowCount(); ++r) {
        const QTableWidgetItem *it = m_typesTable->item(r, 0);
        if (it && it->checkState() == Qt::Checked)
            out.append(it->text());
    }
    return out;
}

int DialogSuggestProducts::_checkedProductTypeCount() const
{
    int count = 0;
    for (int r = 0; r < m_typesTable->rowCount(); ++r) {
        const QTableWidgetItem *it = m_typesTable->item(r, 0);
        if (it && it->checkState() == Qt::Checked)
            ++count;
    }
    return count;
}

void DialogSuggestProducts::_populateRulesTable(const QStringList &selectedTypes)
{
    // Capture any edits made earlier in this dialog session before rebuilding
    for (const ProductTypeRule &r : _currentRules())
        m_sessionRulesByType.insert(r.productType, {r.minSizes, r.minUnits});

    auto settings = WorkingDirectoryManager::instance()->settings();
    const int defSizes = settings->value(QStringLiteral("SuggestProducts/defaultMinSizes"), 5).toInt();
    const int defUnits = settings->value(QStringLiteral("SuggestProducts/defaultMinUnits"), 2).toInt();
    m_defaultMinSizesSpin->setValue(qMax(1, defSizes));
    m_defaultMinUnitsSpin->setValue(qMax(1, defUnits));

    m_rulesTable->setRowCount(selectedTypes.size());
    for (int r = 0; r < selectedTypes.size(); ++r) {
        const QString &pt = selectedTypes.at(r);

        auto *ptItem = new QTableWidgetItem(pt);
        ptItem->setFlags(Qt::ItemIsEnabled);
        m_rulesTable->setItem(r, 0, ptItem);

        int initSizes = settings->value(
            QStringLiteral("SuggestProducts/rules/%1/minSizes").arg(pt), defSizes).toInt();
        int initUnits = settings->value(
            QStringLiteral("SuggestProducts/rules/%1/minUnits").arg(pt), defUnits).toInt();
        if (m_sessionRulesByType.contains(pt)) {
            initSizes = m_sessionRulesByType.value(pt).first;
            initUnits = m_sessionRulesByType.value(pt).second;
        }

        auto *sizesSpin = new QSpinBox(m_rulesTable);
        sizesSpin->setRange(1, 99);
        sizesSpin->setValue(qMax(1, initSizes));
        m_rulesTable->setCellWidget(r, 1, sizesSpin);

        auto *unitsSpin = new QSpinBox(m_rulesTable);
        unitsSpin->setRange(1, 9999);
        unitsSpin->setValue(qMax(1, initUnits));
        m_rulesTable->setCellWidget(r, 2, unitsSpin);
    }
}

QList<ProductTypeRule> DialogSuggestProducts::_currentRules() const
{
    QList<ProductTypeRule> out;
    for (int r = 0; r < m_rulesTable->rowCount(); ++r) {
        const QTableWidgetItem *ptItem = m_rulesTable->item(r, 0);
        auto *sizesSpin = qobject_cast<QSpinBox *>(m_rulesTable->cellWidget(r, 1));
        auto *unitsSpin = qobject_cast<QSpinBox *>(m_rulesTable->cellWidget(r, 2));
        if (!ptItem || !sizesSpin || !unitsSpin)
            continue;
        ProductTypeRule rule;
        rule.productType = ptItem->text();
        rule.minSizes    = sizesSpin->value();
        rule.minUnits    = unitsSpin->value();
        out.append(rule);
    }
    return out;
}

void DialogSuggestProducts::_saveRulesToSettings(const QList<ProductTypeRule> &rules) const
{
    auto settings = WorkingDirectoryManager::instance()->settings();
    QStringList selectedTypes;
    for (const ProductTypeRule &r : rules) {
        selectedTypes.append(r.productType);
        settings->setValue(
            QStringLiteral("SuggestProducts/rules/%1/minSizes").arg(r.productType), r.minSizes);
        settings->setValue(
            QStringLiteral("SuggestProducts/rules/%1/minUnits").arg(r.productType), r.minUnits);
    }
    settings->setValue(QStringLiteral("SuggestProducts/selectedTypes"), selectedTypes);
    settings->setValue(QStringLiteral("SuggestProducts/defaultMinSizes"),
                       m_defaultMinSizesSpin->value());
    settings->setValue(QStringLiteral("SuggestProducts/defaultMinUnits"),
                       m_defaultMinUnitsSpin->value());
}

void DialogSuggestProducts::_onBack()
{
    if (m_busy || m_viewSavedMode)
        return;
    const int cur = m_stack->currentIndex();
    if (cur == 1) {
        for (const ProductTypeRule &r : _currentRules())
            m_sessionRulesByType.insert(r.productType, {r.minSizes, r.minUnits});
        m_stack->setCurrentIndex(0);
    } else if (cur == 2) {
        m_stack->setCurrentIndex(1);
    }
    _updateNavigationButtons();
}

void DialogSuggestProducts::_onNext()
{
    if (m_busy || m_viewSavedMode)
        return;
    const int cur = m_stack->currentIndex();
    if (cur == 0) {
        const QStringList selected = _checkedProductTypes();
        if (selected.isEmpty())
            return;
        _populateRulesTable(selected);
        m_stack->setCurrentIndex(1);
        _updateNavigationButtons();
    } else if (cur == 1) {
        const QList<ProductTypeRule> rules = _currentRules();
        if (rules.isEmpty())
            return;
        _saveRulesToSettings(rules);
        m_stack->setCurrentIndex(2);
        _updateNavigationButtons();
        m_computeTask = _computeStep3Suggestions(rules);
    }
}

void DialogSuggestProducts::_onSaveResults()
{
    SavedSuggestionSnapshot snap;
    snap.savedAtUtc = QDateTime::currentDateTimeUtc();
    snap.rules      = m_lastComputedRules;
    for (const TargetPlatformInventory &p : m_targetPlatforms)
        snap.configuredPlatformNames.append(p.platformDisplayName);
    snap.products = m_resultsModel->products();

    QString error;
    if (!ProductSuggestionEngine::saveSnapshot(m_workingDir, snap, &error)) {
        QMessageBox::critical(this, tr("Save results failed"),
                              tr("Could not save suggestion results:\n%1").arg(error));
        return;
    }

    emit resultsSaved();
    QMessageBox::information(
        this, tr("Results saved"),
        tr("Saved %1 suggested product(s). You can reopen them anytime via \"View latest results\".")
            .arg(snap.products.size()));
}

void DialogSuggestProducts::_showResultsContextMenu(const QPoint &pos)
{
    const QModelIndex idx = m_resultsView->indexAt(pos);
    if (!idx.isValid())
        return;
    const QList<SuggestedProduct> &prods = m_resultsModel->products();
    if (idx.row() < 0 || idx.row() >= prods.size())
        return;

    const SuggestedProduct &p = prods.at(idx.row());
    QMenu menu(this);
    QAction *copyAsin = nullptr;
    if (!p.representativeAsin.isEmpty())
        copyAsin = menu.addAction(tr("Copy ASIN (%1)").arg(p.representativeAsin));
    QAction *copyParentSku = menu.addAction(tr("Copy SKU (%1)").arg(p.displaySku));
    QAction *copyChildSku = nullptr;
    if (!p.representativeSku.isEmpty() && p.representativeSku != p.displaySku)
        copyChildSku = menu.addAction(tr("Copy best-color child SKU (%1)").arg(p.representativeSku));
    QAction *copyTitle = nullptr;
    if (!p.title.isEmpty())
        copyTitle = menu.addAction(tr("Copy title"));

    QAction *chosen = menu.exec(m_resultsView->viewport()->mapToGlobal(pos));
    if (!chosen)
        return;
    if (chosen == copyAsin)
        QGuiApplication::clipboard()->setText(p.representativeAsin);
    else if (chosen == copyParentSku)
        QGuiApplication::clipboard()->setText(p.displaySku);
    else if (chosen == copyChildSku)
        QGuiApplication::clipboard()->setText(p.representativeSku);
    else if (chosen == copyTitle)
        QGuiApplication::clipboard()->setText(p.title);
}

// ---------------------------------------------------------------------------
// Async tasks
// ---------------------------------------------------------------------------

QCoro::Task<void> DialogSuggestProducts::_initStep1Metadata()
{
    QPointer<DialogSuggestProducts> self(this);
    const auto cancelled = m_cancelled;

    auto settings = WorkingDirectoryManager::instance()->settings();
    const QString accountId = settings->value(QStringLiteral("AmazonApi/eu/sellerId")).toString()
                              + QLatin1Char('|')
                              + settings->value(QStringLiteral("AmazonApi/na/sellerId")).toString();

    m_metaBySkuLower = ProductSuggestionEngine::loadLocalCatalogMeta(
        m_workingDir, accountId, m_sourceInventory);

    const QStringList missingSkus =
        ProductSuggestionEngine::skusMissingMetadata(m_sourceInventory, m_metaBySkuLower);

    if (!missingSkus.isEmpty()) {
        m_busy = true;
        m_step1ProgressBar->setRange(0, missingSkus.size());
        m_step1ProgressBar->setValue(0);
        m_step1ProgressBar->show();
        m_step1StatusLabel->setText(
            tr("Fetching product types and attributes for %1 uncached SKU(s)…")
                .arg(missingSkus.size()));
        _updateNavigationButtons();

        co_await ProductSuggestionEngine::fetchMissingSkuMetadata(
            m_workingDir, settings.data(), missingSkus, &m_metaBySkuLower, cancelled,
            [self](int done, int total, const QString &detail) {
                if (!self)
                    return;
                self->m_step1ProgressBar->setRange(0, total);
                self->m_step1ProgressBar->setValue(done);
                self->m_step1StatusLabel->setText(
                    tr("Fetching product types for uncached SKUs (%1/%2) — %3")
                        .arg(done).arg(total).arg(detail));
            });

        if (!self || *cancelled)
            co_return;

        m_busy = false;
        m_step1ProgressBar->hide();
    }

    const QList<ProductTypeSummary> summaries =
        ProductSuggestionEngine::summarizeProductTypes(m_sourceInventory, m_metaBySkuLower);
    _populateProductTypeTable(summaries);

    if (summaries.isEmpty()) {
        m_step1StatusLabel->setText(
            tr("No product types were found for the retrieved inventory. "
               "Check your Amazon EU SP-API credentials or Store/Pricing caches."));
    } else {
        m_step1StatusLabel->setText(
            tr("Select one or more product types (%1 discovered across retrieved inventory):")
                .arg(summaries.size()));
    }
    _updateNavigationButtons();
}

QCoro::Task<void> DialogSuggestProducts::_computeStep3Suggestions(QList<ProductTypeRule> rules)
{
    QPointer<DialogSuggestProducts> self(this);
    const auto cancelled = m_cancelled;

    m_busy = true;
    m_lastComputedRules = rules;
    m_resultsModel->clear();
    m_step3ProgressBar->setRange(0, 0);
    m_step3ProgressBar->show();
    m_step3SummaryLabel->setText(tr("Retrieving latest 30-day Amazon sales…"));
    _updateNavigationButtons();

    auto settings = WorkingDirectoryManager::instance()->settings();
    QHash<QString, int> sales30dBySkuLower;
    bool salesOk = false;
    QString salesError;

    co_await ProductSuggestionEngine::fetchMonthlySales30d(
        m_workingDir, settings.data(), &sales30dBySkuLower, &salesOk, &salesError, cancelled,
        [self](const QString &msg) {
            if (self)
                self->m_step3SummaryLabel->setText(msg);
        });

    if (!self || *cancelled)
        co_return;

    const QList<SuggestedProduct> suggested = ProductSuggestionEngine::computeSuggestions(
        m_sourceInventory, m_metaBySkuLower, rules, m_targetPlatforms,
        sales30dBySkuLower, salesOk);

    m_resultsModel->setProducts(suggested);
    m_step3ProgressBar->hide();
    m_busy = false;
    _updateNavigationButtons();

    int unlistedCount = 0;
    for (const SuggestedProduct &p : suggested) {
        if (p.listedPlatformIds.isEmpty())
            ++unlistedCount;
    }

    QString summary = tr("Found %1 qualifying product(s) (%2 not listed on other marketplaces) — "
                         "sorted by unlisted first, then 30-day Amazon sales.")
                          .arg(suggested.size())
                          .arg(unlistedCount);
    if (!salesOk && !salesError.isEmpty()) {
        summary += QStringLiteral("\n⚠ ")
                   + tr("30-day sales report unavailable (%1) — showing N/A for sales.")
                         .arg(salesError);
    }
    m_step3SummaryLabel->setText(summary);

    m_imageTask = _loadMissingThumbnails(suggested);
}

QCoro::Task<void> DialogSuggestProducts::_loadMissingThumbnails(QList<SuggestedProduct> products)
{
    QPointer<DialogSuggestProducts> self(this);
    const auto cancelled = m_cancelled;

    QNetworkAccessManager nam;
    nam.setTransferTimeout(20000);

    QSet<QString> fetchedAsins;
    for (const SuggestedProduct &p : products) {
        if (!self || *cancelled)
            co_return;
        if (p.representativeAsin.isEmpty() || fetchedAsins.contains(p.representativeAsin))
            continue;
        if (!p.imagePath.isEmpty() && QFile::exists(p.imagePath))
            continue;

        const QString url = amazonThumbnailUrl(p.imageUrl);
        if (url.isEmpty())
            continue;

        fetchedAsins.insert(p.representativeAsin);
        QNetworkRequest req{QUrl(url)};
        QNetworkReply *reply = nam.get(req);
        co_await qCoro(reply).waitForFinished();
        if (!self || *cancelled) {
            reply->deleteLater();
            co_return;
        }

        const QByteArray bytes = reply->readAll();
        const bool ok = (reply->error() == QNetworkReply::NoError);
        reply->deleteLater();

        if (!ok || bytes.isEmpty())
            continue;

        QImage img;
        if (!img.loadFromData(bytes))
            continue;

        const QImage thumb = img.scaled(54, 54, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        QString savedPath;
        if (!m_workingDir.path().isEmpty()) {
            m_workingDir.mkpath(QStringLiteral("stores/thumbs"));
            const QString target = m_workingDir.filePath(
                QStringLiteral("stores/thumbs/%1.jpg").arg(p.representativeAsin));
            QSaveFile sf(target);
            if (sf.open(QIODevice::WriteOnly) && thumb.save(&sf, "JPG") && sf.commit())
                savedPath = target;
        }

        m_resultsModel->updateImageForAsin(p.representativeAsin, thumb, savedPath);
    }
}
