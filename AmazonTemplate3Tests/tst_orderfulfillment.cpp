#pragma GCC optimize("O1")

#include <QtTest>
#include <QDir>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QListView>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPushButton>
#include <QSettings>
#include <QTableView>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrlQuery>

#include "apis/AmazonInventoryApi.h"
#include "apis/CjDropshippingApi.h"
#include "gui/panes/PaneMarketplaces.h"
#include "marketplaces/AbstractApiSettingsSection.h"
#include "marketplaces/AbstractOrderFulfillmentMarketplace.h"
#include "marketplaces/AmazonFbmOrderFulfillmentMarketplace.h"
#include "marketplaces/CjSkuMappingStore.h"
#include "marketplaces/TableMarketplaceOrders.h"
#include "marketplaces/TemuOrderFulfillmentMarketplace.h"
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

QByteArray jsonBytes(const QJsonObject &obj)
{
    return QJsonDocument(obj).toJson(QJsonDocument::Compact);
}

} // namespace

class OrderFulfillmentTests : public QObject
{
    Q_OBJECT
private slots:
    void recorderRegistryContainsTemuAndAmazon();
    void cjOrderV2PayloadIossAndPayTypeHardGuard();
    void cjSmartShippingSelectionAvoidsSlowLines();
    void cjPrivateInventoryPoolAtomicAllocation();
    void amazonCarrierMappingAndConfirmPayload();
    void amazonFbmEndToEndOfflineWorkflow();
    void amazonFbmFranceOwnIossSetting();
    void amazonFbmDeleteInCartAndCancelledUnlink();
    void amazonFbmCrossContinentInventorySync();
    void paneMarketplacesBottomListAndDynamicButtons();
};

void OrderFulfillmentTests::recorderRegistryContainsTemuAndAmazon()
{
    const auto &all = AbstractOrderFulfillmentMarketplace::ALL_MARKETPLACES();
    QVERIFY(all.size() >= 2);

    auto *temu = AbstractOrderFulfillmentMarketplace::findById(TemuOrderFulfillmentMarketplace::ID);
    auto *amz  = AbstractOrderFulfillmentMarketplace::findById(AmazonFbmOrderFulfillmentMarketplace::ID);
    QVERIFY(temu != nullptr);
    QVERIFY(amz != nullptr);

    QCOMPARE(temu->displayName(), QStringLiteral("Temu"));
    QCOMPARE(temu->shipButtonText(), QStringLiteral("Ship orders by Amz"));
    QCOMPARE(amz->displayName(), QStringLiteral("Amazon"));
    QCOMPARE(amz->shipButtonText(), QStringLiteral("Ship orders by CJ"));
    QCOMPARE(AmazonFbmOrderFulfillmentMarketplace::stripFbmSuffix(QStringLiteral("CJNS254580335IR-FBM")),
             QStringLiteral("CJNS254580335IR"));
    QCOMPARE(AmazonFbmOrderFulfillmentMarketplace::stripFbmSuffix(QStringLiteral("SKU-fbm")),
             QStringLiteral("SKU"));
}

void OrderFulfillmentTests::cjOrderV2PayloadIossAndPayTypeHardGuard()
{
    const QList<CjDropshippingApi::CustomerOrderProduct> products = {
        {QStringLiteral("VID-44"), 1, QStringLiteral("ITEM-1")},
    };

    // Case 1: CN -> FR with Amazon IOSS number -> includes iossType=2 & iossNumber & storageId & payType=3
    const QJsonObject pEu = CjDropshippingApi::buildCustomerOrderV2Payload(
        QStringLiteral("402-1234567-8901234"),
        QStringLiteral("Alice Martin"), QStringLiteral("10 Rue de Rivoli"), {},
        QStringLiteral("Paris"), QStringLiteral("Ile-de-France"), QStringLiteral("75001"),
        QStringLiteral("FR"), QStringLiteral("0600000000"), QStringLiteral("alice@example.com"),
        products, QStringLiteral("CJPacket Ordinary"),
        QStringLiteral("WH-CN-1"), QStringLiteral("China"),
        QStringLiteral("Amazon FBM"), 2, QStringLiteral("IM4420001201"));
    QCOMPARE(pEu.value(QStringLiteral("payType")).toInt(), 3);
    QCOMPARE(pEu.value(QStringLiteral("storageId")).toString(), QStringLiteral("WH-CN-1"));
    QCOMPARE(pEu.value(QStringLiteral("fromCountryCode")).toString(), QStringLiteral("CN"));
    QCOMPARE(pEu.value(QStringLiteral("iossType")).toInt(), 2);
    QCOMPARE(pEu.value(QStringLiteral("iossNumber")).toString(), QStringLiteral("IM4420001201"));

    // Case 2: US warehouse -> US customer -> omits iossType/iossNumber
    const QJsonObject pUs = CjDropshippingApi::buildCustomerOrderV2Payload(
        QStringLiteral("114-1234567-8901234"),
        QStringLiteral("Jane Doe"), QStringLiteral("100 Main St"), {},
        QStringLiteral("Austin"), QStringLiteral("TX"), QStringLiteral("78701"),
        QStringLiteral("US"), {}, {},
        products, QStringLiteral("USPS+"),
        QStringLiteral("WH-US-1"), QStringLiteral("United States"),
        {}, 2, QStringLiteral("IM4420001201"));
    QCOMPARE(pUs.value(QStringLiteral("fromCountryCode")).toString(), QStringLiteral("US"));
    QVERIFY(!pUs.contains(QStringLiteral("iossType")));
    QVERIFY(!pUs.contains(QStringLiteral("iossNumber")));

    // Case 3: DE warehouse -> FR customer (intra-EU) -> omits iossType/iossNumber
    const QJsonObject pIntra = CjDropshippingApi::buildCustomerOrderV2Payload(
        QStringLiteral("402-9999999-0000000"),
        QStringLiteral("Jean Dupont"), QStringLiteral("5 Avenue Foch"), {},
        QStringLiteral("Lyon"), {}, QStringLiteral("69006"),
        QStringLiteral("FR"), {}, {},
        products, QStringLiteral("DHL"),
        QStringLiteral("WH-DE-1"), QStringLiteral("DE"),
        {}, 2, QStringLiteral("IM4420001201"));
    QCOMPARE(pIntra.value(QStringLiteral("fromCountryCode")).toString(), QStringLiteral("DE"));
    QVERIFY(!pIntra.contains(QStringLiteral("iossType")));

    // Hard guard: even if caller sets payType=2 (wallet auto-pay), createUnpaidOrderV2 forces payType=3
    int seenPayType = -1;
    FakeNam nam([&](QNetworkAccessManager::Operation, const QNetworkRequest &req, const QByteArray &body) -> QNetworkReply * {
        const QString path = req.url().path();
        if (path.contains(QLatin1String("getAccessToken"))) {
            return new FakeReply(req, 200, jsonBytes({
                {QStringLiteral("code"), 200},
                {QStringLiteral("result"), true},
                {QStringLiteral("data"), QJsonObject{
                    {QStringLiteral("accessToken"), QStringLiteral("tok-test")},
                    {QStringLiteral("accessTokenExpiryDate"), QStringLiteral("2099-01-01T00:00:00Z")},
                }},
            }));
        }
        if (path.contains(QLatin1String("createOrderV2"))) {
            const QJsonObject sent = QJsonDocument::fromJson(body).object();
            seenPayType = sent.value(QStringLiteral("payType")).toInt(-1);
            return new FakeReply(req, 200, jsonBytes({
                {QStringLiteral("code"), 200},
                {QStringLiteral("result"), true},
                {QStringLiteral("data"), QJsonObject{
                    {QStringLiteral("orderId"), QStringLiteral("SD-GUARD-1")},
                }},
            }));
        }
        return new FakeReply(req, 404, {});
    });

    CjDropshippingApi api(QStringLiteral("test-key"));
    api.setNetworkAccessManager(&nam);
    QJsonObject malicious = pUs;
    malicious.insert(QStringLiteral("payType"), 2); // attempt auto-pay!
    CjDropshippingApi::CustomerOrderResult res;
    runCoroBlocking([&]() { return api.createUnpaidOrderV2(malicious, &res); });
    QVERIFY(res.success);
    QCOMPARE(res.cjOrderId, QStringLiteral("SD-GUARD-1"));
    QCOMPARE(seenPayType, 3);
}

