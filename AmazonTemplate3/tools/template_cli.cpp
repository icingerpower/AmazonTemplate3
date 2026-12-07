#include "../../common/types/types.h"
#include "CliTemplateTransport.h"
#include "SettingsTable.h"
#include "AbstractCli.h"
#include "AiFailureTable.h"
#include "AttributeEquivalentTable.h"
#include "AttributesMandatoryAiTable.h"
#include "ExceptionTemplate.h"
#include "FileModelSources.h"
#include "FileModelToFill.h"
#include "TemplateFiller.h"
#include "fillers/FillerSelectable.h"
#include "../../common/openai/ExceptionOpenAiError.h"
#include "../../common/openai/ExceptionOpenAiNotInitialized.h"
#include "../../common/openai/OpenAi2.h"
#include "../../common/types/types.h"
#include "../../common/workingdirectory/WorkingDirectoryManager.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QSet>
#include <QSettings>
#include <QSharedPointer>
#include <QTextStream>
#include <QTimer>

#include <QCoro/QCoroTask>

namespace {

void logLine(const QString &msg)
{
    QTextStream out(stdout);
    out << "[" << QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"))
        << "] " << msg << Qt::endl;
}

void logErr(const QString &msg)
{
    QTextStream err(stderr);
    err << "[" << QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"))
        << "] ERROR: " << msg << Qt::endl;
}

QMap<QString, QString> parseCustomInstructions(const QString &rawText)
{
    QMap<QString, QString> skuPattern_customInstructions;
    const QString customInstructions = rawText.trimmed();
    if (customInstructions.isEmpty())
        return skuPattern_customInstructions;

    const QStringList lines = customInstructions.split(QLatin1Char('\n'));
    skuPattern_customInstructions[QString{}] = lines[0].trimmed();
    if (!skuPattern_customInstructions[QString{}].isEmpty()
        && !skuPattern_customInstructions[QString{}].endsWith(QLatin1Char('.'))) {
        skuPattern_customInstructions[QString{}] += QLatin1Char('.');
    }

    QStringList lastSkus;
    QStringList lastInstructions;
    for (int i = 1; i < lines.size(); ++i) {
        const QString &line = lines[i];
        if (line.startsWith(QLatin1Char('[')) && line.trimmed().endsWith(QLatin1Char(']'))) {
            if (!lastSkus.isEmpty() && !lastInstructions.isEmpty()) {
                for (const QString &sku : std::as_const(lastSkus))
                    skuPattern_customInstructions[sku] = lastInstructions.join(QLatin1Char(' '));
            }
            lastSkus.clear();
            lastInstructions.clear();
            const QString trimmed = line.trimmed();
            const QString lineSkus = trimmed.mid(1, trimmed.size() - 2);
            for (const QString &sku : lineSkus.split(QLatin1Char(',')))
                lastSkus << sku.trimmed();
        } else if (!lastSkus.isEmpty() && !line.trimmed().isEmpty()) {
            QString item = line.trimmed();
            if (!item.endsWith(QLatin1Char('.')))
                item += QLatin1Char('.');
            lastInstructions << item;
        }
    }
    if (!lastSkus.isEmpty() && !lastInstructions.isEmpty()) {
        for (const QString &sku : std::as_const(lastSkus))
            skuPattern_customInstructions[sku] = lastInstructions.join(QLatin1Char(' '));
    }
    return skuPattern_customInstructions;
}

QString extractSuggestedJsonValue(const QString &reply, const QSet<QString> &possibleValues)
{
    const int start = reply.indexOf(QLatin1Char('{'));
    const int end = reply.lastIndexOf(QLatin1Char('}'));
    QString candidate;
    if (start >= 0 && end > start) {
        const QJsonDocument doc = QJsonDocument::fromJson(reply.mid(start, end - start + 1).toUtf8());
        if (doc.isObject()) {
            const QJsonObject obj = doc.object();
            candidate = obj.value(QStringLiteral("suggestedValue")).toString().trimmed();
            if (candidate.isEmpty())
                candidate = obj.value(QStringLiteral("value")).toString().trimmed();
        }
    } else {
        candidate = reply.trimmed();
    }
    if (candidate.isEmpty())
        return {};
    if (possibleValues.contains(candidate))
        return candidate;
    for (const QString &allowed : possibleValues) {
        if (allowed.compare(candidate, Qt::CaseInsensitive) == 0)
            return allowed;
    }
    return {};
}

// Runs an OpenAi2::StepMultipleAsk synchronously via a guarded QEventLoop so
// the FillerSelectable callbacks (whose signatures take const QString&) only
// use co_return and avoid GCC 13's coroutine ICE (cp/call.cc:11096).
bool runStepBlocking(const QSharedPointer<OpenAi2::StepMultipleAsk> &step, QString *errOut)
{
    QEventLoop loop;
    QTimer timeoutTimer;
    timeoutTimer.setSingleShot(true);
    bool timedOut = false;
    QObject::connect(&timeoutTimer, &QTimer::timeout, &loop, [&]() {
        timedOut = true;
        loop.quit();
    });
    timeoutTimer.start(180000);

    bool ok = false;
    QString capturedErr;
    QList<QSharedPointer<OpenAi2::StepMultipleAsk>> steps{step};
    QString model = step->gptModel;
    QCoro::Task<void> subTask = [&]() -> QCoro::Task<void> {
        try {
            co_await OpenAi2::instance()->askGptMultipleTimeCoro(steps, model);
            ok = true;
        } catch (const ExceptionOpenAiError &e) {
            capturedErr = e.error();
        } catch (const ExceptionOpenAiNotInitialized &e) {
            capturedErr = e.error();
        } catch (const std::exception &e) {
            capturedErr = QString::fromUtf8(e.what());
        }
        loop.quit();
        co_return;
    }();
    Q_UNUSED(subTask);

    if (!ok && capturedErr.isEmpty() && !timedOut)
        loop.exec();

    if (timedOut && !ok)
        capturedErr = QStringLiteral("Timed out waiting for OpenAi2 response (180s).");
    if (errOut != nullptr)
        *errOut = capturedErr;
    return ok;
}

bool resolveEquivalenceHeadless(
    TemplateFiller *templateFiller,
    const QString &title,
    const QString &message,
    const FillerSelectable::MissingValueInfo &info)
{
    if (info.fieldIdAmzV02.isEmpty() || info.fromValue.isEmpty() || info.possibleValues.isEmpty()) {
        logErr(QStringLiteral("Headless equivalence callback cannot resolve empty info: %1 — %2")
                   .arg(title, message));
        return false;
    }

    QStringList sortedAllowed = info.possibleValues.values();
    sortedAllowed.sort();

    auto step = QSharedPointer<OpenAi2::StepMultipleAsk>::create();
    step->id = QStringLiteral("headless_equiv_%1_%2").arg(info.fieldIdAmzV02, info.fromValue);
    step->name = QStringLiteral("Headless equivalence resolution");
    step->cachingKey = QStringLiteral("v1_headless_equiv_%1_%2_%3")
                           .arg(info.fieldIdAmzV02, info.fromValue,
                                QString::number(qHash(sortedAllowed.join(QLatin1Char('|')))));
    step->gptModel = QStringLiteral("gpt-5-mini");
    step->gptModelAfterHalfFailure = QStringLiteral("gpt-5.2");
    step->complexity = OpenAi2::Complexity::Simple;
    step->neededReplies = 1;
    step->maxRetries = 6;
    step->chooseBest = OpenAi2::CHOOSE_MOST_FREQUENT;

    const QSet<QString> allowedCopy = info.possibleValues;
    step->getPrompt = [message, info, sortedAllowed](int) -> QString {
        QStringList lines;
        lines << QStringLiteral("You map an Amazon listing attribute value to its exact equivalent in another marketplace/language.")
              << QString{}
              << QStringLiteral("Context:")
              << message
              << QString{}
              << QStringLiteral("Field ID: \"%1\"").arg(info.fieldIdAmzV02)
              << QStringLiteral("Source value: \"%1\"").arg(info.fromValue)
              << QString{}
              << QStringLiteral("Choose the single closest semantic match from these allowed values:")
              << QStringLiteral("- ") + sortedAllowed.join(QStringLiteral("\n- "))
              << QString{}
              << QStringLiteral("Reply with ONLY valid JSON (no markdown): {\"suggestedValue\": \"<exact allowed value>\"}");
        return lines.join(QLatin1Char('\n'));
    };

    QString chosen;
    step->validate = [allowedCopy](const QString &gptReply, const QString &) -> bool {
        return !extractSuggestedJsonValue(gptReply, allowedCopy).isEmpty();
    };
    step->apply = [&chosen, allowedCopy](const QString &gptReply) {
        chosen = extractSuggestedJsonValue(gptReply, allowedCopy);
    };
    step->onLastError = [](const QString &gptReply, QNetworkReply::NetworkError, const QString &err) -> bool {
        qWarning() << "headlessEditMissingCallback OpenAi2 failure:" << err << "last reply:" << gptReply;
        return true;
    };

    QString err;
    if (!runStepBlocking(step, &err)) {
        logErr(QStringLiteral("OpenAi2 equivalence error for %1='%2': %3")
                   .arg(info.fieldIdAmzV02, info.fromValue, err));
        return false;
    }

    if (chosen.isEmpty())
        return false;

    logLine(QStringLiteral("Auto-mapped equivalence [%1]: '%2' -> '%3'")
                .arg(info.fieldIdAmzV02, info.fromValue, chosen));
    templateFiller->attributeEquivalentTable()->recordAttribute(
        info.fieldIdAmzV02, {info.fromValue, chosen});
    return true;
}

QCoro::Task<bool> headlessEditMissingCallback(
    TemplateFiller *templateFiller,
    const QString &title,
    const QString &message,
    const FillerSelectable::MissingValueInfo &info)
{
    co_return resolveEquivalenceHeadless(templateFiller, title, message, info);
}

QString resolveSelectValueHeadless(
    const QString &title,
    const QString &description,
    const QString &aiPrompt,
    const QString &imagePath,
    const QSet<QString> &possibleValues)
{
    if (possibleValues.isEmpty())
        return {};

    QStringList sortedAllowed = possibleValues.values();
    sortedAllowed.sort();

    auto step = QSharedPointer<OpenAi2::StepMultipleAsk>::create();
    step->id = QStringLiteral("headless_select_%1").arg(QString::number(qHash(description)));
    step->name = QStringLiteral("Headless value selection");
    step->cachingKey = QStringLiteral("v1_headless_select_%1_%2")
                           .arg(QString::number(qHash(aiPrompt.isEmpty() ? description : aiPrompt)),
                                QString::number(qHash(sortedAllowed.join(QLatin1Char('|')))));
    if (!imagePath.isEmpty() && QFileInfo::exists(imagePath))
        step->imagePaths << imagePath;
    step->gptModel = QStringLiteral("gpt-5.2");
    step->gptModelAfterHalfFailure = QStringLiteral("gpt-5.2");
    step->complexity = OpenAi2::Complexity::Hard;
    step->neededReplies = 1;
    step->maxRetries = 4;
    step->chooseBest = OpenAi2::CHOOSE_MOST_FREQUENT;

    step->getPrompt = [title, description, aiPrompt, sortedAllowed](int) -> QString {
        QStringList lines;
        if (!aiPrompt.isEmpty())
            lines << aiPrompt << QString{};
        lines << title
              << description
              << QString{}
              << QStringLiteral("Pick the single best allowed value from this exact list:")
              << QStringLiteral("- ") + sortedAllowed.join(QStringLiteral("\n- "))
              << QString{}
              << QStringLiteral("Reply with ONLY valid JSON (no markdown): {\"value\": \"<exact allowed value>\"}");
        return lines.join(QLatin1Char('\n'));
    };

    QString selected;
    step->validate = [possibleValues](const QString &gptReply, const QString &) -> bool {
        return !extractSuggestedJsonValue(gptReply, possibleValues).isEmpty();
    };
    step->apply = [&selected, possibleValues](const QString &gptReply) {
        selected = extractSuggestedJsonValue(gptReply, possibleValues);
    };
    step->onLastError = [](const QString &gptReply, QNetworkReply::NetworkError, const QString &err) -> bool {
        qWarning() << "headlessSelectValueCallback OpenAi2 failure:" << err << "last reply:" << gptReply;
        return true;
    };

    QString err;
    if (!runStepBlocking(step, &err)) {
        logErr(QStringLiteral("OpenAi2 select value error: %1").arg(err));
        return {};
    }

    if (!selected.isEmpty())
        logLine(QStringLiteral("Auto-selected fallback value: '%1'").arg(selected));
    return selected;
}

QCoro::Task<QString> headlessSelectValueCallback(
    TemplateFiller *,
    const QString &title,
    const QString &description,
    const QString &aiPrompt,
    const QString &imagePath,
    const QSet<QString> &possibleValues)
{
    co_return resolveSelectValueHeadless(title, description, aiPrompt, imagePath, possibleValues);
}

} // namespace

