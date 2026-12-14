#pragma GCC optimize("O1")
#include "apis/AmazonCatalogApi.h"
#include "apis/AmazonInventoryApi.h"
#include "apis/AmazonPricingApi.h"
#include "apis/ReadRequestControl.h"
#include "gui/panes/PricingProgressDialog.h"
#include "pricing/AmazonPricingRepository.h"
#include <QFile>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QTemporaryDir>
#include <QTimeZone>
#include <QUrlQuery>
#include <QtTest>

class FakeReply : public QNetworkReply {
  public:
    FakeReply(const QNetworkRequest &request, QByteArray body, bool stall, QObject *parent)
        : QNetworkReply(parent), m_body(std::move(body)) {
        setRequest(request);
        setUrl(request.url());
        open(QIODevice::ReadOnly);
        if (!stall)
            QTimer::singleShot(0, this, [this] {
                setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
                setFinished(true);
                emit readyRead();
                emit finished();
            });
    }
    void abort() override {
        if (isFinished())
            return;
        setError(QNetworkReply::OperationCanceledError, "Cancelled or timed out");
        setFinished(true);
        emit errorOccurred(error());
        emit finished();
    }
    qint64 bytesAvailable() const override {
        return m_body.size() - m_offset + QNetworkReply::bytesAvailable();
    }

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
class FakeNetwork : public QNetworkAccessManager {
  public:
    int tokens = 0, sales = 0, inventory = 0;
    bool stallSales = false;

  protected:
    QNetworkReply *createRequest(Operation, const QNetworkRequest &request, QIODevice *) override {
        const auto path = request.url().path();
        QByteArray body;
        if (path.contains("token")) {
            ++tokens;
            body = R"({"access_token":"offline-token","expires_in":3600})";
        } else if (path.contains("orderMetrics")) {
            ++sales;
            body = R"({"payload":[{"unitCount":3}]})";
        } else if (path.contains("summaries")) {
            ++inventory;
            QJsonArray rows;
            const auto skus = QUrlQuery(request.url()).queryItemValue("sellerSkus").split(',');
            for (const auto &sku : skus)
                rows.append(QJsonObject{{"sellerSku", sku},
                                        {"inventoryDetails", QJsonObject{{"fulfillableQuantity", 7}}}});
            body =
                QJsonDocument(QJsonObject{{"payload", QJsonObject{{"inventorySummaries", rows}}}}).toJson();
        } else
            qFatal("Unexpected request in offline test");
        return new FakeReply(request, body, stallSales && path.contains("orderMetrics"), this);
    }
};
class PricingNetwork : public QNetworkAccessManager {
  public:
    int reads = 0, patches = 0;
    std::function<void()> onPatch;
    QStringList *log = nullptr;
    bool loggedBeforePatch = true;

