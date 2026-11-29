#pragma once
#include <QCoro/QCoroFuture>
#include <QCoro/QCoroNetworkReply>
#include <QCoro/QCoroTimer>
#include <QElapsedTimer>
#include <QFuture>
#include <QNetworkReply>
#include <QPromise>
#include <QTimer>
#include <memory>
#include <vector>

namespace AmazonRead {
// Transfer timeouts alone do not impose a wall-clock deadline. Keep read-only
// requests bounded, including authentication, and let Cancel abort the wait.
inline QCoro::Task<void> wait(QNetworkReply *reply, std::shared_ptr<bool> cancelled = {},
                              int timeoutMs = 60000) {
    QTimer deadline, cancellation;
    deadline.setSingleShot(true);
    QObject::connect(&deadline, &QTimer::timeout, reply, &QNetworkReply::abort);
    QObject::connect(&cancellation, &QTimer::timeout, reply, [reply, cancelled] {
        if (cancelled && *cancelled)
            reply->abort();
    });
    deadline.start(timeoutMs);
    if (cancelled)
        cancellation.start(100);
    if (cancelled && *cancelled)
        reply->abort();
    if (!reply->isFinished())
        co_await qCoro(reply).waitForFinished();
}
inline QCoro::Task<void> delay(int milliseconds, std::shared_ptr<bool> cancelled) {
    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < milliseconds && !(cancelled && *cancelled)) {
        QTimer timer;
        timer.setSingleShot(true);
        timer.start(qMin(100, milliseconds - int(elapsed.elapsed())));
        co_await qCoro(timer).waitForTimeout();
    }
}
// Run independent tasks concurrently on the current Qt event loop, keeping all
// coroutine frames alive until every task finishes.
inline QCoro::Task<void> runAll(std::vector<QCoro::Task<void>> tasks) {
    if (tasks.empty())
        co_return;
    struct State {
        int remaining = 0;
        QPromise<int> promise;
        std::vector<QCoro::Task<void>> running;
    };
    auto state = std::make_shared<State>();
    state->remaining = static_cast<int>(tasks.size());
    state->promise.start();
    QFuture<int> future = state->promise.future();
    state->running.reserve(tasks.size());
    for (auto &t : tasks) {
        state->running.push_back(std::move(t).then([state] {
            if (--state->remaining == 0) {
                state->promise.addResult(0);
                state->promise.finish();
            }
        }));
    }
    co_await qCoro(future).result();
}
} // namespace AmazonRead
