#ifndef MARKETPLACEINVENTORYCACHE_H
#define MARKETPLACEINVENTORYCACHE_H

#include <QDateTime>
#include <QDir>
#include <QHash>
#include <QList>
#include <QString>

#include "MarketplaceTypes.h"
#include "ProductSuggestionEngine.h"

struct CachedStoreSnapshot {
    QString storeId;
    QString storeLabel;
    QString countryCode;
    QString platformId;
    QString platformDisplayName;
    QHash<QString, int>     qtyBySku;
    QHash<QString, int>     sales90dBySku;
    QHash<QString, QString> productNamesBySku;
};

struct MarketplaceInventorySnapshot {
    QDateTime                  savedAtUtc;
    QList<StockRecord>         sourceInventory;
    QHash<QString, int>        sourceSales90dBySku;
    QList<CachedStoreSnapshot> stores;
};

// Persists the complete inventory snapshot retrieved by PaneMarketplaces::Load
// (both full fulfillment-source inventory/sales and target marketplace stores)
// so "Load cache" can restore everything instantly on restart without API calls.
class MarketplaceInventoryCache
{
public:
    static QString cacheFilePath(const QDir &workingDir);
    static bool hasCache(const QDir &workingDir);
    static QDateTime savedAtUtc(const QDir &workingDir);

    static bool save(const QDir &workingDir,
                     const MarketplaceInventorySnapshot &snapshot,
                     QString *errorOut = nullptr);
    static bool load(const QDir &workingDir,
                     MarketplaceInventorySnapshot *snapshotOut,
                     QString *errorOut = nullptr);
    static bool clear(const QDir &workingDir);

    // Group flat per-store snapshots into per-platform inventories for
    // ProductSuggestionEngine (e.g. Temu FR + Temu DE -> Temu).
    static QList<TargetPlatformInventory> buildTargetPlatforms(
        const QList<CachedStoreSnapshot> &stores);
};

#endif // MARKETPLACEINVENTORYCACHE_H