  protected:
    QNetworkReply *createRequest(Operation, const QNetworkRequest &request, QIODevice *) override {
        const auto path = request.url().path();
        const QString market = QUrlQuery(request.url()).queryItemValue("marketplaceIds");
        QByteArray body;
        if (path.contains("token"))
            body = R"({"access_token":"offline-token","expires_in":3600})";
        else if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "PATCH") {
            ++patches;
            loggedBeforePatch = loggedBeforePatch && log && log->join('\n').contains("SUBMITTING") &&
                                log->join('\n').contains(market);
            body = path.endsWith("FAIL")
                       ? R"({"status":"INVALID","issues":[{"message":"Fixture rejection"}]})"
                       : R"({"status":"ACCEPTED"})";
            if (onPatch)
                onPatch();
        } else if (path.contains("/listings/")) {
            ++reads;
            const double price = path.endsWith("CHANGED") ? 42 : 20;
            const QJsonArray schedule{QJsonObject{{"value_with_tax", price}}};
            const QJsonArray ourPrice{QJsonObject{{"schedule", schedule}}};
            const QJsonArray offers{QJsonObject{{"marketplace_id", market},
                                                {"currency", market == "ATVPDKIKX0DER" ? "USD" : "EUR"},
                                                {"our_price", ourPrice}}};
            body = QJsonDocument(
                       QJsonObject{
                           {"summaries",
                            QJsonArray{QJsonObject{{"marketplaceId", market}, {"productType", "SHOES"}}}},
                           {"offers", QJsonArray{QJsonObject{{"marketplaceId", market},
                                                             {"price", QJsonObject{{"amount", price}}}}}},
                           {"attributes", QJsonObject{{"purchasable_offer",
                                                       path.endsWith("NOOFFER") ? QJsonArray{} : offers}}}})
                       .toJson();
        } else
            qFatal("Unexpected request in offline pricing update test");
        return new FakeReply(request, body, false, this);
    }
};
class PricingRetrievalTests : public QObject {
    Q_OBJECT
  private slots:
    void init() { AmazonInventoryApi::resetSalesRequestGateForTests(0); }
    void cleanup() { AmazonInventoryApi::resetSalesRequestGateForTests(2100); }
    void updateAuditIncludesBeforeAfterAndEveryOutcome();
    void updateCancellation_data();
    void updateCancellation();
    void updateDialogRetainsCancellationLog();
    void reusesAuthenticationAndReportsSalesProgress();
    void batchedListingsAndBulkSalesReportsForLargeCatalog();
    void bulkSalesReportFailureLeavesSalesUnknown();
    void salesGateRecoversRateLimitAndIsolatesRegions();
    void cancelAbortsSalesAndKeepsUnknown();
    void readHasHardDeadline();
    void dialogKeepsLogUntilCancellationCompletes();
    void middleEastSharesEuCredentialsWithIsolatedFbaPool();
};
void PricingRetrievalTests::reusesAuthenticationAndReportsSalesProgress() {
    QTemporaryDir dir;
    FakeNetwork network;
    int clients = 0;
    AmazonPricingRepository repository(QDir(dir.path()), {"client", "secret", "eu-token", {}, "seller", {}},
                                       [&](const Pricing::Market &market) {
                                           ++clients;
                                           auto api = std::make_shared<AmazonInventoryApi>(
                                               "client", "secret", "eu-token", "seller", market.id);
                                           api->setNetworkAccessManager(&network);
                                           return api;
                                       });
    const QString fr = "A13V1IB3VIYZZH";
    const auto now = QDateTime::currentSecsSinceEpoch();
    QJsonArray listings;
    for (const QString sku : {QString("A"), QString("B")}) {
        listings.append(QJsonObject{{"sku", sku}});
        const QJsonObject body{
            {"summaries", QJsonArray{QJsonObject{{"marketplaceId", fr}, {"itemName", "Titre"}}}},
            {"offers",
             QJsonArray{QJsonObject{{"marketplaceId", fr}, {"price", QJsonObject{{"amount", 20}}}}}}};
        QVERIFY(repository.cache().write(
            "listing", AmazonDataCache::listingKey(fr, sku),
            {{"sku", sku}, {"marketplace", fr}, {"exists", true}, {"body", body}}, now));
    }
    QVERIFY(repository.cache().write("discovery", fr, {{"listings", listings}}, now));
    const QList<Pricing::Market> markets{{fr, "FR", "EUR", "Europe", 1, true}};
    QStringList phases;
    int maxSales = 0;
    auto cancelled = std::make_shared<bool>(false);
    auto progress = [&](const QString &phase, int done, int total, const QString &) {
        phases << phase;
        if (phase == "90-day sales") {
            QCOMPARE(total, 2);
            maxSales = qMax(maxSales, done);
        }
    };
    QList<Pricing::Row> updates;
    bool done = false;
    auto task = repository
                    .retrieve(
                        markets, {}, cancelled, [](const QString &) {},
                        [&](const auto &row) { updates << row; }, progress)
                    .then([&] { done = true; });
    QTRY_VERIFY_WITH_TIMEOUT(done, 2000);
    QCOMPARE(clients, 1);
    QCOMPARE(network.tokens, 1);
    QCOMPARE(network.sales, 2);
    QCOMPARE(network.inventory, 1);
    QCOMPARE(maxSales, 2);
    QVERIFY(phases.contains("Inventory"));
    QCOMPARE(updates.last().sales90, 3);
    QCOMPARE(updates.last().available, 7);
    // A second retrieval uses saved observations instead of reauthenticating or repeating reads.
    done = false;
    auto second = repository.retrieve(
                                markets, {}, cancelled, [](const QString &) {}, [](const auto &) {})
                      .then([&] { done = true; });
    QTRY_VERIFY_WITH_TIMEOUT(done, 2000);
    QCOMPARE(network.tokens, 1);
    QCOMPARE(network.sales, 2);
    QCOMPARE(network.inventory, 1);
}

class BulkRetrievalNetwork : public QNetworkAccessManager {
  public:
    int batchListingCalls = 0;
    int singleListingCalls = 0;
    int reportCreates = 0;
    int orderMetricCalls = 0;
    QStringList inventoryHostsAndSkus;
    bool failSecondReport = false;
    QByteArray euSalesTsv;
    QByteArray naSalesTsv;

