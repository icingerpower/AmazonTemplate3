#include "MainWindow.h"
#include "./ui_MainWindow.h"
#include "panes/PaneGenTemplate.h"
#include "panes/PaneSizing.h"
#include "panes/PaneWarnings.h"
#include "panes/PaneMarketplaces.h"
#include "panes/PaneAmzFbmOffer.h"
#include "panes/PaneSales.h"
#include "panes/PanePricing.h"
#include "panes/PanePricingSync.h"
#include "panes/PaneDiscount.h"
#include "panes/PaneCases.h"
#include "panes/PaneGspr.h"
#include "panes/PaneReviews.h"
#include "panes/PaneStore.h"
#include "panes/PaneSettings.h"
#include "AbstractCli.h"

#include <QDir>
#include <QStandardPaths>
#include "../../common/workingdirectory/WorkingDirectoryManager.h"

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , ui(new Ui::MainWindow)
{
    ui->setupUi(this);

    // Extra directories to search beyond the inherited PATH.
    // Covers nvm-managed Node binaries (~/.nvm/versions/node/*/bin)
    // and user-local installs (~/.local/bin).
    QStringList extraPaths;
    const QString home = QDir::homePath();
    extraPaths << home + QStringLiteral("/.local/bin");
    const QDir nvmNodeDir(home + QStringLiteral("/.nvm/versions/node"));
    for (const QString &ver : nvmNodeDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
        extraPaths << nvmNodeDir.filePath(ver + QStringLiteral("/bin"));

    // Synchronous PATH-based CLI availability check. This replaces the previous
    // QCoro-based AvailableCliTable, which crashed at runtime due to a GCC 13
    // coroutine codegen bug in libQCoro6Core.a built at -O2/-O3.
    for (AbstractCli *cli : AbstractCli::ALL_CLIS()) {
        if (!QStandardPaths::findExecutable(cli->getExecutable()).isEmpty()
                || !QStandardPaths::findExecutable(cli->getExecutable(), extraPaths).isEmpty())
            m_availableClis.append(cli);
    }

    auto *paneGenTemplate = new PaneGenTemplate(this);
    paneGenTemplate->setAvailableClis(m_availableClis);
    ui->tabWidget->addTab(paneGenTemplate, tr("Gen Template"));

    auto *paneSizing = new PaneSizing(this);
    paneSizing->setWorkingDir(WorkingDirectoryManager::instance()->workingDir());
    paneSizing->setAvailableClis(m_availableClis);
    ui->tabWidget->addTab(paneSizing, tr("Sizing"));

    auto *paneWarnings = new PaneWarnings(this);
    paneWarnings->setWorkingDir(WorkingDirectoryManager::instance()->workingDir());
    paneWarnings->setAvailableClis(m_availableClis);
    ui->tabWidget->addTab(paneWarnings, tr("Warnings"));

    ui->tabWidget->addTab(new PaneMarketplaces(this), tr("Marketplaces"));
    ui->tabWidget->addTab(new PaneAmzFbmOffer(this), tr("Amz FBM offer"));
    ui->tabWidget->addTab(new PaneSales(this), tr("Sales"));

    auto *panePricing = new PanePricing(this);
    ui->tabWidget->addTab(panePricing, tr("Pricing"));

    auto *panePricingSync = new PanePricingSync(this);
    panePricingSync->setAvailableClis(m_availableClis);
    ui->tabWidget->addTab(panePricingSync, tr("Pricing Sync"));

    ui->tabWidget->addTab(new PaneDiscount(this), tr("Discount"));

    auto *paneCases = new PaneCases(this);
    paneCases->setWorkingDir(WorkingDirectoryManager::instance()->workingDir());
    paneCases->setAvailableClis(m_availableClis);
    ui->tabWidget->addTab(paneCases, tr("Cases"));

    auto *paneGspr = new PaneGspr(this);
    paneGspr->setWorkingDir(WorkingDirectoryManager::instance()->workingDir());
    paneGspr->setAvailableClis(m_availableClis);
    ui->tabWidget->addTab(paneGspr, tr("GSPR"));

    auto *paneReviews = new PaneReviews(this);
    paneReviews->setWorkingDir(WorkingDirectoryManager::instance()->workingDir());
    paneReviews->setAvailableClis(m_availableClis);
    ui->tabWidget->addTab(paneReviews, tr("Reviews"));

    auto *paneStore = new PaneStore(this);
    paneStore->setWorkingDir(WorkingDirectoryManager::instance()->workingDir());
    paneStore->setAvailableClis(m_availableClis);
    ui->tabWidget->addTab(paneStore, tr("Store"));

    auto *paneSettings = new PaneSettings(this);
    paneSettings->setAvailableClis(m_availableClis);
    ui->tabWidget->addTab(paneSettings, tr("Settings"));
}

MainWindow::~MainWindow()
{
    delete ui;
}
