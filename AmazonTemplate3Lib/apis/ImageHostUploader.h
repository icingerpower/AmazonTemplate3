#ifndef IMAGEHOSTUPLOADER_H
#define IMAGEHOSTUPLOADER_H

#pragma GCC optimize("O1")

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QCoro/QCoroTask>

#include <functional>

class QNetworkAccessManager;

// Configuration for hosting local/generated product images at a public HTTPS URL
// (required by Temu publishing and Amazon Listings Items image locator PATCHes).
// Supports either a custom FTP/FTPS web server (e.g. icinger.fr) or ImgBB.
struct ImageHostConfig {
    enum class Provider {
        ImgBB,
        Ftp,
    };

    enum class FtpTlsMode {
        ExplicitTls, // ftp:// with curl --ssl-reqd (port 21)
        Plain,       // ftp:// without mandatory TLS (port 21)
        ImplicitTls, // ftps:// (typically port 990)
    };

    Provider   provider = Provider::ImgBB;

    // ImgBB settings
    QString    imgbbApiKey;

    // Custom FTP / FTPS settings (e.g. icinger.fr)
    QString    ftpHost;
    int        ftpPort = 21;
    FtpTlsMode ftpTlsMode = FtpTlsMode::ExplicitTls;
    bool       ftpAllowInsecureTls = true;  // curl --insecure (default ON for shared hosting certs)
    QString    ftpUser;
    QString    ftpPassword;
    QString    ftpRemoteDir;     // e.g. "cedricteam/images/tmp"
    QString    ftpPublicBaseUrl; // e.g. "https://icinger.fr/cedricteam/images/tmp/"

    bool isConfigured() const;
    QString providerDisplayName() const;

    static QString providerToString(Provider p);
    static Provider providerFromString(const QString &s);

    static QString tlsModeToString(FtpTlsMode m);
    static FtpTlsMode tlsModeFromString(const QString &s);

    // Convenience helper for legacy callers that only have an ImgBB key.
    static ImageHostConfig fromImgbbKey(const QString &apiKey);
};

// Uploads images to the configured host (FTP/FTPS via curl or ImgBB via HTTP)
// and returns the resulting public URL.
class ImageHostUploader : public QObject
{
    Q_OBJECT
public:
    using LogFn = std::function<void(const QString &)>;

    struct ProcessResult {
        bool    started  = false;
        int     exitCode = -1;
        QString stdOut;
        QString stdErr;
    };

    // Test seam for offline FTP tests: intercepts curl process execution.
    using ProcessRunnerFn = std::function<QCoro::Task<ProcessResult>(
        QString program, QStringList args, QByteArray stdInData)>;

    explicit ImageHostUploader(ImageHostConfig config, QObject *parent = nullptr);

    const ImageHostConfig &config() const { return m_config; }
    void setConfig(ImageHostConfig config) { m_config = std::move(config); }

    // Borrowed QNetworkAccessManager (used for ImgBB uploads and URL verification).
    void setNetworkAccessManager(QNetworkAccessManager *nam) { m_nam = nam; }

    // Overrides curl process execution and retry delay for offline unit tests.
    void setProcessRunnerForTests(ProcessRunnerFn runner) { m_processRunner = std::move(runner); }
    void setRetryDelayMsForTests(int normalMs, int rateLimitMs)
    {
        m_normalRetryDelayMs    = normalMs;
        m_rateLimitRetryDelayMs = rateLimitMs;
    }

    // Upload raw image bytes under a collision-free remote filename derived from
    // `fileName` + content hash. Writes the public URL into *urlOut (empty on failure).
    // GCC 13 ICE workaround: non-trivially-destructible params by value, void return.
    QCoro::Task<void> uploadBytes(QByteArray data,
                                  QString fileName,
                                  QString *urlOut,
                                  QString *errorOut = nullptr,
                                  LogFn onLog = {});

    // Read a local file from disk and upload it via uploadBytes().
    QCoro::Task<void> uploadFile(QString localPath,
                                 QString *urlOut,
                                 QString *errorOut = nullptr,
                                 LogFn onLog = {});

    // Verify that `publicUrl` is publicly reachable over HTTP(S) (HTTP 200) and
    // optionally matches `expectedBytes`. Used by Settings "Test Upload".
    QCoro::Task<void> verifyPublicUrl(QString publicUrl,
                                      QByteArray expectedBytes,
                                      bool *okOut,
                                      QString *detailsOut = nullptr);

    // ── Pure helpers (unit-tested directly) ────────────────────────────────
    static QString sanitizeFileName(const QString &fileName);
    static QString buildUniqueFileName(const QByteArray &data, const QString &originalName);
    static QString buildFtpUploadUrl(const ImageHostConfig &cfg, const QString &remoteFileName);
    static QString buildPublicUrl(const ImageHostConfig &cfg, const QString &remoteFileName);
    static QStringList buildCurlArgs(const ImageHostConfig &cfg,
                                     const QString &localFilePath,
                                     const QString &remoteFileName);
    static QByteArray buildCurlConfigStdin(const QString &user, const QString &password);
    static QString sanitizeErrorForLog(const QString &text);

private:
    QCoro::Task<void> _uploadViaFtp(QByteArray data,
                                    QString remoteFileName,
                                    QString *urlOut,
                                    QString *errorOut,
                                    LogFn onLog);

    QCoro::Task<void> _uploadViaImgbb(QByteArray data,
                                      QString *urlOut,
                                      QString *errorOut,
                                      LogFn onLog);

    QCoro::Task<ProcessResult> _runProcessAsync(QString program,
                                                QStringList args,
                                                QByteArray stdInData);

    QNetworkAccessManager *_nam();

    ImageHostConfig        m_config;
    QNetworkAccessManager *m_nam       = nullptr; // borrowed (optional)
    QNetworkAccessManager *m_ownedNam  = nullptr; // lazily created if m_nam is null
    ProcessRunnerFn        m_processRunner;
    int                    m_normalRetryDelayMs    = 3000;
    int                    m_rateLimitRetryDelayMs = 35000;
};

#endif // IMAGEHOSTUPLOADER_H
