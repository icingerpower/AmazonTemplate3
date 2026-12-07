#include <QtTest>
#include <QComboBox>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>

#include <QCoro/QCoroTask>

#include "AbstractCli.h"
#include "CliTemplateTransport.h"
#include "OpenAi2.h"
#include "ExceptionOpenAiError.h"
#include "ExceptionOpenAiNotInitialized.h"
#include "SettingsTable.h"
#include "fillers/FillerSize.h"
#include "fillers/FillerText.h"
#include "fillers/TitleTranslation.h"
#include "apis/AmazonCatalogApi.h"
#include "AttributePossibleMissingTable.h"
#include "TemplateFiller.h"
#include "Attribute.h"
#include "xlsxdocument.h"
#include "gui/DialogAttributes.h"
#include "gui/panes/PaneGenTemplate.h"
#include "workingdirectory/WorkingDirectoryManager.h"

namespace {

class FakeCli : public AbstractCli
{
public:
    FakeCli(QString name, bool canImages = true)
        : m_name(std::move(name)), m_canImages(canImages) {}

    QString getName() const override { return m_name; }
    QString getDescription() const override { return m_name; }
    bool canGenSvg() const override { return true; }
    bool canGenImages() const override { return m_canImages; }
    bool canGenVideosFromText() const override { return false; }
    bool canGenVideoFromImages() const override { return false; }
    QString getExecutable() const override { return QStringLiteral("fake-cli"); }

    CliErrorKind classifyError(const QString &errorOutput) const override
    {
        if (errorOutput.contains(QStringLiteral("Authentication required"), Qt::CaseInsensitive))
            return CliErrorKind::AuthRequired;
        if (errorOutput.contains(QStringLiteral("quota"), Qt::CaseInsensitive))
            return CliErrorKind::QuotaExceeded;
        return AbstractCli::classifyError(errorOutput);
    }

private:
    QString m_name;
    bool m_canImages;
};

bool runTaskWithTimeout(QCoro::Task<void> innerTask, QString *errOut = nullptr, int timeoutMs = 5000)
{
    QEventLoop loop;
    QTimer guard;
    guard.setSingleShot(true);
    bool timedOut = false;
    QObject::connect(&guard, &QTimer::timeout, &loop, [&]() {
        timedOut = true;
        loop.quit();
    });
    guard.start(timeoutMs);

    bool ok = false;
    QString err;
    QCoro::Task<void> wrapper = [](QCoro::Task<void> task,
                                   bool *okPtr,
                                   QString *errPtr,
                                   QEventLoop *loopPtr) -> QCoro::Task<void> {
        try {
            co_await task;
            *okPtr = true;
        } catch (const ExceptionOpenAiError &e) {
            *errPtr = e.error();
        } catch (const ExceptionOpenAiNotInitialized &e) {
            *errPtr = e.error();
        } catch (const std::exception &e) {
            *errPtr = QString::fromUtf8(e.what());
        }
        loopPtr->quit();
        co_return;
    }(std::move(innerTask), &ok, &err, &loop);
    Q_UNUSED(wrapper);

    if (!ok && err.isEmpty() && !timedOut)
        loop.exec();
    if (timedOut && !ok)
        err = QStringLiteral("Test coroutine timed out");
    if (errOut)
        *errOut = err;
    return ok;
}

} // namespace

class GenTemplateCliTests : public QObject
{
    Q_OBJECT

private slots:
    void cleanup()
    {
        OpenAi2::instance()->resetForTests();
        DialogAttributes::setSuggestionCli(nullptr);
    }

    void test_normalizeReply();
    void test_parseBatchReply();
    void test_tierRoutingAndEscalationWithoutApiKey();
    void test_titleTranslationSplitsSimpleAndHardTiers();
    void test_microBatchCoalescingAndPartialRetry();
    void test_visionImagePromptAndMissingFileFastFail();
    void test_errorClassificationFatalVsRetryable();
    void test_fillerSizeClassificationFixed();
    void test_paneGenTemplateUiAndWorkingDirPersistence();
    void test_sameLanguageCacheFallbackAndTargetOrdering();
    void test_fillerTextDescriptionSingleReplyInCliMode();
    void test_arabicSaTemplateSheetNames();
    void test_spApiAttributePossibleValuesAndFallbackRanking();
};

void GenTemplateCliTests::test_normalizeReply()
{
    QCOMPARE(
        CliTemplateTransport::normalizeReply(QStringLiteral("```json\n{\"value\":\"Cotton\"}\n```")),
        QStringLiteral("{\"value\":\"Cotton\"}"));

    QCOMPARE(
        CliTemplateTransport::normalizeReply(
            QStringLiteral("Here is the JSON result:\n{\"translation\": \"Heels 2.76 in (7 cm)\"}\nDone.")),
        QStringLiteral("{\"translation\": \"Heels 2.76 in (7 cm)\"}"));

    QCOMPARE(
        CliTemplateTransport::normalizeReply(QStringLiteral("Pumps With 2.76 in (7 cm) Heels")),
        QStringLiteral("Pumps With 2.76 in (7 cm) Heels"));

    // Preserve AttributeEquivalentTable's non-JSON brace set syntax even when fenced.
    QCOMPARE(
        CliTemplateTransport::normalizeReply(
            QStringLiteral("```cpp\n{ \"Parent\", \"Bovenliggend\", \"Förälder\" }\n```")),
        QStringLiteral("{ \"Parent\", \"Bovenliggend\", \"Förälder\" }"));

    QCOMPARE(CliTemplateTransport::normalizeReply(QStringLiteral("  yes \n")), QStringLiteral("yes"));
}

void GenTemplateCliTests::test_parseBatchReply()
{
    const QString raw = QStringLiteral(
        "```json\n"
        "{\"results\":{\"q_0\":{\"value\":\"Cotton\"},\"q_1\":\"yes\",\"q_2\":\"Pumps 2.76 in (7 cm)\"}}\n"
        "```");
    const QHash<QString, QString> parsed =
        CliTemplateTransport::parseBatchReply(raw, {QStringLiteral("q_0"), QStringLiteral("q_1"),
                                                    QStringLiteral("q_2"), QStringLiteral("q_3")});

    QCOMPARE(parsed.size(), 3);
    QCOMPARE(parsed.value(QStringLiteral("q_0")), QStringLiteral("{\"value\":\"Cotton\"}"));
    QCOMPARE(parsed.value(QStringLiteral("q_1")), QStringLiteral("yes"));
    QCOMPARE(parsed.value(QStringLiteral("q_2")), QStringLiteral("Pumps 2.76 in (7 cm)"));
    QVERIFY(!parsed.contains(QStringLiteral("q_3")));
}

