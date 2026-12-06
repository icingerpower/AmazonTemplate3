
#include <QtTest>
#include <QCoreApplication>

#include <QCoreApplication>
#include "TemplateFiller.h"
#include "ExceptionTemplate.h"

// Mock AbstractFiller or TemplateFiller if needed.
// AbstractFiller is abstract, but FillerSize inherits from it.
// We can instantiate FillerSize directly and call its helper methods via a friend or just testing public execution?
// Or we can expose helpers for testing?
// Given I made them private, I should only test via 'fill' or use friendly access.
// But 'fill' is complex to setup.
// I can make a testable subclass or just use #define private public trick for testing (ugly but works for legacy codebases)
// Or better, just use the 'fill' method and mock the inputs.

// Let's use #define private public just for this test file to test helpers directly, 
// OR just add friend class in the header (cleaner but requires modifying header again).
// Or just test `fill` which is public.
// Testing `fill` requires a lot of setup (TemplateFiller pointer etc).
// `convertClothingSize` and `convertShoeSize` only use their arguments.
// So the easiest way to test logic is to call them. 
// I'll assume I can add `friend class FillerSizeTests;` to `FillerSize.h` or just use the `#define private public` hack 
// since I don't want to modify the header just for tests if I can avoid it.

#define private public
#include "fillers/FillerSize.h"
#undef private
#include "sizecategories/ShoesWomenCategory.h"
#include "sizecategories/ShoesMenCategory.h"
#include "sizecategories/ClothingWomenCategory.h"
#include "sizecategories/ClothingMenCategory.h"
#include "sizecategories/TopMenCategory.h"
#include <QStandardItemModel>

class FillerSizeTests : public QObject
{
    Q_OBJECT

private slots:
    void testConvertClothingSize_data();
    void testConvertClothingSize();
    
    void testConvertShoeSize_data();
    void testConvertShoeSize();
    void testConvertSizeShoe_data();
    void testConvertSizeShoe();
    void testConvertUnit_data();
    void testConvertUnit();

    void testShoesWomenDefaultCorrection();
    void testShoesWomenCustomCorrection();
    void testShoesMenCorrection();
    void testMiddleEastCategoryMembership();
};

void FillerSizeTests::testConvertClothingSize_data()
{
    QTest::addColumn<QString>("countryFrom");
    QTest::addColumn<QString>("countryTo");
    QTest::addColumn<QString>("langTo");
    QTest::addColumn<int>("gender"); // cast to Gender
    QTest::addColumn<int>("age");    // cast to Age
    QTest::addColumn<QString>("productType");
    QTest::addColumn<QVariant>("origValue");
    QTest::addColumn<QVariant>("expected");

    // Female Adult
    // FR 38 -> UK 10?
    // FR 32 (base) -> UK 4 (base) difference is +2 steps? 
    // Wait, the list is:
    /*
      FR 32 -> UK 4
      FR 34 -> UK 6
      FR 36 -> UK 8
      FR 38 -> UK 10
    */
    
    QTest::newRow("FR38_to_UK_Female_Adult") 
        << "FR" << "UK" << "EN" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHIRT" << QVariant("38") << QVariant(10);

    QTest::newRow("FR38_to_DE_Female_Adult") 
        << "FR" << "DE" << "DE" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHIRT" << QVariant("38") << QVariant(36); // DE starts at 30, FR at 32. 38 FR is +6 from 32. 30 + 6 = 36.

    // Male Adult
    // FR 48 (base) -> UK 38 (48-10)
    QTest::newRow("FR48_to_UK_Male_Adult") 
        << "FR" << "UK" << "EN" 
        << (int)AbstractFiller::Male << (int)AbstractFiller::Adult
        << "SHIRT" << QVariant("48") << QVariant(38);

    QTest::newRow("XL_to_BE_FR")
        << "FR" << "BE" << "FR"
        << (int)AbstractFiller::Male << (int)AbstractFiller::Adult
        << "SHIRT" << QVariant("XL") << QVariant("TG");

    // Middle East (AE & SA) use EU sizing: women's dresses match DE (EU-34 == AE/SA-34, FR-36 == AE/SA-34)
    QTest::newRow("DE34_to_AE_Female_Dress")
        << "DE" << "AE" << "EN"
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "DRESS" << QVariant("34") << QVariant(34);
    QTest::newRow("DE34_to_SA_Female_Dress")
        << "DE" << "SA" << "AR"
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "DRESS" << QVariant("34") << QVariant(34);
    QTest::newRow("FR36_to_AE_Female_Dress")
        << "FR" << "AE" << "EN"
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "DRESS" << QVariant("36") << QVariant(34);
    QTest::newRow("FR36_to_SA_Female_Dress")
        << "FR" << "SA" << "AR"
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "DRESS" << QVariant("36") << QVariant(34);
    QTest::newRow("FR48_to_AE_Male_Adult")
        << "FR" << "AE" << "EN"
        << (int)AbstractFiller::Male << (int)AbstractFiller::Adult
        << "SHIRT" << QVariant("48") << QVariant(48);
    QTest::newRow("FR48_to_SA_Male_Adult")
        << "FR" << "SA" << "AR"
        << (int)AbstractFiller::Male << (int)AbstractFiller::Adult
        << "SHIRT" << QVariant("48") << QVariant(48);
}