void OrderFulfillmentTests::cjSmartShippingSelectionAvoidsSlowLines()
{
    const QList<CjDropshippingApi::FreightOption> options = {
        {QStringLiteral("China Post Sea"),        QStringLiteral("25-50"), 8.50},
        {QStringLiteral("CJPacket YT Ordinary"),  QStringLiteral("7-14"),  9.40},
        {QStringLiteral("DHL Express"),           QStringLiteral("3-7"),  24.00},
        {QStringLiteral("CJPacket Ordinary"),     QStringLiteral("10-18"), 9.10},
    };

    double price = 0.0;
    QString aging;
    // With maxShippingDays=15: picks CJPacket YT Ordinary (7-14d, $9.40), skipping 25-50d ($8.50) and 10-18d ($9.10)
    const QString chosen = CjDropshippingApi::pickLogisticName(options, {}, &price, 15, &aging);
    QCOMPARE(chosen, QStringLiteral("CJPacket YT Ordinary"));
    QCOMPARE(price, 9.40);
    QCOMPARE(aging, QStringLiteral("7-14"));

    // Sorted order puts <=15d cheapest first, then 16-20d, then 25-50d last
    const auto sorted = CjDropshippingApi::sortFreightOptions(options, {}, 15);
    QCOMPARE(sorted.size(), 4);
    QCOMPARE(sorted[0].logisticName, QStringLiteral("CJPacket YT Ordinary"));
    QCOMPARE(sorted[1].logisticName, QStringLiteral("DHL Express"));
    QCOMPARE(sorted[2].logisticName, QStringLiteral("CJPacket Ordinary"));
    QCOMPARE(sorted[3].logisticName, QStringLiteral("China Post Sea"));

    // Explicit preferred logistic overrides speed/price ordering
    const QString pref = CjDropshippingApi::pickLogisticName(options, QStringLiteral("CJPacket Ordinary"), &price, 15);
    QCOMPARE(pref, QStringLiteral("CJPacket Ordinary"));
    QCOMPARE(price, 9.10);
}

void OrderFulfillmentTests::cjPrivateInventoryPoolAtomicAllocation()
{
    CjPrivateInventoryPool pool(QStringLiteral("WH-US-1"));
    pool.setWarehouseCountry(QStringLiteral("WH-US-1"), QStringLiteral("United States"));
    pool.addStock(QStringLiteral("WH-US-1"), QStringLiteral("VID-47"), QStringLiteral("CJ-47"), 1);

    // Order 1 takes the single unit from WH-US-1
    const auto r1 = pool.tryReserveOrder({{QStringLiteral("VID-47"), QStringLiteral("CJ-47"), 1}});
    QVERIFY(r1.ok);
    QCOMPARE(r1.storageId, QStringLiteral("WH-US-1"));
    QCOMPARE(r1.fromCountryCode, QStringLiteral("US"));

    // Order 2 cannot reserve the same unit -> returns ok=false
    const auto r2 = pool.tryReserveOrder({{QStringLiteral("VID-47"), QStringLiteral("CJ-47"), 1}});
    QVERIFY(!r2.ok);

    // Rolling back Order 1 releases the unit so Order 2 succeeds
    pool.releaseReservation(r1);
    const auto r2Retry = pool.tryReserveOrder({{QStringLiteral("VID-47"), QStringLiteral("CJ-47"), 1}});
    QVERIFY(r2Retry.ok);
    QCOMPARE(r2Retry.storageId, QStringLiteral("WH-US-1"));
}

