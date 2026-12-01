#pragma once

#include <cstdint>
#include <memory>

class ClipboardManager
{
public:
    ClipboardManager() = default;
    ~ClipboardManager();

    ClipboardManager(const ClipboardManager&) = delete;
    ClipboardManager& operator=(const ClipboardManager&) = delete;

    bool start();
    void stop();
    bool applyRemote(uint32_t formatId, uint64_t totalBytes, int fd);

    static void closeDescriptor(int fd);

private:
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
};
