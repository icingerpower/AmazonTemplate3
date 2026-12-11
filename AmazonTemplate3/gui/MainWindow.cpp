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
#include "OpenAi2.h"
#include "SettingsTable.h"

#include <QApplication>
#include <QDir>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QVBoxLayout>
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

    // Preserve global OpenAi2 initialization that previously ran eagerly inside
    // PaneSettings::_loadSettings(), even when Settings tab has not been opened yet.
    const QString openAiKey = SettingsTable::instance()->value(SettingsTable::KEY_OPENAI_API_KEY);
    if (!openAiKey.isEmpty()) {
        OpenAi2::instance()->init(openAiKey);
        OpenAi2::instance()->setMaxQueriesSameTime(10);
    }

    _addLazyTab(tr("Gen Template"), [this](QWidget *parentWidget) {
        auto *pane = new PaneGenTemplate(parentWidget);
        pane->setAvailableClis(m_availableClis);
        return pane;
    });

    _addLazyTab(tr("Sizing"), [this](QWidget *parentWidget) {
        auto *pane = new PaneSizing(parentWidget);
        pane->setWorkingDir(WorkingDirectoryManager::instance()->workingDir());
        pane->setAvailableClis(m_availableClis);
        return pane;
    });

    _addLazyTab(tr("Warnings"), [this](QWidget *parentWidget) {
        auto *pane = new PaneWarnings(parentWidget);
        pane->setWorkingDir(WorkingDirectoryManager::instance()->workingDir());
        pane->setAvailableClis(m_availableClis);
        return pane;
    });

    _addLazyTab(tr("Marketplaces"), [](QWidget *parentWidget) {
        return new PaneMarketplaces(parentWidget);
    });

    _addLazyTab(tr("Amz FBM offer"), [](QWidget *parentWidget) {
        return new PaneAmzFbmOffer(parentWidget);
    });

    _addLazyTab(tr("Sales"), [](QWidget *parentWidget) {
        return new PaneSales(parentWidget);
    });

    _addLazyTab(tr("Pricing"), [](QWidget *parentWidget) {
        return new PanePricing(parentWidget);
    });

    _addLazyTab(tr("Pricing Sync"), [this](QWidget *parentWidget) {
        auto *pane = new PanePricingSync(parentWidget);
        pane->setAvailableClis(m_availableClis);
        return pane;
    });

    _addLazyTab(tr("Discount"), [](QWidget *parentWidget) {
        return new PaneDiscount(parentWidget);
    });

    _addLazyTab(tr("Cases"), [this](QWidget *parentWidget) {
        auto *pane = new PaneCases(parentWidget);
        pane->setWorkingDir(WorkingDirectoryManager::instance()->workingDir());
        pane->setAvailableClis(m_availableClis);
        return pane;
    });

    _addLazyTab(tr("GSPR"), [this](QWidget *parentWidget) {
        auto *pane = new PaneGspr(parentWidget);
        pane->setWorkingDir(WorkingDirectoryManager::instance()->workingDir());
        pane->setAvailableClis(m_availableClis);
        return pane;
    });

    _addLazyTab(tr("Reviews"), [this](QWidget *parentWidget) {
        auto *pane = new PaneReviews(parentWidget);
        pane->setWorkingDir(WorkingDirectoryManager::instance()->workingDir());
        pane->setAvailableClis(m_availableClis);
        return pane;
    });

    _addLazyTab(tr("Store"), [this](QWidget *parentWidget) {
        auto *pane = new PaneStore(parentWidget);
        pane->setWorkingDir(WorkingDirectoryManager::instance()->workingDir());
        pane->setAvailableClis(m_availableClis);
        return pane;
    });

    _addLazyTab(tr("Settings"), [this](QWidget *parentWidget) {
        auto *pane = new PaneSettings(parentWidget);
        pane->setAvailableClis(m_availableClis);
        return pane;
    });

    _ensureTabLoaded(0);
    ui->tabWidget->setCurrentIndex(0);
    connect(ui->tabWidget, &QTabWidget::currentChanged,
            this, &MainWindow::_ensureTabLoaded);
}

void MainWindow::_addLazyTab(const QString &title, std::function<QWidget *(QWidget *)> factory)
{
    auto *container = new QWidget(ui->tabWidget);
    auto *layout = new QVBoxLayout(container);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    m_tabs.append(TabSlot{container, std::move(factory), false});
    ui->tabWidget->addTab(container, title);
}

void MainWindow::_ensureTabLoaded(int index)
{
    if (index < 0 || index >= m_tabs.size())
        return;
    TabSlot &slot = m_tabs[index];
    if (slot.loaded || !slot.factory)
        return;
    slot.loaded = true;

    const bool showBusyCursor = isVisible();
    if (showBusyCursor)
        QApplication::setOverrideCursor(Qt::WaitCursor);
    const auto cursorGuard = qScopeGuard([showBusyCursor]() {
        if (showBusyCursor)
            QApplication::restoreOverrideCursor();
    });

    QWidget *pane = slot.factory(slot.container);
    slot.container->layout()->addWidget(pane);
    if (slot.container->isVisible())
        pane->show();
}

MainWindow::~MainWindow()
{
    delete ui;
}
