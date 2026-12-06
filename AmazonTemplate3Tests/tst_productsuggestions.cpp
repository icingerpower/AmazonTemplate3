#pragma GCC optimize("O1")
#include <QtTest>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QHBoxLayout>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QPushButton>
#include <QSignalSpy>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTableView>
#include <QTableWidget>
#include <QTemporaryDir>

#include "../../common/workingdirectory/WorkingDirectoryManager.h"
#include "gui/DialogSuggestProducts.h"
#include "gui/panes/PaneMarketplaces.h"
#include "marketplaces/MarketplaceInventoryCache.h"
#include "marketplaces/ProductSuggestionEngine.h"
#include "marketplaces/TableMarketplaceProducts.h"
#include "marketplaces/TableSuggestedProducts.h"
#include "pricing/AmazonDataCache.h"

namespace {

SkuCatalogMeta makeMeta(const QString &sku,
                        const QString &asin,
                        const QString &parentSku,
                        const QString &productType,
                        const QString &color,
                        const QString &size,
                        const QString &title = {})
{
    SkuCatalogMeta m;
    m.sku             = sku;
    m.asin            = asin;
    m.parentSku       = parentSku;
    m.productType     = productType;
    m.color           = color;
    m.size            = size;
    m.hasListingFetch = true;
    if (!title.isEmpty())
        m.applyTitle(title, QStringLiteral("EN"));
    return m;
}

QJsonObject makeListingBody(const QString &mpId,
                            const QString &asin,
                            const QString &productType,
                            const QString &title,
                            const QString &parentSku,
                            const QString &color,
                            const QString &size)
{
    QJsonObject summary{
        {QStringLiteral("marketplaceId"), mpId},
        {QStringLiteral("asin"),          asin},
        {QStringLiteral("productType"),   productType},
        {QStringLiteral("itemName"),      title},
    };
    QJsonObject attrs;
    if (!parentSku.isEmpty()) {
        attrs.insert(QStringLiteral("child_parent_sku_relationship"),
                     QJsonArray{QJsonObject{{QStringLiteral("parent_sku"), parentSku}}});
    }
    if (!color.isEmpty()) {
        attrs.insert(QStringLiteral("color_name"),
                     QJsonArray{QJsonObject{{QStringLiteral("value"), color}}});
    }
    if (!size.isEmpty()) {
        attrs.insert(QStringLiteral("size"),
                     QJsonArray{QJsonObject{{QStringLiteral("value"), size}}});
    }
    return QJsonObject{
        {QStringLiteral("summaries"),  QJsonArray{summary}},
        {QStringLiteral("attributes"), attrs},
    };
}

} // namespace

