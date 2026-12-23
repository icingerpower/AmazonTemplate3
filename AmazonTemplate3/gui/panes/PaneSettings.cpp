#pragma GCC optimize("O1")
#include "PaneSettings.h"
#include "ui_PaneSettings.h"
#include "SettingsTable.h"
#include "TemuStoreModel.h"
#include "OpenAi2.h"
#include "AbstractCli.h"
#include "apis/CjDropshippingApi.h"
#include "apis/ImageHostUploader.h"
#include "marketplaces/AbstractApiSettingsSection.h"
#include "../../common/workingdirectory/WorkingDirectoryManager.h"

#include <QByteArray>
#include <QClipboard>
#include <QColor>
#include <QComboBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpacerItem>
#include <QStandardItemModel>
#include <QTimer>
#include <QVBoxLayout>

PaneSettings::PaneSettings(QWidget *parent)
    : QWidget(parent)
    , ui(new Ui::PaneSettings)
{
    ui->setupUi(this);

    // The CLI list is now built synchronously in MainWindow via PATH lookup,
    // so there is nothing to refresh. The button is kept for UI consistency
    // but is left without a handler.
    ui->buttonRefreshCliTools->setEnabled(false);

    _loadSettings();
    _buildDynamicApiSections();
    _connectSlots();
}

PaneSettings::~PaneSettings()
{
    delete ui;
}

void PaneSettings::setAvailableClis(const QList<AbstractCli *> &clis)
{
    m_availableClis = clis;

    const QList<AbstractCli *> &all = AbstractCli::ALL_CLIS();
    auto *model = new QStandardItemModel(all.size(), 3, this);
    model->setHorizontalHeaderLabels({tr("CLI"), tr("Executable"), tr("Status")});
    for (int i = 0; i < all.size(); ++i) {
        model->setItem(i, 0, new QStandardItem(all[i]->getName()));
        model->setItem(i, 1, new QStandardItem(all[i]->getExecutable()));
        const bool available = clis.contains(all[i]);
        auto *statusItem = new QStandardItem(available ? tr("Available") : tr("Not installed"));
        statusItem->setForeground(available ? QColor(Qt::darkGreen) : QColor(Qt::gray));
        model->setItem(i, 2, statusItem);
    }
    ui->tableViewCliTools->setModel(model);
    ui->tableViewCliTools->horizontalHeader()->setStretchLastSection(true);
    ui->tableViewCliTools->verticalHeader()->hide();
}

