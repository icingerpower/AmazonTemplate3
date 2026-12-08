#pragma GCC optimize("O1")

#include <QtTest>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTemporaryDir>
#include <QTimer>

#include "apis/ImageHostUploader.h"
#include "SettingsTable.h"
#include "../../common/workingdirectory/WorkingDirectoryManager.h"

namespace {

class FakeReply : public QNetworkReply
{
public:
    FakeReply(const QNetworkRequest &req, int httpStatus, const QByteArray &body,
              QNetworkReply::NetworkError netErr, const QString &errStr, QObject *parent = nullptr)
        : QNetworkReply(parent)
        , m_data(body)
    {
        setRequest(req);
        setUrl(req.url());
        setOperation(QNetworkAccessManager::CustomOperation);
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, httpStatus);
        open(QIODevice::ReadOnly);
        if (netErr != QNetworkReply::NoError)
            setError(netErr, errStr);
        QTimer::singleShot(0, this, [this]() {
            emit readyRead();
            emit finished();
        });
    }

    void abort() override {}
    qint64 bytesAvailable() const override { return m_data.size() - m_pos + QIODevice::bytesAvailable(); }

protected:
    qint64 readData(char *data, qint64 maxlen) override
    {
        if (m_pos >= m_data.size()) return 0;
        const qint64 n = qMin(maxlen, static_cast<qint64>(m_data.size() - m_pos));
        memcpy(data, m_data.constData() + m_pos, static_cast<size_t>(n));
        m_pos += n;
        return n;
    }

private:
    QByteArray m_data;
    qint64     m_pos = 0;
};

class FakeNam : public QNetworkAccessManager
{
public:
    using Handler = std::function<QNetworkReply *(Operation, const QNetworkRequest &, const QByteArray &)>;
    explicit FakeNam(Handler handler, QObject *parent = nullptr)
        : QNetworkAccessManager(parent), m_handler(std::move(handler)) {}

protected:
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &req, QIODevice *outgoingData) override
    {
        QByteArray body;
        if (outgoingData)
            body = outgoingData->readAll();
        return m_handler(op, req, body);
    }

private:
    Handler m_handler;
};

template <typename TaskFn>
void runCoroBlocking(TaskFn &&fn, int timeoutMs = 5000)
{
    QEventLoop loop;
    bool done = false;
    bool timedOut = false;
    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, [&]() {
        timedOut = true;
        loop.quit();
    });
    guard.start(timeoutMs);

    auto task = fn();
    QCoro::connect(std::move(task), &loop, [&]() {
        done = true;
        guard.stop();
        loop.quit();
    });
    if (!done)
        loop.exec();
    QVERIFY2(!timedOut, "Coroutine timed out");
}

} // namespace

class Test_ImageHostUploader : public QObject
{
    Q_OBJECT

private slots:
    void test_ftp_url_and_curl_args();
    void test_public_url_and_unique_filename();
    void test_curl_config_stdin_escaping();
    void test_sanitize_error_redacts_key();
    void test_ftp_upload_retry_and_success();
    void test_ftp_auth_failure_stops_without_retry();
    void test_imgbb_forbidden_103_no_retry_and_redacted();
    void test_imgbb_success();
    void test_verify_public_url();
    void test_settings_table_image_host_config();
    void test_live_ftp_upload_opt_in();
};

