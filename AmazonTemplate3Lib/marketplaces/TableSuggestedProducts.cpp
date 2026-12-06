#include "TableSuggestedProducts.h"

#include <QFileInfo>

TableSuggestedProducts::TableSuggestedProducts(QObject *parent)
    : QAbstractTableModel(parent)
{
}

void TableSuggestedProducts::setProducts(const QList<SuggestedProduct> &products)
{
    beginResetModel();
    m_products = products;
    m_thumbnailsByAsin.clear();
    for (const SuggestedProduct &p : m_products) {
        if (p.representativeAsin.isEmpty() || m_thumbnailsByAsin.contains(p.representativeAsin))
            continue;
        if (!p.imagePath.isEmpty() && QFileInfo::exists(p.imagePath)) {
            QImage img(p.imagePath);
            if (!img.isNull()) {
                m_thumbnailsByAsin.insert(
                    p.representativeAsin,
                    img.scaled(54, 54, Qt::KeepAspectRatio, Qt::SmoothTransformation));
            }
        }
    }
    endResetModel();
}

void TableSuggestedProducts::clear()
{
    beginResetModel();
    m_products.clear();
    m_thumbnailsByAsin.clear();
    endResetModel();
}

void TableSuggestedProducts::updateImageForAsin(const QString &asin,
                                                const QImage &image,
                                                const QString &savedPath)
{
    if (asin.isEmpty() || image.isNull())
        return;

    const QImage scaled = image.scaled(54, 54, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    m_thumbnailsByAsin.insert(asin, scaled);

    for (int r = 0; r < m_products.size(); ++r) {
        if (m_products[r].representativeAsin.compare(asin, Qt::CaseInsensitive) == 0) {
            if (!savedPath.isEmpty())
                m_products[r].imagePath = savedPath;
            const QModelIndex idx = index(r, ColImage);
            emit dataChanged(idx, idx, {Qt::DecorationRole});
        }
    }
}

int TableSuggestedProducts::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_products.size();
}

int TableSuggestedProducts::columnCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : ColCount;
}

