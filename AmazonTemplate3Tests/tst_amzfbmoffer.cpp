#pragma GCC optimize("O1")

#include <QtTest>
#include <QCheckBox>
#include <QComboBox>
#include <QEventLoop>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QSettings>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QTreeView>

#include "SettingsTable.h"
#include "apis/AmazonCatalogApi.h"
#include "apis/CjDropshippingApi.h"
#include "gui/panes/CatalogFilterWidget.h"
#include "gui/panes/DialogConfirmFbmSync.h"
#include "gui/panes/PaneAmzFbmOffer.h"
#include "gui/panes/PricingProgressDialog.h"
#include "marketplaces/AbstractApiSettingsSection.h"
#include "marketplaces/AbstractInventorySourceFactory.h"
#include "marketplaces/AmazonFbaInventorySource.h"
#include "marketplaces/CjInventorySource.h"
#include "marketplaces/CjSkuMappingStore.h"
#include "marketplaces/TreeAmzFbmOfferModel.h"
#include "../../common/workingdirectory/WorkingDirectoryManager.h"

namespace {

class FakeReply : public QNetworkReply
{
public:
    FakeReply(const QNetworkRequest &req, int httpStatus, const QByteArray &body,
              QNetworkReply::NetworkError netErr = QNetworkReply::NoError,
              const QString &errStr = {}, QObject *parent = nullptr)
        : QNetworkReply(parent)
        , m_data(body)
    {
        setRequest(req);
        setUrl(req.url());
        setOperation(QNetworkAccessManager::CustomOperation);
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, httpStatus);
        open(QIODevice::ReadOnly);
        if (netErr != QNetworkReply::NoError)
            setError(netErr, errStr);
        QTimer::singleShot(0, this, [this]() {
            emit readyRead();
            emit finished();
        });
    }

    void abort() override {}
    qint64 bytesAvailable() const override { return m_data.size() - m_pos + QIODevice::bytesAvailable(); }

protected:
    qint64 readData(char *data, qint64 maxlen) override
    {
        if (m_pos >= m_data.size()) return 0;
        const qint64 n = qMin(maxlen, static_cast<qint64>(m_data.size() - m_pos));
        memcpy(data, m_data.constData() + m_pos, static_cast<size_t>(n));
        m_pos += n;
        return n;
    }

private:
    QByteArray m_data;
    qint64 m_pos = 0;
};

class FakeNam : public QNetworkAccessManager
{
public:
    using Handler = std::function<QNetworkReply *(Operation, const QNetworkRequest &, const QByteArray &)>;
    explicit FakeNam(Handler handler, QObject *parent = nullptr)
        : QNetworkAccessManager(parent), m_handler(std::move(handler)) {}

protected:
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &req, QIODevice *outgoingData) override
    {
        QByteArray body;
        if (outgoingData)
            body = outgoingData->readAll();
        return m_handler(op, req, body);
    }

private:
    Handler m_handler;
};

template <typename TaskFn>
void runCoroBlocking(TaskFn &&fn, int timeoutMs = 5000)
{
    QEventLoop loop;
    bool done = false;
    bool timedOut = false;
    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, [&]() {
        timedOut = true;
        loop.quit();
    });
    guard.start(timeoutMs);

    auto task = fn();
    QCoro::connect(std::move(task), &loop, [&]() {
        done = true;
        guard.stop();
        loop.quit();
    });
    if (!done)
        loop.exec();
    QVERIFY2(!timedOut, "Coroutine timed out");
}

Pricing::Row makeShoeRow(const QString &sku, const QString &asin, const QString &color,
                         const QString &sizeFr, const QString &productType,
                         double frPrice, double usPrice = -1.0, int fbaAvail = 0)
{
    Pricing::Row r;
    r.sku = sku;
    r.asin = asin;
    r.titleFr = QStringLiteral("Chaussure ") + color;
    r.color = color;
    r.sizeFr = sizeFr;
    r.productType = productType;
    r.brand = QStringLiteral("Pradize");
    r.available = fbaAvail;

    if (frPrice > 0.0) {
        Pricing::Listing l;
        l.exists = true;
        l.asin = asin;
        l.price = frPrice;
        l.productType = productType;
        r.listings.insert(QStringLiteral("A13V1IB3VIYZZH"), l);
    }
    if (usPrice > 0.0) {
        Pricing::Listing l;
        l.exists = true;
        l.asin = asin;
        l.price = usPrice;
        l.productType = productType;
        r.listings.insert(QStringLiteral("ATVPDKIKX0DER"), l);
    }
    return r;
}

} // namespace

class AmzFbmOfferTests : public QObject
{
    Q_OBJECT
private slots:
    void inventoryFactoryExplicitFbaLookup();
    void apiSettingsSectionRegistrationAndSensitiveKey();
    void cjSkuMappingStorePersistenceAndSpuExtraction();
    void cjDropshippingApiOfflineWorkflow();
    void spApiOfferOnlyPutAndFbmQuantityPatch();
    void treeModelFullFamilySalesAndContiguousCjSorting();
    void treeModelCheckStateDefaultAndActionsScopedToChecked();
    void fbmPriceDeltaLocalCurrencyConversion();
    void paneAmzFbmOfferPresetsAndSelection();
    void hideUnselectedAndRecentFirstSorting();
    void cjStockAggregationNoDoubleCounting();
    void fullCatalogFbmSyncPlanAndConfirmDialog();
    void onDemandListingRefreshIncludesEuAndJpAndFbmCheck();
};

void AmzFbmOfferTests::inventoryFactoryExplicitFbaLookup()
{
    const auto &factories = AbstractInventorySourceFactory::ALL_SOURCE_FACTORIES();
    QVERIFY(factories.size() >= 2);
    bool hasFbaFactory = false;
    bool hasCjFactory  = false;
    for (const auto *f : factories) {
        if (f->platformId() == AmazonFbaInventorySourceFactory::PLATFORM_ID) hasFbaFactory = true;
        if (f->platformId() == CjInventorySourceFactory::PLATFORM_ID)        hasCjFactory  = true;
    }
    QVERIFY(hasFbaFactory);
    QVERIFY(hasCjFactory);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // Put CJ first in the list to verify explicit lookup does NOT depend on ordering.
    auto *cj  = new CjInventorySource(QStringLiteral("dummy-cj-key"), QStringLiteral("WH-1"), QDir(dir.path()));
    auto *fba = new AmazonFbaInventorySource(QStringLiteral("cid"), QStringLiteral("csec"),
                                             QStringLiteral("rt"), QStringLiteral("SELLER1"));
    QList<AbstractInventorySource *> reversed{cj, fba};

    AbstractInventorySource *foundFba =
        AbstractInventorySourceFactory::findById(reversed, AmazonFbaInventorySource::ID);
    QVERIFY(foundFba != nullptr);
    QCOMPARE(foundFba->id(), AmazonFbaInventorySource::ID);

    AbstractInventorySource *foundCj =
        AbstractInventorySourceFactory::findById(reversed, CjInventorySource::ID);
    QVERIFY(foundCj != nullptr);
    QCOMPARE(foundCj->id(), CjInventorySource::ID);

    QVERIFY(AbstractInventorySourceFactory::findById(reversed, QStringLiteral("nonexistent_id")) == nullptr);

    qDeleteAll(reversed);
}

void AmzFbmOfferTests::apiSettingsSectionRegistrationAndSensitiveKey()
{
    const auto &sections = AbstractApiSettingsSection::ALL_SECTIONS();
    const auto *cjSection = AbstractApiSettingsSection::findSection(CjSettingsSection::SECTION_ID);
    QVERIFY(!sections.isEmpty());
    QVERIFY(cjSection != nullptr);
    QCOMPARE(cjSection->displayTitle(), QStringLiteral("CJ Dropshipping"));

    QVERIFY(SettingsTable::isSensitiveKey(CjSettingsSection::KEY_API_KEY));
    QVERIFY(!SettingsTable::isSensitiveKey(CjSettingsSection::KEY_STORAGE_ID));
    QVERIFY(!SettingsTable::isSensitiveKey(CjSettingsSection::KEY_STORAGE_NAME));
}

void AmzFbmOfferTests::cjSkuMappingStorePersistenceAndSpuExtraction()
{
    QCOMPARE(CjSkuMappingStore::extractCjSpu(QStringLiteral("P-CJNS2564799-MJHEELS")),
             QStringLiteral("CJNS2564799"));
    QCOMPARE(CjSkuMappingStore::extractCjSpu(QStringLiteral("CJNS2269160-BLACK-45.5")),
             QStringLiteral("CJNS2269160"));
    QCOMPARE(CjSkuMappingStore::extractCjSpu(QStringLiteral("CJNS226916001AB")),
             QStringLiteral("CJNS2269160"));
    QCOMPARE(CjSkuMappingStore::extractCjSpu(QStringLiteral("CJYD238692705EV")),
             QStringLiteral("CJYD2386927"));
    QCOMPARE(CjSkuMappingStore::extractCjSpu(QStringLiteral("CJBHNSNS03843-BLACK-VELVET-46")),
             QStringLiteral("CJBHNSNS03843"));
    QCOMPARE(CjSkuMappingStore::extractCjSpu(QStringLiteral("CUSTOM-SKU-001")), QString());

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    {
        CjSkuMappingStore store{QDir(dir.path())};
        CjSkuMapping m;
        m.amazonSku    = QStringLiteral("CJNS2269160-BLACK-45");
        m.cjSpu        = QStringLiteral("CJNS2269160");
        m.cjVid        = QStringLiteral("vid-abc-123");
        m.cjVariantSku = QStringLiteral("CJNS226916001AB");
        m.variantLabel = QStringLiteral("Black EU45");
        store.setMapping(m);
        QVERIFY(store.save());
        QVERIFY(QFile::exists(store.filePath()));
    }
    {
        CjSkuMappingStore reloaded{QDir(dir.path())};
        QVERIFY(reloaded.load());
        QVERIFY(reloaded.contains(QStringLiteral("cjns2269160-black-45")));
        const auto m = reloaded.mappingFor(QStringLiteral("CJNS2269160-BLACK-45"));
        QCOMPARE(m.cjVid, QStringLiteral("vid-abc-123"));
        QCOMPARE(m.cjVariantSku, QStringLiteral("CJNS226916001AB"));
        QCOMPARE(reloaded.amazonSkusForCj(QStringLiteral("vid-abc-123"), QString()),
                 QStringList{QStringLiteral("CJNS2269160-BLACK-45")});
        QCOMPARE(reloaded.amazonSkusForCj(QString(), QStringLiteral("cjns226916001ab")),
                 QStringList{QStringLiteral("CJNS2269160-BLACK-45")});
    }
}