void Test_ImageHostUploader::test_ftp_url_and_curl_args()
{
    ImageHostConfig cfg;
    cfg.provider         = ImageHostConfig::Provider::Ftp;
    cfg.ftpHost          = QStringLiteral("ftp://ftp.icinger.fr/");
    cfg.ftpPort          = 21;
    cfg.ftpTlsMode          = ImageHostConfig::FtpTlsMode::ExplicitTls;
    cfg.ftpAllowInsecureTls = false;
    cfg.ftpUser             = QStringLiteral("cedric");
    cfg.ftpPassword      = QStringLiteral("Sup3rS3cret!");
    cfg.ftpRemoteDir     = QStringLiteral("/cedricteam/images/tmp/");
    cfg.ftpPublicBaseUrl = QStringLiteral("https://icinger.fr/cedricteam/images/tmp/");

    QCOMPARE(ImageHostUploader::buildFtpUploadUrl(cfg, QStringLiteral("abc123_photo.jpg")),
             QStringLiteral("ftp://ftp.icinger.fr:21/cedricteam/images/tmp/abc123_photo.jpg"));

    const QStringList args = ImageHostUploader::buildCurlArgs(
        cfg, QStringLiteral("/tmp/test.jpg"), QStringLiteral("abc123_photo.jpg"));
    QVERIFY(args.contains(QStringLiteral("--ftp-create-dirs")));
    QVERIFY(args.contains(QStringLiteral("--ssl-reqd")));
    QVERIFY(!args.contains(QStringLiteral("--insecure")));
    QVERIFY(args.contains(QStringLiteral("--config")));
    QVERIFY(!args.join(QLatin1Char(' ')).contains(cfg.ftpPassword));

    // Shared-host TLS cert flag appends --insecure when TLS is enabled, omitted in Plain mode.
    cfg.ftpAllowInsecureTls = true;
    const QStringList insecureArgs = ImageHostUploader::buildCurlArgs(
        cfg, QStringLiteral("/tmp/test.jpg"), QStringLiteral("abc123_photo.jpg"));
    QVERIFY(insecureArgs.contains(QStringLiteral("--insecure")));

    // Plain mode omits --ssl-reqd and --insecure.
    cfg.ftpTlsMode = ImageHostConfig::FtpTlsMode::Plain;
    const QStringList plainArgs = ImageHostUploader::buildCurlArgs(
        cfg, QStringLiteral("/tmp/test.jpg"), QStringLiteral("abc123_photo.jpg"));
    QVERIFY(!plainArgs.contains(QStringLiteral("--ssl-reqd")));
    QVERIFY(!plainArgs.contains(QStringLiteral("--insecure")));

    // Implicit TLS uses ftps:// and custom port; "//" requests absolute %2F root path.
    cfg.ftpTlsMode   = ImageHostConfig::FtpTlsMode::ImplicitTls;
    cfg.ftpPort      = 990;
    cfg.ftpRemoteDir = QStringLiteral("//var/www/images");
    QCOMPARE(ImageHostUploader::buildFtpUploadUrl(cfg, QStringLiteral("pic.jpg")),
             QStringLiteral("ftps://ftp.icinger.fr:990/%2Fvar/www/images/pic.jpg"));
}

void Test_ImageHostUploader::test_public_url_and_unique_filename()
{
    ImageHostConfig cfg;
    cfg.provider         = ImageHostConfig::Provider::Ftp;
    cfg.ftpPublicBaseUrl = QStringLiteral("https://icinger.fr/cedricteam/images/tmp///");

    const QString n1 = ImageHostUploader::buildUniqueFileName("bytes-A", QStringLiteral("image 01 (final).jpg"));
    const QString n2 = ImageHostUploader::buildUniqueFileName("bytes-B", QStringLiteral("image 01 (final).jpg"));
    const QString n1Again = ImageHostUploader::buildUniqueFileName("bytes-A", QStringLiteral("image 01 (final).jpg"));

    QCOMPARE(n1, n1Again);
    QVERIFY(n1 != n2);
    QVERIFY(n1.endsWith(QStringLiteral("_image_01__final_.jpg")));
    QCOMPARE(ImageHostUploader::buildPublicUrl(cfg, n1),
             QStringLiteral("https://icinger.fr/cedricteam/images/tmp/") + n1);
}

void Test_ImageHostUploader::test_curl_config_stdin_escaping()
{
    const QByteArray cfg = ImageHostUploader::buildCurlConfigStdin(
        QStringLiteral("user@icinger.fr"),
        QStringLiteral("p\"a\\s:s\nword"));
    QCOMPARE(cfg, QByteArrayLiteral("user = \"user@icinger.fr:p\\\"a\\\\s:sword\"\n"));
}

void Test_ImageHostUploader::test_sanitize_error_redacts_key()
{
    const QString raw = QStringLiteral(
        "Error transferring https://api.imgbb.com/1/upload?key=0123456789abcdef&expiration=60 - HTTP 400");
    const QString clean = ImageHostUploader::sanitizeErrorForLog(raw);
    QVERIFY(!clean.contains(QLatin1String("0123456789abcdef")));
    QVERIFY(clean.contains(QLatin1String("key=***")));
    QVERIFY(clean.contains(QLatin1String("expiration=60")));
}

