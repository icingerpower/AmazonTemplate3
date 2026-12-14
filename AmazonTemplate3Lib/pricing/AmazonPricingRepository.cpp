// Keep the same coroutine optimization workaround as the existing SP-API clients.
#pragma GCC optimize("O1")
#include "AmazonPricingRepository.h"
#include "AmazonMarketplace.h"
#include "apis/AmazonCatalogApi.h"
#include "apis/AmazonInventoryApi.h"
#include "apis/AmazonPricingApi.h"
#include "apis/ReadRequestControl.h"
#include <QCoro/QCoroNetworkReply>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QTimeZone>
#include <QUuid>

namespace {
QJsonObject withUpdatedListingPrice(QJsonObject body, const QString &marketplaceId, double price) {
    if (body.contains("offers")) {
        QJsonArray offers = body.value("offers").toArray();
        for (int i = 0; i < offers.size(); ++i) {
            QJsonObject offer = offers[i].toObject();
            if (offer.value("marketplaceId").toString() != marketplaceId ||
                offer.value("offerType").toString() == "B2B")
                continue;
            if (offer.contains("price")) {
                QJsonObject p = offer.value("price").toObject();
                if (p.contains("amount"))
                    p["amount"] = price;
                if (p.contains("listingPrice")) {
                    QJsonObject lp = p.value("listingPrice").toObject();
                    if (lp.contains("amount")) {
                        lp["amount"] = price;
                        p["listingPrice"] = lp;
                    }
                }
                offer["price"] = p;
            }
            if (offer.contains("listingPrice")) {
                QJsonObject lp = offer.value("listingPrice").toObject();
                if (lp.contains("amount")) {
                    lp["amount"] = price;
                    offer["listingPrice"] = lp;
                }
            }
            offers[i] = offer;
        }
        body["offers"] = offers;
    }
    if (body.contains("attributes")) {
        QJsonObject attrs = body.value("attributes").toObject();
        if (attrs.contains("purchasable_offer")) {
            QJsonArray pos = attrs.value("purchasable_offer").toArray();
            for (int i = 0; i < pos.size(); ++i) {
                QJsonObject po = pos[i].toObject();
                const QString audience = po.value("audience").toString();
                if (po.value("marketplace_id").toString() != marketplaceId ||
                    (!audience.isEmpty() && audience != "ALL"))
                    continue;
                QJsonArray ourPrice = po.value("our_price").toArray();
                if (!ourPrice.isEmpty()) {
                    QJsonObject entry = ourPrice[0].toObject();
                    QJsonArray schedule = entry.value("schedule").toArray();
                    if (!schedule.isEmpty()) {
                        QJsonObject slot = schedule[0].toObject();
                        slot["value_with_tax"] = price;
                        schedule[0] = slot;
                        entry["schedule"] = schedule;
                        ourPrice[0] = entry;
                        po["our_price"] = ourPrice;
                    }
                }
                pos[i] = po;
            }
            attrs["purchasable_offer"] = pos;
            body["attributes"] = attrs;
        }
    }
    return body;
}
} // namespace

AmazonPricingRepository::AmazonPricingRepository(QDir working, Credentials credentials,
                                                 InventoryFactory inventoryFactory,
                                                 PricingFactory pricingFactory,
                                                 CatalogFactory catalogFactory)
    : m_inventoryFactory(std::move(inventoryFactory)), m_pricingFactory(std::move(pricingFactory)),
      m_catalogFactory(std::move(catalogFactory)),
      m_credentials(std::move(credentials)), m_working(working),
      m_cache(working, m_credentials.sellerEu + "|" + m_credentials.sellerNa) {}
QList<Pricing::Row> AmazonPricingRepository::cachedRows(const QList<Pricing::Market> &markets) const {
    return m_cache.seedRows(markets);
}

