#pragma once

#include <QObject>
#include <QString>
#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
#include <QStringList>
#include <QCoro/QCoroTask>

class QNetworkAccessManager;

class AmazonAplusApi : public QObject
{
    Q_OBJECT
public:
    explicit AmazonAplusApi(
        const QString &clientId,
        const QString &clientSecret,
        const QString &euRefreshToken,
        const QString &naRefreshToken,
        const QString &jpRefreshToken,
        QObject *parent = nullptr);
    ~AmazonAplusApi() override;

    void setMiddleEastCredentials(const QString &aeRefreshToken,
                                  const QString &saRefreshToken);

    enum class ErrorKind {
        None,
        ThrottledOrBlocked, // HTTP 429/503/502/504, QuotaExceeded, unexpected 403
        ContentRejected,    // HTTP 400 validation or 403 community-guidelines keywords
        AuthFailed,         // HTTP 401 or LWA token failure
        NetworkError,       // Transport error / timeout (HTTP 0)
        Other
    };

    QString   lastError() const { return m_lastError; }
    int       lastHttpStatus() const { return m_lastHttpStatus; }
    QString   lastErrorCode() const { return m_lastErrorCode; }
    int       lastRetryAfterSecs() const { return m_lastRetryAfterSecs; }
    QString   lastRateLimit() const { return m_lastRateLimit; }
    QString   lastRequestId() const { return m_lastRequestId; }
    ErrorKind lastErrorKind() const { return m_lastErrorKind; }
    void      clearLastError();

    static ErrorKind classifyResponse(int httpStatus,
                                      const QString &errorCode,
                                      const QByteArray &responseBody,
                                      bool isValidateEndpoint = false,
                                      bool hasBlockedKeywords = false);
    static int parseRetryAfterSeconds(const QString &headerValue);
    static QString extractFirstErrorCode(const QByteArray &responseBody);

    // Step 1: Upload one image to the SP-API Uploads endpoint for A+ content.
    // Writes uploadDestinationId into *out on success, empty string on failure.
    // contentType: "image/png" or "image/jpeg"
    // GCC 13 ICE workaround: non-trivially-destructible params passed by value.
    QCoro::Task<void> uploadImage(QString marketplaceId,
                                   QByteArray imageBytes,
                                   QString contentType,
                                   QString *out);

    // Diagnostic: GET /aplus/2020-11-01/contentDocuments — tests A+ API access.
    // Logs HTTP status to qDebug; *httpStatus receives the status code.
    QCoro::Task<void> probeContentDocumentAccess(QString marketplaceId, int *httpStatus);

    // Step 2: Create A+ content document. contentDocument is the inner object
    // {name, contentType:"EMC", locale, contentModuleList:[...]}.
    // Writes contentReferenceKey into *out on success.
    QCoro::Task<void> createContentDocument(QString marketplaceId,
                                             QJsonObject contentDocument,
                                             QString *out);

    // Step 3: Associate content with ASINs.
    QCoro::Task<void> postAsinRelations(QString contentReferenceKey,
                                         QString marketplaceId,
                                         QStringList asins,
                                         bool *success);

    // Step 3b: Validate content document against ASINs (run after postAsinRelations).
    // HTTP 200 does NOT mean validation passed — always check *errors on return.
    QCoro::Task<void> validateContentDocumentAsinRelations(
                          QString contentReferenceKey,
                          QString marketplaceId,
                          QJsonObject contentDocument,
                          QStringList asins,
                          QStringList *errors,
                          QStringList *warnings);

    // Step 4: Submit for Amazon approval/publication.
    // On 403, blockedKeywords (if non-null) is populated with phrases extracted from
    // "These keywords violate our community guidelines: X" error messages.
    QCoro::Task<void> submitForApproval(QString contentReferenceKey,
                                         QString marketplaceId,
                                         bool *success,
                                         QStringList *blockedKeywords = nullptr);

    // Returns the SP-API regional endpoint host for a marketplace ID.
    static QString endpointForMarketplace(const QString &marketplaceId);

    // Returns the default A+ content locale string for a marketplace ID.
    // E.g. "A1F83G8C2ARO7P" → "en_GB", "A1PA6795UKMFR9" → "de_DE".
    static QString localeForMarketplace(const QString &marketplaceId);

private:
    // LWA token refresh (output param — GCC 13 ICE workaround).
    QCoro::Task<void> _getAccessToken(QString lwaRegion, QString *out);
    static QString    lwaRegionForMarketplace(const QString &marketplaceId);
    QNetworkAccessManager *_nam();

    QString m_clientId, m_clientSecret;
    QString m_euRefresh, m_naRefresh, m_jpRefresh, m_aeRefresh, m_saRefresh;

    QString   m_tokenEu; QDateTime m_expiryEu;
    QString   m_tokenNa; QDateTime m_expiryNa;
    QString   m_tokenJp; QDateTime m_expiryJp;
    QString   m_tokenAe; QDateTime m_expiryAe;
    QString   m_tokenSa; QDateTime m_expirySa;

    QNetworkAccessManager *m_nam = nullptr;
    QString   m_lastError;
    int       m_lastHttpStatus     = 0;
    QString   m_lastErrorCode;
    int       m_lastRetryAfterSecs = 0;
    QString   m_lastRateLimit;
    QString   m_lastRequestId;
    ErrorKind m_lastErrorKind      = ErrorKind::None;
};
