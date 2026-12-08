#include <QtTest>
#include <QCoreApplication>
#include "AttributeFlagsTable.h"
#include "Attribute.h"

class AttributeFlagsTableTests : public QObject
{
    Q_OBJECT

private slots:
    void testGetSizeFieldIds();
    void testReloadWithCrlfPreservesSizeFlag();
};

void AttributeFlagsTableTests::testGetSizeFieldIds()
{
    // Create a temporary directory for the test
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    
    AttributeFlagsTable table(tempDir.path());
    
    // row 1: Size flag, IDs: "id1", "id2"
    QHash<QString, QString> row1;
    row1[Attribute::AMAZON_V01] = "id1";
    row1[Attribute::AMAZON_V02] = "id2";
    table.recordAttribute(row1, Attribute::Size);
    
    // row 2: No flag, IDs: "id3"
    QHash<QString, QString> row2;
    row2[Attribute::AMAZON_V01] = "id3";
    table.recordAttribute(row2, Attribute::NoFlag);
    
    // row 3: Size flag, IDs: "id1" (duplicate), "id4"
    QHash<QString, QString> row3;
    row3[Attribute::AMAZON_V01] = "id1";
    row3[Attribute::TEMU_EN] = "id4";
    table.recordAttribute(row3, Attribute::Size);
    
    QStringList result = table.getSizeFieldIds();
    
    // Expected: id1, id2, id4. (id3 excluded, id1 deduplicated)
    QCOMPARE(result.size(), 3);
    QVERIFY(result.contains("id1"));
    QVERIFY(result.contains("id2"));
    QVERIFY(result.contains("id4"));
    QVERIFY(!result.contains("id3"));
}

void AttributeFlagsTableTests::testReloadWithCrlfPreservesSizeFlag()
{
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());

    QFile csv(tempDir.filePath("attributeFlags.csv"));
    QVERIFY(csv.open(QIODevice::WriteOnly));
    csv.write("Amazon V01,Amazon V02,Temu,ChildOnly,ChildSameValue,Copy,FillIfPresent,ForCustomInstructions,MandatoryAmazon,MandatoryPartialUpdate,MandatoryTemu,NoAI,ReadablePreviousTemplates,SameValue,Size\r\n");
    csv.write("footwear_size,footwear_size#1.size,,true,false,false,false,false,false,false,false,true,false,false,true\r\n");
    csv.close();

    AttributeFlagsTable table(tempDir.path());
    QVERIFY(table.hasFlag(Attribute::AMAZON_V02, "footwear_size#1.size", Attribute::Size));
    QVERIFY(table.getSizeFieldIds().contains("footwear_size#1.size"));
}

QTEST_MAIN(AttributeFlagsTableTests)
#include "tst_attributeflagstable.moc"