void AmzFbmOfferTests::cjDropshippingApiOfflineWorkflow()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    int authCalls = 0;
    QStringList calledPaths;
    bool paymentCalled = false;

    FakeNam nam([&](QNetworkAccessManager::Operation, const QNetworkRequest &req, const QByteArray &body) -> QNetworkReply * {
        const QString path = req.url().path();
        calledPaths << path;
        if (path.contains(QStringLiteral("payment"), Qt::CaseInsensitive))
            paymentCalled = true;

        if (path.endsWith(QStringLiteral("/authentication/getAccessToken"))) {
            ++authCalls;
            const QJsonObject resp{
                {QStringLiteral("code"), 200},
                {QStringLiteral("result"), true},
                {QStringLiteral("data"), QJsonObject{
                    {QStringLiteral("accessToken"), QStringLiteral("tok-12345")},
                    {QStringLiteral("accessTokenExpiryDate"),
                     QDateTime::currentDateTimeUtc().addDays(10).toString(Qt::ISODate)},
                    {QStringLiteral("refreshToken"), QStringLiteral("ref-999")},
                    {QStringLiteral("refreshTokenExpiryDate"),
                     QDateTime::currentDateTimeUtc().addDays(150).toString(Qt::ISODate)},
                }},
            };
            return new FakeReply(req, 200, QJsonDocument(resp).toJson(QJsonDocument::Compact));
        }

        // Verify CJ-Access-Token header is sent on authenticated endpoints.
        if (req.rawHeader("CJ-Access-Token") != QByteArrayLiteral("tok-12345")) {
            return new FakeReply(req, 401, R"({"code":401,"result":false,"message":"missing token"})");
        }

        if (path.endsWith(QStringLiteral("/warehouse/list"))) {
            const QJsonObject resp{
                {QStringLiteral("code"), 200},
                {QStringLiteral("result"), true},
                {QStringLiteral("data"), QJsonArray{
                    QJsonObject{{QStringLiteral("storageId"), QStringLiteral("WH-CN-1")},
                                {QStringLiteral("name"), QStringLiteral("Yiwu Warehouse")},
                                {QStringLiteral("countryCode"), QStringLiteral("CN")}},
                }},
            };
            return new FakeReply(req, 200, QJsonDocument(resp).toJson(QJsonDocument::Compact));
        }

        if (path == QStringLiteral("/api2.0/v1/product/query")) {
            const QJsonObject resp{
                {QStringLiteral("code"), 200},
                {QStringLiteral("result"), true},
                {QStringLiteral("data"), QJsonObject{
                    {QStringLiteral("pid"), QStringLiteral("pid-001")},
                    {QStringLiteral("variants"), QJsonArray{
                        QJsonObject{{QStringLiteral("vid"), QStringLiteral("vid-45")},
                                    {QStringLiteral("variantSku"), QStringLiteral("CJNS226916001AB")},
                                    {QStringLiteral("variantNameEn"), QStringLiteral("Black 45")},
                                    {QStringLiteral("variantKey"), QStringLiteral("Black-45")},
                                    {QStringLiteral("variantSellPrice"), 12.5}},
                    }},
                }},
            };
            return new FakeReply(req, 200, QJsonDocument(resp).toJson(QJsonDocument::Compact));
        }

        if (path.endsWith(QStringLiteral("/shopping/privateInventory/order/list"))) {
            const QJsonObject resp{
                {QStringLiteral("code"), 200},
                {QStringLiteral("result"), true},
                {QStringLiteral("data"), QJsonObject{
                    {QStringLiteral("content"), QJsonArray{
                        QJsonObject{
                            {QStringLiteral("orderCode"), QStringLiteral("SY-ORD-888")},
                            {QStringLiteral("createDate"), QStringLiteral("2026-12-08 14:22")},
                            {QStringLiteral("statusDesc"), QStringLiteral("Awaiting Payment")},
                            {QStringLiteral("storageId"), QStringLiteral("WH-CN-1")},
                            {QStringLiteral("storageNo2Name"), QStringLiteral("Yiwu Warehouse")},
                            {QStringLiteral("orderQuantity"), 2},
                            {QStringLiteral("orderAmount"), 25.00},
                            {QStringLiteral("amount"), 28.50},
                            {QStringLiteral("supplierList"), QJsonArray{
                                QJsonObject{{QStringLiteral("productList"), QJsonArray{
                                    QJsonObject{
                                        {QStringLiteral("productId"), QStringLiteral("pid-001")},
                                        {QStringLiteral("productVariantListList"), QJsonArray{
                                            QJsonObject{
                                                {QStringLiteral("stanProductId"), QStringLiteral("vid-45")},
                                                {QStringLiteral("sku"), QStringLiteral("CJNS226916001AB")},
                                                {QStringLiteral("cjProductName"), QStringLiteral("Black Heels")},
                                                {QStringLiteral("variantKey"), QStringLiteral("Black-45")},
                                                {QStringLiteral("quantity"), 2},
                                                {QStringLiteral("weight"), 610},
                                                {QStringLiteral("price"), 12.50},
                                            },
                                        }},
                                    },
                                }}},
                            }},
                        },
                    }},
                }},
            };
            return new FakeReply(req, 200, QJsonDocument(resp).toJson(QJsonDocument::Compact));
        }

        if (path.endsWith(QStringLiteral("/shopping/privateInventory/outbound/product/query"))) {
            const QJsonObject sent = QJsonDocument::fromJson(body).object();
            if (sent.value(QStringLiteral("skuOrSpu")).toString().isEmpty()
                && sent.value(QStringLiteral("privateOrderId")).toString().isEmpty()) {
                return new FakeReply(req, 200, R"({"code":12040,"result":false,"message":"Request failed. Please check your parameters or contact support."})");
            }
            const QJsonObject resp{
                {QStringLiteral("code"), 200},
                {QStringLiteral("result"), true},
                {QStringLiteral("data"), QJsonArray{
                    QJsonObject{{QStringLiteral("uid"), QStringLiteral("SY-ORD-888-vid-45")},
                                {QStringLiteral("stanProductId"), QStringLiteral("vid-45")},
                                {QStringLiteral("sku"), QStringLiteral("CJNS226916001AB")},
                                {QStringLiteral("storageId"), QStringLiteral("WH-CN-1")},
                                {QStringLiteral("availableQuantity"), 3}},
                }},
            };
            return new FakeReply(req, 200, QJsonDocument(resp).toJson(QJsonDocument::Compact));
        }

        if (path.endsWith(QStringLiteral("/shopping/privateInventory/logistics/list"))) {
            const QJsonObject sent = QJsonDocument::fromJson(body).object();
            if (sent.value(QStringLiteral("storageId")).toString() != QStringLiteral("WH-CN-1"))
                return new FakeReply(req, 400, R"({"code":400,"result":false,"message":"bad storageId"})");
            if (sent.value(QStringLiteral("variantInfoList")).toArray().isEmpty())
                return new FakeReply(req, 400, R"({"code":400,"result":false,"message":"missing variantInfoList"})");
            const QJsonObject resp{
                {QStringLiteral("code"), 200},
                {QStringLiteral("result"), true},
                {QStringLiteral("data"), QJsonObject{
                    {QStringLiteral("storageId"), QStringLiteral("WH-CN-1")},
                    {QStringLiteral("availableLogisticList"), QJsonArray{
                        QJsonObject{{QStringLiteral("logisticName"), QStringLiteral("CJ Packet Ordinary")},
                                    {QStringLiteral("shippingCost"), 3.50}},
                    }},
                }},
            };
            return new FakeReply(req, 200, QJsonDocument(resp).toJson(QJsonDocument::Compact));
        }

        if (path.endsWith(QStringLiteral("/shopping/privateInventory/createOrder"))) {
            const QJsonObject sent = QJsonDocument::fromJson(body).object();
            const QJsonArray pl = sent.value(QStringLiteral("productList")).toArray();
            if (pl.isEmpty()
                || pl[0].toObject().value(QStringLiteral("variantId")).toString() != QStringLiteral("vid-45")
                || pl[0].toObject().value(QStringLiteral("productId")).toString() != QStringLiteral("pid-001")
                || sent.value(QStringLiteral("logisticName")).toString() != QStringLiteral("CJ Packet Ordinary")
                || sent.value(QStringLiteral("payType")).toInt() != 1) {
                return new FakeReply(req, 400, R"({"code":400,"result":false,"message":"invalid createOrder body"})");
            }
            const QJsonObject resp{
                {QStringLiteral("code"), 200},
                {QStringLiteral("result"), true},
                {QStringLiteral("data"), QJsonObject{
                    {QStringLiteral("orderCode"), QStringLiteral("SY-ORD-888")},
                    {QStringLiteral("cjPayUrl"), QStringLiteral("https://cjdropshipping.com/pay/SY-ORD-888")},
                    {QStringLiteral("price"), 28.50},
                }},
            };
            return new FakeReply(req, 200, QJsonDocument(resp).toJson(QJsonDocument::Compact));
        }

        if (path.endsWith(QStringLiteral("/shopping/order/queryOrderInfo"))) {
            const QJsonObject bodyObj = QJsonDocument::fromJson(body).object();
            if (bodyObj.value(QStringLiteral("orderCode")).toString() != QStringLiteral("SY-ORD-888")) {
                return new FakeReply(req, 400, R"({"code":400,"result":false,"message":"bad orderCode"})");
            }
            QJsonArray flatProducts;
            for (int i = 1; i <= 8; ++i) {
                flatProducts.append(QJsonObject{
                    {QStringLiteral("stanProductId"), QStringLiteral("vid-%1").arg(i)},
                    {QStringLiteral("cjProductId"), QStringLiteral("pid-001")},
                    {QStringLiteral("sku"), QStringLiteral("CJNS2269160%1AB").arg(i, 2, 10, QLatin1Char('0'))},
                    {QStringLiteral("cjProductName"), QStringLiteral("Autumn Pumps")},
                    {QStringLiteral("variantKey"), QStringLiteral("[\"Beige\",\"%1\"]").arg(40 + i)},
                    {QStringLiteral("quantity"), 1},
                    {QStringLiteral("weight"), 1000 + i * 10},
                    {QStringLiteral("price"), 15.50},
                    {QStringLiteral("originalPrice"), 15.50},
                });
            }
            const QJsonObject resp{
                {QStringLiteral("code"), 200},
                {QStringLiteral("result"), true},
                {QStringLiteral("data"), QJsonObject{
                    {QStringLiteral("orderCode"), QStringLiteral("SY-ORD-888")},
                    {QStringLiteral("createDate"), QStringLiteral("1796888874000")},
                    {QStringLiteral("createDateStr"), QStringLiteral("2026-12-10 07:47:54")},
                    {QStringLiteral("status"), QStringLiteral("10")},
                    {QStringLiteral("statusDesc"), QStringLiteral("Pending")},
                    {QStringLiteral("storageId"), QStringLiteral("WH-CN-1")},
                    {QStringLiteral("storageNo2Name"), QStringLiteral("Yiwu Warehouse")},
                    {QStringLiteral("orderQuantity"), 8},
                    {QStringLiteral("orderAmount"), 124.00},
                    {QStringLiteral("amount"), 124.00},
                    {QStringLiteral("supplierList"), QJsonArray{
                        QJsonObject{{QStringLiteral("productList"), flatProducts}},
                    }},
                }},
            };
            return new FakeReply(req, 200, QJsonDocument(resp).toJson(QJsonDocument::Compact));
        }

        return new FakeReply(req, 404, R"({"code":404,"result":false,"message":"not found"})");
    });

    CjDropshippingApi api(QStringLiteral("test-cj-key"));
    api.setCacheDir(QDir(dir.path()));
    api.setNetworkAccessManager(&nam);

    QList<CjDropshippingApi::Warehouse> warehouses;
    runCoroBlocking([&] { return api.fetchWarehouses(&warehouses); });
    QCOMPARE(api.lastError(), QString());
    QCOMPARE(warehouses.size(), 1);
    QCOMPARE(warehouses[0].storageId, QStringLiteral("WH-CN-1"));
    QCOMPARE(authCalls, 1);

    // Second call must reuse cached token without calling getAccessToken again.
    QList<CjDropshippingApi::Variant> variants;
    runCoroBlocking([&] { return api.fetchVariantsBySpu(QStringLiteral("CJNS2269160"), &variants); });
    QCOMPARE(api.lastError(), QString());
    QCOMPARE(variants.size(), 1);
    QCOMPARE(variants[0].vid, QStringLiteral("vid-45"));
    QCOMPARE(authCalls, 1);

    // Resolving a typed CJ Variant SKU directly to its internal VID works too.
    CjDropshippingApi::Variant resolvedBySku;
    runCoroBlocking([&] { return api.fetchVariantBySku(QStringLiteral("CJNS226916001AB"), &resolvedBySku); });
    QCOMPARE(api.lastError(), QString());
    QCOMPARE(resolvedBySku.vid, QStringLiteral("vid-45"));
    QCOMPARE(resolvedBySku.variantSku, QStringLiteral("CJNS226916001AB"));

    QList<CjDropshippingApi::PrivateStock> stockBySpu;
    runCoroBlocking([&] { return api.fetchPrivateInventory(QStringLiteral("WH-CN-1"), QStringLiteral("CJNS2269160"), &stockBySpu); });
    QCOMPARE(api.lastError(), QString());
    QCOMPARE(stockBySpu.size(), 1);
    QCOMPARE(stockBySpu[0].available, 3);

    // Empty filter discovers orders via order/list -> privateOrderId (never triggers 12040).
    QList<CjDropshippingApi::PrivateStock> stockAll;
    runCoroBlocking([&] { return api.fetchPrivateInventory(QStringLiteral("WH-CN-1"), QString(), &stockAll); });
    QCOMPARE(api.lastError(), QString());
    QCOMPARE(stockAll.size(), 1);
    QCOMPARE(stockAll[0].available, 3);

    CjDropshippingApi::PreOrderItem item;
    item.amazonSku  = QStringLiteral("CJNS2269160-BLACK-45");
    item.pid        = QStringLiteral("pid-001");
    item.vid        = QStringLiteral("vid-45");
    item.variantSku = QStringLiteral("CJNS226916001AB");
    item.quantity   = 2;
    CjDropshippingApi::PreOrderResult orderRes;
    runCoroBlocking([&] {
        return api.createUnpaidPrivateInventoryOrder(QStringLiteral("WH-CN-1"), {item}, &orderRes);
    });
    QVERIFY2(orderRes.success, qPrintable(orderRes.message));
    QCOMPARE(orderRes.orderId, QStringLiteral("SY-ORD-888"));
    QCOMPARE(orderRes.payUrl, QStringLiteral("https://cjdropshipping.com/pay/SY-ORD-888"));
    QCOMPARE(orderRes.logisticName, QStringLiteral("CJ Packet Ordinary"));
    QCOMPARE(orderRes.priceUsd, 28.50);
    QVERIFY2(!paymentCalled, "Payment endpoint must NEVER be called automatically!");

    const QString csv = CjDropshippingApi::exportOrderCsv({item});
    QVERIFY(csv.contains(QStringLiteral("Amazon SKU,CJ Variant SKU,CJ VID,Quantity")));
    QVERIFY(csv.contains(QStringLiteral("CJNS2269160-BLACK-45,CJNS226916001AB,vid-45,2")));

    // Private-inventory orders list + accounting inventory TSV export (using Amazon SKU & USD).
    QList<CjDropshippingApi::PrivateOrder> orders;
    runCoroBlocking([&] { return api.fetchPrivateInventoryOrders(QString(), 1, 50, &orders); });
    QCOMPARE(api.lastError(), QString());
    QCOMPARE(orders.size(), 1);
    QCOMPARE(orders[0].orderCode, QStringLiteral("SY-ORD-888"));
    QCOMPARE(orders[0].warehouseName, QStringLiteral("Yiwu Warehouse"));
    QCOMPARE(orders[0].items.size(), 1);
    QCOMPARE(orders[0].items[0].cjSku, QStringLiteral("CJNS226916001AB"));
    QCOMPARE(orders[0].items[0].unitWeightG, 610.0);
    QCOMPARE(orders[0].items[0].unitPriceUsd, 12.50);

    // Full order detail via order/queryOrderInfo returns all flat items (> 5 preview cap)
    // and prefers createDateStr over epoch ms createDate + formats JSON-array variantKey.
    CjDropshippingApi::PrivateOrder fullOrder;
    runCoroBlocking([&] { return api.fetchPrivateInventoryOrderDetail(QStringLiteral("SY-ORD-888"), &fullOrder); });
    QCOMPARE(api.lastError(), QString());
    QCOMPARE(fullOrder.orderCode, QStringLiteral("SY-ORD-888"));
    QCOMPARE(fullOrder.createDate, QStringLiteral("2026-12-10 07:47:54"));
    QCOMPARE(fullOrder.orderQuantity, 8);
    QCOMPARE(fullOrder.items.size(), 8);
    QCOMPARE(fullOrder.items[0].cjSku, QStringLiteral("CJNS226916001AB"));
    QCOMPARE(fullOrder.items[0].variantKey, QStringLiteral("Beige / 41"));
    QCOMPARE(fullOrder.items[7].cjSku, QStringLiteral("CJNS226916008AB"));
    QCOMPARE(fullOrder.items[7].unitWeightG, 1080.0);
    QCOMPARE(fullOrder.items[7].unitPriceUsd, 15.50);

    CjDropshippingApi::AccountingInventoryRow accRow;
    accRow.batchId     = orders[0].orderCode;
    accRow.title       = QStringLiteral("Pradize Bottes\tNoires (45)");
    accRow.amazonSku   = QStringLiteral("CJNS2269160-BLACK-45");
    accRow.quantity    = 2;
    accRow.unitWeightG = 610.0;
    accRow.unitPrice   = 12.50;
    accRow.currency    = QStringLiteral("USD");
    const QString tsv = CjDropshippingApi::exportAccountingInventoryTsv({accRow});
    const QStringList tsvLines = tsv.split(QLatin1Char('\n'));
    QCOMPARE(tsvLines.size(), 2);
    QCOMPARE(tsvLines[0], QStringLiteral("Batch ID\tTitle\tSKU\tQuantity\tUnit Weight\tUnit Price\tCurrency"));
    QCOMPARE(tsvLines[1], QStringLiteral("SY-ORD-888\tPradize Bottes Noires (45)\tCJNS2269160-BLACK-45\t2\t610\t12.5\tUSD"));
}

