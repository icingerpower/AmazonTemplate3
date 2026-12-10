#include <QtTest>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>

#include <QCoro/QCoroTask>

#include "apis/AmazonAplusApi.h"
#include "aplus/APlusBatchRefresher.h"
#include "aplus/APlusContent.h"
#include "aplus/APlusUploadDialog.h"

namespace {

void writeSolidPng(const QString &path, int w, int h, const QColor &color)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QImage img(w, h, QImage::Format_ARGB32);
    img.fill(color);
    QVERIFY(img.save(path, "PNG"));
}

void writeTextFile(const QString &path, const QString &text)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
    f.write(text.toUtf8());
}

void createFixtureProduct(const QDir &sizingDir,
                          const QString &folderName,
                          const QString &sizeType,
                          const QString &uploadedAtIso,
                          const QString &parentAsin,
                          const QStringList &skuAsins,
                          const QString &excludedColors,
                          const QColor &imgColorA,
                          const QColor &imgColorB = {})
{
    const QDir pdir(sizingDir.filePath(folderName));
    QVERIFY(QDir().mkpath(pdir.absolutePath()));

    QSettings ini(pdir.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
    ini.setValue(QStringLiteral("sizing/type"), sizeType);
    ini.setValue(QStringLiteral("sizing/mode"), QStringLiteral("numbers"));
    ini.setValue(QStringLiteral("sizing/from"), QStringLiteral("35"));
    ini.setValue(QStringLiteral("sizing/to"), QStringLiteral("40"));
    if (!parentAsin.isEmpty())
        ini.setValue(QStringLiteral("sizing/parentAsin"), parentAsin);
    if (!uploadedAtIso.isEmpty())
        ini.setValue(QStringLiteral("aplus/uploadedAt"), uploadedAtIso);
    if (!excludedColors.isEmpty())
        ini.setValue(QStringLiteral("aplus/excluded_colors"), excludedColors);
    for (const QString &a : skuAsins)
        ini.setValue(QStringLiteral("sizing/skus/") + a, QStringLiteral("SKU-") + a);
    ini.sync();

    const QDir aplusDir(pdir.filePath(QStringLiteral("aplus")));
    QVERIFY(QDir().mkpath(aplusDir.absolutePath()));

    APlusContent c;
    c.setDir(aplusDir);

    const QDateTime oldTs = QDateTime::fromString(QStringLiteral("2026-07-01T10:00:00"), Qt::ISODate);
    writeSolidPng(aplusDir.filePath(QStringLiteral("size_chart/size_chart.png")), 970, 400, Qt::gray);
    writeSolidPng(aplusDir.filePath(QStringLiteral("size_chart/size_chart_mobile.png")), 600, 400, Qt::gray);
    c.setSingleVersion(QStringLiteral("size_chart"), APlusElementType::SizeChart,
                       QStringLiteral("Size Chart"),
                       {oldTs, QStringLiteral("size_chart/size_chart.png"),
                        QStringLiteral("size_chart/size_chart_mobile.png")});

    writeSolidPng(aplusDir.filePath(QStringLiteral("image_color_black/d.png")), 970, 600, imgColorA);
    writeSolidPng(aplusDir.filePath(QStringLiteral("image_color_black/m.png")), 600, 450, imgColorA);
    c.pushVersion(QStringLiteral("image_color_black"), APlusElementType::Image,
                  QStringLiteral("Color Black"),
                  {oldTs, QStringLiteral("image_color_black/d.png"),
                   QStringLiteral("image_color_black/m.png")});

    if (imgColorB.isValid()) {
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_color_red/d.png")), 970, 600, imgColorB);
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_color_red/m.png")), 600, 450, imgColorB);
        c.pushVersion(QStringLiteral("image_color_red"), APlusElementType::Image,
                      QStringLiteral("Color Red"),
                      {oldTs, QStringLiteral("image_color_red/d.png"),
                       QStringLiteral("image_color_red/m.png")});
    }

    writeTextFile(aplusDir.filePath(QStringLiteral("faq/v_en.txt")),
                  QStringLiteral("Q: True to size?\nA: Please check the chart."));
    c.pushVersion(QStringLiteral("faq_en"), APlusElementType::Faq, QStringLiteral("FAQ (en)"),
                  {oldTs, QStringLiteral("faq/v_en.txt"), QStringLiteral("faq/v_en.txt")});

    writeTextFile(aplusDir.filePath(QStringLiteral("faq/v_fr.txt")),
                  QStringLiteral("Q: Taille normale ?\nA: Consultez le tableau."));
    c.pushVersion(QStringLiteral("faq_fr"), APlusElementType::Faq, QStringLiteral("FAQ (fr)"),
                  {oldTs, QStringLiteral("faq/v_fr.txt"), QStringLiteral("faq/v_fr.txt")});
}

class FakeCatalogGateway final : public IAPlusCatalogGateway {
public:
    QHash<QString, APlusCatalogProductInfo> byAsin;

    QCoro::Task<void> fetchProduct(QString parentAsin,
                                   APlusCatalogProductInfo *out) override
    {
        if (byAsin.contains(parentAsin)) {
            *out = byAsin.value(parentAsin);
        } else {
            out->ok = false;
            out->error = QStringLiteral("Unknown ASIN %1").arg(parentAsin);
        }
        co_return;
    }
};

struct RecordedUpload {
    QString     marketplaceId;
    QString     docName;
    QStringList asins;
    QStringList imageUploadIds;
    bool        submitted = false;
};

class FakeUploadGateway final : public IAPlusUploadGateway {
public:
    int probeStatus = 200;
    AmazonAplusApi::ErrorKind probeErrKind = AmazonAplusApi::ErrorKind::None;
    int throttleOnCreateCall = -1; // 1-based createContentDocument call to trigger 429
    int keywordRejectOnSubmitCall = -1; // 1-based submit call to return 403 keyword violation
    int createCalls = 0;
    int submitCalls = 0;
    int uploadImageCalls = 0;

    QList<RecordedUpload> uploads;
    QHash<QString, QByteArray> uploadedBytesById;

    QString m_lastError;
    int m_lastHttpStatus = 200;
    QString m_lastErrorCode;
    int m_lastRetryAfter = 0;
    QString m_lastRateLimit;
    QString m_lastReqId;
    AmazonAplusApi::ErrorKind m_lastKind = AmazonAplusApi::ErrorKind::None;

    void clearErr() {
        m_lastError.clear();
        m_lastHttpStatus = 200;
        m_lastErrorCode.clear();
        m_lastRetryAfter = 0;
        m_lastReqId.clear();
        m_lastKind = AmazonAplusApi::ErrorKind::None;
    }

    QString lastError() const override { return m_lastError; }
    int lastHttpStatus() const override { return m_lastHttpStatus; }
    QString lastErrorCode() const override { return m_lastErrorCode; }
    int lastRetryAfterSecs() const override { return m_lastRetryAfter; }
    QString lastRateLimit() const override { return m_lastRateLimit; }
    QString lastRequestId() const override { return m_lastReqId; }
    AmazonAplusApi::ErrorKind lastErrorKind() const override { return m_lastKind; }

    QCoro::Task<void> probeContentDocumentAccess(QString, int *httpStatus) override {
        clearErr();
        *httpStatus = probeStatus;
        m_lastHttpStatus = probeStatus;
        m_lastKind = probeErrKind;
        if (probeErrKind != AmazonAplusApi::ErrorKind::None) {
            m_lastError = QStringLiteral("Probe failed HTTP %1").arg(probeStatus);
            m_lastRetryAfter = 60;
        }
        co_return;
    }

    QCoro::Task<void> uploadImage(QString, QByteArray imageBytes, QString, QString *out) override {
        clearErr();
        ++uploadImageCalls;
        *out = QStringLiteral("UPL-%1").arg(uploadImageCalls);
        uploadedBytesById.insert(*out, imageBytes);
        co_return;
    }

    QCoro::Task<void> createContentDocument(QString marketplaceId,
                                            QJsonObject contentDocument,
                                            QString *out) override {
        clearErr();
        ++createCalls;
        if (throttleOnCreateCall > 0 && createCalls == throttleOnCreateCall) {
            m_lastHttpStatus = 429;
            m_lastErrorCode = QStringLiteral("QuotaExceeded");
            m_lastRetryAfter = 90;
            m_lastReqId = QStringLiteral("REQ-429-TEST");
            m_lastKind = AmazonAplusApi::ErrorKind::ThrottledOrBlocked;
            m_lastError = QStringLiteral("createContentDocument HTTP 429: QuotaExceeded");
            out->clear();
            co_return;
        }
        *out = QStringLiteral("KEY-%1").arg(createCalls);
        RecordedUpload rec;
        rec.marketplaceId = marketplaceId;
        rec.docName = contentDocument.value(QStringLiteral("name")).toString();
        const QJsonArray mods = contentDocument.value(QStringLiteral("contentModuleList")).toArray();
        for (const QJsonValue &v : mods) {
            const QJsonObject o = v.toObject();
            if (o.value(QStringLiteral("contentModuleType")).toString() == QLatin1String("STANDARD_HEADER_IMAGE_TEXT")) {
                const QString uid = o.value(QStringLiteral("standardHeaderImageText")).toObject()
                                        .value(QStringLiteral("block")).toObject()
                                        .value(QStringLiteral("image")).toObject()
                                        .value(QStringLiteral("uploadDestinationId")).toString();
                rec.imageUploadIds.append(uid);
            }
        }
        uploads.append(rec);
        co_return;
    }

    QCoro::Task<void> postAsinRelations(QString, QString, QStringList asins, bool *success) override {
        clearErr();
        if (!uploads.isEmpty())
            uploads.last().asins = asins;
        *success = true;
        co_return;
    }

    QCoro::Task<void> validateContentDocumentAsinRelations(
        QString, QString, QJsonObject, QStringList, QStringList *errors, QStringList *warnings) override {
        clearErr();
        errors->clear();
        warnings->clear();
        co_return;
    }

    QCoro::Task<void> submitForApproval(QString, QString, bool *success, QStringList *blockedKeywords) override {
        clearErr();
        ++submitCalls;
        if (keywordRejectOnSubmitCall > 0 && submitCalls == keywordRejectOnSubmitCall) {
            *success = false;
            if (blockedKeywords) *blockedKeywords = {QStringLiteral("forbidden_word")};
            m_lastHttpStatus = 403;
            m_lastKind = AmazonAplusApi::ErrorKind::ContentRejected;
            m_lastError = QStringLiteral("submitForApproval HTTP 403: These keywords violate our community guidelines: forbidden_word.");
            co_return;
        }
        if (!uploads.isEmpty())
            uploads.last().submitted = true;
        *success = true;
        co_return;
    }
};

void runCoroSync(QCoro::Task<void> task)
{
    QEventLoop loop;
    bool finished = false;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, [&]() { loop.quit(); });
    timeout.start(10000);

    auto runner = std::move(task).then([&]() {
        finished = true;
        loop.quit();
    });
    if (!finished)
        loop.exec();
    QVERIFY2(finished, "Coroutine timed out");
    Q_UNUSED(runner);
}

} // namespace

