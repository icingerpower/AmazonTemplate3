#include "CliTemplateTransport.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QTimer>

#include <memory>

namespace {

bool isValidJsonObjectOrArray(const QString &text)
{
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(text.toUtf8(), &err);
    return err.error == QJsonParseError::NoError && (doc.isObject() || doc.isArray());
}

QString extractFirstValidJsonObject(const QString &text)
{
    const int first = text.indexOf(QLatin1Char('{'));
    const int last = text.lastIndexOf(QLatin1Char('}'));
    if (first < 0 || last <= first)
        return {};
    const QString candidate = text.mid(first, last - first + 1);
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(candidate.toUtf8(), &err);
    if (err.error == QJsonParseError::NoError && doc.isObject())
        return candidate;
    return {};
}

static CliTemplateTransport::CliInvoker makeDefaultInvoker()
{
    return [](const AbstractCli *cli,
              const QString &prompt,
              const QString &workingDir,
              QObject *context,
              std::function<void(CliRunResult)> callback) -> QProcess * {
        QProcess *proc = cli->runPromptAsync(prompt, workingDir, context, callback);
        if (!proc && context && callback) {
            QTimer::singleShot(0, context, [cb = std::move(callback)]() mutable {
                CliRunResult fail;
                fail.processStarted = false;
                fail.errorOutput = QStringLiteral("Failed to initialize temporary prompt file for CLI.");
                cb(std::move(fail));
            });
        }
        return proc;
    };
}

} // namespace

CliTemplateTransport::CliTemplateTransport(QObject *parent)
    : QObject(parent)
{
    m_coalesceTimer = new QTimer(this);
    m_coalesceTimer->setSingleShot(true);
    connect(m_coalesceTimer, &QTimer::timeout, this, &CliTemplateTransport::_pump);

    m_invoker = makeDefaultInvoker();
}

CliTemplateTransport::~CliTemplateTransport() = default;

void CliTemplateTransport::setClis(AbstractCli *simpleCli, AbstractCli *hardCli)
{
    m_simpleCli = simpleCli;
    m_hardCli = hardCli;
}

void CliTemplateTransport::setWorkingDir(const QString &workingDir)
{
    m_workingDir = workingDir;
}

void CliTemplateTransport::setConcurrency(int maxTextProcesses, int maxImageProcesses)
{
    m_maxTextProcesses = qMax(1, maxTextProcesses);
    m_maxImageProcesses = qMax(1, maxImageProcesses);
}

void CliTemplateTransport::setBatchLimits(int maxBatchSimple, int maxBatchHard)
{
    m_maxBatchSimple = qMax(1, maxBatchSimple);
    m_maxBatchHard = qMax(1, maxBatchHard);
}

void CliTemplateTransport::setCoalesceDelayMs(int delayMs)
{
    m_coalesceDelayMs = qMax(0, delayMs);
}

void CliTemplateTransport::setTimeoutsMs(int textTimeoutMs, int imageTimeoutMs)
{
    m_textTimeoutMs = qMax(1000, textTimeoutMs);
    m_imageTimeoutMs = qMax(1000, imageTimeoutMs);
}

void CliTemplateTransport::setLogCallback(LogCallback callback)
{
    m_logCallback = std::move(callback);
}

void CliTemplateTransport::setInvokerForTests(CliInvoker invoker)
{
    m_invoker = invoker ? std::move(invoker) : makeDefaultInvoker();
}

QString CliTemplateTransport::ensureCliWorkDir(const QDir &commonWorkingDir)
{
    if (commonWorkingDir.path().isEmpty())
        return {};
    QDir runnerDir(commonWorkingDir.filePath(QStringLiteral("cli_runner")));
    if (!runnerDir.exists())
        runnerDir.mkpath(QStringLiteral("."));
    return runnerDir.absolutePath();
}

