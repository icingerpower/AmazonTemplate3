#ifndef AMAZONINVENTORYAPI_H
#define AMAZONINVENTORYAPI_H

#include <QObject>
#include <QDateTime>
#include <QList>
#include <QString>
#include <QStringList>

#include <QJsonArray>
#include <QJsonObject>

#include <functional>
#include <memory>

#include <QCoro/QCoroTask>

class QNetworkAccessManager;
class AmazonDataCache;

class AmazonInventoryApi : public QObject
{
    Q_OBJECT
public:
    // Publish fresh observations for other panes without changing this caller's
    // report/live refresh behavior or legacy cache invalidation semantics.
    void setDataCache(AmazonDataCache *cache) { m_dataCache = cache; }
    void setReadCancellation(std::shared_ptr<bool> cancelled) { m_cancelled = std::move(cancelled); }
    void setReadProgress(std::function<void(const QString &)> progress) { m_readProgress = std::move(progress); }
    // Borrowed manager for offline transport tests; set before starting a request.
    void setNetworkAccessManager(QNetworkAccessManager *manager) { m_nam = manager; }
    // Test helper to inspect or reset the shared sales rate gate
    static void resetSalesRequestGateForTests(int spacingMs = 2100);
    static int parseSalesUnits(const QByteArray &body); // -1 for malformed/incomplete responses
    static int parseOrderCount(const QByteArray &body);
    QCoro::Task<void> fetchOrderCount(QDateTime from, QDateTime to, int *out);
    static QList<int> parseMonthlyOrderCounts(const QByteArray &body, const QList<QDate> &months,
                                              const QDateTime &until);
    QCoro::Task<void> fetchMonthlyOrderCounts(QList<QDate> months, QDateTime until, QList<int> *out);
    struct InventorySummary {
        QString sku;
        QString asin;
        int     available = 0;  // fulfillableQuantity
        int     inbound   = 0;  // working + shipped + receiving
        QString productName;    // optional product title from report or live summary
    };

    // Per-SKU inventory age / health, parsed from GET_FBA_INVENTORY_PLANNING_DATA.
    // Age buckets hold the number of units that have been in the FBA network for
    // the given number of days. daysOfSupply / unitsSold90 are -1 when the report
    // did not carry the column. Eligibility thresholds are applied by the caller.
    struct InventoryAge {
        QString sku;
        QString asin;
        QString productName;    // report's product-name (fallback title)
        int     available = 0;  // total available units
        // Age buckets (units). The report's granularity varies by store; coarse
        // buckets are filled by summing whatever fine buckets are present.
        int age0_90    = 0;
        int age91_180  = 0;
        int age181_270 = 0;
        int age271_365 = 0;
        int age365plus = 0;
        int daysOfSupply = -1;  // estimated days of supply (-1 = unknown)
        int unitsSold90  = -1;  // units shipped in the last 90 days (-1 = unknown)

        // Total on-hand units across all age buckets (basis for "% aged").
        int totalBucketUnits() const {
            return age0_90 + age91_180 + age181_270 + age271_365 + age365plus;
        }

        // Units that have been stored for at least the given number of days.
        // A bucket is counted only when its lower bound >= days, i.e. every unit
        // in it is at least `days` old. Bucket lower bounds: 0 / 91 / 181 / 271 / 366.
        int unitsStoredAtLeastDays(int days) const {
            int u = 0;
            if (days <= 0)   u += age0_90;
            if (days <= 91)  u += age91_180;
            if (days <= 181) u += age181_270;
            if (days <= 271) u += age271_365;
            if (days <= 366) u += age365plus;
            return u;
        }
    };

    explicit AmazonInventoryApi(const QString &lwaClientId,
                                const QString &lwaClientSecret,
                                const QString &lwaRefreshToken,
                                const QString &sellerId,
                                const QString &marketplaceId,
                                QObject *parent = nullptr);

    // Fetch FBA inventory summaries via the live FBA Inventory API (fresher
    // than the MYI report, which lags during FC transfers). Chunked by 50 SKUs.
    // available = fulfillable + FC-transfer (pendingTransshipment) units.
    // Results written into *out (appended). Output param avoids GCC 13 ICE.
    QCoro::Task<void> fetchFbaInventory(QStringList skus,
                                        QList<InventorySummary> *out,
                                        std::function<void(const QString &)> onProgress = nullptr);

    // Fetch FBA inventory for all active FBA SKUs via the Reports API.
    // Slower but more reliable than the direct inventory endpoint.
    // filterSkus: if non-empty, only these SKUs are included in *out.
    // onProgress: optional callback called with status strings during polling.
    QCoro::Task<void> fetchFbaInventoryReport(
        QStringList filterSkus,
        QList<InventorySummary> *out,
        std::function<void(const QString &)> onProgress = nullptr);

    // Fetch per-SKU inventory age / days-of-supply / 90-day sales via the
    // GET_FBA_INVENTORY_PLANNING_DATA report (FBA Manage Inventory Health).
    // This is the only source of inventory-age data — the live FBA Inventory
    // API does not expose age. filterSkus: if non-empty, only these SKUs are
    // included in *out. Results appended to *out. Output param avoids GCC 13 ICE.
    QCoro::Task<void> fetchInventoryAgeReport(
        QStringList filterSkus,
        QList<InventoryAge> *out,
        std::function<void(const QString &)> onProgress = nullptr);