void OrderFulfillmentTests::amazonCarrierMappingAndConfirmPayload()
{
    QString code, name;
    AmazonInventoryApi::mapCarrierForAmazon(QStringLiteral("USPS+"), &code, &name);
    QCOMPARE(code, QStringLiteral("USPS"));
    QVERIFY(name.isEmpty());

    AmazonInventoryApi::mapCarrierForAmazon(QStringLiteral("CJPacket Ordinary"), &code, &name);
    QCOMPARE(code, QStringLiteral("Other"));
    QCOMPARE(name, QStringLiteral("CJPacket Ordinary"));

    const QJsonObject payload = AmazonInventoryApi::buildConfirmShipmentPayload(
        QStringLiteral("ATVPDKIKX0DER"), QStringLiteral("1"),
        code, name, QStringLiteral("CJPacket Ordinary"),
        QStringLiteral("CJTRACK123"),
        QDateTime::fromString(QStringLiteral("2026-12-23T12:00:00Z"), Qt::ISODate),
        {{QStringLiteral("ORDER-ITEM-1"), 1}});
    QCOMPARE(payload.value(QStringLiteral("marketplaceId")).toString(), QStringLiteral("ATVPDKIKX0DER"));
    const QJsonObject pkg = payload.value(QStringLiteral("packageDetail")).toObject();
    QCOMPARE(pkg.value(QStringLiteral("carrierCode")).toString(), QStringLiteral("Other"));
    QCOMPARE(pkg.value(QStringLiteral("carrierName")).toString(), QStringLiteral("CJPacket Ordinary"));
    QCOMPARE(pkg.value(QStringLiteral("trackingNumber")).toString(), QStringLiteral("CJTRACK123"));
    QCOMPARE(pkg.value(QStringLiteral("orderItems")).toArray().size(), 1);
}