OpenAi2::CustomTransport CliTemplateTransport::makeTransportCallback()
{
    QPointer<CliTemplateTransport> self(this);
    return [self](OpenAi2::Complexity complexity,
                  const QString &model,
                  const QString &prompt,
                  const QList<QString> &imagePaths,
                  std::function<void(QString)> onOk,
                  std::function<void(OpenAi2::TransportError)> onErr) {
        if (!self) {
            if (onErr) {
                OpenAi2::TransportError err;
                err.type = OpenAi2::TransportError::Unknown;
                err.message = QStringLiteral("fatal:cli_transport_destroyed");
                err.isFatal = true;
                err.isRetryable = false;
                onErr(err);
            }
            return;
        }
        self->_enqueue(complexity, model, prompt, imagePaths, std::move(onOk), std::move(onErr));
    };
}

QString CliTemplateTransport::cacheNamespace() const
{
    const QString simpleName = m_simpleCli ? m_simpleCli->getName() : QStringLiteral("none");
    const QString hardName = m_hardCli ? m_hardCli->getName() : QStringLiteral("none");
    return QStringLiteral("cli:%1|%2").arg(simpleName, hardName);
}

QString CliTemplateTransport::stripMarkdownFences(const QString &raw)
{
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty())
        return {};

    // Case 1: The whole reply is wrapped in a single ```...``` fence.
    if (trimmed.startsWith(QStringLiteral("```"))) {
        const int firstNewline = trimmed.indexOf(QLatin1Char('\n'));
        if (firstNewline >= 0) {
            QString inner = trimmed.mid(firstNewline + 1);
            const int lastFence = inner.lastIndexOf(QStringLiteral("```"));
            if (lastFence >= 0) {
                inner = inner.left(lastFence);
            }
            return inner.trimmed();
        }
    }

    // Case 2: Short prose precedes a fenced block (e.g. "Here is the JSON:\n```json\n...\n```").
    static const QRegularExpression reFence(
        QStringLiteral(R"(```[a-zA-Z0-9_-]*\s*\n([\s\S]*?)\n?```)"));
    const QRegularExpressionMatch m = reFence.match(trimmed);
    if (m.hasMatch()) {
        const QString inner = m.captured(1).trimmed();
        if (!inner.isEmpty())
            return inner;
    }

    return trimmed;
}

QString CliTemplateTransport::normalizeReply(const QString &raw)
{
    const QString clean = stripMarkdownFences(raw);
    if (clean.isEmpty())
        return {};

    if (isValidJsonObjectOrArray(clean))
        return clean;

    const QString extractedObj = extractFirstValidJsonObject(clean);
    if (!extractedObj.isEmpty())
        return extractedObj;

    // Preserve plain-text replies (e.g. titles, "yes"/"no") and non-JSON brace
    // lists such as AttributeEquivalentTable's `{ "Parent", "Bovenliggend" }`.
    return clean;
}

QString CliTemplateTransport::wrapTextPrompt(const QString &prompt)
{
    return QStringLiteral(
               "IMPORTANT: Do NOT use tools, inspect files, list directories, or run shell commands. "
               "Answer directly from the prompt below. Output ONLY the exact requested format "
               "with no markdown code fences and no extra commentary.\n\n")
           + prompt;
}

QString CliTemplateTransport::wrapImagePrompt(const QString &prompt, const QList<QString> &imagePaths)
{
    QString header = QStringLiteral(
        "IMPORTANT: Inspect ONLY the product image file(s) listed below using your file/image "
        "reading tool. Do NOT list directories, inspect unrelated files, or modify any files. "
        "After inspecting the image(s), output ONLY the exact requested format with no markdown "
        "code fences and no extra commentary.\n");
    for (const QString &path : imagePaths) {
        header += QStringLiteral("Image file: %1\n").arg(QFileInfo(path).absoluteFilePath());
    }
    header += QLatin1Char('\n');
    return header + prompt;
}

