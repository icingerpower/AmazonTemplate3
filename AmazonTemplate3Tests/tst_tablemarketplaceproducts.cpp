#pragma GCC optimize("O1")
#include <QtTest>
#include <QBrush>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTimer>

#include "apis/TemuInventoryApi.h"
#include "marketplaces/AmazonFbaInventorySource.h"
#include "marketplaces/TableMarketplaceProducts.h"
#include "marketplaces/TableMarketplaceOrders.h"

namespace {
class FakeTemuReply : public QNetworkReply
{
public:
    FakeTemuReply(const QNetworkRequest &request, QByteArray body, int status, QObject *parent)
        : QNetworkReply(parent), m_body(std::move(body))
    {
        setRequest(request);
        setUrl(request.url());
        open(QIODevice::ReadOnly);
        QTimer::singleShot(0, this, [this, status] {
            setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
            if (status != 200)
                setError(ContentAccessDenied, QStringLiteral("HTTP error"));
            setFinished(true);
            emit readyRead();
            emit finished();
        });
    }
    void abort() override {}
    qint64 bytesAvailable() const override
    {
        return m_body.size() - m_offset + QNetworkReply::bytesAvailable();
    }
protected:
    qint64 readData(char *data, qint64 size) override
    {
        const auto n = std::min(size, m_body.size() - m_offset);
        if (n <= 0) return -1;
        memcpy(data, m_body.constData() + m_offset, n);
        m_offset += n;
        return n;
    }
private:
    QByteArray m_body;
    qint64 m_offset = 0;
};

class FakeTemuNetwork : public QNetworkAccessManager
{
public:
    QList<QJsonObject> posts;
    QByteArray companiesJson = R"json({"success":true,"result":[{"logisticsServiceProviderId":998264966,"logisticsBrandName":"swiship(FR)"},{"logisticsServiceProviderId":12345,"logisticsBrandName":"Colissimo"}]})json";
    QByteArray confirmJson = R"({"success":true,"result":true})";
protected:
    QNetworkReply *createRequest(Operation, const QNetworkRequest &request, QIODevice *body) override
    {
        const QJsonObject obj = body ? QJsonDocument::fromJson(body->readAll()).object() : QJsonObject{};
        posts.append(obj);
        const QString type = obj.value(QStringLiteral("type")).toString();
        const QByteArray resp = (type == QStringLiteral("bg.logistics.companies.get"))
            ? companiesJson
            : confirmJson;
        return new FakeTemuReply(request, resp, 200, this);
    }
};
} // namespace

class TableMarketplaceProductsTests : public QObject
{
    Q_OBJECT
private slots:
    void automaticQuantity_data()
    {
        QTest::addColumn<int>("available");
        QTest::addColumn<int>("sales");
        QTest::addColumn<int>("pct");
        QTest::addColumn<int>("cap");
        QTest::addColumn<int>("minDays");
        QTest::addColumn<int>("expected");
        QTest::newRow("screenshot-24-days") << 44 << 162 << 90 << 3 << 45 << 1;
        QTest::newRow("five-units") << 5 << 90 << 90 << 3 << 45 << 0;
        QTest::newRow("six-units") << 6 << 90 << 90 << 3 << 45 << 1;
        QTest::newRow("at-days-threshold") << 6 << 12 << 90 << 3 << 45 << 1;
        QTest::newRow("zero-percent") << 44 << 162 << 0 << 3 << 45 << 0;
        QTest::newRow("zero-stock") << 0 << 90 << 90 << 3 << 45 << 0;
        QTest::newRow("unknown-stock") << -1 << 90 << 90 << 3 << 45 << -1;
        QTest::newRow("above-threshold") << 10 << 5 << 90 << 0 << 60 << 6;
        QTest::newRow("normal-cap") << 10 << 5 << 90 << 3 << 60 << 3;
        QTest::newRow("no-sales") << 10 << 0 << 90 << 3 << 45 << 3;
        QTest::newRow("unknown-sales") << 10 << -1 << 90 << 3 << 45 << 3;
        QTest::newRow("disabled-threshold") << 44 << 162 << 90 << 3 << 0 << 3;
    }

