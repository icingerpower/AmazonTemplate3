#include "MarketplaceInventoryCache.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

QString MarketplaceInventoryCache::cacheFilePath(const QDir &workingDir)
{
    if (workingDir.path().isEmpty())
        return {};
    return workingDir.filePath(QStringLiteral("marketplaces/inventory_cache.json"));
}

bool MarketplaceInventoryCache::hasCache(const QDir &workingDir)
{
    const QString path = cacheFilePath(workingDir);
    return !path.isEmpty() && QFileInfo::exists(path);
}

QDateTime MarketplaceInventoryCache::savedAtUtc(const QDir &workingDir)
{
    const QString path = cacheFilePath(workingDir);
    if (path.isEmpty())
        return {};
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
    if (root.value(QStringLiteral("version")).toInt() != 1)
        return {};
    return QDateTime::fromString(root.value(QStringLiteral("savedAtUtc")).toString(), Qt::ISODate);
}

bool MarketplaceInventoryCache::save(const QDir &workingDir,
                                     const MarketplaceInventorySnapshot &snapshot,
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

    QJsonArray sourceInvArr;
    for (const StockRecord &rec : snapshot.sourceInventory) {
        QJsonObject o{
            {QStringLiteral("sku"),       rec.sku},
            {QStringLiteral("asin"),      rec.asin},
            {QStringLiteral("available"), rec.available},
            {QStringLiteral("inbound"),   rec.inbound},
        };
        if (!rec.productName.isEmpty())
            o.insert(QStringLiteral("productName"), rec.productName);
        sourceInvArr.append(o);
    }

    QJsonObject sourceSalesObj;
    for (auto it = snapshot.sourceSales90dBySku.constBegin();
         it != snapshot.sourceSales90dBySku.constEnd(); ++it) {
        sourceSalesObj.insert(it.key(), it.value());
    }

    QJsonArray storesArr;
    for (const CachedStoreSnapshot &st : snapshot.stores) {
        QJsonObject qtyObj;
        for (auto it = st.qtyBySku.constBegin(); it != st.qtyBySku.constEnd(); ++it)
            qtyObj.insert(it.key(), it.value());

        QJsonObject salesObj;
        for (auto it = st.sales90dBySku.constBegin(); it != st.sales90dBySku.constEnd(); ++it)
            salesObj.insert(it.key(), it.value());

        QJsonObject namesObj;
        for (auto it = st.productNamesBySku.constBegin();
             it != st.productNamesBySku.constEnd(); ++it) {
            if (!it.value().isEmpty())
                namesObj.insert(it.key(), it.value());
        }

        storesArr.append(QJsonObject{
            {QStringLiteral("storeId"),             st.storeId},
            {QStringLiteral("storeLabel"),          st.storeLabel},
            {QStringLiteral("countryCode"),         st.countryCode},
            {QStringLiteral("platformId"),          st.platformId},
            {QStringLiteral("platformDisplayName"), st.platformDisplayName},
            {QStringLiteral("qtyBySku"),            qtyObj},
            {QStringLiteral("sales90dBySku"),       salesObj},
            {QStringLiteral("productNamesBySku"),   namesObj},
        });
    }

    const QDateTime ts = snapshot.savedAtUtc.isValid()
                             ? snapshot.savedAtUtc.toUTC()
                             : QDateTime::currentDateTimeUtc();
    const QJsonObject root{
        {QStringLiteral("version"),             1},
        {QStringLiteral("savedAtUtc"),          ts.toString(Qt::ISODate)},
        {QStringLiteral("sourceInventory"),     sourceInvArr},
        {QStringLiteral("sourceSales90dBySku"), sourceSalesObj},
        {QStringLiteral("stores"),              storesArr},
    };

    QSaveFile sf(cacheFilePath(workingDir));
    if (!sf.open(QIODevice::WriteOnly)) {
        if (errorOut) *errorOut = sf.errorString();
        return false;
    }
    const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Compact);
    if (sf.write(bytes) != bytes.size() || !sf.commit()) {
        if (errorOut) *errorOut = sf.errorString();
        return false;
    }
    return true;
}

