#include <QtTest>
#include <QCoreApplication>
#include <QTemporaryDir>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <QEventLoop>
#include <QSignalSpy>
#include <QDate>
#include <QString>
#include <QByteArray>
#include <QStringList>
#include <QMap>
#include <QCoreApplication>

#include "apis/AmazonCatalogApi.h"
#include "apis/TreeSizingAsins.h"
#include "aplus/APlusContent.h"

// ---------------------------------------------------------------------------
// Mock JSON helpers
// ---------------------------------------------------------------------------

static QByteArray makeChildJson(const QString& asin, const QString& parentAsin,
                                const QString& color, const QString& size, bool hasSizeChart,
                                const QStringList& imageUrls = {})
{
    QString sizeChartArr = hasSizeChart
        ? QStringLiteral("[{\"marketplace_id\":\"A13V1IB3VIYZZH\",\"value\":\"12345\"}]")
        : QStringLiteral("[]");

    QString imagesSection;
    if (!imageUrls.isEmpty()) {
        QStringList imgEntries;
        for (int i = 0; i < imageUrls.size(); ++i) {
            const QString variant = (i == 0)
                ? QStringLiteral("MAIN")
                : QStringLiteral("PT%1").arg(i, 2, 10, QLatin1Char('0'));
            imgEntries << QStringLiteral(
                "{\"variant\":\"%1\",\"link\":\"%2\",\"width\":1500,\"height\":1500}")
                .arg(variant, imageUrls.at(i));
        }
        imagesSection = QStringLiteral(
            ",  \"images\": [{\"marketplaceId\": \"A1PA6795UKMFR9\", \"images\": [%1]}]")
            .arg(imgEntries.join(QLatin1Char(',')));
    }

    return QString(
        "{"
        "  \"asin\": \"%1\","
        "  \"relationships\": ["
        "    {"
        "      \"marketplaceId\": \"A13V1IB3VIYZZH\","
        "      \"parentAsins\": [\"%2\"],"
        "      \"relationships\": ["
        "        {\"type\": \"VARIATION\", \"parentAsins\": [\"%2\"]}"
        "      ]"
        "    }"
        "  ],"
        "  \"summaries\": ["
        "    {\"marketplaceId\": \"A13V1IB3VIYZZH\", \"itemName\": \"Product %1\"}"
        "  ],"
        "  \"attributes\": {"
        "    \"color\": [{\"value\": \"%3\", \"marketplace_id\": \"A13V1IB3VIYZZH\"}],"
        "    \"size\":  [{\"value\": \"%4\", \"marketplace_id\": \"A13V1IB3VIYZZH\"}],"
        "    \"size_chart_node_id\": %5"
        "  }"
        "%6"
        "}"
    ).arg(asin, parentAsin, color, size, sizeChartArr, imagesSection).toUtf8();
}

static QByteArray makeParentJson(const QString& parentAsin, const QStringList& childAsins)
{
    QStringList quoted;
    for (const QString& c : childAsins) quoted << ("\"" + c + "\"");
    const QString childList = quoted.join(",");

    return QString(
        "{"
        "  \"asin\": \"%1\","
        "  \"relationships\": ["
        "    {"
        "      \"marketplaceId\": \"A13V1IB3VIYZZH\","
        "      \"childAsins\": [%2],"
        "      \"relationships\": ["
        "        {\"type\": \"VARIATION\", \"childAsins\": [%2]}"
        "      ]"
        "    }"
        "  ],"
        "  \"summaries\": ["
        "    {\"marketplaceId\": \"A13V1IB3VIYZZH\", \"itemName\": \"Parent %1\"}"
        "  ],"
        "  \"attributes\": {}"
        "}"
    ).arg(parentAsin, childList).toUtf8();
}

// ---------------------------------------------------------------------------
// Helper: wait for modelReset (or timeout)
//
// IMPORTANT: create the QSignalSpy BEFORE calling model.load() so that
// synchronous completions (e.g. mock-based tests) are captured.
// Usage:
//   QSignalSpy spy(&model, &QAbstractItemModel::modelReset);
//   model.load(...);
//   QVERIFY(waitForModelReset(spy));
// ---------------------------------------------------------------------------

static bool waitForModelReset(QSignalSpy& spy, int timeoutMs = 5000)
{
    // Signal may have already been emitted synchronously (mock path).
    if (!spy.isEmpty())
        return true;
    return spy.wait(timeoutMs);
}

// ---------------------------------------------------------------------------
// Test class
// ---------------------------------------------------------------------------

class Test_Tree_Sizing_Asins : public QObject
{
    Q_OBJECT

public:
    Test_Tree_Sizing_Asins() = default;
    ~Test_Tree_Sizing_Asins() override = default;

private slots:
    void initTestCase();
    void cleanupTestCase();

    void test_load_from_asin_two_colors_two_sizes();
    void test_record_size_image_updates_json();
    void test_record_aplus_updates_json();
    void test_parent_row_columns();
    void test_json_persistence_across_instances();
    void test_load_error_on_empty_response();
    void test_dedup_german_compound_color_when_missing_on_uk();
    void test_unify_conflicting_uk_colors_for_same_source_color();
    void test_uk_color_majority_vote_overrides_outlier_even_when_first();
    void test_fetch_child_health_not_found_error_body();
    void test_aplus_active_faq_paths_excludes_old_versions();
    void test_aplus_parse_assessment_and_delete_failed_items();
    void test_middle_east_marketplaces_probed_independently();
    void test_parse_listings_search_images_skips_refurbished_and_prefers_richest();
    void test_inactive_variation_uses_listings_api_images_over_collapsed_catalog();
    void test_inactive_variation_falls_back_to_distinct_uk_catalog_images_without_listings();

#ifdef DO_REAL_AMAZON_TESTS
    void test_real_b0dftx45y9_eu();
    void test_real_b0dftx45y9_us();
    void test_real_load_error_bad_credentials();
    void test_real_no_error_good_credentials();
#endif

private:
    QTemporaryDir m_tempDir;
};

void Test_Tree_Sizing_Asins::initTestCase()
{
    QVERIFY(m_tempDir.isValid());
}

void Test_Tree_Sizing_Asins::cleanupTestCase()
{
}

// ---------------------------------------------------------------------------
// test_load_from_asin_two_colors_two_sizes
// ---------------------------------------------------------------------------