void OrderFulfillmentTests::amazonFbmEndToEndOfflineWorkflow()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QSettings settings(dir.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
    settings.setValue(QStringLiteral("AmazonApi/lwaClientId"), QStringLiteral("client-id"));
    settings.setValue(QStringLiteral("AmazonApi/lwaClientSecret"), QStringLiteral("client-sec"));
    settings.setValue(QStringLiteral("AmazonApi/na/lwaRefreshToken"), QStringLiteral("rt-na"));
    settings.setValue(QStringLiteral("AmazonApi/na/sellerId"), QStringLiteral("SELLER_NA"));
    settings.setValue(CjSettingsSection::KEY_API_KEY, QStringLiteral("cj-api-key"));
    settings.setValue(CjSettingsSection::KEY_STORAGE_ID, QStringLiteral("WH-US-1"));
    settings.sync();

    // Seed SKU mapping for base SKU (without -FBM)
    CjSkuMappingStore skuStore(QDir(dir.path()));
    CjSkuMapping m;
    m.amazonSku    = QStringLiteral("CJNS254580335IR");
    m.cjVid        = QStringLiteral("VID-US-44");
    m.cjVariantSku = QStringLiteral("CJNS254580335IR");
    skuStore.setMapping(m);
    QVERIFY(skuStore.save());

    QJsonObject seenCreateV2Body;
    QJsonObject seenConfirmShipmentBody;
    bool seenAddCart = false;
    bool seenAddCartConfirm = false;
    bool seenParentOrder = false;
    bool cjOrderHasTrackingNow = false;

    FakeNam nam([&](QNetworkAccessManager::Operation, const QNetworkRequest &req, const QByteArray &body) -> QNetworkReply * {
        const QUrl url = req.url();
        const QString host = url.host();
        const QString path = url.path();

        // Amazon LWA OAuth
        if (host == QLatin1String("api.amazon.com")) {
            return new FakeReply(req, 200, jsonBytes({
                {QStringLiteral("access_token"), QStringLiteral("amz-lwa-tok")},
                {QStringLiteral("expires_in"), 3600},
            }));
        }

        // Amazon SP-API
        if (host.contains(QLatin1String("sellingpartnerapi"))) {
            if (path == QLatin1String("/orders/v0/orders")) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("payload"), QJsonObject{
                        {QStringLiteral("Orders"), QJsonArray{
                            QJsonObject{
                                {QStringLiteral("AmazonOrderId"), QStringLiteral("114-5555555-1234567")},
                                {QStringLiteral("MarketplaceId"), QStringLiteral("ATVPDKIKX0DER")},
                                {QStringLiteral("OrderStatus"), QStringLiteral("Unshipped")},
                                {QStringLiteral("PurchaseDate"), QStringLiteral("2026-12-23T10:00:00Z")},
                            },
                        }},
                    }},
                }));
            }
            if (path == QLatin1String("/orders/v0/orders/114-5555555-1234567/orderItems")) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("payload"), QJsonObject{
                        {QStringLiteral("OrderItems"), QJsonArray{
                            QJsonObject{
                                {QStringLiteral("OrderItemId"), QStringLiteral("77889900112233")},
                                {QStringLiteral("SellerSKU"), QStringLiteral("CJNS254580335IR-FBM")},
                                {QStringLiteral("ASIN"), QStringLiteral("B0FY6LWVG2")},
                                {QStringLiteral("Title"), QStringLiteral("Pradize Heels Size 44")},
                                {QStringLiteral("QuantityOrdered"), 1},
                                {QStringLiteral("QuantityShipped"), 0},
                            },
                        }},
                    }},
                }));
            }
            if (path == QLatin1String("/tokens/2021-03-01/restrictedDataToken")) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("restrictedDataToken"), QStringLiteral("rdt-tok-123")},
                    {QStringLiteral("expiresIn"), 3600},
                }));
            }
            if (path == QLatin1String("/orders/v0/orders/114-5555555-1234567/address")) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("payload"), QJsonObject{
                        {QStringLiteral("ShippingAddress"), QJsonObject{
                            {QStringLiteral("Name"), QStringLiteral("Jane Buyer")},
                            {QStringLiteral("AddressLine1"), QStringLiteral("42 Sunset Blvd")},
                            {QStringLiteral("City"), QStringLiteral("Los Angeles")},
                            {QStringLiteral("StateOrRegion"), QStringLiteral("CA")},
                            {QStringLiteral("PostalCode"), QStringLiteral("90028")},
                            {QStringLiteral("CountryCode"), QStringLiteral("US")},
                            {QStringLiteral("Phone"), QStringLiteral("555-0199")},
                        }},
                    }},
                }));
            }
            if (path == QLatin1String("/orders/v0/orders/114-5555555-1234567/buyerInfo")) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("payload"), QJsonObject{
                        {QStringLiteral("BuyerEmail"), QStringLiteral("buyer@marketplace.amazon.com")},
                    }},
                }));
            }
            if (path == QLatin1String("/orders/v0/orders/114-5555555-1234567/shipmentConfirmation")) {
                seenConfirmShipmentBody = QJsonDocument::fromJson(body).object();
                return new FakeReply(req, 204, {});
            }
        }

        // CJ Dropshipping API v2
        if (host.contains(QLatin1String("cjdropshipping"))) {
            if (path.contains(QLatin1String("getAccessToken"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200},
                    {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonObject{
                        {QStringLiteral("accessToken"), QStringLiteral("cj-tok")},
                        {QStringLiteral("accessTokenExpiryDate"), QStringLiteral("2099-01-01T00:00:00Z")},
                    }},
                }));
            }
            if (path.contains(QLatin1String("/warehouse/list"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200},
                    {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonArray{
                        QJsonObject{
                            {QStringLiteral("storageId"), QStringLiteral("WH-US-1")},
                            {QStringLiteral("storageName"), QStringLiteral("US East Warehouse")},
                            {QStringLiteral("countryCode"), QStringLiteral("US")},
                        },
                    }},
                }));
            }
            if (path.contains(QLatin1String("/privateInventory/order/list"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200},
                    {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonObject{
                        {QStringLiteral("content"), QJsonArray{
                            QJsonObject{{QStringLiteral("orderCode"), QStringLiteral("SY-STOCK-1")},
                                        {QStringLiteral("storageId"), QStringLiteral("WH-US-1")}},
                        }},
                    }},
                }));
            }
            if (path.contains(QLatin1String("/privateInventory/outbound/product/query"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200},
                    {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonArray{
                        QJsonObject{
                            {QStringLiteral("uid"), QStringLiteral("u-1")},
                            {QStringLiteral("stanProductId"), QStringLiteral("VID-US-44")},
                            {QStringLiteral("sku"), QStringLiteral("CJNS254580335IR")},
                            {QStringLiteral("storageId"), QStringLiteral("WH-US-1")},
                            {QStringLiteral("availableQuantity"), 2},
                        },
                    }},
                }));
            }
            if (path.contains(QLatin1String("/logistic/freightCalculate"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200},
                    {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonArray{
                        QJsonObject{{QStringLiteral("logisticName"), QStringLiteral("USPS+")},
                                    {QStringLiteral("logisticPrice"), QStringLiteral("6.50")}},
                    }},
                }));
            }
            if (path.contains(QLatin1String("/shopping/order/createOrderV2"))) {
                seenCreateV2Body = QJsonDocument::fromJson(body).object();
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200},
                    {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonObject{
                        {QStringLiteral("orderId"), QStringLiteral("SD-CJ-999")},
                        {QStringLiteral("productAmount"), QStringLiteral("0.00")},
                        {QStringLiteral("postageAmount"), QStringLiteral("6.50")},
                    }},
                }));
            }
            if (path.contains(QLatin1String("/shopping/order/addCartConfirm"))) {
                seenAddCartConfirm = true;
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200},
                    {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonObject{{QStringLiteral("shipmentsId"), QStringLiteral("SHIP-1")}}},
                }));
            }
            if (path.contains(QLatin1String("/shopping/order/addCart"))) {
                seenAddCart = true;
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200},
                    {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonObject{}},
                }));
            }
            if (path.contains(QLatin1String("/shopping/order/saveGenerateParentOrder"))) {
                seenParentOrder = true;
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200},
                    {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonObject{{QStringLiteral("parentOrderId"), QStringLiteral("PARENT-PAY-1")}}},
                }));
            }
            if (path.contains(QLatin1String("/shopping/order/list"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200},
                    {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonObject{{QStringLiteral("list"), QJsonArray{}}}},
                }));
            }
            if (path.contains(QLatin1String("/shopping/order/getOrderDetail"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200},
                    {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonObject{
                        {QStringLiteral("orderId"), QStringLiteral("SD-CJ-999")},
                        {QStringLiteral("orderNum"), QStringLiteral("114-5555555-1234567")},
                        {QStringLiteral("orderStatus"), cjOrderHasTrackingNow ? QStringLiteral("SHIPPED") : QStringLiteral("UNPAID")},
                        {QStringLiteral("logisticName"), QStringLiteral("USPS+")},
                        {QStringLiteral("trackNumber"), cjOrderHasTrackingNow ? QStringLiteral("9400111899223344556677") : QString()},
                    }},
                }));
            }
        }
        return new FakeReply(req, 404, {});
    });

    AmazonFbmOrderFulfillmentMarketplace amz;
    amz.setNetworkAccessManagerForTests(&nam);
    amz.setCredentialAppForTests({});

    // 1. Initial loadOrders -> retrieves unshipped MFN order with no CJ order yet
    QList<TableMarketplaceOrders::OrderRow> rows;
    runCoroBlocking([&]() {
        return amz.loadOrders(&settings, QDir(dir.path()), &rows, nullptr);
    });
    QCOMPARE(rows.size(), 1);
    QCOMPARE(rows[0].parentOrderSn, QStringLiteral("114-5555555-1234567"));
    QCOMPARE(rows[0].orderSn, QStringLiteral("77889900112233"));
    QCOMPARE(rows[0].sku, QStringLiteral("CJNS254580335IR-FBM"));
    QCOMPARE(rows[0].amazonMarketplaceId, QStringLiteral("ATVPDKIKX0DER"));
    QVERIFY(rows[0].sourceOrderId.isEmpty());

    // 2. buildShipmentCandidates -> resolves -FBM SKU, reserves CJ private inventory, builds payType=3 payload
    QList<OrderShipmentCandidate> candidates;
    QStringList prepErrors;
    runCoroBlocking([&]() {
        return amz.buildShipmentCandidates(&settings, QDir(dir.path()), rows,
                                           &candidates, &prepErrors, nullptr);
    });
    QVERIFY2(prepErrors.isEmpty(), qPrintable(prepErrors.join(QStringLiteral("; "))));
    QCOMPARE(candidates.size(), 1);
    QVERIFY(candidates[0].checkedByDefault);
    QCOMPARE(candidates[0].cjOrderMode, QStringLiteral("cj_inventory"));
    QCOMPARE(candidates[0].cjStorageId, QStringLiteral("WH-US-1"));
    QCOMPARE(candidates[0].cjFromCountryCode, QStringLiteral("US"));
    QCOMPARE(candidates[0].payload.value(QStringLiteral("payType")).toInt(), 3);
    QCOMPARE(candidates[0].payload.value(QStringLiteral("storageId")).toString(), QStringLiteral("WH-US-1"));

    // 3. createFulfillmentOrders -> creates unpaid CJ order + cart consolidation + persists mapping
    QStringList createResults;
    runCoroBlocking([&]() {
        return amz.createFulfillmentOrders(&settings, QDir(dir.path()), candidates,
                                           &createResults, nullptr);
    });
    QCOMPARE(seenCreateV2Body.value(QStringLiteral("payType")).toInt(), 3);
    QCOMPARE(seenCreateV2Body.value(QStringLiteral("storageId")).toString(), QStringLiteral("WH-US-1"));
    QCOMPARE(seenCreateV2Body.value(QStringLiteral("fromCountryCode")).toString(), QStringLiteral("US"));
    QVERIFY(seenAddCart);
    QVERIFY(seenAddCartConfirm);
    QVERIFY(seenParentOrder);

    CjFulfillmentOrderStore savedStore(QDir(dir.path()));
    QVERIFY(savedStore.load());
    QCOMPARE(savedStore.recordFor(QStringLiteral("114-5555555-1234567")).cjOrderId,
             QStringLiteral("SD-CJ-999"));

    // 4. Reload orders after CJ ships -> tracking number is populated
    cjOrderHasTrackingNow = true;
    QList<TableMarketplaceOrders::OrderRow> rowsWithTracking;
    runCoroBlocking([&]() {
        return amz.loadOrders(&settings, QDir(dir.path()), &rowsWithTracking, nullptr);
    });
    QCOMPARE(rowsWithTracking.size(), 1);
    QCOMPARE(rowsWithTracking[0].sourceOrderId, QStringLiteral("SD-CJ-999"));
    QCOMPARE(rowsWithTracking[0].trackingNumber, QStringLiteral("9400111899223344556677"));
    QCOMPARE(rowsWithTracking[0].source, QStringLiteral("CJ Dropshipping (USPS+)"));

    // 5. syncOrders -> confirms shipment on Amazon SP-API
    int syncedOrders = 0;
    int syncedItems = 0;
    runCoroBlocking([&]() {
        return amz.syncOrders(&settings, QDir(dir.path()), rowsWithTracking,
                              &syncedOrders, &syncedItems, nullptr);
    });
    QCOMPARE(syncedOrders, 1);
    QCOMPARE(syncedItems, 1);
    QCOMPARE(seenConfirmShipmentBody.value(QStringLiteral("marketplaceId")).toString(),
             QStringLiteral("ATVPDKIKX0DER"));
    const QJsonObject pkg = seenConfirmShipmentBody.value(QStringLiteral("packageDetail")).toObject();
    QCOMPARE(pkg.value(QStringLiteral("carrierCode")).toString(), QStringLiteral("USPS"));
    QCOMPARE(pkg.value(QStringLiteral("trackingNumber")).toString(), QStringLiteral("9400111899223344556677"));
}

