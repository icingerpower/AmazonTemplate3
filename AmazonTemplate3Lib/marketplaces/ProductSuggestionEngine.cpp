#pragma GCC optimize("O1")
#include "ProductSuggestionEngine.h"

#include "../TreeBrandCategories.h"
#include "../apis/AmazonCatalogApi.h"
#include "../apis/AmazonPricingApi.h"
#include "../pricing/AmazonDataCache.h"
#include "AmazonMarketplace.h"
#include "secrets/CredentialManager.h"

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QTimeZone>
#include <algorithm>

namespace {

struct MpPriorityEntry {
    QString marketplaceId;
    QString countryCode;
};

// Fixed marketplace priority when merging catalog attributes so sibling SKUs
// of the same product get consistent color/size language (FR first as the home
// FBA catalog, then GB/UK English, then DE and other EU/NA markets).
const QList<MpPriorityEntry> &orderedCatalogMarketplaces()
{
    static const QList<MpPriorityEntry> kList = {
        {QStringLiteral("A13V1IB3VIYZZH"), QStringLiteral("FR")},
        {QStringLiteral("A1F83G8C2ARO7P"), QStringLiteral("GB")},
        {QStringLiteral("A1PA6795UKMFR9"), QStringLiteral("DE")},
        {QStringLiteral("APJ6JRA9NG5V4"),  QStringLiteral("IT")},
        {QStringLiteral("A1RKKUPIHCS9HS"), QStringLiteral("ES")},
        {QStringLiteral("A1805IZSGTT6HS"), QStringLiteral("NL")},
        {QStringLiteral("AMEN7PMS3EDWL"),  QStringLiteral("BE")},
        {QStringLiteral("A1C3SOZRARQ6R3"), QStringLiteral("PL")},
        {QStringLiteral("A2NODRKZP88ZB9"), QStringLiteral("SE")},
        {QStringLiteral("ATVPDKIKX0DER"),  QStringLiteral("US")},
        {QStringLiteral("A2EUQ1WTGCTBG2"), QStringLiteral("CA")},
        {QStringLiteral("A39IBJ37TRP1C6"), QStringLiteral("AU")},
    };
    return kList;
}

int marketplacePriorityRank(const QString &mpId)
{
    const auto &list = orderedCatalogMarketplaces();
    for (int i = 0; i < list.size(); ++i) {
        if (list[i].marketplaceId == mpId)
            return i;
    }
    return list.size();
}

QString countryForMarketplaceId(const QString &mpId)
{
    for (const auto &e : orderedCatalogMarketplaces()) {
        if (e.marketplaceId == mpId)
            return e.countryCode;
    }
    if (const auto *mp = AmazonMarketplace::forMarketplaceId(mpId))
        return mp->countryCode();
    return {};
}

QString lookupCredential(QSettings *settings, const QString &key)
{
    const QString fallback = settings ? settings->value(key).toString() : QString();
    return CredentialManager::lookup(QStringLiteral("AmazonTemplate3"), key, fallback);
}

QString accountIdentityFromSettings(QSettings *settings)
{
    if (!settings)
        return {};
    return settings->value(QStringLiteral("AmazonApi/eu/sellerId")).toString()
           + QLatin1Char('|')
           + settings->value(QStringLiteral("AmazonApi/na/sellerId")).toString();
}

} // namespace

// ---------------------------------------------------------------------------
// SkuCatalogMeta
// ---------------------------------------------------------------------------

void SkuCatalogMeta::applyTitle(const QString &title, const QString &langOrCountry)
{
    const QString trimmed = title.trimmed();
    if (trimmed.isEmpty())
        return;

    const QString tag = langOrCountry.trimmed().toUpper();
    if (tag.startsWith(QStringLiteral("EN"))
        || tag == QStringLiteral("GB")
        || tag == QStringLiteral("UK")
        || tag == QStringLiteral("US")
        || tag == QStringLiteral("CA")
        || tag == QStringLiteral("AU")
        || tag == QStringLiteral("IE")) {
        if (titleEn.isEmpty())
            titleEn = trimmed;
    } else if (tag.startsWith(QStringLiteral("FR"))
               || tag == QStringLiteral("BE")) {
        if (titleFr.isEmpty())
            titleFr = trimmed;
    } else if (titleOther.isEmpty()) {
        titleOther = trimmed;
    }
}

QString SkuCatalogMeta::bestTitle() const
{
    if (!titleEn.isEmpty())
        return titleEn;
    if (!titleFr.isEmpty())
        return titleFr;
    return titleOther;
}

// ---------------------------------------------------------------------------
// Metadata parsing & local cache loading
// ---------------------------------------------------------------------------