    // Fetch total units ordered for one SKU over the last `days` calendar days,
    // summed across all provided marketplace IDs (one API call per marketplace).
    // Result written into *out (-1 if every marketplace call failed).
    QCoro::Task<void> fetchSalesUnits(QString sku, int days,
                                      QStringList marketplaceIds, int *out);

    // MCF Outbound fulfillment orders
    QCoro::Task<QJsonArray> fetchFulfillmentOrders(const QDateTime &startDateTime);
    QCoro::Task<QJsonObject> getFulfillmentOrder(const QString &sellerFulfillmentOrderId);
    // Create an MCF outbound order. payload = CreateFulfillmentOrderRequest
    // (sellerFulfillmentOrderId, destinationAddress, items…). True on success.
    QCoro::Task<bool> createFulfillmentOrder(const QJsonObject &payload);

    // ── Amazon FBM (MFN) Orders API v0 + RDT PII + Confirm Shipment ─────
    struct FbmOrderItem {
        QString orderItemId;
        QString sellerSku;
        QString asin;
        QString title;
        int     quantityOrdered = 0;
        int     quantityShipped = 0;
        QString iossNumber;
    };

    struct FbmOrder {
        QString   amazonOrderId;
        QString   marketplaceId;
        QString   orderStatus;
        QDateTime purchaseDateUtc;
        QString   buyerEmail;
        QList<FbmOrderItem> items;
    };

    struct FbmOrderAddress {
        QString name;
        QString addressLine1;
        QString addressLine2;
        QString city;
        QString stateOrRegion;
        QString postalCode;
        QString countryCode;
        QString phone;
    };

    struct ShipmentConfirmItem {
        QString orderItemId;
        int     quantity = 0;
    };

    // Fetch unshipped / partially-shipped FBM (FulfillmentChannels=MFN) orders
    // and their line items for the given marketplaceIds (all must belong to the
    // same SP-API region as m_marketplaceId).
    QCoro::Task<void> fetchUnshippedFbmOrders(
        QStringList marketplaceIds,
        QDateTime createdAfterUtc,
        QList<FbmOrder> *out,
        std::function<void(const QString &)> onProgress = nullptr);

    // POST /tokens/2021-03-01/restrictedDataToken for PII access.
    QCoro::Task<void> fetchRestrictedDataToken(QJsonArray restrictedResources, QString *rdtOut);

    // Fetch PII shipping address (+ optional buyer email) for an FBM order using RDT.
    QCoro::Task<void> fetchFbmOrderAddress(QString amazonOrderId,
                                           FbmOrderAddress *addressOut,
                                           QString *buyerEmailOut = nullptr);

    // POST /orders/v0/orders/{orderId}/shipmentConfirmation
    QCoro::Task<void> confirmFbmShipment(QString amazonOrderId,
                                         QString marketplaceId,
                                         QString packageReferenceId,
                                         QString carrierCode,
                                         QString carrierName,
                                         QString shippingMethod,
                                         QString trackingNumber,
                                         QDateTime shipDateUtc,
                                         QList<ShipmentConfirmItem> items,
                                         bool *okOut);

    // Map a raw carrier / CJ logisticName (e.g. "USPS+", "CJPacket Ordinary")
    // to Amazon's accepted carrierCode + optional carrierName (when "Other").
    static void mapCarrierForAmazon(const QString &rawCarrier,
                                    QString *carrierCodeOut,
                                    QString *carrierNameOut);
    static QJsonObject buildConfirmShipmentPayload(const QString &marketplaceId,
                                                   const QString &packageReferenceId,
                                                   const QString &carrierCode,
                                                   const QString &carrierName,
                                                   const QString &shippingMethod,
                                                   const QString &trackingNumber,
                                                   const QDateTime &shipDateUtc,
                                                   const QList<ShipmentConfirmItem> &items);

    QString lastError() const { return m_lastError; }
    void clearLastError() { m_lastError.clear(); }

    // SP-API regional host for a marketplace ID (EU / NA / FE). Defaults to EU.
    static QString endpointForMarketplace(const QString &marketplaceId);

private:
    AmazonDataCache *m_dataCache = nullptr;
    std::shared_ptr<bool> m_cancelled;
    std::function<void(const QString &)> m_readProgress;
    bool readCancelled() const { return m_cancelled && *m_cancelled; }
    void cacheInventory(const QList<InventorySummary> &rows, bool live = true) const;
    QString m_lwaClientId;
    QString m_lwaClientSecret;
    QString m_lwaRefreshToken;
    QString m_sellerId;
    QString m_marketplaceId;

    QString   m_accessToken;
    QDateTime m_accessTokenExpiry;
    QString   m_lastError;

    QNetworkAccessManager *m_nam = nullptr;
    QNetworkAccessManager *_nam();

    QCoro::Task<void> _getAccessToken(QString *out);
    QCoro::Task<void> _fetchOrderMetrics(QDateTime from, QDateTime to, QString granularity, QByteArray *out);

    // Create a report of the given type, poll to completion, download and
    // decompress the document. Decompressed bytes written to *outContent
    // (left empty on failure, with m_lastError set). Output param avoids GCC 13 ICE.
    QCoro::Task<void> _runReport(QString reportType,
                                 QByteArray *outContent,
                                 std::function<void(const QString &)> onProgress);
};

#endif // AMAZONINVENTORYAPI_H
