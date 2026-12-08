#include "AbstractApiSettingsSection.h"

#include <QObject>

AbstractApiSettingsSection::Recorder::Recorder(AbstractApiSettingsSection *section)
{
    if (section && !getSections().contains(section))
        getSections().append(section);
}

const QList<AbstractApiSettingsSection *> &AbstractApiSettingsSection::ALL_SECTIONS()
{
    return getSections();
}

const AbstractApiSettingsSection *AbstractApiSettingsSection::findSection(const QString &sectionId)
{
    for (const auto *sec : getSections()) {
        if (sec->sectionId() == sectionId)
            return sec;
    }
    return nullptr;
}

QList<ApiSettingField> AbstractApiSettingsSection::allFields()
{
    QList<ApiSettingField> out;
    for (const auto *sec : getSections())
        out << sec->fields();
    return out;
}

QList<AbstractApiSettingsSection *> &AbstractApiSettingsSection::getSections()
{
    // Explicit built-in registration prevents static-lib linker stripping
    // (same pattern as AbstractInventorySourceFactory::getFactories()).
    static QList<AbstractApiSettingsSection *> list = []() {
        QList<AbstractApiSettingsSection *> l;
        static CjSettingsSection cjSection;
        l << &cjSection;
        return l;
    }();
    return list;
}

QList<ApiSettingField> CjSettingsSection::fields() const
{
    return {
        {
            KEY_API_KEY,
            QObject::tr("API Key"),
            QStringLiteral("CJUserNum@api@..."),
            QObject::tr("CJ Dropshipping API v2.0 key (stored securely in your OS keychain)."),
            true,
            {},
        },
        {
            KEY_STORAGE_ID,
            QObject::tr("Default Warehouse ID"),
            QStringLiteral("e.g. CN / warehouse storageId"),
            QObject::tr("CJ warehouse storageId for Private Inventory queries and pre-inventory orders."),
            false,
            {},
        },
        {
            KEY_STORAGE_NAME,
            QObject::tr("Default Warehouse Name"),
            QStringLiteral("e.g. China Warehouse"),
            QObject::tr("Display label for the selected CJ warehouse."),
            false,
            {},
        },
    };
}