    void automaticQuantity()
    {
        QFETCH(int, available);
        QFETCH(int, sales);
        QFETCH(int, pct);
        QFETCH(int, cap);
        QFETCH(int, minDays);
        QFETCH(int, expected);
        TableMarketplaceProducts model({"SKU"}, {{"fr", "Temu FR"}});
        model.setSyncParams(pct, cap, minDays);
        model.applyInventory({{"SKU", "ASIN", available, 0}});
        model.applySales("SKU", sales);
        QCOMPARE(model.targetQtyForSku("sku", "fr"), expected);
        QCOMPARE(model.data(model.index(0, 7)).toString(),
                 expected < 0 ? QString("-") : QString::number(expected));
    }

    void manualQuantityKeepsWarningAndIsStoreSpecific()
    {
        TableMarketplaceProducts model({"SKU"}, {{"fr", "Temu FR"}, {"de", "Temu DE"}});
        model.setSyncParams(90, 3, 45);
        model.applyInventory({{"SKU", "ASIN", 44, 0}});
        model.applySales("SKU", 162);
        model.applyStoreInventory("fr", {{"SKU", 3}});
        model.applyStoreInventory("de", {{"SKU", 3}});
        const QModelIndex cell = model.index(0, 7);
        const QBrush red(QColor(139, 0, 0));
        QCOMPARE(cell.data(Qt::BackgroundRole).value<QBrush>(), red);
        QVERIFY(model.flags(cell) & Qt::ItemIsEditable);
        QSignalSpy changes(&model, &QAbstractItemModel::dataChanged);
        QVERIFY(model.setData(cell, "4"));
        QCOMPARE(changes.count(), 1);
        QCOMPARE(cell.data().toString(), QString("4"));
        QCOMPARE(cell.data(Qt::EditRole).toString(), QString("4"));
        QCOMPARE(cell.data(Qt::BackgroundRole).value<QBrush>(), red);
        QCOMPARE(model.targetQtyForSku("sku", "fr"), 4);
        QCOMPARE(model.targetQtyForSku("SKU", "de"), 1);
        QCOMPARE(model.targetQtyForSku("SKU"), 1);

        // Sync reapplies parameters; edits must survive that and stock refreshes.
        model.setSyncParams(90, 3, 45);
        model.applyStoreInventory("fr", {{"SKU", 4}});
        QCOMPARE(model.targetQtyForSku("SKU", "fr"), 4);
        QCOMPARE(cell.data(Qt::BackgroundRole).value<QBrush>(), red);
        QVERIFY(model.setData(cell, 0));
        QCOMPARE(model.targetQtyForSku("SKU", "fr"), 0);
    }

    void rejectsInvalidEdits()
    {
        TableMarketplaceProducts model({"SKU"}, {{"fr", "Temu FR"}});
        const QModelIndex cell = model.index(0, 7);
        QVERIFY(!(model.flags(cell) & Qt::ItemIsEditable));
        QVERIFY(!model.setData(cell, 1));
        model.applyInventory({{"SKU", "ASIN", 6, 0}});
        for (const QVariant &value : {QVariant(-1), QVariant("abc"), QVariant("1.5"),
                                      QVariant("2147483648"), QVariant(1.5)})
            QVERIFY(!model.setData(cell, value));
        QVERIFY(!model.setData(cell, 1, Qt::DisplayRole));
        QVERIFY(!model.setData({}, 1));
        for (int col = 0; col < model.columnCount(); ++col) {
            if (col == 7) continue;
            QCOMPARE(bool(model.flags(model.index(0, col)) & Qt::ItemIsEditable),
                     col == TableMarketplaceProducts::ColSku);
            QVERIFY(!model.setData(model.index(0, col), 1));
        }
        QCOMPARE(model.index(0, TableMarketplaceProducts::ColSku).data(Qt::EditRole).toString(),
                 QString("SKU"));
        QCOMPARE(model.targetQtyForSku("SKU", "fr"), 6);
    }

