#include "DialogConfirmFbmSync.h"

#include <QApplication>
#include <QBrush>
#include <QColor>
#include <QCryptographicHash>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPainter>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QSaveFile>
#include <QScopeGuard>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTableWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace {

constexpr int kThumbSizePx = 48;
constexpr int kRowHeightPx = 56;

class CenteredPixmapDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);
        const QPixmap px = index.data(Qt::DecorationRole).value<QPixmap>();
        opt.icon = QIcon();
        opt.text.clear();
        const QStyle *style = opt.widget ? opt.widget->style() : QApplication::style();
        style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, opt.widget);

        if (!px.isNull()) {
            const QSize target = px.size().boundedTo(QSize(kThumbSizePx, kThumbSizePx));
            const QPixmap scaled = (px.size() == target)
                                       ? px
                                       : px.scaled(target, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            const int x = opt.rect.x() + (opt.rect.width() - scaled.width()) / 2;
            const int y = opt.rect.y() + (opt.rect.height() - scaled.height()) / 2;
            painter->drawPixmap(x, y, scaled);
        }
    }

    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override
    {
        return QSize(kThumbSizePx + 14, kRowHeightPx);
    }
};

QPixmap loadScaledThumb(const QString &path)
{
    if (path.isEmpty() || !QFileInfo::exists(path))
        return {};
    QPixmap px;
    if (!px.load(path))
        return {};
    return px.scaled(kThumbSizePx, kThumbSizePx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
}

QString formatActionText(const TreeAmzFbmOfferModel::FbmSyncRow &row)
{
    const int puts = row.putCount();
    const int patches = row.patchCount();
    switch (row.status) {
    case TreeAmzFbmOfferModel::FbmSyncRow::Status::CreateOnly:
        return DialogConfirmFbmSync::tr("Create FBM (%1)").arg(puts);
    case TreeAmzFbmOfferModel::FbmSyncRow::Status::UpdateQtyOnly:
        return row.cjQuantity <= 0
                   ? DialogConfirmFbmSync::tr("Set qty = 0 (%1)").arg(patches)
                   : DialogConfirmFbmSync::tr("Update qty only (%1)").arg(patches);
    case TreeAmzFbmOfferModel::FbmSyncRow::Status::CreateAndUpdateQty:
        return DialogConfirmFbmSync::tr("Create (%1) + Update qty (%2)").arg(puts).arg(patches);
    case TreeAmzFbmOfferModel::FbmSyncRow::Status::SkippedNoEligible:
        return DialogConfirmFbmSync::tr("Skipped (no eligible market)");
    case TreeAmzFbmOfferModel::FbmSyncRow::Status::UnmappedNotInCatalog:
        return DialogConfirmFbmSync::tr("Unmapped / not in catalog");
    }
    return {};
}

QPair<QColor, QColor> actionColors(const TreeAmzFbmOfferModel::FbmSyncRow &row)
{
    switch (row.status) {
    case TreeAmzFbmOfferModel::FbmSyncRow::Status::CreateOnly:
        return {QColor(QStringLiteral("#14532d")), QColor(QStringLiteral("#dcfce7"))};
    case TreeAmzFbmOfferModel::FbmSyncRow::Status::UpdateQtyOnly:
        if (row.cjQuantity <= 0)
            return {QColor(QStringLiteral("#312e81")), QColor(QStringLiteral("#e0e7ff"))};
        return {QColor(QStringLiteral("#1e3a5f")), QColor(QStringLiteral("#dbeafe"))};
    case TreeAmzFbmOfferModel::FbmSyncRow::Status::CreateAndUpdateQty:
        return {QColor(QStringLiteral("#134e4a")), QColor(QStringLiteral("#ccfbf1"))};
    case TreeAmzFbmOfferModel::FbmSyncRow::Status::SkippedNoEligible:
        return {QColor(QStringLiteral("#78350f")), QColor(QStringLiteral("#fef3c7"))};
    case TreeAmzFbmOfferModel::FbmSyncRow::Status::UnmappedNotInCatalog:
        return {QColor(QStringLiteral("#7f1d1d")), QColor(QStringLiteral("#fee2e2"))};
    }
    return {QColor(), QColor()};
}

QString formatMarketplacesSummary(const TreeAmzFbmOfferModel::FbmSyncRow &row, QString *tooltipOut)
{
    QStringList createShort, updateShort;
    QStringList tipLines;

    for (const auto &a : row.actions) {
        if (a.kind == TreeAmzFbmOfferModel::FbmOfferAction::CreateOfferPut) {
            createShort << QStringLiteral("%1 (%2 %3)")
                               .arg(a.country)
                               .arg(a.fbmLocalPrice, 0, 'f', 2)
                               .arg(a.currency);
            tipLines << QStringLiteral("PUT  %1 (%2) ASIN=%3 type=%4 price=%5 %6 (FBA %7) qty=%8")
                            .arg(a.fbmSku, a.country, a.asin, a.productType)
                            .arg(a.fbmLocalPrice, 0, 'f', 2)
                            .arg(a.currency)
                            .arg(a.fbaLocalPrice, 0, 'f', 2)
                            .arg(a.targetQuantity);
        } else {
            updateShort << a.country;
            tipLines << QStringLiteral("PATCH %1 (%2) type=%3 qty=%4")
                            .arg(a.fbmSku, a.country, a.productType)
                            .arg(a.targetQuantity);
        }
    }

    if (!row.warnings.isEmpty()) {
        if (!tipLines.isEmpty())
            tipLines << QStringLiteral("--- Skipped / Warnings (%1) ---").arg(row.warnings.size());
        tipLines << row.warnings;
    }
    if (tooltipOut)
        *tooltipOut = tipLines.join(QLatin1Char('\n'));

    QStringList parts;
    if (!createShort.isEmpty())
        parts << DialogConfirmFbmSync::tr("Create: %1").arg(createShort.join(QStringLiteral(", ")));
    if (!updateShort.isEmpty())
        parts << DialogConfirmFbmSync::tr("Update qty: %1").arg(updateShort.join(QStringLiteral(", ")));
    if (!row.warnings.isEmpty()) {
        if (parts.isEmpty())
            parts << row.warnings.first();
        else
            parts << DialogConfirmFbmSync::tr("%1 skipped").arg(row.warnings.size());
    }
    return parts.join(QStringLiteral(" · "));
}

} // namespace