void GenTemplateCliTests::test_tierRoutingAndEscalationWithoutApiKey()
{
    // OpenAi2 is intentionally NOT initialized with an API key.
    OpenAi2::instance()->resetForTests();

    FakeCli simpleCli(QStringLiteral("Antigravity - Neon (Medium)"));
    FakeCli hardCli(QStringLiteral("Antigravity - Neon (High)"));

    CliTemplateTransport transport;
    transport.setClis(&simpleCli, &hardCli);
    transport.setCoalesceDelayMs(0);

    QStringList calledClis;
    transport.setInvokerForTests(
        [&](const AbstractCli *cli, const QString &, const QString &, QObject *ctx,
            std::function<void(CliRunResult)> cb) -> QProcess * {
            calledClis.append(cli->getName());
            const int callIdx = calledClis.size();
            QTimer::singleShot(0, ctx, [cb = std::move(cb), callIdx]() {
                CliRunResult r;
                r.processStarted = true;
                r.exitCode = 0;
                // Fail validation on attempts 0, 1, 2; succeed on attempt 3 (escalated to Hard).
                r.output = (callIdx <= 3)
                        ? QStringLiteral("{\"value\":\"WRONG\"}")
                        : QStringLiteral("{\"value\":\"VALID\"}");
                cb(std::move(r));
            });
            return nullptr;
        });

    OpenAi2::instance()->setCustomTransport(transport.makeTransportCallback(), transport.cacheNamespace());

    auto step = QSharedPointer<OpenAi2::StepMultipleAsk>::create();
    step->id = QStringLiteral("tier_escalation_test");
    step->complexity = OpenAi2::Complexity::Simple;
    step->maxRetries = 4; // half = 2 -> attempts 0,1,2 Simple; attempt 3 Hard
    step->neededReplies = 1;
    step->chooseBest = OpenAi2::CHOOSE_MOST_FREQUENT;
    step->getPrompt = [](int) { return QStringLiteral("Pick value"); };
    step->validate = [](const QString &reply, const QString &) {
        return reply.contains(QStringLiteral("VALID"));
    };
    QString applied;
    step->apply = [&](const QString &reply) { applied = reply; };

    QString err;
    QVERIFY2(runTaskWithTimeout(
        OpenAi2::instance()->askGptMultipleTimeCoro({step}, QStringLiteral("gpt-5.2")),
        &err), qPrintable(err));

    QCOMPARE(applied, QStringLiteral("{\"value\":\"VALID\"}"));
    QCOMPARE(calledClis, QStringList({
        QStringLiteral("Antigravity - Neon (Medium)"),
        QStringLiteral("Antigravity - Neon (Medium)"),
        QStringLiteral("Antigravity - Neon (Medium)"),
        QStringLiteral("Antigravity - Neon (High)"),
    }));

    // Now verify a Complexity::Hard step routes directly to Hard CLI on attempt 0.
    calledClis.clear();
    auto hardStep = QSharedPointer<OpenAi2::StepMultipleAsk>::create();
    hardStep->id = QStringLiteral("hard_direct_test");
    hardStep->complexity = OpenAi2::Complexity::Hard;
    hardStep->maxRetries = 2;
    hardStep->neededReplies = 1;
    hardStep->chooseBest = OpenAi2::CHOOSE_MOST_FREQUENT;
    hardStep->getPrompt = [](int) { return QStringLiteral("Hard query"); };
    hardStep->validate = [](const QString &, const QString &) { return true; };
    hardStep->apply = [](const QString &) {};

    QVERIFY2(runTaskWithTimeout(
        OpenAi2::instance()->askGptMultipleTimeCoro({hardStep}, QStringLiteral("gpt-5.2")),
        &err), qPrintable(err));
    QCOMPARE(calledClis, QStringList({QStringLiteral("Antigravity - Neon (High)")}));
}

void GenTemplateCliTests::test_titleTranslationSplitsSimpleAndHardTiers()
{
    OpenAi2::instance()->resetForTests();

    FakeCli simpleCli(QStringLiteral("Antigravity - Neon (Medium)"));
    FakeCli hardCli(QStringLiteral("Antigravity - Neon (High)"));

    CliTemplateTransport transport;
    transport.setClis(&simpleCli, &hardCli);
    transport.setCoalesceDelayMs(0);

    QStringList calledClis;
    transport.setInvokerForTests(
        [&](const AbstractCli *cli, const QString &prompt, const QString &, QObject *ctx,
            std::function<void(CliRunResult)> cb) -> QProcess * {
            calledClis.append(cli->getName());
            const bool isBestJudge = prompt.contains(QStringLiteral("Candidate translations:"));
            QTimer::singleShot(0, ctx, [cb = std::move(cb), isBestJudge]() {
                CliRunResult r;
                r.processStarted = true;
                r.exitCode = 0;
                r.output = isBestJudge
                        ? QStringLiteral("```json\n{\"translation\": \"Stiletto Pumps 2.76 in (7 cm)\"}\n```")
                        : QStringLiteral("Stiletto Pumps 2.76 in (7 cm)");
                cb(std::move(r));
            });
            return nullptr;
        });

    OpenAi2::instance()->setCustomTransport(
        transport.makeTransportCallback(),
        QStringLiteral("test_title_split_") + QString::number(QDateTime::currentMSecsSinceEpoch()));

    auto step = TitleTranslation::createStep(QStringLiteral("Escarpins Talon 7 cm"), QStringLiteral("EN"));
    step->cachingKey.clear(); // ensure both Phase 1 candidates invoke transport
    QString finalReply;
    step->apply = [&](const QString &reply) { finalReply = reply; };

    QString err;
    QVERIFY2(runTaskWithTimeout(
        OpenAi2::instance()->askGptMultipleTimeAiCoro({step}, QStringLiteral("gpt-5.2")),
        &err), qPrintable(err));

    QCOMPARE(finalReply, QStringLiteral("{\"translation\": \"Stiletto Pumps 2.76 in (7 cm)\"}"));
    QCOMPARE(calledClis, QStringList({
        QStringLiteral("Antigravity - Neon (Medium)"),
        QStringLiteral("Antigravity - Neon (Medium)"),
        QStringLiteral("Antigravity - Neon (High)"),
    }));
}

void GenTemplateCliTests::test_microBatchCoalescingAndPartialRetry()
{
    OpenAi2::instance()->resetForTests();

    FakeCli simpleCli(QStringLiteral("Antigravity - Neon (Medium)"));
    FakeCli hardCli(QStringLiteral("Antigravity - Neon (High)"));

    CliTemplateTransport transport;
    transport.setClis(&simpleCli, &hardCli);
    transport.setCoalesceDelayMs(20);
    transport.setBatchLimits(10, 4);

    int invocations = 0;
    bool sawBatch = false;
    bool sawSingleRetryForItem2 = false;

    transport.setInvokerForTests(
        [&](const AbstractCli *, const QString &prompt, const QString &, QObject *ctx,
            std::function<void(CliRunResult)> cb) -> QProcess * {
            ++invocations;
            const bool isBatch = prompt.contains(QStringLiteral("<<<QUERY q_0>>>"));
            if (isBatch) {
                sawBatch = true;
                QTimer::singleShot(0, ctx, [cb = std::move(cb)]() {
                    CliRunResult r;
                    r.processStarted = true;
                    r.exitCode = 0;
                    // Return valid answers for q_0, q_1, q_3, q_4; omit q_2 to trigger partial retry!
                    r.output = QStringLiteral(
                        "{\"results\":{\"q_0\":\"yes\",\"q_1\":\"no\",\"q_3\":\"yes\",\"q_4\":\"no\"}}");
                    cb(std::move(r));
                });
            } else {
                if (prompt.contains(QStringLiteral("attr_2")))
                    sawSingleRetryForItem2 = true;
                QTimer::singleShot(0, ctx, [cb = std::move(cb)]() {
                    CliRunResult r;
                    r.processStarted = true;
                    r.exitCode = 0;
                    r.output = QStringLiteral("yes");
                    cb(std::move(r));
                });
            }
            return nullptr;
        });

    OpenAi2::instance()->setCustomTransport(transport.makeTransportCallback(), transport.cacheNamespace());

    QList<QSharedPointer<OpenAi2::StepMultipleAsk>> steps;
    QHash<QString, QString> results;
    for (int i = 0; i < 5; ++i) {
        const QString attr = QStringLiteral("attr_%1").arg(i);
        auto step = QSharedPointer<OpenAi2::StepMultipleAsk>::create();
        step->id = attr;
        step->complexity = OpenAi2::Complexity::Simple;
        step->neededReplies = 1;
        step->maxRetries = 3;
        step->chooseBest = OpenAi2::CHOOSE_MOST_FREQUENT;
        step->getPrompt = [attr](int) { return QStringLiteral("Is %1 mandatory? Reply yes or no.").arg(attr); };
        step->validate = [](const QString &r, const QString &) { return r == "yes" || r == "no"; };
        step->apply = [attr, &results](const QString &best) { results.insert(attr, best); };
        steps.append(step);
    }

    QString err;
    QVERIFY2(runTaskWithTimeout(
        OpenAi2::instance()->askGptMultipleTimeCoro(steps, QStringLiteral("gpt-5.2")),
        &err), qPrintable(err));

    QVERIFY(sawBatch);
    QVERIFY(sawSingleRetryForItem2);
    // 1 batched invocation for all 5 items + 1 single retry for the omitted attr_2 = 2 total!
    QCOMPARE(invocations, 2);
    QCOMPARE(results.size(), 5);
    QCOMPARE(results.value(QStringLiteral("attr_0")), QStringLiteral("yes"));
    QCOMPARE(results.value(QStringLiteral("attr_1")), QStringLiteral("no"));
    QCOMPARE(results.value(QStringLiteral("attr_2")), QStringLiteral("yes"));
    QCOMPARE(results.value(QStringLiteral("attr_3")), QStringLiteral("yes"));
    QCOMPARE(results.value(QStringLiteral("attr_4")), QStringLiteral("no"));
}

