#include "clipboardmanager.h"

#ifdef _WIN32
#include "productivity/clipboard.h"
#include <Limelight.h>
#include <io.h>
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

    auto impl = std::make_unique<Impl>();
    if (!impl->manager.start([](uint32_t formatId, uint64_t totalBytes, int fd) {
            int result = LiSendClipboardData(formatId, totalBytes, fd);
            if (result != 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Native clipboard transfer could not be queued: %d", result);
            }
        }, {}, [](const char* stage, uint32_t nativeError) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Native clipboard startup failed at %s (native error %u)",
                         stage, nativeError);
        })) {
        return false;
    }

    m_Impl = std::move(impl);
    return true;
#else
    return false;
#endif
}

void ClipboardManager::stop()
{
#ifdef _WIN32
    if (m_Impl) {
        m_Impl->manager.stop();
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
#endif
    closeDescriptor(fd);
    return false;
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
