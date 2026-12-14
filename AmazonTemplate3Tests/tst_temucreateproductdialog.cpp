#include <QtTest>
#include <QApplication>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDir>
#include <QEventLoop>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QSettings>
#include <QSplitter>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QTreeWidget>

#include "AbstractCli.h"
#include "gui/DialogTemuCreateProduct.h"
#include "workingdirectory/WorkingDirectoryManager.h"

namespace {

class FakeTemuCli : public AbstractCli
{
public:
    explicit FakeTemuCli(QString name, bool canImages = false)
        : m_name(std::move(name)), m_canImages(canImages) {}

    QString getName() const override { return m_name; }
    QString getDescription() const override { return m_name; }
    bool canGenSvg() const override { return true; }
    bool canGenImages() const override { return m_canImages; }
    bool canGenVideosFromText() const override { return false; }
    bool canGenVideoFromImages() const override { return false; }
    QString getExecutable() const override { return QStringLiteral("fake-cli"); }

private:
    QString m_name;
    bool m_canImages;
};

class FakeTemuReply : public QNetworkReply
{
public:
    FakeTemuReply(const QNetworkRequest &req, const QByteArray &payload, QObject *parent = nullptr)
        : QNetworkReply(parent), m_data(payload)
    {
        setRequest(req);
        setUrl(req.url());
        setOperation(QNetworkAccessManager::PostOperation);
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
        setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        open(QIODevice::ReadOnly);
        QTimer::singleShot(0, this, [this]() {
            setFinished(true);
            emit readyRead();
            emit finished();
        });
    }

    void abort() override {}
    qint64 bytesAvailable() const override { return m_data.size() - m_pos + QIODevice::bytesAvailable(); }

protected:
    qint64 readData(char *data, qint64 maxSize) override
    {
        const qint64 avail = m_data.size() - m_pos;
        if (avail <= 0)
            return -1;
        const qint64 n = qMin(avail, maxSize);
        memcpy(data, m_data.constData() + m_pos, static_cast<size_t>(n));
        m_pos += n;
        return n;
    }

private:
    QByteArray m_data;
    qint64 m_pos = 0;
};

class FakeTemuNam : public QNetworkAccessManager
{
public:
    struct RecordedCall {
        QString token;
        QString type;
        qint64  goodsId = 0;
        int     onsale = -1;
    };

    QHash<QString, qint64> goodsByToken;   // token → goodsId (0/missing = deleted or absent)
    QSet<QString>          onSaleTokens;   // tokens whose delete fails until onsale=0 is sent
    QList<RecordedCall>    calls;

protected:
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &request,
                                 QIODevice *outgoingData) override
    {
        const QByteArray body = outgoingData ? outgoingData->readAll() : QByteArray{};
        const QJsonObject req = QJsonDocument::fromJson(body).object();
        const QString token = req.value(QStringLiteral("access_token")).toString();
        const QString type = req.value(QStringLiteral("type")).toString();
        const qint64 goodsId = req.value(QStringLiteral("goodsId")).toVariant().toLongLong();
        const int onsale = req.contains(QStringLiteral("onsale"))
            ? req.value(QStringLiteral("onsale")).toInt(-1) : -1;
        calls.append({ token, type, goodsId, onsale });

        QJsonObject result;
        if (type == QStringLiteral("temu.local.goods.list.retrieve")) {
            QJsonArray list;
            const qint64 existingId = goodsByToken.value(token, 0);
            if (existingId > 0) {
                QJsonObject g;
                g.insert(QStringLiteral("goodsId"), existingId);
                g.insert(QStringLiteral("catId"), 12345);
                list.append(g);
            }
            result.insert(QStringLiteral("goodsList"), list);
        } else if (type == QStringLiteral("bg.local.goods.detail.query")) {
            result.insert(QStringLiteral("catName"), QStringLiteral("Clothing / Dresses"));
        } else if (type == QStringLiteral("bg.local.goods.template.get")) {
            result.insert(QStringLiteral("templateInfo"), QJsonObject{});
        } else if (type == QStringLiteral("bg.local.goods.sale.status.set")) {
            if (onsale == 0)
                onSaleTokens.remove(token);
            result.insert(QStringLiteral("success"), true);
        } else if (type == QStringLiteral("temu.local.goods.delete")) {
            if (onSaleTokens.contains(token)) {
                result.insert(QStringLiteral("success"), false);
                result.insert(QStringLiteral("errorMsg"),
                              QStringLiteral("Product is currently on sale"));
            } else {
                goodsByToken.remove(token);
                result.insert(QStringLiteral("success"), true);
            }
        }

        QJsonObject resp;
        resp.insert(QStringLiteral("success"), true);
        resp.insert(QStringLiteral("errorCode"), 0);
        resp.insert(QStringLiteral("result"), result);
        return new FakeTemuReply(request, QJsonDocument(resp).toJson(QJsonDocument::Compact), this);
    }
};