void GenTemplateCliTests::test_visionImagePromptAndMissingFileFastFail()
{
    OpenAi2::instance()->resetForTests();

    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    const QString imgPath = tempDir.filePath(QStringLiteral("shoe.jpg"));
    {
        QFile f(imgPath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("fake-jpg-bytes");
    }

    FakeCli simpleCli(QStringLiteral("Antigravity - Neon (Medium)"));
    FakeCli hardCli(QStringLiteral("Antigravity - Neon (High)"));

    CliTemplateTransport transport;
    transport.setClis(&simpleCli, &hardCli);
    transport.setCoalesceDelayMs(0);

    int invocations = 0;
    QString lastPrompt;
    QString lastCliName;
    transport.setInvokerForTests(
        [&](const AbstractCli *cli, const QString &prompt, const QString &, QObject *ctx,
            std::function<void(CliRunResult)> cb) -> QProcess * {
            ++invocations;
            lastPrompt = prompt;
            lastCliName = cli->getName();
            QTimer::singleShot(0, ctx, [cb = std::move(cb)]() {
                CliRunResult r;
                r.processStarted = true;
                r.exitCode = 0;
                r.output = QStringLiteral("```json\n{\"description\":\"Red leather stiletto\"}\n```");
                cb(std::move(r));
            });
            return nullptr;
        });

    OpenAi2::instance()->setCustomTransport(transport.makeTransportCallback(), transport.cacheNamespace());

    // 1. Existing image -> routed to Hard CLI with absolute path injected.
    auto stepOk = QSharedPointer<OpenAi2::StepMultipleAsk>::create();
    stepOk->id = QStringLiteral("img_ok");
    stepOk->complexity = OpenAi2::Complexity::Hard;
    stepOk->imagePaths = {imgPath};
    stepOk->neededReplies = 1;
    stepOk->maxRetries = 3;
    stepOk->chooseBest = OpenAi2::CHOOSE_MOST_FREQUENT;
    stepOk->getPrompt = [](int) { return QStringLiteral("Describe the image in JSON."); };
    stepOk->validate = [](const QString &r, const QString &) {
        const auto doc = QJsonDocument::fromJson(r.toUtf8());
        return doc.isObject() && !doc.object().value(QStringLiteral("description")).toString().isEmpty();
    };
    QString applied;
    stepOk->apply = [&](const QString &r) { applied = r; };

    QString err;
    QVERIFY2(runTaskWithTimeout(
        OpenAi2::instance()->askGptMultipleTimeCoro({stepOk}, QStringLiteral("gpt-5.2")),
        &err), qPrintable(err));
    QCOMPARE(invocations, 1);
    QCOMPARE(lastCliName, QStringLiteral("Antigravity - Neon (High)"));
    QVERIFY(lastPrompt.contains(QStringLiteral("Image file: ") + imgPath));
    QCOMPARE(applied, QStringLiteral("{\"description\":\"Red leather stiletto\"}"));

    // 2. Missing image -> fast fatal failure with zero CLI invocations.
    invocations = 0;
    auto stepMissing = QSharedPointer<OpenAi2::StepMultipleAsk>::create();
    stepMissing->id = QStringLiteral("img_missing");
    stepMissing->complexity = OpenAi2::Complexity::Hard;
    stepMissing->imagePaths = {tempDir.filePath(QStringLiteral("does_not_exist.jpg"))};
    stepMissing->neededReplies = 1;
    stepMissing->maxRetries = 5;
    stepMissing->chooseBest = OpenAi2::CHOOSE_MOST_FREQUENT;
    stepMissing->getPrompt = [](int) { return QStringLiteral("Describe."); };
    stepMissing->validate = [](const QString &, const QString &) { return true; };

    QString missingErr;
    QVERIFY(!runTaskWithTimeout(
        OpenAi2::instance()->askGptMultipleTimeCoro({stepMissing}, QStringLiteral("gpt-5.2")),
        &missingErr));
    QCOMPARE(invocations, 0);
    QVERIFY(missingErr.contains(QStringLiteral("cannot_open_image")));
}

void GenTemplateCliTests::test_errorClassificationFatalVsRetryable()
{
    OpenAi2::instance()->resetForTests();

    FakeCli simpleCli(QStringLiteral("Antigravity - Neon (Medium)"));
    FakeCli hardCli(QStringLiteral("Antigravity - Neon (High)"));

    CliTemplateTransport transport;
    transport.setClis(&simpleCli, &hardCli);
    transport.setCoalesceDelayMs(0);

    // 1. AuthRequired -> fatal on first attempt (no retries).
    int calls = 0;
    transport.setInvokerForTests(
        [&](const AbstractCli *, const QString &, const QString &, QObject *ctx,
            std::function<void(CliRunResult)> cb) -> QProcess * {
            ++calls;
            QTimer::singleShot(0, ctx, [cb = std::move(cb)]() {
                CliRunResult r;
                r.processStarted = true;
                r.exitCode = 1;
                r.errorOutput = QStringLiteral("Authentication required. Please log in.");
                cb(std::move(r));
            });
            return nullptr;
        });
    OpenAi2::instance()->setCustomTransport(transport.makeTransportCallback(), transport.cacheNamespace());

    auto makeStep = [](const QString &id) {
        auto s = QSharedPointer<OpenAi2::StepMultipleAsk>::create();
        s->id = id;
        s->neededReplies = 1;
        s->maxRetries = 5;
        s->chooseBest = OpenAi2::CHOOSE_MOST_FREQUENT;
        s->getPrompt = [](int) { return QStringLiteral("p"); };
        s->validate = [](const QString &, const QString &) { return true; };
        return s;
    };

    QString err;
    QVERIFY(!runTaskWithTimeout(
        OpenAi2::instance()->askGptMultipleTimeCoro({makeStep(QStringLiteral("auth"))}, QStringLiteral("m")),
        &err));
    QCOMPARE(calls, 1);
    QVERIFY(err.contains(QStringLiteral("cli_auth_required")));

    // 2. NetworkError on attempt 0 -> retries and succeeds on attempt 1.
    calls = 0;
    transport.setInvokerForTests(
        [&](const AbstractCli *, const QString &, const QString &, QObject *ctx,
            std::function<void(CliRunResult)> cb) -> QProcess * {
            ++calls;
            const int attemptNum = calls;
            QTimer::singleShot(0, ctx, [cb = std::move(cb), attemptNum]() {
                CliRunResult r;
                r.processStarted = true;
                if (attemptNum == 1) {
                    r.exitCode = 1;
                    r.errorOutput = QStringLiteral("Error: getaddrinfo ENOTFOUND api.example.com");
                } else {
                    r.exitCode = 0;
                    r.output = QStringLiteral("ok");
                }
                cb(std::move(r));
            });
            return nullptr;
        });

    QVERIFY2(runTaskWithTimeout(
        OpenAi2::instance()->askGptMultipleTimeCoro({makeStep(QStringLiteral("net"))}, QStringLiteral("m")),
        &err), qPrintable(err));
    QCOMPARE(calls, 2);
}

void GenTemplateCliTests::test_fillerSizeClassificationFixed()
{
    OpenAi2::instance()->resetForTests();

    FakeCli simpleCli(QStringLiteral("Antigravity - Neon (Medium)"));
    FakeCli hardCli(QStringLiteral("Antigravity - Neon (High)"));

    CliTemplateTransport transport;
    transport.setClis(&simpleCli, &hardCli);
    transport.setCoalesceDelayMs(0);

    QString calledCli;
    transport.setInvokerForTests(
        [&](const AbstractCli *cli, const QString &, const QString &, QObject *ctx,
            std::function<void(CliRunResult)> cb) -> QProcess * {
            calledCli = cli->getName();
            QTimer::singleShot(0, ctx, [cb = std::move(cb)]() {
                CliRunResult r;
                r.processStarted = true;
                r.exitCode = 0;
                r.output = QStringLiteral("```json\n{\"category\":\"Shoes\"}\n```");
                cb(std::move(r));
            });
            return nullptr;
        });

    OpenAi2::instance()->setCustomTransport(
        transport.makeTransportCallback(),
        QStringLiteral("test_fillersize_") + QString::number(QDateTime::currentMSecsSinceEpoch()));

    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    QSettings settings(tempDir.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);

    FillerSize fillerSize;
    QString err;
    QVERIFY2(runTaskWithTimeout(
        fillerSize.askAiToUpdateSettingsForProductType(QStringLiteral("ESPADRILLE"), &settings),
        &err), qPrintable(err));

    QCOMPARE(calledCli, QStringLiteral("Antigravity - Neon (Medium)"));
    QVERIFY(settings.value(FillerSize::KEY_SHOE_WORDS).toStringList().contains(QStringLiteral("ESPADRILLE")));
}

void GenTemplateCliTests::test_paneGenTemplateUiAndWorkingDirPersistence()
{
    OpenAi2::instance()->resetForTests();

    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    QTemporaryDir configDir;
    QVERIFY(configDir.isValid());
    QCoreApplication::setOrganizationName(QStringLiteral("AmazonTemplate3UnitTests"));
    QCoreApplication::setApplicationName(QStringLiteral("GenTemplateCliPersistenceTest"));
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, configDir.path());
    {
        QSettings cleanLocal;
        cleanLocal.clear();
        // Seed legacy single-CLI key with bare "Antigravity" to verify it does NOT clobber
        // smart (Medium)/(High) defaults on first migration.
        cleanLocal.setValue(QStringLiteral("genTemplate/selectedCli"), QStringLiteral("Antigravity"));
        cleanLocal.sync();
    }

    WorkingDirectoryManager::instance()->open(tempDir.path());

    FakeCli cliGeneric(QStringLiteral("Antigravity"), true);
    FakeCli cliClaude(QStringLiteral("Claude"), false);
    FakeCli cliMedium(QStringLiteral("Antigravity - Gemini 4 Neon (Medium)"), true);
    FakeCli cliHigh(QStringLiteral("Antigravity - Gemini 4 Neon (High)"), true);
    const QList<AbstractCli *> clis = {&cliGeneric, &cliClaude, &cliMedium, &cliHigh};

    {
        PaneGenTemplate pane;
        pane.setAvailableClis(clis);

        auto *radioOpenAi = pane.findChild<QRadioButton *>(QStringLiteral("radioButtonOpenAi"));
        auto *radioCli = pane.findChild<QRadioButton *>(QStringLiteral("radioButtonCli"));
        auto *comboSimple = pane.findChild<QComboBox *>(QStringLiteral("comboBoxCliSimple"));
        auto *comboHard = pane.findChild<QComboBox *>(QStringLiteral("comboBoxCliHard"));
        auto *lineEditTo = pane.findChild<QLineEdit *>(QStringLiteral("lineEditTo"));
        auto *btnGenerate = pane.findChild<QPushButton *>(QStringLiteral("buttonGenerate"));
        QVERIFY(radioOpenAi && radioCli && comboSimple && comboHard && lineEditTo && btnGenerate);

        // Default on fresh working dir: OpenAI API selected, CLI combos disabled, suggestion CLI bypassed.
        QVERIFY(radioOpenAi->isChecked());
        QVERIFY(!radioCli->isChecked());
        QVERIFY(!comboSimple->isEnabled());
        QVERIFY(!comboHard->isEnabled());
        QCOMPARE(DialogAttributes::suggestionCli(), nullptr);
        QVERIFY(!OpenAi2::instance()->hasCustomTransport());

        // Smart default picks Medium for Simple and High for Hard (ignoring legacy bare "Antigravity").
        QCOMPARE(pane.selectedSimpleCli(), &cliMedium);
        QCOMPARE(pane.selectedHardCli(), &cliHigh);

        // Switch to CLI radio -> both combos become enabled, OpenAi2 uses custom transport,
        // DialogAttributes suggestion CLI uses Hard CLI, and both local QSettings + working-dir settings.ini persist choice.
        lineEditTo->setText(tempDir.filePath(QStringLiteral("test_TOFILL.xlsx")));
        radioCli->setChecked(true);

        QVERIFY(comboSimple->isEnabled());
        QVERIFY(comboHard->isEnabled());
        QVERIFY(OpenAi2::instance()->hasCustomTransport());
        QCOMPARE(DialogAttributes::suggestionCli(), &cliHigh);
        // Generate is enabled in CLI mode even with NO OpenAI API key!
        QVERIFY(btnGenerate->isEnabled());

        // Change Simple to Claude and keep Hard as Neon High -> verify saved in BOTH local QSettings and {workingDir}/settings.ini.
        comboSimple->setCurrentIndex(1); // Claude
        QCOMPARE(pane.selectedSimpleCli(), &cliClaude);
        QCOMPARE(pane.selectedHardCli(), &cliHigh);

        QSettings localSettings;
        QCOMPARE(localSettings.value(QLatin1String(CliTemplateTransport::SETTINGS_KEY_AI_BACKEND)).toString(),
                 QStringLiteral("cli"));
        QCOMPARE(localSettings.value(QLatin1String(CliTemplateTransport::SETTINGS_KEY_CLI_SIMPLE)).toString(),
                 QStringLiteral("Claude"));
        QCOMPARE(localSettings.value(QLatin1String(CliTemplateTransport::SETTINGS_KEY_CLI_HARD)).toString(),
                 QStringLiteral("Antigravity - Gemini 4 Neon (High)"));

        auto wdSettings = WorkingDirectoryManager::instance()->settings();
        QCOMPARE(wdSettings->value(QLatin1String(CliTemplateTransport::SETTINGS_KEY_AI_BACKEND)).toString(),
                 QStringLiteral("cli"));
        QCOMPARE(wdSettings->value(QLatin1String(CliTemplateTransport::SETTINGS_KEY_CLI_SIMPLE)).toString(),
                 QStringLiteral("Claude"));
        QCOMPARE(wdSettings->value(QLatin1String(CliTemplateTransport::SETTINGS_KEY_CLI_HARD)).toString(),
                 QStringLiteral("Antigravity - Gemini 4 Neon (High)"));
    }

    // Even if working-dir settings.ini is overwritten with stale values (e.g. Dropbox / stale window),
    // local QSettings still restores the user's latest CLI mode and 2 CLIs on next run.
    {
        auto wdSettings = WorkingDirectoryManager::instance()->settings();
        wdSettings->setValue(QLatin1String(CliTemplateTransport::SETTINGS_KEY_CLI_SIMPLE), QStringLiteral("Antigravity"));
        wdSettings->setValue(QLatin1String(CliTemplateTransport::SETTINGS_KEY_CLI_HARD), QStringLiteral("Antigravity"));
        wdSettings->sync();

        PaneGenTemplate restarted;
        restarted.setAvailableClis(clis);

        auto *radioOpenAi = restarted.findChild<QRadioButton *>(QStringLiteral("radioButtonOpenAi"));
        auto *radioCli = restarted.findChild<QRadioButton *>(QStringLiteral("radioButtonCli"));
        auto *comboSimple = restarted.findChild<QComboBox *>(QStringLiteral("comboBoxCliSimple"));
        auto *comboHard = restarted.findChild<QComboBox *>(QStringLiteral("comboBoxCliHard"));

        QVERIFY(radioCli->isChecked());
        QVERIFY(!radioOpenAi->isChecked());
        QVERIFY(comboSimple->isEnabled());
        QVERIFY(comboHard->isEnabled());
        QCOMPARE(restarted.selectedSimpleCli(), &cliClaude);
        QCOMPARE(restarted.selectedHardCli(), &cliHigh);
        QVERIFY(OpenAi2::instance()->hasCustomTransport());
        QCOMPARE(DialogAttributes::suggestionCli(), &cliHigh);

        // Switching back to OpenAI API disables both combos, clears custom transport, and bypasses suggestion CLI.
        radioOpenAi->setChecked(true);
        QVERIFY(!comboSimple->isEnabled());
        QVERIFY(!comboHard->isEnabled());
        QVERIFY(!OpenAi2::instance()->hasCustomTransport());
        QCOMPARE(DialogAttributes::suggestionCli(), nullptr);
        QCOMPARE(WorkingDirectoryManager::instance()->settings()
                     ->value(QLatin1String(CliTemplateTransport::SETTINGS_KEY_AI_BACKEND)).toString(),
                 QStringLiteral("openai"));
        QCOMPARE(QSettings().value(QLatin1String(CliTemplateTransport::SETTINGS_KEY_AI_BACKEND)).toString(),
                 QStringLiteral("openai"));
    }

    // On a fresh machine (empty local QSettings), PaneGenTemplate falls back to working-dir settings.ini.
    {
        QSettings localSettings;
        localSettings.clear();
        localSettings.sync();

        auto wdSettings = WorkingDirectoryManager::instance()->settings();
        wdSettings->setValue(QLatin1String(CliTemplateTransport::SETTINGS_KEY_AI_BACKEND), QStringLiteral("cli"));
        wdSettings->setValue(QLatin1String(CliTemplateTransport::SETTINGS_KEY_CLI_SIMPLE),
                             QStringLiteral("Antigravity - Gemini 4 Neon (Medium)"));
        wdSettings->setValue(QLatin1String(CliTemplateTransport::SETTINGS_KEY_CLI_HARD),
                             QStringLiteral("Antigravity - Gemini 4 Neon (High)"));
        wdSettings->sync();

        PaneGenTemplate freshMachine;
        freshMachine.setAvailableClis(clis);

        QVERIFY(freshMachine.isCliModeSelected());
        QCOMPARE(freshMachine.selectedSimpleCli(), &cliMedium);
        QCOMPARE(freshMachine.selectedHardCli(), &cliHigh);
    }
}