void Test_ImageHostUploader::test_ftp_upload_retry_and_success()
{
    ImageHostConfig cfg;
    cfg.provider         = ImageHostConfig::Provider::Ftp;
    cfg.ftpHost          = QStringLiteral("ftp.icinger.fr");
    cfg.ftpPort          = 21;
    cfg.ftpTlsMode          = ImageHostConfig::FtpTlsMode::ExplicitTls;
    cfg.ftpAllowInsecureTls = false;
    cfg.ftpUser             = QStringLiteral("cedric");
    cfg.ftpPassword      = QStringLiteral("SecretPwd");
    cfg.ftpRemoteDir     = QStringLiteral("cedricteam/images/tmp");
    cfg.ftpPublicBaseUrl = QStringLiteral("https://icinger.fr/cedricteam/images/tmp/");

    ImageHostUploader uploader(cfg);
    uploader.setRetryDelayMsForTests(0, 0);

    int calls = 0;
    QStringList capturedArgs;
    QByteArray capturedStdIn;
    uploader.setProcessRunnerForTests([&](QString, QStringList args, QByteArray stdIn)
                                          -> QCoro::Task<ImageHostUploader::ProcessResult> {
        ++calls;
        capturedArgs = args;
        capturedStdIn = stdIn;
        ImageHostUploader::ProcessResult r;
        r.started = true;
        if (calls == 1) {
            r.exitCode = 28;
            r.stdErr   = QStringLiteral("curl: (28) Operation timed out");
        } else {
            r.exitCode = 0;
        }
        co_return r;
    });

    QString url, err;
    QStringList logs;
    runCoroBlocking([&]() -> QCoro::Task<void> {
        co_await uploader.uploadBytes(QByteArrayLiteral("fake-jpeg-data"),
                                      QStringLiteral("image-01.jpg"),
                                      &url, &err,
                                      [&](const QString &m) { logs << m; });
    });

    QCOMPARE(calls, 2);
    QVERIFY(err.isEmpty());
    QVERIFY(url.startsWith(QStringLiteral("https://icinger.fr/cedricteam/images/tmp/")));
    QVERIFY(url.endsWith(QStringLiteral("_image-01.jpg")));
    QVERIFY(!capturedArgs.join(QLatin1Char(' ')).contains(QStringLiteral("SecretPwd")));
    QCOMPARE(capturedStdIn, QByteArrayLiteral("user = \"cedric:SecretPwd\"\n"));
    QCOMPARE(logs.size(), 1);
}

void Test_ImageHostUploader::test_ftp_auth_failure_stops_without_retry()
{
    ImageHostConfig cfg;
    cfg.provider         = ImageHostConfig::Provider::Ftp;
    cfg.ftpHost          = QStringLiteral("ftp.icinger.fr");
    cfg.ftpUser          = QStringLiteral("cedric");
    cfg.ftpPassword      = QStringLiteral("wrong");
    cfg.ftpPublicBaseUrl = QStringLiteral("https://icinger.fr/cedricteam/images/tmp/");

    ImageHostUploader uploader(cfg);
    uploader.setRetryDelayMsForTests(0, 0);

    int calls = 0;
    uploader.setProcessRunnerForTests([&](QString, QStringList, QByteArray)
                                          -> QCoro::Task<ImageHostUploader::ProcessResult> {
        ++calls;
        ImageHostUploader::ProcessResult r;
        r.started  = true;
        r.exitCode = 67;
        r.stdErr   = QStringLiteral("curl: (67) Login denied");
        co_return r;
    });

    QString url, err;
    runCoroBlocking([&]() -> QCoro::Task<void> {
        co_await uploader.uploadBytes(QByteArrayLiteral("abc"), QStringLiteral("a.jpg"), &url, &err);
    });

    QCOMPARE(calls, 1);
    QVERIFY(url.isEmpty());
    QVERIFY(err.contains(QStringLiteral("Login denied")));

    // TLS cert mismatch (curl exit 60) must also stop immediately without retrying.
    calls = 0;
    uploader.setProcessRunnerForTests([&](QString, QStringList, QByteArray)
                                          -> QCoro::Task<ImageHostUploader::ProcessResult> {
        ++calls;
        ImageHostUploader::ProcessResult r;
        r.started  = true;
        r.exitCode = 60;
        r.stdErr   = QStringLiteral("curl: (60) SSL: no alternative certificate subject name matches");
        co_return r;
    });
    runCoroBlocking([&]() -> QCoro::Task<void> {
        co_await uploader.uploadBytes(QByteArrayLiteral("abc"), QStringLiteral("a.jpg"), &url, &err);
    });
    QCOMPARE(calls, 1);
    QVERIFY(url.isEmpty());
    QVERIFY(err.contains(QStringLiteral("SSL")));
}