void Test_Tree_Sizing_Asins::test_load_from_asin_two_colors_two_sizes()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    AmazonCatalogApi api("clientId", "clientSecret", "refreshToken",
                         "refreshToken", "refreshToken");

    api.setMockForTests([](const QString& path, const QMap<QString,QString>& /*qp*/) -> QByteArray {
        if (path.endsWith("/B0CHILD0001")) {
            return makeChildJson("B0CHILD0001", "B0PARENT01", "Blue", "S", false);
        }
        if (path.endsWith("/B0CHILD0002")) {
            return makeChildJson("B0CHILD0002", "B0PARENT01", "Red", "M", true);
        }
        if (path.endsWith("/B0PARENT01")) {
            return makeParentJson("B0PARENT01", {"B0CHILD0001", "B0CHILD0002"});
        }
        return {};
    });

    QDir workDir(m_tempDir.path());
    TreeSizingAsins model(workDir);
    model.setApiClient(&api);

    // Spy must be connected before load() so synchronous (mock) completions are captured.
    QSignalSpy resetSpy(&model, &QAbstractItemModel::modelReset);
    model.load("B0CHILD0001");
    QVERIFY2(waitForModelReset(resetSpy), "TreeSizingAsins did not emit modelReset");

    QCOMPARE(model.rowCount(QModelIndex{}), 1);

    const QModelIndex parentIdx = model.index(0, 0, QModelIndex{});
    QVERIFY(parentIdx.isValid());
    QCOMPARE(model.rowCount(parentIdx), 2);

    // Child 0: Blue / S / no size chart
    const QModelIndex c0Asin = model.index(0, TreeSizingAsins::ASIN, parentIdx);
    QCOMPARE(model.data(c0Asin, Qt::DisplayRole).toString(), QString("B0CHILD0001"));
    QCOMPARE(model.data(model.index(0, TreeSizingAsins::Color, parentIdx), Qt::DisplayRole).toString(),
             QString("Blue"));
    QCOMPARE(model.data(model.index(0, TreeSizingAsins::Size, parentIdx), Qt::DisplayRole).toString(),
             QString("S"));
    QCOMPARE(model.data(model.index(0, TreeSizingAsins::SizeTable, parentIdx), Qt::CheckStateRole).toInt(),
             int(Qt::Unchecked));

    // Child 1: Red / M / with size chart
    QCOMPARE(model.data(model.index(1, TreeSizingAsins::ASIN,  parentIdx), Qt::DisplayRole).toString(),
             QString("B0CHILD0002"));
    QCOMPARE(model.data(model.index(1, TreeSizingAsins::Color, parentIdx), Qt::DisplayRole).toString(),
             QString("Red"));
    QCOMPARE(model.data(model.index(1, TreeSizingAsins::Size,  parentIdx), Qt::DisplayRole).toString(),
             QString("M"));
    QCOMPARE(model.data(model.index(1, TreeSizingAsins::SizeTable, parentIdx), Qt::CheckStateRole).toInt(),
             int(Qt::Checked));
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined for this build");
#endif
}

// ---------------------------------------------------------------------------
// test_record_size_image_updates_json
// ---------------------------------------------------------------------------

void Test_Tree_Sizing_Asins::test_record_size_image_updates_json()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    QTemporaryDir local;
    QVERIFY(local.isValid());
    QDir workDir(local.path());

    AmazonCatalogApi api("c", "c", "r", "r", "r", "a", "s");
    api.setMockForTests([](const QString& path, const QMap<QString,QString>&) -> QByteArray {
        if (path.endsWith("/B0CHILD0001"))
            return makeChildJson("B0CHILD0001", "B0PARENT01", "Blue", "S", false);
        if (path.endsWith("/B0PARENT01"))
            return makeParentJson("B0PARENT01", {"B0CHILD0001"});
        return {};
    });

    TreeSizingAsins model(workDir);
    model.setApiClient(&api);
    QSignalSpy resetSpy1(&model, &QAbstractItemModel::modelReset);
    model.load("B0CHILD0001");
    QVERIFY(waitForModelReset(resetSpy1));

    const QModelIndex parentIdx = model.index(0, 0, QModelIndex{});
    QCOMPARE(model.rowCount(parentIdx), 1);

    model.recordSizeImageUploaded("B0CHILD0001", QDate(2024,1,15), "A13V1IB3VIYZZH");
    const QModelIndex idx = model.index(0, TreeSizingAsins::SizeImage, parentIdx);
    QCOMPARE(model.data(idx, Qt::DisplayRole).toString(), QString("2024-01-15"));

    // Verify JSON file
    const QString jsonPath = workDir.filePath("sizing_upload.json");
    QVERIFY(QFile::exists(jsonPath));
    QFile f(jsonPath);
    QVERIFY(f.open(QIODevice::ReadOnly));
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    f.close();
    QVERIFY(doc.isObject());
    QCOMPARE(doc.object().value("sizeImages").toObject().value("B0CHILD0001").toString(),
             QString("2024-01-15"));
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined");
#endif
}

// ---------------------------------------------------------------------------
// test_record_aplus_updates_json
// ---------------------------------------------------------------------------

void Test_Tree_Sizing_Asins::test_record_aplus_updates_json()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    QTemporaryDir local;
    QVERIFY(local.isValid());
    QDir workDir(local.path());

    AmazonCatalogApi api("c", "c", "r", "r", "r", "a", "s");
    api.setMockForTests([](const QString& path, const QMap<QString,QString>&) -> QByteArray {
        if (path.endsWith("/B0CHILD0001"))
            return makeChildJson("B0CHILD0001", "B0PARENT01", "Blue", "S", false);
        if (path.endsWith("/B0PARENT01"))
            return makeParentJson("B0PARENT01", {"B0CHILD0001"});
        return {};
    });

    TreeSizingAsins model(workDir);
    model.setApiClient(&api);
    QSignalSpy resetSpy2(&model, &QAbstractItemModel::modelReset);
    model.load("B0CHILD0001");
    QVERIFY(waitForModelReset(resetSpy2));

    const QModelIndex parentIdx = model.index(0, 0, QModelIndex{});
    model.recordAPlusUploaded("B0CHILD0001", QDate(2024,1,16), "A13V1IB3VIYZZH");
    const QModelIndex idx = model.index(0, TreeSizingAsins::APlusContent, parentIdx);
    QCOMPARE(model.data(idx, Qt::DisplayRole).toString(), QString("2024-01-16"));

    const QString jsonPath = workDir.filePath("sizing_upload.json");
    QVERIFY(QFile::exists(jsonPath));
    QFile f(jsonPath);
    QVERIFY(f.open(QIODevice::ReadOnly));
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    f.close();
    QCOMPARE(doc.object().value("aPlus").toObject().value("B0CHILD0001").toString(),
             QString("2024-01-16"));
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined");
#endif
}

// ---------------------------------------------------------------------------
// test_parent_row_columns
// ---------------------------------------------------------------------------