QString CliTemplateTransport::buildBatchPrompt(const QList<QPair<QString, QString>> &idAndPrompts)
{
    QString out = QStringLiteral(
        "IMPORTANT: Do NOT use tools, inspect files, list directories, or run shell commands. "
        "You are answering %1 independent queries in a single response.\n"
        "For EACH query below, follow all of that query's instructions independently.\n"
        "Output ONLY a single valid JSON object (no markdown fences, no commentary) with the exact shape:\n"
        "{\"results\": {\"q_0\": <answer for q_0>, \"q_1\": <answer for q_1>, ...}}\n"
        "Rules for each entry value under \"results\":\n"
        "- Include EVERY query id as a key under \"results\".\n"
        "- If a query asks for a JSON object, its value under \"results\" may be that JSON object directly.\n"
        "- If a query asks for plain text or a custom format, its value under \"results\" must be a JSON string.\n\n")
        .arg(idAndPrompts.size());

    for (const auto &item : idAndPrompts) {
        out += QStringLiteral("<<<QUERY %1>>>\n%2\n<<<END %1>>>\n\n")
                   .arg(item.first, item.second);
    }
    return out;
}

QHash<QString, QString> CliTemplateTransport::parseBatchReply(const QString &rawReply,
                                                              const QStringList &expectedIds)
{
    QHash<QString, QString> parsed;
    const QString clean = stripMarkdownFences(rawReply);
    if (clean.isEmpty())
        return parsed;

    QJsonParseError err;
    QJsonDocument doc = QJsonDocument::fromJson(clean.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        const QString extracted = extractFirstValidJsonObject(clean);
        if (extracted.isEmpty())
            return parsed;
        doc = QJsonDocument::fromJson(extracted.toUtf8(), &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject())
            return parsed;
    }

    const QJsonObject root = doc.object();
    const QJsonObject resultsObj = root.value(QStringLiteral("results")).isObject()
            ? root.value(QStringLiteral("results")).toObject()
            : root;

    for (const QString &id : expectedIds) {
        if (!resultsObj.contains(id))
            continue;
        const QJsonValue val = resultsObj.value(id);
        QString itemReply;
        if (val.isString()) {
            itemReply = normalizeReply(val.toString());
        } else if (val.isObject()) {
            itemReply = QString::fromUtf8(
                QJsonDocument(val.toObject()).toJson(QJsonDocument::Compact));
        } else if (val.isArray()) {
            itemReply = QString::fromUtf8(
                QJsonDocument(val.toArray()).toJson(QJsonDocument::Compact));
        } else if (val.isBool()) {
            itemReply = val.toBool() ? QStringLiteral("true") : QStringLiteral("false");
        } else if (val.isDouble()) {
            itemReply = QString::number(val.toDouble(), 'g', 12);
        }
        if (!itemReply.isEmpty())
            parsed.insert(id, itemReply);
    }

    return parsed;
}

OpenAi2::TransportError CliTemplateTransport::classifyCliFailure(const AbstractCli *cli,
                                                                 const CliRunResult &result,
                                                                 bool timedOut)
{
    const QString cliName = cli ? cli->getName() : QStringLiteral("CLI");
    const QString errSnippet = result.errorOutput.trimmed().left(512);

    OpenAi2::TransportError te;
    if (timedOut) {
        te.type = OpenAi2::TransportError::Timeout;
        te.isRetryable = true;
        te.isFatal = false;
        te.message = QStringLiteral("cli_timeout:%1").arg(cliName);
        return te;
    }

    if (!result.processStarted) {
        te.type = OpenAi2::TransportError::Unknown;
        te.isRetryable = false;
        te.isFatal = true;
        te.message = QStringLiteral("fatal:cli_not_started:%1:%2").arg(cliName, errSnippet);
        return te;
    }

    const CliErrorKind kind = cli ? cli->classifyError(result.errorOutput) : CliErrorKind::Other;
    if (kind == CliErrorKind::AuthRequired) {
        te.type = OpenAi2::TransportError::HttpError;
        te.isRetryable = false;
        te.isFatal = true;
        te.message = QStringLiteral("fatal:cli_auth_required:%1:%2").arg(cliName, errSnippet);
        return te;
    }

    if (kind == CliErrorKind::QuotaExceeded) {
        te.type = OpenAi2::TransportError::HttpError;
        te.isRetryable = false;
        te.isFatal = true;
        te.message = QStringLiteral("fatal:cli_quota_exceeded:%1:%2").arg(cliName, errSnippet);
        return te;
    }

    if (kind == CliErrorKind::NetworkError) {
        te.type = OpenAi2::TransportError::NetworkError;
        te.isRetryable = true;
        te.isFatal = false;
        te.message = QStringLiteral("cli_network_error:%1:%2").arg(cliName, errSnippet);
        return te;
    }

    te.type = OpenAi2::TransportError::Unknown;
    te.isRetryable = true;
    te.isFatal = false;
    te.message = QStringLiteral("cli_error:%1:exit=%2:%3")
                     .arg(cliName)
                     .arg(result.exitCode)
                     .arg(errSnippet);
    return te;
}

