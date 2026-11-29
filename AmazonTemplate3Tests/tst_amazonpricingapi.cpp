#include "apis/AmazonPricingApi.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTimer>
#include <QUrlQuery>
#include <QtTest>

namespace {
class PricingApiFakeReply : public QNetworkReply {
  public:
    using QNetworkReply::setRawHeader;
    PricingApiFakeReply(const QNetworkRequest &req, int status, QByteArray body, QObject *parent)
        : QNetworkReply(parent), m_body(std::move(body)) {
        setRequest(req);
        setUrl(req.url());
        open(QIODevice::ReadOnly);
        QTimer::singleShot(0, this, [this, status] {
            setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
            if (status != 200)
                setError(QNetworkReply::ContentAccessDenied, QStringLiteral("HTTP %1").arg(status));
            setFinished(true);
            emit readyRead();
            emit finished();
        });
    }
    void abort() override {}
    qint64 bytesAvailable() const override { return m_body.size() - m_offset + QNetworkReply::bytesAvailable(); }

  protected:
    qint64 readData(char *data, qint64 size) override {
        const auto n = qMin(size, qint64(m_body.size() - m_offset));
        if (n <= 0)
            return -1;
        memcpy(data, m_body.constData() + m_offset, n);
        m_offset += n;
        return n;
    }

  private:
    QByteArray m_body;
    qint64 m_offset = 0;
};

class BatchPricingNetwork : public QNetworkAccessManager {
  public:
    int batchCalls = 0;
    int singleCalls = 0;
    bool failFirstBatchWith429 = false;
    bool failBatchWith400 = false;
    bool paginateFirstBatch = false;

  protected:
    QNetworkReply *createRequest(Operation, const QNetworkRequest &request, QIODevice *) override {
        const QString path = request.url().path();
        const QUrlQuery q(request.url());
        if (path.contains("token"))
            return new PricingApiFakeReply(request, 200, R"({"access_token":"tok","expires_in":3600})", this);

        const auto makeItem = [](const QString &sku, double frPrice, double dePrice) {
            QJsonArray summaries, offers;
            if (frPrice > 0) {
                summaries.append(QJsonObject{{"marketplaceId", "A13V1IB3VIYZZH"}, {"productType", "SHOES"}});
                offers.append(QJsonObject{{"marketplaceId", "A13V1IB3VIYZZH"},
                                          {"offerType", "B2C"},
                                          {"price", QJsonObject{{"amount", QString::number(frPrice, 'f', 2)}}}});
            }
            if (dePrice > 0) {
                summaries.append(QJsonObject{{"marketplaceId", "A1PA6795UKMFR9"}, {"productType", "SHOES"}});
                offers.append(QJsonObject{{"marketplaceId", "A1PA6795UKMFR9"},
                                          {"offerType", "B2C"},
                                          {"price", QJsonObject{{"amount", QString::number(dePrice, 'f', 2)}}}});
            }
            return QJsonObject{{"sku", sku}, {"summaries", summaries}, {"offers", offers}};
        };

        if (path.endsWith("/items/seller-eu")) {
            ++batchCalls;
            if (failFirstBatchWith429 && batchCalls == 1) {
                auto *r = new PricingApiFakeReply(request, 429, R"({"errors":[{"code":"QuotaExceeded"}]})", this);
                r->setRawHeader("x-amzn-RateLimit-Limit", "5.0");
                return r;
            }
            if (failBatchWith400) {
                return new PricingApiFakeReply(request, 400, R"({"errors":[{"code":"InvalidInput"}]})", this);
            }
            const QStringList ids = q.queryItemValue("identifiers", QUrl::FullyDecoded).split(',', Qt::SkipEmptyParts);
            const QString pageToken = q.queryItemValue("pageToken");
            QJsonArray items;
            QJsonObject resp;
            if (paginateFirstBatch && pageToken.isEmpty() && ids.size() > 1) {
                items.append(makeItem(ids.first(), 19.99, 21.50));
                resp["items"] = items;
                resp["pagination"] = QJsonObject{{"nextToken", "page-2"}};
            } else if (paginateFirstBatch && pageToken == "page-2") {
                for (int i = 1; i < ids.size(); ++i)
                    if (ids[i] != "ABSENT")
                        items.append(makeItem(ids[i], -1.0, 29.99));
                resp["items"] = items;
            } else {
                for (const QString &sku : ids)
                    if (sku != "ABSENT")
                        items.append(makeItem(sku, 15.00, 16.00));
                resp["items"] = items;
            }
            auto *r = new PricingApiFakeReply(request, 200, QJsonDocument(resp).toJson(QJsonDocument::Compact), this);
            r->setRawHeader("x-amzn-RateLimit-Limit", "5.0");
            return r;
        }

        // Single getListingsItem: /listings/2021-08-01/items/seller-eu/<sku>
        ++singleCalls;
        const QString mp = q.queryItemValue("marketplaceIds");
        const QString sku = QUrl::fromPercentEncoding(path.section('/', -1).toUtf8());
        if (sku == "ABSENT")
            return new PricingApiFakeReply(request, 404, "{}", this);
        const double price = (mp == "A13V1IB3VIYZZH") ? 33.33 : 44.44;
        const QJsonObject body = makeItem(sku, mp == "A13V1IB3VIYZZH" ? price : -1.0,
                                          mp == "A1PA6795UKMFR9" ? price : -1.0);
        auto *r = new PricingApiFakeReply(request, 200, QJsonDocument(body).toJson(QJsonDocument::Compact), this);
        r->setRawHeader("x-amzn-RateLimit-Limit", "5.0");
        return r;
    }
};
} // namespace

