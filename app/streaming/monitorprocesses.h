#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>

struct MonitorChildSpec {
    QString displayId;      // Exact host selector passed to --display.
    QString displayName;    // Friendly name shown in failure status.
    QStringList extraArgs;  // Arguments appended after the shared base args.
    int childIndex = 0;     // 1-based monitor index used for reconnect stagger.
};

// Starts one child Moonlight process per extra host monitor, sequentially,
// waiting for PRODUCTIVITY_READY from each child before starting the next.
// The thread uses QProcess wait calls, so it works while the primary SDL
// event loop is blocking the Qt event loop.
class MonitorProcesses
{
public:
    using FailureCallback = std::function<void(const QString& displayId,
                                               const QString& displayName,
                                               const QString& reason)>;
    using QuitCallback = std::function<void(bool quitAndExit)>;

    MonitorProcesses();
    ~MonitorProcesses();

    MonitorProcesses(const MonitorProcesses&) = delete;
    MonitorProcesses& operator=(const MonitorProcesses&) = delete;

    void start(const QString& program,
               const QStringList& baseArgs,
               const QVector<MonitorChildSpec>& children,
               FailureCallback onFailure,
               QuitCallback onQuit);
    void stop();
    bool isRunning() const;

private:
    void runWorker(QString program,
                   QStringList baseArgs,
                   QVector<MonitorChildSpec> children,
                   FailureCallback onFailure,
                   QuitCallback onQuit);

    std::thread m_Thread;
    std::atomic<bool> m_Stop{false};
    std::atomic<bool> m_Running{false};
    std::mutex m_LifecycleMutex;
};

namespace productivity {

// Secondary processes exit when their stdin pipe closes. The primary closes
// the pipe on a normal quit; the OS closes it if the primary crashes.
void startSecondaryStdinWatcher();
bool isSecondaryStdinClosed();
void setSecondaryStdinCloseHandler(std::function<void()> handler);

}  // namespace productivity