class ProductSuggestionTests : public QObject
{
    Q_OBJECT

private slots:
    void qualifiesBySingleColorAndDisplaysBestColorStatsOnly()
    {
        QList<StockRecord> inv;
        QHash<QString, SkuCatalogMeta> meta;
        QHash<QString, int> sales30;

        // 1. P-BOOT-SPLIT: 3 sizes >=2 in Black + 3 sizes >=2 in Brown -> 6 sizes across
        //    colors, but NO single color has 5 sizes >=2 -> must NOT qualify!
        for (int i = 0; i < 3; ++i) {
            const QString sz = QString::number(37 + i);
            const QString sBlk = QStringLiteral("SPLIT-BLK-%1").arg(sz);
            const QString sBrn = QStringLiteral("SPLIT-BRN-%1").arg(sz);
            inv.append({sBlk, QStringLiteral("B0SPLB%1").arg(i), 4, 0, {}});
            inv.append({sBrn, QStringLiteral("B0SPLR%1").arg(i), 4, 0, {}});
            meta.insert(sBlk.toLower(), makeMeta(sBlk, QStringLiteral("B0SPLB%1").arg(i),
                                                 QStringLiteral("P-BOOT-SPLIT"),
                                                 QStringLiteral("BOOT"), QStringLiteral("Black"), sz));
            meta.insert(sBrn.toLower(), makeMeta(sBrn, QStringLiteral("B0SPLR%1").arg(i),
                                                 QStringLiteral("P-BOOT-SPLIT"),
                                                 QStringLiteral("BOOT"), QStringLiteral("Brown"), sz));
        }

        // 2. P-BOOT-MULTI:
        //    - Beige: 6 total sizes, only 2 have >=2 stock, 80 monthly sales (fails minSizes=5!)
        //    - White: 7 total sizes, 6 have >=2 stock, 4 monthly sales (qualifies)
        //    - Black: 7 total sizes, 5 have >=2 stock, 25 monthly sales (qualifies & higher sales!)
        for (int i = 0; i < 6; ++i) {
            const QString sz  = QString::number(36 + i);
            const QString sku = QStringLiteral("MULTI-BGE-%1").arg(sz);
            inv.append({sku, QStringLiteral("B0MBGE%1").arg(i), (i < 2 ? 3 : 1), 0, {}});
            meta.insert(sku.toLower(), makeMeta(sku, QStringLiteral("B0MBGE%1").arg(i),
                                                QStringLiteral("P-BOOT-MULTI"),
                                                QStringLiteral("BOOT"), QStringLiteral("Beige"), sz,
                                                QStringLiteral("Women Ankle Boot")));
            if (i == 0)
                sales30.insert(sku.toLower(), 80);
        }
        for (int i = 0; i < 7; ++i) {
            const QString sz  = QString::number(36 + i);
            const QString sku = QStringLiteral("MULTI-WHT-%1").arg(sz);
            inv.append({sku, QStringLiteral("B0MWHT%1").arg(i), (i < 6 ? 3 : 0), 0, {}});
            meta.insert(sku.toLower(), makeMeta(sku, QStringLiteral("B0MWHT%1").arg(i),
                                                QStringLiteral("P-BOOT-MULTI"),
                                                QStringLiteral("BOOT"), QStringLiteral("White"), sz,
                                                QStringLiteral("Women Ankle Boot")));
            if (i == 0)
                sales30.insert(sku.toLower(), 4);
        }
        for (int i = 0; i < 7; ++i) {
            const QString sz  = QString::number(36 + i);
            const QString sku = QStringLiteral("MULTI-BLK-%1").arg(sz);
            inv.append({sku, QStringLiteral("B0MBLK%1").arg(i), (i < 5 ? 4 : 1), 0, {}});
            meta.insert(sku.toLower(), makeMeta(sku, QStringLiteral("B0MBLK%1").arg(i),
                                                QStringLiteral("P-BOOT-MULTI"),
                                                QStringLiteral("BOOT"), QStringLiteral("Black"), sz,
                                                QStringLiteral("Women Ankle Boot")));
            if (i < 5)
                sales30.insert(sku.toLower(), 5); // 5 * 5 = 25 units in Black
        }

        const QList<SuggestedProduct> res = ProductSuggestionEngine::computeSuggestions(
            inv, meta, {{QStringLiteral("BOOT"), 5, 2}}, {}, sales30, /*salesKnown=*/true);

        // One row per parent product; P-BOOT-SPLIT excluded
        QCOMPARE(res.size(), 1);
        const SuggestedProduct &p = res.first();
        QCOMPARE(p.displaySku, QStringLiteral("P-BOOT-MULTI"));
        QCOMPARE(p.productType, QStringLiteral("BOOT"));
        QCOMPARE(p.bestColor, QStringLiteral("Black"));

        // Statistics must reflect ONLY Black (not summed with White or Beige)
        QCOMPARE(p.totalSizes, 7);
        QCOMPARE(p.qualifyingSizes, 5);
        QCOMPARE(p.totalAvailableUnits, 5 * 4 + 2 * 1);
        QCOMPARE(p.monthlySales30d, 25);
        QVERIFY(p.representativeAsin.startsWith(QStringLiteral("B0MBLK")));
    }

    void perProductTypeRulesAndRefurbishedOrParentFiltering()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QDir workDir(tempDir.path());
        const QString accountId = QStringLiteral("SELLER_EU|");
        const QString frMp = QStringLiteral("A13V1IB3VIYZZH");

        AmazonDataCache dataCache(workDir, accountId);
        const qint64 now = QDateTime::currentSecsSinceEpoch();