class APlusBatchRefresherTests : public QObject {
    Q_OBJECT

private slots:
    void testClassifyResponseAndRetryAfter()
    {
        QCOMPARE(AmazonAplusApi::parseRetryAfterSeconds(QStringLiteral("120")), 120);
        QCOMPARE(AmazonAplusApi::parseRetryAfterSeconds(QStringLiteral("  15 ")), 15);
        QCOMPARE(AmazonAplusApi::parseRetryAfterSeconds(QString{}), 0);

        const QByteArray quotaBody = R"({"errors":[{"code":"QuotaExceeded","message":"Rate limit"}]})";
        QCOMPARE(AmazonAplusApi::extractFirstErrorCode(quotaBody), QStringLiteral("QuotaExceeded"));
        QCOMPARE(AmazonAplusApi::classifyResponse(429, QStringLiteral("QuotaExceeded"), quotaBody),
                 AmazonAplusApi::ErrorKind::ThrottledOrBlocked);
        QCOMPARE(AmazonAplusApi::classifyResponse(503, QString{}, QByteArray{}),
                 AmazonAplusApi::ErrorKind::ThrottledOrBlocked);
        QCOMPARE(AmazonAplusApi::classifyResponse(403, QStringLiteral("Unauthorized"), QByteArray{}),
                 AmazonAplusApi::ErrorKind::ThrottledOrBlocked);
        QCOMPARE(AmazonAplusApi::classifyResponse(403, QStringLiteral("Unauthorized"), QByteArray{},
                                                  /*isValidateEndpoint=*/true),
                 AmazonAplusApi::ErrorKind::None);

        const QByteArray kwBody = R"({"errors":[{"code":"Forbidden","message":"These keywords violate our community guidelines: guarantee."}]})";
        QCOMPARE(AmazonAplusApi::classifyResponse(403, QStringLiteral("Forbidden"), kwBody, false, true),
                 AmazonAplusApi::ErrorKind::ContentRejected);
        const QByteArray langBody = R"({"errors":[{"code":"Unauthorized","message":"A different language has been detected in the content than has been selected."}]})";
        QCOMPARE(AmazonAplusApi::classifyResponse(403, QStringLiteral("Unauthorized"), langBody),
                 AmazonAplusApi::ErrorKind::ContentRejected);
        QCOMPARE(AmazonAplusApi::classifyResponse(401, QString{}, QByteArray{}),
                 AmazonAplusApi::ErrorKind::AuthFailed);
        QCOMPARE(AmazonAplusApi::classifyResponse(0, QString{}, QByteArray{}),
                 AmazonAplusApi::ErrorKind::NetworkError);
    }