void AmzFbmOfferTests::spApiOfferOnlyPutAndFbmQuantityPatch()
{
    const QJsonObject putBody = AmazonCatalogApi::buildOfferOnlyPutBody(
        QStringLiteral("A13V1IB3VIYZZH"), QStringLiteral("B0TESTASIN1"),
        QStringLiteral("SHOE"), QStringLiteral("EUR"), 49.99, 2);

    QCOMPARE(putBody.value(QStringLiteral("productType")).toString(), QStringLiteral("SHOE"));
    QCOMPARE(putBody.value(QStringLiteral("requirements")).toString(), QStringLiteral("LISTING_OFFER_ONLY"));
    const QJsonObject attrs = putBody.value(QStringLiteral("attributes")).toObject();
    QCOMPARE(attrs.value(QStringLiteral("merchant_suggested_asin")).toArray().first().toObject()
                 .value(QStringLiteral("value")).toString(),
             QStringLiteral("B0TESTASIN1"));
    QCOMPARE(attrs.value(QStringLiteral("condition_type")).toArray().first().toObject()
                 .value(QStringLiteral("value")).toString(),
             QStringLiteral("new_new"));
    const QJsonObject fa = attrs.value(QStringLiteral("fulfillment_availability")).toArray().first().toObject();
    QCOMPARE(fa.value(QStringLiteral("fulfillment_channel_code")).toString(), QStringLiteral("DEFAULT"));
    QCOMPARE(fa.value(QStringLiteral("quantity")).toInt(), 2);
    const QJsonObject po = attrs.value(QStringLiteral("purchasable_offer")).toArray().first().toObject();
    QCOMPARE(po.value(QStringLiteral("currency")).toString(), QStringLiteral("EUR"));
    QCOMPARE(po.value(QStringLiteral("our_price")).toArray().first().toObject()
                 .value(QStringLiteral("schedule")).toArray().first().toObject()
                 .value(QStringLiteral("value_with_tax")).toDouble(),
             49.99);
    // Offer-only payload must NEVER carry catalog/variation fields.
    QVERIFY(!attrs.contains(QStringLiteral("item_name")));
    QVERIFY(!attrs.contains(QStringLiteral("bullet_point")));
    QVERIFY(!attrs.contains(QStringLiteral("main_product_image_locator")));
    QVERIFY(!attrs.contains(QStringLiteral("parentage_level")));

    const QJsonObject patchBody = AmazonCatalogApi::buildFbmQuantityPatchBody(QStringLiteral("SHOE"), 0);
    QCOMPARE(patchBody.value(QStringLiteral("productType")).toString(), QStringLiteral("SHOE"));
    const QJsonObject op = patchBody.value(QStringLiteral("patches")).toArray().first().toObject();
    QCOMPARE(op.value(QStringLiteral("op")).toString(), QStringLiteral("replace"));
    QCOMPARE(op.value(QStringLiteral("path")).toString(), QStringLiteral("/attributes/fulfillment_availability"));
    QCOMPARE(op.value(QStringLiteral("value")).toArray().first().toObject().value(QStringLiteral("quantity")).toInt(), 0);

    // Offline coroutine verification for PUT & PATCH endpoints
    QStringList verbsAndPaths;
    FakeNam nam([&](QNetworkAccessManager::Operation opType, const QNetworkRequest &req, const QByteArray &) -> QNetworkReply * {
        if (req.url().host().contains(QStringLiteral("amazon.com")) && req.url().path().contains(QStringLiteral("o2/token"))) {
            return new FakeReply(req, 200, R"({"access_token":"lwa-tok","expires_in":3600})");
        }
        const QString verb = (opType == QNetworkAccessManager::PutOperation)
                                 ? QStringLiteral("PUT")
                                 : QString::fromLatin1(req.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray());
        verbsAndPaths << (verb + QLatin1Char(' ') + req.url().path());
        return new FakeReply(req, 200, R"({"status":"ACCEPTED","submissionId":"sub-1","issues":[]})");
    });

    AmazonCatalogApi api(QStringLiteral("cid"), QStringLiteral("csec"),
                         QStringLiteral("eu-rt"), QString(), QString(),
                         QStringLiteral("SELLER_EU"));
    api.setBorrowedNetworkAccessManager(&nam, true);

    bool okPut = false;
    QString putDetails;
    runCoroBlocking([&] {
        return api.putListingOfferOnly(QStringLiteral("A13V1IB3VIYZZH"), QStringLiteral("SKU1-FBM"),
                                       QStringLiteral("B0TESTASIN1"), QStringLiteral("SHOE"),
                                       QStringLiteral("EUR"), 49.99, 1, &okPut, &putDetails);
    });
    QVERIFY2(okPut, qPrintable(putDetails));

    bool okPatch = false;
    QString patchDetails;
    runCoroBlocking([&] {
        return api.patchListingFbmQuantity(QStringLiteral("A13V1IB3VIYZZH"), QStringLiteral("SKU1-FBM"),
                                           QStringLiteral("SHOE"), 0, &okPatch, &patchDetails);
    });
    QVERIFY2(okPatch, qPrintable(patchDetails));
    QCOMPARE(verbsAndPaths.size(), 2);
    QVERIFY(verbsAndPaths[0].startsWith(QStringLiteral("PUT /listings/2021-08-01/items/SELLER_EU/SKU1-FBM")));
    QVERIFY(verbsAndPaths[1].startsWith(QStringLiteral("PATCH /listings/2021-08-01/items/SELLER_EU/SKU1-FBM")));
}

void AmzFbmOfferTests::treeModelFullFamilySalesAndContiguousCjSorting()
{
    TreeAmzFbmOfferModel model;
    const QList<Pricing::Market> markets{
        {QStringLiteral("A13V1IB3VIYZZH"), QStringLiteral("FR"), QStringLiteral("EUR"), QStringLiteral("Europe"), 1.0, true},
        {QStringLiteral("ATVPDKIKX0DER"), QStringLiteral("US"), QStringLiteral("USD"), QStringLiteral("Americas"), 1.10, true},
    };
    model.setMarkets(markets);

    // Parent A (CJNS1111111): Black has 50 sales on size 38, 0 on size 45. White has 0 sales on 38 & 45.
    // Parent B (CJNS2222222): Red has 30 sales on size 39, 0 on size 44.
    // Also include an existing -FBM SKU and a refurbished amzn.gr SKU to verify both are filtered properly.
    const QList<Pricing::Row> rows{
        makeShoeRow(QStringLiteral("CJNS1111111-BLK-38"), QStringLiteral("B0A1"), QStringLiteral("Black"), QStringLiteral("38"), QStringLiteral("SHOE"), 39.99),
        makeShoeRow(QStringLiteral("CJNS1111111-BLK-45"), QStringLiteral("B0A2"), QStringLiteral("Black"), QStringLiteral("45"), QStringLiteral("SHOE"), 39.99),
        makeShoeRow(QStringLiteral("CJNS1111111-BLK-45-FBM"), QStringLiteral("B0A2"), QStringLiteral("Black"), QStringLiteral("45"), QStringLiteral("SHOE"), 49.99),
        makeShoeRow(QStringLiteral("amzn.gr.CJNS1111111-BLK-45"), QStringLiteral("B0A2"), QStringLiteral("Black"), QStringLiteral("45"), QStringLiteral("SHOE"), 25.00),
        makeShoeRow(QStringLiteral("CJNS1111111-WHT-38"), QStringLiteral("B0A3"), QStringLiteral("White"), QStringLiteral("38"), QStringLiteral("SHOE"), 39.99),
        makeShoeRow(QStringLiteral("CJNS1111111-WHT-45"), QStringLiteral("B0A4"), QStringLiteral("White"), QStringLiteral("45"), QStringLiteral("SHOE"), 39.99),
        makeShoeRow(QStringLiteral("CJNS2222222-RED-39"), QStringLiteral("B0B1"), QStringLiteral("Red"), QStringLiteral("39"), QStringLiteral("SHOE"), 35.99),
        makeShoeRow(QStringLiteral("CJNS2222222-RED-44"), QStringLiteral("B0B2"), QStringLiteral("Red"), QStringLiteral("44"), QStringLiteral("SHOE"), 35.99),
    };

    QHash<QString, TreeAmzFbmOfferModel::RegionalSales> sales;
    sales.insert(QStringLiteral("cjns1111111-blk-38"), {25, 20, 5}); // Total = 50 on size 38!
    sales.insert(QStringLiteral("cjns2222222-red-39"), {10, 20, 0}); // Total = 30 on size 39!

    model.setCatalogData(rows, {}, sales);

    PricingFilterProxy::Filter filter;
    filter.productTypes = {QStringLiteral("SHOE")};
    filter.sizeFrom = QStringLiteral("44");
    model.setFilter(filter);

    // 3 color groups must remain, sorted contiguously by CJ parent:
    // 1. CJNS1111111 / Black (color total = 50)
    // 2. CJNS1111111 / White (color total = 0, kept right next to sibling Black!)
    // 3. CJNS2222222 / Red   (color total = 30)
    QCOMPARE(model.rowCount(), 3);
    QCOMPARE(model.groups()[0].cjParentSpu, QStringLiteral("CJNS1111111"));
    QCOMPARE(model.groups()[0].color, QStringLiteral("Black"));
    QCOMPARE(model.groups()[0].colorSales90.na, 25);
    QCOMPARE(model.groups()[0].colorSales90.eu, 20);
    QCOMPARE(model.groups()[0].colorSales90.jp, 5);
    QCOMPARE(model.groups()[0].colorSales90.total(), 50);

    // Only size 45 child visible (no -FBM and no amzn.gr.), AND existingFbmMarkets recorded on base SKU!
    QCOMPARE(model.groups()[0].children.size(), 1);
    QCOMPARE(model.groups()[0].children[0].sku, QStringLiteral("CJNS1111111-BLK-45"));
    QVERIFY(model.groups()[0].children[0].existingFbmMarkets.contains(QStringLiteral("A13V1IB3VIYZZH")));

    QCOMPARE(model.groups()[1].cjParentSpu, QStringLiteral("CJNS1111111"));
    QCOMPARE(model.groups()[1].color, QStringLiteral("White"));
    QCOMPARE(model.groups()[1].colorSales90.total(), 0);

    QCOMPARE(model.groups()[2].cjParentSpu, QStringLiteral("CJNS2222222"));
    QCOMPARE(model.groups()[2].color, QStringLiteral("Red"));
    QCOMPARE(model.groups()[2].colorSales90.total(), 30);
}