void ProductSuggestionEngine::applyListingJsonToMeta(const QJsonObject &body,
                                                     const QString &marketplaceId,
                                                     const QString &countryCode,
                                                     SkuCatalogMeta *meta)
{
    if (!meta || body.isEmpty())
        return;

    const QString cc = countryCode.isEmpty() ? countryForMarketplaceId(marketplaceId) : countryCode;

    // 1. summaries[]
    for (const QJsonValue &sv : body.value(QStringLiteral("summaries")).toArray()) {
        const QJsonObject s = sv.toObject();
        const QString sumMp = s.value(QStringLiteral("marketplaceId")).toString();
        if (!marketplaceId.isEmpty() && !sumMp.isEmpty() && sumMp != marketplaceId)
            continue;

        if (meta->productType.isEmpty()) {
            const QString pt = s.value(QStringLiteral("productType")).toString().trimmed();
            if (!pt.isEmpty())
                meta->productType = pt;
        }
        if (meta->asin.isEmpty()) {
            const QString asin = s.value(QStringLiteral("asin")).toString().trimmed();
            if (!asin.isEmpty())
                meta->asin = asin;
        }
        if (meta->imageUrl.isEmpty()) {
            const QString link = s.value(QStringLiteral("mainImage")).toObject()
                                     .value(QStringLiteral("link")).toString().trimmed();
            if (!link.isEmpty())
                meta->imageUrl = link;
        }
        const QString itemName = s.value(QStringLiteral("itemName")).toString().trimmed();
        if (!itemName.isEmpty())
            meta->applyTitle(itemName, cc);
    }

    // 2. attributes{}
    const QJsonObject attrs = body.value(QStringLiteral("attributes")).toObject();
    auto firstAttrStr = [&](const QString &key) -> QString {
        for (const QJsonValue &v : attrs.value(key).toArray()) {
            const QJsonObject o = v.toObject();
            const QString mp = o.value(QStringLiteral("marketplace_id")).toString();
            if (!marketplaceId.isEmpty() && !mp.isEmpty() && mp != marketplaceId)
                continue;
            const QString val = o.value(QStringLiteral("value")).toVariant().toString().trimmed();
            if (!val.isEmpty())
                return val;
        }
        return {};
    };

    if (firstAttrStr(QStringLiteral("parentage_level"))
            .compare(QStringLiteral("parent"), Qt::CaseInsensitive) == 0) {
        meta->isParent = true;
    }

    // Parent SKU relationship (check both singular and plural SP-API attribute keys)
    if (meta->parentSku.isEmpty()) {
        for (const QString &relKey : {QStringLiteral("child_parent_sku_relationship"),
                                      QStringLiteral("child_parent_sku_relationships")}) {
            for (const QJsonValue &rv : attrs.value(relKey).toArray()) {
                const QJsonObject ro = rv.toObject();
                const QString mp = ro.value(QStringLiteral("marketplace_id")).toString();
                if (!marketplaceId.isEmpty() && !mp.isEmpty() && mp != marketplaceId)
                    continue;
                const QString pSku = ro.value(QStringLiteral("parent_sku")).toString().trimmed();
                if (!pSku.isEmpty() && !AmazonCatalogApi::isRefurbishedSku(pSku)) {
                    meta->parentSku = pSku;
                    break;
                }
            }
            if (!meta->parentSku.isEmpty())
                break;
        }
    }

    // Localized item_name entries
    for (const QJsonValue &iv : attrs.value(QStringLiteral("item_name")).toArray()) {
        const QJsonObject io = iv.toObject();
        const QString val = io.value(QStringLiteral("value")).toString().trimmed();
        const QString lang = io.value(QStringLiteral("language_tag")).toString().trimmed();
        if (!val.isEmpty())
            meta->applyTitle(val, lang.isEmpty() ? cc : lang);
    }

    // Color
    if (meta->color.isEmpty()) {
        QString c = firstAttrStr(QStringLiteral("color_name"));
        if (c.isEmpty())
            c = firstAttrStr(QStringLiteral("color"));
        if (!c.isEmpty())
            meta->color = c;
    }

    // Size (flat attributes first, then composite apparel/footwear/shapewear_size)
    if (meta->size.isEmpty()) {
        QString sz = firstAttrStr(QStringLiteral("size"));
        if (sz.isEmpty())
            sz = firstAttrStr(QStringLiteral("size_name"));
        if (sz.isEmpty()) {
            static const QRegularExpression numericPrefixRe(QStringLiteral("^numeric_"));
            for (const QString &compKey : {QStringLiteral("apparel_size"),
                                           QStringLiteral("footwear_size"),
                                           QStringLiteral("shapewear_size")}) {
                for (const QJsonValue &cv : attrs.value(compKey).toArray()) {
                    const QJsonObject co = cv.toObject();
                    const QString mp = co.value(QStringLiteral("marketplace_id")).toString();
                    if (!marketplaceId.isEmpty() && !mp.isEmpty() && mp != marketplaceId)
                        continue;
                    QString compSz = co.value(QStringLiteral("size")).toVariant().toString().trimmed();
                    compSz.remove(numericPrefixRe);
                    compSz.replace(QStringLiteral("_point_"), QStringLiteral("."));
                    if (!compSz.isEmpty()) {
                        sz = compSz;
                        break;
                    }
                }
                if (!sz.isEmpty())
                    break;
            }
        }
        if (!sz.isEmpty())
            meta->size = sz;
    }
}

QString ProductSuggestionEngine::deriveFamilyStem(const QString &sku,
                                                  const QString &color,
                                                  const QString &size)
{
    AmazonCatalogApi::StoreItem item;
    item.sku       = sku.trimmed();
    item.color     = color.trimmed();
    item.sizeValue = size.trimmed();
    item.asin      = sku.trimmed();
    const QString groupKey = TreeBrandCategories::colorGroupKey(item);
    const int sep = groupKey.indexOf(QLatin1Char('\x1f'));
    const QString stem = (sep >= 0) ? groupKey.left(sep) : groupKey;
    return stem.isEmpty() ? sku.trimmed() : stem;
}

QString ProductSuggestionEngine::resolveCachedImagePath(const QDir &workingDir,
                                                        const QString &accountIdentity,
                                                        const QString &asin,
                                                        const QString &imageUrl)
{
    if (workingDir.path().isEmpty())
        return {};

    if (!asin.isEmpty()) {
        // 1. sizing/{ASIN}-*/{ASIN}_main.jpg
        const QDir sizingDir(workingDir.filePath(QStringLiteral("sizing")));
        if (sizingDir.exists()) {
            const QString exactMain = sizingDir.filePath(
                asin + QLatin1Char('/') + asin + QStringLiteral("_main.jpg"));
            if (QFileInfo::exists(exactMain))
                return exactMain;
            const QStringList dirs = sizingDir.entryList(
                {asin + QStringLiteral("-*")}, QDir::Dirs | QDir::NoDotAndDotDot);
            for (const QString &d : dirs) {
                const QString p = sizingDir.filePath(
                    d + QLatin1Char('/') + asin + QStringLiteral("_main.jpg"));
                if (QFileInfo::exists(p))
                    return p;
            }
        }

        // 2. stores/thumbs/{ASIN}.jpg
        const QString thumbPath = workingDir.filePath(
            QStringLiteral("stores/thumbs/%1.jpg").arg(asin));
        if (QFileInfo::exists(thumbPath))
            return thumbPath;
    }

    // 3. AmazonDataCache images/{sha256(url)}.png
    if (!imageUrl.isEmpty() && !accountIdentity.isEmpty()) {
        AmazonDataCache dataCache(workingDir, accountIdentity);
        const QString hashHex = QString::fromLatin1(
            QCryptographicHash::hash(imageUrl.toUtf8(), QCryptographicHash::Sha256).toHex());
        const QString cachedPng = dataCache.root().filePath(
            QStringLiteral("images/%1.png").arg(hashHex));
        if (QFileInfo::exists(cachedPng))
            return cachedPng;
    }

    return {};
}

