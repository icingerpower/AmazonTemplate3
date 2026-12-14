#ifndef SETTINGSTABLE_H
#define SETTINGSTABLE_H

#include <QAbstractTableModel>
#include <QHash>
#include <QSet>

#include "apis/ImageHostUploader.h"

class SettingsTable : public QAbstractTableModel
{
    Q_OBJECT

public:
    // --- Keys (used by any class to read/write settings) ---
    static const QString KEY_OPENAI_API_KEY;

    static const QString KEY_LWA_CLIENT_ID;
    static const QString KEY_LWA_CLIENT_SECRET;
    static const QString KEY_EU_LWA_REFRESH_TOKEN;
    static const QString KEY_NA_LWA_REFRESH_TOKEN;
    static const QString KEY_JP_LWA_REFRESH_TOKEN;
    static const QString KEY_AE_LWA_REFRESH_TOKEN;
    static const QString KEY_SA_LWA_REFRESH_TOKEN;

    static const QString KEY_EU_SELLER_ID;
    static const QString KEY_NA_SELLER_ID;
    static const QString KEY_JP_SELLER_ID;
    static const QString KEY_AE_SELLER_ID;
    static const QString KEY_SA_SELLER_ID;

    static const QString KEY_IMGBB_API_KEY;
    static const QString KEY_IMAGE_HOST_PROVIDER;
    static const QString KEY_IMAGE_HOST_FTP_HOST;
    static const QString KEY_IMAGE_HOST_FTP_PORT;
    static const QString KEY_IMAGE_HOST_FTP_TLS_MODE;
    static const QString KEY_IMAGE_HOST_FTP_INSECURE_TLS;
    static const QString KEY_IMAGE_HOST_FTP_USER;
    static const QString KEY_IMAGE_HOST_FTP_PASSWORD;
    static const QString KEY_IMAGE_HOST_FTP_REMOTE_DIR;
    static const QString KEY_IMAGE_HOST_FTP_PUBLIC_URL;

    static const QString KEY_TEMU_APP_KEY;
    static const QString KEY_TEMU_APP_SECRET;

    static SettingsTable *instance();

    QString value(const QString &key, const QString &defaultValue = {}) const;
    void setValue(const QString &key, const QString &value);
    ImageHostConfig imageHostConfig() const;

    // True if `key` is one of the credential entries (stored in the OS keychain).
    static bool isSensitiveKey(const QString &key);

    // QAbstractTableModel — 2 columns: Label | Value
    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    bool setData(const QModelIndex &index, const QVariant &value, int role = Qt::EditRole) override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;

private:
    explicit SettingsTable(QObject *parent = nullptr);

    struct Entry {
        QString label;
        QString key;
        bool sensitive;
    };
    static const QList<Entry> ENTRIES;
    static SettingsTable *s_instance;

    mutable QHash<QString, QString> m_secretCache;
    mutable QSet<QString> m_secretMissing;
};

#endif // SETTINGSTABLE_H
