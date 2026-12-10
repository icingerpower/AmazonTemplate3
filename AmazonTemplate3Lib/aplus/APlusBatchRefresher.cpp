// GCC 13 ICE workaround (same as AmazonAplusApi.cpp): force O1 and use
// Task<void> + output params to avoid coroutine lowering crashes.
#pragma GCC optimize("O1")
#include "APlusBatchRefresher.h"

#include "apis/AmazonCatalogApi.h"
#include "apis/TreeSizingAsins.h"
#include "aplus/APlusUploadDialog.h"
#include "sizecategories/ShoesWomenCategory.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPainter>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QStandardItemModel>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>

#include <QCoro/QCoroTimer>

#include <algorithm>

namespace {

const QString kWomenShoesDisplayName = QStringLiteral("Shoes – Women");
const QString kMenShoesDisplayName   = QStringLiteral("Shoes – Men");

QString countryCodeToMarketplaceId(const QString &codeLower)
{
    static const QHash<QString, QString> kMap = {
        {QStringLiteral("fr"), QStringLiteral("A13V1IB3VIYZZH")},
        {QStringLiteral("de"), QStringLiteral("A1PA6795UKMFR9")},
        {QStringLiteral("it"), QStringLiteral("APJ6JRA9NG5V4")},
        {QStringLiteral("es"), QStringLiteral("A1RKKUPIHCS9HS")},
        {QStringLiteral("uk"), QStringLiteral("A1F83G8C2ARO7P")},
        {QStringLiteral("nl"), QStringLiteral("A1805IZSGTT6HS")},
        {QStringLiteral("se"), QStringLiteral("A2NODRKZP88ZB9")},
        {QStringLiteral("pl"), QStringLiteral("A1C3SOZRARQ6R3")},
        {QStringLiteral("be"), QStringLiteral("AMEN7PMS3EDWL")},
        {QStringLiteral("ie"), QStringLiteral("A28R8C7NBKEWEA")},
        {QStringLiteral("tr"), QStringLiteral("A33AVAJ2PDY3EV")},
        {QStringLiteral("us"), QStringLiteral("ATVPDKIKX0DER")},
        {QStringLiteral("ca"), QStringLiteral("A2EUQ1WTGCTBG2")},
        {QStringLiteral("mx"), QStringLiteral("A1AM78C64UM0Y8")},
        {QStringLiteral("jp"), QStringLiteral("A1VC38T7YXB528")},
        {QStringLiteral("ae"), QStringLiteral("A2VIGQ35RCS4UG")},
        {QStringLiteral("sa"), QStringLiteral("A17E79C6D8DWNP")},
    };
    return kMap.value(codeLower);
}

QImage padImageToMinHeight(const QImage &src, int minH, const QColor &fillColor)
{
    if (src.isNull() || src.height() >= minH)
        return src;
    QImage padded(src.width(), minH, QImage::Format_ARGB32);
    padded.fill(fillColor);
    QPainter p(&padded);
    p.drawImage(0, (minH - src.height()) / 2, src);
    p.end();
    return padded;
}

QImage appendNarrowSizingNote(const QImage &img)
{
    const QString note = QObject::tr("Narrow sizing — order 1–2 sizes up for regular-width feet");
    const int stripH = 36;
    const QColor bg(QStringLiteral("#e8f6f3"));
    const QColor textColor(QStringLiteral("#2a6b64"));

    QImage out(img.width(), img.height() + stripH, QImage::Format_ARGB32);
    out.fill(bg);

    QPainter p(&out);
    p.drawImage(0, 0, img);

    QFont f(QStringLiteral("Arial"), 11, QFont::Normal, /*italic=*/true);
    p.setFont(f);
    p.setPen(textColor);
    p.drawText(QRect(0, img.height(), img.width(), stripH), Qt::AlignCenter, note);
    p.end();
    return out;
}

QByteArray imageToPngBytes(const QImage &img)
{
    QByteArray ba;
    QBuffer buf(&ba);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return ba;
}

QString stripQaPrefix(const QString &line)
{
    static const QRegularExpression re(QStringLiteral("^(?:[QqAa]|[سج])\\s*:\\s*"));
    return QString(line).remove(re).trimmed();
}

bool isImageSlotEnabledForColor(const QList<APlusUnitImageRef> &allImages,
                                const QStringList &allColorKeys,
                                int row, int col)
{
    if (row < 0 || row >= allImages.size()) return false;
    if (col < 0 || col >= allColorKeys.size()) return false;
    const QString &id = allImages.at(row).id;
    static const QString kColorPrefix  = QStringLiteral("image_color_");
    static const QString kDetailPrefix = QStringLiteral("image_detail_");
    const bool isColorSlot  = id.startsWith(kColorPrefix);
    const bool isDetailSlot = id.startsWith(kDetailPrefix);
    if (!isColorSlot && !isDetailSlot) return true;

    const QString imageKey = isColorSlot
        ? APlusBatchRefresher::colorSafeId(id.mid(kColorPrefix.size()))
        : APlusBatchRefresher::colorSafeId(id.mid(kDetailPrefix.size()));
    const QString &colKey = allColorKeys.at(col);
    if (colKey.isEmpty() || imageKey == colKey) return true;

    for (const QString &k : allColorKeys)
        if (!k.isEmpty() && imageKey == k)
            return false;

    const QString &sameTypePrefix = isColorSlot ? kColorPrefix : kDetailPrefix;
    for (int r = 0; r < allImages.size(); ++r) {
        if (r == row) continue;
        const QString &rid = allImages.at(r).id;
        if (!rid.startsWith(sameTypePrefix)) continue;
        if (APlusBatchRefresher::colorSafeId(rid.mid(sameTypePrefix.size())) == colKey)
            return false;
    }
    return true;
}

class TreeSizingCatalogGateway final : public IAPlusCatalogGateway {
public:
    explicit TreeSizingCatalogGateway(AmazonCatalogApi *api) : m_api(api) {}

    QCoro::Task<void> fetchProduct(QString parentAsin,
                                   APlusCatalogProductInfo *out) override
    {
        *out = APlusCatalogProductInfo{};
        if (!m_api) {
            out->error = QStringLiteral("No AmazonCatalogApi configured.");
            co_return;
        }

        // Fresh temp directory + fresh TreeSizingAsins per product so zero state leaks across products.
        QTemporaryDir tempDir;
        auto tree = std::make_unique<TreeSizingAsins>(QDir(tempDir.path()));
        tree->setApiClient(m_api);

        QString capturedError;
        QObject::connect(tree.get(), &TreeSizingAsins::loadError,
            [&capturedError](const QString &msg) { capturedError = msg; });

        QObject::connect(tree.get(), &TreeSizingAsins::attributesFetched,
            [out](QStringList, QStringList, QString, QString pAsin, QString title,
                  QStringList shoeWidths, QString, QString) {
                out->parentAsin = pAsin;
                out->title = title;
                out->shoeWidths = shoeWidths;
            });

        QObject::connect(tree.get(), &TreeSizingAsins::variantImagesFetched,
            [out](QList<QPair<QString, QStringList>> colorImages) {
                out->colorNames.clear();
                for (const auto &p : colorImages)
                    if (!p.first.isEmpty())
                        out->colorNames.append(p.first);
            });

        QObject::connect(tree.get(), &TreeSizingAsins::colorAsinsReady,
            [out](QMap<QString, QStringList> map) {
                out->colorToAsins = std::move(map);
            });

        QObject::connect(tree.get(), &TreeSizingAsins::marketplacesChecked,
            [out](QStringList codes) {
                out->activeMarketplaceIds.clear();
                QSet<QString> seen;
                for (const QString &raw : codes) {
                    const QString lower = raw.trimmed().toLower();
                    if (lower.contains(QLatin1String("(missing)")))
                        continue;
                    const QString mpId = countryCodeToMarketplaceId(lower);
                    if (!mpId.isEmpty() && !seen.contains(mpId)) {
                        seen.insert(mpId);
                        out->activeMarketplaceIds.append(mpId);
                    }
                }
            });

        co_await tree->load(parentAsin);

        // Extract child sizes from the fresh model for smallestSizeAsin() doc naming.
        const int famCount = tree->rowCount();
        for (int f = 0; f < famCount; ++f) {
            const QModelIndex famIdx = tree->index(f, 0);
            const int childCount = tree->rowCount(famIdx);
            for (int c = 0; c < childCount; ++c) {
                const QString a = tree->data(tree->index(c, TreeSizingAsins::ASIN, famIdx)).toString().trimmed();
                const QString sz = tree->data(tree->index(c, TreeSizingAsins::Size, famIdx)).toString().trimmed();
                if (!a.isEmpty())
                    out->asinToSize.insert(a, sz);
            }
        }

        if (out->parentAsin.isEmpty() && out->colorToAsins.isEmpty()) {
            out->ok = false;
            out->error = capturedError.isEmpty()
                ? QStringLiteral("Catalog returned empty variation family for %1").arg(parentAsin)
                : capturedError;
            co_return;
        }

        // Verify per-marketplace existence on a probe child ASIN so we never enqueue
        // marketplaces (e.g. NL/SE/PL/BE/IE) where this product is not listed in catalog.
        QString probeChild;
        for (auto it = out->colorToAsins.constBegin(); it != out->colorToAsins.constEnd(); ++it) {
            if (!it.value().isEmpty()) {
                probeChild = it.value().first();
                break;
            }
        }
        if (!probeChild.isEmpty() && !out->activeMarketplaceIds.isEmpty()) {
            QStringList verifiedMps;
            for (int i = 0; i < out->activeMarketplaceIds.size(); ++i) {
                const QString mpId = out->activeMarketplaceIds.at(i);
                if (i > 0) {
                    QTimer t;
                    t.setSingleShot(true);
                    t.start(300);
                    co_await qCoro(t).waitForTimeout();
                }
                m_api->clearLastError();
                bool exists = false;
                co_await m_api->checkAsinExists(probeChild, mpId, &exists);
                const QString err = m_api->lastError();
                if (!exists && (err.contains(QStringLiteral("429"))
                                || err.contains(QStringLiteral("503"))
                                || err.contains(QStringLiteral("QuotaExceeded"), Qt::CaseInsensitive)
                                || err.contains(QStringLiteral("TooManyRequests"), Qt::CaseInsensitive))) {
                    out->ok = false;
                    out->error = QStringLiteral("Throttled during checkAsinExists(%1, %2): %3")
                                     .arg(probeChild, mpId, err);
                    co_return;
                }
                if (exists)
                    verifiedMps.append(mpId);
            }
            out->activeMarketplaceIds = verifiedMps;
        }

        out->ok = true;
        co_return;
    }

private:
    AmazonCatalogApi *m_api = nullptr;
};

class AmazonAplusUploadGateway final : public IAPlusUploadGateway {
public:
    explicit AmazonAplusUploadGateway(AmazonAplusApi *api) : m_api(api) {}

    QString lastError() const override { return m_api ? m_api->lastError() : QStringLiteral("No API"); }
    int lastHttpStatus() const override { return m_api ? m_api->lastHttpStatus() : 0; }
    QString lastErrorCode() const override { return m_api ? m_api->lastErrorCode() : QString{}; }
    int lastRetryAfterSecs() const override { return m_api ? m_api->lastRetryAfterSecs() : 0; }
    QString lastRateLimit() const override { return m_api ? m_api->lastRateLimit() : QString{}; }
    QString lastRequestId() const override { return m_api ? m_api->lastRequestId() : QString{}; }
    AmazonAplusApi::ErrorKind lastErrorKind() const override {
        return m_api ? m_api->lastErrorKind() : AmazonAplusApi::ErrorKind::Other;
    }