void PaneSettings::_loadSettings()
{
    auto *st = SettingsTable::instance();

    ui->lineEditOpenAiKey->setText(st->value(SettingsTable::KEY_OPENAI_API_KEY));

    ui->lineEditLwaClientId->setText(st->value(SettingsTable::KEY_LWA_CLIENT_ID));
    ui->lineEditLwaClientSecret->setText(st->value(SettingsTable::KEY_LWA_CLIENT_SECRET));

    ui->lineEditEuLwaRefreshToken->setText(st->value(SettingsTable::KEY_EU_LWA_REFRESH_TOKEN));
    ui->lineEditEuSellerId->setText(st->value(SettingsTable::KEY_EU_SELLER_ID));

    ui->lineEditNaLwaRefreshToken->setText(st->value(SettingsTable::KEY_NA_LWA_REFRESH_TOKEN));
    ui->lineEditNaSellerId->setText(st->value(SettingsTable::KEY_NA_SELLER_ID));

    ui->lineEditJpLwaRefreshToken->setText(st->value(SettingsTable::KEY_JP_LWA_REFRESH_TOKEN));
    ui->lineEditJpSellerId->setText(st->value(SettingsTable::KEY_JP_SELLER_ID));

    ui->lineEditAeLwaRefreshToken->setText(st->value(SettingsTable::KEY_AE_LWA_REFRESH_TOKEN));
    ui->lineEditAeSellerId->setText(st->value(SettingsTable::KEY_AE_SELLER_ID));

    ui->lineEditSaLwaRefreshToken->setText(st->value(SettingsTable::KEY_SA_LWA_REFRESH_TOKEN));
    ui->lineEditSaSellerId->setText(st->value(SettingsTable::KEY_SA_SELLER_ID));

    {
        QSignalBlocker b1(ui->comboBoxImageHostProvider);
        ui->comboBoxImageHostProvider->clear();
        ui->comboBoxImageHostProvider->addItem(tr("FTP / FTPS (e.g. icinger.fr)"),
                                               QStringLiteral("ftp"));
        ui->comboBoxImageHostProvider->addItem(tr("ImgBB"),
                                               QStringLiteral("imgbb"));
    }
    {
        QSignalBlocker b2(ui->comboBoxImageHostFtpTls);
        ui->comboBoxImageHostFtpTls->clear();
        ui->comboBoxImageHostFtpTls->addItem(tr("FTPS – Explicit TLS (port 21)"),
                                             QStringLiteral("explicit"));
        ui->comboBoxImageHostFtpTls->addItem(tr("FTP – Plain (port 21)"),
                                             QStringLiteral("plain"));
        ui->comboBoxImageHostFtpTls->addItem(tr("FTPS – Implicit TLS (port 990)"),
                                             QStringLiteral("implicit"));
    }

    const ImageHostConfig imgCfg = st->imageHostConfig();
    {
        QSignalBlocker b1(ui->comboBoxImageHostProvider);
        const int pIdx = ui->comboBoxImageHostProvider->findData(
            ImageHostConfig::providerToString(imgCfg.provider));
        ui->comboBoxImageHostProvider->setCurrentIndex(pIdx >= 0 ? pIdx : 0);
    }
    ui->lineEditImgbbApiKey->setText(imgCfg.imgbbApiKey);
    ui->lineEditImageHostFtpHost->setText(imgCfg.ftpHost);
    {
        QSignalBlocker bPort(ui->spinBoxImageHostFtpPort);
        ui->spinBoxImageHostFtpPort->setValue(imgCfg.ftpPort);
    }
    {
        QSignalBlocker bTls(ui->comboBoxImageHostFtpTls);
        const int tIdx = ui->comboBoxImageHostFtpTls->findData(
            ImageHostConfig::tlsModeToString(imgCfg.ftpTlsMode));
        ui->comboBoxImageHostFtpTls->setCurrentIndex(tIdx >= 0 ? tIdx : 0);
    }
    {
        QSignalBlocker bIns(ui->checkBoxImageHostFtpInsecureTls);
        ui->checkBoxImageHostFtpInsecureTls->setChecked(imgCfg.ftpAllowInsecureTls);
    }
    ui->lineEditImageHostFtpUser->setText(imgCfg.ftpUser);
    ui->lineEditImageHostFtpPassword->setText(imgCfg.ftpPassword);
    ui->lineEditImageHostFtpRemoteDir->setText(imgCfg.ftpRemoteDir);
    ui->lineEditImageHostFtpPublicUrl->setText(imgCfg.ftpPublicBaseUrl);
    _updateImageHostVisibility();

    ui->lineEditTemuAppKey->setText(st->value(SettingsTable::KEY_TEMU_APP_KEY));
    ui->lineEditTemuAppSecret->setText(st->value(SettingsTable::KEY_TEMU_APP_SECRET));

    m_temuStoreModel = new TemuStoreModel(this);
    ui->tableViewTemuStores->setModel(m_temuStoreModel);
    ui->tableViewTemuStores->horizontalHeader()->setStretchLastSection(true);
    ui->tableViewTemuStores->verticalHeader()->hide();

    const QString openAiKey = st->value(SettingsTable::KEY_OPENAI_API_KEY);
    if (!openAiKey.isEmpty()) {
        OpenAi2::instance()->init(openAiKey);
        OpenAi2::instance()->setMaxQueriesSameTime(10);
    }
}