  protected:
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &request, QIODevice *outgoing) override {
        const QString path = request.url().path();
        const QString host = request.url().host();
        const QUrlQuery q(request.url());
        if (path.contains("token"))
            return new FakeReply(request, R"({"access_token":"tok","expires_in":3600})", false, this);

        if (path.contains("orderMetrics")) {
            ++orderMetricCalls;
            return new FakeReply(request, R"({"payload":[{"unitCount":99}]})", false, this);
        }

        if (path.contains("/fba/inventory/v1/summaries")) {
            const QString skus = q.queryItemValue("sellerSkus");
            inventoryHostsAndSkus << (host + "|" + skus);
            QJsonArray rows;
            for (const QString &sku : skus.split(',', Qt::SkipEmptyParts))
                rows.append(QJsonObject{{"sellerSku", sku},
                                        {"inventoryDetails", QJsonObject{{"fulfillableQuantity", 10}}}});
            return new FakeReply(
                request,
                QJsonDocument(QJsonObject{{"payload", QJsonObject{{"inventorySummaries", rows}}}}).toJson(),
                false, this);
        }

        if (path.endsWith("/reports/2021-06-30/reports") && op == PostOperation) {
            ++reportCreates;
            Q_UNUSED(outgoing);
            const QString tag = host.contains("-na.") ? "NA" : "EU";
            const QString id = QString("%1-R%2").arg(tag).arg(reportCreates);
            class StatusReply : public QNetworkReply {
              public:
                StatusReply(const QNetworkRequest &req, int st, QByteArray b, QObject *p)
                    : QNetworkReply(p), m_body(std::move(b)) {
                    setRequest(req);
                    setUrl(req.url());
                    open(QIODevice::ReadOnly);
                    QTimer::singleShot(0, this, [this, st] {
                        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, st);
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
                    if (n <= 0) return -1;
                    memcpy(data, m_body.constData() + m_offset, n);
                    m_offset += n;
                    return n;
                }
              private:
                QByteArray m_body;
                qint64 m_offset = 0;
            };
            return new StatusReply(request, 202, QJsonDocument(QJsonObject{{"reportId", id}}).toJson(), this);
        }

        if (path.contains("/reports/2021-06-30/reports/")) {
            const QString id = path.section('/', -1);
            if (failSecondReport && id.endsWith("R2"))
                return new FakeReply(request, R"({"processingStatus":"FATAL"})", false, this);
            const QString docId = id + "-DOC";
            return new FakeReply(
                request,
                QJsonDocument(QJsonObject{{"processingStatus", "DONE"}, {"reportDocumentId", docId}}).toJson(),
                false, this);
        }

        if (path.contains("/reports/2021-06-30/documents/")) {
            const QString docId = path.section('/', -1);
            const QString dl = QString("https://s3.offline.invalid/download/%1").arg(docId);
            return new FakeReply(request, QJsonDocument(QJsonObject{{"url", dl}}).toJson(), false, this);
        }

        if (path.startsWith("/download/")) {
            const bool isNa = path.contains("NA-");
            return new FakeReply(request, isNa ? naSalesTsv : euSalesTsv, false, this);
        }

        if (path.endsWith("/items/seller-eu") || path.endsWith("/items/seller-na") ||
            path.endsWith("/items/seller-ae") || path.endsWith("/items/seller-sa")) {
            ++batchListingCalls;
            const bool isNa = path.endsWith("/items/seller-na");
            const bool isAe = path.endsWith("/items/seller-ae");
            const bool isSa = path.endsWith("/items/seller-sa");
            const QStringList ids = q.queryItemValue("identifiers", QUrl::FullyDecoded).split(',', Qt::SkipEmptyParts);
            QJsonArray items;
            for (const QString &sku : ids) {
                if (isNa && sku == "EU-ONLY")
                    continue;
                if (!isNa && sku == "NA-ONLY")
                    continue;
                QJsonArray summaries, offers;
                if (isAe) {
                    if (sku.startsWith("MENA-")) {
                        summaries.append(QJsonObject{{"marketplaceId", "A2VIGQ35RCS4UG"}, {"itemName", "AE " + sku}, {"productType", "SHOES"}});
                        offers.append(QJsonObject{{"marketplaceId", "A2VIGQ35RCS4UG"}, {"price", QJsonObject{{"amount", "95.00"}}}});
                    }
                } else if (isSa) {
                    if (sku.startsWith("MENA-")) {
                        summaries.append(QJsonObject{{"marketplaceId", "A17E79C6D8DWNP"}, {"itemName", "SA " + sku}, {"productType", "SHOES"}});
                        offers.append(QJsonObject{{"marketplaceId", "A17E79C6D8DWNP"}, {"price", QJsonObject{{"amount", "99.00"}}}});
                    }
                } else if (!isNa) {
                    summaries.append(QJsonObject{{"marketplaceId", "A13V1IB3VIYZZH"}, {"itemName", "FR " + sku}, {"productType", "SHOES"}});
                    offers.append(QJsonObject{{"marketplaceId", "A13V1IB3VIYZZH"}, {"price", QJsonObject{{"amount", "20.00"}}}});
                    summaries.append(QJsonObject{{"marketplaceId", "A1PA6795UKMFR9"}, {"itemName", "DE " + sku}, {"productType", "SHOES"}});
                    offers.append(QJsonObject{{"marketplaceId", "A1PA6795UKMFR9"}, {"price", QJsonObject{{"amount", "22.00"}}}});
                } else {
                    summaries.append(QJsonObject{{"marketplaceId", "ATVPDKIKX0DER"}, {"itemName", "US " + sku}, {"productType", "SHOES"}});
                    offers.append(QJsonObject{{"marketplaceId", "ATVPDKIKX0DER"}, {"price", QJsonObject{{"amount", "30.00"}}}});
                }
                if (!summaries.isEmpty())
                    items.append(QJsonObject{{"sku", sku}, {"summaries", summaries}, {"offers", offers}});
            }
            return new FakeReply(request, QJsonDocument(QJsonObject{{"items", items}}).toJson(), false, this);
        }

        if (path.contains("/listings/2021-08-01/items/")) {
            ++singleListingCalls;
            return new FakeReply(request, "{}", false, this);
        }

        qFatal("Unexpected URL in BulkRetrievalNetwork: %s", qPrintable(request.url().toString()));
        return nullptr;
    }
};