void Test_Tree_Sizing_Asins::test_parent_row_columns()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    QTemporaryDir local;
    QVERIFY(local.isValid());
    QDir workDir(local.path());

    AmazonCatalogApi api("c", "c", "r", "r", "r", "a", "s");
    api.setMockForTests([](const QString& path, const QMap<QString,QString>&) -> QByteArray {
        if (path.endsWith("/B0CHILD0001"))
            return makeChildJson("B0CHILD0001", "B0PARENT01", "Blue", "S", false);
        if (path.endsWith("/B0PARENT01"))
            return makeParentJson("B0PARENT01", {"B0CHILD0001"});
        return {};
    });

    TreeSizingAsins model(workDir);
    model.setApiClient(&api);
    QSignalSpy resetSpy3(&model, &QAbstractItemModel::modelReset);
    model.load("B0CHILD0001");
    QVERIFY(waitForModelReset(resetSpy3));

    const QModelIndex parentIdx = model.index(0, 0, QModelIndex{});
    QVERIFY(parentIdx.isValid());

    // Parent row: only SKU and ASIN populated; all other columns empty
    QCOMPARE(model.data(model.index(0, TreeSizingAsins::ASIN, QModelIndex{}), Qt::DisplayRole).toString(),
             QString("B0PARENT01"));

    QVERIFY(model.data(model.index(0, TreeSizingAsins::Title, QModelIndex{}), Qt::DisplayRole).toString().isEmpty());
    QVERIFY(model.data(model.index(0, TreeSizingAsins::Size,  QModelIndex{}), Qt::DisplayRole).toString().isEmpty());
    QVERIFY(model.data(model.index(0, TreeSizingAsins::Color, QModelIndex{}), Qt::DisplayRole).toString().isEmpty());
    QVERIFY(model.data(model.index(0, TreeSizingAsins::SizeImage, QModelIndex{}), Qt::DisplayRole).toString().isEmpty());
    QVERIFY(model.data(model.index(0, TreeSizingAsins::APlusContent, QModelIndex{}), Qt::DisplayRole).toString().isEmpty());

    // SizeTable on parent row: no CheckStateRole, not user-checkable
    QVariant checkVar = model.data(model.index(0, TreeSizingAsins::SizeTable, QModelIndex{}), Qt::CheckStateRole);
    QVERIFY(!checkVar.isValid());

    const Qt::ItemFlags pFlags = model.flags(model.index(0, TreeSizingAsins::SizeTable, QModelIndex{}));
    QVERIFY((pFlags & Qt::ItemIsUserCheckable) == 0);
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined");
#endif
}

// ---------------------------------------------------------------------------
// test_json_persistence_across_instances
// ---------------------------------------------------------------------------

void Test_Tree_Sizing_Asins::test_json_persistence_across_instances()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    QTemporaryDir local;
    QVERIFY(local.isValid());
    QDir workDir(local.path());

    auto mockFn = [](const QString& path, const QMap<QString,QString>&) -> QByteArray {
        if (path.endsWith("/B0CHILD0001"))
            return makeChildJson("B0CHILD0001", "B0PARENT01", "Blue", "S", false);
        if (path.endsWith("/B0PARENT01"))
            return makeParentJson("B0PARENT01", {"B0CHILD0001"});
        return {};
    };

    // First instance: record upload date
    {
        AmazonCatalogApi api("c", "c", "r", "r", "r", "a", "s");
        api.setMockForTests(mockFn);
        TreeSizingAsins model(workDir);
        model.setApiClient(&api);
        QSignalSpy spy4a(&model, &QAbstractItemModel::modelReset);
        model.load("B0CHILD0001");
        QVERIFY(waitForModelReset(spy4a));
        model.recordSizeImageUploaded("B0CHILD0001", QDate(2024, 3, 1), "A13V1IB3VIYZZH");
    }

    // Second instance: should pick up the saved date
    {
        AmazonCatalogApi api("c", "c", "r", "r", "r", "a", "s");
        api.setMockForTests(mockFn);
        TreeSizingAsins model(workDir);
        model.setApiClient(&api);
        QSignalSpy spy4b(&model, &QAbstractItemModel::modelReset);
        model.load("B0CHILD0001");
        QVERIFY(waitForModelReset(spy4b));

        const QModelIndex parentIdx = model.index(0, 0, QModelIndex{});
        const QModelIndex siIdx = model.index(0, TreeSizingAsins::SizeImage, parentIdx);
        QCOMPARE(model.data(siIdx, Qt::DisplayRole).toString(), QString("2024-03-01"));
    }
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined");
#endif
}

// ---------------------------------------------------------------------------
// test_load_error_on_empty_response
// Mock returns empty body -> fetchVariationFamily -> empty family -> loadError emitted
// ---------------------------------------------------------------------------

void Test_Tree_Sizing_Asins::test_load_error_on_empty_response()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    AmazonCatalogApi api("c","c","r","r","r","a","s");
    api.setMockForTests([](const QString&, const QMap<QString,QString>&) -> QByteArray {
        return {};  // Empty = simulated network/auth failure
    });

    QDir workDir(m_tempDir.path());
    TreeSizingAsins model(workDir);
    model.setApiClient(&api);

    QSignalSpy errorSpy(&model, &TreeSizingAsins::loadError);
    QSignalSpy resetSpy(&model, &QAbstractItemModel::modelReset);
    model.load("BADASIN00001", "A13V1IB3VIYZZH");

    // loadError must fire; model must stay empty (modelReset may also fire for the clear)
    QVERIFY(errorSpy.count() > 0 || errorSpy.wait(5000));
    QCOMPARE(model.rowCount(QModelIndex{}), 0);
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined");
#endif
}

void Test_Tree_Sizing_Asins::test_dedup_german_compound_color_when_missing_on_uk()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    AmazonCatalogApi api("clientId", "clientSecret", "refreshToken",
                         "refreshToken", "refreshToken");

    // Simulate B0HKCP1JS9 on DE (A1PA6795UKMFR9) with 2 children:
    // - B0HJD8JLSC (32 EU): "Braun Kastanienbraun" on DE, 404 NOT_FOUND on UK (A1F83G8C2ARO7P)
    // - B0HJD59LWF (33 EU): "Braun" on DE, "Brown" on UK (A1F83G8C2ARO7P)
    api.setMockForTests([](const QString& path, const QMap<QString,QString>& qp) -> QByteArray {
        const QString mkt = qp.value(QStringLiteral("marketplaceIds"));
        if (path.endsWith("/B0HKCP1JS9")) {
            return makeParentJson("B0HKCP1JS9", {"B0HJD8JLSC", "B0HJD59LWF"});
        }
        if (path.endsWith("/B0HJD8JLSC")) {
            if (mkt == QLatin1String("A1F83G8C2ARO7P")) {
                return QByteArrayLiteral(
                    R"({"errors":[{"code":"NOT_FOUND","message":"Requested item, B0HJD8JLSC, not found in marketplace(s) A1F83G8C2ARO7P."}]})");
            }
            return makeChildJson("B0HJD8JLSC", "B0HKCP1JS9", "Braun Kastanienbraun", "32 EU", false);
        }
        if (path.endsWith("/B0HJD59LWF")) {
            if (mkt == QLatin1String("A1F83G8C2ARO7P")) {
                return makeChildJson("B0HJD59LWF", "B0HKCP1JS9", "Brown", "33 EU", false);
            }
            return makeChildJson("B0HJD59LWF", "B0HKCP1JS9", "Braun", "33 EU", false);
        }
        return {};
    });

    QTemporaryDir local;
    QVERIFY(local.isValid());
    TreeSizingAsins model(QDir(local.path()));
    model.setApiClient(&api);

    QList<QPair<QString, QStringList>> capturedVariants;
    QMap<QString, QStringList> capturedColorAsins;
    QObject::connect(&model, &TreeSizingAsins::variantImagesFetched,
                     &model, [&](const QList<QPair<QString, QStringList>>& v) { capturedVariants = v; });
    QObject::connect(&model, &TreeSizingAsins::colorAsinsReady,
                     &model, [&](const QMap<QString, QStringList>& m) { capturedColorAsins = m; });

    QSignalSpy resetSpy(&model, &QAbstractItemModel::modelReset);
    model.load("B0HKCP1JS9");
    QVERIFY2(waitForModelReset(resetSpy), "TreeSizingAsins did not emit modelReset");

    const QModelIndex parentIdx = model.index(0, 0, QModelIndex{});
    QVERIFY(parentIdx.isValid());
    QCOMPARE(model.rowCount(parentIdx), 2);

    // Both children must be unified to English "Brown"
    QCOMPARE(model.data(model.index(0, TreeSizingAsins::Color, parentIdx), Qt::DisplayRole).toString(),
             QStringLiteral("Brown"));
    QCOMPARE(model.data(model.index(1, TreeSizingAsins::Color, parentIdx), Qt::DisplayRole).toString(),
             QStringLiteral("Brown"));

    // Only one distinct color variant emitted
    QCOMPARE(capturedVariants.size(), 1);
    QCOMPARE(capturedVariants.first().first, QStringLiteral("Brown"));

    // colorAsinsReady maps "brown" to both child ASINs
    QCOMPARE(capturedColorAsins.size(), 1);
    QCOMPARE(capturedColorAsins.value(QStringLiteral("brown")),
             (QStringList{QStringLiteral("B0HJD8JLSC"), QStringLiteral("B0HJD59LWF")}));
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined");
#endif
}