void AmzFbmOfferTests::treeModelCheckStateDefaultAndActionsScopedToChecked()
{
    TreeAmzFbmOfferModel model;
    const QList<Pricing::Market> markets{
        {QStringLiteral("A13V1IB3VIYZZH"), QStringLiteral("FR"), QStringLiteral("EUR"), QStringLiteral("Europe"), 1.0, true},
    };
    model.setMarkets(markets);
    model.setPriceDeltaEurByProductType({{QStringLiteral("SHOE"), 10.0}});

    const QList<Pricing::Row> rows{
        makeShoeRow(QStringLiteral("CJNS1111111-BLK-44"), QStringLiteral("B0A1"), QStringLiteral("Black"), QStringLiteral("44"), QStringLiteral("SHOE"), 39.99),
        makeShoeRow(QStringLiteral("CJNS1111111-BLK-45"), QStringLiteral("B0A2"), QStringLiteral("Black"), QStringLiteral("45"), QStringLiteral("SHOE"), 39.99),
        makeShoeRow(QStringLiteral("CJNS1111111-BLK-45-FBM"), QStringLiteral("B0A2"), QStringLiteral("Black"), QStringLiteral("45"), QStringLiteral("SHOE"), 49.99),
    };
    model.setCatalogData(rows);
    model.setCjStockBySkuLower({
        {QStringLiteral("cjns1111111-blk-44"), 2}, // new offer -> PUT qty=2
        {QStringLiteral("cjns1111111-blk-45"), 0}, // existing -FBM -> PATCH qty=0
    });

    // All filtered rows start checked by default.
    QCOMPARE(model.totalVariationCount(), 2);
    QCOMPARE(model.checkedVariationCount(), 2);
    const QModelIndex parentIdx = model.index(0, TreeAmzFbmOfferModel::ColImageSku);
    QCOMPARE(model.data(parentIdx, Qt::CheckStateRole).toInt(), int(Qt::Checked));

    // Unchecking one child turns parent PartiallyChecked and excludes that child from planned actions.
    const QModelIndex child0 = model.index(0, TreeAmzFbmOfferModel::ColImageSku, parentIdx);
    QVERIFY(model.setData(child0, Qt::Unchecked, Qt::CheckStateRole));
    QCOMPARE(model.data(parentIdx, Qt::CheckStateRole).toInt(), int(Qt::PartiallyChecked));
    QCOMPARE(model.checkedVariationCount(), 1);

    const auto actionsOnlyChild1 = model.plannedFbmActions(markets);
    QCOMPARE(actionsOnlyChild1.size(), 1);
    QCOMPARE(actionsOnlyChild1[0].baseSku, QStringLiteral("CJNS1111111-BLK-45"));
    QCOMPARE(actionsOnlyChild1[0].kind, TreeAmzFbmOfferModel::FbmOfferAction::UpdateQtyPatch);
    QCOMPARE(actionsOnlyChild1[0].targetQuantity, 0);

    // Check all -> both actions appear (PUT for 44, PATCH for 45).
    model.checkAll();
    QCOMPARE(model.checkedVariationCount(), 2);
    const auto allActions = model.plannedFbmActions(markets);
    QCOMPARE(allActions.size(), 2);
    QCOMPARE(allActions[0].kind, TreeAmzFbmOfferModel::FbmOfferAction::CreateOfferPut);
    QCOMPARE(allActions[0].fbmLocalPrice, 49.99);
    QCOMPARE(allActions[0].targetQuantity, 2);
    QCOMPARE(allActions[1].kind, TreeAmzFbmOfferModel::FbmOfferAction::UpdateQtyPatch);
    QCOMPARE(allActions[1].targetQuantity, 0);

    // Uncheck all -> 0 actions.
    model.uncheckAll();
    QCOMPARE(model.checkedVariationCount(), 0);
    QVERIFY(model.plannedFbmActions(markets).isEmpty());

    // Special check flags: Color with sales only, No FBA NA/EU inventory & inbound, and combinations.
    TreeAmzFbmOfferModel specialModel;
    specialModel.setMarkets(markets);
    const QList<Pricing::Row> specialRows{
        // Color Black has 20 sales on size 39; size 44 has 0 EU avail + 0 EU inb + 3 NA avail;
        // size 45 has 0 EU avail + 4 EU inbound + 0 NA avail + 0 NA inbound.
        makeShoeRow(QStringLiteral("CJNS3333333-BLK-39"), QStringLiteral("B0C1"), QStringLiteral("Black"), QStringLiteral("39"), QStringLiteral("SHOE"), 39.99, -1.0, 2),
        makeShoeRow(QStringLiteral("CJNS3333333-BLK-44"), QStringLiteral("B0C2"), QStringLiteral("Black"), QStringLiteral("44"), QStringLiteral("SHOE"), 39.99, -1.0, 0),
        makeShoeRow(QStringLiteral("CJNS3333333-BLK-45"), QStringLiteral("B0C3"), QStringLiteral("Black"), QStringLiteral("45"), QStringLiteral("SHOE"), 39.99, -1.0, 0),
        // Color White has 0 sales; size 44 has 0 across NA & EU.
        makeShoeRow(QStringLiteral("CJNS3333333-WHT-44"), QStringLiteral("B0C4"), QStringLiteral("White"), QStringLiteral("44"), QStringLiteral("SHOE"), 39.99, -1.0, -1),
    };
    QHash<QString, TreeAmzFbmOfferModel::RegionalSales> specialSales;
    specialSales.insert(QStringLiteral("cjns3333333-blk-39"), {0, 20, 0});
    QHash<QString, TreeAmzFbmOfferModel::RegionalInventory> specialInv;
    specialInv.insert(QStringLiteral("cjns3333333-blk-44"), {3, 0, 0, 0, -1, -1});  // NA avail=3, EU avail=0, EU inb=0
    specialInv.insert(QStringLiteral("cjns3333333-blk-45"), {0, 0, 0, 4, -1, -1});  // NA=0, EU avail=0, EU inb=4
    specialInv.insert(QStringLiteral("cjns3333333-wht-44"), {0, 0, 0, 0, -1, -1});  // All 0, no sales
    specialModel.setCatalogData(specialRows, {}, specialSales, specialInv);
    PricingFilterProxy::Filter bigOnly;
    bigOnly.sizeFrom = QStringLiteral("44");
    specialModel.setFilter(bigOnly);
    QCOMPARE(specialModel.totalVariationCount(), 3);

    // Verify per-region FBA & Inbound columns on parent & child rows!
    const QModelIndex blkGroup = specialModel.index(0, 0);
    QCOMPARE(specialModel.data(specialModel.index(0, TreeAmzFbmOfferModel::ColFbaNa)).toInt(), 3);
    QCOMPARE(specialModel.data(specialModel.index(0, TreeAmzFbmOfferModel::ColInbNa)).toInt(), 0);
    QCOMPARE(specialModel.data(specialModel.index(0, TreeAmzFbmOfferModel::ColFbaEu)).toInt(), 0);
    QCOMPARE(specialModel.data(specialModel.index(0, TreeAmzFbmOfferModel::ColInbEu)).toInt(), 4);
    QCOMPARE(specialModel.data(specialModel.index(0, TreeAmzFbmOfferModel::ColFbaNa, blkGroup)).toInt(), 3);
    QCOMPARE(specialModel.data(specialModel.index(1, TreeAmzFbmOfferModel::ColInbEu, blkGroup)).toInt(), 4);

    // 1) Color with sales only -> BLK-44 and BLK-45 (2)
    TreeAmzFbmOfferModel::SpecialCheckCriteria cSalesOnly;
    cSalesOnly.colorWithSalesOnly = true;
    QCOMPARE(specialModel.countMatchingSpecialCheck(cSalesOnly), 2);
    specialModel.applySpecialCheck(cSalesOnly);
    QCOMPARE(specialModel.checkedVariationCount(), 2);

    // 2) No FBA EU inventory + No FBA EU inbound + Color with sales -> only BLK-44 (BLK-45 has 4 EU inbound!)
    TreeAmzFbmOfferModel::SpecialCheckCriteria cEuEmpty;
    cEuEmpty.colorWithSalesOnly = true;
    cEuEmpty.noFbaEuOnly = true;
    cEuEmpty.noInbEuOnly = true;
    QCOMPARE(specialModel.countMatchingSpecialCheck(cEuEmpty), 1);
    specialModel.applySpecialCheck(cEuEmpty);
    QCOMPARE(specialModel.checkedVariationCount(), 1);
    QCOMPARE(specialModel.checkedVariations().first().sku, QStringLiteral("CJNS3333333-BLK-44"));

    // 3) No FBA NA inventory + Color with sales -> only BLK-45 (BLK-44 has 3 NA avail!)
    TreeAmzFbmOfferModel::SpecialCheckCriteria cNaEmpty;
    cNaEmpty.colorWithSalesOnly = true;
    cNaEmpty.noFbaNaOnly = true;
    cNaEmpty.noInbNaOnly = true;
    QCOMPARE(specialModel.countMatchingSpecialCheck(cNaEmpty), 1);
    specialModel.applySpecialCheck(cNaEmpty);
    QCOMPARE(specialModel.checkedVariationCount(), 1);
    QCOMPARE(specialModel.checkedVariations().first().sku, QStringLiteral("CJNS3333333-BLK-45"));
}