namespace {

QString createMinimalWorkbook(const QString &filePath)
{
    QXlsx::Document doc(filePath);
    doc.addSheet(QStringLiteral("Template"));
    doc.selectSheet(QStringLiteral("Template"));
    doc.write(1, 1, QStringLiteral("TemplateType=fptcustom"));
    doc.write(1, 2, QStringLiteral("SHOES"));
    doc.write(3, 1, QStringLiteral("item_sku"));
    doc.write(3, 2, QStringLiteral("feed_product_type"));
    doc.write(3, 3, QStringLiteral("product_description"));
    doc.write(5, 1, QStringLiteral("SKU-1"));
    doc.write(5, 2, QStringLiteral("SHOES"));
    doc.addSheet(QStringLiteral("Data Definitions"));
    doc.selectSheet(QStringLiteral("Data Definitions"));
    doc.write(2, 2, QStringLiteral("Field Name"));
    doc.write(2, 4, QStringLiteral("Required"));
    doc.write(3, 2, QStringLiteral("item_sku"));
    doc.write(3, 4, QStringLiteral("Required"));
    doc.addSheet(QStringLiteral("Valid Values"));
    doc.selectSheet(QStringLiteral("Template"));
    doc.save();
    return filePath;
}

} // namespace

void GenTemplateCliTests::test_sameLanguageCacheFallbackAndTargetOrdering()
{
    QTemporaryDir rootDir;
    QVERIFY(rootDir.isValid());
    QDir root(rootDir.path());
    QVERIFY(root.mkpath(QStringLiteral("common")));
    QVERIFY(root.mkpath(QStringLiteral("batch")));
    const QDir commonDir(root.filePath(QStringLiteral("common")));
    const QDir batchDir(root.filePath(QStringLiteral("batch")));

    const QString frPath = createMinimalWorkbook(batchDir.filePath(QStringLiteral("PUMPS-TOFILLNEW-FR.xlsm")));
    const QString aePath = createMinimalWorkbook(batchDir.filePath(QStringLiteral("PUMPS-TOFILLNEW-AE.xlsm")));
    const QString comPath = createMinimalWorkbook(batchDir.filePath(QStringLiteral("PUMPS-TOFILLNEW-COM.xlsm")));
    // Create an existing FILLED counterpart for COM (but not for AE).
    createMinimalWorkbook(batchDir.filePath(QStringLiteral("PUMPS-FILLEDNEW-COM.xlsm")));

    // Pass AE alphabetically before COM, just like FileModelToFill::getFilePaths().
    TemplateFiller filler(commonDir.path(), frPath, {aePath, comPath, frPath}, {}, {});

    // 1. Target ordering: FR (source) first, then COM (already FILLED), then AE (new).
    const auto locales = filler.getTargetTemplateLocales();
    QCOMPARE(locales.size(), 3);
    QCOMPARE(locales[0].countryCode, QStringLiteral("FR"));
    QCOMPARE(locales[1].countryCode, QStringLiteral("COM"));
    QCOMPARE(locales[2].countryCode, QStringLiteral("AE"));

    // 2. Same-language cache fallback: COM_EN cached entry is reused for AE_EN and DE_EN,
    //    but NOT for SA_AR (different language).
    const QString comKey = QStringLiteral("all_Amazon V02_COM_EN_SKU-1_bullet_point#%1.value");
    const QString aeKey  = QStringLiteral("all_Amazon V02_AE_EN_SKU-1_bullet_point#%1.value");
    const QString deEnKey = QStringLiteral("all_Amazon V02_DE_EN_SKU-1_bullet_point#%1.value");
    const QString saArKey = QStringLiteral("all_Amazon V02_SA_AR_SKU-1_bullet_point#%1.value");
    const QString payload = QStringLiteral("{\"bullet_points\":[\"a\",\"b\",\"c\",\"d\",\"e\"]}");

    filler.saveAiValue(QStringLiteral("bulletPoints.ini"), comKey, payload);

    QCOMPARE(filler.findAiReplyForLanguage(
                 QStringLiteral("bulletPoints.ini"), aeKey,
                 QStringLiteral("Amazon V02"), QStringLiteral("AE"), QStringLiteral("EN")),
             payload);
    QCOMPARE(filler.findAiReplyForLanguage(
                 QStringLiteral("bulletPoints.ini"), deEnKey,
                 QStringLiteral("Amazon V02"), QStringLiteral("DE"), QStringLiteral("EN")),
             payload);
    QCOMPARE(filler.findAiReplyForLanguage(
                 QStringLiteral("bulletPoints.ini"), saArKey,
                 QStringLiteral("Amazon V02"), QStringLiteral("SA"), QStringLiteral("AR")),
             QString());
}