int main(int argc, char *argv[])
{
    qRegisterMetaType<QSet<QString>>();
    qRegisterMetaType<QHash<QString, QSet<QString>>>();
    qRegisterMetaType<QMap<QString, bool>>();

    QCoreApplication::setOrganizationName(QStringLiteral("Icinger Power"));
    QCoreApplication::setOrganizationDomain(QStringLiteral("ecomelitepro.com"));
    QCoreApplication::setApplicationName(QStringLiteral("Amazon Template 3"));

    QApplication app(argc, argv);

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Headless CLI for validating and filling Amazon/Temu templates via TemplateFiller"));
    parser.addHelpOption();
    parser.addPositionalArgument(QStringLiteral("command"),
        QStringLiteral("One of: check | fill"));

    QCommandLineOption workingDirOpt(QStringLiteral("working-dir"),
        QStringLiteral("Common working directory containing settings.ini and CSV tables."),
        QStringLiteral("path"));
    QCommandLineOption templateFromOpt(QStringLiteral("template-from"),
        QStringLiteral("Path to the pre-filled source TOFILL template (e.g. *TOFILLNEW-FR.xlsm)."),
        QStringLiteral("path"));
    QCommandLineOption onlyFromOpt(QStringLiteral("only-from"),
        QStringLiteral("Only validate/fill the --template-from workbook itself (Step 2 FR-first mode)."));
    QCommandLineOption targetsOpt(QStringLiteral("targets"),
        QStringLiteral("Optional comma-separated locale suffixes to filter target TOFILL files (e.g. DE,ES,IT,JP)."),
        QStringLiteral("locales"));
    QCommandLineOption autoMandatoryOpt(QStringLiteral("auto-validate-mandatory"),
        QStringLiteral("Automatically accept AI-suggested mandatory attributes for new product types."));
    QCommandLineOption addMandatoryOpt(QStringLiteral("add-mandatory"),
        QStringLiteral("Comma-separated fieldIds to explicitly mark as mandatory."),
        QStringLiteral("fields"));
    QCommandLineOption removeMandatoryOpt(QStringLiteral("remove-mandatory"),
        QStringLiteral("Comma-separated fieldIds to explicitly mark as NOT mandatory."),
        QStringLiteral("fields"));
    QCommandLineOption noAiFallbackOpt(QStringLiteral("no-ai-fallback"),
        QStringLiteral("Disable headless OpenAi2 fallback callbacks for missing selectable equivalences."));
    QCommandLineOption aiBackendOpt(QStringLiteral("ai-backend"),
        QStringLiteral("AI backend override: 'openai' or 'cli' (defaults to working directory settings.ini)."),
        QStringLiteral("backend"));
    QCommandLineOption cliSimpleOpt(QStringLiteral("cli-simple"),
        QStringLiteral("AI CLI name/executable for simpler queries when --ai-backend=cli."),
        QStringLiteral("name"));
    QCommandLineOption cliHardOpt(QStringLiteral("cli-hard"),
        QStringLiteral("AI CLI name/executable for complex queries when --ai-backend=cli."),
        QStringLiteral("name"));

    parser.addOptions({
        workingDirOpt, templateFromOpt, onlyFromOpt,
        targetsOpt, autoMandatoryOpt, addMandatoryOpt, removeMandatoryOpt, noAiFallbackOpt,
        aiBackendOpt, cliSimpleOpt, cliHardOpt
    });
    parser.process(app);

    const QStringList posArgs = parser.positionalArguments();
    if (posArgs.isEmpty()) {
        logErr(QStringLiteral("Missing command (check | fill)."));
        parser.showHelp(1);
    }
    const QString cmd = posArgs.first().trimmed().toLower();
    if (cmd != QLatin1String("check") && cmd != QLatin1String("fill")) {
        logErr(QStringLiteral("Unknown command '%1'. Expected 'check' or 'fill'.").arg(cmd));
        return 1;
    }

    QString workDirPath = parser.value(workingDirOpt).trimmed();
    if (workDirPath.isEmpty()) {
        const QStringList recents = WorkingDirectoryManager::instance()->recentlyOpen();
        if (!recents.isEmpty())
            workDirPath = recents.first();
    }
    if (workDirPath.isEmpty() || !QDir(workDirPath).exists()) {
        logErr(QStringLiteral("Working directory not found. Pass --working-dir <path>."));
        return 1;
    }

    const QString templateFromPath = QFileInfo(parser.value(templateFromOpt).trimmed()).absoluteFilePath();
    if (templateFromPath.isEmpty() || !QFileInfo::exists(templateFromPath)) {
        logErr(QStringLiteral("Source template not found: '%1'. Pass --template-from <path>.")
                   .arg(parser.value(templateFromOpt)));
        return 1;
    }

    WorkingDirectoryManager::instance()->open(workDirPath);
    logLine(QStringLiteral("Working directory: %1").arg(workDirPath));
    logLine(QStringLiteral("Source template:   %1").arg(templateFromPath));

    auto wdSettings = WorkingDirectoryManager::instance()->settings();
    QString aiBackend = parser.value(aiBackendOpt).trimmed().toLower();
    if (aiBackend.isEmpty()) {
        aiBackend = wdSettings->value(
            QLatin1String(CliTemplateTransport::SETTINGS_KEY_AI_BACKEND),
            QLatin1String(CliTemplateTransport::BACKEND_OPENAI)).toString().trimmed().toLower();
    }

    CliTemplateTransport cliTransport;
    if (aiBackend == QLatin1String(CliTemplateTransport::BACKEND_CLI)) {
        QList<AbstractCli *> installedClis;
        for (AbstractCli *cli : AbstractCli::ALL_CLIS()) {
            if (cli->isInstalled())
                installedClis.append(cli);
        }

        auto resolveCli = [&](const QString &wanted, bool preferHard) -> AbstractCli * {
            if (!wanted.isEmpty()) {
                if (AbstractCli *found = AbstractCli::findByName(wanted)) {
                    if (found->isInstalled())
                        return found;
                }
            }
            const QString needle = preferHard ? QStringLiteral("(High)") : QStringLiteral("(Medium)");
            for (AbstractCli *cli : std::as_const(installedClis)) {
                if (cli->getName().contains(needle, Qt::CaseInsensitive))
                    return cli;
            }
            for (AbstractCli *cli : std::as_const(installedClis)) {
                if (!cli->canGenImages())
                    return cli;
            }
            return installedClis.isEmpty() ? nullptr : installedClis.first();
        };

        QString simpleName = parser.value(cliSimpleOpt).trimmed();
        if (simpleName.isEmpty()) {
            simpleName = wdSettings->value(
                QLatin1String(CliTemplateTransport::SETTINGS_KEY_CLI_SIMPLE)).toString().trimmed();
        }
        QString hardName = parser.value(cliHardOpt).trimmed();
        if (hardName.isEmpty()) {
            hardName = wdSettings->value(
                QLatin1String(CliTemplateTransport::SETTINGS_KEY_CLI_HARD)).toString().trimmed();
        }

        AbstractCli *simpleCli = resolveCli(simpleName, false);
        AbstractCli *hardCli = resolveCli(hardName, true);
        if (!simpleCli && !hardCli) {
            logErr(QStringLiteral("AI backend is 'cli' but no installed AI CLI was found."));
            return 1;
        }
        if (!simpleCli) simpleCli = hardCli;
        if (!hardCli) hardCli = simpleCli;

        cliTransport.setClis(simpleCli, hardCli);
        cliTransport.setWorkingDir(
            CliTemplateTransport::ensureCliWorkDir(WorkingDirectoryManager::instance()->workingDir()));
        cliTransport.setLogCallback([](const QString &line) {
            QTextStream out(stdout);
            out << line << Qt::endl;
        });
        OpenAi2::instance()->setCustomTransport(
            cliTransport.makeTransportCallback(),
            cliTransport.cacheNamespace());
        logLine(QStringLiteral("AI backend: CLI (Simple: %1 | Hard: %2)")
                    .arg(simpleCli->getName(), hardCli->getName()));
    } else {
        OpenAi2::instance()->clearCustomTransport();
        const QString openAiKey = SettingsTable::instance()->value(SettingsTable::KEY_OPENAI_API_KEY);
        if (!openAiKey.isEmpty()) {
            OpenAi2::instance()->init(openAiKey);
            OpenAi2::instance()->setMaxQueriesSameTime(10);
            logLine(QStringLiteral("AI backend: OpenAI API"));
        } else if (cmd == QLatin1String("fill")) {
            logErr(QStringLiteral("OpenAI API key is missing in keyring/settings.ini."));
            return 1;
        }
    }

    if (!parser.isSet(noAiFallbackOpt)) {
        FillerSelectable::recordEditCallback(&headlessEditMissingCallback);
        FillerSelectable::recordSelectValueCallback(&headlessSelectValueCallback);
    }

    const QDir batchDir = QFileInfo(templateFromPath).dir();
    FileModelSources modelSources(batchDir.path());
    FileModelToFill modelToFill(batchDir.path());

    QStringList targetPaths;
    if (parser.isSet(onlyFromOpt)) {
        targetPaths << templateFromPath;
    } else if (parser.isSet(targetsOpt)) {
        const QStringList wanted = parser.value(targetsOpt).split(QLatin1Char(','), Qt::SkipEmptyParts);
        for (const QString &cand : modelToFill.getFilePaths()) {
            const QString base = QFileInfo(cand).completeBaseName();
            for (const QString &tok : wanted) {
                const QString trimmedTok = tok.trimmed();
                if (!trimmedTok.isEmpty()
                    && (base.endsWith(QLatin1Char('-') + trimmedTok, Qt::CaseInsensitive)
                        || base.compare(trimmedTok, Qt::CaseInsensitive) == 0)) {
                    targetPaths << cand;
                    break;
                }
            }
        }
        if (targetPaths.isEmpty()) {
            logErr(QStringLiteral("No *TOFILL* files matched --targets=%1 in %2")
                       .arg(parser.value(targetsOpt), batchDir.path()));
            return 1;
        }
    } else {
        targetPaths = modelToFill.getFilePaths();
    }

    logLine(QStringLiteral("Target templates (%1):").arg(targetPaths.size()));
    for (const QString &p : std::as_const(targetPaths))
        logLine(QStringLiteral("  - %1").arg(QFileInfo(p).fileName()));

    QSettings folderSettings(batchDir.absoluteFilePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
    const QMap<QString, QString> customInstructions =
        parseCustomInstructions(folderSettings.value(QStringLiteral("MainWindowExtraInfos")).toString());

    int exitCode = 0;
    QCoro::Task<void> activeTask = [&]() -> QCoro::Task<void> {
        try {
            TemplateFiller filler(
                workDirPath,
                templateFromPath,
                targetPaths,
                modelSources.getFilePaths(),
                customInstructions);

            if (parser.isSet(autoMandatoryOpt)) {
                logLine(QStringLiteral("Checking AI mandatory attributes..."));
                const auto toValidate = co_await filler.findAttributesMandatoryToValidateManually();
                if (!toValidate.addedAi.isEmpty() || !toValidate.removedAi.isEmpty()) {
                    logLine(QStringLiteral("Auto-validating AI mandatory attributes (+%1 / -%2)")
                                .arg(toValidate.addedAi.size())
                                .arg(toValidate.removedAi.size()));
                    filler.validateMandatory(toValidate.addedAi, toValidate.removedAi);
                    filler.mandatoryAttributesAiTable()->save();
                }
            }

            if (parser.isSet(addMandatoryOpt) || parser.isSet(removeMandatoryOpt)) {
                QSet<QString> toAdd;
                for (const QString &f : parser.value(addMandatoryOpt).split(QLatin1Char(','), Qt::SkipEmptyParts))
                    toAdd.insert(f.trimmed());
                QSet<QString> toRem;
                for (const QString &f : parser.value(removeMandatoryOpt).split(QLatin1Char(','), Qt::SkipEmptyParts))
                    toRem.insert(f.trimmed());
                logLine(QStringLiteral("Applying explicit mandatory overrides (+%1 / -%2)")
                            .arg(toAdd.size()).arg(toRem.size()));
                filler.validateMandatory(toAdd, toRem);
            }

            logLine(QStringLiteral("Running checkParentSkus()..."));
            filler.checkParentSkus();
            logLine(QStringLiteral("Running checkPossibleValues()..."));
            filler.checkPossibleValues();
            logLine(QStringLiteral("Running prepareForValidation()..."));
            co_await filler.prepareForValidation();
            logLine(QStringLiteral("Running checkColumnsFilled()..."));
            filler.checkColumnsFilled();
            logLine(QStringLiteral("Running checkPreviewImages()..."));
            const auto previewMap = filler.checkPreviewImages();
            logLine(QStringLiteral("Preview images verified (%1 color groups).").arg(previewMap.size()));
            logLine(QStringLiteral("Running checkKeywords()..."));
            filler.checkKeywords();
            logLine(QStringLiteral("All base checks passed!"));

            if (cmd == QLatin1String("fill")) {
                logLine(QStringLiteral("Running fillValues()..."));
                filler.setProgressCallback([](const QString &status) {
                    if (!status.contains(QStringLiteral(" — ")))
                        logLine(status);
                });
                co_await filler.fillValues();

                auto *failures = filler.aiFailureTable();
                if (failures != nullptr && failures->rowCount() > 0) {
                    logErr(QStringLiteral("Completed with %1 AI failure(s):").arg(failures->rowCount()));
                    for (int r = 0; r < failures->rowCount(); ++r) {
                        QStringList cols;
                        for (int c = 0; c < failures->columnCount(); ++c)
                            cols << failures->data(failures->index(r, c)).toString();
                        logErr(QStringLiteral("  [%1] %2").arg(r + 1).arg(cols.join(QStringLiteral(" | "))));
                    }
                    exitCode = 2;
                } else {
                    logLine(QStringLiteral("Template filling finished with 0 AI failures."));
                    exitCode = 0;
                }
            }
        } catch (const ExceptionTemplate &e) {
            logErr(QStringLiteral("[%1] %2").arg(e.title(), e.error()));
            exitCode = 1;
        } catch (const ExceptionOpenAiNotInitialized &e) {
            logErr(QStringLiteral("[%1] %2").arg(e.title(), e.error()));
            exitCode = 1;
        } catch (const ExceptionOpenAiError &e) {
            logErr(QStringLiteral("[%1] %2").arg(e.title(), e.error()));
            exitCode = 1;
        } catch (const std::exception &e) {
            logErr(QStringLiteral("Unhandled std::exception: %1").arg(QString::fromUtf8(e.what())));
            exitCode = 1;
        }
        QTimer::singleShot(0, &app, [&app, &exitCode]() { app.exit(exitCode); });
        co_return;
    }();
    Q_UNUSED(activeTask);

    return app.exec();
}
