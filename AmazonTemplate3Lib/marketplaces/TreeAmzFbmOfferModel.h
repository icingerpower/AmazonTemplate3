#ifndef TREEAMZFBMOFFERMODEL_H
#define TREEAMZFBMOFFERMODEL_H

#include "CjSkuMappingStore.h"
#include "pricing/PricingData.h"
#include "pricing/TableAmazonPricing.h"
#include <QAbstractItemModel>
#include <QDate>
#include <QHash>
#include <QList>
#include <QSet>
#include <QSortFilterProxyModel>
#include <QString>

class TreeAmzFbmOfferModel : public QAbstractItemModel
{
    Q_OBJECT
public:
    enum Column {
        ColImageSku = 0,
        ColColorSize,
        ColSalesNa,
        ColSalesEu,
        ColSalesJp,
        ColSalesTotal,
        ColCreated,
        ColCjVariant,
        ColFbaNa,
        ColInbNa,
        ColFbaEu,
        ColInbEu,
        ColCjStock,
        ColBuyQty,
        ColFbmStatus,
        ColumnCount
    };

    enum Role {
        IsGroupRole = Qt::UserRole + 1,
        SkuRole,
        CjParentSpuRole,
        ColorRole,
    };

    enum class SortMode {
        Smart,
        RecentFirst,
    };

    struct RegionalSales {
        int na = 0;
        int eu = 0;
        int jp = 0;
        int total() const { return na + eu + jp; }
    };

    /// Per-region FBA available + inbound units (<0 means unknown/not yet fetched for that region).
    struct RegionalInventory {
        int naAvail   = -1;
        int naInbound = -1;
        int euAvail   = -1;
        int euInbound = -1;
        int jpAvail   = -1; // Kept ready for future JP FBA column support
        int jpInbound = -1;

        int totalKnownAvailable() const
        {
            int sum = 0;
            bool any = false;
            for (int v : {naAvail, euAvail, jpAvail}) {
                if (v >= 0) {
                    sum += v;
                    any = true;
                }
            }
            return any ? sum : -1;
        }
    };

    struct VariationItem {
        QString sku;            // Base FBA SKU (never ends with -FBM)
        QString fbmSku;         // sku + "-FBM"
        QString asin;
        QString title;
        QString productType;
        QString brand;
        QString color;
        QString sizeFr;
        QString imagePath;
        QDate createdDate;
        QString parentKey;
        QString cjParentSpu;
        int fbaAvailable = -1;  // Total known FBA available (<0 means unknown)
        RegionalInventory fbaInv;
        int cjStock = 0;
        int suggestedBuyQty = 0;
        bool manualBuyQty = false;
        RegionalSales sales90;
        QString cjPid;
        QString cjVid;
        QString cjVariantSku;
        QString cjVariantName;
        QHash<QString, Pricing::Listing> listings;
        QSet<QString> existingFbmMarkets;
        bool checked = true;
    };

    struct ColorGroupNode {
        QString cjParentSpu;
        QString parentKey;
        QString color;
        QString title;
        QString productType;
        QString imagePath;
        QDate latestCreatedDate;    // Latest creation date across all sizes of this (Parent, Color)
        RegionalSales colorSales90; // Summed across ALL sizes of this (Parent, Color) before filtering
        QList<VariationItem> children;
    };

    struct FbmOfferAction {
        enum Kind {
            CreateOfferPut,
            UpdateQtyPatch,
        };
        Kind kind = CreateOfferPut;
        QString baseSku;
        QString fbmSku;
        QString asin;
        QString productType;
        QString marketplaceId;
        QString country;
        QString currency;
        double fbaLocalPrice = -1.0;
        double fbmLocalPrice = -1.0;
        int targetQuantity = 0;
    };

    explicit TreeAmzFbmOfferModel(QObject *parent = nullptr);

    // Pure SKU & pricing helpers
    static bool isFbmSku(const QString &sku);
    static QString baseSkuFromFbm(const QString &fbmSku);
    static QString fbmSkuForBase(const QString &baseSku);

    /// Parses {workingDir}/stores/sales_v2.json and sums the last ~90 days of slices
    /// per region (NA / EU / JP), returning ASIN (uppercased) -> RegionalSales.
    static QHash<QString, RegionalSales> parseStoreSalesV2Last90Days(const QByteArray &jsonBytes,
                                                                     QString *endDateIsoOut = nullptr);

    /// Computes initial local FBM offer price = fbaLocalPrice + converted(deltaEur).
    /// Returns -1.0 if fbaLocalPrice is invalid or if marketCurrency != "EUR" and eurToLocalRate <= 0.
    static double computeFbmPrice(double fbaLocalPrice,
                                  const QString &productType,
                                  const QString &marketCurrency,
                                  double eurToLocalRate,
                                  const QHash<QString, double> &deltaEurByProductType,
                                  double *deltaEurOut = nullptr);