void FillerSizeTests::testConvertClothingSize()
{
    QFETCH(QString, countryFrom);
    QFETCH(QString, countryTo);
    QFETCH(QString, langTo);
    QFETCH(int, gender);
    QFETCH(int, age);
    QFETCH(QString, productType);
    QFETCH(QVariant, origValue);
    QFETCH(QVariant, expected);

    FillerSize filler;
    QVariant result = filler.convertClothingSize(
        countryFrom, countryTo, langTo, 
        (AbstractFiller::Gender)gender, (AbstractFiller::Age)age, 
        productType, origValue);
        
    QCOMPARE(result, expected);
}

void FillerSizeTests::testConvertShoeSize_data()
{
    QTest::addColumn<QString>("countryFrom");
    QTest::addColumn<QString>("countryTo");
    QTest::addColumn<int>("gender"); // cast to Gender
    QTest::addColumn<int>("age");    // cast to Age
    QTest::addColumn<QString>("productType");
    QTest::addColumn<QVariant>("origValue");
    QTest::addColumn<QVariant>("expected");

    // Female Adult Shoes
    // EU 37 -> US ?
    // Base: EU 34 -> US 3-1 = 2.
    // 34 (2), 35 (3), 36 (4), 37 (5)?
    // Let's trace loop:
    /*
      curSizeEu = 34
      groupEu = 34
      otherToAdd = 1 (34 not in 40,41,43,44)
      curSizeUs = 2 + 1 = 3
      ... 
      Wait, logic is:
      firstSizeEu = 34, curSizeUs = 2.
      loop 34: map[34] used. otherToAdd=1. curSizeUs becomes 3. mapUS[3] saved.
      Wait, map is saved AFTER increment.
      
      Loop 1 (34):
        Eu=34.
        otherToAdd=1.
        Us=3.
        List << {EU:34, US:3}
      
      Loop 2 (35):
        Eu=35.
        otherToAdd=1.
        Us=4.
        List << {EU:35, US:4}
      
      Loop 3 (36):
        Eu=36.
        otherToAdd=1.
        Us=5.
        List << {EU:36, US:5}

      Loop 4 (37):
        Eu=37.
        otherToAdd=1.
        Us=6.
        List << {EU:37, US:6}
    */
    QTest::newRow("EU37_to_US_Female_Adult") 
        << "FR" << "COM" // FR is in groupEu, COM is in groupUs
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("37") << QVariant(6.0);
        
    QTest::newRow("EU38_to_US_Male_Adult") 
        << "FR" << "COM" 
        << (int)AbstractFiller::Male << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("42") << QVariant(9.0);

    // Female Adult Shoes FR 30 to 33
    QTest::newRow("EU30_to_US_Female_Adult") 
        << "FR" << "COM" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("30") << QVariant(1.0);

    QTest::newRow("EU30_to_DE_Female_Adult") 
        << "FR" << "DE" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("30") << QVariant(30.0);

    QTest::newRow("EU30_to_UK_Female_Adult") 
        << "FR" << "UK" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("30") << QVariant(-1.0);

    QTest::newRow("EU30_to_JP_Female_Adult") 
        << "FR" << "JP" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("30") << QVariant("18.0 cm");

    QTest::newRow("EU31_to_US_Female_Adult") 
        << "FR" << "COM" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("31") << QVariant(1.5);

    QTest::newRow("EU31_to_UK_Female_Adult") 
        << "FR" << "UK" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("31") << QVariant(0.0);

    QTest::newRow("EU32_to_US_Female_Adult") 
        << "FR" << "COM" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("32") << QVariant(2.0);

    QTest::newRow("EU32_to_UK_Female_Adult") 
        << "FR" << "UK" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("32") << QVariant(0.5);

    QTest::newRow("EU33_to_US_Female_Adult") 
        << "FR" << "COM" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("33") << QVariant(2.5);

    QTest::newRow("EU33_to_UK_Female_Adult") 
        << "FR" << "UK" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("33") << QVariant(1.0);

    QTest::newRow("EU33_to_JP_Female_Adult") 
        << "FR" << "JP" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("33") << QVariant("19.5 cm");

    QTest::newRow("EU34_to_UK_Female_Adult") 
        << "FR" << "UK" 
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("34") << QVariant(1.5);

    // Middle East (AE & SA) heels & shoes use EU sizing (EU 37 -> AE 37 / SA 37, EU 42 -> AE 42 / SA 42)
    QTest::newRow("EU37_to_AE_Female_Adult")
        << "FR" << "AE"
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("37") << QVariant(37.0);
    QTest::newRow("EU37_to_SA_Female_Adult")
        << "FR" << "SA"
        << (int)AbstractFiller::Female << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("37") << QVariant(37.0);
    QTest::newRow("EU42_to_AE_Male_Adult")
        << "FR" << "AE"
        << (int)AbstractFiller::Male << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("42") << QVariant(42.0);
    QTest::newRow("EU42_to_SA_Male_Adult")
        << "FR" << "SA"
        << (int)AbstractFiller::Male << (int)AbstractFiller::Adult
        << "SHOES" << QVariant("42") << QVariant(42.0);
        
    // Logic Male:
    // firstSizeEu = 38
    // curSizeUs = 4.0
    // Loop 38: sizeEu=38. curSizeUse += 1 -> 5.0. map {EU:38, US:5}
    // Loop 39: sizeEu=39. curSizeUse += 1 -> 6.0. map {EU:39, US:6}
    // Loop 40: sizeEu=40. curSizeUse += 1 -> 7.0. map {EU:40, US:7}
    // Loop 41: sizeEu=41. curSizeUse += 1 -> 8.0. map {EU:41, US:8}
    // Loop 42: sizeEu=42. curSizeUse += 1 -> 9.0. map {EU:42, US:9}
}