    void testScanFiltersWomenPreCutoffOnly()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QDir root(tmp.path());
        const QDir sizing(root.filePath(QStringLiteral("sizing")));
        QVERIFY(QDir().mkpath(sizing.absolutePath()));

        createFixtureProduct(sizing, QStringLiteral("B0WOMEN0001-pumps"), QStringLiteral("Shoes – Women"),
                             QStringLiteral("2026-06-20T10:00:00"), QStringLiteral("B0WOMEN0001"),
                             {QStringLiteral("B0CH000001")}, {}, Qt::black);
        createFixtureProduct(sizing, QStringLiteral("B0MEN000001-boots"), QStringLiteral("Shoes – Men"),
                             QStringLiteral("2026-06-20T10:00:00"), QStringLiteral("B0MEN000001"),
                             {QStringLiteral("B0CH000002")}, {}, Qt::black);
        createFixtureProduct(sizing, QStringLiteral("B0WOMEN0002-new"), QStringLiteral("Shoes – Women"),
                             QStringLiteral("2026-11-10T10:00:00"), QStringLiteral("B0WOMEN0002"),
                             {QStringLiteral("B0CH000003")}, {}, Qt::black);
        createFixtureProduct(sizing, QStringLiteral("B0WOMEN0003-draft"), QStringLiteral("Shoes – Women"),
                             QString{}, QStringLiteral("B0WOMEN0003"),
                             {QStringLiteral("B0CH000004")}, {}, Qt::black);
        createFixtureProduct(sizing, QStringLiteral("B0DRESS0001-dress"), QStringLiteral("Clothing – Women"),
                             QStringLiteral("2026-06-20T10:00:00"), QStringLiteral("B0DRESS0001"),
                             {QStringLiteral("B0CH000005")}, {}, Qt::black);