class AmazonPricingApiTests : public QObject {
    Q_OBJECT
  private slots:
    void currentPriceOnly_data();
    void currentPriceOnly();
    void productTypeMatchesMarketplace();
    void regularPricePreservesOtherOfferFields();
    void filterItemForMarketplaceIsolatesEachStore();
    void batchFetchHandlesPaginationCommaSkus429AndFallback();
};

void AmazonPricingApiTests::currentPriceOnly_data() {
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<double>("expected");
    QTest::newRow("reference-price-is-not-current")
        << QByteArray(R"({"attributes":{"list_price":[{"value":49.99}]}})") << -1.0;
    QTest::newRow("nested-offer-before-reference")
        << QByteArray(
               R"({"offers":[{"marketplaceId":"FR","price":{"listingPrice":{"amount":19.95}}}],"attributes":{"list_price":[{"value":49.99}]}})")
        << 19.95;
    QTest::newRow("direct-offer")
        << QByteArray(R"({"offers":[{"marketplaceId":"FR","listingPrice":{"amount":12.50}}]})") << 12.5;
    QTest::newRow("standard-listings-offer")
        << QByteArray(
               R"({"offers":[{"marketplaceId":"FR","offerType":"B2C","price":{"amount":18.5,"currency":"EUR"}}]})")
        << 18.5;
    QTest::newRow("string-amount-listings-offer")
        << QByteArray(
               R"({"offers":[{"marketplaceId":"FR","offerType":"B2C","price":{"amount":"14.74","currencyCode":"EUR"}}]})")
        << 14.74;
    QTest::newRow("string-amount-nested-listing-price")
        << QByteArray(
               R"({"offers":[{"marketplaceId":"FR","price":{"listingPrice":{"amount":"28.54"}}}]})")
        << 28.54;
    QTest::newRow("b2b-is-not-b2c")
        << QByteArray(
               R"({"offers":[{"marketplaceId":"FR","offerType":"B2B","price":{"amount":10}}],"attributes":{"purchasable_offer":[{"marketplace_id":"FR","audience":"B2B","our_price":[{"schedule":[{"value_with_tax":9}]}]}],"list_price":[{"value":99}]}})")
        << -1.0;
    QTest::newRow("explicit-seller-price")
        << QByteArray(
               R"({"attributes":{"purchasable_offer":[{"marketplace_id":"FR","our_price":[{"schedule":[{"value_with_tax":24.99}]}]}],"list_price":[{"value":99}]}})")
        << 24.99;
    QTest::newRow("other-marketplace-price-is-not-current")
        << QByteArray(
               R"({"offers":[{"marketplaceId":"DE","listingPrice":{"amount":12}}],"attributes":{"purchasable_offer":[{"marketplace_id":"DE","our_price":[{"schedule":[{"value_with_tax":20}]}]}],"list_price":[{"value":99}]}})")
        << -1.0;
    QTest::newRow("discount-alone-is-not-regular-price")
        << QByteArray(
               R"({"attributes":{"purchasable_offer":[{"marketplace_id":"FR","discounted_price":[{"schedule":[{"value_with_tax":10}]}]}]}})")
        << -1.0;
    QTest::newRow("invalid-json") << QByteArray("not json") << -1.0;
    QTest::newRow("empty-document") << QByteArray("{}") << -1.0;
}