    QCoro::Task<void> probeContentDocumentAccess(QString marketplaceId, int *httpStatus) override {
        co_await m_api->probeContentDocumentAccess(marketplaceId, httpStatus);
    }
    QCoro::Task<void> uploadImage(QString marketplaceId, QByteArray imageBytes,
                                  QString contentType, QString *out) override {
        co_await m_api->uploadImage(marketplaceId, imageBytes, contentType, out);
    }
    QCoro::Task<void> createContentDocument(QString marketplaceId, QJsonObject contentDocument,
                                            QString *out) override {
        co_await m_api->createContentDocument(marketplaceId, contentDocument, out);
    }
    QCoro::Task<void> postAsinRelations(QString contentReferenceKey, QString marketplaceId,
                                        QStringList asins, bool *success) override {
        co_await m_api->postAsinRelations(contentReferenceKey, marketplaceId, asins, success);
    }
    QCoro::Task<void> validateContentDocumentAsinRelations(
        QString contentReferenceKey, QString marketplaceId, QJsonObject contentDocument,
        QStringList asins, QStringList *errors, QStringList *warnings) override {
        co_await m_api->validateContentDocumentAsinRelations(
            contentReferenceKey, marketplaceId, contentDocument, asins, errors, warnings);
    }
    QCoro::Task<void> submitForApproval(QString contentReferenceKey, QString marketplaceId,
                                        bool *success, QStringList *blockedKeywords) override {
        co_await m_api->submitForApproval(contentReferenceKey, marketplaceId, success, blockedKeywords);
    }

private:
    AmazonAplusApi *m_api = nullptr;
};

} // namespace

std::unique_ptr<IAPlusCatalogGateway> makeTreeSizingCatalogGateway(AmazonCatalogApi *catalogApi)
{
    return std::make_unique<TreeSizingCatalogGateway>(catalogApi);
}

std::unique_ptr<IAPlusUploadGateway> makeAmazonAplusUploadGateway(AmazonAplusApi *aplusApi)
{
    return std::make_unique<AmazonAplusUploadGateway>(aplusApi);
}

// ---------------------------------------------------------------------------
// JSON serialization for APlusBatchUnit / FolderRecord / Journal
// ---------------------------------------------------------------------------

QJsonObject APlusBatchUnit::toJson() const
{
    QJsonArray asinsArr;
    for (const QString &a : childAsins) asinsArr.append(a);

    QJsonArray imgsArr;
    for (const auto &im : imageElements) {
        imgsArr.append(QJsonObject{
            {QStringLiteral("id"), im.id},
            {QStringLiteral("displayName"), im.displayName},
            {QStringLiteral("path"), im.path}
        });
    }

    QJsonArray kwArr;
    for (const QString &k : blockedKeywords) kwArr.append(k);

    return QJsonObject{
        {QStringLiteral("unitId"), unitId},
        {QStringLiteral("folderName"), folderName},
        {QStringLiteral("productDirPath"), productDirPath},
        {QStringLiteral("parentAsin"), parentAsin},
        {QStringLiteral("title"), title},
        {QStringLiteral("marketplaceId"), marketplaceId},
        {QStringLiteral("locale"), locale},
        {QStringLiteral("colorName"), colorName},
        {QStringLiteral("colorKey"), colorKey},
        {QStringLiteral("childAsins"), asinsArr},
        {QStringLiteral("docName"), docName},
        {QStringLiteral("isNarrow"), isNarrow},
        {QStringLiteral("deltaCm"), deltaCm},
        {QStringLiteral("regenTimestampIso"), regenTimestamp.isValid() ? regenTimestamp.toString(Qt::ISODate) : QString{}},
        {QStringLiteral("sizeChartElementId"), sizeChartElementId},
        {QStringLiteral("sizeChartDisplayName"), sizeChartDisplayName},
        {QStringLiteral("sizeChartPath"), sizeChartPath},
        {QStringLiteral("imageElements"), imgsArr},
        {QStringLiteral("faqPath"), faqPath},
        {QStringLiteral("status"), status},
        {QStringLiteral("contentReferenceKey"), contentReferenceKey},
        {QStringLiteral("lastError"), lastError},
        {QStringLiteral("lastHttpStatus"), lastHttpStatus},
        {QStringLiteral("blockedKeywords"), kwArr},
        {QStringLiteral("attempts"), attempts},
        {QStringLiteral("updatedAtIso"), updatedAt.isValid() ? updatedAt.toString(Qt::ISODate) : QString{}}
    };
}

APlusBatchUnit APlusBatchUnit::fromJson(const QJsonObject &obj)
{
    APlusBatchUnit u;
    u.unitId               = obj.value(QStringLiteral("unitId")).toString();
    u.folderName           = obj.value(QStringLiteral("folderName")).toString();
    u.productDirPath       = obj.value(QStringLiteral("productDirPath")).toString();
    u.parentAsin           = obj.value(QStringLiteral("parentAsin")).toString();
    u.title                = obj.value(QStringLiteral("title")).toString();
    u.marketplaceId        = obj.value(QStringLiteral("marketplaceId")).toString();
    u.locale               = obj.value(QStringLiteral("locale")).toString();
    u.colorName            = obj.value(QStringLiteral("colorName")).toString();
    u.colorKey             = obj.value(QStringLiteral("colorKey")).toString();
    for (const QJsonValue &v : obj.value(QStringLiteral("childAsins")).toArray())
        u.childAsins.append(v.toString());
    u.docName              = obj.value(QStringLiteral("docName")).toString();
    u.isNarrow             = obj.value(QStringLiteral("isNarrow")).toBool();
    u.deltaCm              = obj.value(QStringLiteral("deltaCm")).toDouble(-1.0);
    u.regenTimestamp       = QDateTime::fromString(obj.value(QStringLiteral("regenTimestampIso")).toString(), Qt::ISODate);
    u.sizeChartElementId   = obj.value(QStringLiteral("sizeChartElementId")).toString();
    u.sizeChartDisplayName = obj.value(QStringLiteral("sizeChartDisplayName")).toString();
    u.sizeChartPath        = obj.value(QStringLiteral("sizeChartPath")).toString();
    for (const QJsonValue &v : obj.value(QStringLiteral("imageElements")).toArray()) {
        const QJsonObject o = v.toObject();
        u.imageElements.append({
            o.value(QStringLiteral("id")).toString(),
            o.value(QStringLiteral("displayName")).toString(),
            o.value(QStringLiteral("path")).toString()
        });
    }
    u.faqPath             = obj.value(QStringLiteral("faqPath")).toString();
    u.status              = obj.value(QStringLiteral("status")).toString(QStringLiteral("pending"));
    u.contentReferenceKey = obj.value(QStringLiteral("contentReferenceKey")).toString();
    u.lastError           = obj.value(QStringLiteral("lastError")).toString();
    u.lastHttpStatus      = obj.value(QStringLiteral("lastHttpStatus")).toInt();
    for (const QJsonValue &v : obj.value(QStringLiteral("blockedKeywords")).toArray())
        u.blockedKeywords.append(v.toString());
    u.attempts            = obj.value(QStringLiteral("attempts")).toInt();
    u.updatedAt           = QDateTime::fromString(obj.value(QStringLiteral("updatedAtIso")).toString(), Qt::ISODate);
    return u;
}

QJsonObject APlusPlannedFolderRecord::toJson() const
{
    auto toArr = [](const QStringList &list) {
        QJsonArray a;
        for (const QString &s : list) a.append(s);
        return a;
    };
    return QJsonObject{
        {QStringLiteral("folderName"), folderName},
        {QStringLiteral("parentAsin"), parentAsin},
        {QStringLiteral("status"), status},
        {QStringLiteral("note"), note},
        {QStringLiteral("isNarrow"), isNarrow},
        {QStringLiteral("deltaCm"), deltaCm},
        {QStringLiteral("shoeWidths"), toArr(shoeWidths)},
        {QStringLiteral("marketplaces"), toArr(marketplaces)},
        {QStringLiteral("colors"), toArr(colors)},
        {QStringLiteral("unitCount"), unitCount}
    };
}

APlusPlannedFolderRecord APlusPlannedFolderRecord::fromJson(const QJsonObject &obj)
{
    auto fromArr = [](const QJsonArray &a) {
        QStringList l;
        for (const QJsonValue &v : a) l.append(v.toString());
        return l;
    };
    APlusPlannedFolderRecord r;
    r.folderName   = obj.value(QStringLiteral("folderName")).toString();
    r.parentAsin   = obj.value(QStringLiteral("parentAsin")).toString();
    r.status       = obj.value(QStringLiteral("status")).toString();
    r.note         = obj.value(QStringLiteral("note")).toString();
    r.isNarrow     = obj.value(QStringLiteral("isNarrow")).toBool();
    r.deltaCm      = obj.value(QStringLiteral("deltaCm")).toDouble(-1.0);
    r.shoeWidths   = fromArr(obj.value(QStringLiteral("shoeWidths")).toArray());
    r.marketplaces = fromArr(obj.value(QStringLiteral("marketplaces")).toArray());
    r.colors       = fromArr(obj.value(QStringLiteral("colors")).toArray());
    r.unitCount    = obj.value(QStringLiteral("unitCount")).toInt();
    return r;
}

bool APlusBatchJournal::saveAtomically(const QString &filePath, QString *errorOut) const
{
    auto toArr = [](const QStringList &list) {
        QJsonArray a;
        for (const QString &s : list) a.append(s);
        return a;
    };
    QJsonArray foldersArr;
    for (const auto &f : folders) foldersArr.append(f.toJson());
    QJsonArray unitsArr;
    for (const auto &u : units) unitsArr.append(u.toJson());

    const QJsonObject root{
        {QStringLiteral("cutoffIso"), cutoff.isValid() ? cutoff.toString(Qt::ISODate) : QString{}},
        {QStringLiteral("plannedAtIso"), plannedAt.isValid() ? plannedAt.toString(Qt::ISODate) : QString{}},
        {QStringLiteral("lastPausedAtIso"), lastPausedAt.isValid() ? lastPausedAt.toString(Qt::ISODate) : QString{}},
        {QStringLiteral("lastPauseReason"), lastPauseReason},
        {QStringLiteral("lastRetryAfterSecs"), lastRetryAfterSecs},
        {QStringLiteral("lastRequestId"), lastRequestId},
        {QStringLiteral("skippedMenShoes"), toArr(skippedMenShoes)},
        {QStringLiteral("skippedAfterCutoff"), toArr(skippedAfterCutoff)},
        {QStringLiteral("skippedNeverUploaded"), toArr(skippedNeverUploaded)},
        {QStringLiteral("folders"), foldersArr},
        {QStringLiteral("units"), unitsArr}
    };

    const QFileInfo fi(filePath);
    QDir().mkpath(fi.absolutePath());
    QSaveFile f(filePath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (errorOut) *errorOut = QStringLiteral("Failed to open %1 for writing: %2").arg(filePath, f.errorString());
        return false;
    }
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!f.commit()) {
        if (errorOut) *errorOut = QStringLiteral("Failed to commit %1: %2").arg(filePath, f.errorString());
        return false;
    }
    return true;
}