void AmzFbmOfferTests::fbmPriceDeltaLocalCurrencyConversion()
{
    const QHash<QString, double> deltas{
        {QStringLiteral("SHOE"), 10.0},
        {QStringLiteral("BOOT"), 15.0},
    };
    QCOMPARE(TreeAmzFbmOfferModel::computeFbmPrice(39.99, QStringLiteral("SHOE"), QStringLiteral("EUR"), 1.0, deltas), 49.99);
    QCOMPARE(TreeAmzFbmOfferModel::computeFbmPrice(50.00, QStringLiteral("BOOT"), QStringLiteral("USD"), 1.10, deltas), 66.50);
    // Missing exchange rate for non-EUR market MUST fail (-1.0), never assume 1:1 parity.
    QCOMPARE(TreeAmzFbmOfferModel::computeFbmPrice(50.00, QStringLiteral("BOOT"), QStringLiteral("USD"), -1.0, deltas), -1.0);
    QCOMPARE(TreeAmzFbmOfferModel::computeFbmPrice(50.00, QStringLiteral("BOOT"), QStringLiteral("JPY"), 0.0, deltas), -1.0);

    // Verify plannedFbmActions emits a warning and skips a non-EUR market with missing rate.
    TreeAmzFbmOfferModel model;
    const QList<Pricing::Market> badUsMarket{
        {QStringLiteral("ATVPDKIKX0DER"), QStringLiteral("US"), QStringLiteral("USD"), QStringLiteral("Americas"), -1.0, true},
    };
    model.setMarkets(badUsMarket);
    model.setPriceDeltaEurByProductType(deltas);
    model.setCatalogData({makeShoeRow(QStringLiteral("CJNS999-45"), QStringLiteral("B0Z1"), QStringLiteral("Black"), QStringLiteral("45"), QStringLiteral("BOOT"), -1.0, 50.00)});
    model.setCjStockBySkuLower({{QStringLiteral("cjns999-45"), 1}});
    QStringList warnings;
    const auto actions = model.plannedFbmActions(badUsMarket, &warnings);
    QVERIFY(actions.isEmpty());
    QVERIFY(!warnings.isEmpty());
}

void AmzFbmOfferTests::paneAmzFbmOfferPresetsAndSelection()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // Seed a store JSON with size 35, 39, 45 shoes.
    QDir(dir.path()).mkpath(QStringLiteral("stores"));
    QJsonArray listings{
        QJsonObject{{QStringLiteral("sku"), QStringLiteral("CJNS5555555-BLK-35")}, {QStringLiteral("asin"), QStringLiteral("B0S35")},
                    {QStringLiteral("category"), QStringLiteral("SHOE")}, {QStringLiteral("sizeValue"), QStringLiteral("35")},
                    {QStringLiteral("color"), QStringLiteral("Black")}, {QStringLiteral("title"), QStringLiteral("Small Pump")}},
        QJsonObject{{QStringLiteral("sku"), QStringLiteral("CJNS5555555-BLK-39")}, {QStringLiteral("asin"), QStringLiteral("B0S39")},
                    {QStringLiteral("category"), QStringLiteral("SHOE")}, {QStringLiteral("sizeValue"), QStringLiteral("39")},
                    {QStringLiteral("color"), QStringLiteral("Black")}, {QStringLiteral("title"), QStringLiteral("Regular Pump")}},
        QJsonObject{{QStringLiteral("sku"), QStringLiteral("CJNS5555555-BLK-45")}, {QStringLiteral("asin"), QStringLiteral("B0S45")},
                    {QStringLiteral("category"), QStringLiteral("SHOE")}, {QStringLiteral("sizeValue"), QStringLiteral("45")},
                    {QStringLiteral("color"), QStringLiteral("Black")}, {QStringLiteral("title"), QStringLiteral("Big Pump")}},
    };
    QFile f(dir.path() + QStringLiteral("/stores/A13V1IB3VIYZZH.json"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QJsonDocument(listings).toJson(QJsonDocument::Compact));
    f.close();

    // Seed stores/sales_v2.json with 90d NA / EU / JP slices + 1 old (>120d) slice that must be ignored.
    const qint64 endTs = 1791788047; // 2026-10-12T06:54:07Z
    const QJsonObject salesV2{
        {QStringLiteral("version"), 2},
        {QStringLiteral("endUtc"), QStringLiteral("2026-10-12T06:54:07Z")},
        {QStringLiteral("slices"), QJsonObject{
            // Recent EU slice (within 90d) on regular size 39 -> must count toward Black color total!
            {QStringLiteral("A13V1IB3VIYZZH,A1PA6795UKMFR9/") + QString::number(endTs - 35 * 86400),
             QJsonObject{{QStringLiteral("B0S39"), 18}}},
            // Recent NA slice (within 90d) on regular size 39
            {QStringLiteral("ATVPDKIKX0DER/") + QString::number(endTs - 35 * 86400),
             QJsonObject{{QStringLiteral("B0S39"), 12}}},
            // Recent JP slice (within 90d) on size 45
            {QStringLiteral("A1VC38T7YXB528/") + QString::number(endTs - 20 * 86400),
             QJsonObject{{QStringLiteral("B0S45"), 4}}},
            // Old EU slice (200 days ago) -> must NOT be counted in 90d total!
            {QStringLiteral("A13V1IB3VIYZZH/") + QString::number(endTs - 200 * 86400),
             QJsonObject{{QStringLiteral("B0S39"), 999}}},
        }},
    };
    QFile sf(dir.path() + QStringLiteral("/stores/sales_v2.json"));
    QVERIFY(sf.open(QIODevice::WriteOnly));
    sf.write(QJsonDocument(salesV2).toJson(QJsonDocument::Compact));
    sf.close();

    // Seed AmazonCache/inventory (EU available + inbound) + fbm/regional_inventory.json (NA available + inbound)
    QSettings settings(dir.path() + QStringLiteral("/settings.ini"), QSettings::IniFormat);
    settings.setValue(QStringLiteral("AmazonCache/inventory"),
                      QString::fromUtf8(QJsonDocument(QJsonArray{
                          QJsonObject{{QStringLiteral("sku"), QStringLiteral("CJNS5555555-BLK-45")},
                                      {QStringLiteral("asin"), QStringLiteral("B0S45")},
                                      {QStringLiteral("available"), 7},
                                      {QStringLiteral("inbound"), 3}},
                      }).toJson(QJsonDocument::Compact)));
    settings.sync();

    QDir(dir.path()).mkpath(QStringLiteral("fbm"));
    QFile invFile(dir.path() + QStringLiteral("/fbm/regional_inventory.json"));
    QVERIFY(invFile.open(QIODevice::WriteOnly));
    invFile.write(QJsonDocument(QJsonObject{
        {QStringLiteral("updatedUtc"), QStringLiteral("2026-12-10T07:00:00Z")},
        {QStringLiteral("skus"), QJsonObject{
            {QStringLiteral("cjns5555555-blk-45"), QJsonObject{
                {QStringLiteral("naAvail"), 2},
                {QStringLiteral("naInb"), 5},
                {QStringLiteral("euAvail"), -1},
                {QStringLiteral("euInb"), -1},
            }},
        }},
    }).toJson(QJsonDocument::Compact));
    invFile.close();

    PaneAmzFbmOffer pane{QDir(dir.path())};
    QVERIFY(pane.findChild<QPushButton *>(QStringLiteral("buttonRefreshFbaStock")) != nullptr);
    QVERIFY(pane.findChild<QPushButton *>(QStringLiteral("buttonViewCjOrders")) != nullptr);
    auto *presets = pane.findChild<QComboBox *>(QStringLiteral("comboBoxFilters"));
    QVERIFY(presets != nullptr);
    QCOMPARE(presets->count(), 3); // Default + Shoes big size (EU >= 44) + Shoes small size (EU <= 36)

    // Default preset shows all 3 sizes, all checked by default, with NA/EU/JP sales from sales_v2.json.
    QCOMPARE(pane.model()->totalVariationCount(), 3);
    QCOMPARE(pane.model()->checkedVariationCount(), 3);
    QCOMPARE(pane.model()->groups().first().colorSales90.na, 12);
    QCOMPARE(pane.model()->groups().first().colorSales90.eu, 18);
    QCOMPARE(pane.model()->groups().first().colorSales90.jp, 4);
    QCOMPARE(pane.model()->groups().first().colorSales90.total(), 34);

    // Switch to Shoes big size (EU >= 44) -> only size 45 visible, keeps full color sales (34) + NA/EU avail & inbound!
    presets->setCurrentIndex(1);
    QCOMPARE(pane.model()->totalVariationCount(), 1);
    QCOMPARE(pane.model()->checkedVariationCount(), 1);
    const auto &v45 = pane.model()->checkedVariations().first();
    QCOMPARE(v45.sizeFr, QStringLiteral("45"));
    QCOMPARE(v45.fbaInv.naAvail, 2);
    QCOMPARE(v45.fbaInv.naInbound, 5);
    QCOMPARE(v45.fbaInv.euAvail, 7);
    QCOMPARE(v45.fbaInv.euInbound, 3);
    QCOMPARE(v45.fbaAvailable, 9);
    QCOMPARE(pane.model()->groups().first().colorSales90.total(), 34);

    // Switch to Shoes small size (EU <= 36) -> only size 35 visible and checked.
    presets->setCurrentIndex(2);
    QCOMPARE(pane.model()->totalVariationCount(), 1);
    QCOMPARE(pane.model()->checkedVariationCount(), 1);
    QCOMPARE(pane.model()->checkedVariations().first().sizeFr, QStringLiteral("35"));

    // Uncheck all / Check all / Special check buttons exist and work.
    QVERIFY(pane.findChild<QPushButton *>(QStringLiteral("buttonSpecialCheck")) != nullptr);
    auto *hideCb = pane.findChild<QCheckBox *>(QStringLiteral("checkHideUnselected"));
    auto *smartRb = pane.findChild<QRadioButton *>(QStringLiteral("radioSortSmart"));
    auto *recentRb = pane.findChild<QRadioButton *>(QStringLiteral("radioSortRecent"));
    QVERIFY(hideCb && smartRb && recentRb);
    QVERIFY(!hideCb->isChecked());
    QVERIFY(smartRb->isChecked());
    QVERIFY(!recentRb->isChecked());

    pane.findChild<QPushButton *>(QStringLiteral("buttonUncheckAll"))->click();
    QCOMPARE(pane.model()->checkedVariationCount(), 0);
    pane.findChild<QPushButton *>(QStringLiteral("buttonCheckAll"))->click();
    QCOMPARE(pane.model()->checkedVariationCount(), 1);

    // Double-clicking a SKU cell opens a read-only selectable QLineEdit without enabling EditRole.
    auto *tree = pane.findChild<QTreeView *>(QStringLiteral("treeAmzFbmOffer"));
    QVERIFY(tree != nullptr);
    const QModelIndex groupIdx = tree->model()->index(0, TreeAmzFbmOfferModel::ColImageSku);
    const QModelIndex skuIdx = tree->model()->index(0, TreeAmzFbmOfferModel::ColImageSku, groupIdx);
    QVERIFY(!(tree->model()->flags(skuIdx) & Qt::ItemIsEditable));
    QVERIFY(!tree->model()->setData(skuIdx, QStringLiteral("MODIFIED"), Qt::EditRole));
    QMetaObject::invokeMethod(tree, "doubleClicked", Qt::DirectConnection, Q_ARG(QModelIndex, skuIdx));
    auto *copyEdit = tree->viewport()->findChild<QLineEdit *>(QStringLiteral("lineEditCopySku"));
    QVERIFY(copyEdit != nullptr);
    QVERIFY(copyEdit->isReadOnly());
    QCOMPARE(copyEdit->text(), QStringLiteral("CJNS5555555-BLK-35"));
    QCOMPARE(copyEdit->selectedText(), QStringLiteral("CJNS5555555-BLK-35"));
}