DialogConfirmFbmSync::DialogConfirmFbmSync(const QList<TreeAmzFbmOfferModel::FbmSyncRow> &rows,
                                           const QDir &workingDir,
                                           QWidget *parent)
    : QDialog(parent)
    , m_rows(rows)
    , m_workingDir(workingDir)
{
    setObjectName(QStringLiteral("DialogConfirmFbmSync"));
    setWindowTitle(tr("Confirm Amazon FBM Offer Sync"));
    resize(1140, 640);
    setMinimumSize(860, 440);

    auto *root = new QVBoxLayout(this);
    root->setSpacing(8);

    m_summaryLabel = new QLabel(this);
    m_summaryLabel->setObjectName(QStringLiteral("labelFbmSyncSummary"));
    m_summaryLabel->setWordWrap(true);
    root->addWidget(m_summaryLabel);

    m_table = new QTableWidget(0, ColumnCount, this);
    m_table->setObjectName(QStringLiteral("tableConfirmFbmSync"));
    m_table->setHorizontalHeaderLabels({
        tr("Image"),
        tr("CJ SKU"),
        tr("Amazon FBM SKU"),
        tr("Qty"),
        tr("FBM Action"),
        tr("Marketplaces & Details"),
    });
    m_table->setAlternatingRowColors(true);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->verticalHeader()->setVisible(false);
    m_table->verticalHeader()->setDefaultSectionSize(kRowHeightPx);
    m_table->setIconSize(QSize(kThumbSizePx, kThumbSizePx));
    m_table->setItemDelegateForColumn(ColImage, new CenteredPixmapDelegate(m_table));

    auto *hdr = m_table->horizontalHeader();
    hdr->setStretchLastSection(true);
    hdr->setSectionResizeMode(ColImage, QHeaderView::Fixed);
    m_table->setColumnWidth(ColImage, kThumbSizePx + 16);
    m_table->setColumnWidth(ColCjSku, 185);
    m_table->setColumnWidth(ColAmazonSku, 240);
    m_table->setColumnWidth(ColQuantity, 58);
    m_table->setColumnWidth(ColFbmAction, 195);
    root->addWidget(m_table, 1);

    m_detailsEdit = new QPlainTextEdit(this);
    m_detailsEdit->setObjectName(QStringLiteral("plainTextFbmSyncDetails"));
    m_detailsEdit->setReadOnly(true);
    m_detailsEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_detailsEdit->setMaximumHeight(170);
    m_detailsEdit->setVisible(false);
    root->addWidget(m_detailsEdit);

    auto *btnRow = new QHBoxLayout;
    m_btnSelectAll = new QPushButton(tr("Select all"), this);
    m_btnSelectAll->setObjectName(QStringLiteral("buttonFbmSyncSelectAll"));
    m_btnUnselectAll = new QPushButton(tr("Unselect all"), this);
    m_btnUnselectAll->setObjectName(QStringLiteral("buttonFbmSyncUnselectAll"));
    m_btnToggleDetails = new QPushButton(tr("Show Details / Warnings…"), this);
    m_btnToggleDetails->setObjectName(QStringLiteral("buttonFbmSyncToggleDetails"));
    m_btnToggleDetails->setCheckable(true);

    btnRow->addWidget(m_btnSelectAll);
    btnRow->addWidget(m_btnUnselectAll);
    btnRow->addSpacing(12);
    btnRow->addWidget(m_btnToggleDetails);
    btnRow->addStretch(1);

    m_btnCancel = new QPushButton(tr("Cancel"), this);
    m_btnCancel->setObjectName(QStringLiteral("buttonFbmSyncCancel"));
    m_btnCancel->setDefault(true);
    m_btnSubmit = new QPushButton(tr("Submit"), this);
    m_btnSubmit->setObjectName(QStringLiteral("buttonFbmSyncSubmit"));
    btnRow->addWidget(m_btnCancel);
    btnRow->addWidget(m_btnSubmit);
    root->addLayout(btnRow);

    populateTable();
    updateSummaryAndDetails();

    connect(m_table, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *item) {
        if (!m_updatingChecks && item && item->column() == ColCjSku)
            updateSummaryAndDetails();
    });
    connect(m_btnSelectAll, &QPushButton::clicked, this, [this] { setAllActionableChecked(true); });
    connect(m_btnUnselectAll, &QPushButton::clicked, this, [this] { setAllActionableChecked(false); });
    connect(m_btnToggleDetails, &QPushButton::toggled, this, [this](bool visible) {
        m_detailsEdit->setVisible(visible);
        updateSummaryAndDetails();
    });
    connect(m_btnCancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(m_btnSubmit, &QPushButton::clicked, this, &QDialog::accept);
}

