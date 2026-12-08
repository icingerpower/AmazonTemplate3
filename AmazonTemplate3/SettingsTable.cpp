#include "SettingsTable.h"
#include "../../common/workingdirectory/WorkingDirectoryManager.h"   // (found via include-path, same trick as the rest of the project)
#include "secrets/CredentialManager.h"

namespace {
const QString kSecretApp = QStringLiteral("AmazonTemplate3");
}

SettingsTable *SettingsTable::s_instance = nullptr;

// Keys — must be defined before ENTRIES
const QString SettingsTable::KEY_OPENAI_API_KEY       = "OpenAI/apiKey";
const QString SettingsTable::KEY_LWA_CLIENT_ID        = "AmazonApi/lwaClientId";
const QString SettingsTable::KEY_LWA_CLIENT_SECRET    = "AmazonApi/lwaClientSecret";
const QString SettingsTable::KEY_EU_LWA_REFRESH_TOKEN = "AmazonApi/eu/lwaRefreshToken";
const QString SettingsTable::KEY_NA_LWA_REFRESH_TOKEN = "AmazonApi/na/lwaRefreshToken";
const QString SettingsTable::KEY_JP_LWA_REFRESH_TOKEN = "AmazonApi/jp/lwaRefreshToken";
const QString SettingsTable::KEY_EU_SELLER_ID         = "AmazonApi/eu/sellerId";
const QString SettingsTable::KEY_NA_SELLER_ID         = "AmazonApi/na/sellerId";
const QString SettingsTable::KEY_JP_SELLER_ID         = "AmazonApi/jp/sellerId";
const QString SettingsTable::KEY_IMGBB_API_KEY            = "Imgbb/apiKey";
const QString SettingsTable::KEY_IMAGE_HOST_PROVIDER      = "ImageHost/provider";
const QString SettingsTable::KEY_IMAGE_HOST_FTP_HOST      = "ImageHost/ftpHost";
const QString SettingsTable::KEY_IMAGE_HOST_FTP_PORT      = "ImageHost/ftpPort";
const QString SettingsTable::KEY_IMAGE_HOST_FTP_TLS_MODE     = "ImageHost/ftpTlsMode";
const QString SettingsTable::KEY_IMAGE_HOST_FTP_INSECURE_TLS = "ImageHost/ftpAllowInsecureTls";
const QString SettingsTable::KEY_IMAGE_HOST_FTP_USER         = "ImageHost/ftpUser";
const QString SettingsTable::KEY_IMAGE_HOST_FTP_PASSWORD  = "ImageHost/ftpPassword";
const QString SettingsTable::KEY_IMAGE_HOST_FTP_REMOTE_DIR = "ImageHost/ftpRemoteDir";
const QString SettingsTable::KEY_IMAGE_HOST_FTP_PUBLIC_URL = "ImageHost/ftpPublicBaseUrl";

const QString SettingsTable::KEY_TEMU_APP_KEY             = "TemuApi/appKey";
const QString SettingsTable::KEY_TEMU_APP_SECRET          = "TemuApi/appSecret";

const QList<SettingsTable::Entry> SettingsTable::ENTRIES = {
    {"OpenAI API Key",        KEY_OPENAI_API_KEY,        true},
    {"LWA Client ID",         KEY_LWA_CLIENT_ID,         true},
    {"LWA Client Secret",        KEY_LWA_CLIENT_SECRET,        true},
    {"EU LWA Refresh Token",     KEY_EU_LWA_REFRESH_TOKEN,     true},
    {"NA LWA Refresh Token",     KEY_NA_LWA_REFRESH_TOKEN,     true},
    {"JP LWA Refresh Token",     KEY_JP_LWA_REFRESH_TOKEN,     true},
    {"Europe – Seller ID",    KEY_EU_SELLER_ID,          false},
    {"N. America – Seller ID",KEY_NA_SELLER_ID,          false},
    {"Japan – Seller ID",     KEY_JP_SELLER_ID,          false},
    {"ImgBB API Key",              KEY_IMGBB_API_KEY,             true},
    {"Image Host Provider",        KEY_IMAGE_HOST_PROVIDER,       false},
    {"Image Host FTP Host",        KEY_IMAGE_HOST_FTP_HOST,       false},
    {"Image Host FTP Port",        KEY_IMAGE_HOST_FTP_PORT,       false},
    {"Image Host FTP TLS Mode",       KEY_IMAGE_HOST_FTP_TLS_MODE,     false},
    {"Image Host FTP Insecure TLS",   KEY_IMAGE_HOST_FTP_INSECURE_TLS, false},
    {"Image Host FTP User",           KEY_IMAGE_HOST_FTP_USER,         false},
    {"Image Host FTP Password",    KEY_IMAGE_HOST_FTP_PASSWORD,   true},
    {"Image Host FTP Remote Dir",  KEY_IMAGE_HOST_FTP_REMOTE_DIR, false},
    {"Image Host Public Base URL", KEY_IMAGE_HOST_FTP_PUBLIC_URL, false},
    {"Temu App Key",               KEY_TEMU_APP_KEY,              true},
    {"Temu App Secret",            KEY_TEMU_APP_SECRET,           true},
};

SettingsTable::SettingsTable(QObject *parent)
    : QAbstractTableModel(parent)
{}