void Test_Tree_Sizing_Asins::test_unify_conflicting_uk_colors_for_same_source_color()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    AmazonCatalogApi api("clientId", "clientSecret", "refreshToken",
                         "refreshToken", "refreshToken");

    // Reproduces B0G4JR84WW (P-CJNS2564799-MJHEELS):
    // DE has 3 colours: "Beige Elfenbein Weiß", "Schwarz", and "Bordeauxrot".
    // Only two red sizes exist on UK, with conflicting names:
    //   - B0G4HTTYHH (44 EU): UK "Claret"
    //   - B0G4HPH3GQ (45 EU): UK "Bordeaux Red"
    // Every red child must unify to a single colour, while White and Black
    // (missing on UK) must remain untouched rather than inheriting red.
    api.setMockForTests([](const QString& path, const QMap<QString,QString>& qp) -> QByteArray {
        const QString mkt = qp.value(QStringLiteral("marketplaceIds"));
        const bool isUk = (mkt == QLatin1String("A1F83G8C2ARO7P"));
        const QByteArray notFound = QByteArrayLiteral(
            R"({"errors":[{"code":"NOT_FOUND","message":"Item not found on UK."}]})");

        if (path.endsWith("/B0G4JR84WW")) {
            return makeParentJson("B0G4JR84WW", {
                "B0G4HTXDQ5", "B0G4HRB17J",
                "B0G4HSP17G", "B0G4HTTYHH", "B0G4HPH3GQ"
            });
        }
        if (path.endsWith("/B0G4HTXDQ5")) {
            return isUk ? notFound
                        : makeChildJson("B0G4HTXDQ5", "B0G4JR84WW", "Beige Elfenbein Weiß", "35 EU", false);
        }
        if (path.endsWith("/B0G4HRB17J")) {
            return isUk ? notFound
                        : makeChildJson("B0G4HRB17J", "B0G4JR84WW", "Schwarz", "35 EU", false);
        }
        if (path.endsWith("/B0G4HSP17G")) {
            return isUk ? notFound
                        : makeChildJson("B0G4HSP17G", "B0G4JR84WW", "Bordeauxrot", "35 EU", false);
        }
        if (path.endsWith("/B0G4HTTYHH")) {
            return isUk ? makeChildJson("B0G4HTTYHH", "B0G4JR84WW", "Claret", "10 UK", false)
                        : makeChildJson("B0G4HTTYHH", "B0G4JR84WW", "Bordeauxrot", "44 EU", false);
        }
        if (path.endsWith("/B0G4HPH3GQ")) {
            return isUk ? makeChildJson("B0G4HPH3GQ", "B0G4JR84WW", "Bordeaux Red", "11 UK", false)
                        : makeChildJson("B0G4HPH3GQ", "B0G4JR84WW", "Bordeauxrot", "45 EU", false);
        }
        return {};
    });

    QTemporaryDir local;
    QVERIFY(local.isValid());
    TreeSizingAsins model(QDir(local.path()));
    model.setApiClient(&api);

    QList<QPair<QString, QStringList>> capturedVariants;
    QMap<QString, QStringList> capturedColorAsins;
    QObject::connect(&model, &TreeSizingAsins::variantImagesFetched,
                     &model, [&](const QList<QPair<QString, QStringList>>& v) { capturedVariants = v; });
    QObject::connect(&model, &TreeSizingAsins::colorAsinsReady,
                     &model, [&](const QMap<QString, QStringList>& m) { capturedColorAsins = m; });

    QSignalSpy resetSpy(&model, &QAbstractItemModel::modelReset);
    model.load("B0G4JR84WW");
    QVERIFY2(waitForModelReset(resetSpy), "TreeSizingAsins did not emit modelReset");

    const QModelIndex parentIdx = model.index(0, 0, QModelIndex{});
    QVERIFY(parentIdx.isValid());
    QCOMPARE(model.rowCount(parentIdx), 5);

    // Non-red colours must stay intact (not overwritten by singleUkColor fallback)
    QCOMPARE(model.data(model.index(0, TreeSizingAsins::Color, parentIdx), Qt::DisplayRole).toString(),
             QStringLiteral("Beige Elfenbein Weiß"));
    QCOMPARE(model.data(model.index(1, TreeSizingAsins::Color, parentIdx), Qt::DisplayRole).toString(),
             QStringLiteral("Schwarz"));

    // All three red sizes (including the "Claret" outlier) must unify to "Bordeaux Red"
    QCOMPARE(model.data(model.index(2, TreeSizingAsins::Color, parentIdx), Qt::DisplayRole).toString(),
             QStringLiteral("Bordeaux Red"));
    QCOMPARE(model.data(model.index(3, TreeSizingAsins::Color, parentIdx), Qt::DisplayRole).toString(),
             QStringLiteral("Bordeaux Red"));
    QCOMPARE(model.data(model.index(4, TreeSizingAsins::Color, parentIdx), Qt::DisplayRole).toString(),
             QStringLiteral("Bordeaux Red"));

    // Exactly 3 distinct colour variants — never 4
    QCOMPARE(capturedVariants.size(), 3);
    QCOMPARE(capturedColorAsins.size(), 3);
    QCOMPARE(capturedColorAsins.value(QStringLiteral("bordeaux red")),
             (QStringList{QStringLiteral("B0G4HSP17G"),
                          QStringLiteral("B0G4HTTYHH"),
                          QStringLiteral("B0G4HPH3GQ")}));
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined");
#endif
}