DialogConfirmFbmSync::~DialogConfirmFbmSync() = default;

QString DialogConfirmFbmSync::resolveLocalImagePath(const TreeAmzFbmOfferModel::FbmSyncRow &row) const
{
    if (!row.imagePath.isEmpty() && QFileInfo::exists(row.imagePath))
        return row.imagePath;

    const bool hasWorkingDir = !m_workingDir.path().isEmpty() && m_workingDir.path() != QLatin1String(".");
    if (hasWorkingDir && !row.asin.isEmpty()) {
        for (const QString &ext : {QStringLiteral(".jpg"), QStringLiteral(".png"), QStringLiteral(".webp")}) {
            const QString candidate = m_workingDir.filePath(QStringLiteral("stores/thumbs/") + row.asin + ext);
            if (QFileInfo::exists(candidate))
                return candidate;
        }
    }
    if (hasWorkingDir && !row.imageUrl.isEmpty()) {
        const QString hash = QString::fromLatin1(
            QCryptographicHash::hash(row.imageUrl.toUtf8(), QCryptographicHash::Sha256).toHex());
        const QString cached = m_workingDir.filePath(QStringLiteral("cache/cj/thumbs/") + hash + QStringLiteral(".img"));
        if (QFileInfo::exists(cached))
            return cached;
    }
    return {};
}

