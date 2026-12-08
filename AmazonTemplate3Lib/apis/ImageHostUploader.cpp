#pragma GCC optimize("O1")
#include "ImageHostUploader.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFuture>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QProcess>
#include <QPromise>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <QCoro/QCoroFuture>
#include <QCoro/QCoroNetworkReply>
#include <QCoro/QCoroTimer>

#include <memory>

// ---------------------------------------------------------------------------
// ImageHostConfig
// ---------------------------------------------------------------------------

bool ImageHostConfig::isConfigured() const
{
    if (provider == Provider::Ftp) {
        return !ftpHost.trimmed().isEmpty()
            && !ftpUser.trimmed().isEmpty()
            && !ftpPublicBaseUrl.trimmed().isEmpty();
    }
    return !imgbbApiKey.trimmed().isEmpty();
}

QString ImageHostConfig::providerDisplayName() const
{
    return provider == Provider::Ftp
        ? QStringLiteral("FTP / FTPS")
        : QStringLiteral("ImgBB");
}

QString ImageHostConfig::providerToString(Provider p)
{
    return p == Provider::Ftp ? QStringLiteral("ftp") : QStringLiteral("imgbb");
}

ImageHostConfig::Provider ImageHostConfig::providerFromString(const QString &s)
{
    if (s.trimmed().compare(QLatin1String("ftp"), Qt::CaseInsensitive) == 0)
        return Provider::Ftp;
    return Provider::ImgBB;
}

QString ImageHostConfig::tlsModeToString(FtpTlsMode m)
{
    switch (m) {
    case FtpTlsMode::Plain:       return QStringLiteral("plain");
    case FtpTlsMode::ImplicitTls: return QStringLiteral("implicit");
    case FtpTlsMode::ExplicitTls: return QStringLiteral("explicit");
    }
    return QStringLiteral("explicit");
}

ImageHostConfig::FtpTlsMode ImageHostConfig::tlsModeFromString(const QString &s)
{
    const QString v = s.trimmed().toLower();
    if (v == QLatin1String("plain"))    return FtpTlsMode::Plain;
    if (v == QLatin1String("implicit")) return FtpTlsMode::ImplicitTls;
    return FtpTlsMode::ExplicitTls;
}

ImageHostConfig ImageHostConfig::fromImgbbKey(const QString &apiKey)
{
    ImageHostConfig cfg;
    cfg.provider    = Provider::ImgBB;
    cfg.imgbbApiKey = apiKey.trimmed();
    return cfg;
}

// ---------------------------------------------------------------------------
// Pure static helpers
// ---------------------------------------------------------------------------

QString ImageHostUploader::sanitizeFileName(const QString &fileName)
{
    QString base = QFileInfo(fileName.trimmed()).fileName();
    if (base.isEmpty())
        base = QStringLiteral("image.jpg");

    QString out;
    out.reserve(base.size());
    for (const QChar &ch : base) {
        if (ch.isLetterOrNumber() || ch == QLatin1Char('.') || ch == QLatin1Char('-')
            || ch == QLatin1Char('_')) {
            out.append(ch);
        } else {
            out.append(QLatin1Char('_'));
        }
    }
    // Avoid leading dots or empty stem.
    while (out.startsWith(QLatin1Char('.')))
        out.remove(0, 1);
    if (out.isEmpty())
        out = QStringLiteral("image.jpg");
    return out;
}

QString ImageHostUploader::buildUniqueFileName(const QByteArray &data,
                                               const QString &originalName)
{
    const QString safe = sanitizeFileName(originalName);
    const QString hash = QString::fromLatin1(
        QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex().left(12));
    return hash + QLatin1Char('_') + safe;
}

static QString cleanFtpHost(const QString &rawHost)
{
    QString h = rawHost.trimmed();
    if (h.startsWith(QLatin1String("ftps://"), Qt::CaseInsensitive))
        h = h.mid(7);
    else if (h.startsWith(QLatin1String("ftp://"), Qt::CaseInsensitive))
        h = h.mid(6);
    const int slash = h.indexOf(QLatin1Char('/'));
    if (slash >= 0)
        h = h.left(slash);
    return h.trimmed();
}