void AmzFbmOfferTests::hideUnselectedAndRecentFirstSorting()
{
    TreeAmzFbmOfferModel model;
    AmzFbmOfferViewProxy proxy;
    proxy.setSourceModel(&model);
    QObject::connect(&model, &TreeAmzFbmOfferModel::selectionSummaryChanged,
                     &proxy, &AmzFbmOfferViewProxy::refreshFilter);

    const QList<Pricing::Market> markets{
        {QStringLiteral("A13V1IB3VIYZZH"), QStringLiteral("FR"), QStringLiteral("EUR"), QStringLiteral("Europe"), 1.0, true},
    };
    model.setMarkets(markets);

    // Older bestseller (created 2024-01-10, 50 sales) vs Newer product (created 2026-11-20, 2 sales) vs Unknown date (0 sales)
    auto old1 = makeShoeRow(QStringLiteral("CJNS1000001-BLK-44"), QStringLiteral("B0O1"), QStringLiteral("Black"), QStringLiteral("44"), QStringLiteral("SHOE"), 39.99);
    old1.created = QDate(2024, 1, 10);
    auto old2 = makeShoeRow(QStringLiteral("CJNS1000001-BLK-45"), QStringLiteral("B0O2"), QStringLiteral("Black"), QStringLiteral("45"), QStringLiteral("SHOE"), 39.99);
    old2.created = QDate(2024, 1, 10);

    auto recent1 = makeShoeRow(QStringLiteral("CJNS2000002-RED-44"), QStringLiteral("B0R1"), QStringLiteral("Red"), QStringLiteral("44"), QStringLiteral("SHOE"), 39.99);
    recent1.created = QDate(2026, 11, 20);

    auto noDate1 = makeShoeRow(QStringLiteral("CJNS3000003-BLU-44"), QStringLiteral("B0N1"), QStringLiteral("Blue"), QStringLiteral("44"), QStringLiteral("SHOE"), 39.99);

    QHash<QString, TreeAmzFbmOfferModel::RegionalSales> sales;
    sales.insert(QStringLiteral("cjns1000001-blk-44"), {0, 50, 0});
    sales.insert(QStringLiteral("cjns2000002-red-44"), {0, 2, 0});

    model.setCatalogData({old1, old2, recent1, noDate1}, {}, sales);

    // 1. Default Smart sorting: bestseller first (CJNS1000001), then CJNS2000002, then CJNS3000003
    QCOMPARE(model.sortMode(), TreeAmzFbmOfferModel::SortMode::Smart);
    QCOMPARE(model.groups().size(), 3);
    QCOMPARE(model.groups()[0].cjParentSpu, QStringLiteral("CJNS1000001"));
    QCOMPARE(model.groups()[1].cjParentSpu, QStringLiteral("CJNS2000002"));
    QCOMPARE(model.groups()[2].cjParentSpu, QStringLiteral("CJNS3000003"));

    // 2. Test Hide unselected via proxy:
    //    - Uncheck only child 0 (size 44) of CJNS1000001 (size 45 stays checked) -> parent stays visible with 1 child
    //    - Uncheck the only child of CJNS3000003 -> parent CJNS3000003 is hidden
    const QModelIndex p0 = model.index(0, TreeAmzFbmOfferModel::ColImageSku);
    const QModelIndex p2 = model.index(2, TreeAmzFbmOfferModel::ColImageSku);
    QVERIFY(model.setData(model.index(0, TreeAmzFbmOfferModel::ColImageSku, p0), Qt::Unchecked, Qt::CheckStateRole));
    QVERIFY(model.setData(model.index(0, TreeAmzFbmOfferModel::ColImageSku, p2), Qt::Unchecked, Qt::CheckStateRole));

    // Before enabling Hide unselected: all 3 parents and all children visible.
    QCOMPARE(proxy.rowCount(), 3);
    QCOMPARE(proxy.rowCount(proxy.index(0, 0)), 2);

    // Enable Hide unselected: CJNS3000003 hidden, CJNS1000001 visible with only 1 checked child (size 45).
    proxy.setHideUnselected(true);
    QCOMPARE(proxy.rowCount(), 2);
    QCOMPARE(proxy.index(0, 0).data(TreeAmzFbmOfferModel::CjParentSpuRole).toString(), QStringLiteral("CJNS1000001"));
    QCOMPARE(proxy.rowCount(proxy.index(0, 0)), 1);
    QCOMPARE(proxy.index(0, 0, proxy.index(0, 0)).data(TreeAmzFbmOfferModel::SkuRole).toString(),
             QStringLiteral("CJNS1000001-BLK-45"));
    QCOMPARE(proxy.index(1, 0).data(TreeAmzFbmOfferModel::CjParentSpuRole).toString(), QStringLiteral("CJNS2000002"));

    // Uncheck remaining child of CJNS1000001 while Hide unselected is active -> parent CJNS1000001 hides immediately!
    QVERIFY(model.setData(model.index(1, TreeAmzFbmOfferModel::ColImageSku, p0), Qt::Unchecked, Qt::CheckStateRole));
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.index(0, 0).data(TreeAmzFbmOfferModel::CjParentSpuRole).toString(), QStringLiteral("CJNS2000002"));

    // Disable Hide unselected -> all 3 groups & 4 variations reappear with check states intact.
    proxy.setHideUnselected(false);
    QCOMPARE(proxy.rowCount(), 3);
    QCOMPARE(model.checkedVariationCount(), 1);

    // 3. Switch to Recent first: CJNS2000002 (2026-11-20) -> CJNS1000001 (2024-01-10) -> CJNS3000003 (no date),
    //    preserving check state (still 1 checked)!
    model.setSortMode(TreeAmzFbmOfferModel::SortMode::RecentFirst);
    QCOMPARE(model.groups()[0].cjParentSpu, QStringLiteral("CJNS2000002"));
    QCOMPARE(model.groups()[1].cjParentSpu, QStringLiteral("CJNS1000001"));
    QCOMPARE(model.groups()[2].cjParentSpu, QStringLiteral("CJNS3000003"));
    QCOMPARE(model.checkedVariationCount(), 1);
    QCOMPARE(model.data(model.index(0, TreeAmzFbmOfferModel::ColCreated)).toString(), QStringLiteral("2026-11-20"));
    QCOMPARE(model.data(model.index(1, TreeAmzFbmOfferModel::ColCreated)).toString(), QStringLiteral("2024-01-10"));
    QCOMPARE(model.data(model.index(2, TreeAmzFbmOfferModel::ColCreated)).toString(), QStringLiteral("—"));
    QCOMPARE(model.data(model.index(0, TreeAmzFbmOfferModel::ColCreated, model.index(0, 0))).toString(),
             QStringLiteral("2026-11-20"));

    // Switch back to Smart sorting -> CJNS1000001 returns to top.
    model.setSortMode(TreeAmzFbmOfferModel::SortMode::Smart);
    QCOMPARE(model.groups()[0].cjParentSpu, QStringLiteral("CJNS1000001"));
}

void AmzFbmOfferTests::cjStockAggregationNoDoubleCounting()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    CjSkuMappingStore store{QDir(dir.path())};
    // Case 1: Amazon SKU is identical to CJ variant SKU (previously double-counted 1 -> 2!).
    CjSkuMapping sameSkuMap;
    sameSkuMap.amazonSku    = QStringLiteral("CJNS254580323WD");
    sameSkuMap.cjSpu        = QStringLiteral("CJNS2545803");
    sameSkuMap.cjVid        = QStringLiteral("2509291127131617100");
    sameSkuMap.cjVariantSku = QStringLiteral("CJNS254580323WD");
    store.setMapping(sameSkuMap);

    // Case 2: Amazon SKU differs from CJ variant SKU.
    CjSkuMapping diffSkuMap;
    diffSkuMap.amazonSku    = QStringLiteral("CJNS2734151-BLACK-LONG-37");
    diffSkuMap.cjSpu        = QStringLiteral("CJNS2734151");
    diffSkuMap.cjVid        = QStringLiteral("2601190056361613500");
    diffSkuMap.cjVariantSku = QStringLiteral("CJNS273415116PK");
    store.setMapping(diffSkuMap);

    QList<CjDropshippingApi::PrivateStock> raw;
    // Exact 1 unit for CJNS254580323WD + accidental duplicate uid (must be deduplicated!).
    {
        CjDropshippingApi::PrivateStock ps;
        ps.uid = QStringLiteral("SY1-2509291127131617100");
        ps.vid = QStringLiteral("2509291127131617100");
        ps.sku = QStringLiteral("CJNS254580323WD");
        ps.available = 1;
        raw << ps << ps; // duplicate uid
    }
    // 1 unit for CJNS273415116PK -> CJNS2734151-BLACK-LONG-37.
    {
        CjDropshippingApi::PrivateStock ps;
        ps.uid = QStringLiteral("SY1-2601190056361613500");
        ps.vid = QStringLiteral("2601190056361613500");
        ps.sku = QStringLiteral("CJNS273415116PK");
        ps.available = 1;
        raw << ps;
    }
    // Two distinct orders for the same CJ variant must sum cleanly (1 + 2 = 3).
    {
        CjDropshippingApi::PrivateStock a;
        a.uid = QStringLiteral("SY1-vid-multi");
        a.vid = QStringLiteral("vid-multi");
        a.sku = QStringLiteral("CJNS999000101AA");
        a.available = 1;
        CjDropshippingApi::PrivateStock b = a;
        b.uid = QStringLiteral("SY2-vid-multi");
        b.available = 2;
        raw << a << b;
    }
    // Zero-available row must be ignored.
    {
        CjDropshippingApi::PrivateStock zero;
        zero.uid = QStringLiteral("SY1-vid-zero");
        zero.vid = QStringLiteral("vid-zero");
        zero.sku = QStringLiteral("CJNS000000001ZZ");
        zero.available = 0;
        raw << zero;
    }

    const auto agg = TreeAmzFbmOfferModel::aggregateCjPrivateStock(raw, &store);
    QCOMPARE(agg.variants.size(), 3);
    QCOMPARE(agg.stockByKeyLower.value(QStringLiteral("2509291127131617100")), 1);
    QCOMPARE(agg.stockByKeyLower.value(QStringLiteral("cjns254580323wd")), 1); // Never doubled to 2!
    QCOMPARE(agg.stockByKeyLower.value(QStringLiteral("2601190056361613500")), 1);
    QCOMPARE(agg.stockByKeyLower.value(QStringLiteral("cjns273415116pk")), 1);
    QCOMPARE(agg.stockByKeyLower.value(QStringLiteral("cjns2734151-black-long-37")), 1);
    QCOMPARE(agg.stockByKeyLower.value(QStringLiteral("vid-multi")), 3);
    QCOMPARE(agg.stockByKeyLower.value(QStringLiteral("cjns999000101aa")), 3);
    QVERIFY(!agg.stockByKeyLower.contains(QStringLiteral("cjns000000001zz")));
}