        // Populate 4 sizes of P-SANDAL-01 in AmazonDataCache ("listing") with explicit parentSku,
        // and 1 sibling size in stores/A13V1IB3VIYZZH.json WITHOUT parentSku -> stem bridge merges all 5!
        QList<StockRecord> inv;
        for (int i = 0; i < 4; ++i) {
            const QString sz   = QString::number(37 + i);
            const QString sku  = QStringLiteral("SANDAL-01-TAN-%1").arg(sz);
            const QString asin = QStringLiteral("B0SND0%1").arg(i);
            inv.append({sku, asin, 2, 0, {}});
            const QJsonObject body = makeListingBody(
                frMp, asin, QStringLiteral("SANDAL"), QStringLiteral("Summer Strap Sandal"),
                QStringLiteral("P-SANDAL-01"), QStringLiteral("Tan"), sz);
            QVERIFY(dataCache.write(QStringLiteral("listing"),
                                    AmazonDataCache::listingKey(frMp, sku),
                                    QJsonObject{{QStringLiteral("sku"), sku},
                                                {QStringLiteral("marketplace"), frMp},
                                                {QStringLiteral("exists"), true},
                                                {QStringLiteral("price"), 29.99},
                                                {QStringLiteral("body"), body}},
                                    now));
        }

        // 5th size in stores/A13V1IB3VIYZZH.json (no parentSku field)
        inv.append({QStringLiteral("SANDAL-01-TAN-41"), QStringLiteral("B0SND04"), 2, 0, {}});
        workDir.mkpath(QStringLiteral("stores"));
        {
            QFile f(workDir.filePath(QStringLiteral("stores/%1.json").arg(frMp)));
            QVERIFY(f.open(QIODevice::WriteOnly));
            const QJsonArray storeItems{
                QJsonObject{
                    {QStringLiteral("sku"),       QStringLiteral("SANDAL-01-TAN-41")},
                    {QStringLiteral("asin"),      QStringLiteral("B0SND04")},
                    {QStringLiteral("title"),     QStringLiteral("Sandale Été")},
                    {QStringLiteral("category"),  QStringLiteral("SANDAL")},
                    {QStringLiteral("color"),     QStringLiteral("Tan")},
                    {QStringLiteral("sizeValue"), QStringLiteral("41")},
                }
            };
            f.write(QJsonDocument(storeItems).toJson());
        }

        // Refurbished SKU ("amzn.gr.*") and virtual parent SKU must be ignored
        inv.append({QStringLiteral("amzn.gr.SANDAL-01-TAN-42-GD"), QStringLiteral("B0SND05"), 10, 0, {}});
        inv.append({QStringLiteral("P-SANDAL-01"), QStringLiteral("B0PARENT"), 10, 0, {}});
        {
            QJsonObject parentBody{
                {QStringLiteral("summaries"), QJsonArray{QJsonObject{
                    {QStringLiteral("marketplaceId"), frMp},
                    {QStringLiteral("productType"), QStringLiteral("SANDAL")},
                }}},
                {QStringLiteral("attributes"), QJsonObject{
                    {QStringLiteral("parentage_level"),
                     QJsonArray{QJsonObject{{QStringLiteral("value"), QStringLiteral("parent")}}}}
                }}
            };
            QVERIFY(dataCache.write(QStringLiteral("listing"),
                                    AmazonDataCache::listingKey(frMp, QStringLiteral("P-SANDAL-01")),
                                    QJsonObject{{QStringLiteral("sku"), QStringLiteral("P-SANDAL-01")},
                                                {QStringLiteral("marketplace"), frMp},
                                                {QStringLiteral("exists"), true},
                                                {QStringLiteral("body"), parentBody}},
                                    now));
        }

        const QHash<QString, SkuCatalogMeta> loadedMeta =
            ProductSuggestionEngine::loadLocalCatalogMeta(workDir, accountId, inv);
        QVERIFY(ProductSuggestionEngine::skusMissingMetadata(inv, loadedMeta).isEmpty());

        const QList<ProductTypeSummary> types =
            ProductSuggestionEngine::summarizeProductTypes(inv, loadedMeta);
        QCOMPARE(types.size(), 1);
        QCOMPARE(types[0].productType, QStringLiteral("SANDAL"));
        QCOMPARE(types[0].productCount, 1);
        QCOMPARE(types[0].inStockSkuCount, 5);

        // With minSizes=5, minUnits=2 -> qualifies with exactly 5 sizes (refurbished & parent excluded)
        const QList<SuggestedProduct> resPass = ProductSuggestionEngine::computeSuggestions(
            inv, loadedMeta, {{QStringLiteral("SANDAL"), 5, 2}}, {}, {}, false);
        QCOMPARE(resPass.size(), 1);
        QCOMPARE(resPass[0].displaySku, QStringLiteral("P-SANDAL-01"));
        QCOMPARE(resPass[0].totalSizes, 5);
        QCOMPARE(resPass[0].qualifyingSizes, 5);