QString ImageHostUploader::buildFtpUploadUrl(const ImageHostConfig &cfg,
                                             const QString &remoteFileName)
{
    const QString scheme = (cfg.ftpTlsMode == ImageHostConfig::FtpTlsMode::ImplicitTls)
        ? QStringLiteral("ftps")
        : QStringLiteral("ftp");
    const QString host = cleanFtpHost(cfg.ftpHost);
    const int port = (cfg.ftpPort > 0 && cfg.ftpPort <= 65535) ? cfg.ftpPort : 21;

    // Leading "//" explicitly requests an absolute path from filesystem root (%2F);
    // a single leading "/" or no leading "/" is treated as relative to the FTP user's home.
    const QString rawDir = cfg.ftpRemoteDir.trimmed();
    const bool absoluteRoot = rawDir.startsWith(QLatin1String("//"));

    QStringList encodedSegments;
    for (const QString &seg : rawDir.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
        encodedSegments << QString::fromLatin1(QUrl::toPercentEncoding(seg));
    }
    encodedSegments << QString::fromLatin1(QUrl::toPercentEncoding(remoteFileName));

    QString path = QLatin1Char('/') + (absoluteRoot ? QStringLiteral("%2F") : QString())
                 + encodedSegments.join(QLatin1Char('/'));

    return QStringLiteral("%1://%2:%3%4").arg(scheme, host).arg(port).arg(path);
}

QString ImageHostUploader::buildPublicUrl(const ImageHostConfig &cfg,
                                          const QString &remoteFileName)
{
    QString base = cfg.ftpPublicBaseUrl.trimmed();
    while (base.endsWith(QLatin1Char('/')))
        base.chop(1);
    const QString encodedName = QString::fromLatin1(QUrl::toPercentEncoding(remoteFileName));
    return base + QLatin1Char('/') + encodedName;
}

QStringList ImageHostUploader::buildCurlArgs(const ImageHostConfig &cfg,
                                             const QString &localFilePath,
                                             const QString &remoteFileName)
{
    QStringList args;
    args << QStringLiteral("--silent")
         << QStringLiteral("--show-error")
         << QStringLiteral("--fail")
         << QStringLiteral("--ftp-create-dirs")
         << QStringLiteral("--connect-timeout") << QStringLiteral("20")
         << QStringLiteral("--max-time") << QStringLiteral("90");

    if (cfg.ftpTlsMode == ImageHostConfig::FtpTlsMode::ExplicitTls)
        args << QStringLiteral("--ssl-reqd");
    if (cfg.ftpAllowInsecureTls && cfg.ftpTlsMode != ImageHostConfig::FtpTlsMode::Plain)
        args << QStringLiteral("--insecure");

    // Credentials are supplied on stdin via `--config -` so passwords never appear in argv.
    args << QStringLiteral("--config") << QStringLiteral("-")
         << QStringLiteral("-T") << localFilePath
         << buildFtpUploadUrl(cfg, remoteFileName);
    return args;
}

static QString escapeCurlConfigValue(const QString &s)
{
    QString out;
    out.reserve(s.size() + 8);
    for (const QChar &ch : s) {
        if (ch == QLatin1Char('\r') || ch == QLatin1Char('\n'))
            continue;
        if (ch == QLatin1Char('\\') || ch == QLatin1Char('"'))
            out.append(QLatin1Char('\\'));
        out.append(ch);
    }
    return out;
}

QByteArray ImageHostUploader::buildCurlConfigStdin(const QString &user, const QString &password)
{
    const QString cred = user + QLatin1Char(':') + password;
    return QStringLiteral("user = \"%1\"\n").arg(escapeCurlConfigValue(cred)).toUtf8();
}

QString ImageHostUploader::sanitizeErrorForLog(const QString &text)
{
    static const QRegularExpression keyRe(
        QStringLiteral("([?&]key=)[^&\\s\"']+"),
        QRegularExpression::CaseInsensitiveOption);
    QString cleaned = text;
    cleaned.replace(keyRe, QStringLiteral("\\1***"));
    return cleaned;
}

// ---------------------------------------------------------------------------
// ImageHostUploader implementation
// ---------------------------------------------------------------------------

ImageHostUploader::ImageHostUploader(ImageHostConfig config, QObject *parent)
    : QObject(parent)
    , m_config(std::move(config))
{
}

QNetworkAccessManager *ImageHostUploader::_nam()
{
    if (m_nam)
        return m_nam;
    if (!m_ownedNam)
        m_ownedNam = new QNetworkAccessManager(this);
    return m_ownedNam;
}