void AmzFbmOfferTests::fullCatalogFbmSyncPlanAndConfirmDialog()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // Create a real local PNG thumbnail to verify ColImage renders a QPixmap in column 0.
    const QString thumbPath = dir.path() + QStringLiteral("/shoe_thumb.png");
    QImage img(64, 64, QImage::Format_RGB32);
    img.fill(Qt::darkRed);
    QVERIFY(img.save(thumbPath));

    CjSkuMappingStore store{QDir(dir.path())};
    {
        CjSkuMapping m;
        m.amazonSku    = QStringLiteral("CJNS254580335IR");
        m.cjSpu        = QStringLiteral("CJNS2545803");
        m.cjVid        = QStringLiteral("vid-335");
        m.cjVariantSku = QStringLiteral("CJNS254580335IR");
        store.setMapping(m);
    }
    {
        CjSkuMapping m;
        m.amazonSku    = QStringLiteral("CJNS256347430DW");
        m.cjSpu        = QStringLiteral("CJNS2563474");
        m.cjVid        = QStringLiteral("vid-430");
        m.cjVariantSku = QStringLiteral("CJNS256347430DW");
        store.setMapping(m);
    }
    {
        CjSkuMapping m;
        m.amazonSku    = QStringLiteral("CJNS2734151-BLACK-LONG-37");
        m.cjSpu        = QStringLiteral("CJNS2734151");
        m.cjVid        = QStringLiteral("vid-16pk");
        m.cjVariantSku = QStringLiteral("CJNS273415116PK");
        store.setMapping(m);
    }

    const QList<Pricing::Market> markets{
        {QStringLiteral("A13V1IB3VIYZZH"), QStringLiteral("FR"), QStringLiteral("EUR"), QStringLiteral("Europe"), 1.0, true},
        {QStringLiteral("ATVPDKIKX0DER"),  QStringLiteral("US"), QStringLiteral("USD"), QStringLiteral("Americas"), 1.154, true},
    };

    // 1) In-filter size 45 (US price only -> CreateOnly on US, skipped on FR)
    auto r45 = makeShoeRow(QStringLiteral("CJNS254580335IR"), QStringLiteral("B0FY6LWVG2"),
                           QStringLiteral("Rose Champagne"), QStringLiteral("45"), QStringLiteral("SHOES"),
                           -1.0, 29.99);
    r45.imagePath = thumbPath;

    // 2) OUT-OF-FILTER size 48 (exists as -FBM on FR, new on US -> CreateAndUpdateQty!)
    auto r48 = makeShoeRow(QStringLiteral("CJNS256347430DW"), QStringLiteral("B0G4KBN56G"),
                           QStringLiteral("Hot Red"), QStringLiteral("48"), QStringLiteral("SHOES"),
                           49.99, 41.53);
    auto r48Fbm = makeShoeRow(QStringLiteral("CJNS256347430DW-FBM"), QStringLiteral("B0G4KBN56G"),
                              QStringLiteral("Hot Red"), QStringLiteral("48"), QStringLiteral("SHOES"),
                              59.99, -1.0);

    // 3) OUT-OF-FILTER size 37 boot (exists as -FBM on both FR & US -> UpdateQtyOnly!)
    auto r37 = makeShoeRow(QStringLiteral("CJNS2734151-BLACK-LONG-37"), QStringLiteral("B0HGHBBXSL"),
                           QStringLiteral("Black"), QStringLiteral("37"), QStringLiteral("BOOT"),
                           59.99, 60.99);
    auto r37Fbm = makeShoeRow(QStringLiteral("CJNS2734151-BLACK-LONG-37-FBM"), QStringLiteral("B0HGHBBXSL"),
                              QStringLiteral("Black"), QStringLiteral("37"), QStringLiteral("BOOT"),
                              72.99, 75.99);

    // 4) OUT-OF-FILTER existing -FBM with 0 CJ stock (must be scheduled for PATCH qty=0!)
    auto rZero = makeShoeRow(QStringLiteral("CJNS9999999-BLK-49"), QStringLiteral("B0ZERO1"),
                             QStringLiteral("Black"), QStringLiteral("49"), QStringLiteral("SHOES"),
                             39.99, -1.0);
    auto rZeroFbm = makeShoeRow(QStringLiteral("CJNS9999999-BLK-49-FBM"), QStringLiteral("B0ZERO1"),
                                QStringLiteral("Black"), QStringLiteral("49"), QStringLiteral("SHOES"),
                                49.99, -1.0);

    // 5) Matched SKU with CJ stock=1 but NO FBA price on any enabled market -> SkippedNoEligible
    auto rNoPrice = makeShoeRow(QStringLiteral("CJNS777777701AA"), QStringLiteral("B0NOPRICE"),
                                QStringLiteral("White"), QStringLiteral("45"), QStringLiteral("SHOES"),
                                -1.0, -1.0);

    TreeAmzFbmOfferModel model;
    model.setMappingStore(&store);
    model.setMarkets(markets);
    model.setPriceDeltaEurByProductType({{QStringLiteral("SHOES"), 10.0}, {QStringLiteral("BOOT"), 13.0}});
    model.setCatalogData({r45, r48, r48Fbm, r37, r37Fbm, rZero, rZeroFbm, rNoPrice});

    // Apply narrow buying filter (44..46) AND uncheck everything in the tree view.
    PricingFilterProxy::Filter narrow;
    narrow.sizeFrom = QStringLiteral("44");
    narrow.sizeTo   = QStringLiteral("46");
    model.setFilter(narrow);
    model.uncheckAll();
    QCOMPARE(model.checkedVariationCount(), 0);

    QList<CjDropshippingApi::PrivateStock> cjStock;
    auto addCj = [&](const QString &uid, const QString &vid, const QString &sku, int avail) {
        CjDropshippingApi::PrivateStock ps;
        ps.uid = uid;
        ps.vid = vid;
        ps.sku = sku;
        ps.available = avail;
        cjStock << ps;
    };
    addCj(QStringLiteral("SY1-335"),  QStringLiteral("vid-335"),  QStringLiteral("CJNS254580335IR"), 1);
    addCj(QStringLiteral("SY1-430"),  QStringLiteral("vid-430"),  QStringLiteral("CJNS256347430DW"), 1);
    addCj(QStringLiteral("SY1-16pk"), QStringLiteral("vid-16pk"), QStringLiteral("CJNS273415116PK"), 1);
    addCj(QStringLiteral("SY1-np"),   QStringLiteral("vid-np"),   QStringLiteral("CJNS777777701AA"), 1);
    addCj(QStringLiteral("SY1-unm"),  QStringLiteral("vid-unm"),  QStringLiteral("CJNS888888801XX"), 1); // Unmapped!

    const auto agg = TreeAmzFbmOfferModel::aggregateCjPrivateStock(cjStock, &store);
    model.setCjStockBySkuLower(agg.stockByKeyLower);

    QStringList warnings;
    const auto plan = model.buildFbmSyncPlan(markets, agg.variants, &warnings);
    // All 5 CJ stocked SKUs + 1 existing out-of-stock -FBM SKU = 6 rows!
    QCOMPARE(plan.size(), 6);

    auto findRow = [&](const QString &cjOrBase) -> const TreeAmzFbmOfferModel::FbmSyncRow * {
        for (const auto &r : plan) {
            if (r.cjSku == cjOrBase || r.baseSku == cjOrBase)
                return &r;
        }
        return nullptr;
    };

    const auto *row335 = findRow(QStringLiteral("CJNS254580335IR"));
    QVERIFY(row335 != nullptr);
    QCOMPARE(row335->cjQuantity, 1);
    QCOMPARE(row335->status, TreeAmzFbmOfferModel::FbmSyncRow::Status::CreateOnly);
    QCOMPARE(row335->putCount(), 1);
    QCOMPARE(row335->patchCount(), 0);
    QCOMPARE(row335->actions.first().targetQuantity, 1);

    const auto *row430 = findRow(QStringLiteral("CJNS256347430DW"));
    QVERIFY(row430 != nullptr);
    QCOMPARE(row430->cjQuantity, 1);
    QCOMPARE(row430->status, TreeAmzFbmOfferModel::FbmSyncRow::Status::CreateAndUpdateQty);
    QCOMPARE(row430->putCount(), 1);
    QCOMPARE(row430->patchCount(), 1);

    const auto *row37 = findRow(QStringLiteral("CJNS273415116PK"));
    QVERIFY(row37 != nullptr);
    QCOMPARE(row37->baseSku, QStringLiteral("CJNS2734151-BLACK-LONG-37"));
    QCOMPARE(row37->cjQuantity, 1);
    QCOMPARE(row37->status, TreeAmzFbmOfferModel::FbmSyncRow::Status::UpdateQtyOnly);
    QCOMPARE(row37->putCount(), 0);
    QCOMPARE(row37->patchCount(), 2);

    const auto *rowZero = findRow(QStringLiteral("CJNS9999999-BLK-49"));
    QVERIFY(rowZero != nullptr);
    QCOMPARE(rowZero->cjQuantity, 0);
    QCOMPARE(rowZero->status, TreeAmzFbmOfferModel::FbmSyncRow::Status::UpdateQtyOnly);
    QCOMPARE(rowZero->patchCount(), 1);
    QCOMPARE(rowZero->actions.first().targetQuantity, 0);

    const auto *rowNp = findRow(QStringLiteral("CJNS777777701AA"));
    QVERIFY(rowNp != nullptr);
    QCOMPARE(rowNp->status, TreeAmzFbmOfferModel::FbmSyncRow::Status::SkippedNoEligible);
    QVERIFY(!rowNp->hasActions());

    const auto *rowUnmapped = findRow(QStringLiteral("CJNS888888801XX"));
    QVERIFY(rowUnmapped != nullptr);
    QCOMPARE(rowUnmapped->status, TreeAmzFbmOfferModel::FbmSyncRow::Status::UnmappedNotInCatalog);
    QVERIFY(!rowUnmapped->hasActions());

    // Verify DialogConfirmFbmSync table layout, product image in column 0, and checkbox behavior.
    DialogConfirmFbmSync dlg(plan, QDir(dir.path()));
    QTableWidget *tbl = dlg.tableWidget();
    QVERIFY(tbl != nullptr);
    QCOMPARE(tbl->rowCount(), 6);
    QCOMPARE(tbl->columnCount(), int(DialogConfirmFbmSync::ColumnCount));
    QCOMPARE(tbl->horizontalHeaderItem(DialogConfirmFbmSync::ColImage)->text(), QStringLiteral("Image"));

    // Find row for CJNS254580335IR and verify its product image pixmap is loaded in column 0.
    int idx335 = -1, idxUnm = -1;
    for (int r = 0; r < tbl->rowCount(); ++r) {
        const QString cjText = tbl->item(r, DialogConfirmFbmSync::ColCjSku)->text();
        if (cjText == QStringLiteral("CJNS254580335IR")) idx335 = r;
        if (cjText == QStringLiteral("CJNS888888801XX")) idxUnm = r;
    }
    QVERIFY(idx335 >= 0);
    QVERIFY(idxUnm >= 0);
    const QPixmap cellPx = tbl->item(idx335, DialogConfirmFbmSync::ColImage)->data(Qt::DecorationRole).value<QPixmap>();
    QVERIFY2(!cellPx.isNull(), "Column 0 must display the product thumbnail pixmap");
    QCOMPARE(tbl->item(idx335, DialogConfirmFbmSync::ColQuantity)->text(), QStringLiteral("1"));
    QVERIFY(tbl->item(idx335, DialogConfirmFbmSync::ColFbmAction)->text().contains(QStringLiteral("Create")));
    QVERIFY(tbl->item(idx335, DialogConfirmFbmSync::ColCjSku)->flags() & Qt::ItemIsUserCheckable);
    QVERIFY(!(tbl->item(idxUnm, DialogConfirmFbmSync::ColCjSku)->flags() & Qt::ItemIsUserCheckable));

    // Initial selectedActions = 1 PUT (335) + 2 (430) + 2 PATCH (37) + 1 PATCH (zero) = 6 actions.
    QCOMPARE(dlg.selectedActions().size(), 6);
    QVERIFY(dlg.submitButton()->isEnabled());

    // Unchecking CJNS254580335IR drops selectedActions from 6 to 5.
    tbl->item(idx335, DialogConfirmFbmSync::ColCjSku)->setCheckState(Qt::Unchecked);
    QCOMPARE(dlg.selectedActions().size(), 5);

    // Unselect all -> 0 actions and Submit button disabled.
    dlg.findChild<QPushButton *>(QStringLiteral("buttonFbmSyncUnselectAll"))->click();
    QCOMPARE(dlg.selectedActions().size(), 0);
    QVERIFY(!dlg.submitButton()->isEnabled());

    // Select all -> back to 6 actions and Submit button enabled.
    dlg.findChild<QPushButton *>(QStringLiteral("buttonFbmSyncSelectAll"))->click();
    QCOMPARE(dlg.selectedActions().size(), 6);
    QVERIFY(dlg.submitButton()->isEnabled());

    // Details panel starts hidden and toggles visible with PUT/PATCH + Warnings text.
    QVERIFY(!dlg.detailsTextEdit()->isVisible());
    dlg.detailsToggleButton()->click();
    QVERIFY(!dlg.detailsTextEdit()->isHidden());
    QVERIFY(dlg.detailsTextEdit()->toPlainText().contains(QStringLiteral("PUT  CJNS254580335IR-FBM")));
    QVERIFY(dlg.detailsTextEdit()->toPlainText().contains(QStringLiteral("PATCH CJNS2734151-BLACK-LONG-37-FBM")));
    QVERIFY(dlg.detailsTextEdit()->toPlainText().contains(QStringLiteral("--- Warnings")));
}