QCoro::Task<void> AmazonPricingRepository::retrieve(QList<Pricing::Market> markets,
                                                    PricingFilterProxy::Filter filter,
                                                    std::shared_ptr<bool> cancelled, Log log,
                                                    std::function<void(const Pricing::Row &)> onRow,
                                                    Progress progress) {
    const auto &c = m_credentials;
    auto report = [&](const QString &phase, int done, int total, const QString &detail) {
        if (progress)
            progress(phase, done, total, detail);
    };
    report("Loading cache", 0, 0, "Reading saved observations");
    auto makeCatalog = [&]() -> std::shared_ptr<AmazonCatalogApi> {
        if (m_catalogFactory)
            return m_catalogFactory();
        auto api = std::make_shared<AmazonCatalogApi>(c.client, c.secret, c.tokenEu, c.tokenNa, QString(),
                                                      c.sellerEu, c.sellerNa);
        api->setMiddleEastCredentials(c.tokenAe, c.sellerAe, c.tokenSa, c.sellerSa);
        return api;
    };
    auto makePricing = [&]() -> std::shared_ptr<AmazonPricingApi> {
        if (m_pricingFactory)
            return m_pricingFactory();
        auto api = std::make_shared<AmazonPricingApi>(c.client, c.secret, c.tokenEu, c.tokenNa, c.sellerEu,
                                                      c.sellerNa);
        api->setMiddleEastCredentials(c.tokenAe, c.sellerAe, c.tokenSa, c.sellerSa);
        return api;
    };
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    PricingFilterProxy filtering;
    filtering.setFilter(filter);

    auto accountKey = [](const Pricing::Market &m) -> QString {
        if (m.id == QLatin1String("A2VIGQ35RCS4UG"))
            return QStringLiteral("AE");
        if (m.id == QLatin1String("A17E79C6D8DWNP"))
            return QStringLiteral("SA");
        return m.continent == QLatin1String("Europe") ? QStringLiteral("EU") : QStringLiteral("NA");
    };
    auto isEuHost = [&](const Pricing::Market &m) {
        const QString k = accountKey(m);
        return k == QLatin1String("EU") || k == QLatin1String("AE") || k == QLatin1String("SA");
    };
    auto credsForMarket = [&](const Pricing::Market &m) -> QPair<QString, QString> {
        const QString k = accountKey(m);
        if (k == QLatin1String("AE"))
            return {c.tokenAe, c.sellerAe};
        if (k == QLatin1String("SA"))
            return {c.tokenSa, c.sellerSa};
        if (k == QLatin1String("EU"))
            return {c.tokenEu, c.sellerEu};
        return {c.tokenNa, c.sellerNa};
    };
    QList<Pricing::Market> enabled;
    bool completeCredentials = true;
    for (const auto &m : markets)
        if (m.enabled) {
            const auto [tok, sel] = credsForMarket(m);
            if (tok.isEmpty() || sel.isEmpty()) {
                completeCredentials = false;
                log(QString("%1: missing seller credentials; disabled for this retrieval").arg(m.country));
                continue;
            }
            enabled << m;
        }
    if (enabled.isEmpty()) {
        log("No enabled marketplace has credentials.");
        co_return;
    }

    // Build ordered listing markets (French metadata first; English fallback) BEFORE seeding cache so
    // cachedRows() also restores metadata-only fallback markets (FR/UK) in one pass.
    auto ordered = enabled;
    QSet<QString> enabledIds;
    for (const auto &m : enabled)
        enabledIds.insert(m.id);
    if ((filter.region.isEmpty() || filter.region == "Europe") && !c.tokenEu.isEmpty() &&
        !c.sellerEu.isEmpty()) {
        if (!enabledIds.contains("A13V1IB3VIYZZH"))
            ordered << Pricing::Market{"A13V1IB3VIYZZH", "FR", "EUR", "Europe", 1, false};
        if (!enabledIds.contains("A1F83G8C2ARO7P"))
            ordered << Pricing::Market{"A1F83G8C2ARO7P", "UK", "GBP", "Europe", -1, false};
    }
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto &a, const auto &b) {
        auto rank = [](const QString &cc) { return cc == "FR" ? 0 : (cc == "UK" || cc == "US" ? 1 : 2); };
        return rank(a.country) < rank(b.country);
    });

    QHash<QString, Pricing::Row> rows;
    for (const auto &r : cachedRows(ordered))
        rows[r.sku] = r;

    // One client per marketplace for the entire retrieval: retain token and connection pools.
    QHash<QString, std::shared_ptr<AmazonInventoryApi>> inventoryClients;
    auto clientFor = [&](const Pricing::Market &m) -> AmazonInventoryApi & {
        auto &client = inventoryClients[m.id];
        if (!client) {
            const auto [tok, sel] = credsForMarket(m);
            client =
                m_inventoryFactory
                    ? m_inventoryFactory(m)
                    : std::make_shared<AmazonInventoryApi>(c.client, c.secret, tok, sel, m.id);
            client->setReadCancellation(cancelled);
            client->setReadProgress(log);
        }
        return *client;
    };

    // -----------------------------------------------------------------------
    // Phase 1: Discover all SKUs (EU/MENA and NA regions concurrently; paced per region)
    // -----------------------------------------------------------------------
    int discoveryDone = 0;
    log("Discovering marketplace listings");
    QList<Pricing::Market> euDiscovery, naDiscovery;
    for (const auto &m : enabled)
        (isEuHost(m) ? euDiscovery : naDiscovery) << m;

    auto runDiscoveryRegion = [&](QList<Pricing::Market> regionMarkets) -> QCoro::Task<void> {
        if (regionMarkets.isEmpty())
            co_return;
        auto catalog = makeCatalog();
        for (const auto &m : regionMarkets) {
            if (*cancelled)
                co_return;
            report("Discovering listings", discoveryDone, enabled.size(), m.country);
            auto record = m_cache.read("discovery", m.id);
            QJsonArray listings;
            if (AmazonDataCache::fresh(record, 86400, now))
                listings = record.value("payload").toObject().value("listings").toArray();
            else {
                log("Discovering listings: " + m.country);
                QHash<QString, QString> asinMap;
                QList<AmazonCatalogApi::StoreItem> all;
                co_await catalog->fetchAllSkusViaReport(m.id, &asinMap, nullptr, nullptr, &all, cancelled);
                if (*cancelled)
                    co_return;
                for (const auto &item : all)
                    listings.append(QJsonObject{{"sku", item.sku}, {"asin", item.asin}});
                if (!all.isEmpty()) {
                    QString error;
                    if (!m_cache.write("discovery", m.id, {{"listings", listings}},
                                       QDateTime::currentSecsSinceEpoch(), &error))
                        log(error);
                } else
                    log(m.country + ": listing discovery returned no data; retained cached SKU hints.");
            }
            for (const auto &v : listings) {
                const auto o = v.toObject();
                const QString sku = o.value("sku").toString();
                if (sku.isEmpty())
                    continue;
                auto &row = rows[sku];
                row.sku = sku;
                if (row.asin.isEmpty())
                    row.asin = o.value("asin").toString();
            }
            ++discoveryDone;
            report("Discovering listings", discoveryDone, enabled.size(), m.country);
        }
    };
    {
        std::vector<QCoro::Task<void>> discoveryTasks;
        if (!euDiscovery.isEmpty())
            discoveryTasks.push_back(runDiscoveryRegion(euDiscovery));
        if (!naDiscovery.isEmpty())
            discoveryTasks.push_back(runDiscoveryRegion(naDiscovery));
        co_await AmazonRead::runAll(std::move(discoveryTasks));
    }
    if (*cancelled)
        co_return;

    // -----------------------------------------------------------------------
    // Phase 2: Listing prices and metadata (20-SKU × multi-marketplace batches,
    //          EU and NA concurrently, checking in-memory cache first)
    // -----------------------------------------------------------------------
    QStringList candidates;
    for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
        if (!it.key().contains(filter.sku, Qt::CaseInsensitive))
            continue;
        if (!filtering.mayMatchMetadata(it.value()))
            continue;
        candidates << it.key();
    }
    candidates.sort();

    QHash<QString, QList<Pricing::Market>> orderedByAccount;
    const QStringList accountOrder = {
        QStringLiteral("EU"), QStringLiteral("AE"), QStringLiteral("SA"), QStringLiteral("NA")
    };
    for (const auto &m : ordered)
        orderedByAccount[accountKey(m)] << m;

    auto isListingFresh = [now](const Pricing::Row &row, const QString &mpId) {
        const auto it = row.listings.constFind(mpId);
        return it != row.listings.constEnd() && it->fetched > 0 && it->fetched <= now &&
               (now - it->fetched) < 3600;
    };

    QHash<QString, QStringList> missingSkusByAccount;
    QSet<QString> alreadyCompleteSkus;
    for (const QString &sku : candidates) {
        const auto &row = rows[sku];
        bool anyNeeded = false;
        for (const QString &acct : accountOrder) {
            const auto &acctMarkets = orderedByAccount.value(acct);
            if (acctMarkets.isEmpty())
                continue;
            bool needAcct = false;
            for (const auto &m : acctMarkets) {
                if (!m.enabled && m.country != "FR" && !row.titleFr.isEmpty())
                    continue;
                if (!isListingFresh(row, m.id)) {
                    needAcct = true;
                    break;
                }
            }
            if (needAcct) {
                missingSkusByAccount[acct] << sku;
                anyNeeded = true;
            }
        }
        if (!anyNeeded)
            alreadyCompleteSkus.insert(sku);
    }

    log(QString("Reading listing prices and metadata for %1 candidate SKUs (%2 cached; fetching %3 EU, %4 AE, %5 SA, %6 NA in 20-SKU batches)")
            .arg(candidates.size())
            .arg(alreadyCompleteSkus.size())
            .arg(missingSkusByAccount.value(QStringLiteral("EU")).size())
            .arg(missingSkusByAccount.value(QStringLiteral("AE")).size())
            .arg(missingSkusByAccount.value(QStringLiteral("SA")).size())
            .arg(missingSkusByAccount.value(QStringLiteral("NA")).size()));

    for (const QString &sku : candidates) {
        if (alreadyCompleteSkus.contains(sku))
            onRow(rows[sku]);
    }

    int totalListingBatches = 0;
    for (const QString &acct : accountOrder)
        totalListingBatches += (missingSkusByAccount.value(acct).size() + 19) / 20;
    int listingBatchesDone = 0;

    auto fetchRegionListings = [&](QString regionLabel, QList<Pricing::Market> regionMarkets,
                                   QStringList skusToFetch) -> QCoro::Task<void> {
        if (regionMarkets.isEmpty() || skusToFetch.isEmpty())
            co_return;
        auto prices = makePricing();
        QStringList mpIds;
        for (const auto &m : regionMarkets)
            mpIds << m.id;

        const int totalRegionBatches = (skusToFetch.size() + 19) / 20;
        for (int start = 0; start < skusToFetch.size(); start += 20) {
            if (*cancelled)
                co_return;
            const QStringList batch = skusToFetch.mid(start, 20);
            const int batchNum = start / 20 + 1;
            report("Listings", listingBatchesDone, totalListingBatches,
                   QString("%1 batch %2/%3 (%4 SKUs)")
                       .arg(regionLabel)
                       .arg(batchNum)
                       .arg(totalRegionBatches)
                       .arg(batch.size()));

            QHash<QString, QHash<QString, AmazonPricingApi::BatchListingResult>> batchResults;
            co_await prices->fetchListingsBatch(mpIds, batch, &batchResults, cancelled, log);
            if (*cancelled)
                co_return;

            const qint64 fetchedUtc = QDateTime::currentSecsSinceEpoch();
            for (const QString &sku : batch) {
                const auto skuIt = batchResults.constFind(sku);
                if (skuIt == batchResults.constEnd())
                    continue;
                auto &row = rows[sku];
                for (const auto &m : regionMarkets) {
                    if (isListingFresh(row, m.id))
                        continue;
                    const auto mpIt = skuIt->constFind(m.id);
                    if (mpIt == skuIt->constEnd())
                        continue;
                    const auto &res = mpIt.value();
                    const QString key = AmazonDataCache::listingKey(m.id, sku);
                    const QJsonObject payload{{"sku", sku},
                                              {"marketplace", m.id},
                                              {"price", res.price},
                                              {"exists", res.exists},
                                              {"body", res.body}};
                    QString error;
                    if (!m_cache.write("listing", key, payload, fetchedUtc, &error))
                        log(error);
                    auto listing = Pricing::parseListing(res.body, m.id, res.price, res.exists);
                    listing.fetched = fetchedUtc;
                    Pricing::applyListing(row, m, listing);
                }
                onRow(row);
            }
            ++listingBatchesDone;
            report("Listings", listingBatchesDone, totalListingBatches,
                   QString("%1 batch %2/%3 complete").arg(regionLabel).arg(batchNum).arg(totalRegionBatches));
        }
    };

    {
        std::vector<QCoro::Task<void>> listingTasks;
        for (const QString &acct : accountOrder) {
            const QStringList skus = missingSkusByAccount.value(acct);
            if (!skus.isEmpty())
                listingTasks.push_back(fetchRegionListings(acct, orderedByAccount.value(acct), skus));
        }
        co_await AmazonRead::runAll(std::move(listingTasks));
    }
    if (*cancelled)
        co_return;

    // -----------------------------------------------------------------------
    // Phase 3: FBA Inventory (EU and NA pools concurrently; skip confirmed-absent SKUs)
    // -----------------------------------------------------------------------
    QStringList eligible;
    for (const QString &sku : candidates)
        if (filtering.accepts(rows[sku], enabled, true))
            eligible << sku;

    // Mainland EU shares one pool; GB and American marketplaces stay separate.
    QHash<QString, Pricing::Market> pools;
    for (const auto &m : enabled)
        pools[m.continent == "Europe" && m.country != "UK" ? "eu-mainland" : m.id] = m;

    auto skuNeededInPool = [&](const Pricing::Row &row, const QString &poolKey) {
        for (const auto &m : enabled) {
            const QString p = m.continent == "Europe" && m.country != "UK" ? "eu-mainland" : m.id;
            if (p != poolKey)
                continue;
            const auto l = row.listings.value(m.id);
            if (l.exists || l.fetched == 0)
                return true;
        }
        return false;
    };

    QHash<QString, QHash<QString, int>> quantities;
    int poolsDone = 0;
    log(QString("Reading inventory for %1 matching SKUs in %2 stock pools")
            .arg(eligible.size())
            .arg(pools.size()));

    QStringList euPools, naPools;
    for (auto it = pools.cbegin(); it != pools.cend(); ++it)
        (isEuHost(it.value()) ? euPools : naPools) << it.key();

    auto runInventoryPools = [&](QStringList poolKeys) -> QCoro::Task<void> {
        for (const QString &poolKey : poolKeys) {
            if (*cancelled)
                co_return;
            const auto m = pools.value(poolKey);
            auto &inventory = clientFor(m);
            QStringList missing;
            int cachedCount = 0;
            int neededCount = 0;
            for (const auto &sku : eligible) {
                if (!skuNeededInPool(rows[sku], poolKey))
                    continue;
                ++neededCount;
                const auto key = AmazonDataCache::listingKey(poolKey, sku);
                const auto record = m_cache.read("inventory", key);
                if (AmazonDataCache::fresh(record, 86400, now)) {
                    quantities[poolKey][sku] = record.value("payload").toObject().value("available").toInt(-1);
                    ++cachedCount;
                } else
                    missing << sku;
            }
            log(QString("Inventory %1: %2 cached, %3 missing/expired (of %4 listed)")
                    .arg(m.country)
                    .arg(cachedCount)
                    .arg(missing.size())
                    .arg(neededCount));
            // Check Cancel and persist completed observations after every batch, not after the entire pool.
            for (int start = 0; start < missing.size(); start += 50) {
                if (*cancelled)
                    co_return;
                report("Inventory", poolsDone * eligible.size() + cachedCount + start,
                       pools.size() * eligible.size(),
                       m.country + QString(" · batch %1/%2").arg(start / 50 + 1).arg((missing.size() + 49) / 50));
                const QStringList batch = missing.mid(start, 50);
                QList<AmazonInventoryApi::InventorySummary> inventoryRows;
                co_await inventory.fetchFbaInventory(batch, &inventoryRows, log);
                for (const auto &r : inventoryRows) {
                    quantities[poolKey][r.sku] = r.available;
                    QString error;
                    if (!m_cache.write("inventory", AmazonDataCache::listingKey(poolKey, r.sku),
                                       {{"available", r.available}, {"inbound", r.inbound}, {"asin", r.asin}},
                                       QDateTime::currentSecsSinceEpoch(), &error))
                        log(error);
                }
                if (*cancelled)
                    co_return;
                if (!inventory.lastError().isEmpty()) {
                    log(m.country + ": " + inventory.lastError());
                    break; // don't repeat a failed pool request for every remaining batch
                }
            }
            ++poolsDone;
        }
    };

    {
        std::vector<QCoro::Task<void>> invTasks;
        if (!euPools.isEmpty())
            invTasks.push_back(runInventoryPools(euPools));
        if (!naPools.isEmpty())
            invTasks.push_back(runInventoryPools(naPools));
        co_await AmazonRead::runAll(std::move(invTasks));
    }
    if (*cancelled)
        co_return;

    // -----------------------------------------------------------------------
    // Phase 4: 90-day Sales
    //   - Uses cached regional sales90Report snapshot first (1 file/region)
    //   - Uses bulk 3×30-day Orders Reports when missing checks > threshold
    //   - Falls back to per-SKU orderMetrics for small filtered sets (<= threshold)
    // -----------------------------------------------------------------------
    int salesDone = 0, cachedSales = 0, requestedSales = 0, failedSales = 0;
    const int salesTotal = eligible.size() * enabled.size();

    // salesByMpSku[mpId][sku] = units (>= 0 when known; absent if failed/unknown)
    QHash<QString, QHash<QString, int>> salesByMpSku;
    QSet<QString> mpCompleteFromReport;

    // Each Seller Central account (EU, AE, SA, NA) runs its own bulk orders report pass.
    auto salesRegionKey = [&](const Pricing::Market &m) {
        const QString k = accountKey(m);
        if (k == QLatin1String("EU"))
            return QStringLiteral("Europe");
        if (k == QLatin1String("NA"))
            return QStringLiteral("North America");
        return k; // "AE" or "SA"
    };

    QHash<QString, QList<Pricing::Market>> regionEnabled;
    for (const auto &m : enabled)
        regionEnabled[salesRegionKey(m)].append(m);

    // Check fresh bulk regional sales report caches first.
    for (auto it = regionEnabled.cbegin(); it != regionEnabled.cend(); ++it) {
        const QString &regionName = it.key();
        const auto record = m_cache.read("sales90Report", regionName);
        if (!AmazonDataCache::fresh(record, 86400, now))
            continue;
        const auto payload = record.value("payload").toObject();
        QSet<QString> coveredMps;
        for (const auto &v : payload.value("marketplaces").toArray())
            coveredMps.insert(v.toString());
        const auto countsObj = payload.value("counts").toObject();
        for (const auto &m : it.value()) {
            if (!coveredMps.contains(m.id))
                continue;
            mpCompleteFromReport.insert(m.id);
            const auto skuMap = countsObj.value(m.id).toObject();
            auto &dest = salesByMpSku[m.id];
            for (auto sit = skuMap.constBegin(); sit != skuMap.constEnd(); ++sit)
                dest.insert(sit.key(), sit.value().toInt(0));
        }
    }

    // Count missing checks per region (checking per-SKU sales90 cache when no bulk report covers mp).
    QHash<QString, QList<QPair<QString, Pricing::Market>>> missingSalesByRegion;
    for (const QString &sku : eligible) {
        const auto &row = rows[sku];
        for (const auto &m : enabled) {
            if (!row.listings.value(m.id).exists && row.listings.value(m.id).fetched > 0) {
                ++salesDone;
                continue;
            }
            if (mpCompleteFromReport.contains(m.id)) {
                ++cachedSales;
                ++salesDone;
                continue;
            }
            const auto key = AmazonDataCache::listingKey(m.id, sku);
            const auto record = m_cache.read("sales90", key);
            if (AmazonDataCache::fresh(record, 86400, now)) {
                const int u = record.value("payload").toObject().value("units").toInt(-1);
                if (u >= 0) {
                    salesByMpSku[m.id][sku] = u;
                    ++cachedSales;
                    ++salesDone;
                    continue;
                }
            }
            missingSalesByRegion[salesRegionKey(m)].append({sku, m});
        }
    }

    log(QString("Reading 90-day sales for %1 SKUs across %2 marketplaces (%3 cached, %4 checks remaining)")
            .arg(eligible.size())
            .arg(enabled.size())
            .arg(cachedSales)
            .arg(salesTotal - salesDone));

    auto runRegionSales = [&](QString regionName) -> QCoro::Task<void> {
        const auto missingList = missingSalesByRegion.value(regionName);
        if (missingList.isEmpty())
            co_return;

        if (missingList.size() > m_bulkSalesReportThreshold) {
            // Bulk path: 3 × 30-day GET_FLAT_FILE_ALL_ORDERS_DATA_BY_ORDER_DATE_GENERAL reports
            // covering every enabled marketplace in this region simultaneously.
            QStringList mpIds;
            for (const auto &m : regionEnabled.value(regionName))
                mpIds << m.id;
            log(QString("90-day sales (%1): fetching 3 × 30-day bulk order reports for %2 marketplaces (%3 checks)")
                    .arg(regionName)
                    .arg(mpIds.size())
                    .arg(missingList.size()));

            auto catalog = makeCatalog();
            const QDateTime endDt = QDateTime::fromSecsSinceEpoch(QDateTime::currentSecsSinceEpoch(), QTimeZone::UTC);
            const QDateTime startDt = endDt.addDays(-90);
            QHash<QString, QHash<QString, int>> regionTotals;
            for (const QString &mpId : mpIds)
                regionTotals.insert(mpId, {});

            bool allSlicesOk = true;
            for (int slice = 0; slice < 3; ++slice) {
                if (*cancelled)
                    co_return;
                const QDateTime sliceFrom = startDt.addDays(slice * 30);
                const QDateTime sliceTo = (slice == 2) ? endDt : startDt.addDays((slice + 1) * 30);
                const QString sliceDetail =
                    QString("%1 orders report %2/3 (%3 → %4)")
                        .arg(regionName)
                        .arg(slice + 1)
                        .arg(sliceFrom.date().toString(Qt::ISODate), sliceTo.date().toString(Qt::ISODate));
                report("90-day sales", salesDone, salesTotal, sliceDetail);
                log(sliceDetail);

                QHash<QString, QHash<QString, int>> sliceCounts;
                co_await catalog->fetchSalesReportBySku(
                    mpIds, sliceFrom, sliceTo, &sliceCounts, cancelled,
                    [&](const QString &msg) {
                        report("90-day sales", salesDone, salesTotal, sliceDetail + " — " + msg);
                    });
                if (*cancelled)
                    co_return;
                ++requestedSales;
                bool sliceOk = catalog->lastError().isEmpty();
                for (const QString &mpId : mpIds)
                    sliceOk = sliceOk && sliceCounts.contains(mpId);
                if (!sliceOk) {
                    allSlicesOk = false;
                    log(QString("90-day sales (%1) report %2/3 failed: %3")
                            .arg(regionName)
                            .arg(slice + 1)
                            .arg(catalog->lastError()));
                    break;
                }
                for (const QString &mpId : mpIds) {
                    const auto &mpMap = sliceCounts[mpId];
                    auto &dest = regionTotals[mpId];
                    for (auto sit = mpMap.constBegin(); sit != mpMap.constEnd(); ++sit)
                        dest[sit.key()] += sit.value();
                }
            }

            if (allSlicesOk) {
                // Merge into any still-fresh regional cache so running Middle East alone
                // then Europe alone (or vice versa) preserves both marketplace subsets.
                QSet<QString> mergedMpSet;
                QJsonObject countsObj;
                const auto existingRec = m_cache.read("sales90Report", regionName);
                if (AmazonDataCache::fresh(existingRec, 86400, now)) {
                    const auto existingPayload = existingRec.value("payload").toObject();
                    for (const auto &v : existingPayload.value("marketplaces").toArray())
                        mergedMpSet.insert(v.toString());
                    countsObj = existingPayload.value("counts").toObject();
                }
                for (const QString &mpId : mpIds) {
                    mergedMpSet.insert(mpId);
                    mpCompleteFromReport.insert(mpId);
                    salesByMpSku[mpId] = regionTotals[mpId];
                    QJsonObject skuObj;
                    for (auto sit = regionTotals[mpId].constBegin(); sit != regionTotals[mpId].constEnd(); ++sit)
                        if (sit.value() > 0)
                            skuObj.insert(sit.key(), sit.value());
                    countsObj.insert(mpId, skuObj);
                }
                QStringList mergedMps = mergedMpSet.values();
                mergedMps.sort();
                QString error;
                if (!m_cache.write("sales90Report", regionName,
                                   {{"marketplaces", QJsonArray::fromStringList(mergedMps)},
                                    {"days", 90},
                                    {"counts", countsObj}},
                                   QDateTime::currentSecsSinceEpoch(), &error))
                    log(error);
                salesDone += missingList.size();
                report("90-day sales", salesDone, salesTotal,
                       QString("%1 bulk 90-day sales complete").arg(regionName));
            } else {
                failedSales += missingList.size();
                salesDone += missingList.size();
                report("90-day sales", salesDone, salesTotal,
                       QString("%1 bulk 90-day sales unavailable").arg(regionName));
            }
            co_return;
        }

        // Small filtered set (<= threshold): use direct per-SKU orderMetrics calls.
        for (const auto &[sku, m] : missingList) {
            if (*cancelled)
                co_return;
            report("90-day sales", salesDone, salesTotal, sku + " / " + m.country);
            ++requestedSales;
            int units = -1;
            auto &inventory = clientFor(m);
            const QStringList oneMarketplace{m.id};
            co_await inventory.fetchSalesUnits(sku, 90, oneMarketplace, &units);
            if (*cancelled)
                co_return;
            ++salesDone;
            if (units >= 0) {
                salesByMpSku[m.id][sku] = units;
                QString error;
                if (!m_cache.write("sales90", AmazonDataCache::listingKey(m.id, sku),
                                   {{"units", units}, {"days", 90}, {"metric", "orderUnits"}},
                                   QDateTime::currentSecsSinceEpoch(), &error))
                    log(error);
            } else {
                ++failedSales;
                log(sku + " / " + m.country + ": sales unavailable; " + inventory.lastError());
            }
            report("90-day sales", salesDone, salesTotal, sku + " / " + m.country);
        }
    };

    {
        std::vector<QCoro::Task<void>> salesTasks;
        for (auto it = missingSalesByRegion.cbegin(); it != missingSalesByRegion.cend(); ++it)
            if (!it.value().isEmpty())
                salesTasks.push_back(runRegionSales(it.key()));
        co_await AmazonRead::runAll(std::move(salesTasks));
    }
    if (*cancelled)
        co_return;

    // -----------------------------------------------------------------------
    // Phase 5: Bounded concurrent thumbnail downloads (up to 6 in flight)
    // -----------------------------------------------------------------------
    QList<QPair<QString, QString>> imagesToFetch;
    for (const QString &sku : eligible) {
        const auto &row = rows[sku];
        if (!row.imagePath.isEmpty())
            continue;
        for (const auto &m : ordered) {
            if (!row.listings.value(m.id).imageUrl.isEmpty()) {
                imagesToFetch.append({sku, row.listings.value(m.id).imageUrl});
                break;
            }
        }
    }

    if (!imagesToFetch.isEmpty()) {
        QNetworkAccessManager images;
        images.setTransferTimeout(30000);
        const QString imageDir = m_cache.root().filePath("images");
        QDir().mkpath(imageDir);
        int nextImageIdx = 0;
        int imagesDone = 0;
        const int totalImages = imagesToFetch.size();

        auto imageWorker = [&]() -> QCoro::Task<void> {
            while (!*cancelled) {
                const int idx = nextImageIdx++;
                if (idx >= totalImages)
                    co_return;
                const auto [sku, url] = imagesToFetch[idx];
                const QString file = QDir(imageDir).filePath(
                    QString::fromLatin1(
                        QCryptographicHash::hash(url.toUtf8(), QCryptographicHash::Sha256).toHex()) +
                    ".png");
                if (QFile::exists(file)) {
                    rows[sku].imagePath = file;
                    ++imagesDone;
                    continue;
                }
                report("Thumbnails", imagesDone, totalImages, sku);
                auto *reply = images.get(QNetworkRequest(QUrl(url)));
                co_await AmazonRead::wait(reply, cancelled);
                const QByteArray bytes = reply->readAll();
                const bool ok = reply->error() == QNetworkReply::NoError;
                reply->deleteLater();
                if (*cancelled)
                    co_return;
                QImage image;
                if (ok && image.loadFromData(bytes)) {
                    QSaveFile output(file);
                    if (output.open(QIODevice::WriteOnly) &&
                        image.scaled(80, 80, Qt::KeepAspectRatio, Qt::SmoothTransformation)
                            .save(&output, "PNG") &&
                        output.commit())
                        rows[sku].imagePath = file;
                }
                ++imagesDone;
            }
        };

        std::vector<QCoro::Task<void>> imageWorkers;
        const int workerCount = qMin(6, totalImages);
        for (int w = 0; w < workerCount; ++w)
            imageWorkers.push_back(imageWorker());
        co_await AmazonRead::runAll(std::move(imageWorkers));
        if (*cancelled)
            co_return;
    }

    // -----------------------------------------------------------------------
    // Finalize row stats (sales90 + available stock + rowStats cache)
    // -----------------------------------------------------------------------
    QJsonArray scope;
    for (const auto &m : markets)
        if (m.enabled)
            scope.append(m.id);
    const qint64 statsUtc = QDateTime::currentSecsSinceEpoch();

    for (const QString &sku : eligible) {
        if (*cancelled)
            co_return;
        auto &row = rows[sku];
        int total = 0;
        bool complete = completeCredentials;
        for (const auto &m : enabled) {
            if (!row.listings.value(m.id).exists && row.listings.value(m.id).fetched > 0)
                continue;
            const auto mpIt = salesByMpSku.constFind(m.id);
            if (mpIt != salesByMpSku.constEnd() && mpIt->contains(sku)) {
                total += mpIt->value(sku);
            } else if (mpCompleteFromReport.contains(m.id)) {
                // Bulk report succeeded for this marketplace; absence means 0 units ordered.
            } else {
                complete = false;
            }
        }
        row.sales90 = complete ? total : -1;

        row.available = 0;
        bool stockComplete = completeCredentials;
        for (auto it = pools.cbegin(); it != pools.cend(); ++it) {
            if (!skuNeededInPool(row, it.key()))
                continue;
            const int n = quantities.value(it.key()).value(sku, -1);
            if (n < 0)
                stockComplete = false;
            else
                row.available += n;
        }
        if (!stockComplete)
            row.available = -1;

        QString error;
        if (!m_cache.write("rowStats", sku,
                           {{"sales90", row.sales90},
                            {"available", row.available},
                            {"scope", scope},
                            {"imagePath", row.imagePath}},
                           statsUtc, &error))
            log(error);
        onRow(row);
    }
    report("Complete", salesTotal, salesTotal,
           QString("%1 SKUs; %2 cached sales, %3 requests, %4 unavailable")
               .arg(eligible.size())
               .arg(cachedSales)
               .arg(requestedSales)
               .arg(failedSales));
    log(QString("Retrieval complete: %1 SKUs, %2 cached sales, %3 sales requests, %4 unavailable. Unknown "
                "values remain blank.")
            .arg(eligible.size())
            .arg(cachedSales)
            .arg(requestedSales)
            .arg(failedSales));
}