QVariant TableSuggestedProducts::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_products.size())
        return {};

    const SuggestedProduct &p = m_products.at(index.row());

    if (index.column() == ColImage) {
        if (role == Qt::DecorationRole) {
            const QImage img = m_thumbnailsByAsin.value(p.representativeAsin);
            if (!img.isNull())
                return img;
        }
        return {};
    }

    if (role == Qt::TextAlignmentRole) {
        if (index.column() == ColSizes || index.column() == ColMonthlySales)
            return int(Qt::AlignCenter);
        return int(Qt::AlignLeft | Qt::AlignVCenter);
    }

    if (role == Qt::DisplayRole) {
        switch (index.column()) {
        case ColProduct: {
            QString headerLine = p.displaySku;
            if (!p.representativeAsin.isEmpty() && p.representativeAsin != p.displaySku)
                headerLine += QStringLiteral("  (%1)").arg(p.representativeAsin);
            if (!p.productType.isEmpty())
                headerLine += QStringLiteral("  [%1]").arg(p.productType);
            if (!p.bestColor.isEmpty())
                headerLine += QStringLiteral("  •  %1").arg(p.bestColor);
            if (p.title.isEmpty())
                return headerLine;
            return headerLine + QLatin1Char('\n') + p.title;
        }
        case ColSizes:
            return QStringLiteral("%1 / %2").arg(p.totalSizes).arg(p.qualifyingSizes);
        case ColMonthlySales:
            return p.monthlySales30d >= 0 ? QString::number(p.monthlySales30d)
                                          : QStringLiteral("N/A");
        case ColMarketplaces:
            return p.listedPlatformNames.isEmpty()
                       ? QStringLiteral("—")
                       : p.listedPlatformNames.join(QStringLiteral(", "));
        default:
            return {};
        }
    }

    if (role == Qt::EditRole && index.column() == ColProduct) {
        return !p.representativeAsin.isEmpty() ? p.representativeAsin : p.displaySku;
    }

    if (role == Qt::ToolTipRole) {
        switch (index.column()) {
        case ColProduct: {
            QStringList lines;
            lines << tr("Parent / Display SKU: %1").arg(p.displaySku);
            if (!p.representativeSku.isEmpty() && p.representativeSku != p.displaySku)
                lines << tr("Best-color SKU: %1").arg(p.representativeSku);
            if (!p.representativeAsin.isEmpty())
                lines << tr("Representative ASIN: %1").arg(p.representativeAsin);
            if (!p.productType.isEmpty())
                lines << tr("Product type: %1").arg(p.productType);
            if (!p.bestColor.isEmpty())
                lines << tr("Best qualifying color: %1").arg(p.bestColor);
            if (!p.title.isEmpty())
                lines << p.title;
            return lines.join(QLatin1Char('\n'));
        }
        case ColSizes: {
            QStringList lines;
            if (!p.bestColor.isEmpty())
                lines << tr("Best color: %1").arg(p.bestColor);
            lines << tr("Total sizes: %1").arg(p.totalSizes);
            lines << tr("Sizes with ≥ %1 unit(s) in stock: %2")
                         .arg(p.minUnitsThreshold)
                         .arg(p.qualifyingSizes);
            lines << tr("Total available stock in best color: %1").arg(p.totalAvailableUnits);
            if (!p.sizesBreakdownTooltip.isEmpty())
                lines << tr("Per-size stock: %1").arg(p.sizesBreakdownTooltip);
            return lines.join(QLatin1Char('\n'));
        }
        case ColMonthlySales:
            return p.monthlySales30d >= 0
                       ? tr("%1 unit(s) sold on Amazon over the last 30 days (best color%2)")
                             .arg(p.monthlySales30d)
                             .arg(p.bestColor.isEmpty() ? QString()
                                                        : QStringLiteral(": %1").arg(p.bestColor))
                       : tr("30-day Amazon sales unavailable");
        case ColMarketplaces:
            return p.listedStoreDetails.isEmpty()
                       ? tr("Not listed on any other configured marketplace")
                       : p.listedStoreDetails.join(QLatin1Char('\n'));
        default:
            return {};
        }
    }

    return {};
}

QVariant TableSuggestedProducts::headerData(int section,
                                            Qt::Orientation orientation,
                                            int role) const
{
    if (orientation != Qt::Horizontal)
        return {};

    if (role == Qt::DisplayRole) {
        switch (section) {
        case ColImage:        return tr("Image");
        case ColProduct:      return tr("Product");
        case ColSizes:        return tr("Sizes / Min Stock");
        case ColMonthlySales: return tr("Monthly Sales");
        case ColMarketplaces: return tr("Other Marketplaces");
        default:              return {};
        }
    }

    if (role == Qt::ToolTipRole) {
        switch (section) {
        case ColImage:
            return tr("Representative image of the product's best qualifying color");
        case ColProduct:
            return tr("Parent SKU, representative ASIN, product type, best color, and title "
                      "(double-click or right-click to copy ASIN/SKU)");
        case ColSizes:
            return tr("Total sizes / sizes meeting the minimum stock threshold (best qualifying color)");
        case ColMonthlySales:
            return tr("Amazon units sold over the last 30 days for the best qualifying color");
        case ColMarketplaces:
            return tr("Configured marketplaces in addition to Amazon where this product already exists");
        default:
            return {};
        }
    }

    return {};
}

Qt::ItemFlags TableSuggestedProducts::flags(const QModelIndex &index) const
{
    if (!index.isValid())
        return Qt::NoItemFlags;
    Qt::ItemFlags f = Qt::ItemIsEnabled | Qt::ItemIsSelectable;
    if (index.column() == ColProduct)
        f |= Qt::ItemIsEditable; // Opens read-only editor for easy ASIN/SKU copying
    return f;
}

bool TableSuggestedProducts::setData(const QModelIndex &, const QVariant &, int)
{
    return false;
}
