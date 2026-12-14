#ifndef AMAZONPRICINGAPI_H
#define AMAZONPRICINGAPI_H

#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <functional>
#include <memory>

#include <QCoro/QCoroTask>

class QNetworkAccessManager;
class QNetworkReply;
class AmazonDataCache;

class AmazonPricingApi : public QObject
{
    Q_OBJECT
public:
    struct BatchListingResult {
        bool exists = false;
        double price = -1.0;
        QJsonObject body;
    };

    // Borrowed transport; caller keeps it alive through all pending requests.
    void setNetworkAccessManager(QNetworkAccessManager *network) { m_nam = network; }
    // Optional shared observation cache. Omit for mandatory live revalidation.
    void setDataCache(AmazonDataCache *cache) { m_dataCache = cache; }
    // Test hook to override per-region minimum spacing (default 250 ms = 4 req/s).
    void setMinIntervalMsForTests(int ms);
    // Filter a multi-marketplace Listings Items response object down to a single marketplaceId.
    static QJsonObject filterItemForMarketplace(const QJsonObject &item,
                                                const QString &marketplaceId,
                                                bool *existsOut = nullptr);
    // Parse only an offer/current seller price. Reference attributes.list_price
    // is never a fallback. Returns -1 when no current price is present.
    // Pure parser, also usable for cached responses and offline fixture tests.
    static double parseListingPrice(const QJsonObject &root,
                                    const QString &marketplaceId,
                                    QString *productTypeOut = nullptr);
    static double parseListingPrice(const QByteArray &json,
                                    const QString &marketplaceId,
                                    QString *productTypeOut = nullptr);
    static QJsonArray priceOffers(const QString &marketplaceId, const QString &currency,
                                 double newPrice, const QJsonArray &existingOffers,
                                 QString *error = nullptr);

    explicit AmazonPricingApi(const QString &lwaClientId,
                              const QString &lwaClientSecret,
                              const QString &lwaRefreshTokenEu,
                              const QString &lwaRefreshTokenNa,
                              const QString &sellerIdEu,
                              const QString &sellerIdNa,
                              QObject *parent = nullptr);

    void setMiddleEastCredentials(const QString &lwaRefreshTokenAe,
                                  const QString &sellerIdAe,
                                  const QString &lwaRefreshTokenSa,
                                  const QString &sellerIdSa);

    void setJapanCredentials(const QString &lwaRefreshTokenJp,
                             const QString &sellerIdJp);

    // Fetch the B2C listing price for a SKU on a given marketplace.
    // *priceOut       : listing price in the marketplace's currency (-1.0 if no price data).
    // *existsOut      : true when the SKU has an active listing (HTTP 200).
    // *productTypeOut : SP-API product type string from summaries (may be empty); pass nullptr to ignore.
    // *minPriceOut    : seller's minimum_seller_allowed_price from purchasable_offer (-1.0 if none); nullptr to ignore.
    // *maxPriceOut    : seller's maximum_seller_allowed_price from purchasable_offer (-1.0 if none); nullptr to ignore.
    // GCC 13 ICE workaround: params passed by value.
    QCoro::Task<void> fetchListingPrice(QString marketplaceId, QString sku,
                                        double *priceOut, bool *existsOut,
                                        QString *productTypeOut = nullptr,
                                        double *minPriceOut = nullptr,
                                        double *maxPriceOut = nullptr,
                                        QJsonObject *listingOut = nullptr, std::shared_ptr<bool> cancelled = {});

    // Fetch up to 20 SKUs per call across one or more same-region marketplaces via
    // searchListingsItems (GET /listings/2021-08-01/items/{sellerId}).
    // Automatically falls back to fetchListingPrice for comma-containing SKUs or
    // failed batches so no listing is silently dropped.
    // Populates (*out)[sku][marketplaceId] for every requested SKU and marketplaceId.
    QCoro::Task<void> fetchListingsBatch(QStringList marketplaceIds, QStringList skus,
                                         QHash<QString, QHash<QString, BatchListingResult>> *out,
                                         std::shared_ptr<bool> cancelled = {},
                                         std::function<void(const QString &)> log = {});