void DialogConfirmFbmSync::startAsyncImageFetch(int tableRow, const QString &imageUrl)
{
    if (!imageUrl.startsWith(QLatin1String("http://"), Qt::CaseInsensitive)
        && !imageUrl.startsWith(QLatin1String("https://"), Qt::CaseInsensitive)) {
        return;
    }
    if (!m_imgNam) {
        m_imgNam = new QNetworkAccessManager(this);
        m_imgNam->setTransferTimeout(10'000);
    }

    QNetworkRequest req{QUrl(imageUrl)};
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply *reply = m_imgNam->get(req);
    const QPointer<DialogConfirmFbmSync> self(this);
    const QDir workDir = m_workingDir;

    connect(reply, &QNetworkReply::finished, this, [self, reply, tableRow, imageUrl, workDir]() {
        const QByteArray data = (reply->error() == QNetworkReply::NoError) ? reply->readAll() : QByteArray();
        reply->deleteLater();
        if (!self || data.isEmpty() || !self->m_table || tableRow < 0 || tableRow >= self->m_table->rowCount())
            return;

        QPixmap px;
        if (!px.loadFromData(data))
            return;

        if (!workDir.path().isEmpty() && workDir.path() != QLatin1String(".")) {
            const QString hash = QString::fromLatin1(
                QCryptographicHash::hash(imageUrl.toUtf8(), QCryptographicHash::Sha256).toHex());
            const QString cacheDir = workDir.filePath(QStringLiteral("cache/cj/thumbs"));
            QDir().mkpath(cacheDir);
            QSaveFile f(cacheDir + QLatin1Char('/') + hash + QStringLiteral(".img"));
            if (f.open(QIODevice::WriteOnly)) {
                f.write(data);
                f.commit();
            }
        }

        if (auto *imgItem = self->m_table->item(tableRow, ColImage)) {
            const QSignalBlocker b(self->m_table);
            imgItem->setData(Qt::DecorationRole,
                             px.scaled(kThumbSizePx, kThumbSizePx, Qt::KeepAspectRatio, Qt::SmoothTransformation));
        }
    });
}

void DialogConfirmFbmSync::populateTable()
{
    m_updatingChecks = true;
    auto guard = qScopeGuard([this] { m_updatingChecks = false; });

    m_table->setRowCount(m_rows.size());
    QFont boldFont = m_table->font();
    boldFont.setBold(true);

    int actionableRows = 0;
    for (int r = 0; r < m_rows.size(); ++r) {
        const auto &row = m_rows[r];
        if (row.hasActions())
            ++actionableRows;

        // Col 0: Product Image
        auto *imgItem = new QTableWidgetItem;
        imgItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        const QString localImg = resolveLocalImagePath(row);
        const QPixmap thumb = loadScaledThumb(localImg);
        if (!thumb.isNull()) {
            imgItem->setData(Qt::DecorationRole, thumb);
        } else if (!row.imageUrl.isEmpty()) {
            startAsyncImageFetch(r, row.imageUrl);
        }
        m_table->setItem(r, ColImage, imgItem);

        // Col 1: CJ SKU (checkable when actionable)
        const QString cjLabel = !row.cjSku.isEmpty()
                                    ? row.cjSku
                                    : (row.cjQuantity <= 0 ? tr("(existing FBM · qty 0)") : row.cjVid);
        auto *cjItem = new QTableWidgetItem(cjLabel);
        if (row.hasActions()) {
            cjItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
            cjItem->setCheckState(Qt::Checked);
        } else {
            cjItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
            cjItem->setForeground(QBrush(QColor(QStringLiteral("#9ca3af"))));
        }
        QStringList cjTip;
        if (!row.cjSku.isEmpty())         cjTip << tr("CJ SKU: %1").arg(row.cjSku);
        if (!row.cjVid.isEmpty())         cjTip << tr("CJ VID: %1").arg(row.cjVid);
        if (!row.cjPid.isEmpty())         cjTip << tr("CJ PID: %1").arg(row.cjPid);
        if (!row.cjProductName.isEmpty()) cjTip << tr("CJ Product: %1").arg(row.cjProductName);
        if (!row.cjVariantKey.isEmpty())  cjTip << tr("CJ Variant: %1").arg(row.cjVariantKey);
        if (!cjTip.isEmpty())
            cjItem->setToolTip(cjTip.join(QLatin1Char('\n')));
        m_table->setItem(r, ColCjSku, cjItem);

        // Col 2: Amazon FBM SKU + metadata
        QString amzText;
        if (!row.fbmSku.isEmpty()) {
            amzText = row.fbmSku;
            QStringList meta;
            if (!row.asin.isEmpty())   meta << row.asin;
            if (!row.color.isEmpty())  meta << row.color;
            if (!row.sizeFr.isEmpty()) meta << row.sizeFr;
            if (!meta.isEmpty())
                amzText += QLatin1Char('\n') + meta.join(QStringLiteral(" · "));
        } else {
            amzText = tr("— (unmapped)");
            if (!row.cjVariantKey.isEmpty())
                amzText += QLatin1Char('\n') + row.cjVariantKey;
        }
        auto *amzItem = new QTableWidgetItem(amzText);
        amzItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        if (row.fbmSku.isEmpty())
            amzItem->setForeground(QBrush(QColor(QStringLiteral("#9ca3af"))));
        QStringList amzTip;
        if (!row.baseSku.isEmpty())     amzTip << tr("Base FBA SKU: %1").arg(row.baseSku);
        if (!row.fbmSku.isEmpty())      amzTip << tr("Target FBM SKU: %1").arg(row.fbmSku);
        if (!row.asin.isEmpty())        amzTip << tr("ASIN: %1").arg(row.asin);
        if (!row.productType.isEmpty()) amzTip << tr("Type: %1").arg(row.productType);
        if (!row.title.isEmpty())       amzTip << tr("Title: %1").arg(row.title);
        if (!amzTip.isEmpty())
            amzItem->setToolTip(amzTip.join(QLatin1Char('\n')));
        m_table->setItem(r, ColAmazonSku, amzItem);

        // Col 3: Quantity
        auto *qtyItem = new QTableWidgetItem(QString::number(row.cjQuantity));
        qtyItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        qtyItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        qtyItem->setFont(boldFont);
        m_table->setItem(r, ColQuantity, qtyItem);

        // Col 4: FBM Action (Create FBM vs Update qty only vs Skipped/Unmapped)
        auto *actItem = new QTableWidgetItem(formatActionText(row));
        actItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        actItem->setTextAlignment(Qt::AlignCenter);
        actItem->setFont(boldFont);
        const auto [bg, fg] = actionColors(row);
        if (bg.isValid())
            actItem->setBackground(QBrush(bg));
        if (fg.isValid())
            actItem->setForeground(QBrush(fg));
        m_table->setItem(r, ColFbmAction, actItem);

        // Col 5: Marketplaces & Details
        QString mktTip;
        auto *mktItem = new QTableWidgetItem(formatMarketplacesSummary(row, &mktTip));
        mktItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        if (!mktTip.isEmpty())
            mktItem->setToolTip(mktTip);
        m_table->setItem(r, ColMarketplaces, mktItem);
    }

    m_btnSelectAll->setEnabled(actionableRows > 0);
    m_btnUnselectAll->setEnabled(actionableRows > 0);
}

void DialogConfirmFbmSync::setAllActionableChecked(bool checked)
{
    m_updatingChecks = true;
    {
        auto guard = qScopeGuard([this] { m_updatingChecks = false; });
        for (int r = 0; r < m_rows.size(); ++r) {
            if (!m_rows[r].hasActions())
                continue;
            if (auto *item = m_table->item(r, ColCjSku))
                item->setCheckState(checked ? Qt::Checked : Qt::Unchecked);
        }
    }
    updateSummaryAndDetails();
}

QList<TreeAmzFbmOfferModel::FbmOfferAction> DialogConfirmFbmSync::selectedActions() const
{
    QList<TreeAmzFbmOfferModel::FbmOfferAction> out;
    for (int r = 0; r < m_rows.size() && r < m_table->rowCount(); ++r) {
        if (!m_rows[r].hasActions())
            continue;
        const auto *item = m_table->item(r, ColCjSku);
        if (item && item->checkState() == Qt::Checked)
            out.append(m_rows[r].actions);
    }
    return out;
}

void DialogConfirmFbmSync::updateSummaryAndDetails()
{
    int cjInStockSkus = 0;
    int cjTotalUnits = 0;
    int zeroingFbmSkus = 0;
    int actionableSkus = 0;
    int selectedSkus = 0;
    int putCount = 0;
    int patchCount = 0;
    QStringList actionLines;
    QStringList allWarnings;

    for (int r = 0; r < m_rows.size() && r < m_table->rowCount(); ++r) {
        const auto &row = m_rows[r];
        if (row.cjQuantity > 0) {
            ++cjInStockSkus;
            cjTotalUnits += row.cjQuantity;
        } else if (row.hasActions()) {
            ++zeroingFbmSkus;
        }
        allWarnings.append(row.warnings);

        if (!row.hasActions())
            continue;
        ++actionableSkus;
        const auto *item = m_table->item(r, ColCjSku);
        if (!item || item->checkState() != Qt::Checked)
            continue;

        ++selectedSkus;
        for (const auto &a : row.actions) {
            if (a.kind == TreeAmzFbmOfferModel::FbmOfferAction::CreateOfferPut) {
                ++putCount;
                actionLines << QStringLiteral("PUT  %1 (%2) ASIN=%3 type=%4 price=%5 %6 (FBA %7) qty=%8")
                                   .arg(a.fbmSku, a.country, a.asin, a.productType)
                                   .arg(a.fbmLocalPrice, 0, 'f', 2)
                                   .arg(a.currency)
                                   .arg(a.fbaLocalPrice, 0, 'f', 2)
                                   .arg(a.targetQuantity);
            } else {
                ++patchCount;
                actionLines << QStringLiteral("PATCH %1 (%2) type=%3 qty=%4")
                                   .arg(a.fbmSku, a.country, a.productType)
                                   .arg(a.targetQuantity);
            }
        }
    }

    const int totalActions = putCount + patchCount;
    QString summary = tr("<b>CJ private inventory:</b> %1 SKU(s) in stock (%2 unit(s))")
                          .arg(cjInStockSkus)
                          .arg(cjTotalUnits);
    if (zeroingFbmSkus > 0)
        summary += tr(" + %1 existing FBM SKU(s) with 0 CJ stock").arg(zeroingFbmSkus);

    summary += tr("<br><b>Planned Amazon actions for %1 / %2 actionable SKU(s):</b> "
                  "%3 new offer(s) (PUT LISTING_OFFER_ONLY) · "
                  "%4 quantity update(s) (PATCH fulfillment_availability) · "
                  "%5 warning(s) skipped")
                   .arg(selectedSkus)
                   .arg(actionableSkus)
                   .arg(putCount)
                   .arg(patchCount)
                   .arg(allWarnings.size());
    m_summaryLabel->setText(summary);

    QStringList details = actionLines;
    if (!allWarnings.isEmpty()) {
        if (!details.isEmpty())
            details << QString();
        details << QStringLiteral("--- Warnings (%1) ---").arg(allWarnings.size());
        details << allWarnings;
    }
    m_detailsEdit->setPlainText(details.join(QLatin1Char('\n')));

    const bool detailsOpen = m_btnToggleDetails->isChecked();
    m_btnToggleDetails->setText(
        detailsOpen
            ? tr("Hide Details / Warnings (%1)").arg(allWarnings.size())
            : tr("Show Details / Warnings (%1)").arg(allWarnings.size()));

    m_btnSubmit->setEnabled(totalActions > 0);
    m_btnSubmit->setText(totalActions > 0
                             ? tr("Submit %1 Action(s)").arg(totalActions)
                             : tr("No Actions to Submit"));
}