SettingsTable *SettingsTable::instance()
{
    if (!s_instance)
        s_instance = new SettingsTable();
    return s_instance;
}

bool SettingsTable::isSensitiveKey(const QString &key)
{
    for (const Entry &e : ENTRIES) {
        if (e.key == key) {
            return e.sensitive;
        }
    }
    return false;
}

QString SettingsTable::value(const QString &key, const QString &defaultValue) const
{
    const QString ini = WorkingDirectoryManager::instance()->settings()->value(key, defaultValue).toString();
    if (isSensitiveKey(key)) {
        // Prefer the keychain; fall back to any legacy plaintext ini value.
        return CredentialManager::lookup(kSecretApp, key, ini);
    }
    return ini;
}

void SettingsTable::setValue(const QString &key, const QString &value)
{
    auto s = WorkingDirectoryManager::instance()->settings();
    if (isSensitiveKey(key)) {
        CredentialManager cred(kSecretApp);
        if (cred.storeAvailable()) {
            QString err;
            if (value.isEmpty()) {
                cred.store().removeSecret(key, &err);
            } else {
                cred.set(key, value, &err);
            }
            // Never keep a plaintext copy in settings.ini.
            if (s->contains(key)) {
                s->remove(key);
            }
        } else if (value.isEmpty()) {
            s->remove(key);
        } else {
            s->setValue(key, value);
        }
    } else if (value.isEmpty()) {
        s->remove(key);
    } else {
        s->setValue(key, value);
    }
    s->sync();

    for (int row = 0; row < ENTRIES.size(); ++row) {
        if (ENTRIES[row].key == key) {
            const QModelIndex idx = index(row, 1);
            emit dataChanged(idx, idx, {Qt::DisplayRole, Qt::EditRole, Qt::UserRole});
            break;
        }
    }
}

ImageHostConfig SettingsTable::imageHostConfig() const
{
    ImageHostConfig cfg;
    cfg.imgbbApiKey      = value(KEY_IMGBB_API_KEY).trimmed();
    cfg.ftpHost          = value(KEY_IMAGE_HOST_FTP_HOST).trimmed();
    bool portOk = false;
    const int parsedPort = value(KEY_IMAGE_HOST_FTP_PORT, QStringLiteral("21")).toInt(&portOk);
    cfg.ftpPort          = (portOk && parsedPort > 0 && parsedPort <= 65535) ? parsedPort : 21;
    cfg.ftpTlsMode          = ImageHostConfig::tlsModeFromString(
                                  value(KEY_IMAGE_HOST_FTP_TLS_MODE, QStringLiteral("explicit")));
    cfg.ftpAllowInsecureTls = value(KEY_IMAGE_HOST_FTP_INSECURE_TLS, QStringLiteral("true"))
                                  .compare(QLatin1String("false"), Qt::CaseInsensitive) != 0;
    cfg.ftpUser             = value(KEY_IMAGE_HOST_FTP_USER).trimmed();
    cfg.ftpPassword      = value(KEY_IMAGE_HOST_FTP_PASSWORD);
    cfg.ftpRemoteDir     = value(KEY_IMAGE_HOST_FTP_REMOTE_DIR).trimmed();
    cfg.ftpPublicBaseUrl = value(KEY_IMAGE_HOST_FTP_PUBLIC_URL).trimmed();

    const QString providerStr = value(KEY_IMAGE_HOST_PROVIDER).trimmed();
    if (!providerStr.isEmpty()) {
        cfg.provider = ImageHostConfig::providerFromString(providerStr);
    } else if (!cfg.ftpHost.isEmpty() && !cfg.ftpPublicBaseUrl.isEmpty()) {
        cfg.provider = ImageHostConfig::Provider::Ftp;
    } else {
        cfg.provider = ImageHostConfig::Provider::ImgBB;
    }
    return cfg;
}

int SettingsTable::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : ENTRIES.size();
}

int SettingsTable::columnCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : 2;
}

QVariant SettingsTable::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= ENTRIES.size())
        return {};

    const Entry &entry = ENTRIES[index.row()];

    if (index.column() == 0) {
        if (role == Qt::DisplayRole)
            return entry.label;
        return {};
    }

    // column 1 — value
    const QString val = value(entry.key);
    if (role == Qt::UserRole || role == Qt::EditRole)
        return val;
    if (role == Qt::DisplayRole)
        return (entry.sensitive && !val.isEmpty()) ? QString("••••••••") : val;
    return {};
}

bool SettingsTable::setData(const QModelIndex &index, const QVariant &value, int role)
{
    if (!index.isValid() || index.column() != 1 || role != Qt::EditRole)
        return false;
    if (index.row() >= ENTRIES.size())
        return false;

    setValue(ENTRIES[index.row()].key, value.toString());
    return true;
}

QVariant SettingsTable::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    return section == 0 ? QStringLiteral("Setting") : QStringLiteral("Value");
}

Qt::ItemFlags SettingsTable::flags(const QModelIndex &index) const
{
    if (!index.isValid())
        return Qt::NoItemFlags;
    Qt::ItemFlags f = Qt::ItemIsEnabled | Qt::ItemIsSelectable;
    if (index.column() == 1)
        f |= Qt::ItemIsEditable;
    return f;
}