DialogTemuCreateProduct::Draft makeSampleDraft(const QString &productDir,
                                               const QString &imagePath)
{
    DialogTemuCreateProduct::Draft draft;
    draft.productDir = productDir;
    draft.amazonProductType = QStringLiteral("DRESS");
    draft.parentSku = QStringLiteral("PARENT-SKU-1");
    draft.title = QStringLiteral("Sample Product Title");
    draft.bulletPoints = { QStringLiteral("Bullet 1"), QStringLiteral("Bullet 2") };
    draft.description = QStringLiteral("Sample description");
    draft.brand = QStringLiteral("SampleBrand");
    if (!imagePath.isEmpty()) {
        draft.imagePaths << imagePath;
        draft.galleryByColor.insert(QString{}, QStringList{ imagePath });
    }
    DialogTemuCreateProduct::Draft::Sku sku;
    sku.outSkuSn = QStringLiteral("CHILD-SKU-1");
    sku.asin = QStringLiteral("B000000001");
    sku.color = QStringLiteral("Black");
    sku.size = QStringLiteral("M");
    draft.skus << sku;
    return draft;
}

} // namespace

class TemuCreateProductDialogTests : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_settingsDir;
    QTemporaryDir m_workDir;

private slots:
    void initTestCase()
    {
        QVERIFY(m_settingsDir.isValid());
        QVERIFY(m_workDir.isValid());
        QCoreApplication::setOrganizationName(QStringLiteral("AmazonTemplate3Tests"));
        QCoreApplication::setApplicationName(QStringLiteral("TemuCreateProductDialogTests"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settingsDir.path());
        WorkingDirectoryManager::instance()->setWorkingDir(m_workDir.path());
    }

    void init()
    {
        QSettings st;
        st.clear();
        st.sync();
    }

    void test_splittersCollapsibleAndFreelyResizable()
    {
        QTemporaryDir prodDir;
        QVERIFY(prodDir.isValid());
        const QString imgPath = QDir(prodDir.path()).filePath(QStringLiteral("main.png"));
        QImage img(600, 600, QImage::Format_RGB32);
        img.fill(Qt::darkBlue);
        QVERIFY(img.save(imgPath));

        FakeTemuCli cli(QStringLiteral("FastCli"));
        DialogTemuCreateProduct dlg(
            QString{}, QString{}, ImageHostConfig{}, &cli,
            makeSampleDraft(prodDir.path(), imgPath),
            /*stores=*/{}, DialogTemuCreateProduct::AmazonPricingCtx{},
            QList<AbstractCli *>{ &cli });
        dlg.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dlg));
        QCoreApplication::processEvents();

        auto *mainSplit = dlg.findChild<QSplitter *>(QStringLiteral("mainSplitter"));
        auto *topSplit = dlg.findChild<QSplitter *>(QStringLiteral("topSplitter"));
        auto *imageTree = dlg.findChild<QTreeWidget *>(QStringLiteral("imageTree"));
        auto *imagePreview = dlg.findChild<QLabel *>(QStringLiteral("imagePreview"));
        QVERIFY(mainSplit != nullptr);
        QVERIFY(topSplit != nullptr);
        QVERIFY(imageTree != nullptr);
        QVERIFY(imagePreview != nullptr);

        QCOMPARE(mainSplit->count(), 5);
        QCOMPARE(topSplit->count(), 3);
        QVERIFY(mainSplit->childrenCollapsible());
        QVERIFY(topSplit->childrenCollapsible());
        for (int i = 0; i < mainSplit->count(); ++i)
            QVERIFY2(mainSplit->isCollapsible(i), qPrintable(QStringLiteral("mainSplit pane %1 not collapsible").arg(i)));
        for (int i = 0; i < topSplit->count(); ++i)
            QVERIFY2(topSplit->isCollapsible(i), qPrintable(QStringLiteral("topSplit pane %1 not collapsible").arg(i)));

        // Trigger previewing the 600x600 image to verify the pixmap does not lock min size.
        QVERIFY(imageTree->topLevelItemCount() >= 1);
        QTreeWidgetItem *root = imageTree->topLevelItem(0);
        QVERIFY(root->childCount() >= 1);
        imageTree->setCurrentItem(root->child(0));
        QCoreApplication::processEvents();
        QVERIFY(!imagePreview->pixmap().isNull());

        // Each vertical pane must be collapsible to 0 AND resizable down to a small height
        // (well below the old unscrollable ~315px text / 90px variant tree minimums).
        const int totalMain = mainSplit->height();
        QVERIFY(totalMain > 300);
        for (int i = 0; i < mainSplit->count(); ++i) {
            QList<int> collapsed(mainSplit->count(), 0);
            const int other = (i == 0) ? 1 : 0;
            collapsed[other] = totalMain;
            mainSplit->setSizes(collapsed);
            QCoreApplication::processEvents();
            QCOMPARE(mainSplit->sizes().at(i), 0);

            QList<int> smallSizes(mainSplit->count(), 0);
            smallSizes[i] = 40;
            smallSizes[other] = totalMain - 40;
            mainSplit->setSizes(smallSizes);
            QCoreApplication::processEvents();
            QVERIFY2(mainSplit->sizes().at(i) <= 45 && mainSplit->sizes().at(i) >= 35,
                     qPrintable(QStringLiteral("mainSplit pane %1 stuck at %2 (expected ~40)")
                                    .arg(i).arg(mainSplit->sizes().at(i))));
        }

        // Expand topSplit again and verify every horizontal pane (including Preview
        // with the loaded 600x600 image) can collapse to 0 and shrink to 40px.
        mainSplit->setSizes({ totalMain / 2, totalMain / 2, 0, 0, 0 });
        QCoreApplication::processEvents();
        const int totalTop = topSplit->width();
        QVERIFY(totalTop > 300);
        for (int i = 0; i < topSplit->count(); ++i) {
            QList<int> collapsed(topSplit->count(), 0);
            const int other = (i == 0) ? 1 : 0;
            collapsed[other] = totalTop;
            topSplit->setSizes(collapsed);
            QCoreApplication::processEvents();
            QCOMPARE(topSplit->sizes().at(i), 0);

            QList<int> smallSizes(topSplit->count(), 0);
            smallSizes[i] = 40;
            smallSizes[other] = totalTop - 40;
            topSplit->setSizes(smallSizes);
            QCoreApplication::processEvents();
            QVERIFY2(topSplit->sizes().at(i) <= 45 && topSplit->sizes().at(i) >= 35,
                     qPrintable(QStringLiteral("topSplit pane %1 stuck at %2 (expected ~40)")
                                    .arg(i).arg(topSplit->sizes().at(i))));
        }

        // Collapse panes 2, 3, 4, close dialog, and verify state restores on reopen.
        mainSplit->setSizes({ totalMain / 2, totalMain - totalMain / 2, 0, 0, 0 });
        QCoreApplication::processEvents();
        dlg.reject();

        DialogTemuCreateProduct dlg2(
            QString{}, QString{}, ImageHostConfig{}, &cli,
            makeSampleDraft(prodDir.path(), imgPath),
            /*stores=*/{}, DialogTemuCreateProduct::AmazonPricingCtx{},
            QList<AbstractCli *>{ &cli });
        dlg2.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dlg2));
        QCoreApplication::processEvents();
        auto *mainSplit2 = dlg2.findChild<QSplitter *>(QStringLiteral("mainSplitter"));
        QVERIFY(mainSplit2 != nullptr);
        QCOMPARE(mainSplit2->sizes().at(2), 0);
        QCOMPARE(mainSplit2->sizes().at(3), 0);
        QCOMPARE(mainSplit2->sizes().at(4), 0);
        QVERIFY(mainSplit2->sizes().at(0) > 100);
        QVERIFY(mainSplit2->sizes().at(1) > 100);
    }

    void test_cliSelectionPersistedAcrossInstances()
    {
        QTemporaryDir prodDir;
        QVERIFY(prodDir.isValid());

        FakeTemuCli codex(QStringLiteral("Codex"), /*canImages=*/true);
        FakeTemuCli agy(QStringLiteral("Antigravity - Flash"), /*canImages=*/false);
        FakeTemuCli claude(QStringLiteral("Claude"), /*canImages=*/false);
        const QList<AbstractCli *> allClis{ &codex, &agy, &claude };

        // 1) No saved preference: defaults to the passed fallback CLI (Codex).
        {
            DialogTemuCreateProduct dlg(
                QString{}, QString{}, ImageHostConfig{}, &codex,
                makeSampleDraft(prodDir.path(), {}),
                /*stores=*/{}, DialogTemuCreateProduct::AmazonPricingCtx{},
                allClis);
            auto *combo = dlg.findChild<QComboBox *>(QStringLiteral("cliCombo"));
            QVERIFY(combo != nullptr);
            QCOMPARE(combo->count(), 3);
            QCOMPARE(dlg.selectedCli(), &codex);
            QCOMPARE(combo->currentText(), QStringLiteral("Codex"));

            // User switches to faster Antigravity CLI for Temu operations.
            combo->setCurrentIndex(1);
            QCOMPARE(dlg.selectedCli(), &agy);
            QCOMPARE(QSettings().value(QString::fromLatin1(
                         DialogTemuCreateProduct::kSelectedCliSettingsKey)).toString(),
                     QStringLiteral("Antigravity - Flash"));
            dlg.reject();
        }

        // 2) Next instance still receives Codex from PaneSizing, but restores Antigravity.
        {
            DialogTemuCreateProduct dlg2(
                QString{}, QString{}, ImageHostConfig{}, &codex,
                makeSampleDraft(prodDir.path(), {}),
                /*stores=*/{}, DialogTemuCreateProduct::AmazonPricingCtx{},
                allClis);
            auto *combo = dlg2.findChild<QComboBox *>(QStringLiteral("cliCombo"));
            QVERIFY(combo != nullptr);
            QCOMPARE(dlg2.selectedCli(), &agy);
            QCOMPARE(combo->currentText(), QStringLiteral("Antigravity - Flash"));
        }

        // 3) If the saved CLI is unavailable in a later session, fall back cleanly to passed CLI.
        {
            const QList<AbstractCli *> subset{ &codex, &claude };
            DialogTemuCreateProduct dlg3(
                QString{}, QString{}, ImageHostConfig{}, &codex,
                makeSampleDraft(prodDir.path(), {}),
                /*stores=*/{}, DialogTemuCreateProduct::AmazonPricingCtx{},
                subset);
            QCOMPARE(dlg3.selectedCli(), &codex);
        }
    }

    void test_applySelectedPriceCellToAll()
    {
        QTemporaryDir prodDir;
        QVERIFY(prodDir.isValid());

        auto draft = makeSampleDraft(prodDir.path(), {});
        DialogTemuCreateProduct::Draft::Sku sku2;
        sku2.outSkuSn = QStringLiteral("CHILD-SKU-2");
        sku2.asin = QStringLiteral("B000000002");
        sku2.color = QStringLiteral("Blue");
        sku2.size = QStringLiteral("L");
        DialogTemuCreateProduct::Draft::Sku sku3;
        sku3.outSkuSn = QStringLiteral("CHILD-SKU-3");
        sku3.asin = QStringLiteral("B000000003");
        sku3.color = QStringLiteral("Red");
        sku3.size = QStringLiteral("XL");
        draft.skus << sku2 << sku3;

        FakeTemuCli cli(QStringLiteral("FastCli"));
        DialogTemuCreateProduct dlg(
            QString{}, QString{}, ImageHostConfig{}, &cli,
            std::move(draft),
            /*stores=*/{}, DialogTemuCreateProduct::AmazonPricingCtx{},
            QList<AbstractCli *>{ &cli });

        auto *table = dlg.findChild<QTableWidget *>(QStringLiteral("skuTable"));
        auto *applyCellBtn = dlg.findChild<QPushButton *>(QStringLiteral("applyPriceCellBtn"));
        auto *applyRowBtn = dlg.findChild<QPushButton *>(QStringLiteral("applyRowPricesBtn"));
        QVERIFY(table != nullptr);
        QVERIFY(applyCellBtn != nullptr);
        QVERIFY(applyRowBtn != nullptr);
        QCOMPARE(table->rowCount(), 3);

        // Columns: 2 = Base €, 3 = Reference €
        table->item(0, 2)->setText(QStringLiteral("10.00"));
        table->item(0, 3)->setText(QStringLiteral("12.00"));
        table->item(1, 2)->setText(QStringLiteral("15.50"));
        table->item(1, 3)->setText(QStringLiteral("18.60"));
        table->item(2, 2)->setText(QStringLiteral("20.00"));
        table->item(2, 3)->setText(QStringLiteral("24.00"));

        // Apply only Base € from row 1 — Reference € must stay untouched on every row.
        table->setCurrentCell(1, 2);
        applyCellBtn->click();
        QCOMPARE(table->item(0, 2)->text(), QStringLiteral("15.50"));
        QCOMPARE(table->item(1, 2)->text(), QStringLiteral("15.50"));
        QCOMPARE(table->item(2, 2)->text(), QStringLiteral("15.50"));
        QCOMPARE(table->item(0, 3)->text(), QStringLiteral("12.00"));
        QCOMPARE(table->item(1, 3)->text(), QStringLiteral("18.60"));
        QCOMPARE(table->item(2, 3)->text(), QStringLiteral("24.00"));

        // Apply only Reference € from row 2 — Base € must stay untouched on every row.
        table->item(0, 2)->setText(QStringLiteral("11.00"));
        table->setCurrentCell(2, 3);
        applyCellBtn->click();
        QCOMPARE(table->item(0, 3)->text(), QStringLiteral("24.00"));
        QCOMPARE(table->item(1, 3)->text(), QStringLiteral("24.00"));
        QCOMPARE(table->item(2, 3)->text(), QStringLiteral("24.00"));
        QCOMPARE(table->item(0, 2)->text(), QStringLiteral("11.00"));
        QCOMPARE(table->item(1, 2)->text(), QStringLiteral("15.50"));
        QCOMPARE(table->item(2, 2)->text(), QStringLiteral("15.50"));

        // Existing "Apply selected row's prices to all" still copies both columns.
        table->setCurrentCell(0, 2);
        applyRowBtn->click();
        for (int r = 0; r < 3; ++r) {
            QCOMPARE(table->item(r, 2)->text(), QStringLiteral("11.00"));
            QCOMPARE(table->item(r, 3)->text(), QStringLiteral("24.00"));
        }
    }

    void test_temuApiDeleteAndDelistFallback()
    {
        FakeTemuNam fakeNam;
        fakeNam.goodsByToken.insert(QStringLiteral("tok-fr"), 1001);
        fakeNam.goodsByToken.insert(QStringLiteral("tok-de"), 2002);
        fakeNam.onSaleTokens.insert(QStringLiteral("tok-de"));

        auto runBoolTask = [](QCoro::Task<bool> task, bool *outOk) {
            QEventLoop loop;
            QTimer guard;
            guard.setSingleShot(true);
            bool timedOut = false;
            QObject::connect(&guard, &QTimer::timeout, &loop, [&]() {
                timedOut = true;
                loop.quit();
            });
            guard.start(5000);
            bool done = false;
            QCoro::Task<void> w = [](QCoro::Task<bool> inner, bool *res, bool *donePtr, QEventLoop *lp) -> QCoro::Task<void> {
                *res = co_await inner;
                *donePtr = true;
                lp->quit();
                co_return;
            }(std::move(task), outOk, &done, &loop);
            Q_UNUSED(w);
            if (!done && !timedOut)
                loop.exec();
            return done && !timedOut;
        };

        // 1) FR: direct delete succeeds on first call without delisting.
        {
            TemuInventoryApi api(QStringLiteral("k"), QStringLiteral("s"), QStringLiteral("tok-fr"));
            api.setNetworkAccessManager(&fakeNam);
            bool delisted = true;
            bool ok = false;
            QVERIFY(runBoolTask(api.deleteGoodsWithDelistFallback(1001, &delisted), &ok));
            QVERIFY(ok);
            QVERIFY(!delisted);
            QVERIFY(api.lastError().isEmpty());
            QVERIFY(!fakeNam.goodsByToken.contains(QStringLiteral("tok-fr")));
        }

        // 2) DE: first delete returns result.success=false ("on sale"), so
        //    deleteGoodsWithDelistFallback automatically calls onsale=0 and retries.
        {
            TemuInventoryApi api(QStringLiteral("k"), QStringLiteral("s"), QStringLiteral("tok-de"));
            api.setNetworkAccessManager(&fakeNam);
            bool delisted = false;
            bool ok = false;
            QVERIFY(runBoolTask(api.deleteGoodsWithDelistFallback(2002, &delisted), &ok));
            QVERIFY(ok);
            QVERIFY(delisted);
            QVERIFY(api.lastError().isEmpty());
            QVERIFY(!fakeNam.goodsByToken.contains(QStringLiteral("tok-de")));
        }

        int deDelistCalls = 0;
        int deDeleteCalls = 0;
        for (const auto &c : fakeNam.calls) {
            if (c.token == QStringLiteral("tok-de")
                    && c.type == QStringLiteral("bg.local.goods.sale.status.set")
                    && c.goodsId == 2002 && c.onsale == 0)
                ++deDelistCalls;
            if (c.token == QStringLiteral("tok-de")
                    && c.type == QStringLiteral("temu.local.goods.delete")
                    && c.goodsId == 2002)
                ++deDeleteCalls;
        }
        QCOMPARE(deDelistCalls, 1);
        QCOMPARE(deDeleteCalls, 2);
    }

    void test_guessFixVariantNames_reviewKeepFixingAndApply()
    {
        QTemporaryDir prodDir;
        QVERIFY(prodDir.isValid());

        DialogTemuCreateProduct::Draft draft;
        draft.productDir = prodDir.path();
        draft.amazonProductType = QStringLiteral("SANDAL");
        draft.sizeTable = DialogTemuCreateProduct::SizeTable::ShoesFemale;
        draft.title = QStringLiteral("Women Narrow Sandals");
        draft.brand = QStringLiteral("TestBrand");

        DialogTemuCreateProduct::Draft::Sku s1;
        s1.outSkuSn = QStringLiteral("CJYD232938327AZ");
        s1.asin = QStringLiteral("B000000101");
        s1.color = QStringLiteral("Beige");
        s1.size = QStringLiteral("39 EU Schmal");
        s1.colorByCountry = {
            {QStringLiteral("FR"), QStringLiteral("Beige")},
            {QStringLiteral("DE"), QStringLiteral("Beige")},
            {QStringLiteral("IT"), QStringLiteral("Beige")},
            {QStringLiteral("ES"), QStringLiteral("Beige")}
        };
        s1.sizeByCountry = {
            {QStringLiteral("FR"), QStringLiteral("39 EU Étroit")},
            {QStringLiteral("DE"), QStringLiteral("39 EU Schmal")},
            {QStringLiteral("ES"), QStringLiteral("39 EU")}
            // IT missing!
        };

        DialogTemuCreateProduct::Draft::Sku s2;
        s2.outSkuSn = QStringLiteral("SANDALS-004-WHITE-39");
        s2.asin = QStringLiteral("B000000102");
        s2.color = QStringLiteral("White");
        s2.size = QStringLiteral("39 EU Schmal");
        s2.colorByCountry = {
            {QStringLiteral("FR"), QStringLiteral("Blanc")},
            {QStringLiteral("DE"), QStringLiteral("Weiß")},
            {QStringLiteral("IT"), QStringLiteral("White")}, // untranslated!
            {QStringLiteral("ES"), QStringLiteral("Blanco")}
        };
        s2.sizeByCountry = {
            {QStringLiteral("FR"), QStringLiteral("39 EU")}, // missing Étroit!
            {QStringLiteral("DE"), QStringLiteral("39 EU Schmal")},
            {QStringLiteral("ES"), QStringLiteral("39 EU Estrecho")}
        };
        draft.skus << s1 << s2;

        // Empty tokens prevent network calls while still populating FR/DE/IT/ES in m_variantTree.
        QList<DialogTemuCreateProduct::StorePick> stores;
        for (const QString &cc : {QStringLiteral("FR"), QStringLiteral("DE"),
                                  QStringLiteral("IT"), QStringLiteral("ES")}) {
            DialogTemuCreateProduct::StorePick sp;
            sp.country = cc;
            sp.label = QStringLiteral("Shop") + cc;
            stores << sp;
        }

        FakeTemuCli cli(QStringLiteral("FastCli"));
        DialogTemuCreateProduct dlg(
            QString{}, QString{}, ImageHostConfig{}, &cli,
            std::move(draft), stores, DialogTemuCreateProduct::AmazonPricingCtx{},
            QList<AbstractCli *>{ &cli });

        QStringList receivedPrompts;
        dlg.setCliRunnerForTests([&receivedPrompts](const QString &prompt, const QString &) -> QCoro::Task<CliRunResult> {
            receivedPrompts << prompt;
            CliRunResult r;
            r.processStarted = true;
            r.exitCode = 0;
            if (receivedPrompts.size() == 1) {
                r.output = QStringLiteral(R"({
                  "changes": [
                    {"row": 0, "country": "IT", "field": "size", "value": "39 EU Stretto", "reason": "Missing IT size"},
                    {"row": 0, "country": "ES", "field": "size", "value": "39 EU Estrecho", "reason": "Add Narrow qualifier"},
                    {"row": 1, "country": "FR", "field": "size", "value": "39 EU Étroit", "reason": "Add Narrow qualifier"},
                    {"row": 1, "country": "IT", "field": "color", "value": "Bianco", "reason": "Translate IT color"}
                  ]
                })");
            } else {
                // Round 2 returns only the revised IT size; merge logic must keep the 3 validated rows!
                r.output = QStringLiteral(R"({
                  "changes": [
                    {"row": 0, "country": "IT", "field": "size", "value": "39 EU Stretta", "reason": "Updated per user instruction"}
                  ]
                })");
            }
            co_return r;
        });

        dlg.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dlg));

        auto *guessBtn = dlg.findChild<QPushButton *>(QStringLiteral("guessFixVariantsBtn"));
        auto *variantTree = dlg.findChild<QTreeWidget *>(QStringLiteral("variantTree"));
        QVERIFY(guessBtn != nullptr);
        QVERIFY(variantTree != nullptr);

        int phase = 0;
        bool checkedSelectAllBehavior = false;
        bool finishedDialog = false;
        QTimer driver;
        driver.setInterval(20);
        connect(&driver, &QTimer::timeout, &dlg, [&]() {
            QWidget *modal = QApplication::activeModalWidget();
            if (!modal || modal->objectName() != QStringLiteral("dialogVariantGuessFix"))
                return;
            auto *tbl = modal->findChild<QTableWidget *>(QStringLiteral("guessFixTable"));
            auto *selAll = modal->findChild<QPushButton *>(QStringLiteral("selectAllBtn"));
            auto *unselAll = modal->findChild<QPushButton *>(QStringLiteral("unselectAllBtn"));
            auto *extraEdit = modal->findChild<QPlainTextEdit *>(QStringLiteral("extraPromptEdit"));
            auto *keepBtn = modal->findChild<QPushButton *>(QStringLiteral("keepFixingBtn"));
            auto *applyBtn = modal->findChild<QPushButton *>(QStringLiteral("applyCheckedBtn"));
            if (!tbl || !selAll || !unselAll || !extraEdit || !keepBtn || !applyBtn)
                return;

            if (phase == 0 && tbl->rowCount() == 4) {
                phase = 1;
                // Verify Unselect all / Select all work on all 4 rows.
                unselAll->click();
                bool allUnchecked = true;
                for (int r = 0; r < tbl->rowCount(); ++r)
                    if (tbl->item(r, 0)->checkState() != Qt::Unchecked) allUnchecked = false;
                selAll->click();
                bool allChecked = true;
                for (int r = 0; r < tbl->rowCount(); ++r)
                    if (tbl->item(r, 0)->checkState() != Qt::Checked) allChecked = false;
                checkedSelectAllBehavior = allUnchecked && allChecked;

                // Uncheck the IT "39 EU Stretto" row, type extra instructions, click Keep fixing.
                for (int r = 0; r < tbl->rowCount(); ++r) {
                    if (tbl->item(r, 2)->text() == QLatin1String("IT")
                            && tbl->item(r, 3)->text() == QLatin1String("Size")) {
                        tbl->item(r, 0)->setCheckState(Qt::Unchecked);
                    }
                }
                extraEdit->setPlainText(QStringLiteral("Use 'Stretta' for Italian Narrow instead of 'Stretto'"));
                keepBtn->click();
            } else if (phase == 1 && receivedPrompts.size() == 2 && keepBtn->isEnabled()) {
                // Verify Round 2 merged into the table: still 4 rows, IT Size updated to "39 EU Stretta".
                bool hasStretta = false;
                for (int r = 0; r < tbl->rowCount(); ++r) {
                    if (tbl->item(r, 5)->text() == QLatin1String("39 EU Stretta"))
                        hasStretta = true;
                }
                if (tbl->rowCount() == 4 && hasStretta) {
                    phase = 2;
                    selAll->click();
                    applyBtn->click();
                    finishedDialog = true;
                }
            }
        });
        driver.start();

        guessBtn->click();
        QTRY_VERIFY_WITH_TIMEOUT(finishedDialog, 5000);
        driver.stop();

        QVERIFY(checkedSelectAllBehavior);
        QCOMPARE(receivedPrompts.size(), 2);
        // Round 2 prompt must carry validated items, unchecked item, and user's extra instructions.
        QVERIFY(receivedPrompts.at(1).contains(QStringLiteral("39 EU Estrecho")));
        QVERIFY(receivedPrompts.at(1).contains(QStringLiteral("39 EU Stretto")));
        QVERIFY(receivedPrompts.at(1).contains(QStringLiteral("Use 'Stretta' for Italian Narrow")));

        // Verify all 4 validated changes landed in m_variantTree!
        auto cellText = [&](int row, const QString &cc, int col) {
            QTreeWidgetItem *top = variantTree->topLevelItem(row);
            for (int k = 0; k < top->childCount(); ++k)
                if (top->child(k)->text(0) == cc)
                    return top->child(k)->text(col);
            return QString{};
        };
        QCOMPARE(cellText(0, QStringLiteral("IT"), 2), QStringLiteral("39 EU Stretta"));
        QCOMPARE(cellText(0, QStringLiteral("ES"), 2), QStringLiteral("39 EU Estrecho"));
        QCOMPARE(cellText(1, QStringLiteral("FR"), 2), QStringLiteral("39 EU Étroit"));
        QCOMPARE(cellText(1, QStringLiteral("IT"), 1), QStringLiteral("Bianco"));
    }
};

QTEST_MAIN(TemuCreateProductDialogTests)
#include "tst_temucreateproductdialog.moc"
