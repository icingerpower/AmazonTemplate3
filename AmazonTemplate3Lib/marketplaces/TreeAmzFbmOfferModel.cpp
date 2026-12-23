#include "TreeAmzFbmOfferModel.h"
#include "apis/AmazonCatalogApi.h"
#include <QBrush>
#include <QColor>
#include <QDateTime>
#include <QFileInfo>
#include <QFont>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPixmap>
#include <QPixmapCache>
#include <algorithm>
#include <cmath>

namespace {

QString deriveParentKey(const Pricing::Row &row, const QHash<QString, QString> &parentSkuBySkuLower)
{
    const QString mapped = parentSkuBySkuLower.value(row.sku.toLower()).trimmed();
    if (!mapped.isEmpty())
        return mapped;
    const QString spu = CjSkuMappingStore::extractCjSpu(row.sku);
    if (!spu.isEmpty())
        return spu;
    const int dash = row.sku.indexOf(QLatin1Char('-'));
    if (dash > 0)
        return row.sku.left(dash);
    return row.sku;
}

QString deriveCjParentSpu(const QString &parentKey, const QString &sku)
{
    QString spu = CjSkuMappingStore::extractCjSpu(parentKey);
    if (!spu.isEmpty())
        return spu;
    spu = CjSkuMappingStore::extractCjSpu(sku);
    if (!spu.isEmpty())
        return spu;
    return parentKey;
}

TreeAmzFbmOfferModel::RegionalSales fallbackSalesForRow(const Pricing::Row &row,
                                                        const QList<Pricing::Market> &markets)
{
    TreeAmzFbmOfferModel::RegionalSales rs;
    if (row.sales90 <= 0)
        return rs;
    bool hasEu = false, hasNa = false, hasJp = false;
    for (const auto &m : markets) {
        if (!row.listings.value(m.id).exists)
            continue;
        if (m.continent == QLatin1String("Americas"))
            hasNa = true;
        else if (m.continent == QLatin1String("Asia"))
            hasJp = true;
        else
            hasEu = true;
    }
    if (hasEu || (!hasNa && !hasJp))
        rs.eu = row.sales90;
    else if (hasNa)
        rs.na = row.sales90;
    else
        rs.jp = row.sales90;
    return rs;
}

QPixmap loadThumb(const QString &imagePath)
{
    if (imagePath.isEmpty())
        return {};
    const QString cacheKey = QStringLiteral("fbm_thumb:") + imagePath;
    QPixmap px;
    if (!QPixmapCache::find(cacheKey, &px)) {
        if (px.load(imagePath)) {
            px = px.scaled(42, 42, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            QPixmapCache::insert(cacheKey, px);
        }
    }
    return px;
}

} // namespace

TreeAmzFbmOfferModel::TreeAmzFbmOfferModel(QObject *parent)
    : QAbstractItemModel(parent)
{
}

bool TreeAmzFbmOfferModel::isFbmSku(const QString &sku)
{
    return sku.trimmed().endsWith(QLatin1String("-FBM"), Qt::CaseInsensitive);
}

QString TreeAmzFbmOfferModel::baseSkuFromFbm(const QString &fbmSku)
{
    const QString trimmed = fbmSku.trimmed();
    if (isFbmSku(trimmed))
        return trimmed.left(trimmed.size() - 4);
    return trimmed;
}

QString TreeAmzFbmOfferModel::fbmSkuForBase(const QString &baseSku)
{
    const QString trimmed = baseSku.trimmed();
    if (isFbmSku(trimmed))
        return trimmed;
    return trimmed + QStringLiteral("-FBM");
}

QHash<QString, TreeAmzFbmOfferModel::RegionalSales>
TreeAmzFbmOfferModel::parseStoreSalesV2Last90Days(const QByteArray &jsonBytes, QString *endDateIsoOut)
{
    if (endDateIsoOut)
        endDateIsoOut->clear();
    QHash<QString, RegionalSales> byAsinUpper;
    const QJsonObject root = QJsonDocument::fromJson(jsonBytes).object();
    if (root.value(QStringLiteral("version")).toInt() != 2)
        return byAsinUpper;

    const QDateTime endDt = QDateTime::fromString(root.value(QStringLiteral("endUtc")).toString(), Qt::ISODate);
    if (!endDt.isValid())
        return byAsinUpper;
    if (endDateIsoOut)
        *endDateIsoOut = endDt.date().toString(Qt::ISODate);

    const qint64 endEpoch = endDt.toSecsSinceEpoch();
    const qint64 cutoff   = endEpoch - 90LL * 86400LL;
    const QJsonObject slices = root.value(QStringLiteral("slices")).toObject();

    for (auto it = slices.constBegin(); it != slices.constEnd(); ++it) {
        const QString key = it.key();
        const int slash = key.indexOf(QLatin1Char('/'));
        if (slash <= 0)
            continue;
        bool okTs = false;
        const qint64 sliceStart = key.mid(slash + 1).toLongLong(&okTs);
        if (!okTs || sliceStart >= endEpoch)
            continue;
        // Include slices whose midpoint falls inside the last 90 days (covers the 3 latest
        // 30-day slices plus any trailing partial slice).
        if (sliceStart + 15LL * 86400LL < cutoff)
            continue;

        const QString firstMp = key.left(slash).section(QLatin1Char(','), 0, 0).trimmed();
        const QString region  = AmazonCatalogApi::lwaRegionForMarketplace(firstMp);
        const QJsonObject byAsin = it.value().toObject();
        for (auto ait = byAsin.constBegin(); ait != byAsin.constEnd(); ++ait) {
            const int units = ait.value().toInt(0);
            if (units <= 0)
                continue;
            const QString asinKey = ait.key().trimmed().toUpper();
            if (asinKey.isEmpty())
                continue;
            auto &rs = byAsinUpper[asinKey];
            if (region == QLatin1String("NA"))
                rs.na += units;
            else if (region == QLatin1String("JP"))
                rs.jp += units;
            else
                rs.eu += units;
        }
    }
    return byAsinUpper;
}

double TreeAmzFbmOfferModel::computeFbmPrice(double fbaLocalPrice,
                                             const QString &productType,
                                             const QString &marketCurrency,
                                             double eurToLocalRate,
                                             const QHash<QString, double> &deltaEurByProductType,
                                             double *deltaEurOut)
{
    if (!Pricing::validPrice(fbaLocalPrice))
        return -1.0;

    const QString typeKey = productType.trimmed().toUpper();
    double deltaEur = deltaEurByProductType.value(typeKey, 0.0);
    if (!std::isfinite(deltaEur) || deltaEur < 0.0)
        deltaEur = 0.0;
    if (deltaEurOut)
        *deltaEurOut = deltaEur;

    const bool isEur = marketCurrency.trimmed().compare(QLatin1String("EUR"), Qt::CaseInsensitive) == 0;
    if (isEur)
        return Pricing::rounded(fbaLocalPrice + deltaEur);

    // Non-EUR marketplace: never assume 1:1 parity!
    if (!std::isfinite(eurToLocalRate) || eurToLocalRate <= 0.0)
        return -1.0;

    return Pricing::rounded(fbaLocalPrice + deltaEur * eurToLocalRate);
}

void TreeAmzFbmOfferModel::setMappingStore(CjSkuMappingStore *store)
{
    m_mappingStore = store;
    refreshFromMappingStore();
}

void TreeAmzFbmOfferModel::setMarkets(const QList<Pricing::Market> &markets)
{
    m_markets = markets;
    rebuild(false);
}

void TreeAmzFbmOfferModel::setCatalogData(const QList<Pricing::Row> &rows,
                                          const QHash<QString, QString> &parentSkuBySkuLower,
                                          const QHash<QString, RegionalSales> &regionalSalesBySkuLower,
                                          const QHash<QString, RegionalInventory> &regionalInvBySkuLower)
{
    m_allRows = rows;
    m_parentSkuBySkuLower = parentSkuBySkuLower;
    if (!regionalSalesBySkuLower.isEmpty())
        m_regionalSalesBySkuLower = regionalSalesBySkuLower;
    if (!regionalInvBySkuLower.isEmpty())
        m_regionalInvBySkuLower = regionalInvBySkuLower;
    rebuild(true);
}

void TreeAmzFbmOfferModel::setRegionalSales(const QHash<QString, RegionalSales> &regionalSalesBySkuLower)
{
    m_regionalSalesBySkuLower = regionalSalesBySkuLower;
    rebuild(false);
}

void TreeAmzFbmOfferModel::setRegionalInventory(const QHash<QString, RegionalInventory> &regionalInvBySkuLower)
{
    m_regionalInvBySkuLower = regionalInvBySkuLower;
    rebuild(false);
}

void TreeAmzFbmOfferModel::setCjStockBySkuLower(const QHash<QString, int> &cjStockBySkuLower)
{
    m_cjStockBySkuLower = cjStockBySkuLower;
    rebuild(false);
}

void TreeAmzFbmOfferModel::setOrderRules(int orderQty, int triggerMaxStock)
{
    m_orderQty = qMax(0, orderQty);
    m_triggerMaxStock = qMax(0, triggerMaxStock);
    rebuild(false);
}

void TreeAmzFbmOfferModel::setPriceDeltaEurByProductType(const QHash<QString, double> &deltas)
{
    m_priceDeltaEurByType.clear();
    for (auto it = deltas.cbegin(); it != deltas.cend(); ++it) {
        const QString key = it.key().trimmed().toUpper();
        if (!key.isEmpty())
            m_priceDeltaEurByType.insert(key, qMax(0.0, it.value()));
    }
    if (!m_groups.isEmpty()) {
        for (int g = 0; g < m_groups.size(); ++g) {
            const QModelIndex pIdx = index(g, ColFbmStatus);
            emit dataChanged(pIdx, pIdx);
            if (!m_groups[g].children.isEmpty()) {
                emit dataChanged(index(0, ColFbmStatus, index(g, 0)),
                                 index(m_groups[g].children.size() - 1, ColFbmStatus, index(g, 0)));
            }
        }
    }
}

void TreeAmzFbmOfferModel::setFilter(const PricingFilterProxy::Filter &filter, int maxFbaStock)
{
    m_filter = filter;
    m_maxFbaStock = maxFbaStock;
    rebuild(true);
}

void TreeAmzFbmOfferModel::setSortMode(SortMode mode)
{
    if (m_sortMode == mode)
        return;
    m_sortMode = mode;
    if (m_groups.isEmpty())
        return;
    beginResetModel();
    sortGroups(m_groups);
    endResetModel();
}

void TreeAmzFbmOfferModel::refreshFromMappingStore()
{
    if (!m_mappingStore || m_groups.isEmpty())
        return;
    for (int g = 0; g < m_groups.size(); ++g) {
        auto &group = m_groups[g];
        for (int c = 0; c < group.children.size(); ++c) {
            auto &child = group.children[c];
            const CjSkuMapping mapping = m_mappingStore->mappingFor(child.sku);
            child.cjPid         = mapping.cjPid;
            child.cjVid         = mapping.cjVid;
            child.cjVariantSku  = mapping.cjVariantSku;
            child.cjVariantName = mapping.variantLabel;
            // Also refresh CJ stock if mapped by variantSku/vid
            int stock = m_cjStockBySkuLower.value(child.sku.toLower(), -1);
            if (stock < 0 && !child.cjVariantSku.isEmpty())
                stock = m_cjStockBySkuLower.value(child.cjVariantSku.toLower(), -1);
            if (stock < 0 && !child.cjVid.isEmpty())
                stock = m_cjStockBySkuLower.value(child.cjVid.toLower(), -1);
            if (stock >= 0) {
                child.cjStock = stock;
                child.suggestedBuyQty = computeSuggestedBuyQty(child.sku.toLower(), child.cjStock, &child.manualBuyQty);
            }
        }
        const QModelIndex pStart = index(g, ColCjVariant);
        const QModelIndex pEnd   = index(g, ColFbmStatus);
        emit dataChanged(pStart, pEnd);
        if (!group.children.isEmpty()) {
            emit dataChanged(index(0, ColCjVariant, index(g, 0)),
                             index(group.children.size() - 1, ColFbmStatus, index(g, 0)));
        }
    }
}

void TreeAmzFbmOfferModel::markFbmOfferExists(const QString &baseSku, const QString &marketplaceId)
{
    const QString key = baseSku.trimmed().toLower();
    if (key.isEmpty() || marketplaceId.isEmpty())
        return;
    m_extraExistingFbmMarkets[key].insert(marketplaceId);
    for (int g = 0; g < m_groups.size(); ++g) {
        auto &group = m_groups[g];
        bool groupTouched = false;
        for (int c = 0; c < group.children.size(); ++c) {
            if (group.children[c].sku.compare(baseSku, Qt::CaseInsensitive) == 0) {
                group.children[c].existingFbmMarkets.insert(marketplaceId);
                groupTouched = true;
                const QModelIndex ci = index(c, ColFbmStatus, index(g, 0));
                emit dataChanged(ci, ci);
            }
        }
        if (groupTouched) {
            const QModelIndex pi = index(g, ColFbmStatus);
            emit dataChanged(pi, pi);
        }
    }
}

int TreeAmzFbmOfferModel::computeSuggestedBuyQty(const QString &skuLower, int cjStock, bool *isManualOut) const
{
    const auto it = m_manualBuyQtyBySkuLower.constFind(skuLower);
    if (it != m_manualBuyQtyBySkuLower.constEnd()) {
        if (isManualOut) *isManualOut = true;
        return qMax(0, it.value());
    }
    if (isManualOut) *isManualOut = false;
    return (cjStock <= m_triggerMaxStock) ? m_orderQty : 0;
}

void TreeAmzFbmOfferModel::rebuild(bool resetChecksToAllChecked)
{
    // Preserve previous check states if requested (e.g. stock refresh or buy-qty rule edit).
    QHash<QString, bool> previousChecks;
    if (!resetChecksToAllChecked) {
        for (const auto &group : m_groups) {
            for (const auto &child : group.children)
                previousChecks.insert(child.sku.toLower(), child.checked);
        }
    }

    // Pass 1: Separate base FBA rows from existing -FBM rows (and ignore refurbished amzn.* SKUs).
    QList<const Pricing::Row *> baseRows;
    baseRows.reserve(m_allRows.size());
    QHash<QString, QSet<QString>> existingFbmMarketsByBaseLower = m_extraExistingFbmMarkets;
    QHash<QString, RegionalSales> fbmExtraSalesByBaseLower;

    for (const auto &row : m_allRows) {
        const QString sku = row.sku.trimmed();
        if (sku.isEmpty() || AmazonCatalogApi::isRefurbishedSku(sku))
            continue;
        if (isFbmSku(sku)) {
            const QString baseLower = baseSkuFromFbm(sku).toLower();
            for (auto it = row.listings.cbegin(); it != row.listings.cend(); ++it) {
                if (it.value().exists)
                    existingFbmMarketsByBaseLower[baseLower].insert(it.key());
            }
            const auto rsIt = m_regionalSalesBySkuLower.constFind(sku.toLower());
            const RegionalSales rs = (rsIt != m_regionalSalesBySkuLower.constEnd())
                                         ? rsIt.value()
                                         : fallbackSalesForRow(row, m_markets);
            fbmExtraSalesByBaseLower[baseLower].na += rs.na;
            fbmExtraSalesByBaseLower[baseLower].eu += rs.eu;
            fbmExtraSalesByBaseLower[baseLower].jp += rs.jp;
        } else {
            baseRows.append(&row);
        }
    }

    // Pass 2: Accumulate full-family 90d NA / EU / JP sales and latest creation date
    // per (cjParentSpu, color) BEFORE applying size or other variation filters.
    QHash<QString, RegionalSales> colorSalesByGroupKey;
    QHash<QString, QDate> latestCreatedByGroupKey;
    auto groupKeyFor = [](const QString &cjSpu, const QString &color) {
        return cjSpu.toLower() + QLatin1Char('|') + color.trimmed().toLower();
    };

    for (const Pricing::Row *row : baseRows) {
        const QString skuLower = row->sku.toLower();
        const QString parentKey = deriveParentKey(*row, m_parentSkuBySkuLower);
        const QString cjSpu = deriveCjParentSpu(parentKey, row->sku);
        const QString gKey = groupKeyFor(cjSpu, row->color);

        const auto rsIt = m_regionalSalesBySkuLower.constFind(skuLower);
        RegionalSales rs = (rsIt != m_regionalSalesBySkuLower.constEnd())
                               ? rsIt.value()
                               : fallbackSalesForRow(*row, m_markets);
        const auto fbmExtra = fbmExtraSalesByBaseLower.value(skuLower);
        auto &acc = colorSalesByGroupKey[gKey];
        acc.na += rs.na + fbmExtra.na;
        acc.eu += rs.eu + fbmExtra.eu;
        acc.jp += rs.jp + fbmExtra.jp;

        if (row->created.isValid()) {
            const QDate prev = latestCreatedByGroupKey.value(gKey);
            if (!prev.isValid() || row->created > prev)
                latestCreatedByGroupKey.insert(gKey, row->created);
        }
    }

    // Pass 3: Apply the shared PricingFilterProxy filter (+ optional maxFbaStock) to base rows.
    PricingFilterProxy filterHelper;
    filterHelper.setFilter(m_filter);

    QHash<QString, int> groupIndexByKey;
    QList<ColorGroupNode> newGroups;

    for (const Pricing::Row *row : baseRows) {
        if (!filterHelper.accepts(*row, m_markets))
            continue;
        const QString skuLower = row->sku.toLower();
        RegionalInventory regInv = m_regionalInvBySkuLower.value(skuLower);
        const int effectiveAvail = (regInv.totalKnownAvailable() >= 0)
                                       ? regInv.totalKnownAvailable()
                                       : row->available;
        if (m_maxFbaStock >= 0 && effectiveAvail >= 0 && effectiveAvail > m_maxFbaStock)
            continue;

        const QString parentKey = deriveParentKey(*row, m_parentSkuBySkuLower);
        const QString cjSpu = deriveCjParentSpu(parentKey, row->sku);
        const QString colorDisplay = row->color.trimmed().isEmpty() ? tr("(No color)") : row->color.trimmed();
        const QString gKey = groupKeyFor(cjSpu, row->color);

        int gIdx = groupIndexByKey.value(gKey, -1);
        if (gIdx < 0) {
            gIdx = newGroups.size();
            groupIndexByKey.insert(gKey, gIdx);
            ColorGroupNode node;
            node.cjParentSpu       = cjSpu;
            node.parentKey         = parentKey;
            node.color             = colorDisplay;
            node.title             = row->title();
            node.productType       = row->productType;
            node.imagePath         = row->imagePath;
            node.latestCreatedDate = latestCreatedByGroupKey.value(gKey);
            node.colorSales90      = colorSalesByGroupKey.value(gKey);
            newGroups.append(std::move(node));
        }
        auto &group = newGroups[gIdx];
        if (group.imagePath.isEmpty() && !row->imagePath.isEmpty())
            group.imagePath = row->imagePath;
        if (group.title.isEmpty() && !row->title().isEmpty())
            group.title = row->title();
        if (group.productType.isEmpty() && !row->productType.isEmpty())
            group.productType = row->productType;

        VariationItem item;
        item.sku          = row->sku;
        item.fbmSku       = fbmSkuForBase(row->sku);
        item.asin         = row->asin;
        item.title        = row->title();
        item.productType  = row->productType;
        item.brand        = row->brand;
        item.color        = colorDisplay;
        item.sizeFr       = row->sizeFr;
        item.imagePath    = row->imagePath;
        item.createdDate  = row->created;
        item.parentKey    = parentKey;
        item.cjParentSpu  = cjSpu;
        // Fallback: if no regional inventory entry exists yet, attribute row->available to EU (or NA if Americas-only).
        if (regInv.totalKnownAvailable() < 0 && row->available >= 0) {
            bool hasEu = false, hasNa = false;
            for (const auto &m : m_markets) {
                if (!row->listings.value(m.id).exists)
                    continue;
                if (m.continent == QLatin1String("Americas"))
                    hasNa = true;
                else if (m.continent != QLatin1String("Asia"))
                    hasEu = true;
            }
            if (hasNa && !hasEu)
                regInv.naAvail = row->available;
            else
                regInv.euAvail = row->available;
        }
        item.fbaInv       = regInv;
        item.fbaAvailable = effectiveAvail;
        item.listings     = row->listings;
        item.existingFbmMarkets = existingFbmMarketsByBaseLower.value(skuLower);

        const auto rsIt = m_regionalSalesBySkuLower.constFind(skuLower);
        item.sales90 = (rsIt != m_regionalSalesBySkuLower.constEnd())
                           ? rsIt.value()
                           : fallbackSalesForRow(*row, m_markets);

        if (m_mappingStore) {
            const CjSkuMapping mapping = m_mappingStore->mappingFor(item.sku);
            item.cjPid         = mapping.cjPid;
            item.cjVid         = mapping.cjVid;
            item.cjVariantSku  = mapping.cjVariantSku;
            item.cjVariantName = mapping.variantLabel;
        }

        int cjStock = m_cjStockBySkuLower.value(skuLower, -1);
        if (cjStock < 0 && !item.cjVariantSku.isEmpty())
            cjStock = m_cjStockBySkuLower.value(item.cjVariantSku.toLower(), -1);
        if (cjStock < 0 && !item.cjVid.isEmpty())
            cjStock = m_cjStockBySkuLower.value(item.cjVid.toLower(), -1);
        item.cjStock = qMax(0, cjStock);
        item.suggestedBuyQty = computeSuggestedBuyQty(skuLower, item.cjStock, &item.manualBuyQty);
        item.checked = resetChecksToAllChecked ? true : previousChecks.value(skuLower, true);

        group.children.append(std::move(item));
    }

    // Sort children within each color group by FR size ascending (numeric then letter), tie-broken by SKU.
    for (auto &group : newGroups) {
        std::sort(group.children.begin(), group.children.end(),
                  [](const VariationItem &a, const VariationItem &b) {
                      bool letterA = false, letterB = false;
                      const double ordA = Pricing::sizeOrder(a.sizeFr.section(QLatin1Char('/'), 0, 0), &letterA);
                      const double ordB = Pricing::sizeOrder(b.sizeFr.section(QLatin1Char('/'), 0, 0), &letterB);
                      const bool finA = std::isfinite(ordA), finB = std::isfinite(ordB);
                      if (finA != finB)
                          return finA;
                      if (finA) {
                          const double keyA = ordA + (letterA ? 10000.0 : 0.0);
                          const double keyB = ordB + (letterB ? 10000.0 : 0.0);
                          if (keyA != keyB)
                              return keyA < keyB;
                      }
                      return a.sku.compare(b.sku, Qt::CaseInsensitive) < 0;
                  });
    }

    // Pass 4: Sort groups according to active sort mode (Smart vs RecentFirst).
    sortGroups(newGroups);

    beginResetModel();
    m_groups = std::move(newGroups);
    endResetModel();
    emit selectionSummaryChanged();
}

void TreeAmzFbmOfferModel::sortGroups(QList<ColorGroupNode> &groups) const
{
    QHash<QString, int> bestColorByCjParent;
    QHash<QString, int> sumFamilyByCjParent;
    QHash<QString, QDate> latestDateByCjParent;
    for (const auto &g : groups) {
        const QString spuKey = g.cjParentSpu.toLower();
        const int total = g.colorSales90.total();
        bestColorByCjParent[spuKey] = qMax(bestColorByCjParent.value(spuKey, 0), total);
        sumFamilyByCjParent[spuKey] = sumFamilyByCjParent.value(spuKey, 0) + total;
        if (g.latestCreatedDate.isValid()) {
            const QDate prev = latestDateByCjParent.value(spuKey);
            if (!prev.isValid() || g.latestCreatedDate > prev)
                latestDateByCjParent.insert(spuKey, g.latestCreatedDate);
        }
    }

    std::sort(groups.begin(), groups.end(),
              [&](const ColorGroupNode &a, const ColorGroupNode &b) {
                  const QString keyA = a.cjParentSpu.toLower();
                  const QString keyB = b.cjParentSpu.toLower();
                  if (keyA != keyB) {
                      if (m_sortMode == SortMode::RecentFirst) {
                          const QDate dateA = latestDateByCjParent.value(keyA);
                          const QDate dateB = latestDateByCjParent.value(keyB);
                          if (dateA.isValid() != dateB.isValid())
                              return dateA.isValid();
                          if (dateA.isValid() && dateA != dateB)
                              return dateA > dateB;
                      }
                      const int bestA = bestColorByCjParent.value(keyA, 0);
                      const int bestB = bestColorByCjParent.value(keyB, 0);
                      if (bestA != bestB)
                          return bestA > bestB;
                      const int sumA = sumFamilyByCjParent.value(keyA, 0);
                      const int sumB = sumFamilyByCjParent.value(keyB, 0);
                      if (sumA != sumB)
                          return sumA > sumB;
                      return keyA < keyB;
                  }
                  // Same CJ parent: keep sibling colors contiguous.
                  if (m_sortMode == SortMode::RecentFirst) {
                      if (a.latestCreatedDate.isValid() != b.latestCreatedDate.isValid())
                          return a.latestCreatedDate.isValid();
                      if (a.latestCreatedDate.isValid() && a.latestCreatedDate != b.latestCreatedDate)
                          return a.latestCreatedDate > b.latestCreatedDate;
                  }
                  const int totA = a.colorSales90.total();
                  const int totB = b.colorSales90.total();
                  if (totA != totB)
                      return totA > totB;
                  return a.color.compare(b.color, Qt::CaseInsensitive) < 0;
              });
}

void TreeAmzFbmOfferModel::checkAll()
{
    for (int g = 0; g < m_groups.size(); ++g) {
        for (auto &c : m_groups[g].children)
            c.checked = true;
        if (!m_groups[g].children.isEmpty()) {
            const QModelIndex pIdx = index(g, ColImageSku);
            emit dataChanged(pIdx, pIdx, {Qt::CheckStateRole});
            emit dataChanged(index(0, ColImageSku, pIdx),
                             index(m_groups[g].children.size() - 1, ColImageSku, pIdx),
                             {Qt::CheckStateRole});
        }
    }
    emit selectionSummaryChanged();
}

void TreeAmzFbmOfferModel::uncheckAll()
{
    for (int g = 0; g < m_groups.size(); ++g) {
        for (auto &c : m_groups[g].children)
            c.checked = false;
        if (!m_groups[g].children.isEmpty()) {
            const QModelIndex pIdx = index(g, ColImageSku);
            emit dataChanged(pIdx, pIdx, {Qt::CheckStateRole});
            emit dataChanged(index(0, ColImageSku, pIdx),
                             index(m_groups[g].children.size() - 1, ColImageSku, pIdx),
                             {Qt::CheckStateRole});
        }
    }
    emit selectionSummaryChanged();
}

int TreeAmzFbmOfferModel::countMatchingSpecialCheck(const SpecialCheckCriteria &criteria) const
{
    int count = 0;
    for (const auto &g : m_groups) {
        const bool colorHasSales = g.colorSales90.total() > 0;
        for (const auto &c : g.children) {
            const bool match = (!criteria.colorWithSalesOnly || colorHasSales)
                               && (!criteria.noFbaNaOnly || c.fbaInv.naAvail <= 0)
                               && (!criteria.noInbNaOnly || c.fbaInv.naInbound <= 0)
                               && (!criteria.noFbaEuOnly || c.fbaInv.euAvail <= 0)
                               && (!criteria.noInbEuOnly || c.fbaInv.euInbound <= 0);
            if (match)
                ++count;
        }
    }
    return count;
}

void TreeAmzFbmOfferModel::applySpecialCheck(const SpecialCheckCriteria &criteria)
{
    for (int g = 0; g < m_groups.size(); ++g) {
        const bool colorHasSales = m_groups[g].colorSales90.total() > 0;
        for (auto &c : m_groups[g].children) {
            c.checked = (!criteria.colorWithSalesOnly || colorHasSales)
                        && (!criteria.noFbaNaOnly || c.fbaInv.naAvail <= 0)
                        && (!criteria.noInbNaOnly || c.fbaInv.naInbound <= 0)
                        && (!criteria.noFbaEuOnly || c.fbaInv.euAvail <= 0)
                        && (!criteria.noInbEuOnly || c.fbaInv.euInbound <= 0);
        }
        if (!m_groups[g].children.isEmpty()) {
            const QModelIndex pIdx = index(g, ColImageSku);
            emit dataChanged(pIdx, index(g, ColBuyQty));
            emit dataChanged(index(0, ColImageSku, pIdx),
                             index(m_groups[g].children.size() - 1, ColImageSku, pIdx),
                             {Qt::CheckStateRole});
        }
    }
    emit selectionSummaryChanged();
}

int TreeAmzFbmOfferModel::checkedVariationCount() const
{
    int count = 0;
    for (const auto &g : m_groups) {
        for (const auto &c : g.children) {
            if (c.checked)
                ++count;
        }
    }
    return count;
}

int TreeAmzFbmOfferModel::totalVariationCount() const
{
    int count = 0;
    for (const auto &g : m_groups)
        count += g.children.size();
    return count;
}

QList<TreeAmzFbmOfferModel::VariationItem> TreeAmzFbmOfferModel::checkedVariations() const
{
    QList<VariationItem> out;
    for (const auto &g : m_groups) {
        for (const auto &c : g.children) {
            if (c.checked)
                out.append(c);
        }
    }
    return out;
}

const TreeAmzFbmOfferModel::ColorGroupNode *TreeAmzFbmOfferModel::groupForIndex(const QModelIndex &idx) const
{
    if (!idx.isValid())
        return nullptr;
    if (idx.internalId() == kRootTag) {
        if (idx.row() >= 0 && idx.row() < m_groups.size())
            return &m_groups[idx.row()];
        return nullptr;
    }
    const int g = int(idx.internalId());
    if (g >= 0 && g < m_groups.size())
        return &m_groups[g];
    return nullptr;
}

QList<TreeAmzFbmOfferModel::FbmOfferAction>
TreeAmzFbmOfferModel::plannedFbmActions(const QList<Pricing::Market> &targetMarkets,
                                        QStringList *warningsOut) const
{
    QList<FbmOfferAction> actions;
    const auto selected = checkedVariations();

    for (const VariationItem &item : selected) {
        for (const Pricing::Market &m : targetMarkets) {
            if (!m.enabled)
                continue;

            const bool fbmExists = item.existingFbmMarkets.contains(m.id);
            const Pricing::Listing baseListing = item.listings.value(m.id);
            const QString pt = !baseListing.productType.trimmed().isEmpty()
                                   ? baseListing.productType.trimmed()
                                   : item.productType.trimmed();

            if (fbmExists) {
                if (pt.isEmpty()) {
                    if (warningsOut) {
                        warningsOut->append(
                            tr("%1 (%2): skipped FBM quantity PATCH — unknown productType.")
                                .arg(item.fbmSku, m.country));
                    }
                    continue;
                }
                FbmOfferAction a;
                a.kind           = FbmOfferAction::UpdateQtyPatch;
                a.baseSku        = item.sku;
                a.fbmSku         = item.fbmSku;
                a.asin           = item.asin;
                a.productType    = pt;
                a.marketplaceId  = m.id;
                a.country        = m.country;
                a.currency       = m.currency;
                a.fbaLocalPrice  = baseListing.price;
                a.targetQuantity = qMax(0, item.cjStock);
                actions.append(a);
                continue;
            }

            // New offer PUT: only when CJ stock > 0 and base listing exists with valid price + ASIN.
            if (item.cjStock <= 0)
                continue;
            if (item.asin.trimmed().isEmpty()) {
                if (warningsOut) {
                    warningsOut->append(
                        tr("%1 (%2): skipped new FBM offer — missing ASIN.").arg(item.fbmSku, m.country));
                }
                continue;
            }
            if (!baseListing.exists || !Pricing::validPrice(baseListing.price)) {
                if (warningsOut) {
                    warningsOut->append(
                        tr("%1 (%2): skipped new FBM offer — base FBA SKU has no price on %2.")
                            .arg(item.fbmSku, m.country));
                }
                continue;
            }
            if (pt.isEmpty()) {
                if (warningsOut) {
                    warningsOut->append(
                        tr("%1 (%2): skipped new FBM offer — missing productType.")
                            .arg(item.fbmSku, m.country));
                }
                continue;
            }

            const double fbmPrice = computeFbmPrice(baseListing.price, pt, m.currency, m.rate,
                                                    m_priceDeltaEurByType);
            if (fbmPrice <= 0.0) {
                if (warningsOut) {
                    warningsOut->append(
                        tr("%1 (%2): skipped new FBM offer — missing ECB EUR→%3 exchange rate.")
                            .arg(item.fbmSku, m.country, m.currency));
                }
                continue;
            }

            FbmOfferAction a;
            a.kind           = FbmOfferAction::CreateOfferPut;
            a.baseSku        = item.sku;
            a.fbmSku         = item.fbmSku;
            a.asin           = item.asin;
            a.productType    = pt;
            a.marketplaceId  = m.id;
            a.country        = m.country;
            a.currency       = m.currency;
            a.fbaLocalPrice  = baseListing.price;
            a.fbmLocalPrice  = fbmPrice;
            a.targetQuantity = item.cjStock;
            actions.append(a);
        }
    }

    return actions;
}

TreeAmzFbmOfferModel::CjStockAggregation
TreeAmzFbmOfferModel::aggregateCjPrivateStock(const QList<CjDropshippingApi::PrivateStock> &rawRows,
                                              const CjSkuMappingStore *mappingStore)
{
    CjStockAggregation out;
    QSet<QString> seenUids;
    QHash<QString, int> variantIdxByCanon;

    for (const auto &ps : rawRows) {
        const QString uid = ps.uid.trimmed();
        if (!uid.isEmpty()) {
            if (seenUids.contains(uid))
                continue;
            seenUids.insert(uid);
        }
        if (ps.available <= 0)
            continue;
        const QString vid = ps.vid.trimmed();
        const QString sku = ps.sku.trimmed();
        if (vid.isEmpty() && sku.isEmpty())
            continue;

        const QString canon = !vid.isEmpty()
                                  ? (QStringLiteral("vid:") + vid.toLower())
                                  : (QStringLiteral("sku:") + sku.toLower());
        int idx = variantIdxByCanon.value(canon, -1);
        if (idx < 0) {
            idx = out.variants.size();
            variantIdxByCanon.insert(canon, idx);
            CjDropshippingApi::PrivateStock agg = ps;
            agg.uid            = uid;
            agg.privateOrderId = ps.privateOrderId.trimmed();
            agg.vid            = vid;
            agg.pid            = ps.pid.trimmed();
            agg.sku            = sku;
            agg.storageId      = ps.storageId.trimmed();
            agg.productName    = ps.productName.trimmed();
            agg.variantKey     = ps.variantKey.trimmed();
            agg.imageUrl       = ps.imageUrl.trimmed();
            out.variants.append(std::move(agg));
        } else {
            auto &agg = out.variants[idx];
            agg.available    += ps.available;
            agg.lockQuantity += qMax(0, ps.lockQuantity);
            if (agg.sku.isEmpty() && !sku.isEmpty())                 agg.sku = sku;
            if (agg.pid.isEmpty() && !ps.pid.trimmed().isEmpty())    agg.pid = ps.pid.trimmed();
            if (agg.storageId.isEmpty() && !ps.storageId.isEmpty())  agg.storageId = ps.storageId.trimmed();
            if (agg.productName.isEmpty() && !ps.productName.isEmpty()) agg.productName = ps.productName.trimmed();
            if (agg.variantKey.isEmpty() && !ps.variantKey.isEmpty())   agg.variantKey = ps.variantKey.trimmed();
            if (agg.imageUrl.isEmpty() && !ps.imageUrl.isEmpty())    agg.imageUrl = ps.imageUrl.trimmed();
        }
    }

    // Index stock by unique lowercased keys per aggregated variant so an Amazon SKU identical
    // to the CJ variant SKU (e.g. CJNS254580323WD) is credited ONCE, never double-counted.
    for (const auto &v : out.variants) {
        QSet<QString> uniqueKeys;
        if (!v.vid.isEmpty())
            uniqueKeys.insert(v.vid.toLower());
        if (!v.sku.isEmpty())
            uniqueKeys.insert(v.sku.toLower());
        if (mappingStore) {
            const QStringList amzSkus = mappingStore->amazonSkusForCj(v.vid, v.sku);
            for (const QString &amzSku : amzSkus) {
                const QString k = amzSku.trimmed().toLower();
                if (!k.isEmpty())
                    uniqueKeys.insert(k);
            }
        }
        for (const QString &k : uniqueKeys)
            out.stockByKeyLower[k] = out.stockByKeyLower.value(k, 0) + v.available;
    }

    return out;
}

QList<TreeAmzFbmOfferModel::FbmSyncRow>
TreeAmzFbmOfferModel::buildFbmSyncPlan(const QList<Pricing::Market> &targetMarkets,
                                       const QList<CjDropshippingApi::PrivateStock> &cjStockVariants,
                                       QStringList *warningsOut) const
{
    // 1. Index ALL catalog rows (ignoring current buying-tree filter and check states).
    QHash<QString, const Pricing::Row *> baseRowByLower;
    QHash<QString, const Pricing::Row *> fbmRowByBaseLower;
    QHash<QString, QSet<QString>> existingFbmMarketsByBaseLower = m_extraExistingFbmMarkets;

    for (const auto &row : m_allRows) {
        const QString sku = row.sku.trimmed();
        if (sku.isEmpty() || AmazonCatalogApi::isRefurbishedSku(sku))
            continue;
        if (isFbmSku(sku)) {
            const QString baseLower = baseSkuFromFbm(sku).toLower();
            if (!fbmRowByBaseLower.contains(baseLower))
                fbmRowByBaseLower.insert(baseLower, &row);
            for (auto it = row.listings.cbegin(); it != row.listings.cend(); ++it) {
                if (it.value().exists)
                    existingFbmMarketsByBaseLower[baseLower].insert(it.key());
            }
        } else {
            const QString baseLower = sku.toLower();
            if (!baseRowByLower.contains(baseLower))
                baseRowByLower.insert(baseLower, &row);
        }
    }

    QSet<QString> visibleSkusLower;
    for (const auto &g : m_groups) {
        for (const auto &ch : g.children)
            visibleSkusLower.insert(ch.sku.trimmed().toLower());
    }

    auto planActionsForCatalogRow = [&](const Pricing::Row *baseRow,
                                        const Pricing::Row *fbmRow,
                                        const QString &baseSkuFallback,
                                        int cjQty,
                                        FbmSyncRow &syncRow) {
        const Pricing::Row *metaRow = baseRow ? baseRow : fbmRow;
        const QString baseSku = baseRow ? baseRow->sku.trimmed() : baseSkuFallback;
        const QString baseLower = baseSku.toLower();
        const QString fbmSku = fbmSkuForBase(baseSku);

        syncRow.baseSku         = baseSku;
        syncRow.fbmSku          = fbmSku;
        syncRow.inCurrentFilter = visibleSkusLower.contains(baseLower);
        if (metaRow) {
            syncRow.asin        = !metaRow->asin.trimmed().isEmpty() ? metaRow->asin.trimmed()
                                                                     : (fbmRow ? fbmRow->asin.trimmed() : QString());
            syncRow.title       = !metaRow->title().isEmpty() ? metaRow->title()
                                                              : (fbmRow ? fbmRow->title() : QString());
            syncRow.productType = !metaRow->productType.trimmed().isEmpty() ? metaRow->productType.trimmed()
                                                                            : (fbmRow ? fbmRow->productType.trimmed() : QString());
            syncRow.color       = metaRow->color.trimmed();
            syncRow.sizeFr      = metaRow->sizeFr.trimmed();
            syncRow.imagePath   = !metaRow->imagePath.isEmpty() ? metaRow->imagePath
                                                                : (fbmRow ? fbmRow->imagePath : QString());
        }

        const QSet<QString> existingFbmMarkets = existingFbmMarketsByBaseLower.value(baseLower);

        for (const Pricing::Market &m : targetMarkets) {
            if (!m.enabled)
                continue;

            const bool fbmExists = existingFbmMarkets.contains(m.id);
            const Pricing::Listing baseListing = baseRow ? baseRow->listings.value(m.id) : Pricing::Listing{};
            const Pricing::Listing fbmListing  = fbmRow ? fbmRow->listings.value(m.id) : Pricing::Listing{};
            QString pt = baseListing.productType.trimmed();
            if (pt.isEmpty() && !syncRow.productType.isEmpty())
                pt = syncRow.productType;
            if (pt.isEmpty())
                pt = fbmListing.productType.trimmed();

            if (fbmExists) {
                if (pt.isEmpty()) {
                    const QString w = tr("%1 (%2): skipped FBM quantity PATCH — unknown productType.")
                                          .arg(fbmSku, m.country);
                    syncRow.warnings.append(w);
                    if (warningsOut) warningsOut->append(w);
                    continue;
                }
                FbmOfferAction a;
                a.kind           = FbmOfferAction::UpdateQtyPatch;
                a.baseSku        = baseSku;
                a.fbmSku         = fbmSku;
                a.asin           = syncRow.asin;
                a.productType    = pt;
                a.marketplaceId  = m.id;
                a.country        = m.country;
                a.currency       = m.currency;
                a.fbaLocalPrice  = baseListing.price;
                a.targetQuantity = qMax(0, cjQty);
                syncRow.actions.append(a);
                continue;
            }

            if (cjQty <= 0)
                continue;
            if (syncRow.asin.isEmpty()) {
                const QString w = tr("%1 (%2): skipped new FBM offer — missing ASIN.").arg(fbmSku, m.country);
                syncRow.warnings.append(w);
                if (warningsOut) warningsOut->append(w);
                continue;
            }
            if (!baseListing.exists || !Pricing::validPrice(baseListing.price)) {
                const QString w = tr("%1 (%2): skipped new FBM offer — base FBA SKU has no price on %2.")
                                      .arg(fbmSku, m.country);
                syncRow.warnings.append(w);
                if (warningsOut) warningsOut->append(w);
                continue;
            }
            if (pt.isEmpty()) {
                const QString w = tr("%1 (%2): skipped new FBM offer — missing productType.").arg(fbmSku, m.country);
                syncRow.warnings.append(w);
                if (warningsOut) warningsOut->append(w);
                continue;
            }

            const double fbmPrice = computeFbmPrice(baseListing.price, pt, m.currency, m.rate,
                                                    m_priceDeltaEurByType);
            if (fbmPrice <= 0.0) {
                const QString w = tr("%1 (%2): skipped new FBM offer — missing ECB EUR→%3 exchange rate.")
                                      .arg(fbmSku, m.country, m.currency);
                syncRow.warnings.append(w);
                if (warningsOut) warningsOut->append(w);
                continue;
            }

            FbmOfferAction a;
            a.kind           = FbmOfferAction::CreateOfferPut;
            a.baseSku        = baseSku;
            a.fbmSku         = fbmSku;
            a.asin           = syncRow.asin;
            a.productType    = pt;
            a.marketplaceId  = m.id;
            a.country        = m.country;
            a.currency       = m.currency;
            a.fbaLocalPrice  = baseListing.price;
            a.fbmLocalPrice  = fbmPrice;
            a.targetQuantity = cjQty;
            syncRow.actions.append(a);
        }

        const int puts = syncRow.putCount();
        const int patches = syncRow.patchCount();
        if (puts > 0 && patches > 0)
            syncRow.status = FbmSyncRow::Status::CreateAndUpdateQty;
        else if (puts > 0)
            syncRow.status = FbmSyncRow::Status::CreateOnly;
        else if (patches > 0)
            syncRow.status = FbmSyncRow::Status::UpdateQtyOnly;
        else
            syncRow.status = FbmSyncRow::Status::SkippedNoEligible;
    };

    QList<FbmSyncRow> plan;
    QSet<QString> coveredBaseSkusLower;

    // 2. Pass A: Every CJ private-inventory variant with available > 0.
    if (!cjStockVariants.isEmpty()) {
        // Re-aggregate defensively in case caller passed raw unaggregated rows.
        const auto agg = aggregateCjPrivateStock(cjStockVariants, m_mappingStore);

        for (const auto &ps : agg.variants) {
            if (ps.available <= 0)
                continue;

            QStringList matchedBaseSkus;
            QSet<QString> seenBaseLower;
            auto addMatch = [&](const QString &sku) {
                const QString trimmed = sku.trimmed();
                const QString low = trimmed.toLower();
                if (!low.isEmpty() && !seenBaseLower.contains(low)) {
                    seenBaseLower.insert(low);
                    matchedBaseSkus.append(trimmed);
                }
            };

            if (m_mappingStore) {
                for (const QString &amzSku : m_mappingStore->amazonSkusForCj(ps.vid, ps.sku))
                    addMatch(amzSku);
            }
            if (!ps.sku.isEmpty() && baseRowByLower.contains(ps.sku.toLower()))
                addMatch(baseRowByLower.value(ps.sku.toLower())->sku);

            if (matchedBaseSkus.isEmpty()) {
                FbmSyncRow row;
                row.cjSku         = !ps.sku.isEmpty() ? ps.sku : ps.vid;
                row.cjVid         = ps.vid;
                row.cjPid         = ps.pid;
                row.cjProductName = ps.productName;
                row.cjVariantKey  = ps.variantKey;
                row.imageUrl      = ps.imageUrl;
                row.cjQuantity    = ps.available;
                row.status        = FbmSyncRow::Status::UnmappedNotInCatalog;
                const QString w   = tr("%1: CJ SKU in stock (qty=%2) is not mapped to any Amazon SKU in catalog.")
                                        .arg(row.cjSku)
                                        .arg(ps.available);
                row.warnings.append(w);
                if (warningsOut) warningsOut->append(w);
                plan.append(std::move(row));
                continue;
            }

            for (const QString &amzSku : matchedBaseSkus) {
                const QString baseLower = amzSku.toLower();
                if (coveredBaseSkusLower.contains(baseLower))
                    continue;
                const Pricing::Row *baseRow = baseRowByLower.value(baseLower, nullptr);
                const Pricing::Row *fbmRow  = fbmRowByBaseLower.value(baseLower, nullptr);

                FbmSyncRow row;
                row.cjSku         = !ps.sku.isEmpty() ? ps.sku : ps.vid;
                row.cjVid         = ps.vid;
                row.cjPid         = ps.pid;
                row.cjProductName = ps.productName;
                row.cjVariantKey  = ps.variantKey;
                row.imageUrl      = ps.imageUrl;
                // Use combined stock if multiple CJ variants mapped to the same Amazon SKU.
                const int effectiveQty = qMax(ps.available, agg.stockByKeyLower.value(baseLower, ps.available));
                row.cjQuantity    = effectiveQty;

                if (!baseRow && !fbmRow) {
                    row.baseSku = amzSku;
                    row.fbmSku  = fbmSkuForBase(amzSku);
                    row.status  = FbmSyncRow::Status::UnmappedNotInCatalog;
                    const QString w = tr("%1 (mapped to %2): not found in cached Amazon catalog — click Retrieve data.")
                                          .arg(row.cjSku, amzSku);
                    row.warnings.append(w);
                    if (warningsOut) warningsOut->append(w);
                } else {
                    planActionsForCatalogRow(baseRow, fbmRow, amzSku, effectiveQty, row);
                }
                coveredBaseSkusLower.insert(baseLower);
                plan.append(std::move(row));
            }
        }
    } else {
        // Cached fallback when live CJ variant list wasn't fetched.
        QStringList baseKeys = baseRowByLower.keys();
        baseKeys.sort();
        for (const QString &baseLower : baseKeys) {
            const Pricing::Row *baseRow = baseRowByLower.value(baseLower);
            CjSkuMapping mapping;
            if (m_mappingStore)
                mapping = m_mappingStore->mappingFor(baseRow->sku);

            int cjQty = m_cjStockBySkuLower.value(baseLower, -1);
            if (cjQty < 0 && !mapping.cjVariantSku.isEmpty())
                cjQty = m_cjStockBySkuLower.value(mapping.cjVariantSku.toLower(), -1);
            if (cjQty < 0 && !mapping.cjVid.isEmpty())
                cjQty = m_cjStockBySkuLower.value(mapping.cjVid.toLower(), -1);
            if (cjQty <= 0)
                continue;

            FbmSyncRow row;
            row.cjSku         = !mapping.cjVariantSku.isEmpty() ? mapping.cjVariantSku : baseRow->sku;
            row.cjVid         = mapping.cjVid;
            row.cjPid         = mapping.cjPid;
            row.cjVariantKey  = mapping.variantLabel;
            row.cjQuantity    = cjQty;
            planActionsForCatalogRow(baseRow, fbmRowByBaseLower.value(baseLower, nullptr),
                                     baseRow->sku, cjQty, row);
            coveredBaseSkusLower.insert(baseLower);
            plan.append(std::move(row));
        }
    }

    // 3. Pass B: Existing <sku>-FBM offers whose CJ stock is now 0 (PATCH qty -> 0).
    QStringList fbmBaseKeys = existingFbmMarketsByBaseLower.keys();
    fbmBaseKeys.sort();
    for (const QString &baseLower : fbmBaseKeys) {
        if (coveredBaseSkusLower.contains(baseLower))
            continue;
        const QSet<QString> existingMps = existingFbmMarketsByBaseLower.value(baseLower);
        bool anyEnabledTarget = false;
        for (const Pricing::Market &m : targetMarkets) {
            if (m.enabled && existingMps.contains(m.id)) {
                anyEnabledTarget = true;
                break;
            }
        }
        if (!anyEnabledTarget)
            continue;

        const Pricing::Row *baseRow = baseRowByLower.value(baseLower, nullptr);
        const Pricing::Row *fbmRow  = fbmRowByBaseLower.value(baseLower, nullptr);
        const QString baseSku = baseRow ? baseRow->sku.trimmed()
                                        : (fbmRow ? baseSkuFromFbm(fbmRow->sku) : baseLower.toUpper());
        CjSkuMapping mapping;
        if (m_mappingStore)
            mapping = m_mappingStore->mappingFor(baseSku);

        FbmSyncRow row;
        row.cjSku        = mapping.cjVariantSku;
        row.cjVid        = mapping.cjVid;
        row.cjPid        = mapping.cjPid;
        row.cjVariantKey = mapping.variantLabel;
        row.cjQuantity   = 0;
        planActionsForCatalogRow(baseRow, fbmRow, baseSku, 0, row);
        if (!row.actions.isEmpty() || !row.warnings.isEmpty()) {
            coveredBaseSkusLower.insert(baseLower);
            plan.append(std::move(row));
        }
    }

    // 4. Deterministic display order:
    //    (0) Actionable in-stock CJ SKUs (Create / Create+Update / Update qty > 0)
    //    (1) Existing FBM offers being zeroed (qty == 0)
    //    (2) Skipped (no eligible market)
    //    (3) Unmapped / not in catalog
    auto rankOf = [](const FbmSyncRow &r) {
        if (r.hasActions() && r.cjQuantity > 0) return 0;
        if (r.hasActions() && r.cjQuantity <= 0) return 1;
        if (r.status == FbmSyncRow::Status::SkippedNoEligible) return 2;
        return 3;
    };
    std::stable_sort(plan.begin(), plan.end(), [&](const FbmSyncRow &a, const FbmSyncRow &b) {
        const int ra = rankOf(a), rb = rankOf(b);
        if (ra != rb)
            return ra < rb;
        const QString ka = !a.cjSku.isEmpty() ? a.cjSku : a.baseSku;
        const QString kb = !b.cjSku.isEmpty() ? b.cjSku : b.baseSku;
        return ka.compare(kb, Qt::CaseInsensitive) < 0;
    });

    return plan;
}

QList<TreeAmzFbmOfferModel::ListingRefreshBatch>
TreeAmzFbmOfferModel::collectListingRefreshPlan(
    const QList<Pricing::Market> &targetMarkets,
    const QList<CjDropshippingApi::PrivateStock> &cjStockVariants,
    qint64 nowEpochSecs,
    qint64 ttlSeconds) const
{
    auto accountKeyForMarket = [](const Pricing::Market &m) -> QString {
        if (m.id == QLatin1String("A1VC38T7YXB528"))
            return QStringLiteral("JP");
        if (m.id == QLatin1String("A2VIGQ35RCS4UG"))
            return QStringLiteral("AE");
        if (m.id == QLatin1String("A17E79C6D8DWNP"))
            return QStringLiteral("SA");
        if (m.continent == QLatin1String("Americas"))
            return QStringLiteral("NA");
        return QStringLiteral("EU");
    };

    QHash<QString, QList<Pricing::Market>> marketsByAccount;
    QStringList accountOrder;
    for (const Pricing::Market &m : targetMarkets) {
        if (!m.enabled)
            continue;
        const QString acct = accountKeyForMarket(m);
        if (!marketsByAccount.contains(acct))
            accountOrder.append(acct);
        marketsByAccount[acct].append(m);
    }
    if (accountOrder.isEmpty())
        return {};

    // Index existing catalog rows (both base and -FBM).
    QHash<QString, const Pricing::Row *> baseRowByLower;
    QHash<QString, const Pricing::Row *> fbmRowByLower;
    for (const auto &row : m_allRows) {
        const QString sku = row.sku.trimmed();
        if (sku.isEmpty() || AmazonCatalogApi::isRefurbishedSku(sku))
            continue;
        if (isFbmSku(sku)) {
            if (!fbmRowByLower.contains(sku.toLower()))
                fbmRowByLower.insert(sku.toLower(), &row);
        } else {
            if (!baseRowByLower.contains(sku.toLower()))
                baseRowByLower.insert(sku.toLower(), &row);
        }
    }

    // Collect all unique Amazon base SKUs corresponding to stocked CJ variants (qty > 0).
    QStringList targetBaseSkus;
    QSet<QString> seenBaseLower;
    auto addBaseSku = [&](const QString &sku) {
        const QString trimmed = sku.trimmed();
        const QString low = trimmed.toLower();
        if (!low.isEmpty() && !isFbmSku(trimmed) && !seenBaseLower.contains(low)) {
            seenBaseLower.insert(low);
            targetBaseSkus.append(trimmed);
        }
    };

    if (!cjStockVariants.isEmpty()) {
        const auto agg = aggregateCjPrivateStock(cjStockVariants, m_mappingStore);
        for (const auto &ps : agg.variants) {
            if (ps.available <= 0)
                continue;
            bool anyMatch = false;
            if (m_mappingStore) {
                for (const QString &amzSku : m_mappingStore->amazonSkusForCj(ps.vid, ps.sku)) {
                    addBaseSku(amzSku);
                    anyMatch = true;
                }
            }
            if (!ps.sku.isEmpty() && baseRowByLower.contains(ps.sku.toLower())) {
                addBaseSku(baseRowByLower.value(ps.sku.toLower())->sku);
                anyMatch = true;
            }
            if (!anyMatch && !ps.sku.isEmpty())
                addBaseSku(ps.sku);
        }
    } else {
        QStringList baseKeys = baseRowByLower.keys();
        baseKeys.sort();
        for (const QString &baseLower : baseKeys) {
            const Pricing::Row *row = baseRowByLower.value(baseLower);
            CjSkuMapping mapping;
            if (m_mappingStore)
                mapping = m_mappingStore->mappingFor(row->sku);
            int cjQty = m_cjStockBySkuLower.value(baseLower, -1);
            if (cjQty < 0 && !mapping.cjVariantSku.isEmpty())
                cjQty = m_cjStockBySkuLower.value(mapping.cjVariantSku.toLower(), -1);
            if (cjQty < 0 && !mapping.cjVid.isEmpty())
                cjQty = m_cjStockBySkuLower.value(mapping.cjVid.toLower(), -1);
            if (cjQty > 0)
                addBaseSku(row->sku);
        }
    }

    // Also collect zero-stock mapped / known -FBM base SKUs so Pass B can
    // discover any existing <sku>-FBM listing on other continents whose CJ stock
    // just dropped to 0 and PATCH it down to 0.
    QStringList zeroStockFbmBaseSkus;
    QSet<QString> seenZeroFbmLower;
    auto addZeroFbmBase = [&](const QString &sku) {
        const QString trimmed = sku.trimmed();
        const QString low = trimmed.toLower();
        if (low.isEmpty() || isFbmSku(trimmed)
            || seenBaseLower.contains(low) || seenZeroFbmLower.contains(low)) {
            return;
        }
        seenZeroFbmLower.insert(low);
        zeroStockFbmBaseSkus.append(trimmed);
    };
    if (m_mappingStore) {
        const auto &allMappings = m_mappingStore->all();
        for (auto it = allMappings.cbegin(); it != allMappings.cend(); ++it)
            addZeroFbmBase(it.value().amazonSku);
    }
    for (auto it = fbmRowByLower.cbegin(); it != fbmRowByLower.cend(); ++it)
        addZeroFbmBase(baseSkuFromFbm(it.value()->sku));
    for (auto it = m_extraExistingFbmMarkets.cbegin(); it != m_extraExistingFbmMarkets.cend(); ++it)
        addZeroFbmBase(it.key());
    zeroStockFbmBaseSkus.sort(Qt::CaseInsensitive);

    if (targetBaseSkus.isEmpty() && zeroStockFbmBaseSkus.isEmpty())
        return {};

    auto isFresh = [&](const Pricing::Listing &l) {
        return l.fetched > 0 && (nowEpochSecs - l.fetched) <= ttlSeconds;
    };

    QList<ListingRefreshBatch> batches;
    for (const QString &acct : accountOrder) {
        const auto &regMarkets = marketsByAccount.value(acct);
        QStringList skusToFetch;
        QSet<QString> seenSkuLower;
        auto addFetchSku = [&](const QString &sku) {
            const QString low = sku.toLower();
            if (!low.isEmpty() && !seenSkuLower.contains(low)) {
                seenSkuLower.insert(low);
                skusToFetch.append(sku);
            }
        };

        for (const QString &baseSku : targetBaseSkus) {
            const QString baseLower = baseSku.toLower();
            const Pricing::Row *baseRow = baseRowByLower.value(baseLower, nullptr);

            bool needBase = (!baseRow);
            if (!needBase) {
                for (const Pricing::Market &m : regMarkets) {
                    const auto l = baseRow->listings.value(m.id);
                    const bool hasValidPrice = l.exists && Pricing::validPrice(l.price);
                    if (!hasValidPrice && !isFresh(l)) {
                        needBase = true;
                        break;
                    }
                }
            }
            if (needBase)
                addFetchSku(baseSku);

            const QString fbmSku = fbmSkuForBase(baseSku);
            const Pricing::Row *fbmRow = fbmRowByLower.value(fbmSku.toLower(), nullptr);
            const QSet<QString> extraFbmMps = m_extraExistingFbmMarkets.value(baseLower);
            bool needFbm = (!fbmRow);
            if (!needFbm) {
                for (const Pricing::Market &m : regMarkets) {
                    if (extraFbmMps.contains(m.id))
                        continue;
                    const auto l = fbmRow->listings.value(m.id);
                    if (!isFresh(l)) {
                        needFbm = true;
                        break;
                    }
                }
            }
            if (needFbm)
                addFetchSku(fbmSku);
        }

        // For zero-stock mapped SKUs, only check the <sku>-FBM listing (never base FBA SKU)
        // when it is not freshly cached, so existing offers on other continents get zeroed to 0.
        for (const QString &baseSku : zeroStockFbmBaseSkus) {
            const QString baseLower = baseSku.toLower();
            const QString fbmSku = fbmSkuForBase(baseSku);
            const Pricing::Row *fbmRow = fbmRowByLower.value(fbmSku.toLower(), nullptr);
            const QSet<QString> extraFbmMps = m_extraExistingFbmMarkets.value(baseLower);
            bool needFbm = (!fbmRow);
            if (!needFbm) {
                for (const Pricing::Market &m : regMarkets) {
                    if (extraFbmMps.contains(m.id))
                        continue;
                    const auto l = fbmRow->listings.value(m.id);
                    if (!isFresh(l)) {
                        needFbm = true;
                        break;
                    }
                }
            }
            if (needFbm)
                addFetchSku(fbmSku);
        }

        if (!skusToFetch.isEmpty()) {
            ListingRefreshBatch b;
            b.accountKey = acct;
            b.markets    = regMarkets;
            b.skus       = std::move(skusToFetch);
            batches.append(std::move(b));
        }
    }
    return batches;
}

void TreeAmzFbmOfferModel::upsertCatalogListings(
    const QList<Pricing::Market> &markets,
    const QHash<QString, QHash<QString, AmazonPricingApi::BatchListingResult>> &fetchedBySku,
    qint64 fetchedUtc)
{
    if (fetchedBySku.isEmpty())
        return;

    QHash<QString, Pricing::Market> marketById;
    for (const Pricing::Market &m : markets)
        marketById.insert(m.id, m);

    QHash<QString, int> rowIdxByLower;
    rowIdxByLower.reserve(m_allRows.size());
    for (int i = 0; i < m_allRows.size(); ++i) {
        const QString low = m_allRows[i].sku.trimmed().toLower();
        if (!low.isEmpty() && !rowIdxByLower.contains(low))
            rowIdxByLower.insert(low, i);
    }

    bool anyChanged = false;
    for (auto skuIt = fetchedBySku.cbegin(); skuIt != fetchedBySku.cend(); ++skuIt) {
        const QString sku = skuIt.key().trimmed();
        if (sku.isEmpty())
            continue;
        const QString skuLower = sku.toLower();
        const auto &mpMap = skuIt.value();
        if (mpMap.isEmpty())
            continue;

        bool anyExists = false;
        for (auto mpIt = mpMap.cbegin(); mpIt != mpMap.cend(); ++mpIt) {
            if (mpIt.value().exists) {
                anyExists = true;
                break;
            }
        }

        int idx = rowIdxByLower.value(skuLower, -1);
        if (idx < 0) {
            if (!anyExists)
                continue; // Do not add phantom rows for non-existent SKUs.
            Pricing::Row newRow;
            newRow.sku = sku;
            idx = m_allRows.size();
            m_allRows.append(std::move(newRow));
            rowIdxByLower.insert(skuLower, idx);
        }

        Pricing::Row &row = m_allRows[idx];
        for (auto mpIt = mpMap.cbegin(); mpIt != mpMap.cend(); ++mpIt) {
            const auto mIt = marketById.constFind(mpIt.key());
            if (mIt == marketById.constEnd())
                continue;
            const auto &res = mpIt.value();
            const QString prevAsin        = row.asin;
            const QString prevBrand       = row.brand;
            const QString prevColor       = row.color;
            const QString prevProductType = row.productType;
            const QString prevGender      = row.gender;
            const QString prevAge         = row.age;
            const QString prevSizeFr      = row.sizeFr;
            const QDate   prevCreated     = row.created;

            Pricing::Listing listing = Pricing::parseListing(res.body, mIt->id, res.price, res.exists);
            listing.fetched = fetchedUtc;
            Pricing::applyListing(row, *mIt, listing);

            // Preserve existing non-empty catalog metadata if a partial marketplace lacked it.
            if (row.asin.isEmpty() && !prevAsin.isEmpty())               row.asin = prevAsin;
            if (row.brand.isEmpty() && !prevBrand.isEmpty())             row.brand = prevBrand;
            if (row.color.isEmpty() && !prevColor.isEmpty())             row.color = prevColor;
            if (row.productType.isEmpty() && !prevProductType.isEmpty()) row.productType = prevProductType;
            if (row.gender.isEmpty() && !prevGender.isEmpty())           row.gender = prevGender;
            if (row.age.isEmpty() && !prevAge.isEmpty())                 row.age = prevAge;
            if (row.sizeFr.isEmpty() && !prevSizeFr.isEmpty())           row.sizeFr = prevSizeFr;
            if (!row.created.isValid() && prevCreated.isValid())         row.created = prevCreated;
            anyChanged = true;
        }
    }

    if (anyChanged)
        rebuild(false);
}

QString TreeAmzFbmOfferModel::formatFbmPreview(const VariationItem &item, QString *tooltipOut) const
{
    QStringList lines;
    QString headline;
    for (const Pricing::Market &m : m_markets) {
        const auto l = item.listings.value(m.id);
        const bool existsFbm = item.existingFbmMarkets.contains(m.id);
        if (!l.exists && !existsFbm)
            continue;
        const QString pt = !l.productType.isEmpty() ? l.productType : item.productType;
        double deltaEur = 0.0;
        const double fbmPrice = l.exists
                                    ? computeFbmPrice(l.price, pt, m.currency, m.rate,
                                                      m_priceDeltaEurByType, &deltaEur)
                                    : -1.0;
        QString line;
        if (fbmPrice > 0.0) {
            line = QStringLiteral("%1: %2 %3 (FBA %4 + %5€)%6")
                       .arg(m.country)
                       .arg(fbmPrice, 0, 'f', 2)
                       .arg(m.currency)
                       .arg(l.price, 0, 'f', 2)
                       .arg(deltaEur, 0, 'f', 0)
                       .arg(existsFbm ? QStringLiteral(" [FBM exists]") : QStringLiteral(" [new]"));
        } else if (l.exists && Pricing::validPrice(l.price)) {
            line = QStringLiteral("%1: missing EUR→%2 rate (FBA %3 %2)")
                       .arg(m.country, m.currency)
                       .arg(l.price, 0, 'f', 2);
        } else if (existsFbm) {
            line = QStringLiteral("%1: [FBM exists]").arg(m.country);
        }
        if (!line.isEmpty()) {
            lines << line;
            if (headline.isEmpty() && (m.country == QLatin1String("FR") || m.country == QLatin1String("DE")
                                       || m.country == QLatin1String("US"))) {
                headline = line;
            }
        }
    }
    if (headline.isEmpty() && !lines.isEmpty())
        headline = lines.first();
    if (tooltipOut)
        *tooltipOut = lines.join(QLatin1Char('\n'));

    if (!item.existingFbmMarkets.isEmpty()) {
        const QString tag = tr("FBM (%1 mp)").arg(item.existingFbmMarkets.size());
        return headline.isEmpty() ? tag : (tag + QStringLiteral(" · ") + headline);
    }
    return headline.isEmpty() ? tr("No price") : headline;
}

QModelIndex TreeAmzFbmOfferModel::index(int row, int column, const QModelIndex &parent) const
{
    if (row < 0 || column < 0 || column >= ColumnCount)
        return {};
    if (!parent.isValid()) {
        if (row >= m_groups.size())
            return {};
        return createIndex(row, column, kRootTag);
    }
    if (parent.internalId() == kRootTag) {
        const int g = parent.row();
        if (g >= 0 && g < m_groups.size() && row < m_groups[g].children.size())
            return createIndex(row, column, quintptr(g));
    }
    return {};
}

QModelIndex TreeAmzFbmOfferModel::parent(const QModelIndex &child) const
{
    if (!child.isValid() || child.internalId() == kRootTag)
        return {};
    const int g = int(child.internalId());
    if (g < 0 || g >= m_groups.size())
        return {};
    return createIndex(g, 0, kRootTag);
}

int TreeAmzFbmOfferModel::rowCount(const QModelIndex &parent) const
{
    if (!parent.isValid())
        return m_groups.size();
    if (parent.column() != 0)
        return 0;
    if (parent.internalId() == kRootTag) {
        const int g = parent.row();
        return (g >= 0 && g < m_groups.size()) ? m_groups[g].children.size() : 0;
    }
    return 0;
}

int TreeAmzFbmOfferModel::columnCount(const QModelIndex &) const
{
    return ColumnCount;
}

QVariant TreeAmzFbmOfferModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    switch (section) {
    case ColImageSku:   return tr("Product / SKU");
    case ColColorSize:  return tr("Color / Size");
    case ColSalesNa:    return tr("90d NA");
    case ColSalesEu:    return tr("90d EU");
    case ColSalesJp:    return tr("90d JP");
    case ColSalesTotal: return tr("90d Total");
    case ColCreated:    return tr("Created");
    case ColCjVariant:  return tr("CJ Variant");
    case ColFbaNa:      return tr("FBA NA");
    case ColInbNa:      return tr("Inb NA");
    case ColFbaEu:      return tr("FBA EU");
    case ColInbEu:      return tr("Inb EU");
    case ColCjStock:    return tr("CJ Stock");
    case ColBuyQty:     return tr("Buy Qty");
    case ColFbmStatus:  return tr("FBM Price & Status");
    default:            return {};
    }
}