void Test_Tree_Sizing_Asins::test_uk_color_majority_vote_overrides_outlier_even_when_first()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    AmazonCatalogApi api("clientId", "clientSecret", "refreshToken",
                         "refreshToken", "refreshToken");

    // The outlier ("Claret") is listed FIRST in childAsins, while two siblings
    // resolve on UK to "Bordeaux Red" / "BORDEAUX RED". Majority vote must pick
    // "Bordeaux Red" (preserving mixed case) for all three children.
    api.setMockForTests([](const QString& path, const QMap<QString,QString>& qp) -> QByteArray {
        const bool isUk = (qp.value(QStringLiteral("marketplaceIds")) == QLatin1String("A1F83G8C2ARO7P"));
        if (path.endsWith("/B0PARENTMAJ")) {
            return makeParentJson("B0PARENTMAJ", {"B0MAJ00001", "B0MAJ00002", "B0MAJ00003"});
        }
        if (path.endsWith("/B0MAJ00001")) {
            return isUk ? makeChildJson("B0MAJ00001", "B0PARENTMAJ", "Claret", "10 UK", false)
                        : makeChildJson("B0MAJ00001", "B0PARENTMAJ", "Bordeauxrot", "44 EU", false);
        }
        if (path.endsWith("/B0MAJ00002")) {
            return isUk ? makeChildJson("B0MAJ00002", "B0PARENTMAJ", "BORDEAUX RED", "9 UK", false)
                        : makeChildJson("B0MAJ00002", "B0PARENTMAJ", "Bordeauxrot", "43 EU", false);
        }
        if (path.endsWith("/B0MAJ00003")) {
            return isUk ? makeChildJson("B0MAJ00003", "B0PARENTMAJ", "Bordeaux Red", "11 UK", false)
                        : makeChildJson("B0MAJ00003", "B0PARENTMAJ", "Bordeauxrot", "45 EU", false);
        }
        return {};
    });

    QTemporaryDir local;
    QVERIFY(local.isValid());
    TreeSizingAsins model(QDir(local.path()));
    model.setApiClient(&api);

    QList<QPair<QString, QStringList>> capturedVariants;
    QObject::connect(&model, &TreeSizingAsins::variantImagesFetched,
                     &model, [&](const QList<QPair<QString, QStringList>>& v) { capturedVariants = v; });

    QSignalSpy resetSpy(&model, &QAbstractItemModel::modelReset);
    model.load("B0PARENTMAJ");
    QVERIFY2(waitForModelReset(resetSpy), "TreeSizingAsins did not emit modelReset");

    const QModelIndex parentIdx = model.index(0, 0, QModelIndex{});
    QVERIFY(parentIdx.isValid());
    QCOMPARE(model.rowCount(parentIdx), 3);
    for (int i = 0; i < 3; ++i) {
        QCOMPARE(model.data(model.index(i, TreeSizingAsins::Color, parentIdx), Qt::DisplayRole).toString(),
                 QStringLiteral("Bordeaux Red"));
    }
    QCOMPARE(capturedVariants.size(), 1);
    QCOMPARE(capturedVariants.first().first, QStringLiteral("Bordeaux Red"));
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined");
#endif
}

void Test_Tree_Sizing_Asins::test_fetch_child_health_not_found_error_body()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    AmazonCatalogApi api("clientId", "clientSecret", "refreshToken",
                         "refreshToken", "refreshToken");
    api.setMockForTests([](const QString&, const QMap<QString,QString>&) -> QByteArray {
        return QByteArrayLiteral(
            R"({"errors":[{"code":"NOT_FOUND","message":"Requested item, B0HJD8JLSC, not found in marketplace(s) A1F83G8C2ARO7P."}]})");
    });

    AmazonCatalogApi::ChildHealthInfo info;
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);

    auto task = [&]() -> QCoro::Task<void> {
        co_await api.fetchChildHealth(QStringLiteral("B0HJD8JLSC"),
                                      QStringLiteral("A1F83G8C2ARO7P"), &info);
        loop.quit();
    }();
    Q_UNUSED(task);
    timeout.start(5000);
    loop.exec();

    QVERIFY(!info.exists);
    QVERIFY(info.parentAsin.isEmpty());
    QCOMPARE(info.imageCount, 0);
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined");
#endif
}

// ---------------------------------------------------------------------------
// Real API tests (opt-in)
// ---------------------------------------------------------------------------

void Test_Tree_Sizing_Asins::test_aplus_active_faq_paths_excludes_old_versions()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    QDir aplusDir(tmp.path());
    aplusDir.mkpath(QStringLiteral("faq"));

    auto writeText = [&](const QString &rel, const QString &txt) {
        QFile f(aplusDir.filePath(rel));
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
        f.write(txt.toUtf8());
    };

    writeText(QStringLiteral("faq/v_20261104_094242.txt"), QStringLiteral("Q: Old?\nA: Yes."));
    writeText(QStringLiteral("faq/v_20261104_173642.txt"), QStringLiteral("Q: New?\nA: Yes."));
    writeText(QStringLiteral("faq/v_orphan.txt"), QStringLiteral("Orphan"));

    APlusContent content;
    content.setDir(aplusDir);

    APlusVersion vOld{QDateTime::currentDateTime().addSecs(-3600),
                      QStringLiteral("faq/v_20261104_094242.txt"),
                      QStringLiteral("faq/v_20261104_094242.txt")};
    APlusVersion vNew{QDateTime::currentDateTime(),
                      QStringLiteral("faq/v_20261104_173642.txt"),
                      QStringLiteral("faq/v_20261104_173642.txt")};
    content.pushVersion(QStringLiteral("faq_en"), APlusElementType::Faq, QStringLiteral("FAQ (English)"), vOld);
    content.pushVersion(QStringLiteral("faq_en"), APlusElementType::Faq, QStringLiteral("FAQ (English)"), vNew);

    const QStringList activeFaqs = content.activeFaqFilePaths();
    QCOMPARE(activeFaqs.size(), 1);
    QCOMPARE(activeFaqs.first(), aplusDir.absoluteFilePath(QStringLiteral("faq/v_20261104_173642.txt")));

    const int pruned = content.pruneOrphanFiles();
    QCOMPARE(pruned, 1);
    QVERIFY(!QFileInfo::exists(aplusDir.filePath(QStringLiteral("faq/v_orphan.txt"))));
    QVERIFY(QFileInfo::exists(aplusDir.filePath(QStringLiteral("faq/v_20261104_173642.txt"))));
}