void PaneSettings::_connectSlots()
{
    auto *st = SettingsTable::instance();

    connect(ui->lineEditOpenAiKey, &QLineEdit::textChanged, this, [st](const QString &v) {
        st->setValue(SettingsTable::KEY_OPENAI_API_KEY, v);
        if (!v.isEmpty()) {
            OpenAi2::instance()->init(v);
            OpenAi2::instance()->setMaxQueriesSameTime(10);
        }
    });

    connect(ui->lineEditLwaClientId, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_LWA_CLIENT_ID, v); });
    connect(ui->lineEditLwaClientSecret, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_LWA_CLIENT_SECRET, v); });

    connect(ui->lineEditEuLwaRefreshToken, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_EU_LWA_REFRESH_TOKEN, v); });
    connect(ui->lineEditEuSellerId, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_EU_SELLER_ID, v); });

    connect(ui->lineEditNaLwaRefreshToken, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_NA_LWA_REFRESH_TOKEN, v); });
    connect(ui->lineEditNaSellerId, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_NA_SELLER_ID, v); });

    connect(ui->lineEditJpLwaRefreshToken, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_JP_LWA_REFRESH_TOKEN, v); });
    connect(ui->lineEditJpSellerId, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_JP_SELLER_ID, v); });

    connect(ui->lineEditAeLwaRefreshToken, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_AE_LWA_REFRESH_TOKEN, v); });
    connect(ui->lineEditAeSellerId, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_AE_SELLER_ID, v); });

    connect(ui->lineEditSaLwaRefreshToken, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_SA_LWA_REFRESH_TOKEN, v); });
    connect(ui->lineEditSaSellerId, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_SA_SELLER_ID, v); });

    connect(ui->comboBoxImageHostProvider, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this, st](int) {
        st->setValue(SettingsTable::KEY_IMAGE_HOST_PROVIDER,
                     ui->comboBoxImageHostProvider->currentData().toString());
        _updateImageHostVisibility();
    });
    connect(ui->lineEditImgbbApiKey, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_IMGBB_API_KEY, v); });
    connect(ui->lineEditImageHostFtpHost, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_HOST, v); });
    connect(ui->spinBoxImageHostFtpPort, QOverload<int>::of(&QSpinBox::valueChanged),
            this, [st](int v){ st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_PORT, QString::number(v)); });
    connect(ui->comboBoxImageHostFtpTls, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this, st](int) {
        const QString tls = ui->comboBoxImageHostFtpTls->currentData().toString();
        st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_TLS_MODE, tls);
        // Auto-adjust standard port when user switches between implicit (990) and explicit/plain (21).
        if (tls == QLatin1String("implicit") && ui->spinBoxImageHostFtpPort->value() == 21)
            ui->spinBoxImageHostFtpPort->setValue(990);
        else if (tls != QLatin1String("implicit") && ui->spinBoxImageHostFtpPort->value() == 990)
            ui->spinBoxImageHostFtpPort->setValue(21);
        ui->checkBoxImageHostFtpInsecureTls->setEnabled(tls != QLatin1String("plain"));
    });
    connect(ui->checkBoxImageHostFtpInsecureTls, &QCheckBox::toggled,
            this, [st](bool checked) {
        st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_INSECURE_TLS,
                     checked ? QStringLiteral("true") : QStringLiteral("false"));
    });
    connect(ui->lineEditImageHostFtpUser, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_USER, v); });
    connect(ui->lineEditImageHostFtpPassword, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_PASSWORD, v); });
    connect(ui->lineEditImageHostFtpRemoteDir, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_REMOTE_DIR, v); });
    connect(ui->lineEditImageHostFtpPublicUrl, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_PUBLIC_URL, v); });
    connect(ui->buttonTestImageHost, &QPushButton::clicked,
            this, [this]() { m_testImageHostTask = _testImageHostUpload(); });

    connect(ui->lineEditTemuAppKey, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_TEMU_APP_KEY, v); });
    connect(ui->lineEditTemuAppSecret, &QLineEdit::textChanged,
            this, [st](const QString &v){ st->setValue(SettingsTable::KEY_TEMU_APP_SECRET, v); });

    connect(ui->buttonAddTemuStore, &QPushButton::clicked,
            this, [this]() { m_temuStoreModel->addStore(); });
    connect(ui->buttonRemoveTemuStore, &QPushButton::clicked,
            this, [this]() {
                const QModelIndex idx = ui->tableViewTemuStores->currentIndex();
                if (idx.isValid())
                    m_temuStoreModel->removeStore(idx.row());
            });

    _wireCopyButton(ui->buttonCopyLwaClientId,          ui->lineEditLwaClientId);
    _wireCopyButton(ui->buttonCopyLwaClientSecret,      ui->lineEditLwaClientSecret);
    _wireCopyButton(ui->buttonCopyEuLwaRefreshToken,    ui->lineEditEuLwaRefreshToken);
    _wireCopyButton(ui->buttonCopyNaLwaRefreshToken,    ui->lineEditNaLwaRefreshToken);
    _wireCopyButton(ui->buttonCopyJpLwaRefreshToken,    ui->lineEditJpLwaRefreshToken);
    _wireCopyButton(ui->buttonCopyAeLwaRefreshToken,    ui->lineEditAeLwaRefreshToken);
    _wireCopyButton(ui->buttonCopySaLwaRefreshToken,    ui->lineEditSaLwaRefreshToken);
    _wireCopyButton(ui->buttonCopyTemuAppKey,           ui->lineEditTemuAppKey);
    _wireCopyButton(ui->buttonCopyTemuAppSecret,        ui->lineEditTemuAppSecret);
    _wireCopyButton(ui->buttonCopyOpenAiKey,            ui->lineEditOpenAiKey);
    _wireCopyButton(ui->buttonCopyImageHostFtpPassword, ui->lineEditImageHostFtpPassword);
    _wireCopyButton(ui->buttonCopyImgbbApiKey,          ui->lineEditImgbbApiKey);
}