int CliTemplateTransport::_batchLimitFor(OpenAi2::Complexity complexity) const
{
    return (complexity == OpenAi2::Complexity::Hard) ? m_maxBatchHard : m_maxBatchSimple;
}

void CliTemplateTransport::_log(const QString &message) const
{
    if (m_logCallback) {
        const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
        m_logCallback(QStringLiteral("[%1] %2").arg(stamp, message));
    }
}

void CliTemplateTransport::_enqueue(OpenAi2::Complexity complexity,
                                    const QString &model,
                                    const QString &prompt,
                                    const QList<QString> &imagePaths,
                                    std::function<void(QString)> onOk,
                                    std::function<void(OpenAi2::TransportError)> onErr)
{
    Q_UNUSED(model)

    AbstractCli *targetCli = (complexity == OpenAi2::Complexity::Hard)
            ? (m_hardCli ? m_hardCli : m_simpleCli)
            : (m_simpleCli ? m_simpleCli : m_hardCli);

    if (!targetCli) {
        if (onErr) {
            OpenAi2::TransportError err;
            err.type = OpenAi2::TransportError::Unknown;
            err.message = QStringLiteral("fatal:no_cli_selected");
            err.isFatal = true;
            err.isRetryable = false;
            onErr(err);
        }
        return;
    }

    if (!imagePaths.isEmpty()) {
        for (const QString &path : imagePaths) {
            const QFileInfo fi(path);
            if (!fi.exists() || !fi.isReadable()) {
                if (onErr) {
                    OpenAi2::TransportError err;
                    err.type = OpenAi2::TransportError::Unknown;
                    err.message = QStringLiteral("fatal:cannot_open_image:%1").arg(path);
                    err.isFatal = true;
                    err.isRetryable = false;
                    onErr(err);
                }
                return;
            }
        }
    }

    PendingRequest req;
    req.cli = targetCli;
    req.complexity = complexity;
    req.prompt = prompt;
    req.imagePaths = imagePaths;
    req.onOk = std::move(onOk);
    req.onErr = std::move(onErr);

    if (!req.imagePaths.isEmpty()) {
        m_pendingImage.append(std::move(req));
        _pump();
        return;
    }

    m_pendingText.append(std::move(req));

    // Count how many queued text requests currently match this (cli, complexity).
    // If we already have a full batch ready and a worker slot is free, dispatch immediately;
    // otherwise wait briefly (m_coalesceDelayMs) so concurrent requests can coalesce.
    int matchingCount = 0;
    for (const PendingRequest &item : std::as_const(m_pendingText)) {
        if (item.cli == targetCli && item.complexity == complexity)
            ++matchingCount;
    }

    if (m_coalesceDelayMs == 0
        || (matchingCount >= _batchLimitFor(complexity) && m_inFlightText < m_maxTextProcesses)) {
        m_coalesceTimer->stop();
        _pump();
    } else if (!m_coalesceTimer->isActive()) {
        m_coalesceTimer->start(m_coalesceDelayMs);
    }
}