    void columnHeaderToolTips()
    {
        TableMarketplaceProducts model({"SKU1"}, {{"fr", "Temu FR"}, {"de", "Temu DE"}});
        for (int col = 0; col < model.columnCount(); ++col) {
            const QString display = model.headerData(col, Qt::Horizontal, Qt::DisplayRole).toString();
            const QString toolTip = model.headerData(col, Qt::Horizontal, Qt::ToolTipRole).toString();
            QVERIFY2(!display.isEmpty(), qPrintable(QString("Empty display header for col %1").arg(col)));
            QVERIFY2(!toolTip.isEmpty(), qPrintable(QString("Empty tooltip header for col %1").arg(col)));
        }
        QVERIFY(model.headerData(6, Qt::Horizontal, Qt::ToolTipRole).toString().contains("Temu FR"));
        QVERIFY(model.headerData(7, Qt::Horizontal, Qt::ToolTipRole).toString().contains("Temu FR"));
        QVERIFY(model.headerData(8, Qt::Horizontal, Qt::ToolTipRole).toString().contains("Temu FR"));
        QVERIFY(model.headerData(9, Qt::Horizontal, Qt::ToolTipRole).toString().contains("Temu DE"));

        TableMarketplaceOrders ordersModel;
        for (int col = 0; col < ordersModel.columnCount(); ++col) {
            const QString toolTip = ordersModel.headerData(col, Qt::Horizontal, Qt::ToolTipRole).toString();
            QVERIFY2(!toolTip.isEmpty(), qPrintable(QString("Empty orders tooltip for col %1").arg(col)));
        }
    }

    void skuHoverDisplaysProductNameWithLanguagePriority()
    {
        TableMarketplaceProducts model({"SKU-ALL", "SKU-FR-DE", "SKU-DE-ONLY", "SKU-STOCK", "SKU-NONE"},
                                       {{"fr", "Temu FR"}});

        // Initially no tooltips on SKU cells
        for (int r = 0; r < model.rowCount(); ++r)
            QVERIFY(!model.index(r, TableMarketplaceProducts::ColSku).data(Qt::ToolTipRole).isValid());

        // Apply StockRecord fallback name
        model.applyInventory({
            {"SKU-ALL",     "B0001", 10, 0, "Stock Fallback Title"},
            {"SKU-FR-DE",   "B0002", 10, 0, "Stock Fallback 2"},
            {"SKU-DE-ONLY", "B0003", 10, 0, ""},
            {"SKU-STOCK",   "B0004", 10, 0, "Only Stock Title"},
        });
        QCOMPARE(model.index(3, TableMarketplaceProducts::ColSku).data(Qt::ToolTipRole).toString(),
                 QString("Only Stock Title"));

        // Apply German and Spanish names (other languages)
        model.applyProductNames({
            {"SKU-ALL",     "Deutscher Titel"},
            {"SKU-FR-DE",   "Deutscher Titel 2"},
            {"SKU-DE-ONLY", "Nur Deutsch Titel"},
        }, "DE");
        QCOMPARE(model.index(2, TableMarketplaceProducts::ColSku).data(Qt::ToolTipRole).toString(),
                 QString("Nur Deutsch Titel"));

        // Apply French names — must beat German and Stock fallback
        model.applyProductNames({
            {"SKU-ALL",   "Titre Français"},
            {"SKU-FR-DE", "Titre Français Prioritaire"},
        }, "FR");
        QCOMPARE(model.index(0, TableMarketplaceProducts::ColSku).data(Qt::ToolTipRole).toString(),
                 QString("Titre Français"));
        QCOMPARE(model.index(1, TableMarketplaceProducts::ColSku).data(Qt::ToolTipRole).toString(),
                 QString("Titre Français Prioritaire"));

        // Apply English name on SKU-ALL — must beat French and German
        model.applyProductNames({
            {"sku-all", "English Priority Title"},
        }, "en_GB");
        QCOMPARE(model.index(0, TableMarketplaceProducts::ColSku).data(Qt::ToolTipRole).toString(),
                 QString("English Priority Title"));

        // Subsequent German/Spanish updates must not overwrite English or French priority
        model.applyProductNames({
            {"SKU-ALL",   "Título Español"},
            {"SKU-FR-DE", "Título Español 2"},
        }, "ES");
        QCOMPARE(model.index(0, TableMarketplaceProducts::ColSku).data(Qt::ToolTipRole).toString(),
                 QString("English Priority Title"));
        QCOMPARE(model.index(1, TableMarketplaceProducts::ColSku).data(Qt::ToolTipRole).toString(),
                 QString("Titre Français Prioritaire"));

        // ASIN-based lookup also respects language priority
        model.applyProductNamesByAsin({{"B0003", "English By ASIN"}}, "US");
        QCOMPARE(model.index(2, TableMarketplaceProducts::ColSku).data(Qt::ToolTipRole).toString(),
                 QString("English By ASIN"));
    }