bool APlusBatchJournal::load(const QString &filePath, APlusBatchJournal *out, QString *errorOut)
{
    *out = APlusBatchJournal{};
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) {
        if (errorOut) *errorOut = QStringLiteral("Cannot open journal %1: %2").arg(filePath, f.errorString());
        return false;
    }
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        if (errorOut) *errorOut = QStringLiteral("Invalid JSON in %1: %2").arg(filePath, pe.errorString());
        return false;
    }
    const QJsonObject root = doc.object();
    auto fromArr = [](const QJsonArray &a) {
        QStringList l;
        for (const QJsonValue &v : a) l.append(v.toString());
        return l;
    };
    out->cutoff               = QDateTime::fromString(root.value(QStringLiteral("cutoffIso")).toString(), Qt::ISODate);
    out->plannedAt            = QDateTime::fromString(root.value(QStringLiteral("plannedAtIso")).toString(), Qt::ISODate);
    out->lastPausedAt         = QDateTime::fromString(root.value(QStringLiteral("lastPausedAtIso")).toString(), Qt::ISODate);
    out->lastPauseReason      = root.value(QStringLiteral("lastPauseReason")).toString();
    out->lastRetryAfterSecs   = root.value(QStringLiteral("lastRetryAfterSecs")).toInt();
    out->lastRequestId        = root.value(QStringLiteral("lastRequestId")).toString();
    out->skippedMenShoes      = fromArr(root.value(QStringLiteral("skippedMenShoes")).toArray());
    out->skippedAfterCutoff   = fromArr(root.value(QStringLiteral("skippedAfterCutoff")).toArray());
    out->skippedNeverUploaded = fromArr(root.value(QStringLiteral("skippedNeverUploaded")).toArray());
    for (const QJsonValue &v : root.value(QStringLiteral("folders")).toArray())
        out->folders.append(APlusPlannedFolderRecord::fromJson(v.toObject()));
    for (const QJsonValue &v : root.value(QStringLiteral("units")).toArray())
        out->units.append(APlusBatchUnit::fromJson(v.toObject()));
    return true;
}

// ---------------------------------------------------------------------------
// Static helpers
// ---------------------------------------------------------------------------

APlusBatchRefresher::APlusBatchRefresher(const QDir &workingDir,
                                         std::atomic<bool> *stopFlag,
                                         LogCallback logCb)
    : m_workingDir(workingDir)
    , m_stopFlag(stopFlag)
    , m_logCb(std::move(logCb))
{
}

QDateTime APlusBatchRefresher::defaultCutoff()
{
    // Commit 9cb0ae1: Sun Nov 8 10:46:09 2026 +0100 (local time, matching aplus/uploadedAt)
    return QDateTime(QDate(2026, 11, 8), QTime(10, 46, 9));
}

bool APlusBatchRefresher::isNarrowOnlyShoe(const QStringList &shoeWidths)
{
    if (shoeWidths.isEmpty())
        return false;
    for (const QString &w : shoeWidths) {
        const QString l = w.trimmed().toLower();
        const bool narrow = (l == QLatin1String("n"))
                         || l.contains(QLatin1String("narrow"))
                         || l.contains(QLatin1String("slim"))
                         || l.contains(QStringLiteral("étroit"))
                         || l.contains(QLatin1String("etroit"))
                         || l.contains(QLatin1String("schmal"));
        if (!narrow)
            return false;
    }
    return true;
}

bool APlusBatchRefresher::isPathStrictlyInsideDir(const QString &filePath, const QDir &dir)
{
    if (filePath.isEmpty())
        return false;
    const QString canonDir = dir.canonicalPath();
    if (canonDir.isEmpty())
        return false;
    const QFileInfo fi(filePath);
    if (!fi.exists())
        return false;
    const QString canonFile = fi.canonicalFilePath();
    if (canonFile.isEmpty())
        return false;
    const QString prefix = canonDir.endsWith(QLatin1Char('/'))
        ? canonDir : (canonDir + QLatin1Char('/'));
    return canonFile.startsWith(prefix);
}

QString APlusBatchRefresher::colorSafeId(const QString &color)
{
    QString r;
    for (const QChar &c : color.toLower())
        if (c.isLetterOrNumber())
            r += c;
    return r;
}

QList<APlusUnitImageRef> APlusBatchRefresher::selectImagesForColor(
    const QList<APlusUnitImageRef> &allImages,
    const QStringList &allColorKeys,
    int targetColorIdx,
    bool hasSizeChart,
    bool hasFaq)
{
    int budget = 5;
    if (hasSizeChart) --budget;
    if (hasFaq) --budget;
    budget = qMax(0, budget);

    QList<APlusUnitImageRef> out;
    for (int row = 0; row < allImages.size() && out.size() < budget; ++row) {
        if (isImageSlotEnabledForColor(allImages, allColorKeys, row, targetColorIdx))
            out.append(allImages.at(row));
    }
    return out;
}

QString APlusBatchRefresher::smallestSizeAsin(const QStringList &asinList,
                                              const QMap<QString, QString> &asinToSize)
{
    if (asinList.isEmpty()) return {};
    if (asinList.size() == 1) return asinList.first();

    static const QStringList kLetterOrder = {
        QStringLiteral("XXXS"), QStringLiteral("XXS"), QStringLiteral("XS"),
        QStringLiteral("S"),    QStringLiteral("M"),   QStringLiteral("L"),
        QStringLiteral("XL"),   QStringLiteral("XXL"), QStringLiteral("XXXL"),
        QStringLiteral("3XL"),  QStringLiteral("4XL"), QStringLiteral("5XL")
    };

    QList<QPair<QString, QString>> sizeToAsin;
    for (const QString &asin : asinList) {
        const QString sz = asinToSize.value(asin).trimmed();
        if (!sz.isEmpty())
            sizeToAsin.append({sz, asin});
    }
    if (sizeToAsin.isEmpty())
        return asinList.first();

    std::sort(sizeToAsin.begin(), sizeToAsin.end(),
        [](const QPair<QString, QString> &a, const QPair<QString, QString> &b) {
            static const QRegularExpression kNumRe(QStringLiteral(R"((\d+(?:[.,]\d+)?))"));
            const auto ma = kNumRe.match(a.first);
            const auto mb = kNumRe.match(b.first);
            if (ma.hasMatch() && mb.hasMatch()) {
                const double da = ma.captured(1).replace(QLatin1Char(','), QLatin1Char('.')).toDouble();
                const double db = mb.captured(1).replace(QLatin1Char(','), QLatin1Char('.')).toDouble();
                if (da != db) return da < db;
            }
            const int ia = kLetterOrder.indexOf(a.first.toUpper());
            const int ib = kLetterOrder.indexOf(b.first.toUpper());
            if (ia >= 0 && ib >= 0) return ia < ib;
            return a.first < b.first;
        });
    return sizeToAsin.first().second;
}

QString APlusBatchRefresher::sizeChartTitle(const QString &locale)
{
    static const QHash<QString, QString> t{
        {QStringLiteral("fr-FR"), QStringLiteral("Tableau des tailles")},
        {QStringLiteral("fr-BE"), QStringLiteral("Tableau des tailles")},
        {QStringLiteral("de-DE"), QStringLiteral("Größentabelle")},
        {QStringLiteral("it-IT"), QStringLiteral("Tabella delle taglie")},
        {QStringLiteral("es-ES"), QStringLiteral("Tabla de tallas")},
        {QStringLiteral("es-MX"), QStringLiteral("Tabla de tallas")},
        {QStringLiteral("nl-NL"), QStringLiteral("Maattabel")},
        {QStringLiteral("sv-SE"), QStringLiteral("Storlekstabell")},
        {QStringLiteral("pl-PL"), QStringLiteral("Tabela rozmiarów")},
        {QStringLiteral("tr-TR"), QStringLiteral("Beden tablosu")},
        {QStringLiteral("ja-JP"), QStringLiteral("サイズ表")},
        {QStringLiteral("en-GB"), QStringLiteral("Size guide")},
        {QStringLiteral("en-IE"), QStringLiteral("Size guide")},
        {QStringLiteral("en-AE"), QStringLiteral("Size guide")},
        {QStringLiteral("en-SA"), QStringLiteral("Size guide")},
        {QStringLiteral("en-US"), QStringLiteral("Size chart")},
        {QStringLiteral("en-CA"), QStringLiteral("Size chart")},
        {QStringLiteral("ar-SA"), QStringLiteral("جدول المقاسات")},
        {QStringLiteral("ar-AE"), QStringLiteral("جدول المقاسات")},
    };
    const QString val = t.value(locale, QStringLiteral("Size chart"));
    return locale.startsWith(QLatin1String("ar"), Qt::CaseInsensitive) ? val : val.toUpper();
}

QString APlusBatchRefresher::apparelSlogan(const QString &locale)
{
    static const QHash<QString, QString> t{
        {QStringLiteral("fr-FR"), QStringLiteral("Réveillez votre aura")},
        {QStringLiteral("fr-BE"), QStringLiteral("Réveillez votre aura")},
        {QStringLiteral("de-DE"), QStringLiteral("Entfalte deine Ausstrahlung")},
        {QStringLiteral("it-IT"), QStringLiteral("Esalta la tua aura")},
        {QStringLiteral("es-ES"), QStringLiteral("Eleva tu aura")},
        {QStringLiteral("es-MX"), QStringLiteral("Eleva tu aura")},
        {QStringLiteral("nl-NL"), QStringLiteral("Straal je aura uit")},
        {QStringLiteral("sv-SE"), QStringLiteral("Väck din aura")},
        {QStringLiteral("pl-PL"), QStringLiteral("Obudź swoją aurę")},
        {QStringLiteral("tr-TR"), QStringLiteral("Auranı yükselt")},
        {QStringLiteral("ja-JP"), QStringLiteral("オーラを高める")},
        {QStringLiteral("en-GB"), QStringLiteral("Raise your aura")},
        {QStringLiteral("en-IE"), QStringLiteral("Raise your aura")},
        {QStringLiteral("en-AE"), QStringLiteral("Raise your aura")},
        {QStringLiteral("en-SA"), QStringLiteral("Raise your aura")},
        {QStringLiteral("en-US"), QStringLiteral("Raise your aura")},
        {QStringLiteral("en-CA"), QStringLiteral("Raise your aura")},
        {QStringLiteral("ar-SA"), QStringLiteral("ارتقِ بحضورك")},
        {QStringLiteral("ar-AE"), QStringLiteral("ارتقِ بحضورك")},
    };
    const QString val = t.value(locale, QStringLiteral("Raise your aura"));
    return locale.startsWith(QLatin1String("ar"), Qt::CaseInsensitive) ? val : val.toUpper();
}

QJsonObject APlusBatchRefresher::buildImageModule(const QString &uploadId,
                                                  const QString &caption,
                                                  int imgWidth, int imgHeight,
                                                  const QString &headline)
{
    const QString safeCaption = QString(caption)
        .replace(QChar(0x2014), QLatin1Char('-'))
        .replace(QChar(0x2013), QLatin1Char('-'));
    const QString safeHeadline = QString(headline)
        .replace(QChar(0x2014), QLatin1Char('-'))
        .replace(QChar(0x2013), QLatin1Char('-'));
    QJsonObject inner;
    if (!safeHeadline.isEmpty()) {
        inner[QStringLiteral("headline")] = QJsonObject{
            {QStringLiteral("value"), safeHeadline},
            {QStringLiteral("decoratorSet"), QJsonArray{}}
        };
    }
    inner[QStringLiteral("block")] = QJsonObject{
        {QStringLiteral("image"), QJsonObject{
            {QStringLiteral("uploadDestinationId"), uploadId},
            {QStringLiteral("altText"), safeCaption},
            {QStringLiteral("imageCropSpecification"), QJsonObject{
                {QStringLiteral("size"), QJsonObject{
                    {QStringLiteral("width"),  QJsonObject{{QStringLiteral("value"), imgWidth},  {QStringLiteral("units"), QStringLiteral("pixels")}}},
                    {QStringLiteral("height"), QJsonObject{{QStringLiteral("value"), imgHeight}, {QStringLiteral("units"), QStringLiteral("pixels")}}}
                }},
                {QStringLiteral("offset"), QJsonObject{
                    {QStringLiteral("x"), QJsonObject{{QStringLiteral("value"), 0}, {QStringLiteral("units"), QStringLiteral("pixels")}}},
                    {QStringLiteral("y"), QJsonObject{{QStringLiteral("value"), 0}, {QStringLiteral("units"), QStringLiteral("pixels")}}}
                }}
            }}
        }},
        {QStringLiteral("body"), QJsonObject{
            {QStringLiteral("textList"), QJsonArray{}}
        }}
    };
    return QJsonObject{
        {QStringLiteral("contentModuleType"), QStringLiteral("STANDARD_HEADER_IMAGE_TEXT")},
        {QStringLiteral("standardHeaderImageText"), inner}
    };
}

