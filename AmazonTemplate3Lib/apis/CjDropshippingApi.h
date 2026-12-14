#ifndef CJDROPSHIPPINGAPI_H
#define CJDROPSHIPPINGAPI_H

#pragma GCC optimize("O1")

#include <QDateTime>
#include <QDir>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>
#include <QCoro/QCoroTask>

class QNetworkAccessManager;

// CJ Dropshipping API v2.0 client (https://developers.cjdropshipping.com/api2.0/v1/).
// Handles token caching, warehouse discovery, product variant queries, private
// warehouse inventory lookup, and unpaid private-inventory stocking orders.
class CjDropshippingApi : public QObject
{
    Q_OBJECT
public:
    struct Warehouse {
        QString storageId;
        QString name;
        QString countryCode;
    };

    struct Variant {
        QString vid;
        QString pid;
        QString variantSku;
        QString variantName;
        QString variantKey; // e.g. "Black-44"
        QString imageUrl;
        double  sellPrice = 0.0;
    };

    struct PrivateStock {
        QString uid;            // CJ unique row key (typically privateOrderId + stanProductId)
        QString privateOrderId; // Originating SY... order code (when present)
        QString vid;
        QString pid;
        QString sku;            // CJ variant SKU
        QString storageId;
        int     available = 0;
        int     lockQuantity = 0;
        QString productName;
        QString variantKey;     // Joined value1/value2/value3 or variantKey
        QString imageUrl;
    };

    struct PreOrderItem {
        QString amazonSku;
        QString pid;
        QString vid;
        QString variantSku;
        int     quantity = 0;
    };

    struct PreOrderResult {
        bool        success = false;
        QString     orderId; // e.g. SY...
        QString     payUrl;  // CJ payment page URL (payType=1, unpaid)
        QString     logisticName;
        double      priceUsd = 0.0;
        QString     message;
        QJsonObject rawResponse;
    };

    struct PrivateOrderItem {
        QString vid;            // stanProductId
        QString pid;            // cjProductId / productId
        QString cjSku;          // CJ variant SKU
        QString productName;    // cjProductName
        QString variantKey;     // e.g. "Black-44"
        int     quantity = 0;
        int     allocateNum = 0;
        double  unitWeightG = 0.0;
        double  unitPriceUsd = 0.0;
        QString refundStatus;
        bool    stockout = false;
    };

    struct PrivateOrder {
        QString orderCode;      // e.g. SY...
        QString createDate;     // e.g. "2026-12-08 14:22"
        QString paymentDate;
        QString status;
        QString statusDesc;
        QString storageId;
        QString warehouseName;
        QString logisticName;
        int     orderQuantity = 0;
        double  orderAmountUsd = 0.0;
        double  postageUsd = 0.0;
        double  serviceFeeUsd = 0.0;
        double  totalAmountUsd = 0.0;
        QList<PrivateOrderItem> items;
    };

    struct AccountingInventoryRow {
        QString batchId;        // CJ orderCode (e.g. SY...)
        QString title;          // Amazon product title
        QString amazonSku;      // Amazon seller SKU (never CJ SKU unless identical)
        int     quantity = 0;
        double  unitWeightG = 0.0;
        double  unitPrice = 0.0;
        QString currency = QStringLiteral("USD");
    };

    explicit CjDropshippingApi(QString apiKey, QObject *parent = nullptr);

    void setCacheDir(const QDir &cacheDir) { m_cacheDir = cacheDir; }
    void setNetworkAccessManager(QNetworkAccessManager *nam) { m_nam = nam; }

    QString lastError() const { return m_lastError; }
    void    clearLastError()  { m_lastError.clear(); }

    // Obtain a valid CJ-Access-Token (reusing cached token, refreshing if needed,
    // or calling getAccessToken). GCC 13 ICE-safe signature.
    QCoro::Task<void> ensureAccessToken(QString *tokenOut);

    // GET /api2.0/v1/warehouse/list
    QCoro::Task<void> fetchWarehouses(QList<Warehouse> *out);

    // Query variants for a CJ SPU (e.g. "CJNS2564799") or PID.
    QCoro::Task<void> fetchVariantsBySpu(QString spuOrPid, QList<Variant> *out);

    // Resolve a single CJ variant (including its vid) from a CJ Variant SKU (e.g. "CJNS273415116PK").
    QCoro::Task<void> fetchVariantBySku(QString variantSku, Variant *out);

    // POST /api2.0/v1/shopping/privateInventory/outbound/product/query
    // Queries merchant-owned private inventory stored in `storageId`.
    QCoro::Task<void> fetchPrivateInventory(QString storageId,
                                            QString skuOrSpuFilter,
                                            QList<PrivateStock> *out);

    // GET /api2.0/v1/product/stock/queryByVid?vid=...
    QCoro::Task<void> fetchStockByVid(QString vid, QList<PrivateStock> *out);

    // Creates an UNPAID CJ Private Inventory stocking order (SY...) via
    // privateInventory/addToCart + privateInventory/createOrder.
    // Intentionally never triggers balance payment.
    QCoro::Task<void> createUnpaidPrivateInventoryOrder(QString storageId,
                                                        QList<PreOrderItem> items,
                                                        PreOrderResult *out);

    // POST /api2.0/v1/shopping/privateInventory/order/list (orderType=2)
    // Queries CJ private-inventory stocking orders (note: CJ truncates each order's
    // inline items preview to at most 5 variants; call fetchPrivateInventoryOrderDetail
    // to retrieve the complete list of line items for an order).
    QCoro::Task<void> fetchPrivateInventoryOrders(QString orderContentFilter,
                                                  int pageNum,
                                                  int pageSize,
                                                  QList<PrivateOrder> *out);

    // POST /api2.0/v1/shopping/order/queryOrderInfo
    // Retrieves the complete detail and ALL line items for a single CJ order (e.g. SY...).
    QCoro::Task<void> fetchPrivateInventoryOrderDetail(QString orderCode,
                                                       PrivateOrder *out);

    // Pure CSV export of planned CJ pre-inventory order items.
    static QString exportOrderCsv(const QList<PreOrderItem> &items);

    // Tab-separated accounting inventory export:
    // Batch ID\tTitle\tSKU\tQuantity\tUnit Weight\tUnit Price\tCurrency
    static QString exportAccountingInventoryTsv(const QList<AccountingInventoryRow> &rows);

private:
    QNetworkAccessManager *_nam();
    QString _tokenCachePath() const;
    void _loadTokenCache();
    void _saveTokenCache() const;

    QCoro::Task<void> _sendJson(QString method,
                                QString path,
                                QJsonObject body,
                                bool requireAuth,
                                QJsonObject *respOut);

    QString                m_apiKey;
    QDir                   m_cacheDir;
    QString                m_accessToken;
    QDateTime              m_accessTokenExpiryUtc;
    QString                m_refreshToken;
    QDateTime              m_refreshTokenExpiryUtc;
    QString                m_lastError;
    QNetworkAccessManager *m_nam      = nullptr; // borrowed (optional)
    QNetworkAccessManager *m_ownedNam = nullptr;
};

#endif // CJDROPSHIPPINGAPI_H
