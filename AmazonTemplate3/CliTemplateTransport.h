#ifndef CLITEMPLATETRANSPORT_H
#define CLITEMPLATETRANSPORT_H

#include <functional>

#include <QDir>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPair>
#include <QString>
#include <QStringList>

#include "AbstractCli.h"
#include "OpenAi2.h"

class QProcess;
class QTimer;

// Adapts AbstractCli::runPromptAsync() to OpenAi2::CustomTransport with:
//   - Two-tier CLI routing (Simple CLI for routine steps, Hard CLI for complex
//     steps, vision prompts, and retry escalations).
//   - Micro-batch coalescing for concurrent same-tier text queries so multiple
//     prompts share one CLI cold-start, with per-item retry fallback on misses.
//   - Bounded subprocess concurrency + watchdog timeouts + fixed empty workdir.
class CliTemplateTransport : public QObject
{
    Q_OBJECT

public:
    static constexpr const char *SETTINGS_KEY_AI_BACKEND = "genTemplate/aiBackend";
    static constexpr const char *SETTINGS_KEY_CLI_SIMPLE = "genTemplate/selectedCliSimple";
    static constexpr const char *SETTINGS_KEY_CLI_HARD   = "genTemplate/selectedCliHard";
    static constexpr const char *BACKEND_OPENAI          = "openai";
    static constexpr const char *BACKEND_CLI             = "cli";

    using LogCallback = std::function<void(const QString &line)>;
    using CliInvoker = std::function<QProcess *(const AbstractCli *cli,
                                                const QString &prompt,
                                                const QString &workingDir,
                                                QObject *context,
                                                std::function<void(CliRunResult)> callback)>;

    explicit CliTemplateTransport(QObject *parent = nullptr);
    ~CliTemplateTransport() override;

    void setClis(AbstractCli *simpleCli, AbstractCli *hardCli);
    AbstractCli *simpleCli() const { return m_simpleCli; }
    AbstractCli *hardCli() const { return m_hardCli; }

    void setWorkingDir(const QString &workingDir);
    QString workingDir() const { return m_workingDir; }

    void setConcurrency(int maxTextProcesses, int maxImageProcesses);
    void setBatchLimits(int maxBatchSimple, int maxBatchHard);
    void setCoalesceDelayMs(int delayMs);
    void setTimeoutsMs(int textTimeoutMs, int imageTimeoutMs);
    void setLogCallback(LogCallback callback);
    void setInvokerForTests(CliInvoker invoker);

    // Ensure and return the dedicated fixed empty CLI runner directory inside
    // the common working directory (prevents per-tempdir ~/.claude/projects bloat).
    static QString ensureCliWorkDir(const QDir &commonWorkingDir);

    // Build an OpenAi2::CustomTransport bound safely to this object via QPointer.
    OpenAi2::CustomTransport makeTransportCallback();
    QString cacheNamespace() const;

    // Pure helpers exposed for deterministic unit testing.
    static QString stripMarkdownFences(const QString &raw);
    static QString normalizeReply(const QString &raw);
    static QString wrapTextPrompt(const QString &prompt);
    static QString wrapImagePrompt(const QString &prompt, const QList<QString> &imagePaths);
    static QString buildBatchPrompt(const QList<QPair<QString, QString>> &idAndPrompts);
    static QHash<QString, QString> parseBatchReply(const QString &rawReply,
                                                   const QStringList &expectedIds);
    static OpenAi2::TransportError classifyCliFailure(const AbstractCli *cli,
                                                      const CliRunResult &result,
                                                      bool timedOut);

private:
    struct PendingRequest {
        AbstractCli *cli = nullptr;
        OpenAi2::Complexity complexity = OpenAi2::Complexity::Simple;
        QString prompt;
        QList<QString> imagePaths;
        std::function<void(QString)> onOk;
        std::function<void(OpenAi2::TransportError)> onErr;
    };

    void _enqueue(OpenAi2::Complexity complexity,
                  const QString &model,
                  const QString &prompt,
                  const QList<QString> &imagePaths,
                  std::function<void(QString)> onOk,
                  std::function<void(OpenAi2::TransportError)> onErr);
    void _pump();
    void _dispatchSingle(PendingRequest req, bool isImage);
    void _dispatchBatch(QList<PendingRequest> batch);
    int _batchLimitFor(OpenAi2::Complexity complexity) const;
    void _log(const QString &message) const;

    AbstractCli *m_simpleCli = nullptr;
    AbstractCli *m_hardCli = nullptr;
    QString m_workingDir;

    int m_maxTextProcesses = 3;
    int m_maxImageProcesses = 2;
    int m_maxBatchSimple = 10;
    int m_maxBatchHard = 4;
    int m_coalesceDelayMs = 30;
    int m_textTimeoutMs = 240000;
    int m_imageTimeoutMs = 300000;

    int m_inFlightText = 0;
    int m_inFlightImage = 0;

    QList<PendingRequest> m_pendingText;
    QList<PendingRequest> m_pendingImage;

    QTimer *m_coalesceTimer = nullptr;
    LogCallback m_logCallback;
    CliInvoker m_invoker;
};

#endif // CLITEMPLATETRANSPORT_H
