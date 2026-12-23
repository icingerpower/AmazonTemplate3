#ifndef ABSTRACTAPISETTINGSSECTION_H
#define ABSTRACTAPISETTINGSSECTION_H

#include <QList>
#include <QString>

// Describes a single API setting exposed by a provider section.
struct ApiSettingField {
    QString key;          // QSettings / CredentialManager key, e.g. "CjApi/apiKey"
    QString label;        // Human-readable form label
    QString placeholder;  // Optional QLineEdit placeholder
    QString toolTip;      // Optional tooltip
    bool    sensitive = false; // true -> OS keychain via CredentialManager
    QString defaultValue;
};

// Recorder-based API settings section (e.g. CJ Dropshipping, future Octopia…).
// Sections register themselves and are rendered dynamically as QToolBox pages
// in PaneSettings and merged into SettingsTable automatically.
class AbstractApiSettingsSection
{
public:
    virtual ~AbstractApiSettingsSection() = default;

    virtual QString sectionId()    const = 0; // unique, e.g. "cj_dropshipping"
    virtual QString displayTitle() const = 0; // e.g. "CJ Dropshipping"
    virtual QString docsUrl()      const { return {}; }
    virtual QList<ApiSettingField> fields() const = 0;

    static const QList<AbstractApiSettingsSection *> &ALL_SECTIONS();
    static const AbstractApiSettingsSection *findSection(const QString &sectionId);
    static QList<ApiSettingField> allFields();

    class Recorder
    {
    public:
        explicit Recorder(AbstractApiSettingsSection *section);
    };

private:
    static QList<AbstractApiSettingsSection *> &getSections();
};

#define DECLARE_API_SETTINGS_SECTION(ClassName)                                     \
    static ClassName instance##ClassName;                                           \
    static AbstractApiSettingsSection::Recorder recorder##ClassName{&instance##ClassName};

// Built-in section for CJ Dropshipping API v2.0 credentials & default warehouse.
class CjSettingsSection : public AbstractApiSettingsSection
{
public:
    static inline const QString SECTION_ID             = QStringLiteral("cj_dropshipping");
    static inline const QString KEY_API_KEY            = QStringLiteral("CjApi/apiKey");
    static inline const QString KEY_STORAGE_ID         = QStringLiteral("CjApi/defaultStorageId");
    static inline const QString KEY_STORAGE_NAME       = QStringLiteral("CjApi/defaultStorageName");
    static inline const QString KEY_MAX_SHIPPING_DAYS  = QStringLiteral("CjApi/maxShippingDays");
    static inline const QString KEY_PREFERRED_LOGISTIC = QStringLiteral("CjApi/preferredLogisticName");
    static inline const QString KEY_IOSS_TYPE          = QStringLiteral("CjApi/iossType");
    static inline const QString KEY_IOSS_NUMBER        = QStringLiteral("CjApi/iossNumber");

    QString sectionId()    const override { return SECTION_ID; }
    QString displayTitle() const override { return QStringLiteral("CJ Dropshipping"); }
    QString docsUrl()      const override { return QStringLiteral("https://www.cjdropshipping.com/my.html#/authorize/API"); }
    QList<ApiSettingField> fields() const override;
};

#endif // ABSTRACTAPISETTINGSSECTION_H