void GenTemplateCliTests::test_fillerTextDescriptionSingleReplyInCliMode()
{
    OpenAi2::instance()->resetForTests();

    QTemporaryDir rootDir;
    QVERIFY(rootDir.isValid());
    QDir root(rootDir.path());
    QVERIFY(root.mkpath(QStringLiteral("common")));
    QVERIFY(root.mkpath(QStringLiteral("batch")));
    const QDir commonDir(root.filePath(QStringLiteral("common")));
    const QDir batchDir(root.filePath(QStringLiteral("batch")));
    const QString frPath = createMinimalWorkbook(batchDir.filePath(QStringLiteral("PUMPS-TOFILLNEW-FR.xlsm")));
    TemplateFiller filler(commonDir.path(), frPath, {frPath}, {}, {});

    FakeCli simpleCli(QStringLiteral("Antigravity - Neon (Medium)"));
    FakeCli hardCli(QStringLiteral("Antigravity - Neon (High)"));

    CliTemplateTransport transport;
    transport.setClis(&simpleCli, &hardCli);
    transport.setCoalesceDelayMs(0);

    int calls = 0;
    QString calledCliName;
    transport.setInvokerForTests(
        [&](const AbstractCli *cli, const QString &, const QString &, QObject *ctx,
            std::function<void(CliRunResult)> cb) -> QProcess * {
            ++calls;
            calledCliName = cli->getName();
            QTimer::singleShot(0, ctx, [cb = std::move(cb)]() {
                CliRunResult r;
                r.processStarted = true;
                r.exitCode = 0;
                r.output = QStringLiteral("{\"value\":\"<p>Comfortable closed-toe pumps.</p>\"}");
                cb(std::move(r));
            });
            return nullptr;
        });

    OpenAi2::instance()->setCustomTransport(transport.makeTransportCallback(), transport.cacheNamespace());

    FillerText fillerText;
    Attribute attr;
    QHash<QString, QHash<QString, QSet<QString>>> parentVarSkus;
    parentVarSkus[QStringLiteral("P-1")][QStringLiteral("Black")].insert(QStringLiteral("SKU-1"));

    QHash<QString, QHash<QString, QString>> fromValues;
    fromValues[QStringLiteral("SKU-1")][QStringLiteral("contribution_sku#1.value")] = QStringLiteral("SKU-1");

    QHash<QString, QMap<QString, QString>> valuesForAi;
    valuesForAi[QStringLiteral("SKU-1")][QStringLiteral("0_ai_description")] = QStringLiteral("Black closed pump");

    QHash<QString, QHash<QString, QString>> toValuesFrom;
    QHash<QString, QHash<QString, QString>> toValuesLangCommon;
    QHash<QString, QHash<QString, QString>> toValues;

    QString err;
    QVERIFY2(runTaskWithTimeout(
        fillerText.fill(&filler, parentVarSkus,
                        Attribute::AMAZON_V02, Attribute::AMAZON_V02,
                        QStringLiteral("product_description#1.value"),
                        QStringLiteral("product_description#1.value"),
                        &attr, QStringLiteral("SHOES"), QStringLiteral("SHOES"),
                        QStringLiteral("FR"), QStringLiteral("FR"),
                        QStringLiteral("SA"), QStringLiteral("AR"),
                        {}, {}, AbstractFiller::Female, AbstractFiller::Adult,
                        fromValues, valuesForAi, toValuesFrom, toValuesLangCommon, toValues),
        &err), qPrintable(err));

    // Only 1 Hard CLI call (instead of 2 in OpenAI API mode)!
    QCOMPARE(calls, 1);
    QCOMPARE(calledCliName, QStringLiteral("Antigravity - Neon (High)"));
    QCOMPARE(toValues[QStringLiteral("SKU-1")][QStringLiteral("product_description#1.value")],
             QStringLiteral("<p>Comfortable closed-toe pumps.</p>"));
}