QCoro::Task<void> ImageHostUploader::uploadFile(QString localPath,
                                                QString *urlOut,
                                                QString *errorOut,
                                                LogFn onLog)
{
    if (urlOut) urlOut->clear();
    if (errorOut) errorOut->clear();

    if (!QFileInfo::exists(localPath)) {
        if (errorOut) *errorOut = tr("file not found: %1").arg(localPath);
        co_return;
    }
    QFile f(localPath);
    if (!f.open(QIODevice::ReadOnly)) {
        if (errorOut) *errorOut = tr("cannot read file: %1").arg(localPath);
        co_return;
    }
    const QByteArray bytes = f.readAll();
    f.close();

    co_await uploadBytes(bytes, QFileInfo(localPath).fileName(), urlOut, errorOut, std::move(onLog));
}

QCoro::Task<void> ImageHostUploader::uploadBytes(QByteArray data,
                                                 QString fileName,
                                                 QString *urlOut,
                                                 QString *errorOut,
                                                 LogFn onLog)
{
    if (urlOut) urlOut->clear();
    if (errorOut) errorOut->clear();

    if (data.isEmpty()) {
        if (errorOut) *errorOut = tr("image data is empty");
        co_return;
    }

    if (m_config.provider == ImageHostConfig::Provider::Ftp) {
        if (!m_config.isConfigured()) {
            if (errorOut) {
                *errorOut = tr("FTP image hosting is not configured (Host, Username, and Public Base URL are required)");
            }
            co_return;
        }
        const QString remoteName = buildUniqueFileName(data, fileName);
        co_await _uploadViaFtp(std::move(data), remoteName, urlOut, errorOut, std::move(onLog));
        co_return;
    }

    if (!m_config.isConfigured()) {
        if (errorOut) *errorOut = tr("no ImgBB API key configured");
        co_return;
    }
    co_await _uploadViaImgbb(std::move(data), urlOut, errorOut, std::move(onLog));
}

QCoro::Task<ImageHostUploader::ProcessResult>
ImageHostUploader::_runProcessAsync(QString program,
                                    QStringList args,
                                    QByteArray stdInData)
{
    if (m_processRunner) {
        co_return co_await m_processRunner(std::move(program), std::move(args), std::move(stdInData));
    }

    // Heap-allocate QProcess + QPromise bridge (avoids GCC 13 coroutine crash with
    // stack-allocated QProcess / QCoroProcess).
    QPromise<ProcessResult> promise;
    promise.start();
    QFuture<ProcessResult> future = promise.future();

    struct Ctx {
        QSharedPointer<QPromise<ProcessResult>> promise;
        bool fired = false;
    };
    auto ctx = std::make_shared<Ctx>();
    ctx->promise = QSharedPointer<QPromise<ProcessResult>>::create(std::move(promise));

    auto *process = new QProcess();
    auto *timeout = new QTimer(process);
    timeout->setSingleShot(true);

    QObject::connect(process, &QProcess::finished,
                     process, [process, timeout, ctx](int exitCode, QProcess::ExitStatus) {
        timeout->stop();
        if (ctx->fired) return;
        ctx->fired = true;
        ProcessResult r;
        r.started  = (process->error() != QProcess::FailedToStart);
        r.exitCode = exitCode;
        r.stdOut   = QString::fromUtf8(process->readAllStandardOutput()).trimmed();
        r.stdErr   = QString::fromUtf8(process->readAllStandardError()).trimmed();
        ctx->promise->addResult(std::move(r));
        ctx->promise->finish();
        process->deleteLater();
    });

    QObject::connect(process, &QProcess::errorOccurred,
                     process, [process, timeout, ctx](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) return;
        timeout->stop();
        if (ctx->fired) return;
        ctx->fired = true;
        ProcessResult r;
        r.started  = false;
        r.exitCode = -1;
        r.stdErr   = QStringLiteral("Failed to start %1: %2")
                         .arg(process->program(), process->errorString());
        ctx->promise->addResult(std::move(r));
        ctx->promise->finish();
        process->deleteLater();
    });

    QObject::connect(timeout, &QTimer::timeout, process, [process, ctx]() {
        if (ctx->fired) return;
        ctx->fired = true;
        process->kill();
        ProcessResult r;
        r.started  = true;
        r.exitCode = -1;
        r.stdErr   = QStringLiteral("FTP upload timed out after 95 seconds");
        ctx->promise->addResult(std::move(r));
        ctx->promise->finish();
        process->deleteLater();
    });

    process->start(program, args);
    if (!stdInData.isEmpty())
        process->write(stdInData);
    process->closeWriteChannel();
    timeout->start(95 * 1000);

    co_return co_await qCoro(future).result();
}

