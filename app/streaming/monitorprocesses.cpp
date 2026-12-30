#include "monitorprocesses.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QProcess>
#include <QProcessEnvironment>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr int k_StartTimeoutMs = 10000;
constexpr int k_ReadyTimeoutMs = 30000;
constexpr int k_StopGraceMs = 1500;
constexpr int k_MaxTailBytes = 2048;

struct ActiveChild {
    MonitorChildSpec spec;
    std::unique_ptr<QProcess> process;
    QByteArray lineBuffer;
    QByteArray tail;
    bool ready = false;
    bool quit = false;
    bool quitExit = false;
    bool quitReported = false;

    void appendTail(const QByteArray& text)
    {
        tail += text;
        tail += '\n';
        if (tail.size() > k_MaxTailBytes) {
            tail = tail.right(k_MaxTailBytes);
        }
    }

    void processOutput(const QByteArray& chunk)
    {
        if (chunk.isEmpty()) {
            return;
        }
        lineBuffer += chunk;
        qsizetype newline;
        while ((newline = lineBuffer.indexOf('\n')) >= 0) {
            QByteArray line = lineBuffer.left(newline).trimmed();
            lineBuffer.remove(0, newline + 1);
            if (line == "PRODUCTIVITY_READY") {
                ready = true;
            }
            else if (line == "PRODUCTIVITY_QUIT") {
                quit = true;
            }
            else if (line == "PRODUCTIVITY_QUIT_EXIT") {
                quitExit = true;
            }
            else if (!line.isEmpty()) {
                appendTail(line);
            }
        }
        if (lineBuffer.size() > 4096) {
            lineBuffer = lineBuffer.right(4096);
        }
    }

    QString failureReason(const QString& fallback) const
    {
        QString detail = QString::fromUtf8(tail).trimmed();
        if (!detail.isEmpty()) {
            const qsizetype lastNewline = detail.lastIndexOf('\n');
            if (lastNewline >= 0) {
                detail = detail.mid(lastNewline + 1);
            }
            return fallback + ": " + detail.trimmed();
        }
        return fallback;
    }

    void drain()
    {
        if (!process) {
            return;
        }
        processOutput(process->readAllStandardOutput());
    }

    bool closedNormally() const
    {
        return process &&
               process->exitStatus() == QProcess::NormalExit &&
               process->exitCode() == 0;
    }

    void stopChild()
    {
        if (!process) {
            return;
        }
        process->closeWriteChannel();
        if (process->state() != QProcess::NotRunning) {
            process->terminate();
            if (!process->waitForFinished(300)) {
                process->kill();
                process->waitForFinished(1000);
            }
        }
    }
};

int remainingMs(std::chrono::steady_clock::time_point deadline)
{
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
        return 0;
    }
    return static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
}

}  // namespace

MonitorProcesses::MonitorProcesses() = default;

MonitorProcesses::~MonitorProcesses()
{
    stop();
}

void MonitorProcesses::start(const QString& program,
                             const QStringList& baseArgs,
                             const QVector<MonitorChildSpec>& children,
                             FailureCallback onFailure,
                             QuitCallback onQuit)
{
    std::lock_guard<std::mutex> lock(m_LifecycleMutex);
    if (m_Thread.joinable()) {
        if (m_Running.load()) {
            return;
        }
        m_Thread.join();
    }
    if (children.isEmpty()) {
        return;
    }
    m_Stop.store(false);
    m_Running.store(true);
    m_Thread = std::thread(&MonitorProcesses::runWorker, this,
                           program, baseArgs, children, std::move(onFailure),
                           std::move(onQuit));
}

void MonitorProcesses::stop()
{
    std::lock_guard<std::mutex> lock(m_LifecycleMutex);
    m_Stop.store(true);
    if (m_Thread.joinable()) {
        m_Thread.join();
    }
    m_Running.store(false);
}

bool MonitorProcesses::isRunning() const
{
    return m_Running.load();
}