QHash<QString, SkuCatalogMeta> ProductSuggestionEngine::loadLocalCatalogMeta(
    const QDir &workingDir,
    const QString &accountIdentity,
    const QList<StockRecord> &sourceInventory)
{
    QHash<QString, SkuCatalogMeta> metaBySkuLower;
    metaBySkuLower.reserve(sourceInventory.size() * 2);

    // 1. Seed from source inventory records
    for (const StockRecord &rec : sourceInventory) {
        const QString sku = rec.sku.trimmed();
        if (sku.isEmpty() || AmazonCatalogApi::isRefurbishedSku(sku))
            continue;
        SkuCatalogMeta &m = metaBySkuLower[sku.toLower()];
        if (m.sku.isEmpty())
            m.sku = sku;
        if (m.asin.isEmpty() && !rec.asin.trimmed().isEmpty())
            m.asin = rec.asin.trimmed();
        if (!rec.productName.trimmed().isEmpty())
            m.applyTitle(rec.productName);
    }

    if (workingDir.path().isEmpty())
        return metaBySkuLower;

    // 2. Load AmazonDataCache "listing" observations first, ordered by marketplace priority
    //    so authoritative SP-API attributes (including parent_sku) win deterministically.
    if (!accountIdentity.isEmpty()) {
        AmazonDataCache dataCache(workingDir, accountIdentity);
        QList<QJsonObject> records = dataCache.all(QStringLiteral("listing"));
        std::sort(records.begin(), records.end(), [](const QJsonObject &a, const QJsonObject &b) {
            const QString mpA = a.value(QStringLiteral("payload")).toObject()
                                    .value(QStringLiteral("marketplace")).toString();
            const QString mpB = b.value(QStringLiteral("payload")).toObject()
                                    .value(QStringLiteral("marketplace")).toString();
            const int rA = marketplacePriorityRank(mpA);
            const int rB = marketplacePriorityRank(mpB);
            if (rA != rB)
                return rA < rB;
            return a.value(QStringLiteral("fetchedUtc")).toInteger()
                   > b.value(QStringLiteral("fetchedUtc")).toInteger();
        });

        for (const QJsonObject &rec : records) {
            const QJsonObject payload = rec.value(QStringLiteral("payload")).toObject();
            const QString sku = payload.value(QStringLiteral("sku")).toString().trimmed();
            if (sku.isEmpty() || AmazonCatalogApi::isRefurbishedSku(sku))
                continue;
            const QString mpId = payload.value(QStringLiteral("marketplace")).toString().trimmed();
            const bool exists = payload.value(QStringLiteral("exists")).toBool();
            SkuCatalogMeta &m = metaBySkuLower[sku.toLower()];
            if (m.sku.isEmpty())
                m.sku = sku;
            m.hasListingFetch = true;
            if (!exists)
                continue;
            const QJsonObject body = payload.value(QStringLiteral("body")).toObject();
            applyListingJsonToMeta(body, mpId, countryForMarketplaceId(mpId), &m);
        }
    }

    // 3. Supplement from local stores/{marketplaceId}.json files in priority order
    for (const MpPriorityEntry &mp : orderedCatalogMarketplaces()) {
        QFile f(workingDir.filePath(QStringLiteral("stores/%1.json").arg(mp.marketplaceId)));
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QJsonArray arr = QJsonDocument::fromJson(f.readAll()).array();
        for (const QJsonValue &v : arr) {
            const QJsonObject o = v.toObject();
            if (o.value(QStringLiteral("deleted")).toBool())
                continue;
            const QString sku = o.value(QStringLiteral("sku")).toString().trimmed();
            if (sku.isEmpty() || AmazonCatalogApi::isRefurbishedSku(sku))
                continue;

            SkuCatalogMeta &m = metaBySkuLower[sku.toLower()];
            if (m.sku.isEmpty())
                m.sku = sku;
            if (m.asin.isEmpty())
                m.asin = o.value(QStringLiteral("asin")).toString().trimmed();
            if (o.value(QStringLiteral("isParent")).toBool())
                m.isParent = true;
            if (m.productType.isEmpty() && !o.value(QStringLiteral("manuallyMoved")).toBool()) {
                const QString cat = o.value(QStringLiteral("category")).toString().trimmed();
                if (!cat.isEmpty())
                    m.productType = cat;
            }
            if (m.color.isEmpty())
                m.color = o.value(QStringLiteral("color")).toString().trimmed();
            if (m.size.isEmpty())
                m.size = o.value(QStringLiteral("sizeValue")).toString().trimmed();
            if (m.imageUrl.isEmpty())
                m.imageUrl = o.value(QStringLiteral("mainImageUrl")).toString().trimmed();
            m.applyTitle(o.value(QStringLiteral("title")).toString(), mp.countryCode);
        }
    }

    // 4. Resolve already-downloaded local thumbnails
    for (auto it = metaBySkuLower.begin(); it != metaBySkuLower.end(); ++it) {
        it->localImagePath = resolveCachedImagePath(
            workingDir, accountIdentity, it->asin, it->imageUrl);
    }

    return metaBySkuLower;
}

QStringList ProductSuggestionEngine::skusMissingMetadata(
    const QList<StockRecord> &sourceInventory,
    const QHash<QString, SkuCatalogMeta> &metaBySkuLower)
{
    QStringList missing;
    QSet<QString> seenLower;
    for (const StockRecord &rec : sourceInventory) {
        const QString sku = rec.sku.trimmed();
        const QString lower = sku.toLower();
        if (sku.isEmpty() || seenLower.contains(lower) || AmazonCatalogApi::isRefurbishedSku(sku))
            continue;
        seenLower.insert(lower);

        const SkuCatalogMeta m = metaBySkuLower.value(lower);
        if (m.isParent)
            continue;
        if (m.productType.isEmpty() && !m.hasListingFetch)
            missing.append(sku);
    }
    missing.sort(Qt::CaseInsensitive);
    return missing;
}

QCoro::Task<void> ProductSuggestionEngine::fetchMissingSkuMetadata(
    QDir workingDir,
    QSettings *settings,
    QStringList skus,
    QHash<QString, SkuCatalogMeta> *metaBySkuLower,
    std::shared_ptr<bool> cancelled,
    std::function<void(int done, int total, const QString &detail)> onProgress)
{
    if (!settings || skus.isEmpty() || !metaBySkuLower || (cancelled && *cancelled))
        co_return;

    const QString clientId     = lookupCredential(settings, QStringLiteral("AmazonApi/lwaClientId"));
    const QString clientSecret = lookupCredential(settings, QStringLiteral("AmazonApi/lwaClientSecret"));
    const QString tokenEu      = lookupCredential(settings, QStringLiteral("AmazonApi/eu/lwaRefreshToken"));
    const QString tokenNa      = lookupCredential(settings, QStringLiteral("AmazonApi/na/lwaRefreshToken"));
    const QString sellerEu     = settings->value(QStringLiteral("AmazonApi/eu/sellerId")).toString();
    const QString sellerNa     = settings->value(QStringLiteral("AmazonApi/na/sellerId")).toString();

    if (clientId.isEmpty() || clientSecret.isEmpty() || tokenEu.isEmpty() || sellerEu.isEmpty())
        co_return;

    const QString accountId = accountIdentityFromSettings(settings);
    AmazonDataCache dataCache(workingDir, accountId);
    AmazonPricingApi pricingApi(clientId, clientSecret, tokenEu, tokenNa, sellerEu, sellerNa);
    pricingApi.setDataCache(&dataCache);

    // Query FR + GB + DE in a single multi-marketplace searchListingsItems batch
    // so one 20-SKU HTTP GET yields FR/DE productType+attributes AND English title.
    const QStringList batchMps = {
        QStringLiteral("A13V1IB3VIYZZH"), // FR
        QStringLiteral("A1F83G8C2ARO7P"), // GB
        QStringLiteral("A1PA6795UKMFR9"), // DE
    };

    const int total = skus.size();
    for (int start = 0; start < total; start += 20) {
        if (cancelled && *cancelled)
            co_return;

        const QStringList chunk = skus.mid(start, 20);
        if (onProgress)
            onProgress(start, total,
                       QStringLiteral("Batch %1/%2 (%3 SKUs)")
                           .arg(start / 20 + 1)
                           .arg((total + 19) / 20)
                           .arg(chunk.size()));

        QHash<QString, QHash<QString, AmazonPricingApi::BatchListingResult>> batchResults;
        co_await pricingApi.fetchListingsBatch(batchMps, chunk, &batchResults, cancelled);
        if (cancelled && *cancelled)
            co_return;

        const qint64 fetchedUtc = QDateTime::currentSecsSinceEpoch();
        for (const QString &reqSku : chunk) {
            SkuCatalogMeta &meta = (*metaBySkuLower)[reqSku.toLower()];
            if (meta.sku.isEmpty())
                meta.sku = reqSku;
            meta.hasListingFetch = true;

            // Case-insensitive lookup in batchResults
            auto skuIt = batchResults.constFind(reqSku);
            if (skuIt == batchResults.constEnd()) {
                for (auto it = batchResults.constBegin(); it != batchResults.constEnd(); ++it) {
                    if (it.key().compare(reqSku, Qt::CaseInsensitive) == 0) {
                        skuIt = it;
                        break;
                    }
                }
            }
            if (skuIt == batchResults.constEnd())
                continue;

            for (const QString &mpId : batchMps) {
                const auto mpIt = skuIt->constFind(mpId);
                if (mpIt == skuIt->constEnd())
                    continue;
                const auto &res = mpIt.value();
                const QString cacheKey = AmazonDataCache::listingKey(mpId, meta.sku);
                dataCache.write(QStringLiteral("listing"), cacheKey,
                                QJsonObject{{QStringLiteral("sku"), meta.sku},
                                            {QStringLiteral("marketplace"), mpId},
                                            {QStringLiteral("price"), res.price},
                                            {QStringLiteral("exists"), res.exists},
                                            {QStringLiteral("body"), res.body}},
                                fetchedUtc);
                if (res.exists)
                    applyListingJsonToMeta(res.body, mpId, countryForMarketplaceId(mpId), &meta);
            }
            if (meta.localImagePath.isEmpty()) {
                meta.localImagePath = resolveCachedImagePath(
                    workingDir, accountId, meta.asin, meta.imageUrl);
            }
        }
    }

    if (onProgress)
        onProgress(total, total, QStringLiteral("Metadata loaded"));
}

