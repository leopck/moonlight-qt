#include "clipboardmanager.h"

#ifdef _WIN32
#include "productivity/clipboard.h"
#include <Limelight.h>
#include <io.h>
#include <new>
#include <utility>
#include <vector>
#else
#include <unistd.h>
#endif
#include "SDL_compat.h"

struct ClipboardManager::Impl
{
#ifdef _WIN32
    productivity::clipboard::Manager manager;
#endif
};

ClipboardManager::ClipboardManager()
{
}

ClipboardManager::~ClipboardManager()
{
    stop();
}

bool ClipboardManager::start()
{
#ifdef _WIN32
    if (m_Impl) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_StartErrorMutex);
        m_StartErrorStage = nullptr;
        m_StartErrorCode = 0;
    }

    auto impl = std::make_unique<Impl>();
    if (!impl->manager.start([](uint32_t formatId, uint64_t totalBytes, int fd) {
            int result = LiSendClipboardData(formatId, totalBytes, fd);
            if (result != 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Native clipboard transfer could not be queued: %d", result);
            }
        }, {}, [this](const char* stage, uint32_t nativeError) {
            {
                // The worker supplies a static stage label, even if start() fails.
                std::lock_guard<std::mutex> lock(m_StartErrorMutex);
                m_StartErrorStage = stage;
                m_StartErrorCode = nativeError;
            }
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Native clipboard startup failed at %s (native error %u)",
                         stage, nativeError);
        }, [](std::uint32_t format, std::vector<std::uint8_t>&& bytes) {
            const int result = LiSendClipboardBuffer(format, bytes.data(), bytes.size());
            if (result != 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Native clipboard buffer could not be queued: %d", result);
            }
            return result == 0;
        })) {
        return false;
    }

    m_Impl = std::move(impl);
    return true;
#else
    return false;
#endif
}

std::string ClipboardManager::lastStartError() const
{
    std::lock_guard<std::mutex> lock(m_StartErrorMutex);
    if (!m_StartErrorStage) {
        return {};
    }

    std::string error(m_StartErrorStage);
    if (m_StartErrorCode != 0) {
        error += error == "ole-initialize" ? " (HRESULT " : " (Win32 error ";
        error += std::to_string(m_StartErrorCode) + ")";
    }
    return error;
}

void ClipboardManager::stop()
{
#ifdef _WIN32
    if (m_Impl) {
        m_Impl->manager.stop();
        const auto stats = m_Impl->manager.telemetry();
        if (stats.captureCount > 0 || stats.applyCount > 0) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Native clipboard: captures=%llu (ram=%llu disk=%llu), "
                        "applies=%llu (ram=%llu disk=%llu), sent=%lluB, recv=%lluB, "
                        "lastCapture=%lluus, lastApply=%lluus",
                        static_cast<unsigned long long>(stats.captureCount),
                        static_cast<unsigned long long>(stats.inMemoryCaptures),
                        static_cast<unsigned long long>(stats.diskCaptures),
                        static_cast<unsigned long long>(stats.applyCount),
                        static_cast<unsigned long long>(stats.inMemoryApplies),
                        static_cast<unsigned long long>(stats.diskApplies),
                        static_cast<unsigned long long>(stats.bytesSent),
                        static_cast<unsigned long long>(stats.bytesReceived),
                        static_cast<unsigned long long>(stats.lastCaptureUs),
                        static_cast<unsigned long long>(stats.lastApplyUs));
        }
    }
#endif
    m_Impl.reset();
}

bool ClipboardManager::applyRemote(uint32_t formatId, uint64_t totalBytes, int fd)
{
#ifdef _WIN32
    if (m_Impl) {
        return m_Impl->manager.applyRemote(formatId, totalBytes, fd);
    }
#else
    (void)formatId;
    (void)totalBytes;
#endif
    closeDescriptor(fd);
    return false;
}

bool ClipboardManager::applyRemoteBuffer(std::uint32_t format, const void* data, std::size_t length)
{
#ifdef _WIN32
    if (!m_Impl || format != productivity::clipboard::kSnapshotFormatId ||
            !data || length == 0 || length > productivity::clipboard::kInMemoryStagingMaxBytes) {
        return false;
    }

    // The transport releases data when the receive callback returns.
    try {
        const auto* first = static_cast<const std::uint8_t*>(data);
        std::vector<std::uint8_t> bytes(first, first + length);
        return m_Impl->manager.applyRemoteBuffer(format, std::move(bytes));
    }
    catch (const std::bad_alloc&) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Not enough memory for the clipboard snapshot");
        return false;
    }
#else
    (void)format;
    (void)data;
    (void)length;
    return false;
#endif
}

void ClipboardManager::closeDescriptor(int fd)
{
    if (fd >= 0) {
#ifdef _WIN32
        _close(fd);
#else
        close(fd);
#endif
    }
}