    void redRowAndStoreQueriesForViewRedOnly()
    {
        TableMarketplaceProducts model(
            {"SKU-RED-FR", "SKU-OK", "SKU-MANUAL-RED"},
            {{"fr", "Temu FR"}, {"de", "Temu DE"}, {"es", "Temu ES"}});
        model.setSyncParams(100, 5, 0);
        model.applyInventory({
            {"SKU-RED-FR",     "A1", 2, 0}, // target = 2
            {"SKU-OK",         "A2", 5, 0}, // target = 5
            {"SKU-MANUAL-RED", "A3", 5, 0}, // target = 5
        });

        // FR has 4 units of SKU-RED-FR (target 2 < 4 -> RED), 3 units of SKU-OK (target 5 >= 3 -> OK)
        model.applyStoreInventory("fr", {{"SKU-RED-FR", 4}, {"SKU-OK", 3}, {"SKU-MANUAL-RED", 3}});
        // DE has 2 units of everything (target >= 2 -> no red)
        model.applyStoreInventory("de", {{"SKU-RED-FR", 2}, {"SKU-OK", 2}, {"SKU-MANUAL-RED", 3}});
        // ES has 0 units of everything (no red)
        model.applyStoreInventory("es", {{"SKU-RED-FR", 0}, {"SKU-OK", 0}, {"SKU-MANUAL-RED", 0}});

        QCOMPARE(model.storeCount(), 3);
        QVERIFY(model.hasRedInRow(0));   // SKU-RED-FR is red in FR
        QVERIFY(!model.hasRedInRow(1));  // SKU-OK has no red
        QVERIFY(!model.hasRedInRow(2));  // SKU-MANUAL-RED has no red yet

        QVERIFY(model.hasRedInStore(0));  // FR has red
        QVERIFY(!model.hasRedInStore(1)); // DE has no red
        QVERIFY(!model.hasRedInStore(2)); // ES has no red

        // Manual override on SKU-MANUAL-RED in DE to 1 (< storeQty 3) makes row 2 and store DE red
        const QModelIndex manualCellDe = model.index(2, TableMarketplaceProducts::k_fixedCols + 1 * 3 + 1);
        QVERIFY(model.setData(manualCellDe, 1));
        QVERIFY(model.hasRedInRow(2));
        QVERIFY(model.hasRedInStore(1));
        QVERIFY(!model.hasRedInStore(2)); // ES still has no red
    }