        APlusBatchRefresher r(root);
        const APlusScanSummary sum = r.scanEligibleFolders();
        QCOMPARE(sum.eligible.size(), 1);
        QCOMPARE(sum.eligible.first().folderName, QStringLiteral("B0WOMEN0001-pumps"));
        QCOMPARE(sum.skippedMenShoes.size(), 1);
        QCOMPARE(sum.skippedAfterCutoff.size(), 1);
        QCOMPARE(sum.skippedNeverUploaded.size(), 1);
        QCOMPARE(sum.skippedOtherCategories.size(), 1);
    }

    void testIsolationAndDeltaRegenerationAcrossTwoProducts()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QDir root(tmp.path());
        const QDir sizing(root.filePath(QStringLiteral("sizing")));
        QVERIFY(QDir().mkpath(sizing.absolutePath()));

        // Product A: narrow-only women's shoe, 2 colors (Black, Red), Red excluded
        createFixtureProduct(sizing, QStringLiteral("B0PRODA0001-narrow-heels"), QStringLiteral("Shoes – Women"),
                             QStringLiteral("2026-06-20T10:00:00"), QStringLiteral("B0PRODA0001"),
                             {QStringLiteral("B0A_BLK_36")}, QStringLiteral("Red"),
                             QColor(10, 20, 30), QColor(200, 10, 10));

        // Product B: regular-width women's shoe, 2 colors (Black, Red), both active
        createFixtureProduct(sizing, QStringLiteral("B0PRODB0002-regular-heels"), QStringLiteral("Shoes – Women"),
                             QStringLiteral("2026-07-01T10:00:00"), QStringLiteral("B0PRODB0002"),
                             {QStringLiteral("B0B_BLK_36"), QStringLiteral("B0B_RED_36")}, QString{},
                             QColor(40, 50, 60), QColor(220, 30, 40));

        FakeCatalogGateway catGw;
        {
            APlusCatalogProductInfo a;
            a.ok = true;
            a.parentAsin = QStringLiteral("B0PRODA0001");
            a.title = QStringLiteral("Narrow Heels");
            a.shoeWidths = {QStringLiteral("Schmal")};
            a.activeMarketplaceIds = {QStringLiteral("A13V1IB3VIYZZH")}; // FR
            a.colorNames = {QStringLiteral("Black"), QStringLiteral("Red")};
            a.colorToAsins[QStringLiteral("black")] = {QStringLiteral("B0A_BLK_36"), QStringLiteral("B0A_BLK_37")};
            a.colorToAsins[QStringLiteral("red")]   = {QStringLiteral("B0A_RED_36")};
            a.asinToSize[QStringLiteral("B0A_BLK_36")] = QStringLiteral("36");
            a.asinToSize[QStringLiteral("B0A_BLK_37")] = QStringLiteral("37");
            catGw.byAsin.insert(a.parentAsin, a);
        }
        {
            APlusCatalogProductInfo b;
            b.ok = true;
            b.parentAsin = QStringLiteral("B0PRODB0002");
            b.title = QStringLiteral("Regular Heels");
            b.shoeWidths = {QStringLiteral("Medium")};
            b.activeMarketplaceIds = {QStringLiteral("A1F83G8C2ARO7P")}; // UK
            b.colorNames = {QStringLiteral("Black"), QStringLiteral("Red")};
            b.colorToAsins[QStringLiteral("black")] = {QStringLiteral("B0B_BLK_36")};
            b.colorToAsins[QStringLiteral("red")]   = {QStringLiteral("B0B_RED_36")};
            b.asinToSize[QStringLiteral("B0B_BLK_36")] = QStringLiteral("36");
            b.asinToSize[QStringLiteral("B0B_RED_36")] = QStringLiteral("36");
            catGw.byAsin.insert(b.parentAsin, b);
        }

        APlusBatchRefresher refresher(root);
        APlusPlanOptions planOpts;
        planOpts.catalogDelayMs = 0;
        APlusBatchJournal journal;
        runCoroSync(refresher.runPlan(&catGw, planOpts, &journal));

        // 1 unit for Product A (FR × Black, Red excluded) + 2 units for Product B (UK × Black, UK × Red) = 3 units
        QCOMPARE(journal.units.size(), 3);
        QVERIFY(QFileInfo::exists(sizing.filePath(QStringLiteral("B0PRODA0001-narrow-heels/aplus/index.json.pre-delta.bak"))));

        // Verify both regenerated charts exist, differ between narrow (-1.5) and regular (-1.0),
        // and that narrow chart A has the full-width #e8f6f3 narrow banner strip at its bottom edge.
        QImage scAUk(sizing.filePath(QStringLiteral("B0PRODA0001-narrow-heels/aplus/size_chart_uk/size_chart.png")));
        QImage scBUk(sizing.filePath(QStringLiteral("B0PRODB0002-regular-heels/aplus/size_chart_uk/size_chart.png")));
        QVERIFY(!scAUk.isNull());
        QVERIFY(!scBUk.isNull());
        QCOMPARE(scAUk.width(), 970);
        QCOMPARE(scBUk.width(), 970);
        QVERIFY(scAUk != scBUk);
        QCOMPARE(scAUk.pixelColor(2, scAUk.height() - 5), QColor(QStringLiteral("#e8f6f3")));
        QVERIFY(scBUk.pixelColor(2, scBUk.height() - 5) != QColor(QStringLiteral("#e8f6f3")));
        QImage scAFr(sizing.filePath(QStringLiteral("B0PRODA0001-narrow-heels/aplus/size_chart_fr/size_chart.png")));
        QImage scBFr(sizing.filePath(QStringLiteral("B0PRODB0002-regular-heels/aplus/size_chart_fr/size_chart.png")));
        QVERIFY(!scAFr.isNull());
        QVERIFY(!scBFr.isNull());
        QVERIFY(scAFr != scBFr);
        QCOMPARE(scAFr.height(), scBFr.height() + 36);

        // Verify Product A settings.ini saved narrow=true, delta=-1.5, and did NOT overwrite aplus/uploadedAt yet
        {
            QSettings sA(sizing.filePath(QStringLiteral("B0PRODA0001-narrow-heels/settings.ini")), QSettings::IniFormat);
            QCOMPARE(sA.value(QStringLiteral("sizing/useNarrowFootLengthCorrection")).toBool(), true);
            QCOMPARE(sA.value(QStringLiteral("sizing/narrowFootLengthCorrection")).toDouble(), -1.5);
            QCOMPARE(sA.value(QStringLiteral("aplus/uploadedAt")).toString(), QStringLiteral("2026-06-20T10:00:00"));
        }

        // Now test upload with 429 throttle on 2nd document -> instant pause, then clean resume!
        FakeUploadGateway upGw;
        upGw.throttleOnCreateCall = 2; // Unit 1 (Product A) succeeds, Unit 2 (Product B Black) hits 429

        APlusUploadOptions upOpts;
        upOpts.callDelayMs = 0;
        upOpts.callJitterMs = 0;
        upOpts.docCooldownMs = 0;
        upOpts.productCooldownMs = 0;

        APlusUploadRunResult res1;
        runCoroSync(refresher.runUpload(&upGw, upOpts, &res1));
        QCOMPARE(res1.outcome, APlusUploadRunResult::Outcome::PausedThrottle);
        QCOMPARE(res1.retryAfterSecs, 90);
        QCOMPARE(res1.unitsSubmitted, 1);
        QCOMPARE(res1.unitsRemaining, 2);
        QCOMPARE(res1.completedFolders, QStringList{QStringLiteral("B0PRODA0001-narrow-heels")});
        QCOMPARE(upGw.uploads.size(), 1); // Unit 3 was NOT attempted!
        QCOMPARE(upGw.uploads[0].asins, (QStringList{QStringLiteral("B0A_BLK_36"), QStringLiteral("B0A_BLK_37")}));

        // Product A (all units done) got aplus/uploadedAt updated; Product B did NOT!
        {
            QSettings sA(sizing.filePath(QStringLiteral("B0PRODA0001-narrow-heels/settings.ini")), QSettings::IniFormat);
            QVERIFY(QDateTime::fromString(sA.value(QStringLiteral("aplus/uploadedAt")).toString(), Qt::ISODate)
                    > APlusBatchRefresher::defaultCutoff());
            QSettings sB(sizing.filePath(QStringLiteral("B0PRODB0002-regular-heels/settings.ini")), QSettings::IniFormat);
            QCOMPARE(sB.value(QStringLiteral("aplus/uploadedAt")).toString(), QStringLiteral("2026-07-01T10:00:00"));
        }

        // Manual PAUSE sentinel blocks resume immediately with zero new calls
        writeTextFile(refresher.pauseSentinelPath(), QStringLiteral("paused"));
        APlusUploadRunResult resPaused;
        runCoroSync(refresher.runUpload(&upGw, upOpts, &resPaused));
        QCOMPARE(resPaused.outcome, APlusUploadRunResult::Outcome::PausedManual);
        QCOMPARE(upGw.uploads.size(), 1);
        QVERIFY(QFile::remove(refresher.pauseSentinelPath()));

        // Clear throttle and resume -> uploads units 2 & 3 WITHOUT duplicating unit 1
        upGw.throttleOnCreateCall = -1;
        APlusUploadRunResult res2;
        runCoroSync(refresher.runUpload(&upGw, upOpts, &res2));
        QCOMPARE(res2.outcome, APlusUploadRunResult::Outcome::Completed);
        QCOMPARE(res2.unitsSubmitted, 2);
        QCOMPARE(res2.unitsRemaining, 0);
        QCOMPARE(upGw.uploads.size(), 3);

        // Verify strict color & product isolation on all 3 uploaded documents!
        QCOMPARE(upGw.uploads[1].asins, QStringList{QStringLiteral("B0B_BLK_36")});
        QCOMPARE(upGw.uploads[2].asins, QStringList{QStringLiteral("B0B_RED_36")});
        // Check uploaded image pixel colors for Product B Black vs Product B Red (index 1 = product image after size chart)
        QImage imgBBlack = QImage::fromData(upGw.uploadedBytesById.value(upGw.uploads[1].imageUploadIds[1]), "PNG");
        QImage imgBRed   = QImage::fromData(upGw.uploadedBytesById.value(upGw.uploads[2].imageUploadIds[1]), "PNG");
        QCOMPARE(imgBBlack.pixelColor(10, 10), QColor(40, 50, 60));
        QCOMPARE(imgBRed.pixelColor(10, 10), QColor(220, 30, 40));
    }

    void testPathContainmentBlocksCrossFolderTamper()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QDir dirA(tmp.path() + QStringLiteral("/prodA/aplus"));
        const QDir dirB(tmp.path() + QStringLiteral("/prodB/aplus"));
        QVERIFY(QDir().mkpath(dirA.absolutePath()));
        QVERIFY(QDir().mkpath(dirB.absolutePath()));

        const QString fileA = dirA.filePath(QStringLiteral("img.png"));
        const QString fileB = dirB.filePath(QStringLiteral("img.png"));
        writeSolidPng(fileA, 10, 10, Qt::black);
        writeSolidPng(fileB, 10, 10, Qt::red);

        QVERIFY(APlusBatchRefresher::isPathStrictlyInsideDir(fileA, dirA));
        QVERIFY(!APlusBatchRefresher::isPathStrictlyInsideDir(fileB, dirA));
        QVERIFY(!APlusBatchRefresher::isPathStrictlyInsideDir(
            dirA.filePath(QStringLiteral("../../prodB/aplus/img.png")), dirA));
    }

    void testMiddleEastLocalesHeadlinesAndArabicShoeChart()
    {
        QCOMPARE(AmazonAplusApi::localeForMarketplace(QStringLiteral("A2VIGQ35RCS4UG")), QStringLiteral("en-AE"));
        QCOMPARE(AmazonAplusApi::localeForMarketplace(QStringLiteral("A17E79C6D8DWNP")), QStringLiteral("ar-SA"));

        QCOMPARE(APlusUploadDialog::sizeChartKeyForMarketplace(QStringLiteral("A2VIGQ35RCS4UG")), QStringLiteral("ae"));
        QCOMPARE(APlusUploadDialog::sizeChartKeyForMarketplace(QStringLiteral("A17E79C6D8DWNP")), QStringLiteral("sa"));
        QCOMPARE(APlusUploadDialog::faqLangKeyForMarketplace(QStringLiteral("A2VIGQ35RCS4UG")), QStringLiteral("en"));
        QCOMPARE(APlusUploadDialog::faqLangKeyForMarketplace(QStringLiteral("A17E79C6D8DWNP")), QStringLiteral("sa"));

        QCOMPARE(APlusBatchRefresher::sizeChartTitle(QStringLiteral("ar-SA")), QStringLiteral("جدول المقاسات"));
        QCOMPARE(APlusBatchRefresher::apparelSlogan(QStringLiteral("ar-SA")), QStringLiteral("ارتقِ بحضورك"));
        QCOMPARE(APlusBatchRefresher::sizeChartTitle(QStringLiteral("en-AE")), QStringLiteral("SIZE GUIDE"));
        QCOMPARE(APlusBatchRefresher::apparelSlogan(QStringLiteral("en-AE")), QStringLiteral("RAISE YOUR AURA"));

        const QJsonObject faqAr = APlusBatchRefresher::buildFaqModule(
            QStringLiteral("س: كيف أختار المقاس؟\nج: اختاري مقاسك الأوروبي المعتاد."),
            QStringLiteral("ar-SA"));
        const QJsonObject stdText = faqAr.value(QStringLiteral("standardText")).toObject();
        QCOMPARE(stdText.value(QStringLiteral("headline")).toObject().value(QStringLiteral("value")).toString(),
                 QStringLiteral("الأسئلة الشائعة"));
        const QString body0 = stdText.value(QStringLiteral("body")).toObject()
                                  .value(QStringLiteral("textList")).toArray().first()
                                  .toObject().value(QStringLiteral("value")).toString();
        QVERIFY(body0.startsWith(QStringLiteral("كيف أختار المقاس؟")));
        QVERIFY(!body0.contains(QStringLiteral("س:")));
        QVERIFY(!body0.contains(QStringLiteral("ج:")));

        // Verify women's shoe regeneration also writes Arabic size_chart_sa PNGs.
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QDir root(tmp.path());
        const QDir sizing(root.filePath(QStringLiteral("sizing")));
        QVERIFY(QDir().mkpath(sizing.absolutePath()));
        createFixtureProduct(sizing, QStringLiteral("B0MENA00001-heels"), QStringLiteral("Shoes – Women"),
                             QStringLiteral("2026-06-20T10:00:00"), QStringLiteral("B0MENA00001"),
                             {QStringLiteral("B0MCH00001")}, {}, Qt::black);

        FakeCatalogGateway catGw;
        APlusCatalogProductInfo info;
        info.ok = true;
        info.parentAsin = QStringLiteral("B0MENA00001");
        info.title = QStringLiteral("Women Heels");
        info.activeMarketplaceIds = {QStringLiteral("A17E79C6D8DWNP"), QStringLiteral("A2VIGQ35RCS4UG")};
        info.colorNames = {QStringLiteral("Black")};
        info.colorToAsins.insert(QStringLiteral("black"), {QStringLiteral("B0MCH00001")});
        info.asinToSize.insert(QStringLiteral("B0MCH00001"), QStringLiteral("37"));
        catGw.byAsin[QStringLiteral("B0MENA00001")] = info;
        APlusBatchRefresher refresher(root);
        APlusBatchJournal journal;
        APlusPlanOptions opts;
        opts.limitFolders = 1;
        runCoroSync(refresher.runPlan(&catGw, opts, &journal));

        QVERIFY(QFileInfo::exists(sizing.filePath(QStringLiteral("B0MENA00001-heels/aplus/size_chart_sa/size_chart.png"))));
        QVERIFY(QFileInfo::exists(sizing.filePath(QStringLiteral("B0MENA00001-heels/aplus/size_chart_sa/size_chart_mobile.png"))));
        bool sawSaUnit = false, sawAeUnit = false;
        for (const APlusBatchUnit &u : journal.units) {
            if (u.marketplaceId == QLatin1String("A17E79C6D8DWNP")) {
                sawSaUnit = true;
                QCOMPARE(u.locale, QStringLiteral("ar-SA"));
                QVERIFY(u.sizeChartPath.contains(QStringLiteral("size_chart_sa")));
            }
            if (u.marketplaceId == QLatin1String("A2VIGQ35RCS4UG")) {
                sawAeUnit = true;
                QCOMPARE(u.locale, QStringLiteral("en-AE"));
            }
        }
        QVERIFY(sawSaUnit);
        QVERIFY(sawAeUnit);
    }

    void testLatestAvailableImagesAcrossVersions()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QDir aplusDir(QDir(tmp.path()).filePath(QStringLiteral("aplus")));
        QVERIFY(QDir().mkpath(aplusDir.absolutePath()));

        const QDateTime t1 = QDateTime::fromString(QStringLiteral("2026-11-09T21:39:14"), Qt::ISODate);
        const QDateTime t2 = QDateTime::fromString(QStringLiteral("2026-11-09T21:42:40"), Qt::ISODate);
        const QDateTime t3 = QDateTime::fromString(QStringLiteral("2026-11-09T21:45:00"), Qt::ISODate);

        APlusContent content;
        content.setDir(aplusDir);

        // Case 1: v0 has desktop only, v1 has mobile only (CJNS1694462 scenario).
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_color_red/v1_mobile.png")), 600, 600, Qt::red);
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_color_red/v2_desktop.png")), 970, 600, Qt::red);
        content.pushVersion(QStringLiteral("image_color_red"), APlusElementType::Image,
                            QStringLiteral("Color - Red"),
                            {t1, QString{}, QStringLiteral("image_color_red/v1_mobile.png")});
        content.pushVersion(QStringLiteral("image_color_red"), APlusElementType::Image,
                            QStringLiteral("Color - Red"),
                            {t2, QStringLiteral("image_color_red/v2_desktop.png"), QString{}});

        // Case 2: v0 has mobile only, v1 has desktop only (reverse split).
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_aspirational/v1_desktop.png")), 970, 600, Qt::blue);
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_aspirational/v2_mobile.png")), 600, 600, Qt::blue);
        content.pushVersion(QStringLiteral("image_aspirational"), APlusElementType::Image,
                            QStringLiteral("Aspirational"),
                            {t1, QStringLiteral("image_aspirational/v1_desktop.png"), QString{}});
        content.pushVersion(QStringLiteral("image_aspirational"), APlusElementType::Image,
                            QStringLiteral("Aspirational"),
                            {t2, QString{}, QStringLiteral("image_aspirational/v2_mobile.png")});

        // Case 3: 3 versions — desktop only on oldest (v2), mobile on newest (v0) & middle (v1).
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_detail_red/v1_desktop.png")), 970, 600, Qt::green);
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_detail_red/v2_mobile.png")), 600, 600, Qt::green);
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_detail_red/v3_mobile.png")), 600, 600, Qt::green);
        content.pushVersion(QStringLiteral("image_detail_red"), APlusElementType::Image,
                            QStringLiteral("Detail - Red"),
                            {t1, QStringLiteral("image_detail_red/v1_desktop.png"), QString{}});
        content.pushVersion(QStringLiteral("image_detail_red"), APlusElementType::Image,
                            QStringLiteral("Detail - Red"),
                            {t2, QString{}, QStringLiteral("image_detail_red/v2_mobile.png")});
        content.pushVersion(QStringLiteral("image_detail_red"), APlusElementType::Image,
                            QStringLiteral("Detail - Red"),
                            {t3, QString{}, QStringLiteral("image_detail_red/v3_mobile.png")});

        // Case 4: v0 references a missing desktop file on disk; v1 has valid desktop + mobile.
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_fallback/v1_desktop.png")), 970, 600, Qt::cyan);
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_fallback/v1_mobile.png")), 600, 600, Qt::cyan);
        content.pushVersion(QStringLiteral("image_fallback"), APlusElementType::Image,
                            QStringLiteral("Fallback"),
                            {t1, QStringLiteral("image_fallback/v1_desktop.png"),
                             QStringLiteral("image_fallback/v1_mobile.png")});
        content.pushVersion(QStringLiteral("image_fallback"), APlusElementType::Image,
                            QStringLiteral("Fallback"),
                            {t2, QStringLiteral("image_fallback/v2_missing_desktop.png"), QString{}});

        // Case 5: Desktop only across all versions (no mobile anywhere) -> must be excluded.
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_desktop_only/v1_desktop.png")), 970, 600, Qt::yellow);
        content.pushVersion(QStringLiteral("image_desktop_only"), APlusElementType::Image,
                            QStringLiteral("Desktop Only"),
                            {t1, QStringLiteral("image_desktop_only/v1_desktop.png"), QString{}});

        // Case 6: Mobile only across all versions (no desktop anywhere) -> must be excluded.
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_mobile_only/v1_mobile.png")), 600, 600, Qt::magenta);
        content.pushVersion(QStringLiteral("image_mobile_only"), APlusElementType::Image,
                            QStringLiteral("Mobile Only"),
                            {t1, QString{}, QStringLiteral("image_mobile_only/v1_mobile.png")});

        // Case 7: Two full versions, then selectively delete mobile from v0 and desktop from v1
        // (and share a file across versions to verify clearVersionFile preserves shared files).
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_selective/v1_desktop.png")), 970, 600, Qt::darkRed);
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_selective/v1_mobile.png")), 600, 600, Qt::darkRed);
        writeSolidPng(aplusDir.filePath(QStringLiteral("image_selective/v2_desktop.png")), 970, 600, Qt::darkBlue);
        content.pushVersion(QStringLiteral("image_selective"), APlusElementType::Image,
                            QStringLiteral("Selective Delete"),
                            {t1, QStringLiteral("image_selective/v1_desktop.png"),
                             QStringLiteral("image_selective/v1_mobile.png")});
        content.pushVersion(QStringLiteral("image_selective"), APlusElementType::Image,
                            QStringLiteral("Selective Delete"),
                            {t2, QStringLiteral("image_selective/v2_desktop.png"),
                             QStringLiteral("image_selective/v1_mobile.png")});
        // Delete mobile from v0 (index 0) -> shared v1_mobile.png must stay on disk for v1!
        content.clearVersionFile(QStringLiteral("image_selective"), 0, /*desktop=*/false);
        // Delete desktop from v1 (index 1) -> v1 keeps v1_mobile.png, v0 keeps v2_desktop.png.
        content.clearVersionFile(QStringLiteral("image_selective"), 1, /*desktop=*/true);
        QVERIFY(QFileInfo::exists(aplusDir.filePath(QStringLiteral("image_selective/v1_mobile.png"))));
        QVERIFY(QFileInfo::exists(aplusDir.filePath(QStringLiteral("image_selective/v2_desktop.png"))));
        QVERIFY(!QFileInfo::exists(aplusDir.filePath(QStringLiteral("image_selective/v1_desktop.png"))));

        // Verify APlusElement::latestDesktopFile / latestMobileFile directly.
        const APlusElement *elDet = content.findElement(QStringLiteral("image_detail_red"));
        QVERIFY(elDet != nullptr);
        QCOMPARE(elDet->latestDesktopFile(aplusDir), QStringLiteral("image_detail_red/v1_desktop.png"));
        QCOMPARE(elDet->latestMobileFile(aplusDir), QStringLiteral("image_detail_red/v3_mobile.png"));

        // Verify APlusUploadDialog::buildElementInfos picks up all 5 complete elements and skips incomplete ones.
        const QList<APlusUploadDialog::ElementInfo> infos = APlusUploadDialog::buildElementInfos(content);
        QHash<QString, QString> pathById;
        for (const auto &info : infos)
            pathById.insert(info.id, info.imagePath);

        QCOMPARE(pathById.size(), 5);
        QCOMPARE(pathById.value(QStringLiteral("image_color_red")),
                 aplusDir.filePath(QStringLiteral("image_color_red/v2_desktop.png")));
        QCOMPARE(pathById.value(QStringLiteral("image_aspirational")),
                 aplusDir.filePath(QStringLiteral("image_aspirational/v1_desktop.png")));
        QCOMPARE(pathById.value(QStringLiteral("image_detail_red")),
                 aplusDir.filePath(QStringLiteral("image_detail_red/v1_desktop.png")));
        QCOMPARE(pathById.value(QStringLiteral("image_fallback")),
                 aplusDir.filePath(QStringLiteral("image_fallback/v1_desktop.png")));
        QCOMPARE(pathById.value(QStringLiteral("image_selective")),
                 aplusDir.filePath(QStringLiteral("image_selective/v2_desktop.png")));
        QVERIFY(!pathById.contains(QStringLiteral("image_desktop_only")));
        QVERIFY(!pathById.contains(QStringLiteral("image_mobile_only")));

        // Verify APlusBatchRefresher::runPlan also includes split-version images.
        const QDir batchRoot(QDir(tmp.path()).filePath(QStringLiteral("batch_root")));
        const QDir sizing(batchRoot.filePath(QStringLiteral("sizing")));
        QVERIFY(QDir().mkpath(sizing.absolutePath()));
        createFixtureProduct(sizing, QStringLiteral("B0SPLIT0001-boots"), QStringLiteral("Shoes – Women"),
                             QStringLiteral("2026-06-20T10:00:00"), QStringLiteral("B0SPLIT0001"),
                             {QStringLiteral("B0SCH00001")}, {}, Qt::red);

        const QDir prodAplus(sizing.filePath(QStringLiteral("B0SPLIT0001-boots/aplus")));
        APlusContent prodContent;
        prodContent.setDir(prodAplus);
        QVERIFY(prodContent.load());
        // Replace image_color_black with a split-version image_color_red (v0 desktop, v1 mobile)
        // plus a reverse-split image_aspirational (v0 mobile, v1 desktop).
        writeSolidPng(prodAplus.filePath(QStringLiteral("image_color_red/v1_mobile.png")), 600, 600, Qt::red);
        writeSolidPng(prodAplus.filePath(QStringLiteral("image_color_red/v2_desktop.png")), 970, 600, Qt::red);
        prodContent.pushVersion(QStringLiteral("image_color_red"), APlusElementType::Image,
                                QStringLiteral("Color - Red"),
                                {t1, QString{}, QStringLiteral("image_color_red/v1_mobile.png")});
        prodContent.pushVersion(QStringLiteral("image_color_red"), APlusElementType::Image,
                                QStringLiteral("Color - Red"),
                                {t2, QStringLiteral("image_color_red/v2_desktop.png"), QString{}});
        writeSolidPng(prodAplus.filePath(QStringLiteral("image_aspirational/v1_desktop.png")), 970, 600, Qt::blue);
        writeSolidPng(prodAplus.filePath(QStringLiteral("image_aspirational/v2_mobile.png")), 600, 600, Qt::blue);
        prodContent.pushVersion(QStringLiteral("image_aspirational"), APlusElementType::Image,
                                QStringLiteral("Aspirational"),
                                {t1, QStringLiteral("image_aspirational/v1_desktop.png"), QString{}});
        prodContent.pushVersion(QStringLiteral("image_aspirational"), APlusElementType::Image,
                                QStringLiteral("Aspirational"),
                                {t2, QString{}, QStringLiteral("image_aspirational/v2_mobile.png")});

        FakeCatalogGateway catGw;
        APlusCatalogProductInfo pinfo;
        pinfo.ok = true;
        pinfo.parentAsin = QStringLiteral("B0SPLIT0001");
        pinfo.title = QStringLiteral("Women Boots");
        pinfo.activeMarketplaceIds = {QStringLiteral("A1PA6795UKMFR9")};
        pinfo.colorNames = {QStringLiteral("Red")};
        pinfo.colorToAsins.insert(QStringLiteral("red"), {QStringLiteral("B0SCH00001")});
        pinfo.asinToSize.insert(QStringLiteral("B0SCH00001"), QStringLiteral("44"));
        catGw.byAsin[QStringLiteral("B0SPLIT0001")] = pinfo;

        APlusBatchRefresher refresher(batchRoot);
        APlusBatchJournal journal;
        APlusPlanOptions opts;
        opts.limitFolders = 1;
        runCoroSync(refresher.runPlan(&catGw, opts, &journal));

        QCOMPARE(journal.units.size(), 1);
        const auto &imgs = journal.units.first().imageElements;
        QHash<QString, QString> batchPaths;
        for (const auto &im : imgs)
            batchPaths.insert(im.id, im.path);
        QCOMPARE(batchPaths.value(QStringLiteral("image_color_red")),
                 prodAplus.filePath(QStringLiteral("image_color_red/v2_desktop.png")));
        QCOMPARE(batchPaths.value(QStringLiteral("image_aspirational")),
                 prodAplus.filePath(QStringLiteral("image_aspirational/v1_desktop.png")));
    }
};

QTEST_MAIN(APlusBatchRefresherTests)
#include "tst_aplusbatchrefresher.moc"