QJsonObject APlusBatchRefresher::buildFaqModule(const QString &text, const QString &locale)
{
    QJsonArray textList;
    const QStringList pairs = text.split(QStringLiteral("\n\n"), Qt::SkipEmptyParts);
    for (const QString &pair : pairs) {
        const QStringList lines = pair.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        const QString question = lines.isEmpty() ? QString{} : stripQaPrefix(lines[0]);
        const QString answer   = lines.size() > 1 ? stripQaPrefix(lines[1]) : QString{};
        if (question.isEmpty()) continue;

        const QString sep      = answer.isEmpty() ? QString{} : QStringLiteral(" ");
        const QString combined = (question + sep + answer).left(2000);
        const int qLen         = qMin(question.length(), combined.length());
        textList.append(QJsonObject{
            {QStringLiteral("value"), combined},
            {QStringLiteral("decoratorSet"), QJsonArray{
                QJsonObject{{QStringLiteral("type"),   QStringLiteral("STYLE_BOLD")},
                            {QStringLiteral("offset"), 0},
                            {QStringLiteral("length"), qLen}}
            }}
        });
    }
    if (textList.isEmpty()) {
        textList.append(QJsonObject{
            {QStringLiteral("value"), text.left(2000)},
            {QStringLiteral("decoratorSet"), QJsonArray{}}
        });
    }
    const QString headline = locale.startsWith(QLatin1String("ar"), Qt::CaseInsensitive)
        ? QStringLiteral("الأسئلة الشائعة")
        : QStringLiteral("FAQ");
    return QJsonObject{
        {QStringLiteral("contentModuleType"), QStringLiteral("STANDARD_TEXT")},
        {QStringLiteral("standardText"), QJsonObject{
            {QStringLiteral("headline"), QJsonObject{
                {QStringLiteral("value"), headline},
                {QStringLiteral("decoratorSet"), QJsonArray{}}
            }},
            {QStringLiteral("body"), QJsonObject{
                {QStringLiteral("textList"), textList}
            }}
        }}
    };
}

QString APlusBatchRefresher::journalPath() const
{
    return m_workingDir.filePath(QStringLiteral("sizing/aplus_refresh_journal.json"));
}

QString APlusBatchRefresher::planSummaryPath() const
{
    return m_workingDir.filePath(QStringLiteral("sizing/aplus_refresh_plan.txt"));
}

QString APlusBatchRefresher::pauseSentinelPath() const
{
    return m_workingDir.filePath(QStringLiteral("sizing/PAUSE"));
}

bool APlusBatchRefresher::_isPauseRequested() const
{
    if (m_stopFlag && m_stopFlag->load(std::memory_order_relaxed))
        return true;
    return QFileInfo::exists(pauseSentinelPath());
}

QCoro::Task<void> APlusBatchRefresher::_cancellableDelay(int ms) const
{
    if (ms <= 0)
        co_return;
    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < ms && !_isPauseRequested()) {
        QTimer timer;
        timer.setSingleShot(true);
        timer.start(qMin(100, ms - static_cast<int>(elapsed.elapsed())));
        co_await qCoro(timer).waitForTimeout();
    }
}

void APlusBatchRefresher::_log(const QString &msg) const
{
    if (m_logCb)
        m_logCb(msg);
}

// ---------------------------------------------------------------------------
// Step 1: Scan sizing folders (Women's shoes uploaded before 9cb0ae1)
// ---------------------------------------------------------------------------

APlusScanSummary APlusBatchRefresher::scanEligibleFolders(const QDateTime &cutoff,
                                                          const QString &onlyFolder) const
{
    APlusScanSummary summary;
    const QDir sizingDir(m_workingDir.filePath(QStringLiteral("sizing")));
    if (!sizingDir.exists())
        return summary;

    static const QRegularExpression kAsinRe(QStringLiteral("^[A-Z0-9]{10}$"));
    const QFileInfoList dirs = sizingDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &fi : dirs) {
        const QString folderName = fi.fileName();
        if (folderName == QLatin1String("factorized-size-tables"))
            continue;
        if (!onlyFolder.isEmpty() && folderName != onlyFolder)
            continue;

        const QString iniPath = fi.filePath() + QStringLiteral("/settings.ini");
        if (!QFileInfo::exists(iniPath))
            continue;

        QSettings ini(iniPath, QSettings::IniFormat);
        const QString sizeType = ini.value(QStringLiteral("sizing/type")).toString().trimmed();
        if (sizeType == kMenShoesDisplayName) {
            summary.skippedMenShoes.append(folderName);
            continue;
        }
        if (sizeType != kWomenShoesDisplayName) {
            summary.skippedOtherCategories.append(folderName);
            continue;
        }

        const QString uploadedStr = ini.value(QStringLiteral("aplus/uploadedAt")).toString().trimmed();
        const QDateTime uploadedAt = uploadedStr.isEmpty()
            ? QDateTime{}
            : QDateTime::fromString(uploadedStr, Qt::ISODate);
        if (!uploadedAt.isValid()) {
            summary.skippedNeverUploaded.append(folderName);
            continue;
        }
        if (uploadedAt >= cutoff) {
            summary.skippedAfterCutoff.append(folderName);
            continue;
        }

        // Collect saved SKU ASINs for ownership verification.
        QStringList savedSkuAsins;
        ini.beginGroup(QStringLiteral("sizing/skus"));
        const QStringList skuKeys = ini.childKeys();
        for (const QString &k : skuKeys) {
            if (kAsinRe.match(k).hasMatch())
                savedSkuAsins.append(k);
        }
        ini.endGroup();

        QString parentAsin = ini.value(QStringLiteral("sizing/parentAsin")).toString().trimmed();
        if (parentAsin.isEmpty()) {
            const int dash = folderName.indexOf(QLatin1Char('-'));
            const QString prefix = (dash > 0) ? folderName.left(dash) : folderName;
            if (kAsinRe.match(prefix).hasMatch())
                parentAsin = prefix;
            else if (!savedSkuAsins.isEmpty())
                parentAsin = savedSkuAsins.first();
        }

        APlusFolderCandidate c;
        c.folderName      = folderName;
        c.productDirPath  = fi.absoluteFilePath();
        c.parentAsin      = parentAsin;
        c.sizeType        = sizeType;
        c.sizeMode        = ini.value(QStringLiteral("sizing/mode"), QStringLiteral("numbers")).toString();
        c.sizeFrom        = ini.value(QStringLiteral("sizing/from")).toString().trimmed();
        c.sizeTo          = ini.value(QStringLiteral("sizing/to")).toString().trimmed();
        c.aplusUploadedAt = uploadedAt;
        c.excludedColors  = ini.value(QStringLiteral("aplus/excluded_colors"))
                                .toString().split(QLatin1Char(','), Qt::SkipEmptyParts);
        c.savedSkuAsins   = savedSkuAsins;
        summary.eligible.append(c);
    }
    return summary;
}

// ---------------------------------------------------------------------------
// Size chart regeneration (Shoes – Women, isolated to productDir/aplus)
// ---------------------------------------------------------------------------

bool APlusBatchRefresher::_regenerateWomenShoeCharts(const QDir &productDir,
                                                     const QString &sizeFrom,
                                                     const QString &sizeTo,
                                                     double deltaCm,
                                                     bool isNarrow,
                                                     QDateTime *outRegenTs,
                                                     QString *outError) const
{
    if (sizeFrom.isEmpty() || sizeTo.isEmpty()) {
        if (outError) *outError = QStringLiteral("Missing sizing/from or sizing/to in settings.ini");
        return false;
    }

    const QDir aplusDir(productDir.filePath(QStringLiteral("aplus")));
    if (!aplusDir.exists()) {
        if (outError) *outError = QStringLiteral("aplus/ directory does not exist");
        return false;
    }

    // One-time backup of index.json before first modification.
    const QString indexPath  = aplusDir.filePath(QStringLiteral("index.json"));
    const QString backupPath = aplusDir.filePath(QStringLiteral("index.json.pre-delta.bak"));
    if (QFileInfo::exists(indexPath) && !QFileInfo::exists(backupPath))
        QFile::copy(indexPath, backupPath);

    APlusContent content;
    content.setDir(aplusDir);
    if (!content.load()) {
        if (outError) *outError = QStringLiteral("Failed to load %1").arg(indexPath);
        return false;
    }

    ShoesWomenCategory cat;
    QMap<QString, MeasurementInput> measurements;
    measurements.insert(QStringLiteral("foot_length"), MeasurementInput{deltaCm, 0.5, 0.0});

    std::unique_ptr<QStandardItemModel> model;
    try {
        model.reset(cat.buildTable(sizeFrom, sizeTo, measurements, nullptr));
    } catch (const std::exception &e) {
        if (outError) *outError = QStringLiteral("buildTable failed (%1..%2): %3")
                                      .arg(sizeFrom, sizeTo, QString::fromUtf8(e.what()));
        return false;
    }
    if (!model) {
        if (outError) *outError = QStringLiteral("buildTable returned null");
        return false;
    }

    const QDateTime regenTs = QDateTime::currentDateTime();
    const QColor tableBg(QStringLiteral("#e8f6f3"));
    static const QString kCmSep = QStringLiteral(" cm / ");

    auto renderAndSaveOne = [&](const QString &elemId,
                                const QString &displayName,
                                const QString &translatedFootLabel,
                                bool keepInches) -> bool {
        // Temporarily swap "Foot length (cm)" row label and strip inches when !keepInches.
        QString savedFootLabel;
        int footRow = -1;
        if (!translatedFootLabel.isEmpty()) {
            for (int r = 0; r < model->rowCount(); ++r) {
                auto *it = model->item(r, 0);
                if (it && it->text().contains(QStringLiteral("Foot length"), Qt::CaseInsensitive)) {
                    footRow = r;
                    savedFootLabel = it->text();
                    it->setText(translatedFootLabel);
                    break;
                }
            }
        }

        QList<QPair<int, int>> inchCells;
        QStringList savedCellTexts;
        if (!keepInches) {
            for (int r = 0; r < model->rowCount(); ++r) {
                for (int c = 1; c < model->columnCount(); ++c) {
                    auto *it = model->item(r, c);
                    if (!it) continue;
                    const int sep = it->text().indexOf(kCmSep);
                    if (sep >= 0) {
                        inchCells.append({r, c});
                        savedCellTexts << it->text();
                        it->setText(it->text().left(sep) + QStringLiteral(" cm"));
                    }
                }
            }
        }

        const QImage img = cat.renderImage(model.get());

        // Restore model cells & labels before saving.
        if (footRow >= 0) {
            if (auto *it = model->item(footRow, 0))
                it->setText(savedFootLabel);
        }
        for (int i = 0; i < inchCells.size(); ++i) {
            if (auto *it = model->item(inchCells[i].first, inchCells[i].second))
                it->setText(savedCellTexts[i]);
        }

        if (img.isNull()) {
            if (outError) *outError = QStringLiteral("renderImage failed for %1").arg(elemId);
            return false;
        }

        aplusDir.mkpath(elemId);
        QImage desktop = padImageToMinHeight(img.scaledToWidth(970, Qt::SmoothTransformation), 400, tableBg);
        QImage mobile  = padImageToMinHeight(img.scaledToWidth(600, Qt::SmoothTransformation), 400, tableBg);
        if (isNarrow) {
            desktop = appendNarrowSizingNote(desktop);
            mobile  = appendNarrowSizingNote(mobile);
        }
        const QString relD = elemId + QStringLiteral("/size_chart.png");
        const QString relM = elemId + QStringLiteral("/size_chart_mobile.png");
        if (!desktop.save(aplusDir.filePath(relD)) || !mobile.save(aplusDir.filePath(relM))) {
            if (outError) *outError = QStringLiteral("Failed to write PNG for %1").arg(elemId);
            return false;
        }

        APlusVersion ver;
        ver.generated   = regenTs;
        ver.desktopFile = relD;
        ver.mobileFile  = relM;
        content.setSingleVersion(elemId, APlusElementType::SizeChart, displayName, ver);
        return true;
    };

    // Exact 6 size chart elements produced by PaneSizing for Shoes – Women
    // (allGroupsAlwaysVisible == true), with deterministic row-label translations.
    if (!renderAndSaveOne(QStringLiteral("size_chart"),     QStringLiteral("Size Chart"),           {},                                    true))  return false;
    if (!renderAndSaveOne(QStringLiteral("size_chart_com"), QStringLiteral("Size Chart (English)"), {},                                    true))  return false;
    if (!renderAndSaveOne(QStringLiteral("size_chart_uk"),  QStringLiteral("Size Chart (English)"), {},                                    true))  return false;
    if (!renderAndSaveOne(QStringLiteral("size_chart_fr"),  QStringLiteral("Size Chart (French)"),  QStringLiteral("Longueur du pied (cm)"), false)) return false;
    if (!renderAndSaveOne(QStringLiteral("size_chart_jp"),  QStringLiteral("Size Chart (Japanese)"), QStringLiteral("足の長さ (cm)"),       false)) return false;
    if (!renderAndSaveOne(QStringLiteral("size_chart_sa"),  QStringLiteral("Size Chart (Arabic)"),  QStringLiteral("طول القدم (سم)"),      false)) return false;

    if (outRegenTs)
        *outRegenTs = regenTs;
    return true;
}