    void syncPlanGroupsMultiItemParentOrdersAndHandlesSplitOrPartial()
    {
        // Reproduces the reported 2-product Temu order sharing one tracking number,
        // plus a split-package parent order, a partially-tracked parent order,
        // and an untracked order.
        TableMarketplaceOrders::OrderRow a1;
        a1.marketplaceId = QStringLiteral("temu_FR_Icinger");
        a1.parentOrderSn = QStringLiteral("PO-069-04107731333751853");
        a1.orderSn       = QStringLiteral("069-04107720847991853");
        a1.targetOrderId = a1.orderSn;
        a1.source        = QStringLiteral("Amazon FBA EU (Amazon Logistics)");
        a1.trackingNumber = QStringLiteral("FR3277952856");
        a1.goodsId       = 601001;
        a1.skuId         = 170001;
        a1.quantity      = 1;

        TableMarketplaceOrders::OrderRow a2 = a1;
        a2.orderSn       = QStringLiteral("069-04107726090871853");
        a2.targetOrderId = a2.orderSn;
        a2.goodsId       = 601002;
        a2.skuId         = 170002;
        a2.quantity      = 2;

        // Split-package parent order (2 different tracking numbers)
        TableMarketplaceOrders::OrderRow b1;
        b1.marketplaceId = QStringLiteral("temu_FR_Icinger");
        b1.parentOrderSn = QStringLiteral("PO-069-SPLIT");
        b1.orderSn       = QStringLiteral("069-SPLIT-1");
        b1.source        = QStringLiteral("Amazon FBA EU (Amazon Logistics)");
        b1.trackingNumber = QStringLiteral("FR1111111111");
        b1.goodsId       = 602001;
        b1.skuId         = 171001;
        b1.quantity      = 1;

        TableMarketplaceOrders::OrderRow b2 = b1;
        b2.orderSn       = QStringLiteral("069-SPLIT-2");
        b2.trackingNumber = QStringLiteral("FR2222222222");
        b2.goodsId       = 602002;
        b2.skuId         = 171002;

        // Partially-tracked parent order (1 tracked, 1 waiting) -> must be skipped
        TableMarketplaceOrders::OrderRow c1;
        c1.marketplaceId = QStringLiteral("temu_FR_Icinger");
        c1.parentOrderSn = QStringLiteral("PO-069-PARTIAL");
        c1.orderSn       = QStringLiteral("069-PARTIAL-1");
        c1.source        = QStringLiteral("Amazon FBA EU (Amazon Logistics)");
        c1.trackingNumber = QStringLiteral("FR3333333333");

        TableMarketplaceOrders::OrderRow c2 = c1;
        c2.orderSn       = QStringLiteral("069-PARTIAL-2");
        c2.trackingNumber.clear();

        // Completely untracked order -> skipped
        TableMarketplaceOrders::OrderRow d1;
        d1.marketplaceId = QStringLiteral("temu_FR_Icinger");
        d1.parentOrderSn = QStringLiteral("PO-069-NONE");
        d1.orderSn       = QStringLiteral("069-NONE-1");

        const TableMarketplaceOrders::SyncPlan plan =
            TableMarketplaceOrders::buildSyncPlan({a1, b1, a2, c1, c2, b2, d1});

        QCOMPARE(plan.batches.size(), 2);

        // Batch 0: PO-069-04107731333751853 merged into 1 package with BOTH items
        const auto &batchA = plan.batches[0];
        QCOMPARE(batchA.parentOrderSn, QStringLiteral("PO-069-04107731333751853"));
        QCOMPARE(batchA.packages.size(), 1);
        QCOMPARE(batchA.packages[0].tracking.trackingNumber, QStringLiteral("FR3277952856"));
        QCOMPARE(batchA.packages[0].tracking.carrierName, QStringLiteral("Amazon Logistics"));
        QCOMPARE(batchA.packages[0].items.size(), 2);
        QCOMPARE(batchA.packages[0].items[0].itemId, QStringLiteral("069-04107720847991853"));
        QCOMPARE(batchA.packages[0].items[1].itemId, QStringLiteral("069-04107726090871853"));
        QCOMPARE(batchA.packages[0].items[1].quantity, 2);

        // Batch 1: PO-069-SPLIT has 2 separate packages
        const auto &batchB = plan.batches[1];
        QCOMPARE(batchB.parentOrderSn, QStringLiteral("PO-069-SPLIT"));
        QCOMPARE(batchB.packages.size(), 2);
        QCOMPARE(batchB.packages[0].tracking.trackingNumber, QStringLiteral("FR1111111111"));
        QCOMPARE(batchB.packages[0].items.size(), 1);
        QCOMPARE(batchB.packages[1].tracking.trackingNumber, QStringLiteral("FR2222222222"));
        QCOMPARE(batchB.packages[1].items.size(), 1);

        // Skipped messages cover both the partial order and the untracked order
        QCOMPARE(plan.skippedMessages.size(), 2);
        QVERIFY(plan.skippedMessages[0].contains(QStringLiteral("PO-069-PARTIAL")));
        QVERIFY(plan.skippedMessages[0].contains(QStringLiteral("1/2")));
        QVERIFY(plan.skippedMessages[1].contains(QStringLiteral("069-NONE-1")));
    }