void Test_Tree_Sizing_Asins::test_aplus_parse_assessment_and_delete_failed_items()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    QDir aplusDir(tmp.path());
    aplusDir.mkpath(QStringLiteral("image_aspirational"));
    aplusDir.mkpath(QStringLiteral("image_detail_black"));
    aplusDir.mkpath(QStringLiteral("faq"));

    auto touch = [&](const QString &rel) {
        QFile f(aplusDir.filePath(rel));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("data");
    };

    // Old and new versions for image_aspirational
    touch(QStringLiteral("image_aspirational/v_old_desktop.png"));
    touch(QStringLiteral("image_aspirational/v_old_mobile.png"));
    touch(QStringLiteral("image_aspirational/v_new_desktop.png"));
    touch(QStringLiteral("image_aspirational/v_new_mobile.png"));
    // Single-side failure test on image_detail_black
    touch(QStringLiteral("image_detail_black/v_old_desktop.png"));
    touch(QStringLiteral("image_detail_black/v_old_mobile.png"));
    touch(QStringLiteral("image_detail_black/v_new_desktop.png"));
    touch(QStringLiteral("image_detail_black/v_new_mobile.png"));

    APlusContent content;
    content.setDir(aplusDir);
    content.pushVersion(QStringLiteral("image_aspirational"), APlusElementType::Image, QStringLiteral("Aspirational"),
                        {QDateTime::currentDateTime().addSecs(-100),
                         QStringLiteral("image_aspirational/v_old_desktop.png"),
                         QStringLiteral("image_aspirational/v_old_mobile.png")});
    content.pushVersion(QStringLiteral("image_aspirational"), APlusElementType::Image, QStringLiteral("Aspirational"),
                        {QDateTime::currentDateTime(),
                         QStringLiteral("image_aspirational/v_new_desktop.png"),
                         QStringLiteral("image_aspirational/v_new_mobile.png")});

    content.pushVersion(QStringLiteral("image_detail_black"), APlusElementType::Image, QStringLiteral("Detail"),
                        {QDateTime::currentDateTime().addSecs(-100),
                         QStringLiteral("image_detail_black/v_old_desktop.png"),
                         QStringLiteral("image_detail_black/v_old_mobile.png")});
    content.pushVersion(QStringLiteral("image_detail_black"), APlusElementType::Image, QStringLiteral("Detail"),
                        {QDateTime::currentDateTime(),
                         QStringLiteral("image_detail_black/v_new_desktop.png"),
                         QStringLiteral("image_detail_black/v_new_mobile.png")});

    const QString cliOut = QStringLiteral(
        "The aspirational images show Crystal Queen branding on the footbed instead of Pradize.\n"
        "FAILED_ITEM: image_aspirational | both | Remove Crystal Queen logo from footbed.\n"
        "FAILED_ITEM: image_detail_black | desktop | Remove text artifact on desktop image.\n"
        "FAIL\n");

    const APlusAssessmentParseResult parsed = content.parseAssessmentOutput(
        cliOut, {QStringLiteral("image_aspirational"), QStringLiteral("image_detail_black")});
    QCOMPARE(parsed.verdict, QStringLiteral("FAIL"));
    QCOMPARE(parsed.failures.size(), 2);
    QCOMPARE(parsed.failures.at(0).elementId, QStringLiteral("image_aspirational"));
    QCOMPARE(parsed.failures.at(0).side, QStringLiteral("both"));
    QVERIFY(parsed.failures.at(0).reason.contains(QStringLiteral("Crystal Queen")));
    QCOMPARE(parsed.failures.at(1).elementId, QStringLiteral("image_detail_black"));
    QCOMPARE(parsed.failures.at(1).side, QStringLiteral("desktop"));

    // Deleting failed items must remove all versions + files for image_aspirational ("both"),
    // and for image_detail_black ("desktop") must remove old versions and clear only desktop on current.
    content.deleteFailedAssessmentItems(parsed.failures);

    const APlusElement *asp = content.findElement(QStringLiteral("image_aspirational"));
    QVERIFY(asp != nullptr);
    QVERIFY(asp->versions.isEmpty());
    QVERIFY(!QFileInfo::exists(aplusDir.filePath(QStringLiteral("image_aspirational/v_new_desktop.png"))));
    QVERIFY(!QFileInfo::exists(aplusDir.filePath(QStringLiteral("image_aspirational/v_new_mobile.png"))));
    QVERIFY(!QFileInfo::exists(aplusDir.filePath(QStringLiteral("image_aspirational/v_old_desktop.png"))));
    QVERIFY(!QFileInfo::exists(aplusDir.filePath(QStringLiteral("image_aspirational/v_old_mobile.png"))));

    const APlusElement *det = content.findElement(QStringLiteral("image_detail_black"));
    QVERIFY(det != nullptr);
    QCOMPARE(det->versions.size(), 1);
    QVERIFY(det->current()->desktopFile.isEmpty());
    QCOMPARE(det->current()->mobileFile, QStringLiteral("image_detail_black/v_new_mobile.png"));
    QVERIFY(!QFileInfo::exists(aplusDir.filePath(QStringLiteral("image_detail_black/v_new_desktop.png"))));
    QVERIFY(QFileInfo::exists(aplusDir.filePath(QStringLiteral("image_detail_black/v_new_mobile.png"))));
    QVERIFY(!QFileInfo::exists(aplusDir.filePath(QStringLiteral("image_detail_black/v_old_desktop.png"))));
}

void Test_Tree_Sizing_Asins::test_middle_east_marketplaces_probed_independently()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    QTemporaryDir local;
    QVERIFY(local.isValid());
    QDir workDir(local.path());

    AmazonCatalogApi api("clientId", "clientSecret", "euRefresh", "naRefresh", "jpRefresh");
    api.setMiddleEastCredentials("aeRefresh", "aeSeller", "saRefresh", "saSeller");
    QSet<QString> probedMps;
    api.setMockForTests([&probedMps](const QString &path, const QMap<QString, QString> &qp) -> QByteArray {
        const QString mp = qp.value(QStringLiteral("marketplaceIds"));
        probedMps.insert(mp);
        if (path.endsWith("/B0MENA1234")) {
            // Present on FR and AE, absent on SA (and other non-probed)
            if (mp == QLatin1String("A13V1IB3VIYZZH"))
                return makeChildJson("B0MENA1234", "B0MENAPAR1", "Black", "37", false);
            if (mp == QLatin1String("A2VIGQ35RCS4UG"))
                return QByteArray(R"({"asin":"B0MENA1234","summaries":[{"marketplaceId":"A2VIGQ35RCS4UG"}]})");
            return QByteArray(R"({"errors":[{"code":"NOT_FOUND","message":"not found"}]})");
        }
        if (path.endsWith("/B0MENAPAR1"))
            return makeParentJson("B0MENAPAR1", {"B0MENA1234"});
        return {};
    });

    TreeSizingAsins model(workDir);
    model.setApiClient(&api);
    QSignalSpy spy(&model, &TreeSizingAsins::marketplacesChecked);
    model.load(QStringLiteral("B0MENA1234"), QStringLiteral("A13V1IB3VIYZZH"));
    QVERIFY(spy.count() > 0 || spy.wait(5000));

    QVERIFY(probedMps.contains(QStringLiteral("A2VIGQ35RCS4UG")));
    QVERIFY(probedMps.contains(QStringLiteral("A17E79C6D8DWNP")));

    const QStringList codes = spy.first().first().toStringList();
    QVERIFY(codes.contains(QStringLiteral("ae")));
    QVERIFY(codes.contains(QStringLiteral("sa (missing)")));
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined for this build");
#endif
}