void FillerSizeTests::testConvertShoeSize()
{
    QFETCH(QString, countryFrom);
    QFETCH(QString, countryTo);
    QFETCH(int, gender);
    QFETCH(int, age);
    QFETCH(QString, productType);
    QFETCH(QVariant, origValue);
    QFETCH(QVariant, expected);
    
    FillerSize filler;
    QVariant result = filler.convertShoeSize(
        countryFrom, countryTo, 
        (AbstractFiller::Gender)gender, (AbstractFiller::Age)age, 
        productType, origValue);
    
    // Use fuzzy compare for doubles if needed, but QVariant comparison should handle it or we cast
    if (result.typeId() == QMetaType::Double && expected.typeId() == QMetaType::Double) {
        QVERIFY(qAbs(result.toDouble() - expected.toDouble()) < 0.0001);
    } else {
        QCOMPARE(result, expected);
    }
}

void FillerSizeTests::testConvertSizeShoe_data()
{
    QTest::addColumn<QString>("origSize");
    QTest::addColumn<QString>("from");
    QTest::addColumn<QString>("to");
    QTest::addColumn<QString>("expected");

    QTest::newRow("FR30_to_DE") << "30" << "FR" << "DE" << "30";
    QTest::newRow("FR30_to_US") << "30" << "FR" << "COM" << "1";
    QTest::newRow("FR30_to_UK") << "30" << "FR" << "UK" << "-1";
    QTest::newRow("FR31_to_US") << "31" << "FR" << "COM" << "1.5";
    QTest::newRow("FR31_to_UK") << "31" << "FR" << "UK" << "0";
    QTest::newRow("FR32_to_US") << "32" << "FR" << "COM" << "2";
    QTest::newRow("FR32_to_UK") << "32" << "FR" << "UK" << "0.5";
    QTest::newRow("FR33_to_US") << "33" << "FR" << "COM" << "2.5";
    QTest::newRow("FR33_to_UK") << "33" << "FR" << "UK" << "1";
    QTest::newRow("FR34_to_US") << "34" << "FR" << "COM" << "3";
    QTest::newRow("FR34_to_UK") << "34" << "FR" << "UK" << "1.5";
    QTest::newRow("US_4_Narrow_to_FR") << "4 Narrow" << "US" << "FR" << "35";
    QTest::newRow("DE_35_EU_Schmal_to_FR") << "35 EU Schmal" << "DE" << "FR" << "35";
    QTest::newRow("FR_35_EU_Schmal_to_FR") << "35 EU Schmal" << "FR" << "FR" << "35";
    QTest::newRow("FR37_to_AE") << "37" << "FR" << "AE" << "37";
    QTest::newRow("FR37_to_SA") << "37" << "FR" << "SA" << "37";
}