QVariant TreeAmzFbmOfferModel::data(const QModelIndex &idx, int role) const
{
    if (!idx.isValid() || idx.column() < 0 || idx.column() >= ColumnCount)
        return {};

    const bool isGroup = (idx.internalId() == kRootTag);
    const int c = idx.column();

    if (isGroup) {
        if (idx.row() < 0 || idx.row() >= m_groups.size())
            return {};
        const auto &g = m_groups[idx.row()];

        if (role == IsGroupRole)
            return true;
        if (role == CjParentSpuRole)
            return g.cjParentSpu;
        if (role == ColorRole)
            return g.color;

        if (role == Qt::FontRole && (c == ColImageSku || c == ColSalesTotal)) {
            QFont f;
            f.setBold(true);
            return f;
        }
        if (role == Qt::CheckStateRole && c == ColImageSku) {
            int checked = 0;
            for (const auto &ch : g.children)
                if (ch.checked)
                    ++checked;
            if (checked == 0)
                return Qt::Unchecked;
            if (checked == g.children.size())
                return Qt::Checked;
            return Qt::PartiallyChecked;
        }
        if (role == Qt::DecorationRole && c == ColImageSku) {
            const QPixmap px = loadThumb(g.imagePath);
            if (!px.isNull())
                return px;
            return {};
        }
        if (role == Qt::TextAlignmentRole
            && (c == ColSalesNa || c == ColSalesEu || c == ColSalesJp || c == ColSalesTotal
                || c == ColFbaNa || c == ColInbNa || c == ColFbaEu || c == ColInbEu
                || c == ColCjStock || c == ColBuyQty)) {
            return int(Qt::AlignRight | Qt::AlignVCenter);
        }
        if (role == Qt::DisplayRole) {
            switch (c) {
            case ColImageSku:
                return g.title.isEmpty() ? g.cjParentSpu
                                         : QStringLiteral("%1 · %2").arg(g.cjParentSpu, g.title.left(50));
            case ColColorSize:
                return QStringLiteral("%1 (%2)").arg(g.color).arg(g.children.size());
            case ColSalesNa:    return g.colorSales90.na;
            case ColSalesEu:    return g.colorSales90.eu;
            case ColSalesJp:    return g.colorSales90.jp;
            case ColSalesTotal: return g.colorSales90.total();
            case ColCreated:
                return g.latestCreatedDate.isValid() ? g.latestCreatedDate.toString(Qt::ISODate)
                                                     : QStringLiteral("—");
            case ColCjVariant: {
                int mapped = 0;
                for (const auto &ch : g.children)
                    if (!ch.cjVid.isEmpty() || !ch.cjVariantSku.isEmpty())
                        ++mapped;
                return tr("%1 / %2 mapped").arg(mapped).arg(g.children.size());
            }
            case ColFbaNa:
            case ColInbNa:
            case ColFbaEu:
            case ColInbEu: {
                int sum = 0;
                bool any = false;
                for (const auto &ch : g.children) {
                    const int v = (c == ColFbaNa)   ? ch.fbaInv.naAvail
                                  : (c == ColInbNa) ? ch.fbaInv.naInbound
                                  : (c == ColFbaEu) ? ch.fbaInv.euAvail
                                                    : ch.fbaInv.euInbound;
                    if (v >= 0) {
                        sum += v;
                        any = true;
                    }
                }
                return any ? QVariant(sum) : QVariant(QStringLiteral("—"));
            }
            case ColCjStock: {
                int sum = 0;
                for (const auto &ch : g.children)
                    sum += ch.cjStock;
                return sum;
            }
            case ColBuyQty: {
                int sum = 0;
                for (const auto &ch : g.children)
                    if (ch.checked)
                        sum += ch.suggestedBuyQty;
                return sum;
            }
            case ColFbmStatus: {
                int withFbm = 0;
                for (const auto &ch : g.children)
                    if (!ch.existingFbmMarkets.isEmpty())
                        ++withFbm;
                return tr("%1 / %2 with FBM").arg(withFbm).arg(g.children.size());
            }
            default: return {};
            }
        }
        if (role == Qt::ToolTipRole) {
            const QString createdStr = g.latestCreatedDate.isValid()
                                           ? g.latestCreatedDate.toString(Qt::ISODate)
                                           : tr("Unknown");
            return tr("CJ Parent: %1\nColor: %2\nCreated: %3\nTitle: %4\nFull-color 90d sales (all sizes): NA=%5, EU=%6, JP=%7, Total=%8")
                .arg(g.cjParentSpu, g.color, createdStr, g.title)
                .arg(g.colorSales90.na)
                .arg(g.colorSales90.eu)
                .arg(g.colorSales90.jp)
                .arg(g.colorSales90.total());
        }
        return {};
    }

    // Child variation row
    const int gIdx = int(idx.internalId());
    if (gIdx < 0 || gIdx >= m_groups.size() || idx.row() < 0 || idx.row() >= m_groups[gIdx].children.size())
        return {};
    const auto &item = m_groups[gIdx].children[idx.row()];

    if (role == IsGroupRole)
        return false;
    if (role == SkuRole)
        return item.sku;
    if (role == CjParentSpuRole)
        return item.cjParentSpu;
    if (role == ColorRole)
        return item.color;

    if (role == Qt::CheckStateRole && c == ColImageSku)
        return item.checked ? Qt::Checked : Qt::Unchecked;

    if (role == Qt::DecorationRole && c == ColImageSku) {
        const QPixmap px = loadThumb(item.imagePath);
        if (!px.isNull())
            return px;
        return {};
    }

    if (role == Qt::TextAlignmentRole
        && (c == ColSalesNa || c == ColSalesEu || c == ColSalesJp || c == ColSalesTotal
            || c == ColFbaNa || c == ColInbNa || c == ColFbaEu || c == ColInbEu
            || c == ColCjStock || c == ColBuyQty)) {
        return int(Qt::AlignRight | Qt::AlignVCenter);
    }

    if (role == Qt::DisplayRole || role == Qt::EditRole) {
        switch (c) {
        case ColImageSku:   return item.sku;
        case ColColorSize:  return item.sizeFr.isEmpty() ? item.color : item.sizeFr;
        case ColSalesNa:    return item.sales90.na;
        case ColSalesEu:    return item.sales90.eu;
        case ColSalesJp:    return item.sales90.jp;
        case ColSalesTotal: return item.sales90.total();
        case ColCreated:
            return item.createdDate.isValid() ? item.createdDate.toString(Qt::ISODate)
                                              : QStringLiteral("—");
        case ColCjVariant:
            if (role == Qt::EditRole)
                return !item.cjVariantSku.isEmpty() ? item.cjVariantSku : item.cjVid;
            if (!item.cjVariantSku.isEmpty())
                return item.cjVariantSku;
            if (!item.cjVid.isEmpty())
                return item.cjVid;
            return tr("— (click to set)");
        case ColFbaNa:
            return item.fbaInv.naAvail >= 0 ? QVariant(item.fbaInv.naAvail) : QVariant(QStringLiteral("—"));
        case ColInbNa:
            return item.fbaInv.naInbound >= 0 ? QVariant(item.fbaInv.naInbound) : QVariant(QStringLiteral("—"));
        case ColFbaEu:
            return item.fbaInv.euAvail >= 0 ? QVariant(item.fbaInv.euAvail) : QVariant(QStringLiteral("—"));
        case ColInbEu:
            return item.fbaInv.euInbound >= 0 ? QVariant(item.fbaInv.euInbound) : QVariant(QStringLiteral("—"));
        case ColCjStock:
            return item.cjStock;
        case ColBuyQty:
            return item.suggestedBuyQty;
        case ColFbmStatus:
            return formatFbmPreview(item);
        default:
            return {};
        }
    }

    if (role == Qt::ToolTipRole) {
        if (c == ColFbmStatus) {
            QString tip;
            formatFbmPreview(item, &tip);
            return tip;
        }
        return tr("FBA SKU: %1\nFBM SKU: %2\nASIN: %3\nType: %4\nCreated: %5\nColor: %6 · Size: %7\nCJ Variant SKU: %8\nCJ VID: %9")
            .arg(item.sku, item.fbmSku, item.asin, item.productType,
                 item.createdDate.isValid() ? item.createdDate.toString(Qt::ISODate) : tr("Unknown"),
                 item.color, item.sizeFr,
                 item.cjVariantSku.isEmpty() ? tr("(unmapped)") : item.cjVariantSku,
                 item.cjVid.isEmpty() ? tr("(unmapped)") : item.cjVid);
    }

    if (role == Qt::ForegroundRole && c == ColCjVariant && item.cjVid.isEmpty() && item.cjVariantSku.isEmpty())
        return QBrush(QColor(QStringLiteral("#9ca3af")));

    if (role == Qt::BackgroundRole && c == ColBuyQty && item.manualBuyQty)
        return QBrush(QColor(QStringLiteral("#1e3a5f")));

    return {};
}