void PricingRetrievalTests::batchedListingsAndBulkSalesReportsForLargeCatalog() {
    QTemporaryDir dir;
    BulkRetrievalNetwork net;
    const QDateTime nowUtc = QDateTime::currentDateTimeUtc();
    const QString d1 = nowUtc.addDays(-10).toString(Qt::ISODate);
    const QString d2 = nowUtc.addDays(-45).toString(Qt::ISODate);
    const QString d3 = nowUtc.addDays(-75).toString(Qt::ISODate);
    // Two SKUs sharing the same ASIN must stay separated by SKU; canceled orders must be excluded.
    net.euSalesTsv = QString(
        "amazon-order-id\tpurchase-date\torder-status\tsales-channel\tsku\tasin\tquantity\n"
        "O1\t%1\tShipped\tAmazon.fr\tSHARED-1\tB000000001\t2\n"
        "O2\t%2\tShipped\tAmazon.de\tSHARED-1\tB000000001\t3\n"
        "O3\t%3\tShipped\tAmazon.fr\tSHARED-2\tB000000001\t4\n"
        "O4\t%1\tCancelled\tAmazon.fr\tSHARED-2\tB000000001\t9\n"
        "O5\t%2\tShipped\tAmazon.fr\tEU-ONLY\tB000000002\t1\n")
                         .arg(d1, d2, d3)
                         .toUtf8();
    net.naSalesTsv = QString(
        "amazon-order-id\tpurchase-date\torder-status\tsales-channel\tsku\tasin\tquantity\n"
        "O6\t%1\tShipped\tAmazon.com\tSHARED-1\tB000000001\t5\n"
        "O7\t%2\tShipped\tAmazon.com\tNA-ONLY\tB000000003\t6\n")
                         .arg(d1, d2)
                         .toUtf8();

    AmazonPricingRepository repo(
        QDir(dir.path()), {"client", "secret", "eu-tok", "na-tok", "seller-eu", "seller-na"},
        [&](const Pricing::Market &m) {
            auto api = std::make_shared<AmazonInventoryApi>(
                "client", "secret", m.continent == "Europe" ? "eu-tok" : "na-tok",
                m.continent == "Europe" ? "seller-eu" : "seller-na", m.id);
            api->setNetworkAccessManager(&net);
            return api;
        },
        [&] {
            auto api = std::make_shared<AmazonPricingApi>("client", "secret", "eu-tok", "na-tok", "seller-eu", "seller-na");
            api->setNetworkAccessManager(&net);
            api->setMinIntervalMsForTests(0);
            return api;
        },
        [&] {
            auto api = std::make_shared<AmazonCatalogApi>("client", "secret", "eu-tok", "na-tok", QString(),
                                                          "seller-eu", "seller-na");
            api->setBorrowedNetworkAccessManager(&net, true);
            return api;
        });
    repo.setBulkSalesReportThreshold(2);

    const QString fr = "A13V1IB3VIYZZH", de = "A1PA6795UKMFR9", us = "ATVPDKIKX0DER";
    const auto now = QDateTime::currentSecsSinceEpoch();
    QJsonArray euDisc, naDisc;
    for (const QString &sku : {QString("SHARED-1"), QString("SHARED-2"), QString("EU-ONLY")})
        euDisc.append(QJsonObject{{"sku", sku}, {"asin", "B000000001"}});
    for (const QString &sku : {QString("SHARED-1"), QString("SHARED-2"), QString("NA-ONLY")})
        naDisc.append(QJsonObject{{"sku", sku}, {"asin", "B000000001"}});
    QVERIFY(repo.cache().write("discovery", fr, {{"listings", euDisc}}, now));
    QVERIFY(repo.cache().write("discovery", de, {{"listings", euDisc}}, now));
    QVERIFY(repo.cache().write("discovery", us, {{"listings", naDisc}}, now));

    const QList<Pricing::Market> markets{
        {fr, "FR", "EUR", "Europe", 1, true},
        {de, "DE", "EUR", "Europe", 1, true},
        {us, "US", "USD", "Americas", 1.1, true},
    };
    QHash<QString, Pricing::Row> finalRows;
    auto cancelled = std::make_shared<bool>(false);
    bool done = false;
    auto task = repo.retrieve(
                        markets, {}, cancelled, [](const QString &) {},
                        [&](const auto &row) { finalRows[row.sku] = row; })
                    .then([&] { done = true; });
    QTRY_VERIFY_WITH_TIMEOUT(done, 4000);

    // Listings fetched in 1 batched call per region (2 total instead of 4 SKUs × 3 markets = 12).
    QCOMPARE(net.batchListingCalls, 2);
    QCOMPARE(net.singleListingCalls, 0);
    // Sales fetched via 3×30-day reports per region (6 total) and 0 per-SKU orderMetrics calls.
    QCOMPARE(net.reportCreates, 6);
    QCOMPARE(net.orderMetricCalls, 0);
    // Inventory skipped NA-ONLY on EU pool and skipped EU-ONLY on NA pool.
    for (const QString &inv : net.inventoryHostsAndSkus) {
        if (inv.contains("-eu."))
            QVERIFY(!inv.contains("NA-ONLY"));
        if (inv.contains("-na."))
            QVERIFY(!inv.contains("EU-ONLY"));
    }
    // Verify exact prices and per-SKU sales totals across both regions.
    QCOMPARE(finalRows["SHARED-1"].listings[fr].price, 20.0);
    QCOMPARE(finalRows["SHARED-1"].listings[de].price, 22.0);
    QCOMPARE(finalRows["SHARED-1"].listings[us].price, 30.0);
    QCOMPARE(finalRows["SHARED-1"].sales90, 2 + 3 + 5); // FR(2) + DE(3) + US(5)
    QCOMPARE(finalRows["SHARED-2"].sales90, 4);         // FR(4), canceled 9 ignored, US(0)
    QCOMPARE(finalRows["EU-ONLY"].sales90, 1);
    QCOMPARE(finalRows["NA-ONLY"].sales90, 6);
    QCOMPARE(finalRows["SHARED-1"].available, 20);      // 10 EU + 10 US
    QCOMPARE(finalRows["EU-ONLY"].available, 10);       // EU only
    QCOMPARE(finalRows["NA-ONLY"].available, 10);       // US only

    // Second run must reuse cached listings, inventory, and regional sales90Report with 0 new calls.
    const int prevBatch = net.batchListingCalls, prevReports = net.reportCreates;
    done = false;
    auto second = repo.retrieve(markets, {}, cancelled, [](const QString &) {}, [](const auto &) {})
                      .then([&] { done = true; });
    QTRY_VERIFY_WITH_TIMEOUT(done, 4000);
    QCOMPARE(net.batchListingCalls, prevBatch);
    QCOMPARE(net.reportCreates, prevReports);
    QCOMPARE(net.orderMetricCalls, 0);
}

