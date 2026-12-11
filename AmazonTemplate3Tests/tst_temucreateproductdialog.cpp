#include <QtTest>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QImage>
#include <QLabel>
#include <QPushButton>
#include <QSettings>
#include <QSplitter>
#include <QTableWidget>
#include <QTemporaryDir>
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
};

QTEST_MAIN(TemuCreateProductDialogTests)
#include "tst_temucreateproductdialog.moc"