Qt::ItemFlags TreeAmzFbmOfferModel::flags(const QModelIndex &idx) const
{
    if (!idx.isValid())
        return Qt::NoItemFlags;
    Qt::ItemFlags f = Qt::ItemIsEnabled | Qt::ItemIsSelectable;
    const bool isGroup = (idx.internalId() == kRootTag);
    if (idx.column() == ColImageSku)
        f |= Qt::ItemIsUserCheckable;
    if (!isGroup && (idx.column() == ColCjVariant || idx.column() == ColBuyQty))
        f |= Qt::ItemIsEditable;
    return f;
}

bool TreeAmzFbmOfferModel::setData(const QModelIndex &idx, const QVariant &value, int role)
{
    if (!idx.isValid())
        return false;

    const bool isGroup = (idx.internalId() == kRootTag);

    if (role == Qt::CheckStateRole && idx.column() == ColImageSku) {
        const bool newChecked = (Qt::CheckState(value.toInt()) == Qt::Checked);
        if (isGroup) {
            const int g = idx.row();
            if (g < 0 || g >= m_groups.size())
                return false;
            for (auto &ch : m_groups[g].children)
                ch.checked = newChecked;
            emit dataChanged(index(g, ColImageSku), index(g, ColBuyQty));
            if (!m_groups[g].children.isEmpty()) {
                emit dataChanged(index(0, ColImageSku, index(g, 0)),
                                 index(m_groups[g].children.size() - 1, ColImageSku, index(g, 0)),
                                 {Qt::CheckStateRole});
            }
            emit selectionSummaryChanged();
            return true;
        }
        const int g = int(idx.internalId());
        if (g < 0 || g >= m_groups.size() || idx.row() < 0 || idx.row() >= m_groups[g].children.size())
            return false;
        m_groups[g].children[idx.row()].checked = newChecked;
        emit dataChanged(idx, idx, {Qt::CheckStateRole});
        emit dataChanged(index(g, ColImageSku), index(g, ColBuyQty));
        emit selectionSummaryChanged();
        return true;
    }

    if (role == Qt::EditRole && !isGroup) {
        const int g = int(idx.internalId());
        if (g < 0 || g >= m_groups.size() || idx.row() < 0 || idx.row() >= m_groups[g].children.size())
            return false;
        auto &item = m_groups[g].children[idx.row()];

        if (idx.column() == ColBuyQty) {
            const QString s = value.toString().trimmed();
            if (s.isEmpty()) {
                m_manualBuyQtyBySkuLower.remove(item.sku.toLower());
                item.suggestedBuyQty = computeSuggestedBuyQty(item.sku.toLower(), item.cjStock, &item.manualBuyQty);
            } else {
                bool ok = false;
                const int qty = s.toInt(&ok);
                if (!ok || qty < 0)
                    return false;
                m_manualBuyQtyBySkuLower.insert(item.sku.toLower(), qty);
                item.suggestedBuyQty = qty;
                item.manualBuyQty = true;
            }
            emit dataChanged(idx, idx);
            emit dataChanged(index(g, ColBuyQty), index(g, ColBuyQty));
            return true;
        }

        if (idx.column() == ColCjVariant) {
            const QString text = value.toString().trimmed();
            if (text.isEmpty()) {
                item.cjVariantSku.clear();
                item.cjVid.clear();
                item.cjVariantName.clear();
                if (m_mappingStore) {
                    m_mappingStore->removeMapping(item.sku);
                    m_mappingStore->save();
                }
            } else {
                // Accept either "variantSku | vid" or a single token (SKU or UUID vid).
                QString vSku = text;
                QString vid = item.cjVid;
                if (text.contains(QLatin1Char('|'))) {
                    vSku = text.section(QLatin1Char('|'), 0, 0).trimmed();
                    vid  = text.section(QLatin1Char('|'), 1, 1).trimmed();
                } else if (text.contains(QLatin1Char('-')) && text.size() >= 32) {
                    vid = text;
                }
                item.cjVariantSku = vSku;
                item.cjVid = vid;
                if (m_mappingStore) {
                    CjSkuMapping m;
                    m.amazonSku    = item.sku;
                    m.cjSpu        = item.cjParentSpu;
                    m.cjVid        = item.cjVid;
                    m.cjVariantSku = item.cjVariantSku;
                    m.variantLabel = item.cjVariantName;
                    m_mappingStore->setMapping(m);
                    m_mappingStore->save();
                }
            }
            emit dataChanged(idx, idx);
            emit dataChanged(index(g, ColCjVariant), index(g, ColCjVariant));
            return true;
        }
    }

    return false;
}