QString AmazonPricingRepository::describeUpdate(const Update &u) {
    const auto *market = AmazonMarketplace::forMarketplaceId(u.marketplace);
    return QString("SKU %1 | %2 [%3] | %4 → %5 %6 | %7")
        .arg(u.sku, market ? market->countryCode() : u.marketplace, u.marketplace,
             QString::number(u.before, 'f', 2), QString::number(u.after, 'f', 2), u.currency,
             u.after > u.before ? "INCREASE" : "DECREASE");
}

QCoro::Task<void> AmazonPricingRepository::update(QList<Update> updates, std::shared_ptr<bool> cancelled,
                                                  Log log,
                                                  std::function<void(const Update &, bool)> onResult) {
    // Preserve a timestamped audit independently of the dialog's lifetime.
    const QString folder = "pricing-update-logs";
    const QString filename = QDateTime::currentDateTimeUtc().toString("yyyyMMddTHHmmsszzzZ") + "_" +
                             QUuid::createUuid().toString(QUuid::WithoutBraces) + ".log";
    QFile audit(m_working.filePath(folder + "/" + filename));
    bool saving = m_working.mkpath(folder) && audit.open(QIODevice::WriteOnly | QIODevice::Text);
    auto record = [&](const QString &message) {
        // Keep every entry on one line even when a SKU or API error contains newlines.
        QString clean = message;
        clean.replace('\r', "\\r").replace('\n', "\\n");
        const QString line = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs) + " | " + clean;
        if (saving) {
            const auto bytes = (line + "\n").toUtf8();
            if (audit.write(bytes) != bytes.size() || !audit.flush()) {
                saving = false;
                log("WARNING: Could not save the audit log. Use Copy log before closing.");
            }
        }
        log(line);
    };
    record(saving ? "Audit log: " + audit.fileName()
                  : "WARNING: Could not create the audit log. Use Copy log before closing.");
    record(QString("Planned: %1 SKU/country changes. Only the entries below will be considered. "
                   "Cancel stops further work; sent changes cannot be undone.")
               .arg(updates.size()));
    for (int i = 0; i < updates.size(); ++i)
        record(
            QString("PLANNED [%1/%2] | %3").arg(i + 1).arg(updates.size()).arg(describeUpdate(updates[i])));

    const auto &c = m_credentials;
    auto prices = m_pricingFactory ? m_pricingFactory()
                                   : std::make_shared<AmazonPricingApi>(c.client, c.secret, c.tokenEu,
                                                                        c.tokenNa, c.sellerEu, c.sellerNa);
    if (!m_pricingFactory)
        prices->setMiddleEastCredentials(c.tokenAe, c.sellerAe, c.tokenSa, c.sellerSa);
    int submitted = 0, skipped = 0, failed = 0, processed = 0;
    for (const auto &u : updates) {
        if (*cancelled)
            break;
        const QString detail =
            QString("[%1/%2] | %3").arg(processed + 1).arg(updates.size()).arg(describeUpdate(u));
        record("VERIFYING " + detail);
        double current = -1;
        bool exists = false;
        QString type;
        QJsonObject body;
        co_await prices->fetchListingPrice(u.marketplace, u.sku, &current, &exists, &type, nullptr, nullptr,
                                           &body, cancelled);
        if (*cancelled)
            break;
        QString reason;
        if (!prices->lastError().isEmpty())
            reason = "live price verification failed: " + prices->lastError();
        else if (!exists)
            reason = "listing does not exist";
        else if (!Pricing::validPrice(current))
            reason = "current seller price unavailable (no reference/list price fallback)";
        else if (std::abs(Pricing::rounded(current) - u.before) > 0.005)
            reason =
                QString("baseline changed; expected %1 %3, live %2 %3. Retrieve again.")
                    .arg(QString::number(u.before, 'f', 2), QString::number(current, 'f', 2), u.currency);
        else if (type.isEmpty())
            reason = "product type unavailable";
        const auto offers = body.value("attributes").toObject().value("purchasable_offer").toArray();
        if (reason.isEmpty() && offers.isEmpty())
            reason = "seller offer unavailable";
        if (!reason.isEmpty()) {
            ++skipped;
            ++processed;
            record("SKIPPED " + detail + " | No update sent: " + reason);
            onResult(u, false);
            continue;
        }
        record("SUBMITTING " + detail + " | Current price verified; sending price update.");
        // Let the dialog paint the before/after line and process an already queued Cancel.
        co_await AmazonRead::delay(1, cancelled);
        if (*cancelled)
            break;
        bool success = false;
        co_await prices->patchListingPrice(u.marketplace, u.sku, type, u.currency, u.after, &success, offers,
                                           cancelled);
        if (!success && prices->lastError() == "Cancelled before submission")
            break;
        ++processed;
        if (success) {
            ++submitted;
            QString error;
            const QString cacheKey = AmazonDataCache::listingKey(u.marketplace, u.sku);
            const double updatedPrice = Pricing::rounded(u.after);
            const QJsonObject payload{{"sku", u.sku},
                                      {"marketplace", u.marketplace},
                                      {"price", updatedPrice},
                                      {"exists", true},
                                      {"body", withUpdatedListingPrice(body, u.marketplace, updatedPrice)}};
            // Invalidate first so write() replaces any newer timestamp with an expired observation
            // (fetchedUtc = 1): the UI/cache immediately reflects the submitted price, while the next
            // "Retrieve data" still re-fetches live from Amazon to verify propagation.
            if (!m_cache.invalidate("listing", cacheKey, &error) ||
                !m_cache.write("listing", cacheKey, payload, 1, &error))
                record("CACHE WARNING " + detail + " | " + error);
            record("SUBMITTED " + detail +
                   " | Accepted by Amazon; awaiting propagation, not yet verified live.");
        } else {
            ++failed;
            record("FAILED / UNCONFIRMED " + detail + " | " + prices->lastError() +
                   " | Check the live price before retrying; a sent change may have reached Amazon.");
        }
        onResult(u, success);
    }
    for (int i = processed; i < updates.size(); ++i)
        record("CANCELLED | " + describeUpdate(updates[i]) + " | No update sent.");
    record(QString("SUMMARY | %1 | Planned: %2; submitted: %3; skipped: %4; failed/unconfirmed: %5; "
                   "cancelled/not sent: %6. Submitted changes still require live verification.")
               .arg(*cancelled ? "Cancelled" : "Finished")
               .arg(updates.size())
               .arg(submitted)
               .arg(skipped)
               .arg(failed)
               .arg(updates.size() - processed));
}
