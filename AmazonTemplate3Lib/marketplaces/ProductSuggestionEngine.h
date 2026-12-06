#ifndef PRODUCTSUGGESTIONENGINE_H
#define PRODUCTSUGGESTIONENGINE_H

#include <QCoro/QCoroTask>
#include <QDateTime>
#include <QDir>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>
#include <functional>
#include <memory>

#include "MarketplaceTypes.h"

class QSettings;

// Inventory presence across configured external target marketplaces (e.g. Temu
// today, TikTok Shop later). Built from AbstractTargetMarketplace instances.
struct TargetPlatformInventory {
    QString platformId;          // e.g. "temu", "tiktok_shop"
    QString platformDisplayName; // e.g. "Temu", "TikTok Shop"

    struct StoreListing {
        QString storeId;
        QString storeLabel;
        QString countryCode;
        QSet<QString> skusLower;
    };
    QList<StoreListing> stores;
};

// Catalog metadata for one seller SKU, merged from AmazonDataCache ("listing"),
// local stores/*.json files, and on-demand batch SP-API reads.
struct SkuCatalogMeta {
    QString sku;
    QString asin;
    QString parentSku;
    QString productType;
    QString titleEn;
    QString titleFr;
    QString titleOther;
    QString color;
    QString size;
    QString imageUrl;
    QString localImagePath;
    bool    isParent = false;
    bool    hasListingFetch = false;

    void applyTitle(const QString &title, const QString &langOrCountry = {});
    QString bestTitle() const;
};

// Per-product-type overview displayed in Step 1 of the suggestion dialog.
struct ProductTypeSummary {
    QString productType;
    int productCount    = 0; // distinct parent products of this type in source inventory
    int inStockSkuCount = 0; // source SKUs of this type with available > 0
};

// Per-product-type qualification threshold configured in Step 2.
struct ProductTypeRule {
    QString productType;
    int minSizes = 5;
    int minUnits = 2;
};

// One suggested parent product row, displaying ONLY the statistics of its best
// qualifying color (highest 30-day Amazon sales among qualifying colors, then
// most qualifying sizes, then most total stock).
struct SuggestedProduct {
    QString parentKey;
    QString displaySku;          // parentSku if known, else representativeSku
    QString representativeSku;   // best in-stock child SKU in bestColor
    QString representativeAsin;  // ASIN of representativeSku
    QString title;
    QString productType;
    QString bestColor;           // name of the best qualifying color (empty if colorless)

    // Statistics of the best qualifying color ONLY:
    int totalSizes               = 0;  // total distinct sizes in bestColor
    int qualifyingSizes          = 0;  // distinct sizes in bestColor with available >= minUnitsThreshold
    int minUnitsThreshold        = 0;
    int totalAvailableUnits      = 0;  // sum of available units across sizes in bestColor
    int monthlySales30d          = -1; // 30-day Amazon units sold for bestColor (-1 = unknown)
    QString sizesBreakdownTooltip;

    QString imageUrl;
    QString imagePath;

    // External marketplaces where this parent product exists (in addition to Amazon):
    QStringList listedPlatformIds;
    QStringList listedPlatformNames;
    QStringList listedStoreDetails;    // e.g. "Temu: FR, DE"
    int configuredPlatformCount  = 0;
};

// Persisted snapshot written by "Save results" and reloaded by "View latest results".
struct SavedSuggestionSnapshot {
    QDateTime savedAtUtc;
    QList<ProductTypeRule> rules;
    QStringList configuredPlatformNames;
    QList<SuggestedProduct> products;
};

class ProductSuggestionEngine
{
public:
    // Parse an SP-API Listings Items JSON body (summaries + attributes) into *meta.
    // Higher-priority marketplaces should be applied first: productType, parentSku,
    // color, size and imageUrl are filled only when still empty on *meta, while
    // localized titles always respect EN > FR > fallback priority.
    static void applyListingJsonToMeta(const QJsonObject &body,
                                       const QString &marketplaceId,
                                       const QString &countryCode,
                                       SkuCatalogMeta *meta);