void CliTemplateTransport::_pump()
{
    while (!m_pendingImage.isEmpty() && m_inFlightImage < m_maxImageProcesses) {
        PendingRequest req = std::move(m_pendingImage.first());
        m_pendingImage.removeFirst();
        _dispatchSingle(std::move(req), true);
    }

    while (!m_pendingText.isEmpty() && m_inFlightText < m_maxTextProcesses) {
        AbstractCli *cli = m_pendingText.first().cli;
        const OpenAi2::Complexity complexity = m_pendingText.first().complexity;
        const int limit = _batchLimitFor(complexity);

        QList<PendingRequest> batch;
        batch.reserve(limit);
        for (int i = 0; i < m_pendingText.size() && batch.size() < limit; ) {
            if (m_pendingText[i].cli == cli && m_pendingText[i].complexity == complexity) {
                batch.append(std::move(m_pendingText[i]));
                m_pendingText.removeAt(i);
            } else {
                ++i;
            }
        }

        if (batch.size() == 1) {
            _dispatchSingle(std::move(batch.first()), false);
        } else if (batch.size() > 1) {
            _dispatchBatch(std::move(batch));
        }
    }
}

void CliTemplateTransport::_dispatchSingle(PendingRequest req, bool isImage)
{
    if (isImage)
        ++m_inFlightImage;
    else
        ++m_inFlightText;

    const QString fullPrompt = isImage
            ? wrapImagePrompt(req.prompt, req.imagePaths)
            : wrapTextPrompt(req.prompt);
    const int timeoutMs = isImage ? m_imageTimeoutMs : m_textTimeoutMs;
    const QString tierTag = (req.complexity == OpenAi2::Complexity::Hard)
            ? QStringLiteral("Hard") : QStringLiteral("Simple");
    _log(QStringLiteral("[%1 | %2] Starting %3 query...")
             .arg(req.cli->getName(), tierTag, isImage ? QStringLiteral("image") : QStringLiteral("text")));

    auto timedOut = std::make_shared<bool>(false);
    auto completed = std::make_shared<bool>(false);
    auto watchdog = std::make_shared<QPointer<QTimer>>();
    auto elapsed = std::make_shared<QElapsedTimer>();
    elapsed->start();

    QPointer<CliTemplateTransport> self(this);
    AbstractCli *cli = req.cli;
    auto onOk = std::move(req.onOk);
    auto onErr = std::move(req.onErr);

    auto finishCallback = [self, cli, isImage, tierTag, timedOut, completed, watchdog, elapsed,
                           onOk = std::move(onOk), onErr = std::move(onErr)](CliRunResult res) mutable {
        if (*completed)
            return;
        *completed = true;
        if (*watchdog) {
            (*watchdog)->stop();
            (*watchdog)->deleteLater();
        }

        if (self) {
            if (isImage)
                self->m_inFlightImage = qMax(0, self->m_inFlightImage - 1);
            else
                self->m_inFlightText = qMax(0, self->m_inFlightText - 1);
            QTimer::singleShot(0, self, &CliTemplateTransport::_pump);
        }

        const QString normalized = (!*timedOut && res.processStarted && res.exitCode == 0)
                ? normalizeReply(res.output)
                : QString{};

        if (!normalized.isEmpty()) {
            if (self) {
                self->_log(QStringLiteral("[%1 | %2] OK (%3s)")
                               .arg(cli->getName(), tierTag,
                                    QString::number(elapsed->elapsed() / 1000.0, 'f', 1)));
            }
            if (onOk)
                onOk(normalized);
            return;
        }

        const OpenAi2::TransportError err = classifyCliFailure(cli, res, *timedOut);
        if (self) {
            self->_log(QStringLiteral("[%1 | %2] Failed (%3s): %4")
                           .arg(cli->getName(), tierTag,
                                QString::number(elapsed->elapsed() / 1000.0, 'f', 1),
                                err.message.left(180)));
        }
        if (onErr)
            onErr(err);
    };

    QProcess *proc = m_invoker(cli, fullPrompt, m_workingDir, this, finishCallback);
    if (proc) {
        QPointer<QProcess> procPtr(proc);
        QTimer *timer = new QTimer(this);
        timer->setSingleShot(true);
        *watchdog = timer;
        connect(timer, &QTimer::timeout, this, [procPtr, timedOut]() {
            *timedOut = true;
            if (procPtr && procPtr->state() != QProcess::NotRunning) {
                procPtr->kill();
            }
        });
        timer->start(timeoutMs);
    }
}