AmzFbmOfferViewProxy::AmzFbmOfferViewProxy(QObject *parent)
    : QSortFilterProxyModel(parent)
{
    setDynamicSortFilter(false);
}

void AmzFbmOfferViewProxy::setHideUnselected(bool hide)
{
    if (m_hideUnselected == hide)
        return;
    m_hideUnselected = hide;
    invalidateFilter();
}

void AmzFbmOfferViewProxy::refreshFilter()
{
    if (m_hideUnselected)
        invalidateFilter();
}

bool AmzFbmOfferViewProxy::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const
{
    if (!m_hideUnselected)
        return true;
    const auto *model = qobject_cast<const TreeAmzFbmOfferModel *>(sourceModel());
    if (!model)
        return true;

    const auto &groups = model->groups();
    if (!sourceParent.isValid()) {
        // Parent group: hidden ONLY if all children are unchecked.
        if (sourceRow < 0 || sourceRow >= groups.size())
            return false;
        for (const auto &child : groups[sourceRow].children) {
            if (child.checked)
                return true;
        }
        return false;
    }

    // Child variation row: hidden if unchecked.
    const int gIdx = sourceParent.row();
    if (gIdx < 0 || gIdx >= groups.size())
        return false;
    const auto &children = groups[gIdx].children;
    if (sourceRow < 0 || sourceRow >= children.size())
        return false;
    return children[sourceRow].checked;
}