void PricingRetrievalTests::bulkSalesReportFailureLeavesSalesUnknown() {
    QTemporaryDir dir;
    BulkRetrievalNetwork net;
    net.failSecondReport = true;
    net.euSalesTsv = "amazon-order-id\tpurchase-date\torder-status\tsales-channel\tsku\tasin\tquantity\n";
    AmazonPricingRepository repo(
        QDir(dir.path()), {"client", "secret", "eu-tok", {}, "seller-eu", {}},
        [&](const Pricing::Market &m) {
            auto api = std::make_shared<AmazonInventoryApi>("client", "secret", "eu-tok", "seller-eu", m.id);
            api->setNetworkAccessManager(&net);
            return api;
        },
        [&] {
            auto api = std::make_shared<AmazonPricingApi>("client", "secret", "eu-tok", QString(), "seller-eu", QString());
            api->setNetworkAccessManager(&net);
            api->setMinIntervalMsForTests(0);
            return api;
        },
        [&] {
            auto api = std::make_shared<AmazonCatalogApi>("client", "secret", "eu-tok", QString(), QString(), "seller-eu", QString());
            api->setBorrowedNetworkAccessManager(&net, true);
            return api;
        });
    repo.setBulkSalesReportThreshold(1);

    const QString fr = "A13V1IB3VIYZZH";
    const auto now = QDateTime::currentSecsSinceEpoch();
    QJsonArray disc;
    for (const QString &sku : {QString("A"), QString("B")})
        disc.append(QJsonObject{{"sku", sku}, {"asin", "B000000001"}});
    QVERIFY(repo.cache().write("discovery", fr, {{"listings", disc}}, now));

    const QList<Pricing::Market> markets{{fr, "FR", "EUR", "Europe", 1, true}};
    QHash<QString, Pricing::Row> finalRows;
    bool done = false;
    auto task = repo.retrieve(
                        markets, {}, std::make_shared<bool>(false), [](const QString &) {},
                        [&](const auto &row) { finalRows[row.sku] = row; })
                    .then([&] { done = true; });
    QTRY_VERIFY_WITH_TIMEOUT(done, 3000);
    QCOMPARE(finalRows["A"].sales90, -1);
    QCOMPARE(finalRows["B"].sales90, -1);
}