void CliTemplateTransport::_dispatchBatch(QList<PendingRequest> batch)
{
    ++m_inFlightText;

    AbstractCli *cli = batch.first().cli;
    const OpenAi2::Complexity complexity = batch.first().complexity;
    const QString tierTag = (complexity == OpenAi2::Complexity::Hard)
            ? QStringLiteral("Hard") : QStringLiteral("Simple");

    QList<QPair<QString, QString>> idAndPrompts;
    QStringList expectedIds;
    idAndPrompts.reserve(batch.size());
    expectedIds.reserve(batch.size());
    for (int i = 0; i < batch.size(); ++i) {
        const QString id = QStringLiteral("q_%1").arg(i);
        expectedIds.append(id);
        idAndPrompts.append({id, batch[i].prompt});
    }

    const QString batchPrompt = buildBatchPrompt(idAndPrompts);
    _log(QStringLiteral("[%1 | %2] Starting batched query (%3 items)...")
             .arg(cli->getName(), tierTag)
             .arg(batch.size()));

    auto timedOut = std::make_shared<bool>(false);
    auto completed = std::make_shared<bool>(false);
    auto watchdog = std::make_shared<QPointer<QTimer>>();
    auto elapsed = std::make_shared<QElapsedTimer>();
    elapsed->start();

    auto sharedBatch = std::make_shared<QList<PendingRequest>>(std::move(batch));
    QPointer<CliTemplateTransport> self(this);

    auto finishCallback = [self, cli, tierTag, expectedIds, sharedBatch,
                           timedOut, completed, watchdog, elapsed](CliRunResult res) mutable {
        if (*completed)
            return;
        *completed = true;
        if (*watchdog) {
            (*watchdog)->stop();
            (*watchdog)->deleteLater();
        }

        if (self) {
            self->m_inFlightText = qMax(0, self->m_inFlightText - 1);
            QTimer::singleShot(0, self, &CliTemplateTransport::_pump);
        }

        if (*timedOut || !res.processStarted || res.exitCode != 0) {
            const OpenAi2::TransportError err = classifyCliFailure(cli, res, *timedOut);
            if (self) {
                self->_log(QStringLiteral("[%1 | %2] Batch (%3 items) failed (%4s): %5")
                               .arg(cli->getName(), tierTag)
                               .arg(sharedBatch->size())
                               .arg(QString::number(elapsed->elapsed() / 1000.0, 'f', 1),
                                    err.message.left(180)));
            }
            for (const PendingRequest &item : std::as_const(*sharedBatch)) {
                if (item.onErr)
                    item.onErr(err);
            }
            return;
        }

        const QHash<QString, QString> parsed = parseBatchReply(res.output, expectedIds);
        int okCount = 0;
        for (int i = 0; i < sharedBatch->size(); ++i) {
            const QString &id = expectedIds[i];
            const PendingRequest &item = sharedBatch->at(i);
            if (parsed.contains(id)) {
                ++okCount;
                if (item.onOk)
                    item.onOk(parsed.value(id));
            } else {
                OpenAi2::TransportError missErr;
                missErr.type = OpenAi2::TransportError::ParseError;
                missErr.isRetryable = true;
                missErr.isFatal = false;
                missErr.message = QStringLiteral("cli_batch_missing_item:%1:%2").arg(cli->getName(), id);
                if (item.onErr)
                    item.onErr(missErr);
            }
        }

        if (self) {
            self->_log(QStringLiteral("[%1 | %2] Batch done: %3/%4 OK (%5s)")
                           .arg(cli->getName(), tierTag)
                           .arg(okCount)
                           .arg(sharedBatch->size())
                           .arg(QString::number(elapsed->elapsed() / 1000.0, 'f', 1)));
        }
    };

    QProcess *proc = m_invoker(cli, batchPrompt, m_workingDir, this, finishCallback);
    if (proc) {
        QPointer<QProcess> procPtr(proc);
        QTimer *timer = new QTimer(this);
        timer->setSingleShot(true);
        *watchdog = timer;
        connect(timer, &QTimer::timeout, this, [procPtr, timedOut]() {
            *timedOut = true;
            if (procPtr && procPtr->state() != QProcess::NotRunning) {
                procPtr->kill();
            }
        });
        timer->start(m_textTimeoutMs);
    }
}