// ---------------------------------------------------------------------------
// Phase 1: runPlan (catalog discovery + local regeneration + journal)
// ---------------------------------------------------------------------------

QCoro::Task<void> APlusBatchRefresher::runPlan(IAPlusCatalogGateway *catalog,
                                               APlusPlanOptions options,
                                               APlusBatchJournal *outJournal)
{
    const QDateTime cutoff = options.cutoff.isValid() ? options.cutoff : defaultCutoff();

    // Load any existing journal so plan is 100% resumable after crash/pause and never
    // loses already-planned folders or already-submitted units unless --force is passed.
    QHash<QString, APlusPlannedFolderRecord> prevFoldersByName;
    QHash<QString, QList<APlusBatchUnit>>    prevUnitsByFolder;
    if (!options.forceReplanSubmitted && QFileInfo::exists(journalPath())) {
        APlusBatchJournal prev;
        if (APlusBatchJournal::load(journalPath(), &prev)) {
            for (const auto &f : std::as_const(prev.folders)) {
                if (f.status == QLatin1String("planned"))
                    prevFoldersByName.insert(f.folderName, f);
            }
            for (const auto &u : std::as_const(prev.units)) {
                if (prevFoldersByName.contains(u.folderName))
                    prevUnitsByFolder[u.folderName].append(u);
            }
        }
    }

    // Global category defaults from {workingDir}/settings.ini (same keys as PaneSizing).
    double defaultRegCorr    = -1.0;
    double defaultNarrowCorr = -1.5;
    {
        QSettings gs(m_workingDir.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
        const QString base = QStringLiteral("sizeCat/") + kWomenShoesDisplayName + QStringLiteral("/foot_length");
        if (gs.contains(base + QStringLiteral("/correction")))
            defaultRegCorr = gs.value(base + QStringLiteral("/correction")).toDouble();
        if (gs.contains(base + QStringLiteral("/narrowCorrection")))
            defaultNarrowCorr = gs.value(base + QStringLiteral("/narrowCorrection")).toDouble();
    }

    const APlusScanSummary scan = scanEligibleFolders(cutoff, options.onlyFolder);
    APlusBatchJournal journal;
    journal.cutoff               = cutoff;
    journal.plannedAt            = QDateTime::currentDateTime();
    journal.skippedMenShoes      = scan.skippedMenShoes;
    journal.skippedAfterCutoff   = scan.skippedAfterCutoff;
    journal.skippedNeverUploaded = scan.skippedNeverUploaded;

    _log(QStringLiteral("Scan complete: %1 eligible women's shoe folders (skipped: %2 men, %3 after cutoff, %4 never uploaded, %5 already in journal)")
             .arg(scan.eligible.size())
             .arg(scan.skippedMenShoes.size())
             .arg(scan.skippedAfterCutoff.size())
             .arg(scan.skippedNeverUploaded.size())
             .arg(prevFoldersByName.size()));

    const int maxFolders = (options.limitFolders > 0)
        ? qMin(options.limitFolders, scan.eligible.size())
        : scan.eligible.size();

    bool fetchedAnyFromApi = false;
    for (int idx = 0; idx < maxFolders; ++idx) {
        if (_isPauseRequested()) {
            _log(QStringLiteral("Plan interrupted by pause/stop request at folder %1/%2.")
                     .arg(idx + 1).arg(maxFolders));
            break;
        }

        const APlusFolderCandidate &cand = scan.eligible.at(idx);

        // Resume: preserve already-planned folder and its unit states verbatim without re-fetching.
        if (prevFoldersByName.contains(cand.folderName) && !prevUnitsByFolder.value(cand.folderName).isEmpty()) {
            journal.folders.append(prevFoldersByName.value(cand.folderName));
            for (const auto &u : prevUnitsByFolder.value(cand.folderName))
                journal.units.append(u);
            _log(QStringLiteral("[%1/%2] Preserved already-planned folder %3 (%4 units)")
                     .arg(idx + 1).arg(maxFolders).arg(cand.folderName)
                     .arg(prevUnitsByFolder.value(cand.folderName).size()));
            continue;
        }

        APlusPlannedFolderRecord rec;
        rec.folderName = cand.folderName;
        rec.parentAsin = cand.parentAsin;

        _log(QStringLiteral("[%1/%2] Planning %3 (ASIN: %4)...")
                 .arg(idx + 1).arg(maxFolders).arg(cand.folderName, cand.parentAsin));

        if (cand.parentAsin.isEmpty()) {
            rec.status = QStringLiteral("failed_plan");
            rec.note   = QStringLiteral("Could not determine parent ASIN");
            journal.folders.append(rec);
            journal.saveAtomically(journalPath());
            continue;
        }

        if (fetchedAnyFromApi && options.catalogDelayMs > 0)
            co_await _cancellableDelay(options.catalogDelayMs);
        if (_isPauseRequested())
            break;

        fetchedAnyFromApi = true;
        APlusCatalogProductInfo catInfo;
        co_await catalog->fetchProduct(cand.parentAsin, &catInfo);
        if (!catInfo.ok) {
            const bool throttled = catInfo.error.contains(QStringLiteral("429"))
                                || catInfo.error.contains(QStringLiteral("503"))
                                || catInfo.error.contains(QStringLiteral("Throttled"), Qt::CaseInsensitive)
                                || catInfo.error.contains(QStringLiteral("QuotaExceeded"), Qt::CaseInsensitive);
            if (throttled) {
                journal.lastPausedAt    = QDateTime::currentDateTime();
                journal.lastPauseReason = QStringLiteral("Plan paused due to catalog throttle on %1: %2")
                                              .arg(cand.folderName, catInfo.error);
                journal.saveAtomically(journalPath());
                _log(QStringLiteral("⏸ %1").arg(journal.lastPauseReason));
                break;
            }
            rec.status = QStringLiteral("failed_plan");
            rec.note   = QStringLiteral("Catalog fetch failed: %1").arg(catInfo.error);
            _log(QStringLiteral("  ✗ %1").arg(rec.note));
            journal.folders.append(rec);
            journal.saveAtomically(journalPath());
            continue;
        }

        // Ownership sanity guard: if folder has saved sizing/skus/* ASINs, verify overlap.
        if (!cand.savedSkuAsins.isEmpty()) {
            QSet<QString> fetchedAsins;
            if (!catInfo.parentAsin.isEmpty())
                fetchedAsins.insert(catInfo.parentAsin);
            for (auto it = catInfo.colorToAsins.constBegin(); it != catInfo.colorToAsins.constEnd(); ++it)
                for (const QString &a : it.value())
                    fetchedAsins.insert(a);

            bool anyOverlap = false;
            for (const QString &saved : cand.savedSkuAsins) {
                if (fetchedAsins.contains(saved)) {
                    anyOverlap = true;
                    break;
                }
            }
            if (!anyOverlap) {
                rec.status = QStringLiteral("failed_plan");
                rec.note   = QStringLiteral("ASIN ownership mismatch: fetched family (%1) shares zero ASINs with saved sizing/skus/*")
                                 .arg(catInfo.parentAsin);
                _log(QStringLiteral("  ✗ %1").arg(rec.note));
                journal.folders.append(rec);
                continue;
            }
        }

        const bool isNarrow = isNarrowOnlyShoe(catInfo.shoeWidths);
        const double deltaCm = isNarrow ? defaultNarrowCorr : defaultRegCorr;
        rec.isNarrow   = isNarrow;
        rec.deltaCm    = deltaCm;
        rec.shoeWidths = catInfo.shoeWidths;

        const QDir productDir(cand.productDirPath);
        QDateTime regenTs;
        QString regenErr;
        if (!_regenerateWomenShoeCharts(productDir, cand.sizeFrom, cand.sizeTo,
                                        deltaCm, isNarrow, &regenTs, &regenErr)) {
            rec.status = QStringLiteral("failed_plan");
            rec.note   = QStringLiteral("Chart regeneration failed: %1").arg(regenErr);
            _log(QStringLiteral("  ✗ %1").arg(rec.note));
            journal.folders.append(rec);
            continue;
        }

        // Persist resolved narrow/regular delta metadata into product settings.ini
        // (do NOT touch aplus/uploadedAt until uploads succeed).
        {
            QSettings ps(productDir.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
            if (!catInfo.parentAsin.isEmpty() && !ps.contains(QStringLiteral("sizing/parentAsin")))
                ps.setValue(QStringLiteral("sizing/parentAsin"), catInfo.parentAsin);
            if (!catInfo.shoeWidths.isEmpty())
                ps.setValue(QStringLiteral("sizing/shoeWidths"), catInfo.shoeWidths);
            ps.setValue(QStringLiteral("sizing/footLengthCorrection"), defaultRegCorr);
            ps.setValue(QStringLiteral("sizing/narrowFootLengthCorrection"), defaultNarrowCorr);
            ps.setValue(QStringLiteral("sizing/useNarrowFootLengthCorrection"), isNarrow);
            ps.setValue(QStringLiteral("sizing/measurements/foot_length/ref"), defaultRegCorr);
            ps.setValue(QStringLiteral("sizing/measurements/foot_length/narrowRef"), defaultNarrowCorr);
        }

        // Load freshly regenerated A+ content strictly from productDir/aplus.
        const QDir aplusDir(productDir.filePath(QStringLiteral("aplus")));
        APlusContent content;
        content.setDir(aplusDir);
        if (!content.load()) {
            rec.status = QStringLiteral("failed_plan");
            rec.note   = QStringLiteral("Failed to reload aplus/index.json after regeneration");
            journal.folders.append(rec);
            continue;
        }

        // Partition active elements from disk with strict path containment.
        QHash<QString, APlusUnitImageRef> sizeCharts;
        QHash<QString, QString>           faqs;
        QList<APlusUnitImageRef>          allImages;

        for (const APlusElement &elem : content.elements()) {
            const QString relDesktop = elem.latestDesktopFile(aplusDir);
            if (relDesktop.isEmpty())
                continue;
            const QString absDesktop = aplusDir.filePath(relDesktop);
            if (!isPathStrictlyInsideDir(absDesktop, aplusDir))
                continue;

            if (elem.type == APlusElementType::SizeChart) {
                sizeCharts.insert(elem.id, {elem.id, elem.displayName, absDesktop});
            } else if (elem.type == APlusElementType::Faq) {
                QFile f(absDesktop);
                if (f.open(QIODevice::ReadOnly | QIODevice::Text)
                        && !QString::fromUtf8(f.readAll()).trimmed().isEmpty()) {
                    faqs.insert(elem.id, absDesktop);
                }
            } else if (elem.type == APlusElementType::Image) {
                const QString relMobile = elem.latestMobileFile(aplusDir);
                if (relMobile.isEmpty()) continue;
                const QString absMobile = aplusDir.filePath(relMobile);
                if (!isPathStrictlyInsideDir(absMobile, aplusDir)) continue;
                allImages.append({elem.id, elem.displayName, absDesktop});
            }
        }

        // Build non-excluded color list + explicit per-color ASIN binding.
        QSet<QString> excludedLower;
        for (const QString &ex : cand.excludedColors)
            excludedLower.insert(ex.trimmed().toLower());

        QSet<QString> excludedAsins;
        for (const QString &ex : excludedLower)
            for (const QString &a : catInfo.colorToAsins.value(ex))
                excludedAsins.insert(a);

        struct ColorBinding {
            QString     colorName;
            QString     colorKey;
            QStringList childAsins;
        };
        QList<ColorBinding> colorBindings;
        QStringList allColorKeys;

        for (const QString &cName : catInfo.colorNames) {
            const QString lower = cName.trimmed().toLower();
            if (lower.isEmpty() || excludedLower.contains(lower))
                continue;
            QStringList asins = catInfo.colorToAsins.value(lower);
            asins.removeDuplicates();
            if (asins.isEmpty())
                continue;
            const QString cKey = colorSafeId(cName);
            colorBindings.append({cName, cKey, asins});
            allColorKeys.append(cKey);
        }

        // Single-color / size-only fallback (no color variants reported).
        if (colorBindings.isEmpty()) {
            QStringList allAsins;
            for (auto it = catInfo.colorToAsins.constBegin(); it != catInfo.colorToAsins.constEnd(); ++it) {
                for (const QString &a : it.value()) {
                    if (!excludedAsins.contains(a) && !allAsins.contains(a))
                        allAsins.append(a);
                }
            }
            if (!allAsins.isEmpty()) {
                colorBindings.append({QString{}, QString{}, allAsins});
                allColorKeys.append(QString{});
            }
        }

        QStringList activeMps;
        for (const QString &mpId : catInfo.activeMarketplaceIds) {
            if (!options.excludeMarketplaces.contains(mpId))
                activeMps.append(mpId);
        }
        rec.marketplaces = activeMps;
        for (const auto &cb : colorBindings)
            rec.colors.append(cb.colorName.isEmpty() ? QStringLiteral("(default)") : cb.colorName);

        int folderUnits = 0;
        for (const QString &mpId : activeMps) {
            const QString locale = AmazonAplusApi::localeForMarketplace(mpId);
            const QString scKey  = APlusUploadDialog::sizeChartKeyForMarketplace(mpId);
            const QString faqKey = APlusUploadDialog::faqLangKeyForMarketplace(mpId);

            APlusUnitImageRef scRef = sizeCharts.value(QStringLiteral("size_chart_") + scKey);
            if (scRef.path.isEmpty())
                scRef = sizeCharts.value(QStringLiteral("size_chart"));

            QString faqPath = faqs.value(QStringLiteral("faq_") + faqKey);
            if (faqPath.isEmpty())
                faqPath = faqs.value(QStringLiteral("faq"));

            for (int cIdx = 0; cIdx < colorBindings.size(); ++cIdx) {
                const ColorBinding &cb = colorBindings.at(cIdx);
                const QList<APlusUnitImageRef> selectedImgs = selectImagesForColor(
                    allImages, allColorKeys, cIdx, !scRef.path.isEmpty(), !faqPath.isEmpty());

                if (scRef.path.isEmpty() && selectedImgs.isEmpty() && faqPath.isEmpty())
                    continue;

                QString docName = catInfo.title.isEmpty() ? QStringLiteral("A+ Content") : catInfo.title;
                if (!cb.colorName.isEmpty()) {
                    const int paren = docName.indexOf(QLatin1Char('('));
                    const QString base = (paren > 0 ? docName.left(paren) : docName).trimmed();
                    docName = base + QStringLiteral(" (") + cb.colorName + QLatin1Char(')');
                }
                const QString smallAsin = smallestSizeAsin(cb.childAsins, catInfo.asinToSize);
                if (!smallAsin.isEmpty())
                    docName = smallAsin + QStringLiteral(" - ") + docName;

                APlusBatchUnit unit;
                unit.unitId               = cand.folderName + QLatin1Char('|') + mpId + QLatin1Char('|')
                                            + (cb.colorKey.isEmpty() ? QStringLiteral("default") : cb.colorKey);
                unit.folderName           = cand.folderName;
                unit.productDirPath       = cand.productDirPath;
                unit.parentAsin           = catInfo.parentAsin.isEmpty() ? cand.parentAsin : catInfo.parentAsin;
                unit.title                = catInfo.title;
                unit.marketplaceId        = mpId;
                unit.locale               = locale;
                unit.colorName            = cb.colorName;
                unit.colorKey             = cb.colorKey;
                unit.childAsins           = cb.childAsins;
                unit.docName              = docName;
                unit.isNarrow             = isNarrow;
                unit.deltaCm              = deltaCm;
                unit.regenTimestamp       = regenTs;
                unit.sizeChartElementId   = scRef.id;
                unit.sizeChartDisplayName = scRef.displayName;
                unit.sizeChartPath        = scRef.path;
                unit.imageElements        = selectedImgs;
                unit.faqPath              = faqPath;
                unit.status               = QStringLiteral("pending");

                journal.units.append(unit);
                ++folderUnits;
            }
        }

        rec.unitCount = folderUnits;
        rec.status    = (folderUnits > 0) ? QStringLiteral("planned") : QStringLiteral("skipped_no_units");
        if (folderUnits == 0)
            rec.note = QStringLiteral("No uploadable (marketplace, color) units found");
        journal.folders.append(rec);
        // Incremental checkpoint after every folder so plan survives crashes/pauses.
        journal.saveAtomically(journalPath());

        _log(QStringLiteral("  ✓ %1 | narrow=%2 (delta=%3 cm) | widths=[%4] | %5 mps × %6 colors = %7 units")
                 .arg(rec.status,
                      isNarrow ? QStringLiteral("YES") : QStringLiteral("no"),
                      QString::number(deltaCm, 'f', 1),
                      catInfo.shoeWidths.join(QStringLiteral(", ")))
                 .arg(activeMps.size())
                 .arg(colorBindings.size())
                 .arg(folderUnits));
    }

    QString saveErr;
    if (!journal.saveAtomically(journalPath(), &saveErr))
        _log(QStringLiteral("✗ Failed to save journal: %1").arg(saveErr));

    // Write human-readable audit plan summary.
    {
        QSaveFile sf(planSummaryPath());
        if (sf.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
            QTextStream ts(&sf);
            ts << "A+ Women's Shoes Size-Chart Refresh Plan\n"
               << "Planned at: " << journal.plannedAt.toString(Qt::ISODate) << "\n"
               << "Cutoff:     " << journal.cutoff.toString(Qt::ISODate) << " (commit 9cb0ae1)\n"
               << "Skipped:    men=" << journal.skippedMenShoes.size()
               << ", after_cutoff=" << journal.skippedAfterCutoff.size()
               << ", never_uploaded=" << journal.skippedNeverUploaded.size() << "\n"
               << "Folders planned: " << journal.folders.size()
               << " | Total upload units: " << journal.units.size() << "\n\n";
            for (const auto &f : journal.folders) {
                ts << f.folderName.left(55).leftJustified(55) << " | "
                   << f.status.leftJustified(12) << " | "
                   << "narrow=" << (f.isNarrow ? QStringLiteral("YES") : QStringLiteral("no "))
                   << " (" << QString::number(f.deltaCm, 'f', 1) << " cm) | "
                   << "widths=" << f.shoeWidths.join(QLatin1Char(',')).left(16).leftJustified(16) << " | "
                   << "units=" << QString::number(f.unitCount).rightJustified(3) << " | "
                   << f.note << "\n";
            }
            if (!journal.skippedNeverUploaded.isEmpty()) {
                ts << "\nSkipped (never uploaded — no aplus/uploadedAt):\n";
                for (const QString &s : journal.skippedNeverUploaded)
                    ts << "  - " << s << "\n";
            }
            sf.commit();
        }
    }

    if (outJournal)
        *outJournal = std::move(journal);
    co_return;
}

// ---------------------------------------------------------------------------
// Phase 2: runUpload (strictly sequential, isolated, paced, pausable/resumable)
// ---------------------------------------------------------------------------

QCoro::Task<void> APlusBatchRefresher::runUpload(IAPlusUploadGateway *uploader,
                                                 APlusUploadOptions options,
                                                 APlusUploadRunResult *outResult)
{
    *outResult = APlusUploadRunResult{};
    if (!uploader) {
        outResult->outcome = APlusUploadRunResult::Outcome::FailedSetup;
        outResult->message = QStringLiteral("No upload gateway configured.");
        co_return;
    }

    APlusBatchJournal journal;
    QString loadErr;
    if (!APlusBatchJournal::load(journalPath(), &journal, &loadErr)) {
        outResult->outcome = APlusUploadRunResult::Outcome::FailedSetup;
        outResult->message = loadErr;
        co_return;
    }

    auto countRemaining = [&journal, &options]() {
        int rem = 0;
        for (const auto &u : journal.units) {
            if (!options.onlyFolder.isEmpty() && u.folderName != options.onlyFolder)
                continue;
            if (u.status == QLatin1String("pending") || u.status == QLatin1String("in_progress"))
                ++rem;
        }
        return rem;
    };

    if (_isPauseRequested()) {
        outResult->outcome        = APlusUploadRunResult::Outcome::PausedManual;
        outResult->message        = QStringLiteral("Paused before starting (PAUSE file or stop signal active).");
        outResult->unitsRemaining = countRemaining();
        co_return;
    }

    // Find first pending unit to probe A+ API health before dispatching writes.
    QString firstPendingMp;
    for (const auto &u : journal.units) {
        if (!options.onlyFolder.isEmpty() && u.folderName != options.onlyFolder)
            continue;
        if (u.status == QLatin1String("pending") || u.status == QLatin1String("in_progress")) {
            firstPendingMp = u.marketplaceId;
            break;
        }
    }

    if (firstPendingMp.isEmpty()) {
        outResult->outcome = APlusUploadRunResult::Outcome::Completed;
        outResult->message = QStringLiteral("No pending units to upload.");
        co_return;
    }

    auto recordPause = [&](APlusUploadRunResult::Outcome outcome,
                           const QString &reason,
                           int retryAfterSecs = 0,
                           const QString &reqId = {}) {
        journal.lastPausedAt       = QDateTime::currentDateTime();
        journal.lastPauseReason    = reason;
        journal.lastRetryAfterSecs = retryAfterSecs;
        journal.lastRequestId      = reqId;
        journal.saveAtomically(journalPath());

        outResult->outcome        = outcome;
        outResult->message        = reason;
        outResult->retryAfterSecs = retryAfterSecs;
        outResult->requestId      = reqId;
        outResult->unitsRemaining = countRemaining();
        _log(QStringLiteral("⏸ PAUSED: %1%2")
                 .arg(reason,
                      retryAfterSecs > 0
                          ? QStringLiteral(" (Retry-After: %1s)").arg(retryAfterSecs)
                          : QString{}));
    };

    if (!options.skipProbe) {
        int probeStatus = 0;
        co_await uploader->probeContentDocumentAccess(firstPendingMp, &probeStatus);
        const auto kind = uploader->lastErrorKind();
        if (kind == AmazonAplusApi::ErrorKind::ThrottledOrBlocked) {
            recordPause(APlusUploadRunResult::Outcome::PausedThrottle,
                        QStringLiteral("Pre-upload probe blocked/throttled on %1: %2")
                            .arg(firstPendingMp, uploader->lastError()),
                        uploader->lastRetryAfterSecs(),
                        uploader->lastRequestId());
            co_return;
        }
        if (kind == AmazonAplusApi::ErrorKind::AuthFailed) {
            recordPause(APlusUploadRunResult::Outcome::PausedAuth,
                        QStringLiteral("Pre-upload probe auth failed on %1: %2")
                            .arg(firstPendingMp, uploader->lastError()),
                        0, uploader->lastRequestId());
            co_return;
        }
        if (kind == AmazonAplusApi::ErrorKind::NetworkError) {
            recordPause(APlusUploadRunResult::Outcome::PausedNetwork,
                        QStringLiteral("Pre-upload probe network failure on %1: %2")
                            .arg(firstPendingMp, uploader->lastError()));
            co_return;
        }
        _log(QStringLiteral("Pre-upload probe OK on %1 (HTTP %2).").arg(firstPendingMp).arg(probeStatus));
    }

    auto pacedCallDelay = [&]() -> QCoro::Task<void> {
        int d = options.callDelayMs;
        if (options.callJitterMs > 0)
            d += QRandomGenerator::global()->bounded(options.callJitterMs + 1);
        co_await _cancellableDelay(d);
    };

    int consecutiveNetErrors = 0;
    QSet<QString> touchedProducts;
    QString lastProductFolder;
    bool firstCallDone = false;

    auto handleApiFailure = [&](APlusBatchUnit &u, const QString &stepName) -> bool {
        // Returns true if upload must pause immediately; false if unit-level content failure.
        const auto kind = uploader->lastErrorKind();
        u.lastError      = QStringLiteral("%1: %2").arg(stepName, uploader->lastError());
        u.lastHttpStatus = uploader->lastHttpStatus();
        u.updatedAt      = QDateTime::currentDateTime();

        if (kind == AmazonAplusApi::ErrorKind::ThrottledOrBlocked) {
            // Keep unit retryable (pending/in_progress) and pause immediately.
            if (u.status == QLatin1String("in_progress") && u.contentReferenceKey.isEmpty())
                u.status = QStringLiteral("pending");
            recordPause(APlusUploadRunResult::Outcome::PausedThrottle,
                        QStringLiteral("Amazon throttle/block during %1 on %2 (%3): HTTP %4 %5")
                            .arg(stepName, u.folderName, u.marketplaceId)
                            .arg(uploader->lastHttpStatus())
                            .arg(uploader->lastError()),
                        uploader->lastRetryAfterSecs(),
                        uploader->lastRequestId());
            return true;
        }
        if (kind == AmazonAplusApi::ErrorKind::AuthFailed) {
            if (u.contentReferenceKey.isEmpty())
                u.status = QStringLiteral("pending");
            recordPause(APlusUploadRunResult::Outcome::PausedAuth,
                        QStringLiteral("Auth failed during %1 on %2 (%3): %4")
                            .arg(stepName, u.folderName, u.marketplaceId, uploader->lastError()),
                        0, uploader->lastRequestId());
            return true;
        }
        if (kind == AmazonAplusApi::ErrorKind::NetworkError) {
            ++consecutiveNetErrors;
            if (u.contentReferenceKey.isEmpty())
                u.status = QStringLiteral("pending");
            if (consecutiveNetErrors >= qMax(1, options.maxConsecutiveNetworkErrors)) {
                recordPause(APlusUploadRunResult::Outcome::PausedNetwork,
                            QStringLiteral("%1 consecutive network errors (last on %2 %3): %4")
                                .arg(consecutiveNetErrors).arg(u.folderName, u.marketplaceId, uploader->lastError()));
                return true;
            }
            journal.saveAtomically(journalPath());
            return false;
        }

        // Content rejection or not-in-catalog: mark unit cleanly and continue.
        consecutiveNetErrors = 0;
        const bool notInCatalog = uploader->lastHttpStatus() == 400
            && (uploader->lastError().contains(QStringLiteral("do not exist in the catalog"), Qt::CaseInsensitive)
                || uploader->lastError().contains(QStringLiteral("does not exist in the catalog"), Qt::CaseInsensitive));
        if (notInCatalog) {
            u.status = QStringLiteral("skipped_not_in_catalog");
            journal.saveAtomically(journalPath());
            _log(QStringLiteral("  ↷ Skipped (not listed in %1 catalog): %2").arg(u.marketplaceId, u.unitId));
            return false;
        }
        u.status = QStringLiteral("failed_content");
        ++outResult->unitsFailedContent;
        journal.saveAtomically(journalPath());
        _log(QStringLiteral("  ✗ Content failure on %1 [%2]: %3").arg(u.unitId, stepName, u.lastError));
        return false;
    };

    auto maybeStampFolderUploaded = [&](const QString &folderName, const QString &productDirPath) {
        int totalForFolder = 0;
        int submittedForFolder = 0;
        int doneOrNotListedForFolder = 0;
        for (const auto &x : journal.units) {
            if (x.folderName != folderName) continue;
            ++totalForFolder;
            if (x.status == QLatin1String("submitted")) {
                ++submittedForFolder;
                ++doneOrNotListedForFolder;
            } else if (x.status == QLatin1String("skipped_not_in_catalog")) {
                ++doneOrNotListedForFolder;
            }
        }
        if (totalForFolder > 0 && submittedForFolder > 0 && doneOrNotListedForFolder == totalForFolder) {
            QSettings ps(QDir(productDirPath).filePath(QStringLiteral("settings.ini")),
                         QSettings::IniFormat);
            ps.setValue(QStringLiteral("aplus/uploadedAt"),
                        QDateTime::currentDateTime().toString(Qt::ISODate));
            if (!outResult->completedFolders.contains(folderName))
                outResult->completedFolders.append(folderName);
            _log(QStringLiteral("✓ Product fully uploaded (%1 submitted, %2 not-in-catalog) — stamped aplus/uploadedAt on %3")
                     .arg(submittedForFolder)
                     .arg(doneOrNotListedForFolder - submittedForFolder)
                     .arg(folderName));
        }
    };

    for (int ui = 0; ui < journal.units.size(); ++ui) {
        APlusBatchUnit &u = journal.units[ui];
        if (!options.onlyFolder.isEmpty() && u.folderName != options.onlyFolder)
            continue;
        if (u.status != QLatin1String("pending") && u.status != QLatin1String("in_progress"))
            continue;

        // Enforce --limit-products BEFORE starting a new product folder.
        if (options.limitProducts > 0
            && !touchedProducts.contains(u.folderName)
            && touchedProducts.size() >= options.limitProducts) {
            break;
        }
        if (options.limitUnits > 0
            && (outResult->unitsSubmitted + outResult->unitsFailedContent) >= options.limitUnits) {
            break;
        }

        if (_isPauseRequested()) {
            recordPause(APlusUploadRunResult::Outcome::PausedManual,
                        QStringLiteral("Paused manually before unit %1").arg(u.unitId));
            co_return;
        }

        // Product cooldown between distinct products.
        if (!lastProductFolder.isEmpty() && lastProductFolder != u.folderName && options.productCooldownMs > 0) {
            _log(QStringLiteral("Cooling down %1 ms before next product (%2)...")
                     .arg(options.productCooldownMs).arg(u.folderName));
            co_await _cancellableDelay(options.productCooldownMs);
            if (_isPauseRequested()) {
                recordPause(APlusUploadRunResult::Outcome::PausedManual,
                            QStringLiteral("Paused manually during product cooldown before %1").arg(u.folderName));
                co_return;
            }
        }

        touchedProducts.insert(u.folderName);
        lastProductFolder = u.folderName;

        // === STRICT ISOLATION & FRESHNESS ASSERTIONS ===
        const QDir productDir(u.productDirPath);
        const QDir aplusDir(productDir.filePath(QStringLiteral("aplus")));

        if (u.childAsins.isEmpty()) {
            u.status = QStringLiteral("failed_content");
            u.lastError = QStringLiteral("Refusing upload: empty childAsins");
            u.updatedAt = QDateTime::currentDateTime();
            ++outResult->unitsFailedContent;
            journal.saveAtomically(journalPath());
            continue;
        }

        bool pathSafe = true;
        QString pathErr;
        if (!u.sizeChartPath.isEmpty() && !isPathStrictlyInsideDir(u.sizeChartPath, aplusDir)) {
            pathSafe = false;
            pathErr = QStringLiteral("Size chart path outside product aplus dir: %1").arg(u.sizeChartPath);
        }
        for (const auto &im : u.imageElements) {
            if (!isPathStrictlyInsideDir(im.path, aplusDir)) {
                pathSafe = false;
                pathErr = QStringLiteral("Image path outside product aplus dir: %1").arg(im.path);
                break;
            }
        }
        if (pathSafe && !u.faqPath.isEmpty() && !isPathStrictlyInsideDir(u.faqPath, aplusDir)) {
            pathSafe = false;
            pathErr = QStringLiteral("FAQ path outside product aplus dir: %1").arg(u.faqPath);
        }
        if (!pathSafe) {
            u.status = QStringLiteral("failed_content");
            u.lastError = QStringLiteral("Isolation check failed: %1").arg(pathErr);
            u.updatedAt = QDateTime::currentDateTime();
            ++outResult->unitsFailedContent;
            journal.saveAtomically(journalPath());
            _log(QStringLiteral("  ✗ %1: %2").arg(u.unitId, u.lastError));
            continue;
        }

        // Verify size chart was regenerated at/after plan regenTimestamp (never upload pre-delta chart).
        if (!u.sizeChartPath.isEmpty() && u.regenTimestamp.isValid()) {
            APlusContent freshCheck;
            freshCheck.setDir(aplusDir);
            if (!freshCheck.load()) {
                u.status = QStringLiteral("failed_content");
                u.lastError = QStringLiteral("Freshness check failed: cannot load aplus/index.json");
                ++outResult->unitsFailedContent;
                journal.saveAtomically(journalPath());
                continue;
            }
            const APlusElement *scEl = freshCheck.findElement(u.sizeChartElementId);
            const APlusVersion *scVer = scEl ? scEl->current() : nullptr;
            if (!scVer || !scVer->generated.isValid() || scVer->generated < u.regenTimestamp.addSecs(-2)) {
                u.status = QStringLiteral("failed_content");
                u.lastError = QStringLiteral("Freshness check failed: %1 timestamp is older than plan regeneration")
                                  .arg(u.sizeChartElementId);
                ++outResult->unitsFailedContent;
                journal.saveAtomically(journalPath());
                _log(QStringLiteral("  ✗ %1: %2").arg(u.unitId, u.lastError));
                continue;
            }
        }

        _log(QStringLiteral("▶ Uploading unit %1 | mp=%2 | color=%3 | asins=%4 | delta=%5 cm (%6)")
                 .arg(u.folderName, u.marketplaceId,
                      u.colorName.isEmpty() ? QStringLiteral("default") : u.colorName)
                 .arg(u.childAsins.size())
                 .arg(QString::number(u.deltaCm, 'f', 1),
                      u.isNarrow ? QStringLiteral("narrow") : QStringLiteral("regular")));

        ++u.attempts;
        u.status = QStringLiteral("in_progress");
        u.updatedAt = QDateTime::currentDateTime();
        journal.saveAtomically(journalPath());

        QJsonArray moduleList;
        bool unitAborted = false;

        // 1. Upload size chart image
        if (!u.sizeChartPath.isEmpty()) {
            if (firstCallDone) co_await pacedCallDelay();
            firstCallDone = true;
            if (_isPauseRequested()) {
                u.status = QStringLiteral("pending");
                recordPause(APlusUploadRunResult::Outcome::PausedManual,
                            QStringLiteral("Paused manually before uploading size chart for %1").arg(u.unitId));
                co_return;
            }
            QImage img(u.sizeChartPath);
            if (img.isNull()) {
                u.status = QStringLiteral("failed_content");
                u.lastError = QStringLiteral("Cannot load size chart PNG: %1").arg(u.sizeChartPath);
                ++outResult->unitsFailedContent;
                journal.saveAtomically(journalPath());
                continue;
            }
            if (img.width() > 970)
                img = img.scaledToWidth(970, Qt::SmoothTransformation);
            const QByteArray bytes = imageToPngBytes(img);
            QString uploadId;
            co_await uploader->uploadImage(u.marketplaceId, bytes, QStringLiteral("image/png"), &uploadId);
            if (uploadId.isEmpty()) {
                if (handleApiFailure(u, QStringLiteral("uploadImage(size_chart)")))
                    co_return;
                unitAborted = true;
            } else {
                consecutiveNetErrors = 0;
                moduleList.append(buildImageModule(uploadId, u.sizeChartDisplayName,
                                                   img.width(), img.height(),
                                                   sizeChartTitle(u.locale)));
            }
        }
        if (unitAborted) continue;

        // 2. Upload product images (in-unit only, never shared across products)
        for (int ii = 0; ii < u.imageElements.size(); ++ii) {
            const APlusUnitImageRef &im = u.imageElements.at(ii);
            if (firstCallDone) co_await pacedCallDelay();
            firstCallDone = true;
            if (_isPauseRequested()) {
                u.status = QStringLiteral("pending");
                recordPause(APlusUploadRunResult::Outcome::PausedManual,
                            QStringLiteral("Paused manually before uploading %1 for %2").arg(im.id, u.unitId));
                co_return;
            }
            QImage img(im.path);
            if (img.isNull()) {
                _log(QStringLiteral("  ⚠ Skipping unreadable image %1").arg(im.path));
                continue;
            }
            if (img.width() > 970)
                img = img.scaledToWidth(970, Qt::SmoothTransformation);
            if (img.height() < 600) {
                QImage p(img.width(), 600, QImage::Format_ARGB32);
                p.fill(Qt::white);
                QPainter(&p).drawImage(0, 0, img);
                img = p;
            }
            const QByteArray bytes = imageToPngBytes(img);
            QString uploadId;
            co_await uploader->uploadImage(u.marketplaceId, bytes, QStringLiteral("image/png"), &uploadId);
            if (uploadId.isEmpty()) {
                if (handleApiFailure(u, QStringLiteral("uploadImage(%1)").arg(im.id)))
                    co_return;
                unitAborted = true;
                break;
            }
            consecutiveNetErrors = 0;
            const QString headline = (ii == 0) ? apparelSlogan(u.locale) : QString{};
            moduleList.append(buildImageModule(uploadId, im.displayName,
                                               img.width(), img.height(), headline));
        }
        if (unitAborted) continue;

        // 3. Append FAQ module (skip broken/placeholder FAQ files like "Nothing to format.")
        if (!u.faqPath.isEmpty()) {
            QFile f(u.faqPath);
            if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
                const QString faqText = QString::fromUtf8(f.readAll()).trimmed();
                const bool placeholderFaq = faqText.compare(QStringLiteral("Nothing to format."), Qt::CaseInsensitive) == 0
                                         || (faqText.size() < 25 && !faqText.contains(QLatin1Char('?'))
                                             && !faqText.contains(QChar(0x061F)));
                if (!faqText.isEmpty() && !placeholderFaq)
                    moduleList.append(buildFaqModule(faqText, u.locale));
                else if (placeholderFaq)
                    _log(QStringLiteral("  ⚠ Skipping placeholder FAQ on %1: \"%2\"").arg(u.unitId, faqText));
            }
        }

        if (moduleList.isEmpty()) {
            u.status = QStringLiteral("failed_content");
            u.lastError = QStringLiteral("No modules assembled for unit");
            ++outResult->unitsFailedContent;
            journal.saveAtomically(journalPath());
            continue;
        }

        const QJsonObject contentDoc{
            {QStringLiteral("name"),              u.docName.left(100)},
            {QStringLiteral("contentType"),       QStringLiteral("EBC")},
            {QStringLiteral("locale"),            u.locale},
            {QStringLiteral("contentModuleList"), moduleList}
        };

        // 4. createContentDocument
        co_await pacedCallDelay();
        if (_isPauseRequested()) {
            u.status = QStringLiteral("pending");
            recordPause(APlusUploadRunResult::Outcome::PausedManual,
                        QStringLiteral("Paused manually before createContentDocument for %1").arg(u.unitId));
            co_return;
        }
        QString contentKey;
        co_await uploader->createContentDocument(u.marketplaceId, contentDoc, &contentKey);
        if (contentKey.isEmpty()) {
            if (handleApiFailure(u, QStringLiteral("createContentDocument")))
                co_return;
            continue;
        }
        consecutiveNetErrors = 0;
        u.contentReferenceKey = contentKey;
        u.updatedAt = QDateTime::currentDateTime();
        journal.saveAtomically(journalPath());

        // 5. postAsinRelations
        co_await pacedCallDelay();
        if (_isPauseRequested()) {
            recordPause(APlusUploadRunResult::Outcome::PausedManual,
                        QStringLiteral("Paused manually after createContentDocument (key=%1) for %2")
                            .arg(contentKey, u.unitId));
            co_return;
        }
        bool asinOk = false;
        co_await uploader->postAsinRelations(contentKey, u.marketplaceId, u.childAsins, &asinOk);
        if (!asinOk) {
            if (handleApiFailure(u, QStringLiteral("postAsinRelations")))
                co_return;
            continue;
        }
        consecutiveNetErrors = 0;

        // 6. validateContentDocumentAsinRelations (403 is warning/non-fatal)
        co_await pacedCallDelay();
        if (_isPauseRequested()) {
            recordPause(APlusUploadRunResult::Outcome::PausedManual,
                        QStringLiteral("Paused manually before validate for %1").arg(u.unitId));
            co_return;
        }
        QStringList valErrors, valWarnings;
        co_await uploader->validateContentDocumentAsinRelations(
            contentKey, u.marketplaceId, contentDoc, u.childAsins, &valErrors, &valWarnings);
        if (uploader->lastErrorKind() == AmazonAplusApi::ErrorKind::ThrottledOrBlocked
            || uploader->lastErrorKind() == AmazonAplusApi::ErrorKind::AuthFailed
            || uploader->lastErrorKind() == AmazonAplusApi::ErrorKind::NetworkError) {
            if (handleApiFailure(u, QStringLiteral("validate")))
                co_return;
            continue;
        }
        consecutiveNetErrors = 0;
        if (!valErrors.isEmpty()) {
            u.status = QStringLiteral("failed_content");
            u.lastError = QStringLiteral("Validation errors: %1").arg(valErrors.join(QStringLiteral("; ")));
            u.updatedAt = QDateTime::currentDateTime();
            ++outResult->unitsFailedContent;
            journal.saveAtomically(journalPath());
            _log(QStringLiteral("  ✗ Validation failed for %1: %2").arg(u.unitId, u.lastError));
            continue;
        }

        // 7. submitForApproval
        if (options.submitForApproval) {
            co_await pacedCallDelay();
            if (_isPauseRequested()) {
                recordPause(APlusUploadRunResult::Outcome::PausedManual,
                            QStringLiteral("Paused manually before submitForApproval for %1").arg(u.unitId));
                co_return;
            }
            bool approvalOk = false;
            QStringList blocked;
            co_await uploader->submitForApproval(contentKey, u.marketplaceId, &approvalOk, &blocked);
            if (!approvalOk) {
                u.blockedKeywords = blocked;
                if (handleApiFailure(u, QStringLiteral("submitForApproval")))
                    co_return;
                maybeStampFolderUploaded(u.folderName, u.productDirPath);
                continue;
            }
            consecutiveNetErrors = 0;
        }

        u.status = QStringLiteral("submitted");
        u.lastError.clear();
        u.lastHttpStatus = 200;
        u.blockedKeywords.clear();
        u.updatedAt = QDateTime::currentDateTime();
        ++outResult->unitsSubmitted;
        journal.saveAtomically(journalPath());
        _log(QStringLiteral("  ✓ Submitted %1 — key: %2").arg(u.unitId, contentKey.left(40)));

        maybeStampFolderUploaded(u.folderName, u.productDirPath);

        // Per-document cooldown before next unit.
        if (options.docCooldownMs > 0) {
            co_await _cancellableDelay(options.docCooldownMs);
            if (_isPauseRequested()) {
                recordPause(APlusUploadRunResult::Outcome::PausedManual,
                            QStringLiteral("Paused manually after submitting %1").arg(u.unitId));
                co_return;
            }
        }
    }

    outResult->outcome        = APlusUploadRunResult::Outcome::Completed;
    outResult->unitsRemaining = countRemaining();
    outResult->message        = QStringLiteral("Upload run finished: %1 submitted, %2 failed_content, %3 remaining.")
                                    .arg(outResult->unitsSubmitted)
                                    .arg(outResult->unitsFailedContent)
                                    .arg(outResult->unitsRemaining);
    co_return;
}

QString APlusBatchRefresher::formatStatusReport(const APlusBatchJournal &journal) const
{
    int pending = 0, inProgress = 0, submitted = 0, notListed = 0, failed = 0, skipped = 0;
    QStringList failedLines;
    for (const auto &u : journal.units) {
        if (u.status == QLatin1String("pending"))                      ++pending;
        else if (u.status == QLatin1String("in_progress"))             ++inProgress;
        else if (u.status == QLatin1String("submitted"))               ++submitted;
        else if (u.status == QLatin1String("skipped_not_in_catalog"))  ++notListed;
        else if (u.status == QLatin1String("failed_content")) {
            ++failed;
            failedLines.append(QStringLiteral("  - %1: %2").arg(u.unitId, u.lastError));
        } else {
            ++skipped;
        }
    }

    QString out;
    QTextStream ts(&out);
    ts << "Journal:    " << journalPath() << "\n"
       << "Planned at: " << journal.plannedAt.toString(Qt::ISODate) << "\n"
       << "Cutoff:     " << journal.cutoff.toString(Qt::ISODate) << "\n"
       << "Units:      total=" << journal.units.size()
       << " | submitted=" << submitted
       << " | not_in_catalog=" << notListed
       << " | pending=" << pending
       << " | in_progress=" << inProgress
       << " | failed_content=" << failed
       << " | skipped=" << skipped << "\n";
    if (journal.lastPausedAt.isValid()) {
        ts << "Last pause: " << journal.lastPausedAt.toString(Qt::ISODate)
           << " — " << journal.lastPauseReason;
        if (journal.lastRetryAfterSecs > 0)
            ts << " (Retry-After: " << journal.lastRetryAfterSecs << "s)";
        if (!journal.lastRequestId.isEmpty())
            ts << " [RequestId: " << journal.lastRequestId << "]";
        ts << "\n";
    }
    if (!failedLines.isEmpty()) {
        ts << "Content failures:\n";
        for (const QString &l : failedLines)
            ts << l << "\n";
    }
    return out;
}
