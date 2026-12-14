#include "SettingsTable.h"
#include "apis/AmazonAplusApi.h"
#include "apis/AmazonCatalogApi.h"
#include "aplus/APlusBatchRefresher.h"
#include "../../common/workingdirectory/WorkingDirectoryManager.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QDateTime>
#include <QDir>
#include <QTextStream>
#include <QTimer>

#include <QCoro/QCoroTask>

#include <atomic>
#include <csignal>
#include <memory>

namespace {
std::atomic<bool> g_stopRequested{false};

void handleSignal(int)
{
    g_stopRequested.store(true, std::memory_order_relaxed);
}

void logLine(const QString &msg)
{
    QTextStream out(stdout);
    out << "[" << QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"))
        << "] " << msg << Qt::endl;
}
} // namespace

int main(int argc, char *argv[])
{
    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);

    QCoreApplication::setOrganizationName(QStringLiteral("Icinger Power"));
    QCoreApplication::setOrganizationDomain(QStringLiteral("ecomelitepro.com"));
    QCoreApplication::setApplicationName(QStringLiteral("Amazon Template 3"));

    QApplication app(argc, argv);

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Headless A+ women's shoes size-chart refresher (post-9cb0ae1 foot-length delta)"));
    parser.addHelpOption();
    parser.addPositionalArgument(QStringLiteral("command"),
        QStringLiteral("One of: scan | plan | upload | status"));

    QCommandLineOption workingDirOpt(QStringLiteral("working-dir"),
        QStringLiteral("Working directory containing sizing/ (defaults to most recent in app config)."),
        QStringLiteral("path"));
    QCommandLineOption folderOpt(QStringLiteral("folder"),
        QStringLiteral("Restrict plan/upload to one specific sizing subfolder name."),
        QStringLiteral("name"));
    QCommandLineOption limitFoldersOpt(QStringLiteral("limit-folders"),
        QStringLiteral("Maximum eligible folders to plan (0 = all)."),
        QStringLiteral("count"), QStringLiteral("0"));
    QCommandLineOption limitProductsOpt(QStringLiteral("limit-products"),
        QStringLiteral("Maximum products to upload in this run (0 = all; 1 = canary)."),
        QStringLiteral("count"), QStringLiteral("0"));
    QCommandLineOption limitUnitsOpt(QStringLiteral("limit-units"),
        QStringLiteral("Maximum upload units in this run (0 = all)."),
        QStringLiteral("count"), QStringLiteral("0"));
    QCommandLineOption catalogDelayOpt(QStringLiteral("catalog-delay-ms"),
        QStringLiteral("Delay between catalog fetches in ms (default: 1000)."),
        QStringLiteral("ms"), QStringLiteral("1000"));
    QCommandLineOption callDelayOpt(QStringLiteral("call-delay-ms"),
        QStringLiteral("Delay between SP-API upload calls in ms (default: 2000)."),
        QStringLiteral("ms"), QStringLiteral("2000"));
    QCommandLineOption docCooldownOpt(QStringLiteral("doc-cooldown-ms"),
        QStringLiteral("Cooldown after each submitted A+ document in ms (default: 8000)."),
        QStringLiteral("ms"), QStringLiteral("8000"));
    QCommandLineOption productCooldownOpt(QStringLiteral("product-cooldown-ms"),
        QStringLiteral("Cooldown between distinct products in ms (default: 20000)."),
        QStringLiteral("ms"), QStringLiteral("20000"));
    QCommandLineOption excludeMpsOpt(QStringLiteral("exclude-marketplaces"),
        QStringLiteral("Comma-separated marketplace IDs to exclude during plan."),
        QStringLiteral("ids"));
    QCommandLineOption forceOpt(QStringLiteral("force"),
        QStringLiteral("Re-plan even units already marked submitted in the journal."));
    QCommandLineOption noSubmitOpt(QStringLiteral("no-submit"),
        QStringLiteral("Create/associate/validate drafts without calling submitForApproval."));
    QCommandLineOption skipProbeOpt(QStringLiteral("skip-probe"),
        QStringLiteral("Skip initial probeContentDocumentAccess before uploading."));

    parser.addOptions({
        workingDirOpt, folderOpt, limitFoldersOpt, limitProductsOpt, limitUnitsOpt,
        catalogDelayOpt, callDelayOpt, docCooldownOpt, productCooldownOpt,
        excludeMpsOpt, forceOpt, noSubmitOpt, skipProbeOpt
    });
    parser.process(app);

    const QStringList posArgs = parser.positionalArguments();
    if (posArgs.isEmpty()) {
        QTextStream(stderr) << "Error: missing command (scan | plan | upload | status)\n";
        parser.showHelp(1);
    }
    const QString cmd = posArgs.first().trimmed().toLower();

    QString workDirPath = parser.value(workingDirOpt).trimmed();
    if (workDirPath.isEmpty()) {
        const QStringList recents = WorkingDirectoryManager::instance()->recentlyOpen();
        if (!recents.isEmpty())
            workDirPath = recents.first();
    }
    if (workDirPath.isEmpty() || !QDir(workDirPath).exists()) {
        QTextStream(stderr) << "Error: working directory not found. Pass --working-dir <path>.\n";
        return 1;
    }

    WorkingDirectoryManager::instance()->open(workDirPath);
    logLine(QStringLiteral("Working directory: %1").arg(workDirPath));

    APlusBatchRefresher refresher(QDir(workDirPath), &g_stopRequested, logLine);

    if (cmd == QLatin1String("scan")) {
        const APlusScanSummary s = refresher.scanEligibleFolders(
            APlusBatchRefresher::defaultCutoff(), parser.value(folderOpt));
        QTextStream out(stdout);
        out << "Eligible women's shoes (uploaded before "
            << APlusBatchRefresher::defaultCutoff().toString(Qt::ISODate) << "): "
            << s.eligible.size() << "\n"
            << "Skipped men's shoes:    " << s.skippedMenShoes.size() << "\n"
            << "Skipped after cutoff:   " << s.skippedAfterCutoff.size() << "\n"
            << "Skipped never uploaded: " << s.skippedNeverUploaded.size() << "\n"
            << "Skipped other types:    " << s.skippedOtherCategories.size() << "\n\n";
        for (const auto &c : s.eligible) {
            out << "  " << c.folderName
                << " | asin=" << c.parentAsin
                << " | range=" << c.sizeFrom << "-" << c.sizeTo
                << " | uploaded=" << c.aplusUploadedAt.toString(Qt::ISODate) << "\n";
        }
        return 0;
    }

    if (cmd == QLatin1String("status")) {
        APlusBatchJournal journal;
        QString err;
        if (!APlusBatchJournal::load(refresher.journalPath(), &journal, &err)) {
            QTextStream(stderr) << "Error: " << err << "\n";
            return 1;
        }
        QTextStream(stdout) << refresher.formatStatusReport(journal);
        return 0;
    }

    if (cmd != QLatin1String("plan") && cmd != QLatin1String("upload")) {
        QTextStream(stderr) << "Error: unknown command '" << cmd << "'\n";
        return 1;
    }

    // Load credentials natively from OS keychain / WorkingDirectory settings (never logged).
    auto *st = SettingsTable::instance();
    const QString clientId     = st->value(SettingsTable::KEY_LWA_CLIENT_ID);
    const QString clientSecret = st->value(SettingsTable::KEY_LWA_CLIENT_SECRET);
    const QString euRefresh    = st->value(SettingsTable::KEY_EU_LWA_REFRESH_TOKEN);
    const QString naRefresh    = st->value(SettingsTable::KEY_NA_LWA_REFRESH_TOKEN);
    const QString jpRefresh    = st->value(SettingsTable::KEY_JP_LWA_REFRESH_TOKEN);
    const QString aeRefresh    = st->value(SettingsTable::KEY_AE_LWA_REFRESH_TOKEN);
    const QString saRefresh    = st->value(SettingsTable::KEY_SA_LWA_REFRESH_TOKEN);
    const QString euSeller     = st->value(SettingsTable::KEY_EU_SELLER_ID);
    const QString naSeller     = st->value(SettingsTable::KEY_NA_SELLER_ID);
    const QString jpSeller     = st->value(SettingsTable::KEY_JP_SELLER_ID);
    const QString aeSeller     = st->value(SettingsTable::KEY_AE_SELLER_ID);
    const QString saSeller     = st->value(SettingsTable::KEY_SA_SELLER_ID);
    const QString imgbbKey     = st->value(SettingsTable::KEY_IMGBB_API_KEY);

    if (clientId.isEmpty() || clientSecret.isEmpty()
        || (euRefresh.isEmpty() && naRefresh.isEmpty() && jpRefresh.isEmpty()
            && aeRefresh.isEmpty() && saRefresh.isEmpty())) {
        QTextStream(stderr) << "Error: Amazon SP-API LWA credentials could not be loaded from keychain/settings.\n";
        return 1;
    }

    auto catalogApi = std::make_unique<AmazonCatalogApi>(
        clientId, clientSecret, euRefresh, naRefresh, jpRefresh,
        euSeller, naSeller, jpSeller, imgbbKey);
    catalogApi->setMiddleEastCredentials(aeRefresh, aeSeller, saRefresh, saSeller);
    catalogApi->setImageHostConfig(st->imageHostConfig());
    auto aplusApi = std::make_unique<AmazonAplusApi>(
        clientId, clientSecret, euRefresh, naRefresh, jpRefresh);
    aplusApi->setMiddleEastCredentials(aeRefresh, saRefresh);

    auto catalogGw = makeTreeSizingCatalogGateway(catalogApi.get());
    auto uploadGw  = makeAmazonAplusUploadGateway(aplusApi.get());

    int exitCode = 0;
    QCoro::Task<void> activeTask = [&]() -> QCoro::Task<void> {
        if (cmd == QLatin1String("plan")) {
            APlusPlanOptions opts;
            opts.cutoff               = APlusBatchRefresher::defaultCutoff();
            opts.onlyFolder           = parser.value(folderOpt).trimmed();
            opts.limitFolders         = parser.value(limitFoldersOpt).toInt();
            opts.catalogDelayMs       = parser.value(catalogDelayOpt).toInt();
            opts.excludeMarketplaces  = parser.value(excludeMpsOpt).split(QLatin1Char(','), Qt::SkipEmptyParts);
            opts.forceReplanSubmitted = parser.isSet(forceOpt);

            APlusBatchJournal journal;
            co_await refresher.runPlan(catalogGw.get(), opts, &journal);
            logLine(QStringLiteral("Plan saved to %1").arg(refresher.journalPath()));
            logLine(QStringLiteral("Human summary saved to %1").arg(refresher.planSummaryPath()));
            QTextStream(stdout) << refresher.formatStatusReport(journal);
            exitCode = 0;
        } else {
            APlusUploadOptions opts;
            opts.onlyFolder        = parser.value(folderOpt).trimmed();
            opts.limitProducts     = parser.value(limitProductsOpt).toInt();
            opts.limitUnits        = parser.value(limitUnitsOpt).toInt();
            opts.callDelayMs       = parser.value(callDelayOpt).toInt();
            opts.docCooldownMs     = parser.value(docCooldownOpt).toInt();
            opts.productCooldownMs = parser.value(productCooldownOpt).toInt();
            opts.submitForApproval = !parser.isSet(noSubmitOpt);
            opts.skipProbe         = parser.isSet(skipProbeOpt);

            APlusUploadRunResult res;
            co_await refresher.runUpload(uploadGw.get(), opts, &res);
            logLine(res.message);

            switch (res.outcome) {
            case APlusUploadRunResult::Outcome::Completed:
                exitCode = 0;
                break;
            case APlusUploadRunResult::Outcome::PausedManual:
            case APlusUploadRunResult::Outcome::PausedThrottle:
            case APlusUploadRunResult::Outcome::PausedAuth:
            case APlusUploadRunResult::Outcome::PausedNetwork:
                exitCode = 75; // EX_TEMPFAIL — clean pause, safe to resume
                break;
            case APlusUploadRunResult::Outcome::FailedSetup:
                exitCode = 1;
                break;
            }
        }
        QTimer::singleShot(0, &app, [&app, &exitCode]() { app.exit(exitCode); });
        co_return;
    }();
    Q_UNUSED(activeTask);

    return app.exec();
}