QCoro::Task<void> ImageHostUploader::_uploadViaFtp(QByteArray data,
                                                   QString remoteFileName,
                                                   QString *urlOut,
                                                   QString *errorOut,
                                                   LogFn onLog)
{
    // Resolve curl binary (unless a fake process runner is installed for tests).
    QString curlExe = QStringLiteral("curl");
    if (!m_processRunner) {
        const QString found = QStandardPaths::findExecutable(QStringLiteral("curl"));
        if (found.isEmpty()) {
            if (errorOut) *errorOut = tr("curl executable not found in PATH");
            co_return;
        }
        curlExe = found;
    }

    // Write image bytes to a temporary file so curl can upload it via -T.
    QString ext = QFileInfo(remoteFileName).suffix();
    if (ext.isEmpty())
        ext = QStringLiteral("jpg");
    QTemporaryFile tmpFile(QDir::tempPath() + QStringLiteral("/amz_img_XXXXXX.") + ext);
    if (!tmpFile.open()) {
        if (errorOut) *errorOut = tr("failed to create temporary file for FTP upload");
        co_return;
    }
    if (tmpFile.write(data) != data.size() || !tmpFile.flush()) {
        if (errorOut) *errorOut = tr("failed to write temporary image file");
        co_return;
    }
    const QString tmpPath = tmpFile.fileName();

    const QStringList args    = buildCurlArgs(m_config, tmpPath, remoteFileName);
    const QByteArray  stdIn   = buildCurlConfigStdin(m_config.ftpUser, m_config.ftpPassword);
    const QString     pubUrl  = buildPublicUrl(m_config, remoteFileName);

    QString lastError;
    for (int attempt = 1; attempt <= 3; ++attempt) {
        const ProcessResult res = co_await _runProcessAsync(curlExe, args, stdIn);
        if (res.started && res.exitCode == 0) {
            if (urlOut) *urlOut = pubUrl;
            co_return;
        }

        const QString detail = !res.stdErr.isEmpty()
            ? res.stdErr
            : (!res.stdOut.isEmpty() ? res.stdOut
                                     : tr("curl exited with code %1").arg(res.exitCode));
        lastError = sanitizeErrorForLog(detail);
        if (res.exitCode == 60 && !m_config.ftpAllowInsecureTls) {
            lastError += QStringLiteral(
                "\nHint: enable 'Allow shared-host TLS cert' in Settings -> General -> Image Hosting.");
        }

        // Auth errors (67 = CURLE_LOGIN_DENIED) and TLS cert errors (60 = peer verification)
        // won't heal on retry.
        const bool nonRetryable = (res.exitCode == 67 || res.exitCode == 60)
            || detail.contains(QLatin1String("Login denied"), Qt::CaseInsensitive)
            || detail.contains(QLatin1String("530 "), Qt::CaseInsensitive);
        if (!res.started || nonRetryable || attempt == 3)
            break;

        if (onLog) {
            onLog(tr("    FTP upload failed (%1) — retrying (%2/3)…")
                      .arg(lastError).arg(attempt + 1));
        }
        if (m_normalRetryDelayMs > 0) {
            QTimer wait;
            wait.setSingleShot(true);
            wait.start(m_normalRetryDelayMs);
            co_await qCoro(&wait).waitForTimeout();
        }
    }

    if (errorOut) *errorOut = lastError;
}