void Test_ImageHostUploader::test_imgbb_forbidden_103_no_retry_and_redacted()
{
    ImageHostConfig cfg = ImageHostConfig::fromImgbbKey(QStringLiteral("TOPSECRETKEY12345"));
    ImageHostUploader uploader(cfg);
    uploader.setRetryDelayMsForTests(0, 0);

    int calls = 0;
    FakeNam nam([&](QNetworkAccessManager::Operation, const QNetworkRequest &req, const QByteArray &) -> QNetworkReply * {
        ++calls;
        const QByteArray resp = QByteArrayLiteral(
            R"({"status_code":400,"error":{"message":"You have been forbidden to use this website.","code":103},"status_txt":"Bad Request"})");
        return new FakeReply(req, 400, resp, QNetworkReply::ContentAccessDenied,
                             QStringLiteral("Error transferring %1").arg(req.url().toString()));
    });
    uploader.setNetworkAccessManager(&nam);

    QString url, err;
    runCoroBlocking([&]() -> QCoro::Task<void> {
        co_await uploader.uploadBytes(QByteArrayLiteral("abc"), QStringLiteral("a.jpg"), &url, &err);
    });

    QCOMPARE(calls, 1);
    QVERIFY(url.isEmpty());
    QVERIFY(err.contains(QStringLiteral("[103]")));
    QVERIFY(!err.contains(QStringLiteral("TOPSECRETKEY12345")));
    QVERIFY(err.contains(QStringLiteral("key=***")));
}

void Test_ImageHostUploader::test_imgbb_success()
{
    ImageHostConfig cfg = ImageHostConfig::fromImgbbKey(QStringLiteral("VALIDKEY"));
    ImageHostUploader uploader(cfg);

    FakeNam nam([](QNetworkAccessManager::Operation, const QNetworkRequest &req, const QByteArray &) -> QNetworkReply * {
        const QByteArray resp = QByteArrayLiteral(
            R"({"data":{"url":"https://i.ibb.co/xyz/test.jpg"},"success":true,"status":200})");
        return new FakeReply(req, 200, resp, QNetworkReply::NoError, {});
    });
    uploader.setNetworkAccessManager(&nam);

    QString url, err;
    runCoroBlocking([&]() -> QCoro::Task<void> {
        co_await uploader.uploadBytes(QByteArrayLiteral("abc"), QStringLiteral("a.jpg"), &url, &err);
    });

    QCOMPARE(url, QStringLiteral("https://i.ibb.co/xyz/test.jpg"));
    QVERIFY(err.isEmpty());
}

void Test_ImageHostUploader::test_verify_public_url()
{
    const QByteArray png = QByteArrayLiteral("PNGDATA123");
    ImageHostUploader uploader(ImageHostConfig{});

    FakeNam okNam([&](QNetworkAccessManager::Operation, const QNetworkRequest &req, const QByteArray &) -> QNetworkReply * {
        return new FakeReply(req, 200, png, QNetworkReply::NoError, {});
    });
    uploader.setNetworkAccessManager(&okNam);

    bool ok = false;
    QString details;
    runCoroBlocking([&]() -> QCoro::Task<void> {
        co_await uploader.verifyPublicUrl(QStringLiteral("https://icinger.fr/tmp/test.png"),
                                          png, &ok, &details);
    });
    QVERIFY(ok);
    QVERIFY(details.contains(QStringLiteral("HTTP 200")));

    FakeNam failNam([](QNetworkAccessManager::Operation, const QNetworkRequest &req, const QByteArray &) -> QNetworkReply * {
        return new FakeReply(req, 404, QByteArrayLiteral("Not Found"),
                             QNetworkReply::ContentNotFoundError, QStringLiteral("Not Found"));
    });
    uploader.setNetworkAccessManager(&failNam);

    ok = true;
    details.clear();
    runCoroBlocking([&]() -> QCoro::Task<void> {
        co_await uploader.verifyPublicUrl(QStringLiteral("https://icinger.fr/tmp/missing.png"),
                                          png, &ok, &details);
    });
    QVERIFY(!ok);
    QVERIFY(details.contains(QStringLiteral("404")));
}

void Test_ImageHostUploader::test_settings_table_image_host_config()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    WorkingDirectoryManager::instance()->setWorkingDir(tmp.path());

    QVERIFY(SettingsTable::isSensitiveKey(SettingsTable::KEY_IMAGE_HOST_FTP_PASSWORD));
    QVERIFY(SettingsTable::isSensitiveKey(SettingsTable::KEY_IMGBB_API_KEY));
    QVERIFY(!SettingsTable::isSensitiveKey(SettingsTable::KEY_IMAGE_HOST_FTP_HOST));

    auto *st = SettingsTable::instance();
    st->setValue(SettingsTable::KEY_IMAGE_HOST_PROVIDER, QStringLiteral("ftp"));
    st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_HOST, QStringLiteral("ftp.icinger.fr"));
    st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_PORT, QStringLiteral("21"));
    st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_TLS_MODE, QStringLiteral("explicit"));
    // Default is true (for shared hosting certs); explicitly setting "false" disables it.
    QVERIFY(st->imageHostConfig().ftpAllowInsecureTls);
    st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_INSECURE_TLS, QStringLiteral("false"));
    QVERIFY(!st->imageHostConfig().ftpAllowInsecureTls);
    st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_INSECURE_TLS, QStringLiteral("true"));
    st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_USER, QStringLiteral("cedric"));
    st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_REMOTE_DIR, QStringLiteral("cedricteam/images/tmp"));
    st->setValue(SettingsTable::KEY_IMAGE_HOST_FTP_PUBLIC_URL, QStringLiteral("https://icinger.fr/cedricteam/images/tmp/"));

    const ImageHostConfig cfg = st->imageHostConfig();
    QCOMPARE(cfg.provider, ImageHostConfig::Provider::Ftp);
    QCOMPARE(cfg.ftpHost, QStringLiteral("ftp.icinger.fr"));
    QCOMPARE(cfg.ftpPort, 21);
    QCOMPARE(cfg.ftpTlsMode, ImageHostConfig::FtpTlsMode::ExplicitTls);
    QVERIFY(cfg.ftpAllowInsecureTls);
    QCOMPARE(cfg.ftpUser, QStringLiteral("cedric"));
    QCOMPARE(cfg.ftpRemoteDir, QStringLiteral("cedricteam/images/tmp"));
    QCOMPARE(cfg.ftpPublicBaseUrl, QStringLiteral("https://icinger.fr/cedricteam/images/tmp/"));
    QVERIFY(cfg.isConfigured());
}