void PaneSettings::_wireCopyButton(QPushButton *button, QLineEdit *edit)
{
    if (!button || !edit)
        return;

    button->setText(tr("Copied"));
    const int copiedWidth = button->sizeHint().width();
    button->setText(tr("Copy"));
    button->setMinimumWidth(qMax(button->sizeHint().width(), copiedWidth));
    button->setToolTip(tr("Copy value to clipboard"));
    button->setEnabled(!edit->text().isEmpty());

    auto *resetTimer = new QTimer(button);
    resetTimer->setSingleShot(true);
    resetTimer->setInterval(1500);
    connect(resetTimer, &QTimer::timeout, button, [button]() {
        button->setText(tr("Copy"));
    });

    connect(edit, &QLineEdit::textChanged, button, [button, resetTimer](const QString &v) {
        const bool hasText = !v.isEmpty();
        button->setEnabled(hasText);
        if (!hasText && resetTimer->isActive()) {
            resetTimer->stop();
            button->setText(tr("Copy"));
        }
    });

    QPointer<QLineEdit> editPtr(edit);
    connect(button, &QPushButton::clicked, button, [button, editPtr, resetTimer]() {
        if (!editPtr)
            return;
        const QString value = editPtr->text();
        if (value.isEmpty())
            return;
        if (QClipboard *cb = QGuiApplication::clipboard())
            cb->setText(value);
        button->setText(tr("Copied"));
        resetTimer->start();
    });
}

void PaneSettings::_updateImageHostVisibility()
{
    const bool isFtp = (ui->comboBoxImageHostProvider->currentData().toString()
                        == QLatin1String("ftp"));
    ui->widgetImageHostFtp->setVisible(isFtp);
    ui->widgetImageHostImgbb->setVisible(!isFtp);
    const bool isPlain = (ui->comboBoxImageHostFtpTls->currentData().toString()
                          == QLatin1String("plain"));
    ui->checkBoxImageHostFtpInsecureTls->setEnabled(!isPlain);
}