        // With minUnits=3 -> fails since each size has 2 units
        const QList<SuggestedProduct> resFail = ProductSuggestionEngine::computeSuggestions(
            inv, loadedMeta, {{QStringLiteral("SANDAL"), 5, 3}}, {}, {}, false);
        QVERIFY(resFail.isEmpty());
    }

    void sortsUnlistedFirstThenPartialMarketplaceThenMostAmazonSold()
    {
        QList<StockRecord> inv;
        QHash<QString, SkuCatalogMeta> meta;
        QHash<QString, int> sales30;

        auto addProduct = [&](const QString &parentSku, int monthlySales) {
            const QString sku  = parentSku + QStringLiteral("-BLK-38");
            const QString asin = QStringLiteral("B0") + parentSku.right(6);
            inv.append({sku, asin, 5, 0, {}});
            meta.insert(sku.toLower(), makeMeta(sku, asin, parentSku,
                                                QStringLiteral("BOOT"),
                                                QStringLiteral("Black"),
                                                QStringLiteral("38"),
                                                parentSku + QStringLiteral(" Title")));
            sales30.insert(sku.toLower(), monthlySales);
        };

        addProduct(QStringLiteral("P-UNLISTED-LOW"),     8);
        addProduct(QStringLiteral("P-UNLISTED-HIGH"),    40);
        addProduct(QStringLiteral("P-TEMU-ONLY-HIGH"),   100);
        addProduct(QStringLiteral("P-TIKTOK-ONLY-LOW"),  20);
        addProduct(QStringLiteral("P-BOTH-PLATFORMS"),   500);

        TargetPlatformInventory temu;
        temu.platformId          = QStringLiteral("temu");
        temu.platformDisplayName = QStringLiteral("Temu");
        temu.stores = {
            {QStringLiteral("temu_FR"), QStringLiteral("Temu FR"), QStringLiteral("FR"),
             {QStringLiteral("p-temu-only-high-blk-38"), QStringLiteral("p-both-platforms-blk-38")}},
            {QStringLiteral("temu_DE"), QStringLiteral("Temu DE"), QStringLiteral("DE"),
             {QStringLiteral("p-both-platforms-blk-38")}},
        };

        TargetPlatformInventory tiktok;
        tiktok.platformId          = QStringLiteral("tiktok_shop");
        tiktok.platformDisplayName = QStringLiteral("TikTok Shop");
        tiktok.stores = {
            {QStringLiteral("tiktok_FR"), QStringLiteral("TikTok FR"), QStringLiteral("FR"),
             {QStringLiteral("p-tiktok-only-low-blk-38"), QStringLiteral("p-both-platforms-blk-38")}},
        };

        const QList<SuggestedProduct> res = ProductSuggestionEngine::computeSuggestions(
            inv, meta, {{QStringLiteral("BOOT"), 1, 2}}, {temu, tiktok}, sales30, true);

        QCOMPARE(res.size(), 5);
        // 0 external platforms first, ordered by sales desc (40, then 8)
        QCOMPARE(res[0].displaySku, QStringLiteral("P-UNLISTED-HIGH"));
        QVERIFY(res[0].listedPlatformNames.isEmpty());
        QCOMPARE(res[1].displaySku, QStringLiteral("P-UNLISTED-LOW"));
        QVERIFY(res[1].listedPlatformNames.isEmpty());

        // 1 external platform second, ordered by sales desc (100, then 20)
        QCOMPARE(res[2].displaySku, QStringLiteral("P-TEMU-ONLY-HIGH"));
        QCOMPARE(res[2].listedPlatformNames, QStringList{QStringLiteral("Temu")});
        QCOMPARE(res[3].displaySku, QStringLiteral("P-TIKTOK-ONLY-LOW"));
        QCOMPARE(res[3].listedPlatformNames, QStringList{QStringLiteral("TikTok Shop")});

        // All 2 external platforms last
        QCOMPARE(res[4].displaySku, QStringLiteral("P-BOTH-PLATFORMS"));
        QCOMPARE(res[4].listedPlatformNames,
                 (QStringList{QStringLiteral("Temu"), QStringLiteral("TikTok Shop")}));

        // Verify TableSuggestedProducts formatting & tooltips
        TableSuggestedProducts model;
        model.setProducts(res);
        QCOMPARE(model.rowCount(), 5);
        QCOMPARE(model.columnCount(), int(TableSuggestedProducts::ColCount));
        QCOMPARE(model.data(model.index(0, TableSuggestedProducts::ColSizes)).toString(),
                 QStringLiteral("1 / 1"));
        QCOMPARE(model.data(model.index(0, TableSuggestedProducts::ColMonthlySales)).toString(),
                 QStringLiteral("40"));
        QCOMPARE(model.data(model.index(0, TableSuggestedProducts::ColMarketplaces)).toString(),
                 QStringLiteral("—"));
        QCOMPARE(model.data(model.index(4, TableSuggestedProducts::ColMarketplaces)).toString(),
                 QStringLiteral("Temu, TikTok Shop"));
        QVERIFY(model.data(model.index(4, TableSuggestedProducts::ColMarketplaces), Qt::ToolTipRole)
                    .toString().contains(QStringLiteral("Temu: FR, DE")));

        // Verify thumbnail DecorationRole update
        QImage redImg(20, 20, QImage::Format_RGB32);
        redImg.fill(Qt::red);
        model.updateImageForAsin(res[0].representativeAsin, redImg, QStringLiteral("/tmp/fake.jpg"));
        QVERIFY(model.data(model.index(0, TableSuggestedProducts::ColImage), Qt::DecorationRole)
                    .value<QImage>().width() > 0);
    }

    void snapshotSaveLoadAndDialogEndToEnd()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        WorkingDirectoryManager::instance()->setWorkingDir(tempDir.path());
        const QDir workDir = WorkingDirectoryManager::instance()->workingDir();

        auto settings = WorkingDirectoryManager::instance()->settings();
        settings->setValue(QStringLiteral("AmazonApi/eu/sellerId"), QStringLiteral("SELLER_EU"));
        const QString accountId = QStringLiteral("SELLER_EU|");
        const QString frMp = QStringLiteral("A13V1IB3VIYZZH");

        // Initially PaneMarketplaces has both new buttons disabled
        PaneMarketplaces pane;
        auto *btnSuggest    = pane.findChild<QPushButton *>(QStringLiteral("buttonSuggestProducts"));
        auto *btnViewLatest = pane.findChild<QPushButton *>(QStringLiteral("buttonViewLatestSuggestions"));
        QVERIFY(btnSuggest != nullptr);
        QVERIFY(btnViewLatest != nullptr);
        QVERIFY(!btnSuggest->isEnabled());
        QVERIFY(!btnViewLatest->isEnabled());

        // Seed cached listing metadata + 30-day sales report in AmazonDataCache so
        // DialogSuggestProducts runs completely offline with zero HTTP calls.
        AmazonDataCache dataCache(workDir, accountId);
        const qint64 now = QDateTime::currentSecsSinceEpoch();

        QList<StockRecord> sourceInv;
        QJsonObject salesCounts;
        for (int i = 0; i < 5; ++i) {
            const QString sz   = QString::number(37 + i);
            const QString sku  = QStringLiteral("BOOT-77-BLK-%1").arg(sz);
            const QString asin = QStringLiteral("B0BT770%1").arg(i);
            sourceInv.append({sku, asin, 3, 0, {}});
            salesCounts.insert(sku.toLower(), 6); // 5 * 6 = 30 monthly sales
            const QJsonObject body = makeListingBody(
                frMp, asin, QStringLiteral("BOOT"), QStringLiteral("Leather Winter Boot"),
                QStringLiteral("P-BOOT-77"), QStringLiteral("Black"), sz);
            QVERIFY(dataCache.write(QStringLiteral("listing"),
                                    AmazonDataCache::listingKey(frMp, sku),
                                    QJsonObject{{QStringLiteral("sku"), sku},
                                                {QStringLiteral("marketplace"), frMp},
                                                {QStringLiteral("exists"), true},
                                                {QStringLiteral("body"), body}},
                                    now));
        }
        QVERIFY(dataCache.write(QStringLiteral("sales30Report"), QStringLiteral("EU"),
                                QJsonObject{{QStringLiteral("days"), 30},
                                            {QStringLiteral("skuCounts"), salesCounts}},
                                now));

        TargetPlatformInventory temu;
        temu.platformId          = QStringLiteral("temu");
        temu.platformDisplayName = QStringLiteral("Temu");
        temu.stores.append({QStringLiteral("temu_FR"), QStringLiteral("Temu FR"),
                            QStringLiteral("FR"), {}});

        DialogSuggestProducts wizard(workDir, sourceInv, {temu});
        connect(&wizard, &DialogSuggestProducts::resultsSaved,
                &pane, &PaneMarketplaces::_refreshLatestSuggestionsButton);

        // Step 1: BOOT is discovered; Next starts disabled until BOOT is checked
        QTRY_VERIFY_WITH_TIMEOUT(!wizard.m_busy && wizard.m_typesTable->rowCount() == 1, 2000);
        QCOMPARE(wizard.m_stack->currentIndex(), 0);
        QVERIFY(!wizard.m_nextBtn->isEnabled());
        wizard.m_typesTable->item(0, 0)->setCheckState(Qt::Checked);
        QVERIFY(wizard.m_nextBtn->isEnabled());

        // Advance to Step 2 and configure 5 sizes / 2 units
        wizard._onNext();
        QCOMPARE(wizard.m_stack->currentIndex(), 1);
        QCOMPARE(wizard.m_rulesTable->rowCount(), 1);
        qobject_cast<QSpinBox *>(wizard.m_rulesTable->cellWidget(0, 1))->setValue(5);
        qobject_cast<QSpinBox *>(wizard.m_rulesTable->cellWidget(0, 2))->setValue(2);

        // Advance to Step 3: computes suggestions using cached 30d sales
        wizard._onNext();
        QCOMPARE(wizard.m_stack->currentIndex(), 2);
        QTRY_VERIFY_WITH_TIMEOUT(!wizard.m_busy && wizard.m_resultsModel->rowCount() == 1, 2000);

        const SuggestedProduct &found = wizard.m_resultsModel->products().first();
        QCOMPARE(found.displaySku, QStringLiteral("P-BOOT-77"));
        QCOMPARE(found.totalSizes, 5);
        QCOMPARE(found.qualifyingSizes, 5);
        QCOMPARE(found.monthlySales30d, 30);
        QVERIFY(found.listedPlatformNames.isEmpty());

        // Save snapshot directly via ProductSuggestionEngine and emit signal (avoids modal QMessageBox)
        SavedSuggestionSnapshot snap;
        snap.savedAtUtc              = QDateTime::currentDateTimeUtc();
        snap.rules                   = wizard.m_lastComputedRules;
        snap.configuredPlatformNames = {QStringLiteral("Temu")};
        snap.products                = wizard.m_resultsModel->products();
        QString err;
        QVERIFY2(ProductSuggestionEngine::saveSnapshot(workDir, snap, &err), qPrintable(err));
        emit wizard.resultsSaved();

        // PaneMarketplaces "View latest results" button is now enabled!
        QVERIFY(btnViewLatest->isEnabled());

        // Reload snapshot and open in View-only mode
        SavedSuggestionSnapshot loaded;
        QVERIFY2(ProductSuggestionEngine::loadSnapshot(workDir, &loaded, &err), qPrintable(err));
        QCOMPARE(loaded.rules.size(), 1);
        QCOMPARE(loaded.rules[0].productType, QStringLiteral("BOOT"));
        QCOMPARE(loaded.products.size(), 1);
        QCOMPARE(loaded.products[0].displaySku, QStringLiteral("P-BOOT-77"));
        QCOMPARE(loaded.products[0].monthlySales30d, 30);

        DialogSuggestProducts viewer(workDir, loaded);
        QCOMPARE(viewer.m_stack->currentIndex(), 2);
        QVERIFY(viewer.m_backBtn->isHidden());
        QVERIFY(viewer.m_nextBtn->isHidden());
        QVERIFY(viewer.m_saveResultsBtn->isHidden());
        QCOMPARE(viewer.m_resultsModel->rowCount(), 1);
    }

    void loadCacheRestoresInventoryAndEnablesSuggestProducts()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        WorkingDirectoryManager::instance()->setWorkingDir(tempDir.path());
        const QDir workDir = WorkingDirectoryManager::instance()->workingDir();

        // 1. Fresh pane with no cache on disk -> Load cache & Suggest product to list disabled
        {
            PaneMarketplaces emptyPane;
            auto *btnLoadCache = emptyPane.findChild<QPushButton *>(QStringLiteral("buttonLoadCache"));
            auto *btnLoad      = emptyPane.findChild<QPushButton *>(QStringLiteral("buttonLoad"));
            auto *btnSuggest   = emptyPane.findChild<QPushButton *>(QStringLiteral("buttonSuggestProducts"));
            QVERIFY(btnLoadCache != nullptr);
            QVERIFY(btnLoad != nullptr);
            QVERIFY(btnSuggest != nullptr);
            QVERIFY(!btnLoadCache->isEnabled());
            QVERIFY(!btnSuggest->isEnabled());

            // Verify Load cache is placed directly before Load in the toolbar layout
            auto *toolbar = emptyPane.findChild<QHBoxLayout *>(QStringLiteral("horizontalLayout"));
            QVERIFY(toolbar != nullptr);
            QCOMPARE(toolbar->indexOf(btnLoadCache) + 1, toolbar->indexOf(btnLoad));
        }

        // 2. Save a full inventory snapshot (as produced by Load)
        MarketplaceInventorySnapshot snap;
        snap.savedAtUtc = QDateTime::currentDateTimeUtc();
        snap.sourceInventory = {
            {QStringLiteral("SKU-TEMU-1"),     QStringLiteral("B0001"), 12, 5, QStringLiteral("Listed Boot")},
            {QStringLiteral("SKU-UNLISTED-1"), QStringLiteral("B0002"),  8, 0, QStringLiteral("Unlisted Sandal")},
        };
        snap.sourceSales90dBySku = {
            {QStringLiteral("SKU-TEMU-1"), 18},
        };
        CachedStoreSnapshot temuFr;
        temuFr.storeId             = QStringLiteral("temu_FR_Main");
        temuFr.storeLabel          = QStringLiteral("Temu FR – Main");
        temuFr.countryCode         = QStringLiteral("FR");
        temuFr.platformId          = QStringLiteral("temu");
        temuFr.platformDisplayName = QStringLiteral("Temu");
        temuFr.qtyBySku            = {{QStringLiteral("SKU-TEMU-1"), 4}};
        temuFr.sales90dBySku       = {{QStringLiteral("SKU-TEMU-1"), 6}};
        temuFr.productNamesBySku   = {{QStringLiteral("SKU-TEMU-1"), QStringLiteral("Botte FR")}};

        CachedStoreSnapshot temuDe;
        temuDe.storeId             = QStringLiteral("temu_DE_Main");
        temuDe.storeLabel          = QStringLiteral("Temu DE – Main");
        temuDe.countryCode         = QStringLiteral("DE");
        temuDe.platformId          = QStringLiteral("temu");
        temuDe.platformDisplayName = QStringLiteral("Temu");
        temuDe.qtyBySku            = {{QStringLiteral("SKU-TEMU-1"), 3}};
        snap.stores = {temuFr, temuDe};

        QString err;
        QVERIFY2(MarketplaceInventoryCache::save(workDir, snap, &err), qPrintable(err));
        QVERIFY(MarketplaceInventoryCache::hasCache(workDir));

        // 3. Simulate restart: new PaneMarketplaces sees cache -> Load cache enabled
        PaneMarketplaces restartedPane;
        auto *btnLoadCache = restartedPane.findChild<QPushButton *>(QStringLiteral("buttonLoadCache"));
        auto *btnSuggest   = restartedPane.findChild<QPushButton *>(QStringLiteral("buttonSuggestProducts"));
        QVERIFY(btnLoadCache->isEnabled());
        QVERIFY(!btnSuggest->isEnabled());

        // Click Load cache -> restores table, full source inventory, target platforms, and enables Suggest
        btnLoadCache->click();

        QVERIFY(btnSuggest->isEnabled());
        QCOMPARE(restartedPane.m_sourceInventory.size(), 2);
        QCOMPARE(restartedPane.m_targetPlatformInventories.size(), 1);
        QCOMPARE(restartedPane.m_targetPlatformInventories[0].platformId, QStringLiteral("temu"));
        QCOMPARE(restartedPane.m_targetPlatformInventories[0].stores.size(), 2);

        QVERIFY(restartedPane.m_model != nullptr);
        QCOMPARE(restartedPane.m_model->rowCount(), 1);
        QCOMPARE(restartedPane.m_model->storeCount(), 2);
        QCOMPARE(restartedPane.m_model->amazonQtyForSku(QStringLiteral("SKU-TEMU-1")), 12);

        // 4. Clearing cache removes file and disables Load cache
        QVERIFY(MarketplaceInventoryCache::clear(workDir));
        restartedPane._refreshLoadCacheButton();
        QVERIFY(!btnLoadCache->isEnabled());
    }
};

QTEST_MAIN(ProductSuggestionTests)
#include "tst_productsuggestions.moc"