void GenTemplateCliTests::test_arabicSaTemplateSheetNames()
{
    QTemporaryDir rootDir;
    QVERIFY(rootDir.isValid());
    QDir root(rootDir.path());
    QVERIFY(root.mkpath(QStringLiteral("common")));
    QVERIFY(root.mkpath(QStringLiteral("batch")));
    const QDir commonDir(root.filePath(QStringLiteral("common")));
    const QDir batchDir(root.filePath(QStringLiteral("batch")));

    const QString frPath = createMinimalWorkbook(batchDir.filePath(QStringLiteral("PUMPS-TOFILLNEW-FR.xlsm")));

    // Build an Arabic V02 SA template using the exact sheet names Amazon Seller Central generates:
    // "النموذج" (Template), "تعريفات البيانات" (Data Definitions), and "القيم الصحيحة" (Valid Values).
    const QString saPath = batchDir.filePath(QStringLiteral("PUMPS-TOFILLNEW-SA.xlsm"));
    {
        QXlsx::Document doc(saPath);
        doc.addSheet(QStringLiteral("تعريفات البيانات"));
        doc.selectSheet(QStringLiteral("تعريفات البيانات"));
        doc.write(2, 1, QStringLiteral("اسم المجموعة"));
        doc.write(2, 2, QStringLiteral("اسم الحقل"));
        doc.write(2, 3, QStringLiteral("اسم الملصق المحلي"));
        doc.write(2, 4, QStringLiteral("القيم المقبولة"));
        doc.write(2, 5, QStringLiteral("مثال"));
        doc.write(2, 6, QStringLiteral("مطلوب؟"));
        doc.write(4, 2, QStringLiteral("contribution_sku#1.value"));
        doc.write(4, 3, QStringLiteral("SKU"));
        doc.write(4, 6, QStringLiteral("مطلوب"));
        doc.write(5, 2, QStringLiteral("product_type#1.value"));
        doc.write(5, 3, QStringLiteral("نوع المنتج"));
        doc.write(5, 6, QStringLiteral("مطلوب"));

        doc.addSheet(QStringLiteral("النموذج"));
        doc.selectSheet(QStringLiteral("النموذج"));
        doc.write(1, 1, QStringLiteral("settings=feedType=256"));
        doc.write(4, 1, QStringLiteral("SKU"));
        doc.write(4, 2, QStringLiteral("نوع المنتج"));
        doc.write(4, 3, QStringLiteral("مستوى التسلسل"));
        doc.write(5, 1, QStringLiteral("contribution_sku#1.value"));
        doc.write(5, 2, QStringLiteral("product_type#1.value"));
        doc.write(5, 3, QStringLiteral("parentage_level[marketplace_id=A17E79C6D8DWNP]#1.value"));
        doc.write(6, 1, QStringLiteral("ABC123"));
        doc.write(6, 2, QStringLiteral("ملحق"));
        // Row 7 col 2 intentionally written with empty string to ensure _get_productType
        // falls back to Valid Values ("SHOES") instead of returning "".
        doc.write(7, 2, QStringLiteral(""));

        doc.addSheet(QStringLiteral("القيم الصحيحة"));
        doc.selectSheet(QStringLiteral("القيم الصحيحة"));
        doc.write(2, 2, QStringLiteral("نوع المنتج - [  ]"));
        doc.write(2, 3, QStringLiteral("SHOES"));
        doc.write(3, 2, QStringLiteral("مستوى التسلسل - [ SHOES ]"));
        doc.write(3, 3, QStringLiteral("الأصل"));
        doc.write(3, 4, QStringLiteral("طفل"));

        doc.save();
    }

    // Initializing TemplateFiller and running checkPossibleValues exercises _selectTemplateSheet,
    // _selectMandatorySheet, _selectValidValuesSheet, and _get_productType on the Arabic SA file.
    TemplateFiller filler(
        commonDir.path(),
        frPath,
        {frPath, saPath},
        {},
        {});
    const auto possible = filler.checkPossibleValues();
    const auto saPossible = possible[Attribute::AMAZON_V02][QStringLiteral("SA")][QStringLiteral("AR")][QStringLiteral("SHOES")];
    QVERIFY(saPossible.contains(QStringLiteral("parentage_level#1.value")));
    QVERIFY(saPossible[QStringLiteral("parentage_level#1.value")].contains(QStringLiteral("الأصل")));
    QVERIFY(saPossible[QStringLiteral("parentage_level#1.value")].contains(QStringLiteral("طفل")));
}