    void amazonFulfillmentTrackingExtractionMapsPerItemPackages()
    {
        const QJsonObject payload = QJsonDocument::fromJson(R"({
            "fulfillmentOrderItems": [
                {"sellerFulfillmentOrderItemId": "069-ITEM-1", "sellerSku": "SKU-1", "quantity": 1},
                {"sellerFulfillmentOrderItemId": "069-ITEM-2", "sellerSku": "SKU-2", "quantity": 1},
                {"sellerFulfillmentOrderItemId": "069-ITEM-3", "sellerSku": "SKU-3", "quantity": 1}
            ],
            "fulfillmentShipments": [
                {
                    "fulfillmentShipmentItem": [
                        {"sellerFulfillmentOrderItemId": "069-ITEM-1", "packageNumber": 1},
                        {"sellerFulfillmentOrderItemId": "069-ITEM-2", "packageNumber": 2}
                    ],
                    "fulfillmentShipmentPackage": [
                        {"packageNumber": 1, "carrierCode": "Amazon Logistics", "trackingNumber": "TRK-1"},
                        {"packageNumber": 2, "carrierCode": "Colissimo", "trackingNumber": "TRK-2"}
                    ]
                }
            ]
        })").object();

        QHash<QString, TrackingInfo> byItem;
        TrackingInfo fallback;
        AmazonFbaInventorySource::extractTrackingFromFulfillmentOrder(payload, &byItem, &fallback);