QCoro::Task<void> PaneSettings::_testImageHostUpload()
{
    const ImageHostConfig cfg = SettingsTable::instance()->imageHostConfig();
    if (!cfg.isConfigured()) {
        ui->labelTestImageHostStatus->setStyleSheet(QStringLiteral("color: #ff6b6b;"));
        ui->labelTestImageHostStatus->setText(
            tr("Please fill the required %1 fields first.").arg(cfg.providerDisplayName()));
        co_return;
    }

    QPointer<PaneSettings> self(this);
    ui->buttonTestImageHost->setEnabled(false);
    ui->labelTestImageHostStatus->setStyleSheet(QStringLiteral("color: #aaa;"));
    const QString modeHint = (cfg.provider == ImageHostConfig::Provider::Ftp)
        ? tr(" [TLS=%1, allowSharedCert=%2]")
              .arg(ImageHostConfig::tlsModeToString(cfg.ftpTlsMode),
                   cfg.ftpAllowInsecureTls ? QStringLiteral("ON") : QStringLiteral("OFF"))
        : QString{};
    ui->labelTestImageHostStatus->setText(tr("Uploading 1×1 test PNG via %1%2…")
                                              .arg(cfg.providerDisplayName(), modeHint));

    // Standard valid 1x1 red PNG (68 bytes).
    static const QByteArray kTestPng = QByteArray::fromBase64(
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==");

    ImageHostUploader uploader(cfg);
    QString publicUrl;
    QString uploadErr;
    co_await uploader.uploadBytes(kTestPng, QStringLiteral("_image_host_test.png"),
                                  &publicUrl, &uploadErr);
    if (!self)
        co_return;

    if (publicUrl.isEmpty()) {
        ui->buttonTestImageHost->setEnabled(true);
        ui->labelTestImageHostStatus->setStyleSheet(QStringLiteral("color: #ff6b6b;"));
        ui->labelTestImageHostStatus->setText(
            tr("Upload failed%1: %2").arg(modeHint, uploadErr));
        co_return;
    }

    ui->labelTestImageHostStatus->setText(tr("Uploaded — verifying %1…").arg(publicUrl));
    bool verified = false;
    QString verifyDetails;
    co_await uploader.verifyPublicUrl(publicUrl, kTestPng, &verified, &verifyDetails);
    if (!self)
        co_return;

    ui->buttonTestImageHost->setEnabled(true);
    if (verified) {
        ui->labelTestImageHostStatus->setStyleSheet(QStringLiteral("color: #69db7c;"));
        ui->labelTestImageHostStatus->setText(verifyDetails);
    } else {
        ui->labelTestImageHostStatus->setStyleSheet(QStringLiteral("color: #ff6b6b;"));
        ui->labelTestImageHostStatus->setText(verifyDetails);
    }
}

void PaneSettings::_buildDynamicApiSections()
{
    auto *st = SettingsTable::instance();
    for (const AbstractApiSettingsSection *sec : AbstractApiSettingsSection::ALL_SECTIONS()) {
        auto *page = new QWidget(ui->toolBox);
        page->setObjectName(QStringLiteral("pageApiSection_") + sec->sectionId());
        auto *pageLay = new QVBoxLayout(page);

        auto *box = new QGroupBox(sec->displayTitle(), page);
        auto *form = new QFormLayout(box);

        if (!sec->docsUrl().isEmpty()) {
            auto *link = new QLabel(
                QStringLiteral("<a href=\"%1\">%1</a>").arg(sec->docsUrl().toHtmlEscaped()), box);
            link->setTextFormat(Qt::RichText);
            link->setOpenExternalLinks(true);
            link->setTextInteractionFlags(Qt::TextBrowserInteraction);
            form->addRow(link);
        }

        QHash<QString, QLineEdit *> editorsByKey;
        for (const ApiSettingField &field : sec->fields()) {
            // Special dropdown widget for CJ EU IOSS Mode (0=Auto, 1=No IOSS, 2=Own IOSS, 3=CJ IOSS)
            if (sec->sectionId() == CjSettingsSection::SECTION_ID
                && field.key == CjSettingsSection::KEY_IOSS_TYPE) {
                auto *combo = new QComboBox(box);
                combo->setObjectName(QStringLiteral("comboApi_") + field.key);
                combo->setToolTip(field.toolTip);
                combo->addItem(tr("Auto (use Amazon order IOSS if present, else Own IOSS)"), QStringLiteral("0"));
                combo->addItem(tr("2 — Use my own IOSS number (do not use CJ IOSS)"),      QStringLiteral("2"));
                combo->addItem(tr("1 — No IOSS (recipient handles import VAT)"),           QStringLiteral("1"));
                combo->addItem(tr("3 — Use CJ's IOSS"),                                    QStringLiteral("3"));
                const QString curVal = st->value(field.key, field.defaultValue).trimmed();
                const int curIdx = combo->findData(curVal);
                combo->setCurrentIndex(curIdx >= 0 ? curIdx : 0);
                const QString key = field.key;
                connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged),
                        this, [st, key, combo](int idx) {
                    if (idx >= 0)
                        st->setValue(key, combo->itemData(idx).toString());
                });
                form->addRow(tr("EU IOSS Mode"), combo);
                continue;
            }

            auto *edit = new QLineEdit(box);
            edit->setObjectName(QStringLiteral("lineEditApi_") + field.key);
            if (!field.placeholder.isEmpty())
                edit->setPlaceholderText(field.placeholder);
            if (!field.toolTip.isEmpty())
                edit->setToolTip(field.toolTip);
            if (field.sensitive)
                edit->setEchoMode(QLineEdit::Password);
            edit->setText(st->value(field.key, field.defaultValue));
            const QString key = field.key;
            connect(edit, &QLineEdit::textChanged, this, [st, key](const QString &v) {
                st->setValue(key, v);
            });
            if (field.sensitive) {
                auto *fieldRow = new QHBoxLayout;
                fieldRow->setContentsMargins(0, 0, 0, 0);
                auto *copyBtn = new QPushButton(tr("Copy"), box);
                copyBtn->setObjectName(QStringLiteral("buttonCopyApi_") + field.key);
                _wireCopyButton(copyBtn, edit);
                fieldRow->addWidget(edit, 1);
                fieldRow->addWidget(copyBtn);
                form->addRow(field.label, fieldRow);
            } else {
                form->addRow(field.label, edit);
            }
            editorsByKey.insert(field.key, edit);
        }

        // CJ Dropshipping convenience: test API key and pick a warehouse ID from CJ's live list.
        if (sec->sectionId() == CjSettingsSection::SECTION_ID) {
            auto *whRow = new QHBoxLayout;
            auto *whCombo = new QComboBox(box);
            whCombo->setMinimumWidth(220);
            auto *btnLoad = new QPushButton(tr("Test & Load CJ Warehouses"), box);
            auto *statusLbl = new QLabel(box);
            statusLbl->setWordWrap(true);
            statusLbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
            whRow->addWidget(btnLoad);
            whRow->addWidget(whCombo, 1);
            form->addRow(tr("Warehouses"), whRow);
            form->addRow(QString(), statusLbl);

            QPointer<QLineEdit> idEdit   = editorsByKey.value(CjSettingsSection::KEY_STORAGE_ID);
            QPointer<QLineEdit> nameEdit = editorsByKey.value(CjSettingsSection::KEY_STORAGE_NAME);

            connect(whCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
                    this, [whCombo, idEdit, nameEdit](int idx) {
                if (idx < 0) return;
                const QString storageId = whCombo->itemData(idx).toString();
                if (storageId.isEmpty()) return;
                if (idEdit)   idEdit->setText(storageId);
                if (nameEdit) nameEdit->setText(whCombo->itemText(idx));
            });

            connect(btnLoad, &QPushButton::clicked,
                    this, [this, btnLoad, whCombo, statusLbl, idEdit]() {
                m_cjWarehousesTask = _loadCjWarehouses(btnLoad, whCombo, statusLbl, idEdit);
            });
        }

        pageLay->addWidget(box);
        pageLay->addStretch(1);

        // Insert before General (last page) so providers sit cleanly beside Amazon & Temu.
        const int insertIdx = qMax(0, ui->toolBox->count() - 1);
        ui->toolBox->insertItem(insertIdx, page, sec->displayTitle());
    }
}