void Test_ImageHostUploader::test_live_ftp_upload_opt_in()
{
    if (qEnvironmentVariable("RUN_LIVE_FTP_TEST") != QLatin1String("1"))
        QSKIP("Opt-in live FTP test (set RUN_LIVE_FTP_TEST=1 to run)");

    ImageHostConfig cfg;
    cfg.provider            = ImageHostConfig::Provider::Ftp;
    cfg.ftpHost             = qEnvironmentVariable("LIVE_FTP_HOST");
    cfg.ftpPort             = qEnvironmentVariableIntValue("LIVE_FTP_PORT") > 0
                                  ? qEnvironmentVariableIntValue("LIVE_FTP_PORT") : 21;
    cfg.ftpTlsMode          = ImageHostConfig::FtpTlsMode::ExplicitTls;
    cfg.ftpAllowInsecureTls = true;
    cfg.ftpUser             = qEnvironmentVariable("LIVE_FTP_USER");
    cfg.ftpPassword         = qEnvironmentVariable("LIVE_FTP_PASS");
    cfg.ftpRemoteDir        = qEnvironmentVariable("LIVE_FTP_REMOTE_DIR");
    cfg.ftpPublicBaseUrl    = qEnvironmentVariable("LIVE_FTP_PUBLIC_URL");
    QVERIFY(cfg.isConfigured());

    const QByteArray kTestPng = QByteArray::fromBase64(
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==");

    ImageHostUploader uploader(cfg);
    QString publicUrl, uploadErr;
    runCoroBlocking([&]() -> QCoro::Task<void> {
        co_await uploader.uploadBytes(kTestPng, QStringLiteral("_cpp_live_test.png"),
                                      &publicUrl, &uploadErr);
    }, 30000);
    QVERIFY2(!publicUrl.isEmpty(), qPrintable(uploadErr));

    bool verified = false;
    QString verifyDetails;
    runCoroBlocking([&]() -> QCoro::Task<void> {
        co_await uploader.verifyPublicUrl(publicUrl, kTestPng, &verified, &verifyDetails);
    }, 20000);
    QVERIFY2(verified, qPrintable(verifyDetails));
}

QTEST_MAIN(Test_ImageHostUploader)
#include "tst_imagehostuploader.moc"
