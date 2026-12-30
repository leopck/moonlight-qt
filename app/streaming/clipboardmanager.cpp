#include "clipboardmanager.h"
#include "bulkconnection.h"

#ifdef Q_OS_WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>

#include <algorithm>

#include "productivity/clipboard.h"
#include <Limelight.h>
#include <QDir>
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

bool ClipboardManager::start(bool allowExtendedFormats, BulkConnection* bulkConnection)
{
    m_BulkConnection = bulkConnection;
#ifdef Q_OS_WIN32
    if (m_Impl) {
        return false;
    }

    m_Paused.store(false, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lock(m_StartErrorMutex);
        m_StartErrorStage = nullptr;
        m_StartErrorCode = 0;
    }

    auto impl = std::make_unique<Impl>();
    if (!impl->manager.start([this](uint32_t formatId, uint64_t totalBytes, int fd) {
            if (m_Paused.load(std::memory_order_relaxed)) {
                ClipboardManager::closeDescriptor(fd);
                return;
            }

            const std::uint64_t serial = m_NewestCopy.fetch_add(1) + 1;
            if (m_BulkConnection &&
                    m_BulkConnection->sendClipboard(serial, formatId, totalBytes, fd)) {
                return;
            }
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
        }, [this](std::uint32_t format, std::vector<std::uint8_t>&& bytes) {
            if (m_Paused.load(std::memory_order_relaxed)) {
                return false;
            }

            const std::uint64_t serial = m_NewestCopy.fetch_add(1) + 1;
            if (m_BulkConnection &&
                    m_BulkConnection->sendClipboardBuffer(serial, format, std::move(bytes))) {
                return true;
            }
            const int result = LiSendClipboardBuffer(format, bytes.data(), bytes.size());
            if (result != 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Native clipboard buffer could not be queued: %d", result);
            }
            return result == 0;
        }, productivity::clipboard::StartOptions{allowExtendedFormats, true, true})) {
        return false;
    }

    m_Impl = std::move(impl);
    return true;
#else
    (void)allowExtendedFormats;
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
#ifdef Q_OS_WIN32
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
    m_BulkConnection = nullptr;
    m_Paused.store(false, std::memory_order_relaxed);
}

void ClipboardManager::setPaused(bool paused)
{
    m_Paused.store(paused, std::memory_order_relaxed);
}

bool ClipboardManager::isPaused() const
{
    return m_Paused.load(std::memory_order_relaxed);
}

bool ClipboardManager::sendDroppedPaths(const QStringList& paths)
{
#ifdef Q_OS_WIN32
    if (paths.isEmpty() || isPaused()) {
        return false;
    }

    std::vector<wchar_t> payload;
    for (const QString& path : paths) {
        if (path.isEmpty()) {
            continue;
        }

        const QString nativePath = QDir::toNativeSeparators(path);
        const auto oldSize = payload.size();
        payload.resize(oldSize + static_cast<std::size_t>(nativePath.size()) + 1);
        nativePath.toWCharArray(payload.data() + oldSize);
        payload.back() = L'\0';
    }

    if (payload.empty()) {
        return false;
    }

    // CF_HDROP uses a double-null-terminated UTF-16 path list.
    payload.push_back(L'\0');
    const SIZE_T byteCount = sizeof(DROPFILES) + payload.size() * sizeof(wchar_t);
    HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE, byteCount);
    if (global == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Could not allocate CF_HDROP data");
        return false;
    }

    auto* dropFiles = static_cast<DROPFILES*>(GlobalLock(global));
    if (dropFiles == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Could not lock CF_HDROP data (Win32 error %lu)", GetLastError());
        GlobalFree(global);
        return false;
    }

    *dropFiles = DROPFILES{};
    dropFiles->pFiles = sizeof(DROPFILES);
    dropFiles->fWide = TRUE;
    std::copy(payload.begin(), payload.end(), reinterpret_cast<wchar_t*>(dropFiles + 1));
    GlobalUnlock(global);

    if (!OpenClipboard(nullptr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Could not open the clipboard for dropped paths (Win32 error %lu)", GetLastError());
        GlobalFree(global);
        return false;
    }

    bool success = false;
    if (EmptyClipboard()) {
        success = SetClipboardData(CF_HDROP, global) != nullptr;
        if (!success) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Could not publish dropped paths (Win32 error %lu)", GetLastError());
        }
    }
    else {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Could not empty the clipboard for dropped paths (Win32 error %lu)", GetLastError());
    }
    CloseClipboard();

    if (!success) {
        GlobalFree(global);
    }
    return success;
#else
    (void)paths;
    return false;
#endif
}

bool ClipboardManager::applyRemote(uint32_t formatId, uint64_t totalBytes, int fd)
{
#ifdef Q_OS_WIN32
    if (m_Impl && !isPaused()) {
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
#ifdef Q_OS_WIN32
    if (!m_Impl || isPaused() || format != productivity::clipboard::kSnapshotFormatId ||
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

void ClipboardManager::retryBulkSend(std::uint64_t serial, std::uint32_t format,
                                     std::uint64_t total, int fd)
{
#ifdef Q_OS_WIN32
    if (serial != m_NewestCopy.load(std::memory_order_acquire) || isPaused()) {
        closeDescriptor(fd);
        return;
    }

    if (_lseeki64(fd, 0, SEEK_SET) != 0) {
        closeDescriptor(fd);
        return;
    }

    const int result = LiSendClipboardData(format, total, fd);
    if (result != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Bulk clipboard fallback could not be queued: %d", result);
    }
#else
    (void)serial;
    (void)format;
    (void)total;
    closeDescriptor(fd);
#endif
}

void ClipboardManager::retryBulkBuffer(std::uint64_t serial, std::uint32_t format,
                                       std::vector<std::uint8_t>&& bytes)
{
#ifdef Q_OS_WIN32
    if (serial != m_NewestCopy.load(std::memory_order_acquire) || isPaused()) {
        return;
    }
    const int result = LiSendClipboardBuffer(format, bytes.data(), bytes.size());
    if (result != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Bulk clipboard buffer fallback could not be queued: %d", result);
    }
#else
    (void)serial;
    (void)format;
    (void)bytes;
#endif
}

void ClipboardManager::closeDescriptor(int fd)
{
    if (fd >= 0) {
#ifdef Q_OS_WIN32
        _close(fd);
#else
        close(fd);
#endif
    }
}