void OrderFulfillmentTests::amazonFbmFranceOwnIossSetting()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QSettings settings(dir.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
    settings.setValue(QStringLiteral("AmazonApi/lwaClientId"), QStringLiteral("cid"));
    settings.setValue(QStringLiteral("AmazonApi/lwaClientSecret"), QStringLiteral("csec"));
    settings.setValue(QStringLiteral("AmazonApi/eu/lwaRefreshToken"), QStringLiteral("rt-eu"));
    settings.setValue(QStringLiteral("AmazonApi/eu/sellerId"), QStringLiteral("SELLER_EU"));
    settings.setValue(CjSettingsSection::KEY_API_KEY, QStringLiteral("cj-key"));
    settings.setValue(CjSettingsSection::KEY_STORAGE_ID, QStringLiteral("WH-CN-1"));
    settings.setValue(CjSettingsSection::KEY_MAX_SHIPPING_DAYS, 15);
    settings.setValue(CjSettingsSection::KEY_IOSS_TYPE, 2); // Own IOSS (never CJ IOSS)
    settings.setValue(CjSettingsSection::KEY_IOSS_NUMBER, QStringLiteral("IM2500099999"));
    settings.sync();

    CjSkuMappingStore skuStore(QDir(dir.path()));
    CjSkuMapping m;
    m.amazonSku = QStringLiteral("SKU-FR-44");
    m.cjVid = QStringLiteral("VID-FR-44");
    m.cjVariantSku = QStringLiteral("CJ-FR-44");
    skuStore.setMapping(m);
    QVERIFY(skuStore.save());

    FakeNam nam([](QNetworkAccessManager::Operation, const QNetworkRequest &req, const QByteArray &) -> QNetworkReply * {
        const QString host = req.url().host();
        const QString path = req.url().path();
        if (host == QLatin1String("api.amazon.com")) {
            return new FakeReply(req, 200, jsonBytes({
                {QStringLiteral("access_token"), QStringLiteral("lwa-eu")},
                {QStringLiteral("expires_in"), 3600},
            }));
        }
        if (host.contains(QLatin1String("sellingpartnerapi"))) {
            if (path.contains(QLatin1String("restrictedDataToken"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("restrictedDataToken"), QStringLiteral("rdt-eu")},
                }));
            }
            if (path.endsWith(QLatin1String("/address"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("payload"), QJsonObject{
                        {QStringLiteral("ShippingAddress"), QJsonObject{
                            {QStringLiteral("Name"), QStringLiteral("Marie Curie")},
                            {QStringLiteral("AddressLine1"), QStringLiteral("12 Rue des Fleurs")},
                            {QStringLiteral("City"), QStringLiteral("Paris")},
                            {QStringLiteral("PostalCode"), QStringLiteral("75001")},
                            {QStringLiteral("CountryCode"), QStringLiteral("FR")},
                        }},
                    }},
                }));
            }
            if (path.endsWith(QLatin1String("/buyerInfo"))) {
                return new FakeReply(req, 200, jsonBytes({{QStringLiteral("payload"), QJsonObject{}}}));
            }
            if (path.contains(QLatin1String("/orders/2026-01-01/orders/"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("order"), QJsonObject{
                        {QStringLiteral("recipient"), QJsonObject{
                            {QStringLiteral("deliveryAddress"), QJsonObject{
                                {QStringLiteral("phone"), QStringLiteral("+33612345678")},
                            }},
                        }},
                    }},
                }));
            }
        }
        if (host.contains(QLatin1String("cjdropshipping"))) {
            if (path.contains(QLatin1String("getAccessToken"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200}, {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonObject{
                        {QStringLiteral("accessToken"), QStringLiteral("cj-tok")},
                        {QStringLiteral("accessTokenExpiryDate"), QStringLiteral("2099-01-01T00:00:00Z")},
                    }},
                }));
            }
            if (path.contains(QLatin1String("/warehouse/list"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200}, {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonArray{
                        QJsonObject{{QStringLiteral("storageId"), QStringLiteral("WH-CN-1")},
                                    {QStringLiteral("countryCode"), QStringLiteral("CN")}},
                    }},
                }));
            }
            if (path.contains(QLatin1String("/privateInventory/order/list"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200}, {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonObject{{QStringLiteral("content"), QJsonArray{
                        QJsonObject{{QStringLiteral("orderCode"), QStringLiteral("SY-CN-1")},
                                    {QStringLiteral("storageId"), QStringLiteral("WH-CN-1")}},
                    }}}},
                }));
            }
            if (path.contains(QLatin1String("/privateInventory/outbound/product/query"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200}, {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonArray{
                        QJsonObject{{QStringLiteral("uid"), QStringLiteral("u-fr")},
                                    {QStringLiteral("stanProductId"), QStringLiteral("VID-FR-44")},
                                    {QStringLiteral("storageId"), QStringLiteral("WH-CN-1")},
                                    {QStringLiteral("availableQuantity"), 1}},
                    }},
                }));
            }
            if (path.contains(QLatin1String("/logistic/freightCalculate"))) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("code"), 200}, {QStringLiteral("result"), true},
                    {QStringLiteral("data"), QJsonArray{
                        QJsonObject{{QStringLiteral("logisticName"), QStringLiteral("Slow Post")},
                                    {QStringLiteral("logisticAging"), QStringLiteral("25-50")},
                                    {QStringLiteral("logisticPrice"), QStringLiteral("8.20")}},
                        QJsonObject{{QStringLiteral("logisticName"), QStringLiteral("CJPacket YT Ordinary")},
                                    {QStringLiteral("logisticAging"), QStringLiteral("7-13")},
                                    {QStringLiteral("logisticPrice"), QStringLiteral("9.10")}},
                    }},
                }));
            }
        }
        return new FakeReply(req, 404, {});
    });

    TableMarketplaceOrders::OrderRow row;
    row.marketplaceId       = AmazonFbmOrderFulfillmentMarketplace::ID;
    row.amazonMarketplaceId = QStringLiteral("A13V1IB3VIYZZH");
    row.amazonRegionKey     = QStringLiteral("eu");
    row.parentOrderSn       = QStringLiteral("402-1111111-2222222");
    row.orderSn             = QStringLiteral("ITEM-FR-1");
    row.targetOrderId       = row.parentOrderSn;
    row.sku                 = QStringLiteral("SKU-FR-44-FBM");
    row.quantity            = 1;

    AmazonFbmOrderFulfillmentMarketplace amz;
    amz.setNetworkAccessManagerForTests(&nam);
    amz.setCredentialAppForTests({});

    QList<OrderShipmentCandidate> candidates;
    QStringList errs;
    runCoroBlocking([&]() {
        return amz.buildShipmentCandidates(&settings, QDir(dir.path()), {row},
                                           &candidates, &errs, nullptr);
    });
    QVERIFY2(errs.isEmpty(), qPrintable(errs.join(QStringLiteral("; "))));
    QCOMPARE(candidates.size(), 1);
    // Picked the 7-13d option instead of the 25-50d cheaper option
    QCOMPARE(candidates[0].cjLogisticName, QStringLiteral("CJPacket YT Ordinary"));
    QCOMPARE(candidates[0].freightOptions.size(), 2);
    // Sent Own IOSS (iossType=2, iossNumber=IM2500099999), NOT CJ IOSS (3)
    QCOMPARE(candidates[0].payload.value(QStringLiteral("iossType")).toInt(), 2);
    QCOMPARE(candidates[0].payload.value(QStringLiteral("iossNumber")).toString(),
             QStringLiteral("IM2500099999"));
    QCOMPARE(candidates[0].payload.value(QStringLiteral("storageId")).toString(),
             QStringLiteral("WH-CN-1"));
    QCOMPARE(candidates[0].payload.value(QStringLiteral("payType")).toInt(), 3);
    // Phone recovered from Orders API v2026-01-01 fallback when v0 omitted Phone
    QCOMPARE(candidates[0].request.address.phone, QStringLiteral("+33612345678"));
    QCOMPARE(candidates[0].payload.value(QStringLiteral("shippingPhone")).toString(),
             QStringLiteral("+33612345678"));
}