void AmazonPricingApiTests::currentPriceOnly() {
    QFETCH(QByteArray, body);
    QFETCH(double, expected);
    QCOMPARE(AmazonPricingApi::parseListingPrice(body, "FR"), expected);
}

void AmazonPricingApiTests::productTypeMatchesMarketplace() {
    QString productType = "stale";
    const QByteArray body =
        R"({"summaries":[{"marketplaceId":"DE","productType":"SHIRT"},{"marketplaceId":"FR","productType":"DRESS"}],"attributes":{"list_price":[{"value":99}]}})";
    QCOMPARE(AmazonPricingApi::parseListingPrice(body, "FR", &productType), -1.0);
    QCOMPARE(productType, QString("DRESS"));
    AmazonPricingApi::parseListingPrice(body, "US", &productType);
    QVERIFY(productType.isEmpty());
}

void AmazonPricingApiTests::regularPricePreservesOtherOfferFields() {
    const QJsonObject discounts{{"schedule", QJsonArray{QJsonObject{{"value_with_tax", 12},
                                                                    {"start_at", "2026-09-01T00:00:00Z"},
                                                                    {"end_at", "2026-09-30T00:00:00Z"}}}}};
    const QJsonObject regular{
        {"marketplace_id", "FR"},
        {"currency", "EUR"},
        {"audience", "ALL"},
        {"our_price", QJsonArray{QJsonObject{{"schedule", QJsonArray{QJsonObject{{"value_with_tax", 20}}}}}}},
        {"discounted_price", QJsonArray{discounts}},
        {"minimum_seller_allowed_price", QJsonArray{QJsonObject{{"value", 10}}}},
        {"maximum_seller_allowed_price", QJsonArray{QJsonObject{{"value", 100}}}}};
    QJsonObject business = regular;
    business["audience"] = "B2B";
    const QJsonArray original{regular, business};
    QString error;
    const auto result = AmazonPricingApi::priceOffers("FR", "EUR", 24.999, original, &error);
    QVERIFY(error.isEmpty());
    QCOMPARE(result.size(), 2);
    QCOMPARE(result[1], original[1]);
    auto after = result[0].toObject();
    QCOMPARE(after.value("our_price")
                 .toArray()[0]
                 .toObject()
                 .value("schedule")
                 .toArray()[0]
                 .toObject()
                 .value("value_with_tax")
                 .toDouble(),
             25.0);
    after.remove("our_price");
    auto before = regular;
    before.remove("our_price");
    QCOMPARE(after, before);
    QVERIFY(AmazonPricingApi::priceOffers("FR", "USD", 25, original, &error).isEmpty());
    QVERIFY(!error.isEmpty());
    QVERIFY(AmazonPricingApi::priceOffers("US", "USD", 25, original, &error).isEmpty());
    QVERIFY(AmazonPricingApi::priceOffers("FR", "EUR", -1, original, &error).isEmpty());
}

void AmazonPricingApiTests::filterItemForMarketplaceIsolatesEachStore() {
    const QJsonObject multi{
        {"sku", "MULTI-1"},
        {"summaries",
         QJsonArray{QJsonObject{{"marketplaceId", "A13V1IB3VIYZZH"}, {"itemName", "FR Title"}, {"productType", "SHOES"}},
                    QJsonObject{{"marketplaceId", "A1PA6795UKMFR9"}, {"itemName", "DE Title"}, {"productType", "SHOES"}}}},
        {"offers",
         QJsonArray{QJsonObject{{"marketplaceId", "A13V1IB3VIYZZH"}, {"price", QJsonObject{{"amount", "19.99"}}}},
                    QJsonObject{{"marketplaceId", "A1PA6795UKMFR9"}, {"price", QJsonObject{{"amount", "22.50"}}}}}},
        {"attributes",
         QJsonObject{
             {"brand", QJsonArray{QJsonObject{{"marketplace_id", "A13V1IB3VIYZZH"}, {"value", "BrandFR"}},
                                  QJsonObject{{"marketplace_id", "A1PA6795UKMFR9"}, {"value", "BrandDE"}}}}}}};
    bool frExists = false, deExists = false, ukExists = true;
    const QJsonObject frBody = AmazonPricingApi::filterItemForMarketplace(multi, "A13V1IB3VIYZZH", &frExists);
    const QJsonObject deBody = AmazonPricingApi::filterItemForMarketplace(multi, "A1PA6795UKMFR9", &deExists);
    const QJsonObject ukBody = AmazonPricingApi::filterItemForMarketplace(multi, "A1F83G8C2ARO7P", &ukExists);
    QVERIFY(frExists);
    QVERIFY(deExists);
    QVERIFY(!ukExists);
    QVERIFY(ukBody.isEmpty());
    QCOMPARE(AmazonPricingApi::parseListingPrice(QJsonDocument(frBody).toJson(QJsonDocument::Compact), "A13V1IB3VIYZZH"), 19.99);
    QCOMPARE(AmazonPricingApi::parseListingPrice(QJsonDocument(deBody).toJson(QJsonDocument::Compact), "A1PA6795UKMFR9"), 22.50);
    QCOMPARE(frBody.value("summaries").toArray().size(), 1);
    QCOMPARE(deBody.value("offers").toArray().size(), 1);
}

