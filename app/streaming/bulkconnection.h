#pragma once

#include "productivity/bulk_link.h"

#include <QObject>
#include <QSslCertificate>
#include <QString>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

class QThread;

class BulkConnection final : public QObject
{
public:
    struct ServicePorts
    {
        quint16 drive = 0;
        quint16 print = 0;
        quint16 mic = 0;

        bool any() const
        {
            return drive != 0 || print != 0 || mic != 0;
        }
    };

    struct Config
    {
        struct Timings
        {
            int reconnectDelaysMs[4] = {1000, 2000, 4000, 8000};
            int steadyReconnectDelayMs = 15000;
            int pingIntervalMs = 15000;
            int silenceTimeoutMs = 45000;
            int connectTimeoutMs = 15000;
            int watchdogIntervalMs = 1000;
        };

        QString hostName;
        quint16 httpsPort = 0;
        QSslCertificate serverCertificate;
        QByteArray token;
        ServicePorts services;
        bool clipboardEnabled = false;
        Timings timings;
    };

    struct Callbacks
    {
        std::function<void(uint32_t format, uint64_t total, int fd)> onClipboard;
        std::function<void(uint64_t serial, uint32_t format, uint64_t total,
                           int fd)> onSendAborted;
        std::function<void(uint64_t serial, std::uint32_t format,
                           std::vector<std::uint8_t>&& bytes)> onBufferAborted;
    };

    BulkConnection();
    ~BulkConnection() override;

    BulkConnection(const BulkConnection&) = delete;
    BulkConnection& operator=(const BulkConnection&) = delete;

    void start(const Config& config, Callbacks callbacks);
    void stop();
    bool isUp() const;

    // False leaves ownership with the caller. True transfers ownership to the
    // worker, which later finishes it or returns it through an abort callback.
    bool sendClipboard(uint64_t serial, uint32_t format, uint64_t total, int fd);
    bool sendClipboardBuffer(uint64_t serial, std::uint32_t format,
                             std::vector<std::uint8_t> bytes);

private:
    class Worker;
    struct QueuedSend
    {
        uint64_t serial = 0;
        std::uint32_t format = 0;
        std::uint64_t total = 0;
        int fd = -1;
        std::unique_ptr<productivity::bulk::ByteSource> source;
    };

    std::atomic<bool> m_Up{false};
    std::atomic<bool> m_Stopping{false};
    QThread* m_Thread = nullptr;
    Worker* m_Worker = nullptr;
    std::mutex m_PendingMutex;
    std::deque<QueuedSend> m_Pending;
};