        QCOMPARE(fallback.trackingNumber, QStringLiteral("TRK-1"));
        QCOMPARE(byItem.value(QStringLiteral("069-ITEM-1")).trackingNumber, QStringLiteral("TRK-1"));
        QCOMPARE(byItem.value(QStringLiteral("069-ITEM-1")).carrierName, QStringLiteral("Amazon Logistics"));
        QCOMPARE(byItem.value(QStringLiteral("069-ITEM-2")).trackingNumber, QStringLiteral("TRK-2"));
        QCOMPARE(byItem.value(QStringLiteral("069-ITEM-2")).carrierName, QStringLiteral("Colissimo"));
        // Unshipped item 3 is present in byItem with empty tracking (does not inherit TRK-1)
        QVERIFY(byItem.contains(QStringLiteral("069-ITEM-3")));
        QVERIFY(!byItem.value(QStringLiteral("069-ITEM-3")).hasTracking());
    }

    void temuShipPackagesSendsAllItemsInSingleConfirmCall()
    {
        FakeTemuNetwork network;
        TemuInventoryApi api(QStringLiteral("fakeKey"), QStringLiteral("fakeSecret"), QStringLiteral("fakeToken"));
        api.setNetworkAccessManager(&network);

        // 1. Single package containing 2 items of the same parent order -> sendType 0, 1 confirm call
        TemuInventoryApi::ShipmentPackage singlePkg;
        singlePkg.trackingNumber = QStringLiteral("FR3277952856");
        singlePkg.carrierName    = QStringLiteral("Amazon Logistics");
        singlePkg.items = {
            {QStringLiteral("PO-069-04107731333751853"), QStringLiteral("069-04107720847991853"), 601001, 170001, 1},
            {QStringLiteral("PO-069-04107731333751853"), QStringLiteral("069-04107726090871853"), 601002, 170002, 2},
        };

        QList<TemuInventoryApi::ShipmentPackage> pkgs1{singlePkg};
        bool done = false;
        bool ok = false;
        auto run1 = [&]() -> QCoro::Task<void> {
            ok = co_await api.shipPackages(pkgs1, QStringLiteral("FR"));
            done = true;
        };
        auto task1 = run1();
        QTRY_VERIFY_WITH_TIMEOUT(done, 3000);
        QVERIFY2(ok, qPrintable(api.lastError()));

        // Exactly one bg.logistics.shipment.v2.confirm call with both items inside orderSendInfoList
        QList<QJsonObject> confirmPosts;
        for (const QJsonObject &p : network.posts) {
            if (p.value(QStringLiteral("type")).toString() == QStringLiteral("bg.logistics.shipment.v2.confirm"))
                confirmPosts.append(p);
        }
        QCOMPARE(confirmPosts.size(), 1);
        const QJsonObject &req1 = confirmPosts.first();
        QCOMPARE(req1.value(QStringLiteral("sendType")).toInt(), 0);
        const QJsonArray sendList1 = req1.value(QStringLiteral("sendRequestList")).toArray();
        QCOMPARE(sendList1.size(), 1);
        const QJsonObject sr1 = sendList1[0].toObject();
        QCOMPARE(sr1.value(QStringLiteral("carrierId")).toVariant().toLongLong(), 998264966LL);
        QCOMPARE(sr1.value(QStringLiteral("trackingNumber")).toString(), QStringLiteral("FR3277952856"));
        const QJsonArray items1 = sr1.value(QStringLiteral("orderSendInfoList")).toArray();
        QCOMPARE(items1.size(), 2);
        QCOMPARE(items1[0].toObject().value(QStringLiteral("orderSn")).toString(), QStringLiteral("069-04107720847991853"));
        QCOMPARE(items1[1].toObject().value(QStringLiteral("orderSn")).toString(), QStringLiteral("069-04107726090871853"));
        QCOMPARE(items1[1].toObject().value(QStringLiteral("quantity")).toInt(), 2);

        // 2. Two packages for the same parent order -> sendType 1, sendRequestList has 2 packages
        network.posts.clear();
        TemuInventoryApi::ShipmentPackage splitPkg1;
        splitPkg1.trackingNumber = QStringLiteral("FR111");
        splitPkg1.carrierName    = QStringLiteral("Amazon Logistics");
        splitPkg1.items = {{QStringLiteral("PO-069-SPLIT"), QStringLiteral("069-SPLIT-1"), 602001, 171001, 1}};

        TemuInventoryApi::ShipmentPackage splitPkg2;
        splitPkg2.trackingNumber = QStringLiteral("FR222");
        splitPkg2.carrierName    = QStringLiteral("Colissimo");
        splitPkg2.items = {{QStringLiteral("PO-069-SPLIT"), QStringLiteral("069-SPLIT-2"), 602002, 171002, 1}};

        QList<TemuInventoryApi::ShipmentPackage> pkgs2{splitPkg1, splitPkg2};
        done = false;
        ok = false;
        auto run2 = [&]() -> QCoro::Task<void> {
            ok = co_await api.shipPackages(pkgs2, QStringLiteral("FR"));
            done = true;
        };
        auto task2 = run2();
        QTRY_VERIFY_WITH_TIMEOUT(done, 3000);
        QVERIFY2(ok, qPrintable(api.lastError()));

        confirmPosts.clear();
        for (const QJsonObject &p : network.posts) {
            if (p.value(QStringLiteral("type")).toString() == QStringLiteral("bg.logistics.shipment.v2.confirm"))
                confirmPosts.append(p);
        }
        QCOMPARE(confirmPosts.size(), 1);
        const QJsonObject &req2 = confirmPosts.first();
        QCOMPARE(req2.value(QStringLiteral("sendType")).toInt(), 1);
        const QJsonArray sendList2 = req2.value(QStringLiteral("sendRequestList")).toArray();
        QCOMPARE(sendList2.size(), 2);
        QCOMPARE(sendList2[0].toObject().value(QStringLiteral("carrierId")).toVariant().toLongLong(), 998264966LL);
        QCOMPARE(sendList2[0].toObject().value(QStringLiteral("trackingNumber")).toString(), QStringLiteral("FR111"));
        QCOMPARE(sendList2[1].toObject().value(QStringLiteral("carrierId")).toVariant().toLongLong(), 12345LL);
        QCOMPARE(sendList2[1].toObject().value(QStringLiteral("trackingNumber")).toString(), QStringLiteral("FR222"));
    }
};

QTEST_GUILESS_MAIN(TableMarketplaceProductsTests)
#include "tst_tablemarketplaceproducts.moc"
