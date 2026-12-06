#pragma once

#include "apis/AmazonAplusApi.h"
#include "aplus/APlusContent.h"

#include <QDateTime>
#include <QDir>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QCoro/QCoroTask>

#include <atomic>
#include <functional>
#include <memory>

class AmazonCatalogApi;

struct APlusCatalogProductInfo {
    bool                       ok = false;
    QString                    error;
    QString                    parentAsin;
    QString                    title;
    QStringList                shoeWidths;
    QStringList                activeMarketplaceIds;
    QStringList                colorNames;
    QMap<QString, QStringList> colorToAsins;   // colorName.toLower() -> child ASINs
    QMap<QString, QString>     asinToSize;     // childAsin -> size string
};

class IAPlusCatalogGateway {
public:
    virtual ~IAPlusCatalogGateway() = default;
    virtual QCoro::Task<void> fetchProduct(QString parentAsin,
                                           APlusCatalogProductInfo *out) = 0;
};

class IAPlusUploadGateway {
public:
    virtual ~IAPlusUploadGateway() = default;

    virtual QString lastError() const = 0;
    virtual int lastHttpStatus() const = 0;
    virtual QString lastErrorCode() const = 0;
    virtual int lastRetryAfterSecs() const = 0;
    virtual QString lastRateLimit() const = 0;
    virtual QString lastRequestId() const = 0;
    virtual AmazonAplusApi::ErrorKind lastErrorKind() const = 0;

    virtual QCoro::Task<void> probeContentDocumentAccess(QString marketplaceId,
                                                         int *httpStatus) = 0;
    virtual QCoro::Task<void> uploadImage(QString marketplaceId,
                                          QByteArray imageBytes,
                                          QString contentType,
                                          QString *out) = 0;
    virtual QCoro::Task<void> createContentDocument(QString marketplaceId,
                                                    QJsonObject contentDocument,
                                                    QString *out) = 0;
    virtual QCoro::Task<void> postAsinRelations(QString contentReferenceKey,
                                                QString marketplaceId,
                                                QStringList asins,
                                                bool *success) = 0;
    virtual QCoro::Task<void> validateContentDocumentAsinRelations(
        QString contentReferenceKey,
        QString marketplaceId,
        QJsonObject contentDocument,
        QStringList asins,
        QStringList *errors,
        QStringList *warnings) = 0;
    virtual QCoro::Task<void> submitForApproval(QString contentReferenceKey,
                                                QString marketplaceId,
                                                bool *success,
                                                QStringList *blockedKeywords) = 0;
};

// Production gateways wrapping TreeSizingAsins / AmazonAplusApi.
std::unique_ptr<IAPlusCatalogGateway> makeTreeSizingCatalogGateway(AmazonCatalogApi *catalogApi);
std::unique_ptr<IAPlusUploadGateway>  makeAmazonAplusUploadGateway(AmazonAplusApi *aplusApi);

struct APlusFolderCandidate {
    QString     folderName;
    QString     productDirPath;
    QString     parentAsin;
    QString     sizeType;
    QString     sizeMode;
    QString     sizeFrom;
    QString     sizeTo;
    QDateTime   aplusUploadedAt;
    QStringList excludedColors;
    QStringList savedSkuAsins; // ASINs recorded under sizing/skus/* for ownership cross-check
};

struct APlusScanSummary {
    QList<APlusFolderCandidate> eligible;
    QStringList                 skippedMenShoes;
    QStringList                 skippedOtherCategories;
    QStringList                 skippedAfterCutoff;
    QStringList                 skippedNeverUploaded;
};

struct APlusUnitImageRef {
    QString id;
    QString displayName;
    QString path;
};

struct APlusBatchUnit {
    QString                  unitId;
    QString                  folderName;
    QString                  productDirPath;
    QString                  parentAsin;
    QString                  title;
    QString                  marketplaceId;
    QString                  locale;
    QString                  colorName;
    QString                  colorKey;
    QStringList              childAsins;
    QString                  docName;
    bool                     isNarrow = false;
    double                   deltaCm  = -1.0;
    QDateTime                regenTimestamp;
    QString                  sizeChartElementId;
    QString                  sizeChartDisplayName;
    QString                  sizeChartPath;
    QList<APlusUnitImageRef> imageElements;
    QString                  faqPath;

    // Mutable execution state persisted in journal
    QString                  status = QStringLiteral("pending"); // pending | in_progress | submitted | failed_content | skipped
    QString                  contentReferenceKey;
    QString                  lastError;
    int                      lastHttpStatus = 0;
    QStringList              blockedKeywords;
    int                      attempts = 0;
    QDateTime                updatedAt;

    QJsonObject toJson() const;
    static APlusBatchUnit fromJson(const QJsonObject &obj);
};