    // PATCH the purchasable_offer attribute to set a new B2C price.
    // currency: the marketplace currency code (e.g. "EUR", "GBP").
    // newPrice: the new listing price (rounded to 2 decimal places before sending).
    // *success: true on HTTP 200/202 with no INVALID status from Amazon.
    // GCC 13 ICE workaround: params passed by value.
    QCoro::Task<void> patchListingPrice(QString marketplaceId, QString sku,
                                        QString productType, QString currency,
                                        double newPrice, bool *success,
                                        QJsonArray existingOffers = {},
                                        std::shared_ptr<bool> cancelled = {});

    // PATCH purchasable_offer to schedule a time-boxed sale (strike-through)
    // price. listPrice keeps our_price (the regular price); discountedPrice is
    // the sale price applied between startAt and endAt (inclusive). Both are in
    // the marketplace currency. This is the closest the SP-API gets to a
    // "promotion" — it is a scheduled discounted price, not a coupon/deal.
    // *success: true on HTTP 200/202 with no INVALID status from Amazon.
    // GCC 13 ICE workaround: params passed by value.
    // This op replaces the whole purchasable_offer, so both
    // minimum_seller_allowed_price and maximum_seller_allowed_price are
    // deliberately NOT written — i.e. any existing price floor/ceiling is
    // removed (a floor could block the discounted price; the ceiling is dropped
    // by request too).
    QCoro::Task<void> patchListingDiscount(QString marketplaceId, QString sku,
                                           QString productType, QString currency,
                                           double listPrice, double discountedPrice,
                                           QDateTime startAt, QDateTime endAt,
                                           bool *success);

    QString lastError() const { return m_lastError; }

private:
    static QString endpointForMarketplace (const QString &marketplaceId);
    static QString lwaRegionForMarketplace(const QString &marketplaceId);
    QString        sellerIdForMarketplace (const QString &marketplaceId) const;

    QCoro::Task<void>     _getAccessToken(QString lwaRegion, QString *out);
    QCoro::Task<void>     _rateLimit(QString lwaRegion, std::shared_ptr<bool> cancelled = {});
    void                  _adaptRateLimit(const QString &lwaRegion, QNetworkReply *reply);
    void                  _pushCooldown(const QString &lwaRegion, qint64 delayMs);
    QNetworkAccessManager *_nam();

    QString m_lwaClientId;
    QString m_lwaClientSecret;
    QString m_lwaRefreshTokenEu;
    QString m_lwaRefreshTokenNa;
    QString m_lwaRefreshTokenAe;
    QString m_lwaRefreshTokenSa;
    QString m_lwaRefreshTokenJp;
    QString m_sellerIdEu;
    QString m_sellerIdNa;
    QString m_sellerIdAe;
    QString m_sellerIdSa;
    QString m_sellerIdJp;

    QString   m_accessTokenEu;   QDateTime m_accessTokenExpiryEu;
    QString   m_accessTokenNa;   QDateTime m_accessTokenExpiryNa;
    QString   m_accessTokenAe;   QDateTime m_accessTokenExpiryAe;
    QString   m_accessTokenSa;   QDateTime m_accessTokenExpirySa;
    QString   m_accessTokenJp;   QDateTime m_accessTokenExpiryJp;

    QNetworkAccessManager *m_nam = nullptr;
    QElapsedTimer          m_rateClock;
    qint64                 m_nextReqMsEu = 0;
    qint64                 m_nextReqMsNa = 0;
    qint64                 m_nextReqMsJp = 0;
    int                    m_minIntervalMs = 250;
    int                    m_spacingMsEu = 250;
    int                    m_spacingMsNa = 250;
    int                    m_spacingMsJp = 250;
    QString                m_lastError;
    AmazonDataCache       *m_dataCache = nullptr; // borrowed; caller owns lifetime
};

#endif // AMAZONPRICINGAPI_H