void MonitorProcesses::runWorker(QString program,
                                 QStringList baseArgs,
                                 QVector<MonitorChildSpec> children,
                                 FailureCallback onFailure,
                                 QuitCallback onQuit)
{
    auto reportFailure = [this, &onFailure](const MonitorChildSpec& spec,
                                            const QString& reason) {
        if (!m_Stop.load() && onFailure) {
            onFailure(spec.displayId, spec.displayName, reason);
        }
    };
    bool childQuitRequested = false;
    auto notifyQuit = [&](ActiveChild& child) {
        if (child.quitReported || (!child.quit && !child.quitExit)) {
            return;
        }
        child.quitReported = true;
        childQuitRequested = true;
        if (!m_Stop.load() && onQuit) {
            onQuit(child.quitExit);
        }
    };

    std::vector<std::unique_ptr<ActiveChild>> active;

    // Keep already-started children drained while another child is starting.
    auto pollActive = [&]() {
        for (auto it = active.begin(); it != active.end();) {
            if (m_Stop.load()) {
                return;
            }
            ActiveChild& prev = **it;
            if (prev.process->state() == QProcess::Running) {
                prev.process->waitForReadyRead(1);
            }
            prev.drain();
            notifyQuit(prev);
            if (prev.process->state() == QProcess::Running) {
                prev.process->waitForFinished(0);
            }
            if (prev.process->state() == QProcess::NotRunning) {
                prev.drain();
                notifyQuit(prev);
                if (!prev.quitReported && !prev.closedNormally()) {
                    const QString exitText = prev.process->exitStatus() == QProcess::CrashExit ?
                        QStringLiteral("Monitor process crashed") :
                        QStringLiteral("Monitor process exited with code %1")
                            .arg(prev.process->exitCode());
                    reportFailure(prev.spec, prev.failureReason(exitText));
                }
                it = active.erase(it);
            }
            else {
                ++it;
            }
        }
    };

    // Start each child one at a time. The host accepts one pending launch at
    // a time, so the next child waits for this one to report readiness.
    for (const MonitorChildSpec& spec : children) {
        if (m_Stop.load() || childQuitRequested) {
            break;
        }

        auto child = std::make_unique<ActiveChild>();
        child->spec = spec;
        child->process = std::make_unique<QProcess>();
        child->process->setProcessChannelMode(QProcess::MergedChannels);

        if (spec.childIndex > 0) {
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("MOONLIGHT_MONITOR_INDEX"),
                       QString::number(spec.childIndex));
            child->process->setProcessEnvironment(env);
        }

        QStringList args = baseArgs;
        args += spec.extraArgs;
        child->process->start(program, args);
        if (!child->process->waitForStarted(k_StartTimeoutMs)) {
            const QString reason = child->failureReason(
                QStringLiteral("Could not start: %1").arg(child->process->errorString()));
            child->stopChild();
            if (m_Stop.load()) {
                break;
            }
            reportFailure(spec, reason);
            continue;
        }

        QString failureText;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(k_ReadyTimeoutMs);
        while (!m_Stop.load() && !childQuitRequested) {
            pollActive();
            if (m_Stop.load() || childQuitRequested) {
                break;
            }
            if (child->process->state() == QProcess::Running) {
                child->process->waitForReadyRead(50);
            }
            child->drain();
            if (child->ready) {
                break;
            }
            if (child->quit || child->quitExit) {
                notifyQuit(*child);
                break;
            }
            if (child->process->state() == QProcess::Running) {
                child->process->waitForFinished(0);
            }
            if (child->process->state() == QProcess::NotRunning) {
                child->drain();
                if (!child->ready && !child->quitReported) {
                    if (child->closedNormally()) {
                        // Window closed before READY; treat as an intentional close.
                    }
                    else {
                        const QString exitText = QStringLiteral("Monitor process exited before it was ready");
                        failureText = child->failureReason(exitText);
                    }
                }
                break;
            }
            if (remainingMs(deadline) == 0) {
                failureText = child->failureReason(
                    QStringLiteral("Timed out waiting for PRODUCTIVITY_READY"));
                break;
            }
        }

        if (m_Stop.load()) {
            child->stopChild();
            break;
        }
        if (childQuitRequested) {
            child->stopChild();
            break;
        }
        if (!child->ready) {
            if (child->closedNormally() || child->quitReported) {
                child->stopChild();
                continue;
            }
            if (failureText.isEmpty()) {
                failureText = child->failureReason(
                    QStringLiteral("Monitor process did not become ready"));
            }
            child->stopChild();
            reportFailure(spec, failureText);
            continue;
        }
        active.push_back(std::move(child));
    }

    // Keep the started children and their stdin pipes alive. Reading merged
    // output prevents a chatty child from filling its pipe and blocking.
    while (!m_Stop.load() && !active.empty()) {
        for (auto it = active.begin(); it != active.end();) {
            if (m_Stop.load()) {
                break;
            }
            ActiveChild& child = **it;
            if (child.process->state() == QProcess::Running) {
                child.process->waitForReadyRead(20);
            }
            child.drain();
            notifyQuit(child);
            if (child.process->state() == QProcess::Running) {
                child.process->waitForFinished(0);
            }
            if (child.process->state() == QProcess::NotRunning) {
                child.drain();
                notifyQuit(child);
                if (!child.quitReported && !child.closedNormally()) {
                    const QString exitText = child.process->exitStatus() == QProcess::CrashExit ?
                        QStringLiteral("Monitor process crashed") :
                        QStringLiteral("Monitor process exited with code %1")
                            .arg(child.process->exitCode());
                    reportFailure(child.spec, child.failureReason(exitText));
                }
                it = active.erase(it);
            } else {
                ++it;
            }
        }
        if (!m_Stop.load() && !active.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    // Normal quit: closing stdin asks each child to exit. Kill any child that
    // ignores the close so the primary can always finish shutting down.
    for (auto& child : active) {
        if (child->process) {
            child->process->closeWriteChannel();
        }
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(k_StopGraceMs);
    while (remainingMs(deadline) > 0) {
        bool anyRunning = false;
        for (auto& child : active) {
            if (child->process && child->process->state() != QProcess::NotRunning) {
                child->process->waitForFinished(50);
            }
            if (child->process && child->process->state() != QProcess::NotRunning) {
                anyRunning = true;
            }
        }
        if (!anyRunning) {
            break;
        }
    }
    for (auto& child : active) {
        child->stopChild();
    }
    active.clear();
    m_Running.store(false);
}

namespace productivity {

namespace {
std::atomic<bool> g_StdinClosed{false};
std::once_flag g_StdinWatcherOnce;
std::mutex g_StdinHandlerMutex;
std::function<void()> g_StdinHandler;
}  // namespace

void setSecondaryStdinCloseHandler(std::function<void()> handler)
{
    std::lock_guard<std::mutex> lock(g_StdinHandlerMutex);
    g_StdinHandler = std::move(handler);
    if (g_StdinClosed.load() && g_StdinHandler) {
        g_StdinHandler();
    }
}

bool isSecondaryStdinClosed()
{
    return g_StdinClosed.load();
}

void startSecondaryStdinWatcher()
{
    std::call_once(g_StdinWatcherOnce, []() {
        std::thread([]() {
            char buffer[128];
            for (;;) {
                const size_t count = std::fread(buffer, 1, sizeof(buffer), stdin);
                if (count == 0) {
                    if (std::ferror(stdin) != 0 && errno == EINTR) {
                        std::clearerr(stdin);
                        continue;
                    }
                    break;
                }
            }
            g_StdinClosed.store(true);
            {
                std::lock_guard<std::mutex> lock(g_StdinHandlerMutex);
                if (g_StdinHandler) {
                    g_StdinHandler();
                }
            }
            if (QCoreApplication* app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(app, []() {
                    QCoreApplication::quit();
                }, Qt::QueuedConnection);
            }
        }).detach();
    });
}

}  // namespace productivity