QCoro::Task<void> PaneSettings::_loadCjWarehouses(QPointer<QPushButton> btnPtr,
                                                  QPointer<QComboBox> comboPtr,
                                                  QPointer<QLabel> lblPtr,
                                                  QPointer<QLineEdit> idEdit)
{
    const QString apiKey = SettingsTable::instance()->value(CjSettingsSection::KEY_API_KEY).trimmed();
    if (apiKey.isEmpty()) {
        if (lblPtr) {
            lblPtr->setStyleSheet(QStringLiteral("color: #ff6b6b;"));
            lblPtr->setText(tr("Enter a CJ Dropshipping API key first."));
        }
        co_return;
    }
    if (btnPtr) btnPtr->setEnabled(false);
    if (lblPtr) {
        lblPtr->setStyleSheet(QStringLiteral("color: #aaa;"));
        lblPtr->setText(tr("Connecting to CJ Dropshipping API v2.0…"));
    }

    CjDropshippingApi api(apiKey);
    api.setCacheDir(QDir(WorkingDirectoryManager::instance()->workingDir()
                             .filePath(QStringLiteral("cache/cj"))));
    QList<CjDropshippingApi::Warehouse> warehouses;
    co_await api.fetchWarehouses(&warehouses);

    if (btnPtr) btnPtr->setEnabled(true);
    if (!api.lastError().isEmpty()) {
        if (lblPtr) {
            lblPtr->setStyleSheet(QStringLiteral("color: #ff6b6b;"));
            lblPtr->setText(api.lastError());
        }
        co_return;
    }
    if (comboPtr) {
        QSignalBlocker b(comboPtr);
        comboPtr->clear();
        comboPtr->addItem(tr("-- Select warehouse --"), QString{});
        for (const auto &w : warehouses) {
            const QString label = w.countryCode.isEmpty()
                ? QStringLiteral("%1 (%2)").arg(w.name, w.storageId)
                : QStringLiteral("[%1] %2 (%3)").arg(w.countryCode, w.name, w.storageId);
            comboPtr->addItem(label, w.storageId);
        }
        if (idEdit && !idEdit->text().trimmed().isEmpty()) {
            const int cur = comboPtr->findData(idEdit->text().trimmed());
            if (cur >= 0) comboPtr->setCurrentIndex(cur);
        }
    }
    if (lblPtr) {
        lblPtr->setStyleSheet(QStringLiteral("color: #69db7c;"));
        lblPtr->setText(tr("Connected! Loaded %1 CJ warehouse(s).").arg(warehouses.size()));
    }
}