void Test_Tree_Sizing_Asins::test_parse_listings_search_images_skips_refurbished_and_prefers_richest()
{
    const QByteArray payload = QByteArrayLiteral(R"({
        "numberOfResults": 3,
        "items": [
            {
                "sku": "amzn.gr.CJNS3035718-BLUE-36-GD",
                "summaries": [{"asin": "B0HJD1HN99"}],
                "attributes": {
                    "main_product_image_locator": [{"media_location": "https://m.media-amazon.com/images/I/WRONG_REFURB.jpg"}]
                }
            },
            {
                "sku": "CJNS3035718-BLUE-36-FBM",
                "summaries": [{"asin": "B0HJD1HN99"}],
                "attributes": {}
            },
            {
                "sku": "CJNS3035718-BLUE-36",
                "summaries": [{"asin": "B0HJD1HN99"}],
                "attributes": {
                    "other_product_image_locator_2": [{"media_location": "https://m.media-amazon.com/images/I/61wWmEnn7EL.jpg"}],
                    "main_product_image_locator": [{"media_location": "https://m.media-amazon.com/images/I/61FMrzbPc2L.jpg"}],
                    "other_product_image_locator_1": [{"media_location": "https://m.media-amazon.com/images/I/61y0cZ32g1L.jpg"}]
                }
            }
        ]
    })");

    const QHash<QString, QStringList> parsed = AmazonCatalogApi::parseListingsSearchImages(payload);
    QCOMPARE(parsed.size(), 1);
    QCOMPARE(parsed.value(QStringLiteral("B0HJD1HN99")),
             (QStringList{
                 QStringLiteral("https://m.media-amazon.com/images/I/61FMrzbPc2L.jpg"),
                 QStringLiteral("https://m.media-amazon.com/images/I/61y0cZ32g1L.jpg"),
                 QStringLiteral("https://m.media-amazon.com/images/I/61wWmEnn7EL.jpg"),
             }));
}

void Test_Tree_Sizing_Asins::test_inactive_variation_uses_listings_api_images_over_collapsed_catalog()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    AmazonCatalogApi api("clientId", "clientSecret", "euRefresh",
                         "naRefresh", "jpRefresh",
                         "SELLER_EU_TEST");

    const QStringList blackUrls = {
        QStringLiteral("https://m.media-amazon.com/images/I/61msoH4hTwL.jpg"),
        QStringLiteral("https://m.media-amazon.com/images/I/61sHe7vR7tL.jpg"),
    };
    const QStringList blueUrls = {
        QStringLiteral("https://m.media-amazon.com/images/I/61FMrzbPc2L.jpg"),
        QStringLiteral("https://m.media-amazon.com/images/I/61y0cZ32g1L.jpg"),
    };

    // Simulate worst case: BOTH DE and UK Catalog API collapse the inactive Blue
    // child (B0HJD1HN99) to the active Black sibling's images. Only Listings Items API
    // retains the true per-variation locators.
    api.setMockForTests([&](const QString& path, const QMap<QString,QString>& qp) -> QByteArray {
        const bool isUk = (qp.value(QStringLiteral("marketplaceIds")) == QLatin1String("A1F83G8C2ARO7P"));
        if (path == QLatin1String("/listings/2021-08-01/items/SELLER_EU_TEST")) {
            return QByteArrayLiteral(R"({
                "numberOfResults": 2,
                "items": [
                    {
                        "sku": "CJNS3035718-BLUE-36",
                        "summaries": [{"asin": "B0HJD1HN99"}],
                        "attributes": {
                            "main_product_image_locator": [{"media_location": "https://m.media-amazon.com/images/I/61FMrzbPc2L.jpg"}],
                            "other_product_image_locator_1": [{"media_location": "https://m.media-amazon.com/images/I/61y0cZ32g1L.jpg"}]
                        }
                    },
                    {
                        "sku": "CJNS3035718-BLACK-36",
                        "summaries": [{"asin": "B0HJDB4GWM"}],
                        "attributes": {
                            "main_product_image_locator": [{"media_location": "https://m.media-amazon.com/images/I/61msoH4hTwL.jpg"}],
                            "other_product_image_locator_1": [{"media_location": "https://m.media-amazon.com/images/I/61sHe7vR7tL.jpg"}]
                        }
                    }
                ]
            })");
        }
        if (path.endsWith("/B0HKCMSS93"))
            return makeParentJson("B0HKCMSS93", {"B0HJD1HN99", "B0HJDB4GWM"});
        if (path.endsWith("/B0HJD1HN99"))
            return makeChildJson("B0HJD1HN99", "B0HKCMSS93",
                                 isUk ? "Dark Navy Blue" : "Dunkles Marineblau",
                                 "36 EU", false, blackUrls);
        if (path.endsWith("/B0HJDB4GWM"))
            return makeChildJson("B0HJDB4GWM", "B0HKCMSS93",
                                 isUk ? "Black" : "Schwarz",
                                 "36 EU", false, blackUrls);
        return {};
    });

    QTemporaryDir local;
    QVERIFY(local.isValid());
    TreeSizingAsins model(QDir(local.path()));
    model.setApiClient(&api);

    QList<QPair<QString, QStringList>> capturedVariants;
    QString capturedMainUrl;
    QObject::connect(&model, &TreeSizingAsins::variantImagesFetched,
                     &model, [&](const QList<QPair<QString, QStringList>>& v) { capturedVariants = v; });
    QObject::connect(&model, &TreeSizingAsins::attributesFetched,
                     &model, [&](QStringList, QStringList, QString mainUrl,
                                 QString, QString, QStringList, QString, QString) {
        capturedMainUrl = mainUrl;
    });

    QSignalSpy resetSpy(&model, &QAbstractItemModel::modelReset);
    model.load("B0HKCMSS93");
    QVERIFY2(waitForModelReset(resetSpy), "TreeSizingAsins did not emit modelReset");

    QCOMPARE(capturedVariants.size(), 2);
    QCOMPARE(capturedVariants.at(0).first, QStringLiteral("Dark Navy Blue"));
    QCOMPARE(capturedVariants.at(0).second, blueUrls);
    QCOMPARE(capturedVariants.at(1).first, QStringLiteral("Black"));
    QCOMPARE(capturedVariants.at(1).second, blackUrls);
    QCOMPARE(capturedMainUrl, blueUrls.first());
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined for this build");
#endif
}