void GenTemplateCliTests::test_spApiAttributePossibleValuesAndFallbackRanking()
{
    // 1. Country -> marketplace ID and (country, lang) -> SP-API locale candidates.
    QCOMPARE(AmazonCatalogApi::marketplaceIdForCountry(QStringLiteral("SA")),
             QStringLiteral("A17E79C6D8DWNP"));
    QCOMPARE(AmazonCatalogApi::marketplaceIdForCountry(QStringLiteral("AE")),
             QStringLiteral("A2VIGQ35RCS4UG"));
    QCOMPARE(AmazonCatalogApi::marketplaceIdForCountry(QStringLiteral("COM")),
             QStringLiteral("ATVPDKIKX0DER"));
    QCOMPARE(AmazonCatalogApi::marketplaceIdForCountry(QStringLiteral("UK")),
             QStringLiteral("A1F83G8C2ARO7P"));
    QCOMPARE(AmazonCatalogApi::marketplaceIdForCountry(QStringLiteral("TR")),
             QStringLiteral("A33AVAJ2PDY3EV"));

    QCOMPARE(AmazonCatalogApi::spApiLocalesFor(QStringLiteral("SA"), QStringLiteral("AR")).first(),
             QStringLiteral("ar_AE"));
    QCOMPARE(AmazonCatalogApi::spApiLocalesFor(QStringLiteral("SA"), QStringLiteral("EN")).first(),
             QStringLiteral("en_AE"));
    QCOMPARE(AmazonCatalogApi::spApiLocalesFor(QStringLiteral("CA"), QStringLiteral("FR")).first(),
             QStringLiteral("fr_CA"));
    QCOMPARE(AmazonCatalogApi::spApiLocalesFor(QStringLiteral("SE"), QStringLiteral("SE")).first(),
             QStringLiteral("sv_SE"));

    // 2. JSON Schema enumNames extraction across simple, nested, array-leaf, allOf/then, $ref,
    //    and free-text-with-examples attributes.
    const QByteArray schemaJson = R"JSON({
        "$defs": {
            "shaftHeightDef": {
                "type": "object",
                "properties": {
                    "value": {
                        "type": "string",
                        "enum": ["ankle", "knee_high"],
                        "enumNames": ["الكاحل", "ارتفاع الركبة"]
                    }
                }
            }
        },
        "properties": {
            "brand": {
                "type": "array",
                "items": {
                    "type": "object",
                    "properties": {
                        "value": {
                            "type": "string",
                            "examples": ["Sony", "Adidas"]
                        }
                    }
                }
            },
            "style": {
                "type": "array",
                "items": {
                    "type": "object",
                    "properties": {
                        "value": {
                            "type": "string",
                            "enum": ["pumps", "classic", "stiletto"],
                            "enumNames": ["حذاء كلاسيكي", "كلاسيكي", "ستيليتو"]
                        }
                    }
                }
            },
            "shaft": {
                "type": "array",
                "items": {
                    "type": "object",
                    "properties": {
                        "height": {
                            "type": "array",
                            "items": { "$ref": "#/$defs/shaftHeightDef" }
                        }
                    }
                }
            },
            "color": {
                "type": "array",
                "items": {
                    "type": "object",
                    "properties": {
                        "standardized_values": {
                            "type": "array",
                            "items": {
                                "type": "string",
                                "enum": ["Black", "Beige"],
                                "enumNames": ["أسود", "بيج"]
                            }
                        }
                    }
                }
            },
            "footwear_size": {
                "type": "array",
                "items": {
                    "type": "object",
                    "allOf": [
                        {
                            "if": {
                                "properties": {
                                    "size_system": { "enum": ["eu_footwear_size_system"] }
                                }
                            },
                            "then": {
                                "properties": {
                                    "size": {
                                        "type": "string",
                                        "enum": ["numeric_36", "numeric_37"],
                                        "enumNames": ["36", "37"]
                                    }
                                }
                            }
                        }
                    ]
                }
            }
        }
    })JSON";

    // Free-text with only `examples` must return empty so Step 2 fallback triggers.
    QVERIFY(AmazonCatalogApi::extractAttributePossibleValuesFromSchema(
                schemaJson, QStringLiteral("brand#1.value")).isEmpty());

    const QStringList styleVals = AmazonCatalogApi::extractAttributePossibleValuesFromSchema(
                schemaJson, QStringLiteral("style#1.value"));
    QCOMPARE(styleVals.size(), 3);
    QVERIFY(styleVals.contains(QStringLiteral("حذاء كلاسيكي")));
    QVERIFY(styleVals.contains(QStringLiteral("ستيليتو")));

    const QStringList shaftVals = AmazonCatalogApi::extractAttributePossibleValuesFromSchema(
                schemaJson, QStringLiteral("shaft#1.height#1.value"));
    QCOMPARE(shaftVals.size(), 2);
    QVERIFY(shaftVals.contains(QStringLiteral("الكاحل")));
    QVERIFY(shaftVals.contains(QStringLiteral("ارتفاع الركبة")));

    const QStringList colorVals = AmazonCatalogApi::extractAttributePossibleValuesFromSchema(
                schemaJson, QStringLiteral("color#1.standardized_values#1"));
    QCOMPARE(colorVals.size(), 2);
    QVERIFY(colorVals.contains(QStringLiteral("أسود")));
    QVERIFY(colorVals.contains(QStringLiteral("بيج")));

    // Conditional allOf/then: extracts size values and never leaks `if` condition enums.
    const QStringList sizeVals = AmazonCatalogApi::extractAttributePossibleValuesFromSchema(
                schemaJson, QStringLiteral("footwear_size#1.size"));
    QCOMPARE(sizeVals, QStringList({QStringLiteral("36"), QStringLiteral("37")}));

    // 3. Fallback locale ranking: highest coverage first, then same language, then UK/EN -> FR/FR, never self.
    QMap<QString, QHash<QString, QStringList>> avail;
    avail[QStringLiteral("SA|EN")][QStringLiteral("brand#1.value")] = {QStringLiteral("Pradize")};
    avail[QStringLiteral("UK|EN")][QStringLiteral("brand#1.value")] = {QStringLiteral("Pradize")};
    avail[QStringLiteral("UK|EN")][QStringLiteral("shaft#1.height#1.value")] = {QStringLiteral("Ankle")};
    avail[QStringLiteral("FR|FR")][QStringLiteral("brand#1.value")] = {QStringLiteral("Pradize")};
    avail[QStringLiteral("FR|FR")][QStringLiteral("shaft#1.height#1.value")] = {QStringLiteral("Cheville")};
    avail[QStringLiteral("COM|EN")][QStringLiteral("brand#1.value")] = {QStringLiteral("Pradize")};

    const QStringList attrs = {QStringLiteral("brand#1.value"), QStringLiteral("shaft#1.height#1.value")};
    // For SA/EN: UK|EN covers 2/2 + same lang EN -> #1; FR|FR covers 2/2 -> #2; COM|EN covers 1/2 -> #3; self SA|EN excluded!
    const QStringList rankedEn = DialogAttributes::rankFallbackLocales(
                QStringLiteral("SA"), QStringLiteral("EN"), attrs, avail);
    QCOMPARE(rankedEn, QStringList({QStringLiteral("UK|EN"), QStringLiteral("FR|FR"), QStringLiteral("COM|EN")}));

    // For BE/FR: FR|FR covers 2/2 + same lang FR -> #1; UK|EN covers 2/2 -> #2!
    const QStringList rankedFr = DialogAttributes::rankFallbackLocales(
                QStringLiteral("BE"), QStringLiteral("FR"), attrs, avail);
    QCOMPARE(rankedFr, QStringList({QStringLiteral("FR|FR"), QStringLiteral("UK|EN"), QStringLiteral("COM|EN"), QStringLiteral("SA|EN")}));

    // 4. TemplateFiller::collectAvailablePossibleValuesByCountry reads templates + non-TODO table rows read-only.
    QTemporaryDir rootDir;
    QVERIFY(rootDir.isValid());
    QDir root(rootDir.path());
    QVERIFY(root.mkpath(QStringLiteral("common")));
    QVERIFY(root.mkpath(QStringLiteral("batch")));
    const QDir commonDir(root.filePath(QStringLiteral("common")));
    const QDir batchDir(root.filePath(QStringLiteral("batch")));

    auto makeV02Doc = [](const QString &path, const QStringList &brands, const QStringList &shafts) {
        QXlsx::Document doc(path);
        doc.addSheet(QStringLiteral("Data Definitions"));
        doc.selectSheet(QStringLiteral("Data Definitions"));
        doc.write(2, 1, QStringLiteral("Group"));
        doc.write(2, 2, QStringLiteral("Field Name"));
        doc.write(2, 3, QStringLiteral("Local Label"));
        doc.write(2, 4, QStringLiteral("Accepted"));
        doc.write(2, 5, QStringLiteral("Example"));
        doc.write(2, 6, QStringLiteral("Required?"));
        doc.write(4, 2, QStringLiteral("contribution_sku#1.value"));
        doc.write(4, 3, QStringLiteral("SKU"));
        doc.write(4, 6, QStringLiteral("Required"));
        doc.write(5, 2, QStringLiteral("product_type#1.value"));
        doc.write(5, 3, QStringLiteral("Product Type"));
        doc.write(5, 6, QStringLiteral("Required"));

        doc.addSheet(QStringLiteral("Template"));
        doc.selectSheet(QStringLiteral("Template"));
        doc.write(1, 1, QStringLiteral("settings=feedType=256"));
        doc.write(4, 1, QStringLiteral("SKU"));
        doc.write(4, 2, QStringLiteral("Product Type"));
        doc.write(4, 3, QStringLiteral("Brand Name"));
        doc.write(4, 4, QStringLiteral("Shaft Height"));
        doc.write(5, 1, QStringLiteral("contribution_sku#1.value"));
        doc.write(5, 2, QStringLiteral("product_type#1.value"));
        doc.write(5, 3, QStringLiteral("brand#1.value"));
        doc.write(5, 4, QStringLiteral("shaft#1.height#1.value"));
        doc.write(6, 1, QStringLiteral("ABC123"));
        doc.write(6, 2, QStringLiteral("SHOES"));

        doc.addSheet(QStringLiteral("Valid Values"));
        doc.selectSheet(QStringLiteral("Valid Values"));
        doc.write(2, 2, QStringLiteral("Product Type - [  ]"));
        doc.write(2, 3, QStringLiteral("SHOES"));
        int row = 3;
        if (!brands.isEmpty()) {
            doc.write(row, 2, QStringLiteral("Brand Name - [ SHOES ]"));
            for (int c = 0; c < brands.size(); ++c)
                doc.write(row, 3 + c, brands[c]);
            ++row;
        }
        if (!shafts.isEmpty()) {
            doc.write(row, 2, QStringLiteral("Shaft Height - [ SHOES ]"));
            for (int c = 0; c < shafts.size(); ++c)
                doc.write(row, 3 + c, shafts[c]);
        }
        doc.save();
    };

    const QString ukPath = batchDir.filePath(QStringLiteral("PUMPS-TOFILLNEW-UK.xlsm"));
    const QString aePath = batchDir.filePath(QStringLiteral("PUMPS-TOFILLNEW-AE.xlsm"));
    makeV02Doc(ukPath, {QStringLiteral("Pradize"), QStringLiteral("Musuly")}, {QStringLiteral("Ankle"), QStringLiteral("Knee High")});
    makeV02Doc(aePath, {}, {});

    TemplateFiller filler(commonDir.path(), ukPath, {ukPath, aePath}, {}, {});
    filler.attributePossibleMissingTable()->recordAttribute(
        Attribute::AMAZON_V02, QStringLiteral("COM"), QStringLiteral("EN"),
        QStringLiteral("SHOES"), QStringLiteral("style#1.value"),
        {QStringLiteral("Classic"), QStringLiteral("Pumps")});
    filler.attributePossibleMissingTable()->recordAttribute(
        Attribute::AMAZON_V02, QStringLiteral("AE"), QStringLiteral("EN"),
        QStringLiteral("SHOES"), QStringLiteral("brand#1.value"),
        {QStringLiteral("TODO")});

    const auto collected = filler.collectAvailablePossibleValuesByCountry(
        Attribute::AMAZON_V02, QStringLiteral("SHOES"));
    QCOMPARE(collected[QStringLiteral("UK|EN")][QStringLiteral("brand#1.value")],
             QStringList({QStringLiteral("Musuly"), QStringLiteral("Pradize")}));
    QCOMPARE(collected[QStringLiteral("UK|EN")][QStringLiteral("shaft#1.height#1.value")],
             QStringList({QStringLiteral("Ankle"), QStringLiteral("Knee High")}));
    QCOMPARE(collected[QStringLiteral("COM|EN")][QStringLiteral("style#1.value")],
             QStringList({QStringLiteral("Classic"), QStringLiteral("Pumps")}));
    // AE|EN's TODO row must NOT appear as a valid fallback source!
    QVERIFY(!collected[QStringLiteral("AE|EN")].contains(QStringLiteral("brand#1.value")));
}

QTEST_MAIN(GenTemplateCliTests)
#include "tst_gentemplatecli.moc"