struct APlusPlannedFolderRecord {
    QString     folderName;
    QString     parentAsin;
    QString     status; // planned | failed_plan | skipped_no_units
    QString     note;
    bool        isNarrow = false;
    double      deltaCm  = -1.0;
    QStringList shoeWidths;
    QStringList marketplaces;
    QStringList colors;
    int         unitCount = 0;

    QJsonObject toJson() const;
    static APlusPlannedFolderRecord fromJson(const QJsonObject &obj);
};

struct APlusBatchJournal {
    QDateTime                       cutoff;
    QDateTime                       plannedAt;
    QDateTime                       lastPausedAt;
    QString                         lastPauseReason;
    int                             lastRetryAfterSecs = 0;
    QString                         lastRequestId;
    QStringList                     skippedMenShoes;
    QStringList                     skippedAfterCutoff;
    QStringList                     skippedNeverUploaded;
    QList<APlusPlannedFolderRecord> folders;
    QList<APlusBatchUnit>           units;

    bool saveAtomically(const QString &filePath, QString *errorOut = nullptr) const;
    static bool load(const QString &filePath, APlusBatchJournal *out, QString *errorOut = nullptr);
};

struct APlusPlanOptions {
    QDateTime   cutoff;              // defaults to 2026-11-08T10:46:09 (commit 9cb0ae1)
    QString     onlyFolder;          // optional: plan only one specific folder name
    int         limitFolders = 0;    // 0 = all eligible folders
    int         catalogDelayMs = 1000;
    QStringList excludeMarketplaces; // optional marketplace IDs to exclude
    bool        forceReplanSubmitted = false;
};

struct APlusUploadOptions {
    QString     onlyFolder;              // optional: upload only units of one folder
    int         limitProducts = 0;       // 0 = all pending products; 1 = canary one full product
    int         limitUnits = 0;          // 0 = unlimited units
    int         callDelayMs = 2000;
    int         callJitterMs = 500;
    int         docCooldownMs = 8000;
    int         productCooldownMs = 20000;
    int         maxConsecutiveNetworkErrors = 3;
    bool        submitForApproval = true;
    bool        skipProbe = false;
};

struct APlusUploadRunResult {
    enum class Outcome {
        Completed,
        PausedManual,
        PausedThrottle,
        PausedAuth,
        PausedNetwork,
        FailedSetup
    };

    Outcome     outcome = Outcome::Completed;
    QString     message;
    int         retryAfterSecs = 0;
    QString     requestId;
    int         unitsSubmitted = 0;
    int         unitsFailedContent = 0;
    int         unitsRemaining = 0;
    QStringList completedFolders;
};

class APlusBatchRefresher {
public:
    using LogCallback = std::function<void(const QString &)>;

    explicit APlusBatchRefresher(const QDir &workingDir,
                                 std::atomic<bool> *stopFlag = nullptr,
                                 LogCallback logCb = {});

    static QDateTime defaultCutoff();
    static bool isNarrowOnlyShoe(const QStringList &shoeWidths);
    static bool isPathStrictlyInsideDir(const QString &filePath, const QDir &dir);
    static QString colorSafeId(const QString &color);
    static QList<APlusUnitImageRef> selectImagesForColor(
        const QList<APlusUnitImageRef> &allImages,
        const QStringList &allColorKeys,
        int targetColorIdx,
        bool hasSizeChart,
        bool hasFaq);
    static QString smallestSizeAsin(const QStringList &asinList,
                                    const QMap<QString, QString> &asinToSize);
    static QJsonObject buildImageModule(const QString &uploadId,
                                        const QString &caption,
                                        int imgWidth, int imgHeight,
                                        const QString &headline = {});
    static QJsonObject buildFaqModule(const QString &text, const QString &locale = QString{});
    static QString sizeChartTitle(const QString &locale);
    static QString apparelSlogan(const QString &locale);

    QString journalPath() const;
    QString planSummaryPath() const;
    QString pauseSentinelPath() const;

    APlusScanSummary scanEligibleFolders(const QDateTime &cutoff = defaultCutoff(),
                                         const QString &onlyFolder = {}) const;

    QCoro::Task<void> runPlan(IAPlusCatalogGateway *catalog,
                              APlusPlanOptions options,
                              APlusBatchJournal *outJournal);

    QCoro::Task<void> runUpload(IAPlusUploadGateway *uploader,
                                APlusUploadOptions options,
                                APlusUploadRunResult *outResult);

    QString formatStatusReport(const APlusBatchJournal &journal) const;

private:
    bool _isPauseRequested() const;
    QCoro::Task<void> _cancellableDelay(int ms) const;
    void _log(const QString &msg) const;

    bool _regenerateWomenShoeCharts(const QDir &productDir,
                                    const QString &sizeFrom,
                                    const QString &sizeTo,
                                    double deltaCm,
                                    bool isNarrow,
                                    QDateTime *outRegenTs,
                                    QString *outError) const;

    QDir               m_workingDir;
    std::atomic<bool> *m_stopFlag = nullptr;
    LogCallback        m_logCb;
};
