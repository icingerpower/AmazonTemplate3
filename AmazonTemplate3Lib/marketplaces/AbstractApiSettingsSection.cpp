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
        {
            KEY_MAX_SHIPPING_DAYS,
            QObject::tr("Max Shipping Days"),
            QStringLiteral("15"),
            QObject::tr("Prefer the cheapest CJ shipping option whose max delivery estimate is <= this many days "
                        "(e.g. 15 avoids 30-50 day slow shipping lines)."),
            false,
            QStringLiteral("15"),
        },
        {
            KEY_PREFERRED_LOGISTIC,
            QObject::tr("Preferred Shipping Method"),
            QStringLiteral("Optional (e.g. CJPacket YT Ordinary)"),
            QObject::tr("If set and returned by CJ freightCalculate, pre-select this exact shipping line first."),
            false,
            {},
        },
        {
            KEY_IOSS_TYPE,
            QObject::tr("EU IOSS Mode (0=Auto, 1=No IOSS, 2=Own IOSS, 3=CJ IOSS)"),
            QStringLiteral("0"),
            QObject::tr("Controls iossType sent to CJ on non-EU -> EU-27 orders:\n"
                        "0 = Auto (use Amazon order IOSS if present, else Own IOSS number if filled)\n"
                        "1 = No IOSS (recipient handles import VAT)\n"
                        "2 = Use own IOSS number (never use CJ's IOSS)\n"
                        "3 = Use CJ's IOSS"),
            false,
            QStringLiteral("0"),
        },
        {
            KEY_IOSS_NUMBER,
            QObject::tr("EU IOSS Number"),
            QStringLiteral("e.g. IM2500012345"),
            QObject::tr("Your EU IOSS registration number (starts with IM...) sent to CJ when EU IOSS Mode = 2 (Own IOSS)."),
            false,
            {},
        },
    };
}