    // Derive a fallback product-family stem from a child SKU when no explicit
    // parentSku relationship attribute is present.
    static QString deriveFamilyStem(const QString &sku,
                                    const QString &color,
                                    const QString &size);

    // Load cached catalog metadata for sourceInventory (+ any known zero-stock
    // catalog siblings) from stores/*.json and AmazonDataCache ("listing").
    static QHash<QString, SkuCatalogMeta> loadLocalCatalogMeta(
        const QDir &workingDir,
        const QString &accountIdentity,
        const QList<StockRecord> &sourceInventory);

    // Resolve local image path on disk if already cached (sizing/, stores/thumbs/,
    // or AmazonDataCache images/). Empty when not yet downloaded.
    static QString resolveCachedImagePath(const QDir &workingDir,
                                          const QString &accountIdentity,
                                          const QString &asin,
                                          const QString &imageUrl);

    // Return non-refurbished source SKUs that still need a live SP-API batch
    // listing lookup (missing productType and not yet fetched from Listings API).
    static QStringList skusMissingMetadata(
        const QList<StockRecord> &sourceInventory,
        const QHash<QString, SkuCatalogMeta> &metaBySkuLower);

    // Batch-fetch missing SKU metadata via AmazonPricingApi::fetchListingsBatch
    // (20 SKUs per call), persisting into AmazonDataCache and updating *metaBySkuLower.
    static QCoro::Task<void> fetchMissingSkuMetadata(
        QDir workingDir,
        QSettings *settings,
        QStringList skus,
        QHash<QString, SkuCatalogMeta> *metaBySkuLower,
        std::shared_ptr<bool> cancelled = {},
        std::function<void(int done, int total, const QString &detail)> onProgress = {});

    // Summarize discovered product types across sourceInventory for Step 1.
    static QList<ProductTypeSummary> summarizeProductTypes(
        const QList<StockRecord> &sourceInventory,
        const QHash<QString, SkuCatalogMeta> &metaBySkuLower);

    // Fetch (or read from 24h AmazonDataCache "sales30Report") 30-day Amazon
    // units sold per lowercased seller SKU across configured EU marketplaces.
    static QCoro::Task<void> fetchMonthlySales30d(
        QDir workingDir,
        QSettings *settings,
        QHash<QString, int> *sales30dBySkuLower,
        bool *okOut,
        QString *errorOut = nullptr,
        std::shared_ptr<bool> cancelled = {},
        ProgressFn onProgress = {});

    // Pure filtering, best-color selection, external-marketplace existence check,
    // and sorting:
    //   1. Fewer listed external platforms first (0 = unlisted first, then partial, then all)
    //   2. Most 30-day Amazon sales in the best color first (-1 unknown last)
    //   3. Most qualifying sizes, then total available stock, then displaySku ascending.
    static QList<SuggestedProduct> computeSuggestions(
        const QList<StockRecord> &sourceInventory,
        const QHash<QString, SkuCatalogMeta> &metaBySkuLower,
        const QList<ProductTypeRule> &rules,
        const QList<TargetPlatformInventory> &targetPlatforms,
        const QHash<QString, int> &sales30dBySkuLower,
        bool salesKnown);

    // Snapshot persistence in {workingDir}/marketplaces/latest_suggested_products.json
    static QString latestResultsFilePath(const QDir &workingDir);
    static bool hasSavedSnapshot(const QDir &workingDir);
    static bool saveSnapshot(const QDir &workingDir,
                             const SavedSuggestionSnapshot &snapshot,
                             QString *errorOut = nullptr);
    static bool loadSnapshot(const QDir &workingDir,
                             SavedSuggestionSnapshot *snapshotOut,
                             QString *errorOut = nullptr);
};

#endif // PRODUCTSUGGESTIONENGINE_H
