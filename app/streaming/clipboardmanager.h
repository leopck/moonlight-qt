#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <QStringList>

class BulkConnection;

class ClipboardManager
{
public:
    ClipboardManager();
    ~ClipboardManager();

    ClipboardManager(const ClipboardManager&) = delete;
    ClipboardManager& operator=(const ClipboardManager&) = delete;

    bool start(bool allowExtendedFormats = true, BulkConnection* bulkConnection = nullptr);
    std::string lastStartError() const;
    void stop();
    void setPaused(bool paused);
    bool isPaused() const;
    bool sendDroppedPaths(const QStringList& paths);
    bool applyRemote(uint32_t formatId, uint64_t totalBytes, int fd);
    bool applyRemoteBuffer(std::uint32_t format, const void* data, std::size_t length);
    void retryBulkSend(std::uint64_t serial, std::uint32_t format,
                       std::uint64_t total, int fd);
    void retryBulkBuffer(std::uint64_t serial, std::uint32_t format,
                         std::vector<std::uint8_t>&& bytes);

    static void closeDescriptor(int fd);

private:
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
    BulkConnection* m_BulkConnection = nullptr;
    std::atomic<std::uint64_t> m_NewestCopy{0};
    std::atomic<bool> m_Paused{false};
    mutable std::mutex m_StartErrorMutex;
    const char* m_StartErrorStage = nullptr;
    std::uint32_t m_StartErrorCode = 0;
};