bool MarketplaceInventoryCache::load(const QDir &workingDir,
                                     MarketplaceInventorySnapshot *snapshotOut,
                                     QString *errorOut)
{
    if (!snapshotOut)
        return false;
    *snapshotOut = MarketplaceInventorySnapshot{};

    QFile f(cacheFilePath(workingDir));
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
        if (errorOut) *errorOut = QStringLiteral("Unsupported inventory cache version.");
        return false;
    }

    snapshotOut->savedAtUtc = QDateTime::fromString(
        root.value(QStringLiteral("savedAtUtc")).toString(), Qt::ISODate);

    for (const QJsonValue &v : root.value(QStringLiteral("sourceInventory")).toArray()) {
        const QJsonObject o = v.toObject();
        StockRecord rec;
        rec.sku         = o.value(QStringLiteral("sku")).toString();
        rec.asin        = o.value(QStringLiteral("asin")).toString();
        rec.available   = o.value(QStringLiteral("available")).toInt(-1);
        rec.inbound     = o.value(QStringLiteral("inbound")).toInt(-1);
        rec.productName = o.value(QStringLiteral("productName")).toString();
        if (!rec.sku.isEmpty())
            snapshotOut->sourceInventory.append(std::move(rec));
    }

    const QJsonObject sourceSalesObj = root.value(QStringLiteral("sourceSales90dBySku")).toObject();
    for (auto it = sourceSalesObj.constBegin(); it != sourceSalesObj.constEnd(); ++it)
        snapshotOut->sourceSales90dBySku.insert(it.key(), it.value().toInt(-1));

    for (const QJsonValue &v : root.value(QStringLiteral("stores")).toArray()) {
        const QJsonObject o = v.toObject();
        CachedStoreSnapshot st;
        st.storeId             = o.value(QStringLiteral("storeId")).toString();
        st.storeLabel          = o.value(QStringLiteral("storeLabel")).toString();
        st.countryCode         = o.value(QStringLiteral("countryCode")).toString();
        st.platformId          = o.value(QStringLiteral("platformId")).toString();
        st.platformDisplayName = o.value(QStringLiteral("platformDisplayName")).toString();

        const QJsonObject qtyObj = o.value(QStringLiteral("qtyBySku")).toObject();
        for (auto it = qtyObj.constBegin(); it != qtyObj.constEnd(); ++it)
            st.qtyBySku.insert(it.key(), it.value().toInt());

        const QJsonObject salesObj = o.value(QStringLiteral("sales90dBySku")).toObject();
        for (auto it = salesObj.constBegin(); it != salesObj.constEnd(); ++it)
            st.sales90dBySku.insert(it.key(), it.value().toInt());

        const QJsonObject namesObj = o.value(QStringLiteral("productNamesBySku")).toObject();
        for (auto it = namesObj.constBegin(); it != namesObj.constEnd(); ++it)
            st.productNamesBySku.insert(it.key(), it.value().toString());

        if (!st.storeId.isEmpty())
            snapshotOut->stores.append(std::move(st));
    }

    return true;
}

bool MarketplaceInventoryCache::clear(const QDir &workingDir)
{
    const QString path = cacheFilePath(workingDir);
    if (path.isEmpty() || !QFile::exists(path))
        return true;
    return QFile::remove(path);
}

QList<TargetPlatformInventory> MarketplaceInventoryCache::buildTargetPlatforms(
    const QList<CachedStoreSnapshot> &stores)
{
    QList<TargetPlatformInventory> out;
    QHash<QString, int> idxByPlatformId;

    for (const CachedStoreSnapshot &st : stores) {
        const QString platId = st.platformId.isEmpty() ? st.storeId : st.platformId;
        const QString platName = st.platformDisplayName.isEmpty()
                                     ? st.storeLabel
                                     : st.platformDisplayName;

        TargetPlatformInventory::StoreListing sl;
        sl.storeId     = st.storeId;
        sl.storeLabel  = st.storeLabel;
        sl.countryCode = st.countryCode;
        for (auto it = st.qtyBySku.constBegin(); it != st.qtyBySku.constEnd(); ++it)
            sl.skusLower.insert(it.key().toLower());

        if (!idxByPlatformId.contains(platId)) {
            idxByPlatformId.insert(platId, out.size());
            TargetPlatformInventory plat;
            plat.platformId          = platId;
            plat.platformDisplayName = platName;
            out.append(std::move(plat));
        }
        out[idxByPlatformId.value(platId)].stores.append(std::move(sl));
    }

    return out;
}