QCoro::Task<void> ImageHostUploader::_uploadViaImgbb(QByteArray data,
                                                     QString *urlOut,
                                                     QString *errorOut,
                                                     LogFn onLog)
{
    const QByteArray b64 = data.toBase64();

    QUrl url(QStringLiteral("https://api.imgbb.com/1/upload"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("key"), m_config.imgbbApiKey.trimmed());
    url.setQuery(q);

    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader,
                  QStringLiteral("application/x-www-form-urlencoded"));
    req.setRawHeader("accept", "application/json");
    req.setTransferTimeout(90 * 1000);
    const QByteArray body = "image=" + QUrl::toPercentEncoding(QString::fromLatin1(b64));

    QString lastError;
    for (int attempt = 1; attempt <= 3; ++attempt) {
        QNetworkReply *reply = _nam()->post(req, body);
        co_await qCoro(reply).waitForFinished();
        const QByteArray respData = reply->readAll();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QString netErr = reply->error() != QNetworkReply::NoError
            ? sanitizeErrorForLog(reply->errorString()) : QString{};
        reply->deleteLater();

        const QJsonObject root = QJsonDocument::fromJson(respData).object();
        const QString hosted = root.value(QStringLiteral("data")).toObject()
                                   .value(QStringLiteral("url")).toString();
        if (!hosted.isEmpty()) {
            if (urlOut) *urlOut = hosted;
            co_return;
        }

        const QJsonObject errObj = root.value(QStringLiteral("error")).toObject();
        QString apiMsg = errObj.value(QStringLiteral("message")).toString();
        const int apiCode = errObj.value(QStringLiteral("code")).toInt(0);
        if (apiMsg.isEmpty())
            apiMsg = root.value(QStringLiteral("status_txt")).toString();
        if (apiCode != 0 && !apiMsg.isEmpty())
            apiMsg = QStringLiteral("[%1] %2").arg(apiCode).arg(apiMsg);

        QStringList parts;
        if (!netErr.isEmpty()) parts << netErr;
        if (httpStatus != 0)   parts << tr("HTTP %1").arg(httpStatus);
        if (!apiMsg.isEmpty()) parts << apiMsg;
        if (parts.isEmpty()) {
            parts << tr("unparseable response: %1")
                         .arg(QString::fromUtf8(respData.left(200)));
        }
        lastError = sanitizeErrorForLog(parts.join(QStringLiteral(" — ")));

        const bool forbidden = (apiCode == 100 || apiCode == 103)
            || apiMsg.contains(QLatin1String("forbidden"), Qt::CaseInsensitive)
            || apiMsg.contains(QLatin1String("Invalid API"), Qt::CaseInsensitive);
        const bool rateLimited = httpStatus == 429
            || apiMsg.contains(QLatin1String("rate"),  Qt::CaseInsensitive)
            || apiMsg.contains(QLatin1String("limit"), Qt::CaseInsensitive)
            || apiMsg.contains(QLatin1String("quota"), Qt::CaseInsensitive);
        if (forbidden || attempt == 3)
            break;

        if (onLog) {
            onLog(rateLimited
                ? tr("    imgbb limit hit (%1) — waiting 35 s then retrying (%2/3)…")
                      .arg(lastError).arg(attempt + 1)
                : tr("    imgbb upload failed (%1) — retrying (%2/3)…")
                      .arg(lastError).arg(attempt + 1));
        }
        const int delayMs = rateLimited ? m_rateLimitRetryDelayMs : m_normalRetryDelayMs;
        if (delayMs > 0) {
            QTimer wait;
            wait.setSingleShot(true);
            wait.start(delayMs);
            co_await qCoro(&wait).waitForTimeout();
        }
    }

    if (errorOut) *errorOut = lastError;
}

QCoro::Task<void> ImageHostUploader::verifyPublicUrl(QString publicUrl,
                                                     QByteArray expectedBytes,
                                                     bool *okOut,
                                                     QString *detailsOut)
{
    if (okOut) *okOut = false;
    if (detailsOut) detailsOut->clear();

    QNetworkRequest req{QUrl(publicUrl)};
    req.setTransferTimeout(20 * 1000);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);

    QNetworkReply *reply = _nam()->get(req);
    co_await qCoro(reply).waitForFinished();
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QByteArray body = reply->readAll();
    const QNetworkReply::NetworkError netErr = reply->error();
    const QString errStr = sanitizeErrorForLog(reply->errorString());
    reply->deleteLater();

    if (netErr != QNetworkReply::NoError || status < 200 || status >= 300) {
        if (detailsOut) {
            *detailsOut = tr("Uploaded to %1, but public HTTP check failed (HTTP %2: %3). "
                             "Check that Remote Directory maps to Public Base URL.")
                              .arg(publicUrl).arg(status).arg(errStr);
        }
        co_return;
    }

    if (!expectedBytes.isEmpty() && body != expectedBytes) {
        if (detailsOut) {
            *detailsOut = tr("HTTP %1 at %2, but downloaded content (%3 bytes) did not match "
                             "uploaded image (%4 bytes).")
                              .arg(status).arg(publicUrl).arg(body.size()).arg(expectedBytes.size());
        }
        co_return;
    }

    if (okOut) *okOut = true;
    if (detailsOut) {
        *detailsOut = tr("Success! Uploaded and verified HTTP %1 at:\n%2").arg(status).arg(publicUrl);
    }
}