    // Data configuration
    void setMappingStore(CjSkuMappingStore *store);
    void setMarkets(const QList<Pricing::Market> &markets);
    void setCatalogData(const QList<Pricing::Row> &rows,
                        const QHash<QString, QString> &parentSkuBySkuLower = {},
                        const QHash<QString, RegionalSales> &regionalSalesBySkuLower = {},
                        const QHash<QString, RegionalInventory> &regionalInvBySkuLower = {});
    void setRegionalSales(const QHash<QString, RegionalSales> &regionalSalesBySkuLower);
    void setRegionalInventory(const QHash<QString, RegionalInventory> &regionalInvBySkuLower);
    void setCjStockBySkuLower(const QHash<QString, int> &cjStockBySkuLower);
    void setOrderRules(int orderQty, int triggerMaxStock);
    void setPriceDeltaEurByProductType(const QHash<QString, double> &deltas);
    void setFilter(const PricingFilterProxy::Filter &filter, int maxFbaStock = -1);
    void setSortMode(SortMode mode);
    SortMode sortMode() const { return m_sortMode; }

    /// Re-apply CJ mapping store entries onto visible rows without resetting check state.
    void refreshFromMappingStore();

    /// Mark an FBM offer as existing on a marketplace (called after successful PUT).
    void markFbmOfferExists(const QString &baseSku, const QString &marketplaceId);

    // Selection helpers
    struct SpecialCheckCriteria {
        bool colorWithSalesOnly = false; // Parent color group 90d total sales > 0
        bool noFbaNaOnly        = false; // NA FBA available is 0 or absent (<= 0)
        bool noInbNaOnly        = false; // NA FBA inbound is 0 or absent (<= 0)
        bool noFbaEuOnly        = false; // EU FBA available is 0 or absent (<= 0)
        bool noInbEuOnly        = false; // EU FBA inbound is 0 or absent (<= 0)
        bool anyEnabled() const
        {
            return colorWithSalesOnly || noFbaNaOnly || noInbNaOnly || noFbaEuOnly || noInbEuOnly;
        }
    };
    void checkAll();
    void uncheckAll();
    int countMatchingSpecialCheck(const SpecialCheckCriteria &criteria) const;
    void applySpecialCheck(const SpecialCheckCriteria &criteria);
    int checkedVariationCount() const;
    int totalVariationCount() const;
    QList<VariationItem> checkedVariations() const;

    /// Returns the color group for a parent or child index, or nullptr if invalid.
    const ColorGroupNode *groupForIndex(const QModelIndex &index) const;
    const QList<ColorGroupNode> &groups() const { return m_groups; }

    /// Builds the planned Amazon FBM PUT / PATCH actions for checked variations only.
    QList<FbmOfferAction> plannedFbmActions(const QList<Pricing::Market> &targetMarkets,
                                            QStringList *warningsOut = nullptr) const;

    // QAbstractItemModel interface
    QModelIndex index(int row, int column, const QModelIndex &parent = QModelIndex()) const override;
    QModelIndex parent(const QModelIndex &child) const override;
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;
    bool setData(const QModelIndex &index, const QVariant &value, int role = Qt::EditRole) override;

signals:
    void selectionSummaryChanged();

private:
    static constexpr quintptr kRootTag = ~quintptr(0);

    void rebuild(bool resetChecksToAllChecked);
    void sortGroups(QList<ColorGroupNode> &groups) const;
    int computeSuggestedBuyQty(const QString &skuLower, int cjStock, bool *isManualOut = nullptr) const;
    QString formatFbmPreview(const VariationItem &item, QString *tooltipOut = nullptr) const;

    CjSkuMappingStore *m_mappingStore = nullptr;
    QList<Pricing::Market> m_markets;
    QList<Pricing::Row> m_allRows;
    QHash<QString, QString> m_parentSkuBySkuLower;
    QHash<QString, RegionalSales> m_regionalSalesBySkuLower;
    QHash<QString, RegionalInventory> m_regionalInvBySkuLower;
    QHash<QString, int> m_cjStockBySkuLower;
    QHash<QString, int> m_manualBuyQtyBySkuLower;
    QHash<QString, double> m_priceDeltaEurByType; // UPPER productType -> EUR delta
    QHash<QString, QSet<QString>> m_extraExistingFbmMarkets; // baseSkuLower -> mpIds

    PricingFilterProxy::Filter m_filter;
    int m_maxFbaStock = -1; // <0 means disabled ("Any")
    int m_orderQty = 1;
    int m_triggerMaxStock = 0;
    SortMode m_sortMode = SortMode::Smart;

    QList<ColorGroupNode> m_groups;
};

/// View-only proxy for TreeAmzFbmOfferModel supporting "Hide unselected":
/// hides unchecked children and hides a parent group only when all its children are unchecked.
class AmzFbmOfferViewProxy : public QSortFilterProxyModel
{
    Q_OBJECT
public:
    explicit AmzFbmOfferViewProxy(QObject *parent = nullptr);

    void setHideUnselected(bool hide);
    bool hideUnselected() const { return m_hideUnselected; }

    void refreshFilter();

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override;

private:
    bool m_hideUnselected = false;
};

#endif // TREEAMZFBMOFFERMODEL_H