void OrderFulfillmentTests::amazonFbmDeleteInCartAndCancelledUnlink()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QSettings settings(dir.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
    settings.setValue(CjSettingsSection::KEY_API_KEY, QStringLiteral("cj-key"));
    settings.sync();

    CjFulfillmentOrderStore store(QDir(dir.path()));
    store.setRecord({QStringLiteral("403-3448535-8656354"), QStringLiteral("SD-OLD"),
                     QStringLiteral("WH-1"), QStringLiteral("CN"),
                     QStringLiteral("CJPacket"), QStringLiteral("cj_inventory"), {}});
    QVERIFY(store.save());

    QString deletedOrderId;
    FakeNam nam([&](QNetworkAccessManager::Operation op, const QNetworkRequest &req, const QByteArray &) -> QNetworkReply * {
        const QString path = req.url().path();
        if (path.contains(QLatin1String("getAccessToken"))) {
            return new FakeReply(req, 200, jsonBytes({
                {QStringLiteral("code"), 200}, {QStringLiteral("result"), true},
                {QStringLiteral("data"), QJsonObject{
                    {QStringLiteral("accessToken"), QStringLiteral("cj-tok")},
                    {QStringLiteral("accessTokenExpiryDate"), QStringLiteral("2099-01-01T00:00:00Z")},
                }},
            }));
        }
        if (path.contains(QLatin1String("getOrderDetail"))) {
            return new FakeReply(req, 200, jsonBytes({
                {QStringLiteral("code"), 200}, {QStringLiteral("result"), true},
                {QStringLiteral("data"), QJsonObject{
                    {QStringLiteral("orderId"), QStringLiteral("2612231344270655100")},
                    {QStringLiteral("orderNum"), QStringLiteral("403-3448535-8656354")},
                    {QStringLiteral("orderStatus"), QStringLiteral("IN_CART")},
                }},
            }));
        }
        if (op == QNetworkAccessManager::DeleteOperation && path.contains(QLatin1String("deleteOrder"))) {
            deletedOrderId = QUrlQuery(req.url()).queryItemValue(QStringLiteral("orderId"));
            return new FakeReply(req, 200, jsonBytes({
                {QStringLiteral("code"), 200}, {QStringLiteral("result"), true},
                {QStringLiteral("data"), QStringLiteral("ok")},
            }));
        }
        return new FakeReply(req, 404, {});
    });

    AmazonFbmOrderFulfillmentMarketplace amz;
    amz.setNetworkAccessManagerForTests(&nam);
    amz.setCredentialAppForTests({});

    bool ok = false;
    QString msg;
    runCoroBlocking([&]() {
        return amz.deleteUnpaidCjOrder(&settings, QDir(dir.path()),
                                       QStringLiteral("403-3448535-8656354"),
                                       QStringLiteral("SD-OLD"), &ok, &msg);
    });
    QVERIFY2(ok, qPrintable(msg));
    QCOMPARE(deletedOrderId, QStringLiteral("2612231344270655100"));

    CjFulfillmentOrderStore reloaded(QDir(dir.path()));
    QVERIFY(reloaded.load());
    QVERIFY(!reloaded.contains(QStringLiteral("403-3448535-8656354")));
}