void FillerSizeTests::testConvertSizeShoe()
{
    QFETCH(QString, origSize);
    QFETCH(QString, from);
    QFETCH(QString, to);
    QFETCH(QString, expected);

    const QString result = FillerSize::convertSize(origSize, from, to, QStringLiteral("female"), true);
    QCOMPARE(result, expected);
}

void FillerSizeTests::testConvertUnit_data()
{
    QTest::addColumn<QString>("countryTo");
    QTest::addColumn<QVariant>("origValue");
    QTest::addColumn<QVariant>("expected");

    // English-language (inch) marketplaces always get both units,
    // inches first then cm. Metric marketplaces get cm only.
    QTest::newRow("10cm_to_US") << "US" << QVariant("10 cm") << QVariant("3.94\" / 10 cm");
    QTest::newRow("10cm_to_FR") << "FR" << QVariant("10 cm") << QVariant("10 cm");
    QTest::newRow("5inch_to_FR") << "FR" << QVariant("5\"") << QVariant("12.7 cm");
    QTest::newRow("5inch_to_US") << "US" << QVariant("5 inch") << QVariant("5 inch / 12.7 cm");
    QTest::newRow("NoUnit_to_US") << "US" << QVariant("10") << QVariant("10");
    QTest::newRow("MixedUnit_to_DE") << "DE" << QVariant("10in") << QVariant("25.4 cm");

    // Mixed unit cases: reuse both existing values, inches reordered first
    QTest::newRow("Mixed_CmFirst_TargetInch") << "US" << QVariant("50 cm / 20 inch") << QVariant("20 inch / 50 cm");
    QTest::newRow("Mixed_InchFirst_TargetCm") << "FR" << QVariant("20 inch / 50 cm") << QVariant("50 cm");

    // Check that we don't just convert the first one randomly
    // 100 cm is approx 39.37 inch. If we have 1 inch there, keep it (not a conversion).
    QTest::newRow("Mixed_DistinguishValues_TargetInch") << "US" << QVariant("100 cm (1 inch)") << QVariant("1 inch / 100 cm");
    QTest::newRow("Mixed_DistinguishValues_TargetCm") << "FR" << QVariant("1 inch (100 cm)") << QVariant("100 cm");

    // Dimensions and Complex Mixed Units
    // 1. Simple Dimension Conversion
    // 10x20cm -> Target US (Inch). 10cm ~ 3.94", 20cm ~ 7.87". Separator x/X preserved,
    // inch unit on each number, original cm value appended after " / ".
    QTest::newRow("Dimension_Cm_to_Inch") << "US" << QVariant("10x20cm") << QVariant("3.94\" x 7.87\" / 10x20 cm");

    // 2. Spaces in dimension
    QTest::newRow("Dimension_Spaces_Cm_to_Inch") << "US" << QVariant("10 x 20 cm") << QVariant("3.94\" x 7.87\" / 10 x 20 cm");

    // 3. Complex Mixed: Parenthesis
    // Target CM: should pick the one in parens
    QTest::newRow("Complex_Mixed_Paren_TargetCm") << "FR" << QVariant("3 x 10 x 50 \" (7.62 x 25.4 x 127 cm)") << QVariant("7.62 x 25.4 x 127 cm");

    // Target Inch: inches first, then the cm part
    QTest::newRow("Complex_Mixed_Paren_TargetInch") << "US" << QVariant("3 x 10 x 50 \" (7.62 x 25.4 x 127 cm)") << QVariant("3 x 10 x 50 \" / 7.62 x 25.4 x 127 cm");

    // 4. Mixed with slash — already in the target format
    QTest::newRow("Complex_Mixed_Slash_TargetInch") << "US" << QVariant("10 in / 25.4 cm") << QVariant("10 in / 25.4 cm");

    // Middle East (AE & SA) are metric (cm only)
    QTest::newRow("10in_to_AE") << "AE" << QVariant("10in") << QVariant("25.4 cm");
    QTest::newRow("10in_to_SA") << "SA" << QVariant("10in") << QVariant("25.4 cm");
}

