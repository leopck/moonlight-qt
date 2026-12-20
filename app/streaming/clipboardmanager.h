#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

class ClipboardManager
{
public:
    ClipboardManager();
    ~ClipboardManager();

    ClipboardManager(const ClipboardManager&) = delete;
    ClipboardManager& operator=(const ClipboardManager&) = delete;

    bool start();
    std::string lastStartError() const;
    void stop();
    bool applyRemote(uint32_t formatId, uint64_t totalBytes, int fd);
    bool applyRemoteBuffer(std::uint32_t format, const void* data, std::size_t length);

    static void closeDescriptor(int fd);

private:
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
    mutable std::mutex m_StartErrorMutex;
    const char* m_StartErrorStage = nullptr;
    std::uint32_t m_StartErrorCode = 0;
};