void OrderFulfillmentTests::amazonFbmCrossContinentInventorySync()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QSettings settings(dir.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
    settings.setValue(QStringLiteral("AmazonApi/lwaClientId"), QStringLiteral("cid"));
    settings.setValue(QStringLiteral("AmazonApi/lwaClientSecret"), QStringLiteral("csec"));
    settings.setValue(QStringLiteral("AmazonApi/eu/lwaRefreshToken"), QStringLiteral("rt-eu"));
    settings.setValue(QStringLiteral("AmazonApi/eu/sellerId"), QStringLiteral("SELLER_EU"));
    settings.setValue(QStringLiteral("AmazonApi/na/lwaRefreshToken"), QStringLiteral("rt-na"));
    settings.setValue(QStringLiteral("AmazonApi/na/sellerId"), QStringLiteral("SELLER_NA"));
    settings.setValue(QStringLiteral("AmazonApi/jp/lwaRefreshToken"), QStringLiteral("rt-jp"));
    settings.setValue(QStringLiteral("AmazonApi/jp/sellerId"), QStringLiteral("SELLER_JP"));
    settings.sync();

    QStringList patchedMarketplaces;
    QList<int> patchedQtys;
    bool euTouched = false;

    FakeNam nam([&](QNetworkAccessManager::Operation op, const QNetworkRequest &req, const QByteArray &body) -> QNetworkReply * {
        const QString host = req.url().host();
        const QString path = req.url().path();
        if (host == QLatin1String("api.amazon.com")) {
            return new FakeReply(req, 200, jsonBytes({
                {QStringLiteral("access_token"), QStringLiteral("lwa-tok")},
                {QStringLiteral("expires_in"), 3600},
            }));
        }
        if (host.contains(QLatin1String("sellingpartnerapi-eu"))) {
            euTouched = true;
            return new FakeReply(req, 500, {});
        }
        const QString mpId = QUrlQuery(req.url()).queryItemValue(QStringLiteral("marketplaceIds"));
        const QString verb = req.attribute(QNetworkRequest::CustomVerbAttribute).toString();
        const bool isPatch = (verb == QLatin1String("PATCH")) || (op == QNetworkAccessManager::CustomOperation && !body.isEmpty());

        if (!isPatch && path.contains(QLatin1String("/listings/2021-08-01/items/"))) {
            // Listed with qty=1 on US and JP; not listed on CA/MX
            if (mpId == QLatin1String("ATVPDKIKX0DER") || mpId == QLatin1String("A1VC38T7YXB528")) {
                return new FakeReply(req, 200, jsonBytes({
                    {QStringLiteral("sku"), QStringLiteral("CJNS2734151-BLACK-LONG-37-FBM")},
                    {QStringLiteral("summaries"), QJsonArray{
                        QJsonObject{{QStringLiteral("marketplaceId"), mpId},
                                    {QStringLiteral("productType"), QStringLiteral("BOOT")}},
                    }},
                    {QStringLiteral("attributes"), QJsonObject{
                        {QStringLiteral("fulfillment_availability"), QJsonArray{
                            QJsonObject{{QStringLiteral("fulfillment_channel_code"), QStringLiteral("DEFAULT")},
                                        {QStringLiteral("quantity"), 1}},
                        }},
                    }},
                }));
            }
            return new FakeReply(req, 404, jsonBytes({{QStringLiteral("errors"), QJsonArray{}}}));
        }

        if (isPatch && path.contains(QLatin1String("/listings/2021-08-01/items/"))) {
            patchedMarketplaces << mpId;
            const QJsonObject sent = QJsonDocument::fromJson(body).object();
            const QJsonArray patches = sent.value(QStringLiteral("patches")).toArray();
            if (!patches.isEmpty()) {
                const QJsonArray valArr = patches[0].toObject().value(QStringLiteral("value")).toArray();
                if (!valArr.isEmpty())
                    patchedQtys << valArr[0].toObject().value(QStringLiteral("quantity")).toInt(-1);
            }
            return new FakeReply(req, 200, jsonBytes({
                {QStringLiteral("status"), QStringLiteral("ACCEPTED")},
                {QStringLiteral("submissionId"), QStringLiteral("SUB-1")},
            }));
        }
        return new FakeReply(req, 404, {});
    });

    AmazonFbmOrderFulfillmentMarketplace amz;
    amz.setNetworkAccessManagerForTests(&nam);
    amz.setCredentialAppForTests({});

    OrderShipmentCandidate cand;
    cand.marketplaceOrderId = QStringLiteral("403-3448535-8656354");
    cand.amazonRegionKey    = QStringLiteral("eu");
    cand.remainingCjStockBySku.insert(QStringLiteral("CJNS2734151-BLACK-LONG-37-FBM"), 0);

    const auto updates = AmazonFbmOrderFulfillmentMarketplace::collectCrossRegionFbmUpdates({cand});
    QCOMPARE(updates.size(), 1);
    QCOMPARE(updates[0].fbmSku, QStringLiteral("CJNS2734151-BLACK-LONG-37-FBM"));
    QCOMPARE(updates[0].originRegionKey, QStringLiteral("eu"));
    QCOMPARE(updates[0].newQuantity, 0);

    const QStringList otherNames = amz.otherConfiguredContinentNames(&settings, QStringLiteral("eu"));
    QVERIFY(otherNames.contains(QStringLiteral("America (NA)")));
    QVERIFY(otherNames.contains(QStringLiteral("Japan (JP)")));
    QVERIFY(!otherNames.contains(QStringLiteral("Europe (EU)")));

    int updated = 0, failed = 0;
    runCoroBlocking([&]() {
        return amz.updateFbmInventoryInOtherContinents(&settings, QDir(dir.path()), updates,
                                                       &updated, &failed, nullptr);
    });
    QVERIFY(!euTouched);
    QCOMPARE(failed, 0);
    QCOMPARE(updated, 2);
    QVERIFY(patchedMarketplaces.contains(QStringLiteral("ATVPDKIKX0DER")));
    QVERIFY(patchedMarketplaces.contains(QStringLiteral("A1VC38T7YXB528")));
    QCOMPARE(patchedQtys, QList<int>({0, 0}));
}