void FillerSizeTests::testConvertUnit()
{
    QFETCH(QString, countryTo);
    QFETCH(QVariant, origValue);
    QFETCH(QVariant, expected);

    FillerSize filler;
    QVariant result = filler.convertUnit(countryTo, origValue);

    QCOMPARE(result.toString(), expected.toString());
}

void FillerSizeTests::testShoesWomenDefaultCorrection()
{
    ShoesWomenCategory cat;
    const auto fields = cat.measurementFields();
    QCOMPARE(fields.size(), 1);
    QCOMPARE(fields[0].id, QStringLiteral("foot_length"));
    QCOMPARE(fields[0].defaultCorrection, -1.0);
    QCOMPARE(fields[0].defaultNarrowCorrection, -1.5);

    // Build table for EU 37 without explicit measurements (uses defaultCorrection -1.0)
    std::unique_ptr<QStandardItemModel> model(cat.buildTable("37", "37", {}));
    QVERIFY(model != nullptr);

    // Row 0: EU ("37")
    QCOMPARE(model->item(0, 0)->text(), QStringLiteral("EU"));
    QCOMPARE(model->item(0, 1)->text(), QStringLiteral("37"));

    // Row 3: JP/MX (cm) — shoe size conversion to cm must NOT have -1 cm applied
    QCOMPARE(model->item(3, 0)->text(), QStringLiteral("JP/MX (cm)"));
    QCOMPARE(model->item(3, 1)->text(), QStringLiteral("23 cm / 9.1 in"));

    // Row 4: Foot length (cm) — feet length line MUST have -1 cm applied (23 - 1 = 22)
    QCOMPARE(model->item(4, 0)->text(), QStringLiteral("Foot length (cm)"));
    QCOMPARE(model->item(4, 1)->text(), QStringLiteral("22 cm / 8.7 in"));
}

void FillerSizeTests::testShoesWomenCustomCorrection()
{
    ShoesWomenCategory cat;

    // Apply custom correction of 0.0 (no offset)
    QMap<QString, MeasurementInput> meas;
    meas[QStringLiteral("foot_length")] = {0.0, 0.5, 0.0};

    std::unique_ptr<QStandardItemModel> model(cat.buildTable("37", "37", meas));
    QVERIFY(model != nullptr);

    // JP/MX (cm) stays 23 cm / 9.1 in
    QCOMPARE(model->item(3, 1)->text(), QStringLiteral("23 cm / 9.1 in"));

    // Foot length with 0 offset is also 23 cm / 9.1 in
    QCOMPARE(model->item(4, 1)->text(), QStringLiteral("23 cm / 9.1 in"));

    // Apply narrow correction of -1.5 cm (23 - 1.5 = 21.5 cm / 8.5 in)
    meas[QStringLiteral("foot_length")] = {cat.measurementFields()[0].defaultNarrowCorrection, 0.5, 0.0};
    std::unique_ptr<QStandardItemModel> modelNarrow(cat.buildTable("37", "37", meas));
    QVERIFY(modelNarrow != nullptr);
    QCOMPARE(modelNarrow->item(3, 1)->text(), QStringLiteral("23 cm / 9.1 in"));
    QCOMPARE(modelNarrow->item(4, 1)->text(), QStringLiteral("21.5 cm / 8.5 in"));
}