void AmazonPricingApiTests::batchFetchHandlesPaginationCommaSkus429AndFallback() {
    const QStringList mps{"A13V1IB3VIYZZH", "A1PA6795UKMFR9"};

    // 1. 429 retry + pagination + comma-SKU single fallback + absent SKU detection
    {
        BatchPricingNetwork net;
        net.failFirstBatchWith429 = true;
        net.paginateFirstBatch = true;
        AmazonPricingApi api("client", "secret", "eu-tok", "na-tok", "seller-eu", "seller-na");
        api.setNetworkAccessManager(&net);
        api.setMinIntervalMsForTests(0);

        QHash<QString, QHash<QString, AmazonPricingApi::BatchListingResult>> results;
        bool done = false;
        auto task = api.fetchListingsBatch(mps, {"SKU-1", "DE-ONLY", "ABSENT", "SKU,COMMA"}, &results)
                        .then([&] { done = true; });
        QTRY_VERIFY_WITH_TIMEOUT(done, 2000);
        // 1st call -> 429, 2nd call -> page 1, 3rd call -> page 2
        QCOMPARE(net.batchCalls, 3);
        // Comma SKU fetched individually across 2 marketplaces
        QCOMPARE(net.singleCalls, 2);
        QVERIFY(results["SKU-1"]["A13V1IB3VIYZZH"].exists);
        QCOMPARE(results["SKU-1"]["A13V1IB3VIYZZH"].price, 19.99);
        QCOMPARE(results["SKU-1"]["A1PA6795UKMFR9"].price, 21.50);
        QVERIFY(!results["DE-ONLY"]["A13V1IB3VIYZZH"].exists);
        QVERIFY(results["DE-ONLY"]["A1PA6795UKMFR9"].exists);
        QCOMPARE(results["DE-ONLY"]["A1PA6795UKMFR9"].price, 29.99);
        QVERIFY(!results["ABSENT"]["A13V1IB3VIYZZH"].exists);
        QVERIFY(!results["ABSENT"]["A1PA6795UKMFR9"].exists);
        QVERIFY(results["SKU,COMMA"]["A13V1IB3VIYZZH"].exists);
        QCOMPARE(results["SKU,COMMA"]["A13V1IB3VIYZZH"].price, 33.33);
        QCOMPARE(results["SKU,COMMA"]["A1PA6795UKMFR9"].price, 44.44);
    }

    // 2. HTTP 400 on batch automatically falls back to individual getListingsItem (no dropped prices)
    {
        BatchPricingNetwork net;
        net.failBatchWith400 = true;
        AmazonPricingApi api("client", "secret", "eu-tok", "na-tok", "seller-eu", "seller-na");
        api.setNetworkAccessManager(&net);
        api.setMinIntervalMsForTests(0);

        QHash<QString, QHash<QString, AmazonPricingApi::BatchListingResult>> results;
        bool done = false;
        auto task = api.fetchListingsBatch(mps, {"SKU-A", "SKU-B"}, &results).then([&] { done = true; });
        QTRY_VERIFY_WITH_TIMEOUT(done, 2000);
        QCOMPARE(net.batchCalls, 1);
        QCOMPARE(net.singleCalls, 4);
        QCOMPARE(results["SKU-A"]["A13V1IB3VIYZZH"].price, 33.33);
        QCOMPARE(results["SKU-B"]["A1PA6795UKMFR9"].price, 44.44);
    }
}

QTEST_GUILESS_MAIN(AmazonPricingApiTests)
#include "tst_amazonpricingapi.moc"