void OrderFulfillmentTests::paneMarketplacesBottomListAndDynamicButtons()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    WorkingDirectoryManager::instance()->setWorkingDir(dir.path());

    PaneMarketplaces pane;
    auto *listView = pane.findChild<QListView *>(QStringLiteral("listViewOrderMarketplaces"));
    auto *tableView = pane.findChild<QTableView *>(QStringLiteral("tableViewOrders"));
    auto *btnShip = pane.findChild<QPushButton *>(QStringLiteral("buttonShipByAmz"));
    auto *btnLoad = pane.findChild<QPushButton *>(QStringLiteral("buttonLoadOrders"));
    QVERIFY(listView != nullptr);
    QVERIFY(tableView != nullptr);
    QVERIFY(btnShip != nullptr);
    QVERIFY(btnLoad != nullptr);

    QVERIFY(listView->model() != nullptr);
    QCOMPARE(listView->model()->rowCount(), 2);
    QCOMPARE(listView->model()->index(0, 0).data().toString(), QStringLiteral("Temu"));
    QCOMPARE(listView->model()->index(1, 0).data().toString(), QStringLiteral("Amazon"));

    // Row 0 (Temu) is selected by default
    QCOMPARE(btnShip->text(), QStringLiteral("Ship orders by Amz"));
    QCOMPARE(btnLoad->text(), QStringLiteral("Load"));

    // Populate simulated loaded orders for both marketplaces and verify "(N)" badges
    TableMarketplaceOrders::OrderRow temuRow;
    temuRow.marketplaceId = QStringLiteral("temu_FR_Main");
    temuRow.parentOrderSn = QStringLiteral("PO-1");
    temuRow.orderSn       = QStringLiteral("ITEM-1");
    temuRow.targetOrderId = QStringLiteral("ITEM-1");

    TableMarketplaceOrders::OrderRow amzRow1;
    amzRow1.marketplaceId = AmazonFbmOrderFulfillmentMarketplace::ID;
    amzRow1.parentOrderSn = QStringLiteral("114-1111111-1111111");
    amzRow1.orderSn       = QStringLiteral("OI-1");
    amzRow1.targetOrderId = amzRow1.parentOrderSn;
    TableMarketplaceOrders::OrderRow amzRow2 = amzRow1;
    amzRow2.parentOrderSn = QStringLiteral("114-2222222-2222222");
    amzRow2.orderSn       = QStringLiteral("OI-2");
    amzRow2.targetOrderId = amzRow2.parentOrderSn;

    pane.m_ordersByMarketplaceId.insert(TemuOrderFulfillmentMarketplace::ID, {temuRow});
    pane.m_ordersByMarketplaceId.insert(AmazonFbmOrderFulfillmentMarketplace::ID, {amzRow1, amzRow2});
    pane.m_loadedOrderMarketplaces.insert(TemuOrderFulfillmentMarketplace::ID);
    pane.m_loadedOrderMarketplaces.insert(AmazonFbmOrderFulfillmentMarketplace::ID);
    pane._refreshOrderMarketplaceLabels();
    pane._onSelectedOrderMarketplaceChanged();

    QCOMPARE(listView->model()->index(0, 0).data().toString(), QStringLiteral("Temu (1)"));
    QCOMPARE(listView->model()->index(1, 0).data().toString(), QStringLiteral("Amazon (2)"));
    QCOMPARE(tableView->model()->rowCount(), 1);

    // Switch selection to Amazon -> Ship button changes to CJ, Load stays "Load", table shows 2 rows
    listView->setCurrentIndex(listView->model()->index(1, 0));
    QCOMPARE(btnShip->text(), QStringLiteral("Ship orders by CJ"));
    QCOMPARE(btnLoad->text(), QStringLiteral("Load"));
    QCOMPARE(tableView->model()->rowCount(), 2);

    // Switch back to Temu -> Ship button switches back to Amz, table shows 1 row
    listView->setCurrentIndex(listView->model()->index(0, 0));
    QCOMPARE(btnShip->text(), QStringLiteral("Ship orders by Amz"));
    QCOMPARE(tableView->model()->rowCount(), 1);
}

QTEST_MAIN(OrderFulfillmentTests)
#include "tst_orderfulfillment.moc"
