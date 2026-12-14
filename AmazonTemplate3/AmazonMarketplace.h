#ifndef AMAZONMARKETPLACE_H
#define AMAZONMARKETPLACE_H

#include <QString>
#include <QList>
#include <QHash>

class AmazonMarketplace
{
public:
    enum class Region { Europe, MiddleEast, NorthAmerica, Japan };

    // Lookup by country code (ISO 3166-1 alpha-2, e.g. "FR", "DE", "US")
    static const AmazonMarketplace *forCountryCode(const QString &countryCode);
    // Lookup by marketplace ID (e.g. "A13V1IB3VIYZZH")
    static const AmazonMarketplace *forMarketplaceId(const QString &marketplaceId);
    // All marketplaces in a region
    static QList<const AmazonMarketplace *> forRegion(Region region);
    // Marketplaces of European Union member states (Europe region minus GB)
    static QList<const AmazonMarketplace *> europeanUnion();
    // Full registry
    static const QList<AmazonMarketplace> &all();

    QString marketplaceId() const { return m_marketplaceId; }
    QString countryCode()   const { return m_countryCode; }
    QString countryName()   const { return m_countryName; }
    Region  region()        const { return m_region; }
    // SP-API endpoint host (e.g. "sellingpartnerapi-eu.amazon.com")
    QString endpoint()      const { return m_endpoint; }
    // AWS signing region (e.g. "eu-west-1")
    QString awsRegion()     const { return m_awsRegion; }
    // LWA account credential group ("eu", "ae", "sa", "na", "jp"):
    // UAE (AE) and Saudi Arabia (SA) use the EU SP-API host but have separate
    // Seller Central Merchant Tokens and LWA refresh tokens.
    QString lwaRegionKey()  const {
        switch (m_region) {
        case Region::Europe:       return QStringLiteral("eu");
        case Region::MiddleEast:   return m_countryCode.toLower();
        case Region::NorthAmerica: return QStringLiteral("na");
        case Region::Japan:        return QStringLiteral("jp");
        }
        return QStringLiteral("eu");
    }
    // True only for mainland EU marketplaces that share the single Pan-EU FBA pool.
    // GB, AE, SA, US, CA, MX, JP each maintain isolated FBA inventory pools.
    bool sharesMainlandEuFbaPool() const {
        return m_region == Region::Europe && m_countryCode != QLatin1String("GB");
    }

    // Language spoken on this marketplace's Amazon storefront (for CLI
    // translation instructions) — not the same as the country name; several
    // English-speaking marketplaces (GB, US, CA, IE, AE) share "English", and
    // Belgium's marketplace serves French only (fr_BE, no nl_BE listings).
    QString languageName() const {
        static const QHash<QString,QString> s_map = {
            {"GB", QStringLiteral("English")}, {"US", QStringLiteral("English")},
            {"CA", QStringLiteral("English")}, {"IE", QStringLiteral("English")},
            {"AE", QStringLiteral("English")}, {"SA", QStringLiteral("Arabic")},
            {"DE", QStringLiteral("German")},  {"FR", QStringLiteral("French")},
            {"BE", QStringLiteral("French")},  {"ES", QStringLiteral("Spanish")},
            {"MX", QStringLiteral("Spanish")}, {"IT", QStringLiteral("Italian")},
            {"NL", QStringLiteral("Dutch")},   {"SE", QStringLiteral("Swedish")},
            {"PL", QStringLiteral("Polish")},  {"JP", QStringLiteral("Japanese")},
        };
        return s_map.value(m_countryCode, m_countryCode);
    }

    // ISO 639-1 code for languageName() (e.g. "EN", "DE", "AR") — short label for
    // CLI translation instructions, paired with the country codes that share it.
    QString languageCode() const {
        static const QHash<QString,QString> s_map = {
            {"GB", QStringLiteral("EN")}, {"US", QStringLiteral("EN")},
            {"CA", QStringLiteral("EN")}, {"IE", QStringLiteral("EN")},
            {"AE", QStringLiteral("EN")}, {"SA", QStringLiteral("AR")},
            {"DE", QStringLiteral("DE")}, {"FR", QStringLiteral("FR")},
            {"BE", QStringLiteral("FR")}, {"ES", QStringLiteral("ES")},
            {"MX", QStringLiteral("ES")}, {"IT", QStringLiteral("IT")},
            {"NL", QStringLiteral("NL")}, {"SE", QStringLiteral("SV")},
            {"PL", QStringLiteral("PL")}, {"JP", QStringLiteral("JA")},
        };
        return s_map.value(m_countryCode, m_countryCode);
    }

    // Returns the "sales-channel" value used in Amazon order reports (e.g. "Amazon.de").
    QString salesChannelName() const {
        static const QHash<QString,QString> s_map = {
            {"GB", QStringLiteral("Amazon.co.uk")},
            {"US", QStringLiteral("Amazon.com")},
            {"MX", QStringLiteral("Amazon.com.mx")},
            {"JP", QStringLiteral("Amazon.co.jp")},
        };
        return s_map.value(m_countryCode,
            QStringLiteral("Amazon.") + m_countryCode.toLower());
    }

private:
    AmazonMarketplace(QString marketplaceId, QString countryCode,
                      QString countryName, Region region,
                      QString endpoint, QString awsRegion);

    QString m_marketplaceId;
    QString m_countryCode;
    QString m_countryName;
    Region  m_region;
    QString m_endpoint;
    QString m_awsRegion;
};

#endif // AMAZONMARKETPLACE_H