void PricingRetrievalTests::salesGateRecoversRateLimitAndIsolatesRegions() {
    class RateHeaderNetwork : public QNetworkAccessManager {
      public:
        QList<QByteArray> rateHeaders;
        QList<qint64> times;
        QNetworkReply *createRequest(Operation, const QNetworkRequest &req, QIODevice *) override {
            if (req.url().path().contains("token"))
                return new FakeReply(req, R"({"access_token":"tok","expires_in":3600})", false, this);
            times.append(QDateTime::currentMSecsSinceEpoch());
            const QByteArray rate = rateHeaders.isEmpty() ? QByteArray() : rateHeaders.takeFirst();
            class HeaderReply : public QNetworkReply {
              public:
                HeaderReply(const QNetworkRequest &r, QByteArray body, QByteArray rateHdr, QObject *p)
                    : QNetworkReply(p), m_body(std::move(body)) {
                    setRequest(r);
                    setUrl(r.url());
                    if (!rateHdr.isEmpty())
                        setRawHeader("x-amzn-RateLimit-Limit", rateHdr);
                    open(QIODevice::ReadOnly);
                    QTimer::singleShot(0, this, [this] {
                        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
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
                    if (n <= 0) return -1;
                    memcpy(data, m_body.constData() + m_offset, n);
                    m_offset += n;
                    return n;
                }
              private:
                QByteArray m_body;
                qint64 m_offset = 0;
            };
            return new HeaderReply(req, R"({"payload":[{"unitCount":1}]})", rate, this);
        }
    };

    // Start with fast 20 ms base spacing; drop rate limit transiently, then verify it recovers back down
    // and that EU cooldown does not block an NA request.
    AmazonInventoryApi::resetSalesRequestGateForTests(20);
    RateHeaderNetwork net;
    // Call 1 (EU): reports 3.0 -> spacing stays 350 ms; Call 2 (NA): runs immediately (independent gate!)
    // Call 3 (EU): reports 50.0 -> spacing recovers to base (20 ms); Call 4 (EU): runs fast!
    net.rateHeaders = {"3.0", "50.0", "50.0", "50.0"};
    AmazonInventoryApi eu("c", "s", "t", "sel", "A13V1IB3VIYZZH");
    AmazonInventoryApi na("c", "s", "t", "sel", "ATVPDKIKX0DER");
    eu.setNetworkAccessManager(&net);
    na.setNetworkAccessManager(&net);

    const QStringList euMp{"A13V1IB3VIYZZH"}, naMp{"ATVPDKIKX0DER"};
    auto runOne = [](AmazonInventoryApi &api, const QString &sku, const QStringList &mp) {
        int u = -1;
        bool done = false;
        auto t = api.fetchSalesUnits(sku, 90, mp, &u).then([&] { done = true; });
        QTRY_VERIFY_WITH_TIMEOUT(done, 4000);
        QCOMPARE(u, 1);
    };
    runOne(eu, "S1", euMp);
    runOne(na, "S1", naMp);
    runOne(eu, "S2", euMp);
    runOne(eu, "S3", euMp);
    QCOMPARE(net.times.size(), 4);
    // NA (index 1) did NOT wait for EU's 350 ms spacing from index 0:
    QVERIFY2(net.times[1] - net.times[0] < 200, "NA gate should be independent from EU gate");
    // EU call 4 (index 3) recovered back to fast spacing after call 3 reported 50.0:
    QVERIFY2(net.times[3] - net.times[2] < 200, "EU gate should recover when RateLimit-Limit recovers");
}
void PricingRetrievalTests::cancelAbortsSalesAndKeepsUnknown() {
    FakeNetwork network;
    network.stallSales = true;
    AmazonInventoryApi api("client", "secret", "token", "seller", "FR");
    api.setNetworkAccessManager(&network);
    auto cancelled = std::make_shared<bool>(false);
    api.setReadCancellation(cancelled);
    int units = -1;
    bool done = false;
    const QStringList marketplaces{"FR"};
    auto task = api.fetchSalesUnits("SKU", 90, marketplaces, &units).then([&] { done = true; });
    QTRY_COMPARE_WITH_TIMEOUT(network.sales, 1, 1000);
    *cancelled = true;
    QTRY_VERIFY_WITH_TIMEOUT(done, 1000);
    QCOMPARE(units, -1);
    QCOMPARE(api.lastError(), QString("Cancelled"));
}
void PricingRetrievalTests::readHasHardDeadline() {
    FakeReply reply(QNetworkRequest(QUrl("https://offline.invalid")), {}, true, nullptr);
    bool done = false;
    auto task = AmazonRead::wait(&reply, {}, 25).then([&] { done = true; });
    QTRY_VERIFY_WITH_TIMEOUT(done, 1000);
    QCOMPARE(reply.error(), QNetworkReply::OperationCanceledError);
}
void PricingRetrievalTests::dialogKeepsLogUntilCancellationCompletes() {
    auto cancelled = std::make_shared<bool>(false);
    QPointer<PricingProgressDialog> dialog = new PricingProgressDialog(nullptr, cancelled);
    dialog->show();
    dialog->appendLog("Fetched SKU A");
    dialog->progress("90-day sales", 4, 20, "SKU B / FR");
    QCOMPARE(dialog->findChild<QProgressBar *>("retrievalProgress")->value(), 4);
    auto *button = dialog->findChild<QPushButton *>("retrievalCancelClose");
    button->click();
    QVERIFY(*cancelled);
    QVERIFY(dialog->isVisible());
    QVERIFY(!button->isEnabled());
    QVERIFY(dialog->findChild<QTextEdit *>("retrievalLog")->toPlainText().contains("Fetched SKU A"));
    dialog->finish("Cancelled; cached results kept", false);
    QCOMPARE(button->text(), QString("Close"));
    QVERIFY(button->isEnabled());
    button->click();
    QTRY_VERIFY(dialog.isNull());
}
static std::shared_ptr<AmazonPricingApi> pricingApi(PricingNetwork &network) {
    auto api = std::make_shared<AmazonPricingApi>("client", "secret", "eu", "na", "seller-eu", "seller-na");
    api->setNetworkAccessManager(&network);
    return api;
}
void PricingRetrievalTests::updateAuditIncludesBeforeAfterAndEveryOutcome() {
    QTemporaryDir dir;
    PricingNetwork network;
    AmazonPricingRepository repository(QDir(dir.path()), {}, {}, [&] { return pricingApi(network); });
    QStringList log;
    network.log = &log;
    QList<bool> outcomes;
    const QList<AmazonPricingRepository::Update> updates{
        {"SAME-SKU", "A13V1IB3VIYZZH", "EUR", "SHOES", 20, 25},
        {"SAME-SKU", "A1PA6795UKMFR9", "EUR", "SHOES", 20, 15},
        {"CHANGED", "A13V1IB3VIYZZH", "EUR", "SHOES", 20, 25},
        {"FAIL", "ATVPDKIKX0DER", "USD", "SHOES", 20, 25},
        {"NOOFFER", "A13V1IB3VIYZZH", "EUR", "SHOES", 20, 25}};
    bool done = false;
    auto task = repository
                    .update(
                        updates, std::make_shared<bool>(false), [&](const auto &s) { log << s; },
                        [&](const auto &, bool success) { outcomes << success; })
                    .then([&] { done = true; });
    QTRY_VERIFY_WITH_TIMEOUT(done, 6000);
    QCOMPARE(network.reads, 5);
    QCOMPARE(network.patches, 3);
    QVERIFY(network.loggedBeforePatch);
    QCOMPARE(outcomes, QList<bool>({true, true, false, false, false}));
    const auto text = log.join('\n');
    QVERIFY(text.contains("SKU SAME-SKU | FR [A13V1IB3VIYZZH] | 20.00 → 25.00 EUR | INCREASE"));
    QVERIFY(text.contains("SKU SAME-SKU | DE [A1PA6795UKMFR9] | 20.00 → 15.00 EUR | DECREASE"));
    QVERIFY(text.contains("SKU FAIL | US [ATVPDKIKX0DER] | 20.00 → 25.00 USD"));
    QVERIFY(text.contains("expected 20.00 EUR, live 42.00 EUR"));
    QVERIFY(text.contains("seller offer unavailable"));
    QVERIFY(text.contains("FAILED / UNCONFIRMED"));
    QVERIFY(text.contains("Fixture rejection"));
    QVERIFY(
        text.contains("Planned: 5; submitted: 2; skipped: 2; failed/unconfirmed: 1; cancelled/not sent: 0"));
    QDir logs(dir.path() + "/pricing-update-logs");
    QCOMPARE(logs.entryList({"*.log"}, QDir::Files).size(), 1);
    QFile audit(logs.filePath(logs.entryList({"*.log"}, QDir::Files).first()));
    QVERIFY(audit.open(QIODevice::ReadOnly));
    QCOMPARE(QString::fromUtf8(audit.readAll()), text + '\n');
    // Successful submissions update the cached listing price while marking it expired for retrieval.
    const QList<Pricing::Market> seededMarkets{
        {"A13V1IB3VIYZZH", "FR", "EUR", "Europe", 1, true},
        {"A1PA6795UKMFR9", "DE", "EUR", "Europe", 1, true}};
    const auto seeded = repository.cachedRows(seededMarkets);
    QCOMPARE(seeded.size(), 1);
    QCOMPARE(seeded[0].sku, QString("SAME-SKU"));
    QCOMPARE(seeded[0].listings.value("A13V1IB3VIYZZH").price, 25.0);
    QCOMPARE(seeded[0].listings.value("A1PA6795UKMFR9").price, 15.0);
    const auto frRecord =
        repository.cache().read("listing", AmazonDataCache::listingKey("A13V1IB3VIYZZH", "SAME-SKU"));
    QVERIFY(!frRecord.isEmpty());
    QVERIFY(!AmazonDataCache::fresh(frRecord, 3600, QDateTime::currentSecsSinceEpoch()));
}
void PricingRetrievalTests::updateCancellation_data() {
    QTest::addColumn<QString>("stage");
    QTest::newRow("before-first-read") << "PLANNED";
    QTest::newRow("after-verification") << "SUBMITTING";
    QTest::newRow("during-rate-limit") << "rate-limit";
    QTest::newRow("in-flight-write") << "patch";
}
void PricingRetrievalTests::updateCancellation() {
    QFETCH(QString, stage);
    QTemporaryDir dir;
    PricingNetwork network;
    auto cancelled = std::make_shared<bool>(false);
    QStringList log;
    network.log = &log;
    if (stage == "patch")
        network.onPatch = [&] { *cancelled = true; };
    AmazonPricingRepository repository(QDir(dir.path()), {}, {}, [&] { return pricingApi(network); });
    const QList<AmazonPricingRepository::Update> updates{
        {"FIRST", "A13V1IB3VIYZZH", "EUR", "SHOES", 20, 25},
        {"SECOND", "A1PA6795UKMFR9", "EUR", "SHOES", 20, 15}};
    bool done = false;
    auto task = repository
                    .update(
                        updates, cancelled,
                        [&](const auto &s) {
                            log << s;
                            if (s.contains(stage))
                                *cancelled = true;
                            if (stage == "rate-limit" && s.contains("SUBMITTING"))
                                QTimer::singleShot(30, [&] { *cancelled = true; });
                        },
                        [](const auto &, bool) {})
                    .then([&] { done = true; });
    QTRY_VERIFY_WITH_TIMEOUT(done, 2500);
    QCOMPARE(network.patches, stage == "patch" ? 1 : 0);
    QCOMPARE(network.reads, stage == "PLANNED" ? 0 : 1);
    const auto text = log.join('\n');
    QVERIFY(text.contains("CANCELLED | SKU SECOND | DE"));
    if (stage == "patch") {
        QVERIFY(text.contains("SUBMITTED [1/2] | SKU FIRST | FR"));
        QVERIFY(text.contains("submitted: 1; skipped: 0; failed/unconfirmed: 0; cancelled/not sent: 1"));
    } else {
        QVERIFY(text.contains("CANCELLED | SKU FIRST | FR"));
        QVERIFY(text.contains("submitted: 0; skipped: 0; failed/unconfirmed: 0; cancelled/not sent: 2"));
    }
}
void PricingRetrievalTests::updateDialogRetainsCancellationLog() {
    auto cancelled = std::make_shared<bool>(false);
    QPointer<PricingProgressDialog> dialog = new PricingProgressDialog(nullptr, cancelled, true);
    dialog->show();
    dialog->appendLog("SKU <A> | FR | 20.00 → 25.00 EUR");
    auto *button = dialog->findChild<QPushButton *>("retrievalCancelClose");
    button->click();
    QVERIFY(*cancelled);
    QVERIFY(dialog->isVisible());
    auto text = dialog->findChild<QTextEdit *>("retrievalLog")->toPlainText();
    QVERIFY(text.contains("SKU <A>"));
    QVERIFY(text.contains("changes already sent cannot be undone"));
    dialog->finish("Cancelled", false);
    button->click();
    QTRY_VERIFY(dialog.isNull());
}
void PricingRetrievalTests::middleEastSharesEuCredentialsWithIsolatedFbaPool() {
    QTemporaryDir dir;
    BulkRetrievalNetwork net;
    const QString d1 = QDateTime::currentDateTimeUtc().addDays(-5).toString(Qt::ISODate);
    net.euSalesTsv = QString(
        "amazon-order-id\tpurchase-date\torder-status\tsales-channel\tsku\tasin\tquantity\n"
        "O1\t%1\tShipped\tAmazon.fr\tMENA-1\tB000000010\t2\n"
        "O2\t%1\tShipped\tAmazon.ae\tMENA-1\tB000000010\t3\n"
        "O3\t%1\tShipped\tAmazon.sa\tMENA-1\tB000000010\t4\n")
                         .arg(d1)
                         .toUtf8();

    QStringList invMarketIds;
    AmazonPricingRepository repo(
        QDir(dir.path()),
        {"client", "secret", "eu-tok", {}, "seller-eu", {}, "ae-tok", "seller-ae", "sa-tok", "seller-sa"},
        [&](const Pricing::Market &m) {
            invMarketIds << m.id;
            const QString tok = m.id == "A2VIGQ35RCS4UG" ? "ae-tok" : m.id == "A17E79C6D8DWNP" ? "sa-tok" : "eu-tok";
            const QString sel = m.id == "A2VIGQ35RCS4UG" ? "seller-ae" : m.id == "A17E79C6D8DWNP" ? "seller-sa" : "seller-eu";
            auto api = std::make_shared<AmazonInventoryApi>("client", "secret", tok, sel, m.id);
            api->setNetworkAccessManager(&net);
            return api;
        },
        [&] {
            auto api = std::make_shared<AmazonPricingApi>("client", "secret", "eu-tok", QString(), "seller-eu", QString());
            api->setMiddleEastCredentials("ae-tok", "seller-ae", "sa-tok", "seller-sa");
            api->setNetworkAccessManager(&net);
            api->setMinIntervalMsForTests(0);
            return api;
        },
        [&] {
            auto api = std::make_shared<AmazonCatalogApi>("client", "secret", "eu-tok", QString(), QString(),
                                                          "seller-eu", QString());
            api->setMiddleEastCredentials("ae-tok", "seller-ae", "sa-tok", "seller-sa");
            api->setBorrowedNetworkAccessManager(&net, true);
            return api;
        });
    repo.setBulkSalesReportThreshold(0);

    const QString fr = "A13V1IB3VIYZZH", ae = "A2VIGQ35RCS4UG", sa = "A17E79C6D8DWNP";
    const auto now = QDateTime::currentSecsSinceEpoch();
    const QJsonArray disc{QJsonObject{{"sku", "MENA-1"}, {"asin", "B000000010"}}};
    QVERIFY(repo.cache().write("discovery", fr, {{"listings", disc}}, now));
    QVERIFY(repo.cache().write("discovery", ae, {{"listings", disc}}, now));
    QVERIFY(repo.cache().write("discovery", sa, {{"listings", disc}}, now));

    const QList<Pricing::Market> markets{
        {fr, "FR", "EUR", "Europe", 1.0, true},
        {ae, "AE", "AED", "Middle East", 4.0, true},
        {sa, "SA", "SAR", "Middle East", 4.1, true},
    };
    QHash<QString, Pricing::Row> finalRows;
    bool done = false;
    auto task = repo.retrieve(
                        markets, {}, std::make_shared<bool>(false), [](const QString &) {},
                        [&](const auto &row) { finalRows[row.sku] = row; })
                    .then([&] { done = true; });
    QTRY_VERIFY_WITH_TIMEOUT(done, 4000);

    // AE and SA must use isolated FBA inventory pools separate from FR's mainland EU pool.
    QCOMPARE(invMarketIds.size(), 3);
    QVERIFY(invMarketIds.contains(fr));
    QVERIFY(invMarketIds.contains(ae));
    QVERIFY(invMarketIds.contains(sa));
    QCOMPARE(net.inventoryHostsAndSkus.size(), 3);
    // EU, AE, and SA each have separate Seller IDs -> 3 x 3 = 9 bulk orders report passes.
    QCOMPARE(net.reportCreates, 9);
    QCOMPARE(net.orderMetricCalls, 0);
    // Stock sums all 3 isolated pools (10 each = 30), and sales sum FR(2)+AE(3)+SA(4)=9.
    QCOMPARE(finalRows["MENA-1"].available, 30);
    QCOMPARE(finalRows["MENA-1"].sales90, 9);
    QCOMPARE(finalRows["MENA-1"].listings[ae].price, 95.0);
    QCOMPARE(finalRows["MENA-1"].listings[sa].price, 99.0);
}
QTEST_MAIN(PricingRetrievalTests)
#include "tst_pricingretrieval.moc"