void Test_Tree_Sizing_Asins::test_inactive_variation_falls_back_to_distinct_uk_catalog_images_without_listings()
{
#ifdef AMAZONCATALOGAPI_UNIT_TESTS
    // No sellerId configured (or legacy listing with 0 image locators): DE Catalog
    // collapses inactive Blue to Black, while UK Catalog returns real Blue images.
    AmazonCatalogApi api("clientId", "clientSecret", "euRefresh",
                         "naRefresh", "jpRefresh");

    const QStringList blackUrls = {
        QStringLiteral("https://m.media-amazon.com/images/I/61msoH4hTwL.jpg"),
        QStringLiteral("https://m.media-amazon.com/images/I/61sHe7vR7tL.jpg"),
    };
    const QStringList blueUrls = {
        QStringLiteral("https://m.media-amazon.com/images/I/61FMrzbPc2L.jpg"),
        QStringLiteral("https://m.media-amazon.com/images/I/61y0cZ32g1L.jpg"),
    };

    api.setMockForTests([&](const QString& path, const QMap<QString,QString>& qp) -> QByteArray {
        const bool isUk = (qp.value(QStringLiteral("marketplaceIds")) == QLatin1String("A1F83G8C2ARO7P"));
        if (path.endsWith("/B0HKCMSS93"))
            return makeParentJson("B0HKCMSS93", {"B0HJD1HN99", "B0HJDB4GWM"});
        if (path.endsWith("/B0HJD1HN99"))
            return makeChildJson("B0HJD1HN99", "B0HKCMSS93",
                                 isUk ? "Dark Navy Blue" : "Dunkles Marineblau",
                                 "36 EU", false, isUk ? blueUrls : blackUrls);
        if (path.endsWith("/B0HJDB4GWM"))
            return makeChildJson("B0HJDB4GWM", "B0HKCMSS93",
                                 isUk ? "Black" : "Schwarz",
                                 "36 EU", false, blackUrls);
        return {};
    });

    QTemporaryDir local;
    QVERIFY(local.isValid());
    TreeSizingAsins model(QDir(local.path()));
    model.setApiClient(&api);

    QList<QPair<QString, QStringList>> capturedVariants;
    QObject::connect(&model, &TreeSizingAsins::variantImagesFetched,
                     &model, [&](const QList<QPair<QString, QStringList>>& v) { capturedVariants = v; });

    QSignalSpy resetSpy(&model, &QAbstractItemModel::modelReset);
    model.load("B0HKCMSS93");
    QVERIFY2(waitForModelReset(resetSpy), "TreeSizingAsins did not emit modelReset");

    QCOMPARE(capturedVariants.size(), 2);
    QCOMPARE(capturedVariants.at(0).first, QStringLiteral("Dark Navy Blue"));
    QCOMPARE(capturedVariants.at(0).second, blueUrls);
    QCOMPARE(capturedVariants.at(1).first, QStringLiteral("Black"));
    QCOMPARE(capturedVariants.at(1).second, blackUrls);
#else
    QSKIP("AMAZONCATALOGAPI_UNIT_TESTS not defined for this build");
#endif
}

#ifdef DO_REAL_AMAZON_TESTS
static QString envOrEmpty(const char* name)
{
    return QString::fromLocal8Bit(qgetenv(name));
}

static AmazonCatalogApi::VariationFamily waitForFamily(AmazonCatalogApi& api,
                                                       const QString& asin,
                                                       const QString& mkt,
                                                       int timeoutMs = 30000)
{
    AmazonCatalogApi::VariationFamily result;
    bool done = false;
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);

    auto task = [&]() -> QCoro::Task<void> {
        co_await api.fetchVariationFamily(asin, mkt, &result);
        done = true;
        loop.quit();
    }();
    Q_UNUSED(task);

    timeout.start(timeoutMs);
    loop.exec();
    Q_UNUSED(done);
    return result;
}

void Test_Tree_Sizing_Asins::test_real_b0dftx45y9_eu()
{
    const QString refreshEu = envOrEmpty("AMAZON_LWA_REFRESH_TOKEN_EU");
    if (refreshEu.isEmpty())
        QSKIP("AMAZON_LWA_REFRESH_TOKEN_EU not set");
    const QString clientId  = envOrEmpty("AMAZON_LWA_CLIENT_ID");
    const QString clientSec = envOrEmpty("AMAZON_LWA_CLIENT_SECRET");

    AmazonCatalogApi api(clientId, clientSec, refreshEu, {}, {});
    auto fam = waitForFamily(api, "B0DFTX45Y9", "A13V1IB3VIYZZH");
    QVERIFY(fam.children.size() >= 1);

    QSet<QString> colors;
    for (const auto& c : fam.children)
        if (!c.color.isEmpty()) colors.insert(c.color);
    QVERIFY2(colors.size() >= 2, "Expected at least 2 distinct colors in EU family");
}

void Test_Tree_Sizing_Asins::test_real_b0dftx45y9_us()
{
    const QString refreshEu = envOrEmpty("AMAZON_LWA_REFRESH_TOKEN_EU");
    const QString refreshNa = envOrEmpty("AMAZON_LWA_REFRESH_TOKEN_NA");
    if (refreshEu.isEmpty() || refreshNa.isEmpty())
        QSKIP("AMAZON_LWA_REFRESH_TOKEN_EU and AMAZON_LWA_REFRESH_TOKEN_NA must both be set");
    const QString clientId  = envOrEmpty("AMAZON_LWA_CLIENT_ID");
    const QString clientSec = envOrEmpty("AMAZON_LWA_CLIENT_SECRET");

    AmazonCatalogApi apiEu(clientId, clientSec, refreshEu, {}, {});
    auto famEu = waitForFamily(apiEu, "B0DFTX45Y9", "A13V1IB3VIYZZH");

    AmazonCatalogApi apiUs(clientId, clientSec, {}, refreshNa, {});
    auto famUs = waitForFamily(apiUs, "B0DFTX45Y9", "ATVPDKIKX0DER");

    QSet<QString> sizesEu, sizesUs;
    for (const auto& c : famEu.children)
        if (!c.size.isEmpty()) sizesEu.insert(c.size);
    for (const auto& c : famUs.children)
        if (!c.size.isEmpty()) sizesUs.insert(c.size);
    QVERIFY2(sizesEu != sizesUs, "Expected EU and US sizes to differ");
}

void Test_Tree_Sizing_Asins::test_real_load_error_bad_credentials()
{
    // All credentials intentionally wrong
    AmazonCatalogApi api("bad_client_id", "bad_client_secret",
                         "bad_refresh_token", "bad_refresh_token", "bad_refresh_token");

    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    TreeSizingAsins model(QDir(tmp.path()));
    model.setApiClient(&api);

    QSignalSpy errorSpy(&model, &TreeSizingAsins::loadError);
    model.load("B0DFTX45Y9", "A13V1IB3VIYZZH");

    QVERIFY2(errorSpy.count() > 0 || errorSpy.wait(30000),
             "Expected loadError signal with bad credentials");
    QCOMPARE(model.rowCount(QModelIndex{}), 0);
}

void Test_Tree_Sizing_Asins::test_real_no_error_good_credentials()
{
    const QString refreshEu = envOrEmpty("AMAZON_LWA_REFRESH_TOKEN_EU");
    if (refreshEu.isEmpty()) QSKIP("AMAZON_LWA_REFRESH_TOKEN_EU not set");

    AmazonCatalogApi api(envOrEmpty("AMAZON_LWA_CLIENT_ID"),
                         envOrEmpty("AMAZON_LWA_CLIENT_SECRET"),
                         refreshEu, {}, {});

    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    TreeSizingAsins model(QDir(tmp.path()));
    model.setApiClient(&api);

    QSignalSpy errorSpy(&model, &TreeSizingAsins::loadError);
    QSignalSpy resetSpy(&model, &QAbstractItemModel::modelReset);
    model.load("B0DFTX45Y9", "A13V1IB3VIYZZH");

    // Wait for modelReset (success) and verify no error
    QVERIFY2(resetSpy.count() > 0 || resetSpy.wait(30000),
             "Expected modelReset with valid credentials");
    QCOMPARE(errorSpy.count(), 0);
    QVERIFY(model.rowCount(QModelIndex{}) >= 1);
}
#endif // DO_REAL_AMAZON_TESTS

QTEST_GUILESS_MAIN(Test_Tree_Sizing_Asins)
#include "tst_tree_sizing_asins.moc"