// ---------------------------------------------------------------------------
// Family resolution helper (shared by summarizeProductTypes & computeSuggestions)
// ---------------------------------------------------------------------------

namespace {

// Builds a lowercased SKU -> canonical parent key map, bridging derived SKU
// stems to explicit parentSku values when some siblings lack parentSku.
struct ResolvedFamilies {
    QHash<QString, QString> parentKeyBySkuLower;   // skuLower -> canonical lowercased family key
    QHash<QString, QString> displayParentByKey;    // familyKey -> original parentSku (if explicit)
};

ResolvedFamilies resolveProductFamilies(const QHash<QString, SkuCatalogMeta> &metaBySkuLower)
{
    ResolvedFamilies out;

    // First pass: map unambiguous SKU stems to explicit parentSkus
    QHash<QString, QString> stemToParentLower;
    QSet<QString> ambiguousStems;
    for (auto it = metaBySkuLower.constBegin(); it != metaBySkuLower.constEnd(); ++it) {
        const SkuCatalogMeta &m = it.value();
        if (m.isParent || m.sku.isEmpty() || m.parentSku.isEmpty())
            continue;
        const QString stemLower =
            ProductSuggestionEngine::deriveFamilyStem(m.sku, m.color, m.size).toLower();
        const QString pLower = m.parentSku.trimmed().toLower();
        if (stemLower.isEmpty() || ambiguousStems.contains(stemLower))
            continue;
        if (stemToParentLower.contains(stemLower) && stemToParentLower.value(stemLower) != pLower) {
            stemToParentLower.remove(stemLower);
            ambiguousStems.insert(stemLower);
        } else {
            stemToParentLower.insert(stemLower, pLower);
            if (!out.displayParentByKey.contains(pLower))
                out.displayParentByKey.insert(pLower, m.parentSku.trimmed());
        }
    }

    // Second pass: assign every non-parent SKU to its canonical family key
    for (auto it = metaBySkuLower.constBegin(); it != metaBySkuLower.constEnd(); ++it) {
        const SkuCatalogMeta &m = it.value();
        if (m.isParent || m.sku.isEmpty())
            continue;
        if (!m.parentSku.trimmed().isEmpty()) {
            const QString pLower = m.parentSku.trimmed().toLower();
            out.parentKeyBySkuLower.insert(it.key(), pLower);
            if (!out.displayParentByKey.contains(pLower))
                out.displayParentByKey.insert(pLower, m.parentSku.trimmed());
        } else {
            const QString stem = ProductSuggestionEngine::deriveFamilyStem(m.sku, m.color, m.size);
            const QString stemLower = stem.toLower();
            const QString bridged = stemToParentLower.value(stemLower);
            if (!bridged.isEmpty()) {
                out.parentKeyBySkuLower.insert(it.key(), bridged);
            } else {
                out.parentKeyBySkuLower.insert(it.key(), stemLower);
            }
        }
    }

    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// summarizeProductTypes
// ---------------------------------------------------------------------------

QList<ProductTypeSummary> ProductSuggestionEngine::summarizeProductTypes(
    const QList<StockRecord> &sourceInventory,
    const QHash<QString, SkuCatalogMeta> &metaBySkuLower)
{
    const ResolvedFamilies families = resolveProductFamilies(metaBySkuLower);

    QHash<QString, QSet<QString>> productsByTypeUpper;
    QHash<QString, int> inStockSkusByTypeUpper;
    QHash<QString, QString> displayTypeByUpper;

    QSet<QString> seenSkuLower;
    for (const StockRecord &rec : sourceInventory) {
        const QString sku = rec.sku.trimmed();
        const QString lower = sku.toLower();
        if (sku.isEmpty() || seenSkuLower.contains(lower) || AmazonCatalogApi::isRefurbishedSku(sku))
            continue;
        seenSkuLower.insert(lower);

        const SkuCatalogMeta m = metaBySkuLower.value(lower);
        if (m.isParent)
            continue;
        const QString pt = m.productType.trimmed();
        if (pt.isEmpty())
            continue;

        const QString ptUp = pt.toUpper();
        if (!displayTypeByUpper.contains(ptUp))
            displayTypeByUpper.insert(ptUp, ptUp);

        const QString famKey = families.parentKeyBySkuLower.value(lower, lower);
        productsByTypeUpper[ptUp].insert(famKey);
        if (rec.available > 0)
            inStockSkusByTypeUpper[ptUp] += 1;
    }

    QList<ProductTypeSummary> out;
    out.reserve(displayTypeByUpper.size());
    for (auto it = displayTypeByUpper.constBegin(); it != displayTypeByUpper.constEnd(); ++it) {
        ProductTypeSummary s;
        s.productType     = it.value();
        s.productCount    = productsByTypeUpper.value(it.key()).size();
        s.inStockSkuCount = inStockSkusByTypeUpper.value(it.key(), 0);
        out.append(s);
    }
    std::sort(out.begin(), out.end(), [](const ProductTypeSummary &a, const ProductTypeSummary &b) {
        return a.productType.compare(b.productType, Qt::CaseInsensitive) < 0;
    });
    return out;
}

// ---------------------------------------------------------------------------
// 30-day ("latest monthly") Amazon sales report
// ---------------------------------------------------------------------------

QCoro::Task<void> ProductSuggestionEngine::fetchMonthlySales30d(
    QDir workingDir,
    QSettings *settings,
    QHash<QString, int> *sales30dBySkuLower,
    bool *okOut,
    QString *errorOut,
    std::shared_ptr<bool> cancelled,
    ProgressFn onProgress)
{
    if (sales30dBySkuLower)
        sales30dBySkuLower->clear();
    if (okOut)
        *okOut = false;
    if (errorOut)
        errorOut->clear();

    if (!settings || !sales30dBySkuLower || (cancelled && *cancelled))
        co_return;

    const QString accountId = accountIdentityFromSettings(settings);
    AmazonDataCache dataCache(workingDir, accountId);
    const qint64 nowSec = QDateTime::currentSecsSinceEpoch();

    // 1. Check 24h cached 30-day SKU report snapshot
    const QJsonObject cached = dataCache.read(QStringLiteral("sales30Report"), QStringLiteral("EU"));
    if (AmazonDataCache::fresh(cached, 86400, nowSec)) {
        const QJsonObject counts = cached.value(QStringLiteral("payload")).toObject()
                                       .value(QStringLiteral("skuCounts")).toObject();
        for (auto it = counts.constBegin(); it != counts.constEnd(); ++it)
            sales30dBySkuLower->insert(it.key().toLower(), it.value().toInt(0));
        if (onProgress)
            onProgress(QStringLiteral("Loaded 30-day Amazon sales from 24h cache."));
        if (okOut)
            *okOut = true;
        co_return;
    }

    // 2. Build AmazonCatalogApi and fetch a single 30-day EU orders report
    const QString clientId     = lookupCredential(settings, QStringLiteral("AmazonApi/lwaClientId"));
    const QString clientSecret = lookupCredential(settings, QStringLiteral("AmazonApi/lwaClientSecret"));
    const QString tokenEu      = lookupCredential(settings, QStringLiteral("AmazonApi/eu/lwaRefreshToken"));
    const QString tokenNa      = lookupCredential(settings, QStringLiteral("AmazonApi/na/lwaRefreshToken"));
    const QString tokenJp      = lookupCredential(settings, QStringLiteral("AmazonApi/jp/lwaRefreshToken"));
    const QString tokenAe      = lookupCredential(settings, QStringLiteral("AmazonApi/ae/lwaRefreshToken"));
    const QString tokenSa      = lookupCredential(settings, QStringLiteral("AmazonApi/sa/lwaRefreshToken"));
    const QString sellerEu     = settings->value(QStringLiteral("AmazonApi/eu/sellerId")).toString();
    const QString sellerNa     = settings->value(QStringLiteral("AmazonApi/na/sellerId")).toString();
    const QString sellerJp     = settings->value(QStringLiteral("AmazonApi/jp/sellerId")).toString();
    const QString sellerAe     = settings->value(QStringLiteral("AmazonApi/ae/sellerId")).toString();
    const QString sellerSa     = settings->value(QStringLiteral("AmazonApi/sa/sellerId")).toString();

    AmazonCatalogApi catalogApi(clientId, clientSecret, tokenEu, tokenNa, tokenJp,
                                sellerEu, sellerNa, sellerJp);
    catalogApi.setMiddleEastCredentials(tokenAe, sellerAe, tokenSa, sellerSa);

    QStringList euMpIds;
    for (const AmazonMarketplace *mp : AmazonMarketplace::forRegion(AmazonMarketplace::Region::Europe)) {
        if (catalogApi.isConfiguredForMarketplace(mp->marketplaceId()))
            euMpIds.append(mp->marketplaceId());
    }
    if (euMpIds.isEmpty()) {
        if (errorOut)
            *errorOut = QStringLiteral("Amazon EU credentials are not configured.");
        co_return;
    }

    const QDateTime endUtc = QDateTime::fromSecsSinceEpoch(nowSec, QTimeZone::UTC);
    const QDateTime startUtc = endUtc.addDays(-30);
    if (onProgress)
        onProgress(QStringLiteral("Requesting 30-day Amazon EU orders report (%1 → %2)…")
                       .arg(startUtc.date().toString(Qt::ISODate),
                            endUtc.date().toString(Qt::ISODate)));

    QHash<QString, QHash<QString, int>> mpToSkuUnits;
    co_await catalogApi.fetchSalesReportBySku(euMpIds, startUtc, endUtc,
                                              &mpToSkuUnits, cancelled, onProgress);
    if (cancelled && *cancelled)
        co_return;

    if (!catalogApi.lastError().isEmpty()) {
        if (errorOut)
            *errorOut = catalogApi.lastError();
        co_return;
    }

    QJsonObject skuCountsJson;
    for (auto mpIt = mpToSkuUnits.constBegin(); mpIt != mpToSkuUnits.constEnd(); ++mpIt) {
        for (auto skuIt = mpIt->constBegin(); skuIt != mpIt->constEnd(); ++skuIt) {
            const QString lower = skuIt.key().trimmed().toLower();
            if (lower.isEmpty() || AmazonCatalogApi::isRefurbishedSku(lower))
                continue;
            const int updated = sales30dBySkuLower->value(lower, 0) + skuIt.value();
            sales30dBySkuLower->insert(lower, updated);
        }
    }
    for (auto it = sales30dBySkuLower->constBegin(); it != sales30dBySkuLower->constEnd(); ++it) {
        if (it.value() > 0)
            skuCountsJson.insert(it.key(), it.value());
    }

    dataCache.write(QStringLiteral("sales30Report"), QStringLiteral("EU"),
                    QJsonObject{{QStringLiteral("days"), 30},
                                {QStringLiteral("marketplaces"), QJsonArray::fromStringList(euMpIds)},
                                {QStringLiteral("skuCounts"), skuCountsJson}},
                    QDateTime::currentSecsSinceEpoch());

    if (okOut)
        *okOut = true;
}

// ---------------------------------------------------------------------------
// computeSuggestions — Pure filtering, best-color selection, and sorting
// ---------------------------------------------------------------------------

QList<SuggestedProduct> ProductSuggestionEngine::computeSuggestions(
    const QList<StockRecord> &sourceInventory,
    const QHash<QString, SkuCatalogMeta> &metaBySkuLower,
    const QList<ProductTypeRule> &rules,
    const QList<TargetPlatformInventory> &targetPlatforms,
    const QHash<QString, int> &sales30dBySkuLower,
    bool salesKnown)
{
    QHash<QString, ProductTypeRule> ruleByTypeUpper;
    for (const ProductTypeRule &r : rules) {
        const QString key = r.productType.trimmed().toUpper();
        if (!key.isEmpty()) {
            ProductTypeRule clean = r;
            clean.productType = key;
            clean.minSizes = qMax(1, r.minSizes);
            clean.minUnits = qMax(1, r.minUnits);
            ruleByTypeUpper.insert(key, clean);
        }
    }
    if (ruleByTypeUpper.isEmpty() || sourceInventory.isEmpty())
        return {};

    // Map lowercased source SKU -> available stock (summing only if duplicate rows appear,
    // deduplicating exact SKU case-insensitively by taking max/latest).
    QHash<QString, int> availBySkuLower;
    QSet<QString> sourceSkuSetLower;
    for (const StockRecord &rec : sourceInventory) {
        const QString sku = rec.sku.trimmed();
        const QString lower = sku.toLower();
        if (sku.isEmpty() || AmazonCatalogApi::isRefurbishedSku(sku))
            continue;
        sourceSkuSetLower.insert(lower);
        availBySkuLower.insert(lower, qMax(0, rec.available));
    }
    if (sourceSkuSetLower.isEmpty())
        return {};

    // Merge metadata map so source SKUs missing from metaBySkuLower still have an entry
    QHash<QString, SkuCatalogMeta> allMeta = metaBySkuLower;
    for (const StockRecord &rec : sourceInventory) {
        const QString sku = rec.sku.trimmed();
        const QString lower = sku.toLower();
        if (sku.isEmpty() || AmazonCatalogApi::isRefurbishedSku(sku))
            continue;
        SkuCatalogMeta &m = allMeta[lower];
        if (m.sku.isEmpty())
            m.sku = sku;
        if (m.asin.isEmpty() && !rec.asin.trimmed().isEmpty())
            m.asin = rec.asin.trimmed();
        if (!rec.productName.trimmed().isEmpty())
            m.applyTitle(rec.productName);
    }

    const ResolvedFamilies families = resolveProductFamilies(allMeta);

    // Group all non-parent SKUs by canonical family key
    struct FamilyBucket {
        QString parentKey;
        QString explicitParentSku;
        QStringList childSkusLower;
        bool hasSourceSku = false;
    };
    QHash<QString, FamilyBucket> familyMap;

    for (auto it = families.parentKeyBySkuLower.constBegin();
         it != families.parentKeyBySkuLower.constEnd(); ++it) {
        const QString &skuLower = it.key();
        const QString &famKey   = it.value();
        if (AmazonCatalogApi::isRefurbishedSku(skuLower))
            continue;
        FamilyBucket &fb = familyMap[famKey];
        if (fb.parentKey.isEmpty()) {
            fb.parentKey = famKey;
            fb.explicitParentSku = families.displayParentByKey.value(famKey);
        }
        fb.childSkusLower.append(skuLower);
        if (sourceSkuSetLower.contains(skuLower))
            fb.hasSourceSku = true;
    }

    QList<SuggestedProduct> results;

    for (auto famIt = familyMap.constBegin(); famIt != familyMap.constEnd(); ++famIt) {
        const FamilyBucket &fam = famIt.value();
        if (!fam.hasSourceSku || fam.childSkusLower.isEmpty())
            continue;

        // Determine family productType (majority vote among source SKUs first, else all children)
        QHash<QString, int> ptVotes;
        for (const QString &skuLower : fam.childSkusLower) {
            const QString pt = allMeta.value(skuLower).productType.trimmed().toUpper();
            if (pt.isEmpty())
                continue;
            ptVotes[pt] += sourceSkuSetLower.contains(skuLower) ? 10 : 1;
        }
        QString familyProductType;
        int bestVote = 0;
        for (auto vt = ptVotes.constBegin(); vt != ptVotes.constEnd(); ++vt) {
            if (vt.value() > bestVote
                || (vt.value() == bestVote && vt.key() < familyProductType)) {
                bestVote = vt.value();
                familyProductType = vt.key();
            }
        }
        if (familyProductType.isEmpty() || !ruleByTypeUpper.contains(familyProductType))
            continue;

        const ProductTypeRule &rule = ruleByTypeUpper.value(familyProductType);

        // Group child SKUs by normalized color -> normalized size
        struct SizeEntry {
            QString displaySize;
            int available  = 0;
            int sales30d   = 0;
            QStringList skusLower;
        };
        struct ColorBucket {
            QString colorKey;
            QString displayColor;
            QHash<QString, SizeEntry> sizesByKey;
        };
        QHash<QString, ColorBucket> colorBuckets;

        for (const QString &skuLower : fam.childSkusLower) {
            const SkuCatalogMeta &m = allMeta.value(skuLower);
            const QString rawColor = m.color.trimmed();
            const QString colorKey = rawColor.toLower(); // "" when colorless
            ColorBucket &cb = colorBuckets[colorKey];
            cb.colorKey = colorKey;
            if (cb.displayColor.isEmpty() && !rawColor.isEmpty())
                cb.displayColor = rawColor;

            const QString rawSize = m.size.trimmed();
            // When size is empty (e.g. one-size item), fall back to SKU so each
            // distinct child item counts as 1 size rather than collapsing unrelated items.
            const QString sizeKey = rawSize.isEmpty()
                                        ? (QStringLiteral("__sku__:") + skuLower)
                                        : rawSize.toUpper();
            SizeEntry &se = cb.sizesByKey[sizeKey];
            if (se.displaySize.isEmpty())
                se.displaySize = rawSize.isEmpty() ? QStringLiteral("One size") : rawSize;
            se.available += availBySkuLower.value(skuLower, 0);
            if (salesKnown)
                se.sales30d += sales30dBySkuLower.value(skuLower, 0);
            se.skusLower.append(skuLower);
        }

        // Evaluate each color against (minSizes, minUnits) and pick the best qualifying color
        struct QualifyingColorCandidate {
            QString displayColor;
            int totalSizes          = 0;
            int qualifyingSizes     = 0;
            int totalAvailableUnits = 0;
            int monthlySales30d     = -1;
            QString representativeSkuLower;
            QString breakdownTooltip;
        };

        bool hasBest = false;
        QualifyingColorCandidate best;

        auto isBetterColor = [](const QualifyingColorCandidate &a,
                                const QualifyingColorCandidate &b) {
            if (a.monthlySales30d != b.monthlySales30d)
                return a.monthlySales30d > b.monthlySales30d;
            if (a.qualifyingSizes != b.qualifyingSizes)
                return a.qualifyingSizes > b.qualifyingSizes;
            if (a.totalAvailableUnits != b.totalAvailableUnits)
                return a.totalAvailableUnits > b.totalAvailableUnits;
            if (a.totalSizes != b.totalSizes)
                return a.totalSizes > b.totalSizes;
            return a.displayColor.compare(b.displayColor, Qt::CaseInsensitive) < 0;
        };

        for (auto cbIt = colorBuckets.constBegin(); cbIt != colorBuckets.constEnd(); ++cbIt) {
            const ColorBucket &cb = cbIt.value();
            const int totalSizes = cb.sizesByKey.size();
            int qualifyingSizes = 0;
            int totalAvail = 0;
            int totalSales = 0;

            QList<QPair<QString, int>> sizeStocks;
            sizeStocks.reserve(totalSizes);

            QString bestRepSkuLower;
            int bestRepScore = -1;
            int bestRepAvail = -1;

            for (auto szIt = cb.sizesByKey.constBegin(); szIt != cb.sizesByKey.constEnd(); ++szIt) {
                const SizeEntry &se = szIt.value();
                if (se.available >= rule.minUnits)
                    ++qualifyingSizes;
                totalAvail += se.available;
                totalSales += se.sales30d;
                sizeStocks.append({se.displaySize, se.available});

                // Pick representative SKU: prefer qualifying stock + local image + imageUrl + highest stock
                for (const QString &candSkuLower : se.skusLower) {
                    const SkuCatalogMeta &cm = allMeta.value(candSkuLower);
                    const int skuAvail = availBySkuLower.value(candSkuLower, 0);
                    int score = 0;
                    if (skuAvail >= rule.minUnits) score += 8;
                    else if (skuAvail > 0)         score += 4;
                    if (!cm.localImagePath.isEmpty()) score += 2;
                    if (!cm.imageUrl.isEmpty())       score += 1;
                    if (score > bestRepScore
                        || (score == bestRepScore && skuAvail > bestRepAvail)
                        || (score == bestRepScore && skuAvail == bestRepAvail
                            && (bestRepSkuLower.isEmpty() || candSkuLower < bestRepSkuLower))) {
                        bestRepScore = score;
                        bestRepAvail = skuAvail;
                        bestRepSkuLower = candSkuLower;
                    }
                }
            }

            if (qualifyingSizes < rule.minSizes)
                continue;

            std::sort(sizeStocks.begin(), sizeStocks.end(),
                      [](const auto &a, const auto &b) {
                          bool okA = false, okB = false;
                          const double dA = a.first.toDouble(&okA);
                          const double dB = b.first.toDouble(&okB);
                          if (okA && okB && dA != dB)
                              return dA < dB;
                          return a.first.compare(b.first, Qt::CaseInsensitive) < 0;
                      });
            QStringList parts;
            for (const auto &p : sizeStocks)
                parts.append(QStringLiteral("%1 (%2)").arg(p.first).arg(p.second));

            QualifyingColorCandidate cand;
            cand.displayColor           = cb.displayColor;
            cand.totalSizes             = totalSizes;
            cand.qualifyingSizes        = qualifyingSizes;
            cand.totalAvailableUnits    = totalAvail;
            cand.monthlySales30d        = salesKnown ? totalSales : -1;
            cand.representativeSkuLower = bestRepSkuLower;
            cand.breakdownTooltip       = parts.join(QStringLiteral(", "));

            if (!hasBest || isBetterColor(cand, best)) {
                best = std::move(cand);
                hasBest = true;
            }
        }

        if (!hasBest)
            continue;

        // Check existence of this parent product across configured target platforms
        QSet<QString> familyCheckSkusLower(fam.childSkusLower.cbegin(), fam.childSkusLower.cend());
        if (!fam.explicitParentSku.isEmpty())
            familyCheckSkusLower.insert(fam.explicitParentSku.toLower());

        QStringList listedIds;
        QStringList listedNames;
        QStringList listedDetails;
        for (const TargetPlatformInventory &plat : targetPlatforms) {
            QStringList matchedStores;
            for (const TargetPlatformInventory::StoreListing &st : plat.stores) {
                bool foundInStore = false;
                for (const QString &sLower : familyCheckSkusLower) {
                    if (st.skusLower.contains(sLower)) {
                        foundInStore = true;
                        break;
                    }
                }
                if (foundInStore) {
                    matchedStores.append(st.countryCode.isEmpty() ? st.storeLabel : st.countryCode);
                }
            }
            if (!matchedStores.isEmpty()) {
                matchedStores.removeDuplicates();
                listedIds.append(plat.platformId);
                listedNames.append(plat.platformDisplayName);
                listedDetails.append(QStringLiteral("%1: %2")
                                         .arg(plat.platformDisplayName,
                                              matchedStores.join(QStringLiteral(", "))));
            }
        }

        const SkuCatalogMeta &repMeta = allMeta.value(best.representativeSkuLower);
        QString title = repMeta.bestTitle();
        QString imageUrl = repMeta.imageUrl;
        QString imagePath = repMeta.localImagePath;
        QString repAsin = repMeta.asin;

        // Fallback across siblings if representative SKU lacked title/image
        for (const QString &sibLower : fam.childSkusLower) {
            const SkuCatalogMeta &sm = allMeta.value(sibLower);
            const bool sameColor = sm.color.trimmed().compare(best.displayColor, Qt::CaseInsensitive) == 0;
            if (title.isEmpty() && !sm.bestTitle().isEmpty())
                title = sm.bestTitle();
            if (sameColor) {
                if (imagePath.isEmpty() && !sm.localImagePath.isEmpty())
                    imagePath = sm.localImagePath;
                if (imageUrl.isEmpty() && !sm.imageUrl.isEmpty())
                    imageUrl = sm.imageUrl;
                if (repAsin.isEmpty() && !sm.asin.isEmpty())
                    repAsin = sm.asin;
            }
        }

        SuggestedProduct sp;
        sp.parentKey               = fam.parentKey;
        sp.representativeSku       = repMeta.sku;
        sp.displaySku              = fam.explicitParentSku.isEmpty() ? repMeta.sku : fam.explicitParentSku;
        sp.representativeAsin      = repAsin;
        sp.title                   = title;
        sp.productType             = familyProductType;
        sp.bestColor               = best.displayColor;
        sp.totalSizes              = best.totalSizes;
        sp.qualifyingSizes         = best.qualifyingSizes;
        sp.minUnitsThreshold       = rule.minUnits;
        sp.totalAvailableUnits     = best.totalAvailableUnits;
        sp.monthlySales30d         = best.monthlySales30d;
        sp.sizesBreakdownTooltip   = best.breakdownTooltip;
        sp.imageUrl                = imageUrl;
        sp.imagePath               = imagePath;
        sp.listedPlatformIds       = listedIds;
        sp.listedPlatformNames     = listedNames;
        sp.listedStoreDetails      = listedDetails;
        sp.configuredPlatformCount = targetPlatforms.size();

        results.append(std::move(sp));
    }

    // Sort:
    //   1. Fewer listed external platforms first (0 = unlisted first, then 1, then all)
    //   2. Most 30-day Amazon sold first (-1 unknown last)
    //   3. Most qualifying sizes, then most available stock, then displaySku ascending
    std::sort(results.begin(), results.end(), [](const SuggestedProduct &a, const SuggestedProduct &b) {
        if (a.listedPlatformIds.size() != b.listedPlatformIds.size())
            return a.listedPlatformIds.size() < b.listedPlatformIds.size();
        if (a.monthlySales30d != b.monthlySales30d)
            return a.monthlySales30d > b.monthlySales30d;
        if (a.qualifyingSizes != b.qualifyingSizes)
            return a.qualifyingSizes > b.qualifyingSizes;
        if (a.totalAvailableUnits != b.totalAvailableUnits)
            return a.totalAvailableUnits > b.totalAvailableUnits;
        return a.displaySku.compare(b.displaySku, Qt::CaseInsensitive) < 0;
    });

    return results;
}

// ---------------------------------------------------------------------------
// Snapshot save / load ("Save results" / "View latest results")
// ---------------------------------------------------------------------------

QString ProductSuggestionEngine::latestResultsFilePath(const QDir &workingDir)
{
    if (workingDir.path().isEmpty())
        return {};
    return workingDir.filePath(QStringLiteral("marketplaces/latest_suggested_products.json"));
}

bool ProductSuggestionEngine::hasSavedSnapshot(const QDir &workingDir)
{
    const QString p = latestResultsFilePath(workingDir);
    return !p.isEmpty() && QFileInfo::exists(p);
}

bool ProductSuggestionEngine::saveSnapshot(const QDir &workingDir,
                                           const SavedSuggestionSnapshot &snapshot,
                                           QString *errorOut)
{
    if (workingDir.path().isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("Working directory is not set.");
        return false;
    }
    if (!workingDir.mkpath(QStringLiteral("marketplaces"))) {
        if (errorOut) *errorOut = QStringLiteral("Cannot create marketplaces directory.");
        return false;
    }

    QJsonArray rulesArr;
    for (const ProductTypeRule &r : snapshot.rules) {
        rulesArr.append(QJsonObject{
            {QStringLiteral("productType"), r.productType},
            {QStringLiteral("minSizes"),    r.minSizes},
            {QStringLiteral("minUnits"),    r.minUnits},
        });
    }

    QJsonArray prodsArr;
    for (const SuggestedProduct &p : snapshot.products) {
        prodsArr.append(QJsonObject{
            {QStringLiteral("parentKey"),               p.parentKey},
            {QStringLiteral("displaySku"),              p.displaySku},
            {QStringLiteral("representativeSku"),       p.representativeSku},
            {QStringLiteral("representativeAsin"),      p.representativeAsin},
            {QStringLiteral("title"),                   p.title},
            {QStringLiteral("productType"),             p.productType},
            {QStringLiteral("bestColor"),               p.bestColor},
            {QStringLiteral("totalSizes"),              p.totalSizes},
            {QStringLiteral("qualifyingSizes"),         p.qualifyingSizes},
            {QStringLiteral("minUnitsThreshold"),       p.minUnitsThreshold},
            {QStringLiteral("totalAvailableUnits"),     p.totalAvailableUnits},
            {QStringLiteral("monthlySales30d"),         p.monthlySales30d},
            {QStringLiteral("sizesBreakdownTooltip"),   p.sizesBreakdownTooltip},
            {QStringLiteral("imageUrl"),                p.imageUrl},
            {QStringLiteral("imagePath"),               p.imagePath},
            {QStringLiteral("listedPlatformIds"),       QJsonArray::fromStringList(p.listedPlatformIds)},
            {QStringLiteral("listedPlatformNames"),     QJsonArray::fromStringList(p.listedPlatformNames)},
            {QStringLiteral("listedStoreDetails"),      QJsonArray::fromStringList(p.listedStoreDetails)},
            {QStringLiteral("configuredPlatformCount"), p.configuredPlatformCount},
        });
    }

    const QDateTime ts = snapshot.savedAtUtc.isValid()
                             ? snapshot.savedAtUtc.toUTC()
                             : QDateTime::currentDateTimeUtc();
    const QJsonObject root{
        {QStringLiteral("version"),                 1},
        {QStringLiteral("savedAtUtc"),              ts.toString(Qt::ISODate)},
        {QStringLiteral("configuredPlatformNames"), QJsonArray::fromStringList(snapshot.configuredPlatformNames)},
        {QStringLiteral("rules"),                   rulesArr},
        {QStringLiteral("products"),                prodsArr},
    };

    QSaveFile sf(latestResultsFilePath(workingDir));
    if (!sf.open(QIODevice::WriteOnly)) {
        if (errorOut) *errorOut = sf.errorString();
        return false;
    }
    const QByteArray json = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (sf.write(json) != json.size() || !sf.commit()) {
        if (errorOut) *errorOut = sf.errorString();
        return false;
    }
    return true;
}

bool ProductSuggestionEngine::loadSnapshot(const QDir &workingDir,
                                           SavedSuggestionSnapshot *snapshotOut,
                                           QString *errorOut)
{
    if (!snapshotOut)
        return false;
    *snapshotOut = SavedSuggestionSnapshot{};

    QFile f(latestResultsFilePath(workingDir));
    if (!f.open(QIODevice::ReadOnly)) {
        if (errorOut) *errorOut = f.errorString();
        return false;
    }
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        if (errorOut) *errorOut = err.errorString();
        return false;
    }

    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("version")).toInt() != 1) {
        if (errorOut) *errorOut = QStringLiteral("Unsupported snapshot format version.");
        return false;
    }

    snapshotOut->savedAtUtc = QDateTime::fromString(
        root.value(QStringLiteral("savedAtUtc")).toString(), Qt::ISODate);

    for (const QJsonValue &v : root.value(QStringLiteral("configuredPlatformNames")).toArray())
        snapshotOut->configuredPlatformNames.append(v.toString());

    for (const QJsonValue &v : root.value(QStringLiteral("rules")).toArray()) {
        const QJsonObject ro = v.toObject();
        ProductTypeRule r;
        r.productType = ro.value(QStringLiteral("productType")).toString();
        r.minSizes    = ro.value(QStringLiteral("minSizes")).toInt(1);
        r.minUnits    = ro.value(QStringLiteral("minUnits")).toInt(1);
        if (!r.productType.isEmpty())
            snapshotOut->rules.append(r);
    }

    auto readStrList = [](const QJsonValue &val) {
        QStringList out;
        for (const QJsonValue &item : val.toArray())
            out.append(item.toString());
        return out;
    };

    for (const QJsonValue &v : root.value(QStringLiteral("products")).toArray()) {
        const QJsonObject po = v.toObject();
        SuggestedProduct p;
        p.parentKey               = po.value(QStringLiteral("parentKey")).toString();
        p.displaySku              = po.value(QStringLiteral("displaySku")).toString();
        p.representativeSku       = po.value(QStringLiteral("representativeSku")).toString();
        p.representativeAsin      = po.value(QStringLiteral("representativeAsin")).toString();
        p.title                   = po.value(QStringLiteral("title")).toString();
        p.productType             = po.value(QStringLiteral("productType")).toString();
        p.bestColor               = po.value(QStringLiteral("bestColor")).toString();
        p.totalSizes              = po.value(QStringLiteral("totalSizes")).toInt();
        p.qualifyingSizes         = po.value(QStringLiteral("qualifyingSizes")).toInt();
        p.minUnitsThreshold       = po.value(QStringLiteral("minUnitsThreshold")).toInt();
        p.totalAvailableUnits     = po.value(QStringLiteral("totalAvailableUnits")).toInt();
        p.monthlySales30d         = po.value(QStringLiteral("monthlySales30d")).toInt(-1);
        p.sizesBreakdownTooltip   = po.value(QStringLiteral("sizesBreakdownTooltip")).toString();
        p.imageUrl                = po.value(QStringLiteral("imageUrl")).toString();
        p.imagePath               = po.value(QStringLiteral("imagePath")).toString();
        p.listedPlatformIds       = readStrList(po.value(QStringLiteral("listedPlatformIds")));
        p.listedPlatformNames     = readStrList(po.value(QStringLiteral("listedPlatformNames")));
        p.listedStoreDetails      = readStrList(po.value(QStringLiteral("listedStoreDetails")));
        p.configuredPlatformCount = po.value(QStringLiteral("configuredPlatformCount")).toInt();
        snapshotOut->products.append(std::move(p));
    }

    return true;
}
