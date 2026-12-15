#include <QApplication>
#include <QClipboard>
#include <QGuiApplication>
#include <QLineEdit>
#include <QPushButton>
#include <QSet>
#include <QTemporaryDir>
#include <QtTest>

#include "SettingsTable.h"
#include "gui/panes/PaneSettings.h"
#include "marketplaces/AbstractApiSettingsSection.h"
#include "secrets/SecretStore.h"
#include "../../common/workingdirectory/WorkingDirectoryManager.h"

class PaneSettingsTests : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        QVERIFY2(!SecretStore(QStringLiteral("AmazonTemplate3")).isAvailable(),
                 "Refusing to run PaneSettingsTests while OS keyring is reachable.");
    }

    void copyButtonsWorkForAllHiddenKeys()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        WorkingDirectoryManager::instance()->setWorkingDir(tmp.path());

        struct HiddenFieldSpec {
            QString settingsKey;
            QString lineEditName;
            QString copyButtonName;
            QString secretValue;
        };

        const QList<HiddenFieldSpec> specs = {
            {SettingsTable::KEY_LWA_CLIENT_ID,
             QStringLiteral("lineEditLwaClientId"),
             QStringLiteral("buttonCopyLwaClientId"),
             QStringLiteral("amzn1.application-oa2-client.test-id")},
            {SettingsTable::KEY_LWA_CLIENT_SECRET,
             QStringLiteral("lineEditLwaClientSecret"),
             QStringLiteral("buttonCopyLwaClientSecret"),
             QStringLiteral("amzn1.oa2-cs.v1.test-secret")},
            {SettingsTable::KEY_EU_LWA_REFRESH_TOKEN,
             QStringLiteral("lineEditEuLwaRefreshToken"),
             QStringLiteral("buttonCopyEuLwaRefreshToken"),
             QStringLiteral("Atzr|EU-refresh-token-123")},
            {SettingsTable::KEY_NA_LWA_REFRESH_TOKEN,
             QStringLiteral("lineEditNaLwaRefreshToken"),
             QStringLiteral("buttonCopyNaLwaRefreshToken"),
             QStringLiteral("Atzr|NA-refresh-token-456")},
            {SettingsTable::KEY_JP_LWA_REFRESH_TOKEN,
             QStringLiteral("lineEditJpLwaRefreshToken"),
             QStringLiteral("buttonCopyJpLwaRefreshToken"),
             QStringLiteral("Atzr|JP-refresh-token-789")},
            {SettingsTable::KEY_AE_LWA_REFRESH_TOKEN,
             QStringLiteral("lineEditAeLwaRefreshToken"),
             QStringLiteral("buttonCopyAeLwaRefreshToken"),
             QStringLiteral("Atzr|AE-refresh-token-012")},
            {SettingsTable::KEY_SA_LWA_REFRESH_TOKEN,
             QStringLiteral("lineEditSaLwaRefreshToken"),
             QStringLiteral("buttonCopySaLwaRefreshToken"),
             QStringLiteral("Atzr|SA-refresh-token-345")},
            {CjSettingsSection::KEY_API_KEY,
             QStringLiteral("lineEditApi_") + CjSettingsSection::KEY_API_KEY,
             QStringLiteral("buttonCopyApi_") + CjSettingsSection::KEY_API_KEY,
             QStringLiteral("CJ123456@api@secret-cj-token")},
            {SettingsTable::KEY_TEMU_APP_KEY,
             QStringLiteral("lineEditTemuAppKey"),
             QStringLiteral("buttonCopyTemuAppKey"),
             QStringLiteral("temu-app-key-abc")},
            {SettingsTable::KEY_TEMU_APP_SECRET,
             QStringLiteral("lineEditTemuAppSecret"),
             QStringLiteral("buttonCopyTemuAppSecret"),
             QStringLiteral("temu-app-secret-def")},
            {SettingsTable::KEY_OPENAI_API_KEY,
             QStringLiteral("lineEditOpenAiKey"),
             QStringLiteral("buttonCopyOpenAiKey"),
             QStringLiteral("sk-proj-test-openai-key")},
            {SettingsTable::KEY_IMAGE_HOST_FTP_PASSWORD,
             QStringLiteral("lineEditImageHostFtpPassword"),
             QStringLiteral("buttonCopyImageHostFtpPassword"),
             QStringLiteral("ftp-secret-pass!")},
            {SettingsTable::KEY_IMGBB_API_KEY,
             QStringLiteral("lineEditImgbbApiKey"),
             QStringLiteral("buttonCopyImgbbApiKey"),
             QStringLiteral("imgbb-secret-key")},
        };

        auto *st = SettingsTable::instance();
        QSet<QString> expectedHiddenEdits;
        for (const auto &spec : specs) {
            st->setValue(spec.settingsKey, spec.secretValue);
            expectedHiddenEdits.insert(spec.lineEditName);
        }

        PaneSettings pane;

        // Every hidden QLineEdit in PaneSettings must be covered by the spec list.
        QSet<QString> actualHiddenEdits;
        for (QLineEdit *edit : pane.findChildren<QLineEdit *>()) {
            if (edit->echoMode() != QLineEdit::Normal)
                actualHiddenEdits.insert(edit->objectName());
        }
        QCOMPARE(actualHiddenEdits, expectedHiddenEdits);

        QClipboard *clipboard = QGuiApplication::clipboard();
        QVERIFY(clipboard != nullptr);

        for (const auto &spec : specs) {
            auto *edit = pane.findChild<QLineEdit *>(spec.lineEditName);
            auto *btn  = pane.findChild<QPushButton *>(spec.copyButtonName);
            QVERIFY2(edit != nullptr, qPrintable(spec.lineEditName));
            QVERIFY2(btn != nullptr, qPrintable(spec.copyButtonName));
            QVERIFY(edit->echoMode() != QLineEdit::Normal);
            QCOMPARE(btn->text(), QStringLiteral("Copy"));
            QVERIFY(btn->isEnabled());

            clipboard->setText(QStringLiteral("before-copy"));
            btn->click();

            QCOMPARE(clipboard->text(), spec.secretValue);
            QCOMPARE(btn->text(), QStringLiteral("Copied"));
            // Copying must keep the field masked.
            QVERIFY(edit->echoMode() != QLineEdit::Normal);
        }
    }

    void emptyAndEditedFieldsToggleCopyButtonAndResetLabel()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        WorkingDirectoryManager::instance()->setWorkingDir(tmp.path());

        PaneSettings pane;

        auto *amzSecretEdit = pane.findChild<QLineEdit *>(QStringLiteral("lineEditLwaClientSecret"));
        auto *amzSecretBtn  = pane.findChild<QPushButton *>(QStringLiteral("buttonCopyLwaClientSecret"));
        auto *cjKeyEdit     = pane.findChild<QLineEdit *>(QStringLiteral("lineEditApi_") + CjSettingsSection::KEY_API_KEY);
        auto *cjKeyBtn      = pane.findChild<QPushButton *>(QStringLiteral("buttonCopyApi_") + CjSettingsSection::KEY_API_KEY);

        QVERIFY(amzSecretEdit && amzSecretBtn && cjKeyEdit && cjKeyBtn);
        QVERIFY(amzSecretEdit->text().isEmpty());
        QVERIFY(cjKeyEdit->text().isEmpty());
        QVERIFY(!amzSecretBtn->isEnabled());
        QVERIFY(!cjKeyBtn->isEnabled());

        QClipboard *clipboard = QGuiApplication::clipboard();
        QVERIFY(clipboard != nullptr);
        clipboard->setText(QStringLiteral("unchanged"));

        // Disabled buttons do nothing when clicked.
        amzSecretBtn->click();
        cjKeyBtn->click();
        QCOMPARE(clipboard->text(), QStringLiteral("unchanged"));

        // Typing into an empty hidden field enables its Copy button and copies the new value.
        amzSecretEdit->setText(QStringLiteral("new-amazon-secret"));
        QVERIFY(amzSecretBtn->isEnabled());
        amzSecretBtn->click();
        QCOMPARE(clipboard->text(), QStringLiteral("new-amazon-secret"));
        QCOMPARE(amzSecretBtn->text(), QStringLiteral("Copied"));

        // Clearing immediately disables the button and resets the label to "Copy".
        amzSecretEdit->clear();
        QVERIFY(!amzSecretBtn->isEnabled());
        QCOMPARE(amzSecretBtn->text(), QStringLiteral("Copy"));

        // CJ key copy feedback resets back to "Copy" after the brief confirmation interval.
        cjKeyEdit->setText(QStringLiteral("CJ999@api@fresh-key"));
        QVERIFY(cjKeyBtn->isEnabled());
        cjKeyBtn->click();
        QCOMPARE(clipboard->text(), QStringLiteral("CJ999@api@fresh-key"));
        QCOMPARE(cjKeyBtn->text(), QStringLiteral("Copied"));
        QTRY_COMPARE_WITH_TIMEOUT(cjKeyBtn->text(), QStringLiteral("Copy"), 2500);
    }
};

int main(int argc, char *argv[])
{
    qputenv("DBUS_SESSION_BUS_ADDRESS", "disabled:");
    QApplication app(argc, argv);
    PaneSettingsTests tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "tst_panesettings.moc"