void FillerSizeTests::testShoesMenCorrection()
{
    ShoesMenCategory cat;
    const auto fields = cat.measurementFields();
    QCOMPARE(fields.size(), 1);
    QCOMPARE(fields[0].id, QStringLiteral("foot_length"));
    QCOMPARE(fields[0].defaultCorrection, 0.0);
    QCOMPARE(fields[0].defaultNarrowCorrection, -0.5);

    // Default for men is 0.0
    std::unique_ptr<QStandardItemModel> modelDef(cat.buildTable("40", "40", {}));
    QVERIFY(modelDef != nullptr);
    // EU 40 -> JP 25.0 cm
    QCOMPARE(modelDef->item(3, 1)->text(), QStringLiteral("25 cm / 9.8 in"));
    QCOMPARE(modelDef->item(4, 1)->text(), QStringLiteral("25 cm / 9.8 in"));

    // Narrow default correction for men of -0.5
    QMap<QString, MeasurementInput> measNarrow;
    measNarrow[QStringLiteral("foot_length")] = {fields[0].defaultNarrowCorrection, 0.5, 0.0};
    std::unique_ptr<QStandardItemModel> modelNarrow(cat.buildTable("40", "40", measNarrow));
    QVERIFY(modelNarrow != nullptr);
    QCOMPARE(modelNarrow->item(3, 1)->text(), QStringLiteral("25 cm / 9.8 in"));
    QCOMPARE(modelNarrow->item(4, 1)->text(), QStringLiteral("24.5 cm / 9.6 in"));

    // Custom correction for men of -1.0
    QMap<QString, MeasurementInput> meas;
    meas[QStringLiteral("foot_length")] = {-1.0, 0.5, 0.0};
    std::unique_ptr<QStandardItemModel> modelCorr(cat.buildTable("40", "40", meas));
    QVERIFY(modelCorr != nullptr);
    QCOMPARE(modelCorr->item(3, 1)->text(), QStringLiteral("25 cm / 9.8 in"));
    QCOMPARE(modelCorr->item(4, 1)->text(), QStringLiteral("24 cm / 9.4 in"));
}

void FillerSizeTests::testMiddleEastCategoryMembership()
{
    auto groupHasCode = [](const QList<CountryGroup> &groups, const QString &key, const QString &code) {
        for (const auto &g : groups)
            if (g.key == key)
                return g.codes.contains(code);
        return false;
    };

    ClothingWomenCategory cw;
    QVERIFY(groupHasCode(cw.countryGroups(), QStringLiteral("DE"), QStringLiteral("ae")));
    QVERIFY(groupHasCode(cw.countryGroups(), QStringLiteral("DE"), QStringLiteral("sa")));

    ClothingMenCategory cm;
    QVERIFY(groupHasCode(cm.countryGroups(), QStringLiteral("FR"), QStringLiteral("ae")));
    QVERIFY(groupHasCode(cm.countryGroups(), QStringLiteral("FR"), QStringLiteral("sa")));

    ShoesWomenCategory sw;
    QVERIFY(groupHasCode(sw.countryGroups(), QStringLiteral("FR"), QStringLiteral("ae")));
    QVERIFY(groupHasCode(sw.countryGroups(), QStringLiteral("FR"), QStringLiteral("sa")));

    ShoesMenCategory sm;
    QVERIFY(groupHasCode(sm.countryGroups(), QStringLiteral("FR"), QStringLiteral("ae")));
    QVERIFY(groupHasCode(sm.countryGroups(), QStringLiteral("FR"), QStringLiteral("sa")));

    TopMenCategory tm;
    QVERIFY(groupHasCode(tm.countryGroups(), QStringLiteral("FR"), QStringLiteral("ae")));
    QVERIFY(groupHasCode(tm.countryGroups(), QStringLiteral("FR"), QStringLiteral("sa")));
}

QTEST_MAIN(FillerSizeTests)
#include "tst_fillersize.moc"