void AmzFbmOfferTests::onDemandListingRefreshIncludesEuAndJpAndFbmCheck()
{
    const QList<Pricing::Market> markets{
        {QStringLiteral("A13V1IB3VIYZZH"), QStringLiteral("FR"), QStringLiteral("EUR"), QStringLiteral("Europe"),   1.0,    true},
        {QStringLiteral("A1PA6795UKMFR9"), QStringLiteral("DE"), QStringLiteral("EUR"), QStringLiteral("Europe"),   1.0,    true},
        {QStringLiteral("ATVPDKIKX0DER"),  QStringLiteral("US"), QStringLiteral("USD"), QStringLiteral("Americas"), 1.1539, true},
        {QStringLiteral("A1VC38T7YXB528"), QStringLiteral("JP"), QStringLiteral("JPY"), QStringLiteral("Asia"),     178.86, true},
    };

    const qint64 now = 1'800'000'000;

    // Seed SKU with ONLY a cached US price (no EU or JP listing records yet — exact issue reported).
    auto row = makeShoeRow(QStringLiteral("CJNS254580335IR"), QStringLiteral("B0FY6LWVG2"),
                           QStringLiteral("Rose Champagne"), QStringLiteral("45"), QStringLiteral("SHOES"),
                           -1.0, 29.99);
    row.listings[QStringLiteral("ATVPDKIKX0DER")].fetched = now - 60;

    TreeAmzFbmOfferModel model;
    model.setMarkets(markets);
    model.setPriceDeltaEurByProductType({{QStringLiteral("SHOES"), 10.0}});
    model.setCatalogData({row});

    CjDropshippingApi::PrivateStock ps;
    ps.uid = QStringLiteral("SY1-vid-335");
    ps.vid = QStringLiteral("vid-335");
    ps.sku = QStringLiteral("CJNS254580335IR");
    ps.available = 1;
    const QList<CjDropshippingApi::PrivateStock> cjVariants{ps};

    // Before on-demand refresh: only US is actionable; FR, DE, JP are all skipped (3 warnings).
    {
        QStringList preWarnings;
        const auto prePlan = model.buildFbmSyncPlan(markets, cjVariants, &preWarnings);
        QCOMPARE(prePlan.size(), 1);
        QCOMPARE(prePlan[0].putCount(), 1);
        QCOMPARE(prePlan[0].patchCount(), 0);
        QCOMPARE(preWarnings.size(), 3);
    }

    // Plan on-demand refresh batches: EU & JP need base + -FBM; NA only needs -FBM (US price already valid!).
    const auto batches = model.collectListingRefreshPlan(markets, cjVariants, now);
    QCOMPARE(batches.size(), 3);
    QHash<QString, TreeAmzFbmOfferModel::ListingRefreshBatch> batchByAcct;
    for (const auto &b : batches)
        batchByAcct.insert(b.accountKey, b);
    QVERIFY(batchByAcct.contains(QStringLiteral("EU")));
    QVERIFY(batchByAcct.contains(QStringLiteral("NA")));
    QVERIFY(batchByAcct.contains(QStringLiteral("JP")));
    QVERIFY(batchByAcct.value(QStringLiteral("EU")).skus.contains(QStringLiteral("CJNS254580335IR")));
    QVERIFY(batchByAcct.value(QStringLiteral("EU")).skus.contains(QStringLiteral("CJNS254580335IR-FBM")));
    QVERIFY(batchByAcct.value(QStringLiteral("JP")).skus.contains(QStringLiteral("CJNS254580335IR")));
    QVERIFY(batchByAcct.value(QStringLiteral("JP")).skus.contains(QStringLiteral("CJNS254580335IR-FBM")));
    QVERIFY(!batchByAcct.value(QStringLiteral("NA")).skus.contains(QStringLiteral("CJNS254580335IR")));
    QVERIFY(batchByAcct.value(QStringLiteral("NA")).skus.contains(QStringLiteral("CJNS254580335IR-FBM")));

    // Exercise AmazonPricingApi::fetchListingsBatch offline across EU, NA, and JP (FE endpoint!).
    QStringList hostsCalled;
    FakeNam nam([&](QNetworkAccessManager::Operation, const QNetworkRequest &req, const QByteArray &) -> QNetworkReply * {
        if (req.url().path().contains(QStringLiteral("o2/token"))) {
            return new FakeReply(req, 200, R"({"access_token":"tok-ok","expires_in":3600})");
        }
        const QString host = req.url().host();
        hostsCalled << host;

        if (host == QLatin1String("sellingpartnerapi-eu.amazon.com")) {
            const QJsonObject resp{
                {QStringLiteral("items"), QJsonArray{
                    QJsonObject{
                        {QStringLiteral("sku"), QStringLiteral("CJNS254580335IR")},
                        {QStringLiteral("summaries"), QJsonArray{
                            QJsonObject{{QStringLiteral("marketplaceId"), QStringLiteral("A13V1IB3VIYZZH")},
                                        {QStringLiteral("asin"), QStringLiteral("B0FY6LWVG2")},
                                        {QStringLiteral("productType"), QStringLiteral("SHOES")}},
                            QJsonObject{{QStringLiteral("marketplaceId"), QStringLiteral("A1PA6795UKMFR9")},
                                        {QStringLiteral("asin"), QStringLiteral("B0FY6LWVG2")},
                                        {QStringLiteral("productType"), QStringLiteral("SHOES")}},
                        }},
                        {QStringLiteral("offers"), QJsonArray{
                            QJsonObject{{QStringLiteral("marketplaceId"), QStringLiteral("A13V1IB3VIYZZH")},
                                        {QStringLiteral("offerType"), QStringLiteral("B2C")},
                                        {QStringLiteral("price"), QJsonObject{{QStringLiteral("amount"), QStringLiteral("39.99")}}}},
                            QJsonObject{{QStringLiteral("marketplaceId"), QStringLiteral("A1PA6795UKMFR9")},
                                        {QStringLiteral("offerType"), QStringLiteral("B2C")},
                                        {QStringLiteral("price"), QJsonObject{{QStringLiteral("amount"), QStringLiteral("39.99")}}}},
                        }},
                    },
                    // Existing -FBM offer discovered on FR -> must become PATCH instead of PUT!
                    QJsonObject{
                        {QStringLiteral("sku"), QStringLiteral("CJNS254580335IR-FBM")},
                        {QStringLiteral("summaries"), QJsonArray{
                            QJsonObject{{QStringLiteral("marketplaceId"), QStringLiteral("A13V1IB3VIYZZH")},
                                        {QStringLiteral("asin"), QStringLiteral("B0FY6LWVG2")},
                                        {QStringLiteral("productType"), QStringLiteral("SHOES")}},
                        }},
                    },
                }},
            };
            return new FakeReply(req, 200, QJsonDocument(resp).toJson(QJsonDocument::Compact));
        }

        if (host == QLatin1String("sellingpartnerapi-fe.amazon.com")) {
            const QJsonObject resp{
                {QStringLiteral("items"), QJsonArray{
                    QJsonObject{
                        {QStringLiteral("sku"), QStringLiteral("CJNS254580335IR")},
                        {QStringLiteral("summaries"), QJsonArray{
                            QJsonObject{{QStringLiteral("marketplaceId"), QStringLiteral("A1VC38T7YXB528")},
                                        {QStringLiteral("asin"), QStringLiteral("B0FY6LWVG2")},
                                        {QStringLiteral("productType"), QStringLiteral("SHOES")}},
                        }},
                        {QStringLiteral("offers"), QJsonArray{
                            QJsonObject{{QStringLiteral("marketplaceId"), QStringLiteral("A1VC38T7YXB528")},
                                        {QStringLiteral("offerType"), QStringLiteral("B2C")},
                                        {QStringLiteral("price"), QJsonObject{{QStringLiteral("amount"), QStringLiteral("5980")}}}},
                        }},
                    },
                }},
            };
            return new FakeReply(req, 200, QJsonDocument(resp).toJson(QJsonDocument::Compact));
        }

        // NA: no -FBM offer exists yet -> empty items array.
        return new FakeReply(req, 200, R"({"items":[]})");
    });

    AmazonPricingApi pricingApi(QStringLiteral("cid"), QStringLiteral("csec"),
                                QStringLiteral("eu-rt"), QStringLiteral("na-rt"),
                                QStringLiteral("SELLER_EU"), QStringLiteral("SELLER_NA"));
    pricingApi.setJapanCredentials(QStringLiteral("jp-rt"), QStringLiteral("SELLER_JP"));
    pricingApi.setNetworkAccessManager(&nam);
    pricingApi.setMinIntervalMsForTests(0);

    QHash<QString, QHash<QString, AmazonPricingApi::BatchListingResult>> merged;
    for (const auto &b : batches) {
        QStringList mpIds;
        for (const auto &m : b.markets)
            mpIds << m.id;
        QHash<QString, QHash<QString, AmazonPricingApi::BatchListingResult>> regOut;
        runCoroBlocking([&] { return pricingApi.fetchListingsBatch(mpIds, b.skus, &regOut); });
        QCOMPARE(pricingApi.lastError(), QString());
        for (auto it = regOut.cbegin(); it != regOut.cend(); ++it) {
            auto &dest = merged[it.key()];
            for (auto mit = it.value().cbegin(); mit != it.value().cend(); ++mit)
                dest.insert(mit.key(), mit.value());
        }
    }

    QVERIFY(hostsCalled.contains(QStringLiteral("sellingpartnerapi-eu.amazon.com")));
    QVERIFY(hostsCalled.contains(QStringLiteral("sellingpartnerapi-na.amazon.com")));
    QVERIFY(hostsCalled.contains(QStringLiteral("sellingpartnerapi-fe.amazon.com")));

    model.upsertCatalogListings(markets, merged, now);

    // After on-demand refresh: 0 warnings! FR is PATCH (exists), DE/US/JP are PUT with exact local prices!
    QStringList postWarnings;
    const auto postPlan = model.buildFbmSyncPlan(markets, cjVariants, &postWarnings);
    QCOMPARE(postWarnings.size(), 0);
    QCOMPARE(postPlan.size(), 1);
    QCOMPARE(postPlan[0].status, TreeAmzFbmOfferModel::FbmSyncRow::Status::CreateAndUpdateQty);
    QCOMPARE(postPlan[0].putCount(), 3);
    QCOMPARE(postPlan[0].patchCount(), 1);

    QHash<QString, TreeAmzFbmOfferModel::FbmOfferAction> actByCountry;
    for (const auto &a : postPlan[0].actions)
        actByCountry.insert(a.country, a);
    QCOMPARE(actByCountry.value(QStringLiteral("FR")).kind, TreeAmzFbmOfferModel::FbmOfferAction::UpdateQtyPatch);
    QCOMPARE(actByCountry.value(QStringLiteral("FR")).targetQuantity, 1);
    QCOMPARE(actByCountry.value(QStringLiteral("DE")).kind, TreeAmzFbmOfferModel::FbmOfferAction::CreateOfferPut);
    QCOMPARE(actByCountry.value(QStringLiteral("DE")).fbmLocalPrice, 49.99);
    QCOMPARE(actByCountry.value(QStringLiteral("US")).kind, TreeAmzFbmOfferModel::FbmOfferAction::CreateOfferPut);
    QCOMPARE(actByCountry.value(QStringLiteral("US")).fbmLocalPrice, 41.53);
    QCOMPARE(actByCountry.value(QStringLiteral("JP")).kind, TreeAmzFbmOfferModel::FbmOfferAction::CreateOfferPut);
    QCOMPARE(actByCountry.value(QStringLiteral("JP")).fbmLocalPrice, 7768.60);

    // Subsequent refresh call within TTL requires 0 SP-API batches!
    const auto secondBatches = model.collectListingRefreshPlan(markets, cjVariants, now + 60);
    QCOMPARE(secondBatches.size(), 0);

    // Regression: finishing PricingProgressDialog before closing must NOT flip *cancelled to true
    // (closing while m_running==true cancels and skips DialogConfirmFbmSync).
    {
        auto cancelled = std::make_shared<bool>(false);
        auto *dlg = new PricingProgressDialog(nullptr, cancelled);
        dlg->show();
        dlg->finish(QStringLiteral("Done"), true);
        dlg->close();
        QVERIFY2(!*cancelled, "Programmatic finish()+close() must not set *cancelled");
    }

    // Regression: repeated HTTP 400 on a region (e.g. JP) aborts fallback early instead of hammering all SKUs.
    {
        int jpCalls = 0;
        FakeNam failNam([&](QNetworkAccessManager::Operation, const QNetworkRequest &req, const QByteArray &) -> QNetworkReply * {
            if (req.url().path().contains(QStringLiteral("o2/token")))
                return new FakeReply(req, 200, R"({"access_token":"tok-ok","expires_in":3600})");
            ++jpCalls;
            return new FakeReply(req, 400, R"({"errors":[{"code":"InvalidInput","message":"Invalid sellerId"}]})");
        });
        AmazonPricingApi jpFailApi(QStringLiteral("cid"), QStringLiteral("csec"),
                                   QString(), QString(), QString(), QString());
        jpFailApi.setJapanCredentials(QStringLiteral("jp-rt"), QStringLiteral("BAD_JP"));
        jpFailApi.setNetworkAccessManager(&failNam);
        jpFailApi.setMinIntervalMsForTests(0);

        QStringList tenSkus;
        for (int i = 0; i < 10; ++i)
            tenSkus << QStringLiteral("SKU-%1").arg(i);
        QHash<QString, QHash<QString, AmazonPricingApi::BatchListingResult>> out;
        QStringList logs;
        runCoroBlocking([&] {
            return jpFailApi.fetchListingsBatch({QStringLiteral("A1VC38T7YXB528")}, tenSkus, &out, {},
                                                [&](const QString &m) { logs << m; });
        });
        // 1 batch call + at most 2 single-SKU fallback calls = 3 total (not 11!).
        QVERIFY2(jpCalls <= 3, qPrintable(QStringLiteral("Expected <= 3 calls, got %1").arg(jpCalls)));
        QVERIFY(logs.join(QLatin1Char('\n')).contains(QStringLiteral("Invalid sellerId")));
    }
}

QTEST_MAIN(AmzFbmOfferTests)
#include "tst_amzfbmoffer.moc"
