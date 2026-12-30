#include "session.h"
#include "settings/streamingpreferences.h"
#include "streaming/streamutils.h"
#include "streaming/monitorprocesses.h"
#include "clipboardmanager.h"
#include "backend/richpresencemanager.h"

#include <Limelight.h>
#include "SDL_compat.h"
#include "utils.h"

#ifdef HAVE_FFMPEG
#include "video/ffmpeg.h"
#endif

#ifdef HAVE_SLVIDEO
#include "video/slvid.h"
#endif

#ifdef Q_OS_WIN32
// Scaling the icon down on Win32 looks dreadful, so render at lower res
#define ICON_SIZE 32
#else
#define ICON_SIZE 64
#endif

#define SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER 100
#define SDL_CODE_GAMECONTROLLER_RUMBLE 101
#define SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS 102
#define SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE 103
#define SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED 104
#define SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS 105
#define SDL_CODE_CONNECTION_TERMINATED 106
#define SDL_CODE_MONITOR_FAILED 107
#define SDL_CODE_CHILD_QUIT 108
#define SDL_CODE_CONNECTION_STATUS 120

#include <chrono>

#include <openssl/rand.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QReadLocker>
#include <QRunnable>
#include <QThread>
#include <QThreadPool>
#include <QSvgRenderer>
#include <QPainter>
#include <QImage>
#include <QGuiApplication>
#include <QCursor>
#include <QScreen>

#include <algorithm>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <utility>

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
#include <QQuickOpenGLUtils>
#endif

#define CONN_TEST_SERVER "qt.conntest.moonlight-stream.org"

CONNECTION_LISTENER_CALLBACKS Session::k_ConnCallbacks = {
    Session::clStageStarting,
    nullptr,
    Session::clStageFailed,
    nullptr,
    Session::clConnectionTerminated,
    Session::clRumble,
    Session::clConnectionStatusUpdate,
    Session::clSetHdrMode,
    Session::clRumbleTriggers,
    Session::clSetMotionEventState,
    Session::clSetControllerLED,
    Session::clSetAdaptiveTriggers,
    Session::clClipboardReceived,
#ifdef Q_OS_WIN32
    Session::clClipboardBufferReceived
#else
    nullptr
#endif
};

Session* Session::s_ActiveSession;
QSemaphore Session::s_ActiveSessionSemaphore(1);

struct MonitorFailurePayload {
    QString displayId;
    QString displayName;
    QString reason;
};

struct ChildQuitPayload {
    bool quitAndExit;
};

static int arInitSecondary(int, const POPUS_MULTISTREAM_CONFIGURATION, void*, int)
{
    return 0;
}

static void arCleanupSecondary()
{
}

static void arDecodeAndPlaySampleSecondary(char*, int)
{
}

static void drainPendingSessionEvents()
{
    SDL_Event event;
    while (SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_USEREVENT, SDL_USEREVENT) > 0) {
        if (event.user.code == SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS) {
            SDL_free(event.user.data2);
        }
        else if (event.user.code == SDL_CODE_MONITOR_FAILED) {
            delete static_cast<MonitorFailurePayload*>(event.user.data1);
        }
        else if (event.user.code == SDL_CODE_CHILD_QUIT) {
            delete static_cast<ChildQuitPayload*>(event.user.data1);
        }
    }

    SDL_FlushEvent(SDL_QUIT);
    SDL_FlushEvent(SDL_RENDER_DEVICE_RESET);
    // SDL_FINGERUP lies between SDL_FINGERDOWN and SDL_FINGERMOTION in SDL_EventType
    SDL_FlushEvents(SDL_FINGERDOWN, SDL_FINGERMOTION);
}

void Session::clStageStarting(int stage)
{
    // We know this is called on the same thread as LiStartConnection()
    // which happens to be the main thread, so it's cool to interact
    // with the GUI in these callbacks.
    emit s_ActiveSession->stageStarting(QString::fromLocal8Bit(LiGetStageName(stage)));
}

void Session::clStageFailed(int stage, int errorCode)
{
    if (s_ActiveSession->m_Reconnecting) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Reconnection failed at %s: %d",
                    LiGetStageName(stage), errorCode);
        return;
    }

    if (s_ActiveSession->m_IsSecondary) {
        // Secondary sessions have no visible error dialog; the primary reports
        // which monitor failed.
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Secondary session failed at %s: %d",
                     LiGetStageName(stage), errorCode);
        return;
    }

    // Perform the port test now, while we're on the async connection thread and not blocking the UI.
    unsigned int portFlags = LiGetPortFlagsFromStage(stage);
    if (s_ActiveSession->m_Preferences->detectNetworkBlocking && portFlags != 0) {
        s_ActiveSession->m_PortTestResults = LiTestClientConnectivity(CONN_TEST_SERVER, 443, portFlags);
    }

    char failingPorts[128];
    LiStringifyPortFlags(portFlags, ", ", failingPorts, sizeof(failingPorts));
    emit s_ActiveSession->stageFailed(QString::fromLocal8Bit(LiGetStageName(stage)), errorCode, QString(failingPorts));
}

void Session::clConnectionTerminated(int errorCode)
{
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Connection terminated: %d",
                 errorCode);

    // Dispatch termination handling onto the main thread so it is serialized
    // with session teardown and never dereferences s_ActiveSession off-thread.
    SDL_Event event = {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_CONNECTION_TERMINATED;
    event.user.data1 = reinterpret_cast<void*>(static_cast<intptr_t>(errorCode));
    SDL_PushEvent(&event);
}

void Session::handleConnectionTerminated(int errorCode)
{
    m_TerminationErrorCode = errorCode;

    // Display the termination dialog if this was not intended
    switch (errorCode) {
    case ML_ERROR_GRACEFUL_TERMINATION:
        break;

    case ML_ERROR_NO_VIDEO_TRAFFIC:
    {
        m_UnexpectedTermination = true;

        unsigned int portFlags = LiGetPortFlagsFromTerminationErrorCode(errorCode);
        char ports[128];
        SDL_assert(portFlags != 0);
        LiStringifyPortFlags(portFlags, ", ", ports, sizeof(ports));
        reportLaunchError(tr("No video received from host.") + "\n\n" +
                                tr("Check your firewall and port forwarding rules for port(s): %1").arg(ports));
        break;
    }

    case ML_ERROR_NO_VIDEO_FRAME:
        m_UnexpectedTermination = true;
        reportLaunchError(tr("Your network connection isn't performing well. Reduce your video bitrate setting or try a faster connection."));
        break;

    case ML_ERROR_PROTECTED_CONTENT:
    case ML_ERROR_UNEXPECTED_EARLY_TERMINATION:
        m_UnexpectedTermination = true;
        reportLaunchError(tr("Something went wrong on your host PC when starting the stream.") + "\n\n" +
                                tr("Make sure you don't have any DRM-protected content open on your host PC. You can also try restarting your host PC."));
        break;

    case ML_ERROR_FRAME_CONVERSION:
        m_UnexpectedTermination = true;
        reportLaunchError(tr("The host PC reported a fatal video encoding error.") + "\n\n" +
                                tr("Try disabling HDR mode, changing the streaming resolution, or changing your host PC's display resolution."));
        break;

    default:
        m_UnexpectedTermination = true;

        // We'll assume large errors are hex values
        bool hexError = errorCode < -1000 || errorCode > 1000;
        reportLaunchError(tr("Connection terminated") + "\n\n" +
                                tr("Error code: %1").arg(hexError ? QString::asprintf("%08x", (unsigned int)errorCode) :
                                                                    QString::number(errorCode)));
        break;
    }
}

void Session::clRumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event rumbleEvent = {};
    rumbleEvent.type = SDL_USEREVENT;
    rumbleEvent.user.code = SDL_CODE_GAMECONTROLLER_RUMBLE;
    rumbleEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    rumbleEvent.user.data2 = (void*)(uintptr_t)(((uint32_t)lowFreqMotor << 16) | highFreqMotor);
    SDL_PushEvent(&rumbleEvent);
}

void Session::clConnectionStatusUpdate(int connectionStatus)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Connection status update: %d",
                connectionStatus);

    if (!s_ActiveSession->m_Preferences->connectionWarnings) {
        return;
    }

    // Keep all updates to the shared status overlay on the SDL thread.
    SDL_Event event = {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_CONNECTION_STATUS;
    event.user.data1 = reinterpret_cast<void*>(static_cast<intptr_t>(connectionStatus));
    SDL_PushEvent(&event);
}

void Session::clSetHdrMode(bool enabled)
{
    // If we're in the process of recreating our decoder when we get
    // this callback, we'll drop it. The main thread will make the
    // callback when it finishes creating the new decoder.
    if (SDL_TryLockMutex(s_ActiveSession->m_DecoderLock) == 0) {
        IVideoDecoder* decoder = s_ActiveSession->m_VideoDecoder;
        if (decoder != nullptr) {
            decoder->setHdrMode(enabled);
        }
        SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
    }
}

void Session::clRumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event rumbleEvent = {};
    rumbleEvent.type = SDL_USEREVENT;
    rumbleEvent.user.code = SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS;
    rumbleEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    rumbleEvent.user.data2 = (void*)(uintptr_t)(((uint32_t)leftTrigger << 16) | rightTrigger);
    SDL_PushEvent(&rumbleEvent);
}

void Session::clSetMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setMotionEventStateEvent = {};
    setMotionEventStateEvent.type = SDL_USEREVENT;
    setMotionEventStateEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE;
    setMotionEventStateEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    setMotionEventStateEvent.user.data2 = (void*)(uintptr_t)((motionType << 16) | reportRateHz);
    SDL_PushEvent(&setMotionEventStateEvent);
}

void Session::clSetControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setControllerLEDEvent = {};
    setControllerLEDEvent.type = SDL_USEREVENT;
    setControllerLEDEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED;
    setControllerLEDEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    setControllerLEDEvent.user.data2 = (void*)(uintptr_t)(r << 16 | g << 8 | b);
    SDL_PushEvent(&setControllerLEDEvent);
}

void Session::clSetAdaptiveTriggers(uint16_t controllerNumber, uint8_t eventFlags, uint8_t typeLeft, uint8_t typeRight, uint8_t *left, uint8_t *right){
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setControllerLEDEvent = {};
    setControllerLEDEvent.type = SDL_USEREVENT;
    setControllerLEDEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS;
    setControllerLEDEvent.user.data1 = (void*)(uintptr_t)controllerNumber;

    // Based on the following SDL code:
    // https://github.com/libsdl-org/SDL/blob/120c76c84bbce4c1bfed4e9eb74e10678bd83120/test/testgamecontroller.c#L286-L307
    DualSenseOutputReport *state = (DualSenseOutputReport *) SDL_malloc(sizeof(DualSenseOutputReport));
    if (state == nullptr) {
        return;
    }
    SDL_zero(*state);
    state->validFlag0 = (eventFlags & DS_EFFECT_RIGHT_TRIGGER) | (eventFlags & DS_EFFECT_LEFT_TRIGGER);
    state->rightTriggerEffectType = typeRight;
    SDL_memcpy(state->rightTriggerEffect, right, sizeof(state->rightTriggerEffect));
    state->leftTriggerEffectType = typeLeft;
    SDL_memcpy(state->leftTriggerEffect, left, sizeof(state->leftTriggerEffect));

    setControllerLEDEvent.user.data2 = (void *) state;
    if (SDL_PushEvent(&setControllerLEDEvent) <= 0) {
        SDL_free(state);
    }
}

void Session::clClipboardReceived(uint32_t formatId, uint64_t totalBytes, int fd)
{
    Session* session = s_ActiveSession;
    if (session != nullptr) {
        std::lock_guard<std::mutex> lock(session->m_ClipboardMutex);
        if (session->m_ClipboardManager) {
            // applyRemote() takes ownership of fd on every path.
            session->m_ClipboardManager->applyRemote(formatId, totalBytes, fd);
            return;
        }
    }

    ClipboardManager::closeDescriptor(fd);
}

#ifdef Q_OS_WIN32
void Session::clClipboardBufferReceived(uint32_t format, const void* data, size_t length)
{
    Session* session = s_ActiveSession;
    if (session != nullptr) {
        std::lock_guard<std::mutex> lock(session->m_ClipboardMutex);
        if (session->m_ClipboardManager) {
            session->m_ClipboardManager->applyRemoteBuffer(format, data, length);
        }
    }
}
#endif

void Session::startBulkConnection(const NvAddress& address, uint16_t httpsPort,
                                   const QSslCertificate& serverCertificate,
                                   const QByteArray& token, bool clipboardEnabled)
{
    m_BulkConnection.reset();
    if (m_IsSecondary) {
        return;
    }

    BulkConnection::Config config;
    config.hostName = address.address();
    config.httpsPort = httpsPort;
    config.serverCertificate = serverCertificate;
    config.token = token;
    config.clipboardEnabled = clipboardEnabled;
    const QStringList entries = m_Preferences->cliServices.split(';', Qt::SkipEmptyParts);
    for (const QString& entry : entries) {
        const QStringList pair = entry.split('=');
        const quint16 port = pair.at(1).toUShort();
        if (pair.at(0) == "drive") {
            config.services.drive = port;
        }
        else if (pair.at(0) == "print") {
            config.services.print = port;
        }
        else {
            config.services.mic = port;
        }
    }
    if (!clipboardEnabled && !config.services.any()) {
        return;
    }
    if (token.size() != 64) {
        const auto reportUnavailable = [](const char* name) {
            std::printf("PRODUCTIVITY_SERVICE %s unavailable host unsupported\n", name);
        };
        if (config.services.drive != 0) {
            reportUnavailable("drive");
        }
        if (config.services.print != 0) {
            reportUnavailable("print");
        }
        if (config.services.mic != 0) {
            reportUnavailable("mic");
        }
        std::fflush(stdout);
        return;
    }

    BulkConnection::Callbacks callbacks;
    callbacks.onClipboard = [this](std::uint32_t format, std::uint64_t total, int fd) {
        std::lock_guard<std::mutex> lock(m_ClipboardMutex);
        if (m_ClipboardManager) {
            m_ClipboardManager->applyRemote(format, total, fd);
        }
        else {
            ClipboardManager::closeDescriptor(fd);
        }
    };
    callbacks.onSendAborted = [this](std::uint64_t serial, std::uint32_t format,
                                     std::uint64_t total, int fd) {
        std::lock_guard<std::mutex> lock(m_ClipboardMutex);
        if (m_ClipboardManager) {
            m_ClipboardManager->retryBulkSend(serial, format, total, fd);
        }
        else {
            ClipboardManager::closeDescriptor(fd);
        }
    };
    callbacks.onBufferAborted = [this](std::uint64_t serial, std::uint32_t format,
                                       std::vector<std::uint8_t>&& bytes) {
        std::lock_guard<std::mutex> lock(m_ClipboardMutex);
        if (m_ClipboardManager) {
            m_ClipboardManager->retryBulkBuffer(serial, format, std::move(bytes));
        }
    };
    m_BulkConnection = std::make_unique<BulkConnection>();
    m_BulkConnection->start(config, std::move(callbacks));
}

void Session::stopClipboardManager()
{
    // Stop sends while BulkConnection remains alive for native captures.
    if (m_BulkConnection) {
        m_BulkConnection->stop();
    }
    SDL_EventState(SDL_DROPFILE, SDL_DISABLE);

    // A receive callback must finish before the wrapper destroys the native
    // worker that it is calling into.
    {
        std::lock_guard<std::mutex> lock(m_ClipboardMutex);
        m_ClipboardManager.reset();
    }
    m_BulkConnection.reset();
    m_ExtendedClipboardActive = false;
    m_ClipboardPaused = false;
}


bool Session::chooseDecoder(StreamingPreferences::VideoDecoderSelection vds,
                            StreamingPreferences::RendererSelection renderer,
                            SDL_Window* window, int videoFormat, int width, int height,
                            int frameRate, bool enableVsync, bool enableFramePacing, bool testOnly, IVideoDecoder*& chosenDecoder)
{
    DECODER_PARAMETERS params;

    // We should never have vsync enabled for test-mode.
    // It introduces unnecessary delay for renderers that may
    // block while waiting for a backbuffer swap.
    SDL_assert(!enableVsync || !testOnly);

    params.width = width;
    params.height = height;
    params.frameRate = frameRate;
    params.videoFormat = videoFormat;
    params.window = window;
    params.enableVsync = enableVsync;
    params.enableFramePacing = enableFramePacing;
    params.testOnly = testOnly;
    params.vds = vds;
    params.renderer = renderer;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "V-sync %s",
                enableVsync ? "enabled" : "disabled");

#ifdef HAVE_SLVIDEO
    chosenDecoder = new SLVideoDecoder(testOnly);
    if (chosenDecoder->initialize(&params)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "SLVideo video decoder chosen");
        return true;
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to load SLVideo decoder");
        delete chosenDecoder;
        chosenDecoder = nullptr;
    }
#endif

#ifdef HAVE_FFMPEG
    chosenDecoder = new FFmpegVideoDecoder(testOnly);
    if (chosenDecoder->initialize(&params)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "FFmpeg-based video decoder chosen");
        return true;
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to load FFmpeg decoder");
        delete chosenDecoder;
        chosenDecoder = nullptr;
    }
#endif

#if !defined(HAVE_FFMPEG) && !defined(HAVE_SLVIDEO)
#error No video decoding libraries available!
#endif

    // If we reach this, we didn't initialize any decoders successfully
    return false;
}

int Session::drSetup(int videoFormat, int width, int height, int frameRate, void *, int)
{
    s_ActiveSession->m_ActiveVideoFormat = videoFormat;
    s_ActiveSession->m_ActiveVideoWidth = width;
    s_ActiveSession->m_ActiveVideoHeight = height;
    s_ActiveSession->m_ActiveVideoFrameRate = frameRate;

    // Defer decoder setup until we've started streaming so we
    // don't have to hide and show the SDL window (which seems to
    // cause pointer hiding to break on Windows).

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Video stream is %dx%dx%d (format 0x%x)",
                width, height, frameRate, videoFormat);

    return 0;
}

int Session::drSubmitDecodeUnit(PDECODE_UNIT du)
{
    // Use a lock since we'll be yanking this decoder out
    // from underneath the session when we initiate destruction.
    // We need to destroy the decoder on the main thread to satisfy
    // some API constraints (like DXVA2). If we can't acquire it,
    // that means the decoder is about to be destroyed, so we can
    // safely return DR_OK and wait for the IDR frame request by
    // the decoder reinitialization code.

    if (SDL_TryLockMutex(s_ActiveSession->m_DecoderLock) == 0) {
        IVideoDecoder* decoder = s_ActiveSession->m_VideoDecoder;
        if (decoder != nullptr) {
            int ret = decoder->submitDecodeUnit(du);
            SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
            return ret;
        }
        else {
            SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
            return DR_OK;
        }
    }
    else {
        // Decoder is going away. Ignore anything coming in until
        // the lock is released.
        return DR_OK;
    }
}

void Session::getDecoderInfo(SDL_Window* window,
                             bool& isHardwareAccelerated, bool& isFullScreenOnly,
                             bool& isHdrSupported, QSize& maxResolution)
{
    IVideoDecoder* decoder;

    // Since AV1 support on the host side is in its infancy, let's not consider
    // _only_ a working AV1 decoder to be acceptable and still show the warning
    // dialog indicating lack of hardware decoding support.

    // Try an HEVC Main10 decoder first to see if we have HDR support
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_H265_MAIN10, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        isHdrSupported = decoder->isHdrSupported();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }

    // Try an AV1 Main10 decoder next to see if we have HDR support
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_AV1_MAIN10, 1920, 1080, 60,
                      false, false, true, decoder)) {
        // If we've got a working AV1 Main 10-bit decoder, we'll enable the HDR checkbox
        // but we will still continue probing to get other attributes for HEVC or H.264
        // decoders. See the AV1 comment at the top of the function for more info.
        isHdrSupported = decoder->isHdrSupported();
        delete decoder;
    }
    else {
        // If we found no hardware decoders with HDR, check for a renderer
        // that supports HDR rendering with software decoded frames.
        if (chooseDecoder(StreamingPreferences::VDS_FORCE_SOFTWARE,
                          StreamingPreferences::RS_PROBE_ONLY,
                          window, VIDEO_FORMAT_H265_MAIN10, 1920, 1080, 60,
                          false, false, true, decoder) ||
            chooseDecoder(StreamingPreferences::VDS_FORCE_SOFTWARE,
                          StreamingPreferences::RS_PROBE_ONLY,
                          window, VIDEO_FORMAT_AV1_MAIN10, 1920, 1080, 60,
                          false, false, true, decoder)) {
            isHdrSupported = decoder->isHdrSupported();
            delete decoder;
        }
        else {
            // We weren't compiled with an HDR-capable renderer or we don't
            // have the required GPU driver support for any HDR renderers.
            isHdrSupported = false;
        }
    }

    // Try a regular hardware accelerated HEVC decoder now
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_H265, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }


#if 0 // See AV1 comment at the top of this function
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_AV1_MAIN8, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }
#endif

    // If we still didn't find a hardware decoder, try H.264 now.
    // This will fall back to software decoding, so it should always work.
    if (chooseDecoder(StreamingPreferences::VDS_AUTO,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_H264, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Failed to find ANY working H.264 or HEVC decoder!");
}

enum class DecoderAvailability {
    None,
    Software,
    Hardware,
};

struct DecoderProperties {
    int capabilities = 0;
    int colorSpace = COLORSPACE_REC_601;
    int colorRange = COLOR_RANGE_LIMITED;
    bool alwaysFullScreen = false;
};

static DecoderProperties queryDecoderProperties(IVideoDecoder* decoder)
{
    DecoderProperties props;
    props.capabilities = decoder->getDecoderCapabilities();
    props.colorSpace = decoder->getDecoderColorspace();
    props.colorRange = decoder->getDecoderColorRange();
    props.alwaysFullScreen = decoder->isAlwaysFullScreen();
    return props;
}

enum class CodecFamily {
    H264,
    HEVC,
    AV1,
};

struct VideoFormatDesc {
    int videoFormat;
    int scmBit;
    CodecFamily family;
    bool is10Bit;
    bool isYUV444;
};

static constexpr VideoFormatDesc k_VideoFormats[] = {
    { VIDEO_FORMAT_AV1_HIGH10_444,  SCM_AV1_HIGH10_444,  CodecFamily::AV1,  true,  true  },
    { VIDEO_FORMAT_AV1_MAIN10,      SCM_AV1_MAIN10,      CodecFamily::AV1,  true,  false },
    { VIDEO_FORMAT_H265_REXT10_444, SCM_HEVC_REXT10_444, CodecFamily::HEVC, true,  true  },
    { VIDEO_FORMAT_H265_MAIN10,     SCM_HEVC_MAIN10,     CodecFamily::HEVC, true,  false },
    { VIDEO_FORMAT_AV1_HIGH8_444,   SCM_AV1_HIGH8_444,   CodecFamily::AV1,  false, true  },
    { VIDEO_FORMAT_AV1_MAIN8,       SCM_AV1_MAIN8,       CodecFamily::AV1,  false, false },
    { VIDEO_FORMAT_H265_REXT8_444,  SCM_HEVC_REXT8_444,  CodecFamily::HEVC, false, true  },
    { VIDEO_FORMAT_H265,            SCM_HEVC,            CodecFamily::HEVC, false, false },
    { VIDEO_FORMAT_H264_HIGH8_444,  SCM_H264_HIGH8_444,  CodecFamily::H264, false, true  },
    { VIDEO_FORMAT_H264,            SCM_H264,            CodecFamily::H264, false, false },
};

// Normally hardware that cannot decode HEVC cannot decode AV1 either, except on
// Windows systems with firmware-disabled HEVC and embedded non-x86 UNIX SoCs
// (such as RK3588 V4L2) with incomplete HEVC driver support.
#if defined(Q_OS_WIN32) || (defined(Q_OS_UNIX) && !defined(Q_OS_DARWIN) && !defined(Q_PROCESSOR_X86))
static constexpr bool k_CanHaveHwAv1WithoutHwHevc = true;
#else
static constexpr bool k_CanHaveHwAv1WithoutHwHevc = false;
#endif

static const VideoFormatDesc* findVideoFormatDesc(CodecFamily family, bool is10Bit, bool isYUV444)
{
    for (const auto& desc : k_VideoFormats) {
        if (desc.family == family && desc.is10Bit == is10Bit && desc.isYUV444 == isYUV444) {
            return &desc;
        }
    }
    return nullptr;
}

static int mapServerCodecModesToVideoFormats(int serverCodecModes)
{
    if (serverCodecModes == 0) {
        return VIDEO_FORMAT_H264;
    }

    int mask = 0;
    int remainingKnownModes = serverCodecModes & (SCM_MASK_H264 | SCM_MASK_HEVC | SCM_MASK_AV1);

    for (const auto& desc : k_VideoFormats) {
        if (remainingKnownModes & desc.scmBit) {
            mask |= desc.videoFormat;
            remainingKnownModes &= ~desc.scmBit;
        }
    }

    // Make sure nobody forgets to update k_VideoFormats for new SCM values in supported codec families
    SDL_assert(remainingKnownModes == 0);

    return mask;
}

Session::Session(QSharedPointer<NvComputer> computer, NvApp& app, StreamingPreferences *preferences)
    : m_Preferences(preferences ? preferences : StreamingPreferences::get()),
      m_IsFullScreen(m_Preferences->windowMode != StreamingPreferences::WM_WINDOWED || !WMUtils::isRunningDesktopEnvironment()),
      m_Computer(computer),
      m_App(app),
      m_Window(nullptr),
      m_VideoDecoder(nullptr),
      m_DecoderLock(SDL_CreateMutex()),
      m_AudioMuted(false),
      m_QtWindow(nullptr),
      m_UnexpectedTermination(true), // Failure prior to streaming is unexpected
      m_TerminationErrorCode(0),
      m_InputHandler(nullptr),
      m_MouseEmulationRefCount(0),
      m_FlushingWindowEventsRef(0),
      m_ShouldExit(false),
      m_AsyncConnectionSuccess(false),
      m_PortTestResults(0),
      m_OpusDecoder(nullptr),
      m_AudioRenderer(nullptr),
      m_AudioSampleCount(0),
      m_DropAudioEndTime(0)
{
}

Session::~Session()
{
    // NB: This may not get destroyed for a long time! Don't put any non-trivial cleanup here.
    // Use Session::exec() or DeferredSessionCleanupTask instead.

    SDL_DestroyMutex(m_DecoderLock);
}

bool Session::initialize(QQuickWindow* qtWindow)
{
    m_QtWindow = qtWindow;

    // Wait for any previous session to finish tearing down connection/SDL state
    // before probing video decoders or SDL audio.
    s_ActiveSessionSemaphore.acquire();
    s_ActiveSessionSemaphore.release();

#ifdef Q_OS_DARWIN
    if (qEnvironmentVariableIntValue("I_WANT_BUGGY_FULLSCREEN") == 0) {
        // If we have a notch and the user specified one of the two native display modes
        // (notched or notchless), override the fullscreen mode to ensure it works as expected.
        // - SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=0 will place the video underneath the notch
        // - SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=1 will place the video below the notch
        bool shouldUseFullScreenSpaces = m_Preferences->windowMode != StreamingPreferences::WM_FULLSCREEN;
        SDL_DisplayMode desktopMode;
        SDL_Rect safeArea;
        for (int displayIndex = 0; StreamUtils::getNativeDesktopMode(displayIndex, &desktopMode, &safeArea); displayIndex++) {
            // Check if this display has a notch (safeArea != desktopMode)
            if (desktopMode.h != safeArea.h || desktopMode.w != safeArea.w) {
                // Check if we're trying to stream at the full native resolution (including notch)
                if (m_Preferences->width == desktopMode.w && m_Preferences->height == desktopMode.h) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Overriding default fullscreen mode for native fullscreen resolution");
                    shouldUseFullScreenSpaces = false;
                    break;
                }
                else if (m_Preferences->width == safeArea.w && m_Preferences->height == safeArea.h) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Overriding default fullscreen mode for native safe area resolution");
                    shouldUseFullScreenSpaces = true;
                    break;
                }
            }
        }

        // Using modesetting on modern versions of macOS is extremely unreliable
        // and leads to hangs, deadlocks, and other nasty stuff. The only time
        // people seem to use it is to get the full screen on notched Macs,
        // which setting SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=1 also accomplishes
        // with much less headache.
        //
        // https://github.com/moonlight-stream/moonlight-qt/issues/973
        // https://github.com/moonlight-stream/moonlight-qt/issues/999
        // https://github.com/moonlight-stream/moonlight-qt/issues/1211
        // https://github.com/moonlight-stream/moonlight-qt/issues/1218
        SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, shouldUseFullScreenSpaces ? "1" : "0");
    }
#endif

    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_VIDEO) failed: %s",
                     SDL_GetError());
        QQmlEngine::setObjectOwnership(this, QQmlEngine::CppOwnership);
        deleteLater();
        return false;
    }

    // Stop text input. SDL enables it by default
    // when we initialize the video subsystem, but this
    // causes an IME popup when certain keys are held down
    // on macOS.
    SDL_StopTextInput();

    m_IsSecondary = m_Preferences->isSecondary();
    m_MonitorIndex = qEnvironmentVariableIntValue("MOONLIGHT_MONITOR_INDEX");
    loadLocalDisplays();
    if (!m_Preferences->cliDisplayMap.isEmpty()) {
        std::vector<productivity::HostDisplay> hosts;
        std::vector<productivity::LocalDisplay> locals;
        productivity::DisplayMapping mapping;
        std::string mapError;
        if (productivity::parseDisplayMap(m_Preferences->cliDisplayMap.toStdString(),
                                          hosts, locals, mapping, &mapError)) {
            m_HostDisplays = std::move(hosts);
            m_LocalDisplays = std::move(locals);
            m_DisplayMapping = std::move(mapping);
            m_DisplayListLoaded = true;
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Ignoring invalid display map: %s", mapError.c_str());
        }
    }
    if (!m_Preferences->cliDisplay.isEmpty()) {
        m_DisplayId = m_Preferences->cliDisplay;
    }
    chooseAssignedHostDisplay();
    updateDisplayPlanFlags();

    LiInitializeStreamConfiguration(&m_StreamConfig);
    m_StreamConfig.width = m_Preferences->width;
    m_StreamConfig.height = m_Preferences->height;
#ifdef Q_OS_WIN32
    if (!m_IsSecondary && m_Preferences->shareClipboard) {
        m_StreamConfig.clientFeatures |= LI_FF_CLIPBOARD_V1 | LI_FF_CLIPBOARD_EXT_FORMATS_V1;
    }
#endif
    if (!m_IsSecondary &&
            (m_Preferences->shareClipboard || !m_Preferences->cliServices.isEmpty())) {
        m_StreamConfig.clientFeatures |= LI_FF_PRODUCTIVITY_BULK_V1;
    }
    if (!m_IsSecondary && m_Preferences->displayMode == StreamingPreferences::DM_COMBINED) {
        m_StreamConfig.clientFeatures |= LI_FF_COMBINED_DISPLAY_V1;
    }
    if (m_Preferences->displayMode == StreamingPreferences::DM_SEPARATE ||
        !m_Preferences->cliDisplay.isEmpty() || m_IsSecondary) {
        m_StreamConfig.clientFeatures |= LI_FF_PER_MONITOR_V1;
    }

    int x, y, width, height;
    getWindowDimensions(m_StreamConfig.width, m_StreamConfig.height, false, x, y, width, height);

    // Create a hidden window to use for decoder initialization tests
    SDL_Window* testWindow = StreamUtils::createTestWindow();
    if (!testWindow) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to create window for hardware decode test: %s",
                     SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        QQmlEngine::setObjectOwnership(this, QQmlEngine::CppOwnership);
        deleteLater();
        return false;
    }

    LiInitializeVideoCallbacks(&m_VideoCallbacks);
    m_VideoCallbacks.setup = drSetup;

    m_StreamConfig.fps = m_Preferences->fps;
    m_StreamConfig.bitrate = m_Preferences->bitrateKbps;
    applyMappedStreamBudget();

#ifndef STEAM_LINK
    // Opt-in to all encryption features if we detect that the platform
    // has AES cryptography acceleration instructions and more than 2 cores.
    if (StreamUtils::hasFastAes() && SDL_GetCPUCount() > 2) {
        m_StreamConfig.encryptionFlags = ENCFLG_ALL;
    }
    else {
        // Enable audio encryption as long as we're not on Steam Link.
        // That hardware can hardly handle Opus decoding at all.
        m_StreamConfig.encryptionFlags = ENCFLG_AUDIO;
    }
#endif

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Video bitrate: %d kbps",
                m_StreamConfig.bitrate);

    generateRemoteInputKey();

    switch (m_Preferences->audioConfig)
    {
    case StreamingPreferences::AC_STEREO:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
        break;
    case StreamingPreferences::AC_51_SURROUND:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_51_SURROUND;
        break;
    case StreamingPreferences::AC_71_SURROUND:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_71_SURROUND;
        break;
    }

    LiInitializeAudioCallbacks(&m_AudioCallbacks);
    if (m_IsSecondary) {
        // Secondary sessions never open or play an audio device.
        m_AudioCallbacks.init = arInitSecondary;
        m_AudioCallbacks.cleanup = arCleanupSecondary;
        m_AudioCallbacks.decodeAndPlaySample = arDecodeAndPlaySampleSecondary;
    }
    else {
        m_AudioCallbacks.init = arInit;
        m_AudioCallbacks.cleanup = arCleanup;
        m_AudioCallbacks.decodeAndPlaySample = arDecodeAndPlaySample;
    }
    m_AudioCallbacks.capabilities = getAudioRendererCapabilities(m_StreamConfig.audioConfiguration);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Audio channel count: %d",
                CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration));
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Audio channel mask: %X",
                CHANNEL_MASK_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration));

    switch (m_Preferences->windowMode)
    {
    default:
        // Normally we'd default to fullscreen desktop when starting in windowed
        // mode, but in the case of a slow GPU, we want to use real fullscreen
        // to allow the display to assist with the video scaling work.
        if (WMUtils::isGpuSlow()) {
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
            break;
        }
        // Fall-through
    case StreamingPreferences::WM_FULLSCREEN_DESKTOP:
        // Only use full-screen desktop mode if we're running a desktop environment
        if (WMUtils::isRunningDesktopEnvironment()) {
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN_DESKTOP;
            break;
        }
        // Fall-through
    case StreamingPreferences::WM_FULLSCREEN:
#ifdef Q_OS_DARWIN
        if (qEnvironmentVariableIntValue("I_WANT_BUGGY_FULLSCREEN") == 0) {
            // Don't use "real" fullscreen on macOS by default. See comments above.
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN_DESKTOP;
        }
        else {
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
        }
#else
        m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
#endif
        break;
    }

#if !SDL_VERSION_ATLEAST(2, 0, 11)
    // HACK: Using a full-screen window breaks mouse capture on the Pi's LXDE
    // GUI environment. Force the session to use windowed mode (which won't
    // really matter anyway because the MMAL renderer always draws full-screen).
    if (qgetenv("DESKTOP_SESSION") == "LXDE-pi") {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Forcing windowed mode on LXDE-Pi");
        m_FullScreenFlag = 0;
    }
#endif

    // Check for validation errors/warnings, finalize m_StreamConfig,
    // and populate decoder-dependent properties.
    bool ret = validateLaunch(testWindow);

    SDL_DestroyWindow(testWindow);

    if (!ret) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        QQmlEngine::setObjectOwnership(this, QQmlEngine::CppOwnership);
        deleteLater();
        return false;
    }

    return true;
}

void Session::reportLaunchError(const QString& text)
{
    if (m_IsSecondary) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "%s", text.toUtf8().constData());
        return;
    }
    emit displayLaunchError(text);
}

void Session::loadLocalDisplays()
{
    m_LocalDisplays.clear();
    const int numDisplays = SDL_GetNumVideoDisplays();
    for (int i = 0; i < numDisplays; ++i) {
        SDL_Rect bounds;
        if (SDL_GetDisplayBounds(i, &bounds) != 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "SDL_GetDisplayBounds(%d) failed: %s", i, SDL_GetError());
            continue;
        }
        productivity::LocalDisplay local;
        local.index = i;
        local.bounds = {bounds.x, bounds.y, bounds.w, bounds.h};
        local.primary = local.bounds.contains(0, 0);
        m_LocalDisplays.push_back(local);
    }
    bool havePrimary = false;
    for (const auto& local : m_LocalDisplays) {
        if (local.primary) {
            havePrimary = true;
            break;
        }
    }
    if (!havePrimary && !m_LocalDisplays.empty()) {
        m_LocalDisplays[0].primary = true;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Found %d local display(s)", static_cast<int>(m_LocalDisplays.size()));
}

void Session::chooseAssignedHostDisplay()
{
    m_AssignedHostIndex = -1;
    if (m_HostDisplays.empty()) {
        return;
    }
    if (!m_DisplayId.isEmpty()) {
        for (std::size_t i = 0; i < m_HostDisplays.size(); ++i) {
            if (QString::fromStdString(m_HostDisplays[i].id) == m_DisplayId) {
                m_AssignedHostIndex = static_cast<int>(i);
                break;
            }
        }
        if (m_AssignedHostIndex < 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Requested host display is not in /displaylist");
        }
    }
    if (m_AssignedHostIndex < 0) {
        for (std::size_t i = 0; i < m_HostDisplays.size(); ++i) {
            if (m_HostDisplays[i].active) {
                m_AssignedHostIndex = static_cast<int>(i);
                break;
            }
        }
        if (m_AssignedHostIndex < 0) {
            m_AssignedHostIndex = productivity::primaryHostIndex(m_HostDisplays);
        }
        if (m_AssignedHostIndex >= 0 &&
            (m_Preferences->displayMode == StreamingPreferences::DM_SEPARATE || m_IsSecondary)) {
            // Remember the current display so a reconnect pins the same one.
            m_DisplayId = QString::fromStdString(
                m_HostDisplays[static_cast<std::size_t>(m_AssignedHostIndex)].id);
        }
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Assigned host display index %d (%s)",
                m_AssignedHostIndex,
                m_AssignedHostIndex >= 0 ?
                    m_HostDisplays[static_cast<std::size_t>(m_AssignedHostIndex)].name.c_str() : "");
}

void Session::updateDisplayPlanFlags()
{
    m_PerMonitorActive = false;
    m_ExtraMovableWindow = false;
    if (m_AssignedHostIndex < 0 ||
        static_cast<std::size_t>(m_AssignedHostIndex) >= m_HostDisplays.size() ||
        m_DisplayMapping.hostToLocal.size() != m_HostDisplays.size() ||
        m_LocalDisplays.empty()) {
        return;
    }
    m_PerMonitorActive = true;
    const int localIndex =
        m_DisplayMapping.hostToLocal[static_cast<std::size_t>(m_AssignedHostIndex)];
    if (localIndex < 0 || static_cast<std::size_t>(localIndex) >= m_LocalDisplays.size()) {
        m_ExtraMovableWindow = true;
    }
}

void Session::clearPerMonitorPlan()
{
    m_HostDisplays.clear();
    m_DisplayMapping = {};
    m_DisplayListLoaded = false;
    m_AssignedHostIndex = -1;
    m_PerMonitorActive = false;
    m_ExtraMovableWindow = false;
}

void Session::applyMappedStreamBudget()
{
    if (m_HostDisplays.empty() || m_AssignedHostIndex < 0 ||
        static_cast<std::size_t>(m_AssignedHostIndex) >= m_HostDisplays.size()) {
        return;
    }
    const productivity::HostDisplay& assigned =
        m_HostDisplays[static_cast<std::size_t>(m_AssignedHostIndex)];
    if (!assigned.hasGeometry || !assigned.bounds.valid()) {
        return;
    }

    const bool multiSession =
        m_Preferences->displayMode == StreamingPreferences::DM_SEPARATE || m_IsSecondary;
    std::vector<int64_t> pixels;
    int assignedIndex = m_AssignedHostIndex;
    if (multiSession) {
        pixels.reserve(m_HostDisplays.size());
        for (const productivity::HostDisplay& host : m_HostDisplays) {
            int64_t pixelCount = 0;
            if (host.hasGeometry && host.bounds.valid()) {
                pixelCount = static_cast<int64_t>(host.bounds.width) * host.bounds.height;
            }
            pixels.push_back(pixelCount);
        }
    }
    else {
        pixels.push_back(static_cast<int64_t>(assigned.bounds.width) *
                         assigned.bounds.height);
        assignedIndex = 0;
    }
    const std::vector<int> split =
        productivity::splitBitrateByPixels(pixels, m_Preferences->bitrateKbps);
    if (assignedIndex < 0 || assignedIndex >= static_cast<int>(split.size())) {
        return;
    }
    m_StreamConfig.width = assigned.bounds.width;
    m_StreamConfig.height = assigned.bounds.height;
    m_StreamConfig.bitrate = split[static_cast<std::size_t>(assignedIndex)];
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Pinned display stream: %dx%d at %d kbps (configured total %d kbps)",
                m_StreamConfig.width, m_StreamConfig.height,
                m_StreamConfig.bitrate, m_Preferences->bitrateKbps);
}

void Session::applyPinnedStreamBudget()
{
    if (!m_LaunchAssignment.present || !m_LaunchAssignment.bounds.valid()) {
        return;
    }
    if ((m_Preferences->displayMode == StreamingPreferences::DM_SEPARATE || m_IsSecondary) &&
        !m_HostDisplays.empty()) {
        if (!m_LaunchAssignment.id.empty()) {
            for (std::size_t i = 0; i < m_HostDisplays.size(); ++i) {
                if (m_HostDisplays[i].id == m_LaunchAssignment.id) {
                    m_AssignedHostIndex = static_cast<int>(i);
                    break;
                }
            }
        }
        if (m_AssignedHostIndex >= 0 &&
            static_cast<std::size_t>(m_AssignedHostIndex) < m_HostDisplays.size() &&
            m_HostDisplays[static_cast<std::size_t>(m_AssignedHostIndex)].id ==
                m_LaunchAssignment.id) {
            productivity::HostDisplay& assigned =
                m_HostDisplays[static_cast<std::size_t>(m_AssignedHostIndex)];
            assigned.bounds = m_LaunchAssignment.bounds;
            assigned.hasGeometry = true;
            m_DisplayMapping = productivity::mapDisplays(m_HostDisplays, m_LocalDisplays);
            updateDisplayPlanFlags();
            if (m_IsSecondary) {
                applyMappedStreamBudget();
                return;
            }
        }
    }

    const int64_t ownPixels =
        static_cast<int64_t>(m_LaunchAssignment.bounds.width) *
        m_LaunchAssignment.bounds.height;
    m_StreamConfig.width = m_LaunchAssignment.bounds.width;
    m_StreamConfig.height = m_LaunchAssignment.bounds.height;
    m_StreamConfig.bitrate = productivity::displayBitrateKbps(
        m_Preferences->bitrateKbps, ownPixels, m_LaunchAssignment.totalPixels);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Pinned display stream: %dx%d at %d kbps (configured total %d kbps)",
                m_StreamConfig.width, m_StreamConfig.height,
                m_StreamConfig.bitrate, m_Preferences->bitrateKbps);
}

void Session::handleChildQuit(bool quitAndExit)
{
    if (quitAndExit) {
        setShouldExit(true);
    }
    SDL_Event quitEvent = {};
    quitEvent.type = SDL_QUIT;
    quitEvent.quit.timestamp = SDL_GetTicks();
    SDL_PushEvent(&quitEvent);
}

void Session::emitLaunchWarning(QString text)
{
    if (m_IsSecondary) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "%s", text.toUtf8().constData());
        return;
    }
    if (m_Preferences->configurationWarnings) {
        // Queue this launch warning to be displayed after validation
        m_LaunchWarnings.append(text);
        emit launchWarningsChanged();
    }
}

bool Session::validateLaunch(SDL_Window* testWindow)
{
    QString computerName;
    QString gpuModel;
    QString gfeVersion;
    int serverCodecModeSupport = 0;
    int maxLumaPixelsHEVC = 0;
    bool isSupportedServerVersion = false;
    bool isNvidiaServerSoftware = false;
    {
        QReadLocker lock(&m_Computer->lock);
        computerName = m_Computer->name;
        gpuModel = m_Computer->gpuModel;
        gfeVersion = m_Computer->gfeVersion;
        serverCodecModeSupport = m_Computer->serverCodecModeSupport;
        maxLumaPixelsHEVC = m_Computer->maxLumaPixelsHEVC;
        isSupportedServerVersion = m_Computer->isSupportedServerVersion;
        isNvidiaServerSoftware = m_Computer->isNvidiaServerSoftware;
    }

    qInfo() << "Server GPU:" << gpuModel;
    qInfo() << "Server GFE version:" << gfeVersion;

    if (!isSupportedServerVersion) {
        reportLaunchError(tr("The version of GeForce Experience on %1 is not supported by this build of Moonlight. You must update Moonlight to stream from %1.").arg(computerName));
        return false;
    }

    if (m_Preferences->absoluteMouseMode && (!m_App.isAppCollectorGame || !isNvidiaServerSoftware)) {
        emitLaunchWarning(tr("Your selection to enable remote desktop mouse mode may cause problems in games."));
    }

    int hostFormats = mapServerCodecModesToVideoFormats(serverCodecModeSupport);
    if (maxLumaPixelsHEVC == 0) {
        hostFormats &= ~VIDEO_FORMAT_MASK_H265;
    }

    // NVENC will fail to initialize when any dimension exceeds 4096 using:
    // - H.264 on all versions of NVENC
    // - HEVC prior to Pascal
    //
    // However, if we aren't using Nvidia hosting software, don't assume anything about
    // encoding capabilities by using HEVC Main 10 support. It will likely be wrong.
    if ((m_StreamConfig.width > 4096 || m_StreamConfig.height > 4096) && isNvidiaServerSoftware) {
        // Pascal added support for 8K HEVC encoding support. Maxwell 2 could encode HEVC but only up to 4K.
        // We can't directly identify Pascal, but we can look for HEVC Main10 which was added in the same generation.
        if (maxLumaPixelsHEVC == 0 || !(serverCodecModeSupport & SCM_HEVC_MAIN10)) {
            reportLaunchError(tr("Your host PC's GPU doesn't support streaming video resolutions over 4K."));
            return false;
        }

        hostFormats &= ~VIDEO_FORMAT_MASK_H264;
    }

    int attrAllowedMask = ~0;
    if (!m_Preferences->enableHdr) {
        attrAllowedMask &= ~VIDEO_FORMAT_MASK_10BIT;
    }
    if (!m_Preferences->enableYUV444) {
        attrAllowedMask &= ~VIDEO_FORMAT_MASK_YUV444;
    }

    int allowedCodecMask = 0;
    switch (m_Preferences->videoCodecConfig) {
    default:
        SDL_assert(false);
        // Fall through
    case StreamingPreferences::VCC_AUTO:
        allowedCodecMask = VIDEO_FORMAT_MASK_AV1 | VIDEO_FORMAT_MASK_H265 | VIDEO_FORMAT_MASK_H264;
        break;

    case StreamingPreferences::VCC_FORCE_H264:
        allowedCodecMask = VIDEO_FORMAT_MASK_H264;
        break;

    case StreamingPreferences::VCC_FORCE_HEVC:
    case StreamingPreferences::VCC_FORCE_HEVC_HDR_DEPRECATED:
        if (hostFormats & attrAllowedMask & VIDEO_FORMAT_MASK_H265) {
            allowedCodecMask = VIDEO_FORMAT_MASK_H265;
        }
        else {
            emitLaunchWarning(tr("Your host PC doesn't support encoding HEVC."));
            allowedCodecMask = VIDEO_FORMAT_MASK_H264;
        }
        break;

    case StreamingPreferences::VCC_FORCE_AV1:
        if (hostFormats & attrAllowedMask & VIDEO_FORMAT_MASK_AV1) {
            allowedCodecMask = VIDEO_FORMAT_MASK_AV1;
        }
        else {
            emitLaunchWarning(tr("Your host software or GPU doesn't support encoding AV1."));
            // Try to fall back to HEVC first before H.264 if the host doesn't support AV1
            allowedCodecMask = VIDEO_FORMAT_MASK_H265 | VIDEO_FORMAT_MASK_H264;
        }
        break;
    }

    const int candidateMask = hostFormats & allowedCodecMask & attrAllowedMask;
    if ((m_StreamConfig.width > 4096 || m_StreamConfig.height > 4096) &&
        isNvidiaServerSoftware &&
        candidateMask == 0) {
        reportLaunchError(tr("Video resolutions over 4K are not supported by the H.264 codec."));
        return false;
    }

#ifdef Q_OS_DARWIN
    // On macOS, probing with RS_PROBE_ONLY uses VTMetalRenderer so we get fast probing
    // and VTBaseRenderer::checkDecoderCapabilities() without spinning up MoltenVK for
    // every candidate. Metal and AVSampleBufferDisplayLayer are already cheap to probe
    // and run checkDecoderCapabilities(), so use them directly when explicitly selected.
    const bool probeUsesRealRenderer =
        (m_Preferences->rendererSelection == StreamingPreferences::RS_METAL ||
         m_Preferences->rendererSelection == StreamingPreferences::RS_AVSBDL);
#else
    // Renderer selection is macOS-only, so probing with the real renderer selection
    // produces the exact decoder properties we need without a second initialization.
    const bool probeUsesRealRenderer = true;
#endif
    const StreamingPreferences::RendererSelection probeRenderer =
        probeUsesRealRenderer ? m_Preferences->rendererSelection : StreamingPreferences::RS_PROBE_ONLY;

    struct ProbeCacheEntry {
        bool probed = false;
        DecoderAvailability availability = DecoderAvailability::None;
        DecoderProperties properties;
    };
    ProbeCacheEntry probeCache[SDL_arraysize(k_VideoFormats)];

    auto findProbeEntry = [&](int videoFormat) -> ProbeCacheEntry* {
        for (size_t i = 0; i < SDL_arraysize(k_VideoFormats); i++) {
            if (k_VideoFormats[i].videoFormat == videoFormat) {
                return &probeCache[i];
            }
        }
        SDL_assert(false);
        return nullptr;
    };

    auto probeFormatEntry = [&](int videoFormat) -> const ProbeCacheEntry& {
        ProbeCacheEntry* entry = findProbeEntry(videoFormat);
        if (entry == nullptr) {
            static const ProbeCacheEntry k_EmptyEntry = {};
            return k_EmptyEntry;
        }
        if (!entry->probed) {
            IVideoDecoder* decoder = nullptr;
            if (chooseDecoder(m_Preferences->videoDecoderSelection,
                              probeRenderer,
                              testWindow,
                              videoFormat,
                              m_StreamConfig.width,
                              m_StreamConfig.height,
                              m_StreamConfig.fps,
                              false, false, true, decoder)) {
                entry->availability = decoder->isHardwareAccelerated() ?
                    DecoderAvailability::Hardware : DecoderAvailability::Software;
                entry->properties = queryDecoderProperties(decoder);
                delete decoder;
            }
            else {
                entry->availability = DecoderAvailability::None;
            }
            entry->probed = true;
        }
        return *entry;
    };

    auto probeFormat = [&](int videoFormat) -> DecoderAvailability {
        return probeFormatEntry(videoFormat).availability;
    };

    auto isPlayable = [&](DecoderAvailability da) -> bool {
        if (m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE) {
            return da == DecoderAvailability::Hardware;
        }
        return da != DecoderAvailability::None;
    };

    auto emitDecoderLaunchError = [this](bool missingHwDecode) {
        if (missingHwDecode) {
            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_AUTO) {
                reportLaunchError(tr("Your selection to force hardware decoding cannot be satisfied due to missing hardware decoding support on this PC's GPU."));
            }
            else {
                reportLaunchError(tr("Your codec selection and force hardware decoding setting are not compatible. This PC's GPU lacks support for decoding your chosen codec."));
            }
        }
        else {
            reportLaunchError(tr("Unable to initialize video decoder. Please check your streaming settings and try again."));
        }
    };

    auto applyDecoderProperties = [this](const DecoderProperties& props) {
        m_VideoCallbacks.capabilities = props.capabilities;
        if (m_VideoCallbacks.capabilities & CAPABILITY_PULL_RENDERER) {
            // It is an error to pass a push callback when in pull mode
            m_VideoCallbacks.submitDecodeUnit = nullptr;
        }
        else {
            m_VideoCallbacks.submitDecodeUnit = drSubmitDecodeUnit;
        }

        if (Utils::getEnvironmentVariableOverride("COLOR_SPACE_OVERRIDE", &m_StreamConfig.colorSpace)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Using colorspace override: %d",
                        m_StreamConfig.colorSpace);
        }
        else {
            m_StreamConfig.colorSpace = props.colorSpace;
        }

        if (Utils::getEnvironmentVariableOverride("COLOR_RANGE_OVERRIDE", &m_StreamConfig.colorRange)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Using color range override: %d",
                        m_StreamConfig.colorRange);
        }
        else {
            m_StreamConfig.colorRange = props.colorRange;
        }

        if (props.alwaysFullScreen) {
            m_IsFullScreen = true;
        }
    };

    struct AttributeTier {
        bool is10Bit;
        bool isYUV444;
    };
    AttributeTier tiers[4];
    int tierCount = 0;
    if (m_Preferences->enableHdr && m_Preferences->enableYUV444) {
        tiers[tierCount++] = { true, true };
    }
    if (m_Preferences->enableHdr) {
        tiers[tierCount++] = { true, false };
    }
    if (m_Preferences->enableYUV444) {
        tiers[tierCount++] = { false, true };
    }
    tiers[tierCount++] = { false, false };

    const VideoFormatDesc* chosen = nullptr;
    DecoderAvailability chosenDA = DecoderAvailability::None;

    for (int t = 0; t < tierCount && chosen == nullptr; t++) {
        const bool tier10Bit = tiers[t].is10Bit;
        const bool tierYUV444 = tiers[t].isYUV444;

        // Pass 1: Prefer hardware decoding in HEVC > AV1 > H.264 order
        if (m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE) {
            constexpr CodecFamily k_HwOrder[] = { CodecFamily::HEVC, CodecFamily::AV1, CodecFamily::H264 };
            bool hevcProbedNonHw = false;

            for (CodecFamily family : k_HwOrder) {
                const VideoFormatDesc* desc = findVideoFormatDesc(family, tier10Bit, tierYUV444);
                if (desc == nullptr || !(candidateMask & desc->videoFormat)) {
                    continue;
                }

                // For 8-bit SDR on platforms where HW AV1 implies HW HEVC, skip probing
                // AV1 if HEVC already failed hardware decoding. Always probe 10-bit AV1
                // for HDR to match getDecoderInfo().
                if (family == CodecFamily::AV1 && !tier10Bit && hevcProbedNonHw && !k_CanHaveHwAv1WithoutHwHevc) {
                    continue;
                }

                DecoderAvailability da = probeFormat(desc->videoFormat);
                if (da == DecoderAvailability::Hardware) {
                    chosen = desc;
                    chosenDA = da;
                    break;
                }

                if (family == CodecFamily::HEVC) {
                    hevcProbedNonHw = true;
                }
            }
        }

        // Pass 2: Fall back to software decoding within this tier if permitted.
        // Prefer dav1d (AV1) over HEVC for 10-bit HDR, and ascending decode complexity
        // (H.264 > HEVC > AV1) for 8-bit SDR.
        if (chosen == nullptr && m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_HARDWARE) {
            constexpr CodecFamily k_SwOrder10Bit[] = { CodecFamily::AV1, CodecFamily::HEVC };
            constexpr CodecFamily k_SwOrder8Bit[]  = { CodecFamily::H264, CodecFamily::HEVC, CodecFamily::AV1 };
            const CodecFamily* swOrder = tier10Bit ? k_SwOrder10Bit : k_SwOrder8Bit;
            const size_t swOrderLen = tier10Bit ? SDL_arraysize(k_SwOrder10Bit) : SDL_arraysize(k_SwOrder8Bit);

            for (size_t i = 0; i < swOrderLen; i++) {
                const VideoFormatDesc* desc = findVideoFormatDesc(swOrder[i], tier10Bit, tierYUV444);
                if (desc == nullptr || !(candidateMask & desc->videoFormat)) {
                    continue;
                }

                DecoderAvailability da = probeFormat(desc->videoFormat);
                if (da != DecoderAvailability::None) {
                    chosen = desc;
                    chosenDA = da;
                    break;
                }
            }
        }
    }

    if (chosen == nullptr) {
        emitDecoderLaunchError(candidateMask != 0 &&
                               m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE);
        return false;
    }

    // Video format is now locked in
    m_StreamConfig.supportedVideoFormats = chosen->videoFormat;
    // Software decoding ignores rendererSelection and already initialized the
    // real software renderer during probing, so reuse its cached properties.
    if (probeUsesRealRenderer || chosenDA == DecoderAvailability::Software) {
        applyDecoderProperties(probeFormatEntry(chosen->videoFormat).properties);
    }
    else {
        IVideoDecoder* decoder = nullptr;
        if (!chooseDecoder(m_Preferences->videoDecoderSelection,
                           m_Preferences->rendererSelection,
                           testWindow,
                           m_StreamConfig.supportedVideoFormats,
                           m_StreamConfig.width,
                           m_StreamConfig.height,
                           m_StreamConfig.fps,
                           false, false, true, decoder)) {
            emitDecoderLaunchError(false);
            return false;
        }

        DecoderProperties props = queryDecoderProperties(decoder);
        delete decoder;
        applyDecoderProperties(props);
    }

    if (m_Preferences->configurationWarnings) {
        if (m_Preferences->enableHdr && !chosen->is10Bit) {
            const int eligible10Bit = allowedCodecMask & attrAllowedMask & VIDEO_FORMAT_MASK_10BIT;
            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_H264) {
                emitLaunchWarning(tr("HDR is not supported using the H.264 codec."));
            }
            else if ((hostFormats & eligible10Bit) == 0) {
                emitLaunchWarning(tr("Your host PC doesn't support HDR streaming."));
            }
            else {
                bool clientHasOther10Bit = false;
                if ((allowedCodecMask & VIDEO_FORMAT_MASK_H265) && !(hostFormats & VIDEO_FORMAT_H265_MAIN10)) {
                    clientHasOther10Bit = isPlayable(probeFormat(VIDEO_FORMAT_H265_MAIN10));
                }
                if (!clientHasOther10Bit &&
                    (allowedCodecMask & VIDEO_FORMAT_MASK_AV1) &&
                    !(hostFormats & VIDEO_FORMAT_AV1_MAIN10)) {
                    clientHasOther10Bit = isPlayable(probeFormat(VIDEO_FORMAT_AV1_MAIN10));
                }

                if (!clientHasOther10Bit) {
                    const int allowedHdrCodecs = allowedCodecMask & (VIDEO_FORMAT_MASK_AV1 | VIDEO_FORMAT_MASK_H265);
                    if (allowedHdrCodecs == VIDEO_FORMAT_MASK_AV1) {
                        emitLaunchWarning(tr("This PC's GPU doesn't support AV1 Main10 decoding for HDR streaming."));
                    }
                    else if (allowedHdrCodecs == VIDEO_FORMAT_MASK_H265) {
                        emitLaunchWarning(tr("This PC's GPU doesn't support HEVC Main10 decoding for HDR streaming."));
                    }
                    else {
                        emitLaunchWarning(tr("This PC's GPU doesn't support 10-bit HEVC or AV1 decoding for HDR streaming."));
                    }
                }
                else {
                    emitLaunchWarning(tr("Your host PC and client PC don't support the same HDR video codecs."));
                }
            }
        }

        if (m_Preferences->enableYUV444 && !chosen->isYUV444) {
            if (!(hostFormats & VIDEO_FORMAT_MASK_YUV444)) {
                emitLaunchWarning(tr("Your host PC doesn't support YUV 4:4:4 streaming."));
            }
            else {
                const int matchingDepthMask = chosen->is10Bit ? VIDEO_FORMAT_MASK_10BIT : ~VIDEO_FORMAT_MASK_10BIT;
                if (!(hostFormats & allowedCodecMask & matchingDepthMask & VIDEO_FORMAT_MASK_YUV444)) {
                    emitLaunchWarning(tr("Your host PC doesn't support YUV 4:4:4 streaming for selected video codec."));
                }
                else {
                    emitLaunchWarning(tr("This PC's GPU doesn't support YUV 4:4:4 decoding for selected video codec."));
                }
            }
        }

        if (m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_SOFTWARE) {
            emitLaunchWarning(tr("Your settings selection to force software decoding may cause poor streaming performance."));
        }
        else if (chosenDA == DecoderAvailability::Software) {
            if (chosen->isYUV444) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force YUV 4:4:4 without GPU support. This may cause poor streaming performance."));
            }
            else if (chosen->is10Bit) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force HDR without GPU support. This may cause poor streaming performance."));
            }
            else if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_AV1 &&
                     chosen->family == CodecFamily::AV1) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force AV1 without GPU support. This may cause poor streaming performance."));
            }
            else if ((m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_HEVC ||
                      m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_HEVC_HDR_DEPRECATED) &&
                     chosen->family == CodecFamily::HEVC) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force HEVC without GPU support. This may cause poor streaming performance."));
            }
            else if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_H264) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force H.264 without GPU support. This may cause poor streaming performance."));
            }
            else if (!(hostFormats & VIDEO_FORMAT_H264)) {
                emitLaunchWarning(tr("Your host PC and client PC don't support the same video codecs. This may cause poor streaming performance."));
            }
            else {
                auto hasHardwareDecoder = [&](int videoFormat) -> bool {
                    const ProbeCacheEntry* entry = findProbeEntry(videoFormat);
                    if (entry != nullptr && entry->probed) {
                        return entry->availability == DecoderAvailability::Hardware;
                    }

                    IVideoDecoder* decoder = nullptr;
                    if (!chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                                       probeRenderer,
                                       testWindow,
                                       videoFormat,
                                       m_StreamConfig.width,
                                       m_StreamConfig.height,
                                       m_StreamConfig.fps,
                                       false, false, true, decoder)) {
                        return false;
                    }

                    bool hw = decoder->isHardwareAccelerated();
                    delete decoder;
                    return hw;
                };

                bool clientHasOtherHwCodec =
                    (!(hostFormats & VIDEO_FORMAT_H265) && hasHardwareDecoder(VIDEO_FORMAT_H265)) ||
                    (k_CanHaveHwAv1WithoutHwHevc && !(hostFormats & VIDEO_FORMAT_AV1_MAIN8) && hasHardwareDecoder(VIDEO_FORMAT_AV1_MAIN8));
                if (clientHasOtherHwCodec) {
                    emitLaunchWarning(tr("Your host PC and client PC don't support the same video codecs. This may cause poor streaming performance."));
                }
                else {
                    emitLaunchWarning(tr("Your client GPU doesn't support H.264 decoding. This may cause poor streaming performance."));
                }
            }
        }
    }

    // Secondary sessions do not play audio or grab gamepads.
    if (!m_IsSecondary) {
        // Test if audio works at the specified audio configuration
        bool audioTestPassed = testAudio(m_StreamConfig.audioConfiguration);

        // Gracefully degrade to stereo if surround sound doesn't work
        if (!audioTestPassed && CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration) > 2) {
            audioTestPassed = testAudio(AUDIO_CONFIGURATION_STEREO);
            if (audioTestPassed) {
                m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
                emitLaunchWarning(tr("Your selected surround sound setting is not supported by the current audio device."));
            }
        }

        // If nothing worked, warn the user that audio will not work
        if (!audioTestPassed) {
            emitLaunchWarning(tr("Failed to open audio device. Audio will be unavailable during this session."));
        }

        // Check for unmapped gamepads
        if (!SdlInputHandler::getUnmappedGamepads().isEmpty()) {
            emitLaunchWarning(tr("An attached gamepad has no mapping and won't be usable. Visit the Moonlight help to resolve this."));
        }
    }

    return true;
}


class DeferredSessionCleanupTask : public QRunnable
{
public:
    DeferredSessionCleanupTask(Session* session) :
        m_Session(session) {}

private:
    virtual ~DeferredSessionCleanupTask() override
    {
        // Allow another session to start now that we're cleaned up
        Session::s_ActiveSession = nullptr;
        Session::s_ActiveSessionSemaphore.release();

        // Schedule deletion on the session's owning thread now that cleanup is done
        m_Session->deleteLater();
    }

    void run() override
    {
        // Secondary sessions never quit the host app and never return to the
        // Qt/QML UI, where their hidden window could grab gamepads or show a
        // dialog that nobody can see.
        const bool isSecondary = m_Session->m_IsSecondary;

        // Only quit the running app if our session terminated gracefully
        bool shouldQuit =
                !isSecondary &&
                !m_Session->m_UnexpectedTermination &&
                m_Session->m_Preferences->quitAppAfter;

        // The video decoder must already be destroyed, since it could
        // try to interact with APIs that can only be called between
        // LiStartConnection() and LiStopConnection().
        SDL_assert(m_Session->m_VideoDecoder == nullptr);

        unsigned int portFlags = m_Session->m_TerminationErrorCode != 0 ?
                    LiGetPortFlagsFromTerminationErrorCode(m_Session->m_TerminationErrorCode) : 0;
        bool runPortTest = !isSecondary && m_Session->m_Preferences->detectNetworkBlocking && portFlags != 0;
        if (runPortTest) {
            // Finish cleanup of the connection state before running the port test
            // so audio playback and background stream threads do not continue while
            // connectivity checks wait for network timeouts.
            LiStopConnection();

            // Run the port test for unexpected terminations that have associated ports
            // before notifying the UI so sessionFinished() receives the result.
            m_Session->m_PortTestResults = LiTestClientConnectivity(CONN_TEST_SERVER, 443, portFlags);
        }

        // Notify the UI
        if (!isSecondary) {
            if (shouldQuit) {
                emit m_Session->quitStarting();
            }
            else {
                emit m_Session->sessionFinished(m_Session->m_PortTestResults);
            }
        }

        // Finish cleanup of the connection state if we didn't already do so above
        if (!runPortTest) {
            LiStopConnection();
        }

        // Perform a best-effort app quit
        if (shouldQuit) {
            NvHTTP http(m_Session->m_Computer.data());

            // Logging is already done inside NvHTTP
            try {
                http.quitApp();
            } catch (const GfeHttpResponseException&) {
            } catch (const QtNetworkReplyException&) {
            }

            // Session is finished now
            emit m_Session->sessionFinished(m_Session->m_PortTestResults);
        }

        // Exit the entire program if requested or if this is a secondary child.
        if (m_Session->m_ShouldExit || isSecondary) {
            if (QCoreApplication* app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(app, []() {
                    QCoreApplication::quit();
                }, Qt::QueuedConnection);
            }
        }
    }

    Session* m_Session;
};

void Session::getWindowDimensions(int desiredWidth, int desiredHeight, bool onlyPixelPerfect,
                                  int& x, int& y,
                                  int& width, int& height)
{
    int displayIndex = 0;

    if (m_Window != nullptr) {
        displayIndex = SDL_GetWindowDisplayIndex(m_Window);
        SDL_assert(displayIndex >= 0);
    }
    // Create our window on the same display that Qt's UI
    // was being displayed on.
    else {
        Q_ASSERT(m_QtWindow != nullptr);
        if (m_QtWindow != nullptr) {
            QScreen* screen = m_QtWindow->screen();
            if (screen != nullptr) {
                QRect displayRect = screen->geometry();

                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Qt UI screen is at (%d,%d)",
                            displayRect.x(), displayRect.y());
                for (int i = 0; i < SDL_GetNumVideoDisplays(); i++) {
                    SDL_Rect displayBounds;

                    if (SDL_GetDisplayBounds(i, &displayBounds) == 0) {
                        if (displayBounds.x == displayRect.x() &&
                            displayBounds.y == displayRect.y()) {
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                        "SDL found matching display %d",
                                        i);
                            displayIndex = i;
                            break;
                        }
                    }
                    else {
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "SDL_GetDisplayBounds(%d) failed: %s",
                                    i, SDL_GetError());
                    }
                }
            }
            else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Qt window is not associated with a QScreen!");
            }
        }
    }

    getWindowDimensionsForDisplay(displayIndex, desiredWidth, desiredHeight,
                                  onlyPixelPerfect, x, y, width, height);
}

void Session::getWindowDimensionsForDisplay(int displayIndex,
                                            int desiredWidth, int desiredHeight,
                                            bool onlyPixelPerfect,
                                            int& x, int& y,
                                            int& width, int& height)
{
    if (displayIndex < 0 || displayIndex >= SDL_GetNumVideoDisplays()) {
        displayIndex = 0;
    }

    // Get the usable display bounds
    SDL_Rect usableBounds;
    if (SDL_GetDisplayUsableBounds(displayIndex, &usableBounds) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_GetDisplayUsableBounds() failed: %s",
                     SDL_GetError());
        SDL_zero(usableBounds);
    }

    QString videoDriver(SDL_GetCurrentVideoDriver());
    if (videoDriver != "cocoa" && videoDriver != "wayland") {
        // The window size is in physical pixels, so we must adjust for DPI scaling ourselves
        float ddpi;
        if (SDL_GetDisplayDPI(displayIndex, &ddpi, nullptr, nullptr) == 0) {
            // Don't allow scaling below 50% to avoid bogus DPI EDID data
            float scale = SDL_max(ddpi, 48.0f) / 96.0f;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "DPI scaling factor: %.02f", scale);

            desiredWidth = (int)SDL_roundf(desiredWidth * scale) & ~0x1;    // even width
            desiredHeight = (int)SDL_roundf(desiredHeight * scale) & ~0x1;  // even height
        }
    }

    // Use the usable display bounds if they are valid
    if (usableBounds.w != 0 &&
            WMUtils::hasDisplayUsableBounds() &&
            desiredWidth <= ((int)(usableBounds.w * 0.95f)) &&
            desiredHeight <= ((int)(usableBounds.h * 0.95f))) {
        // We fit pixel-perfect in the usable area, so don't scale at all
        width = desiredWidth;
        height = desiredHeight;
    }
    else if (!onlyPixelPerfect && (usableBounds.w != 0 || SDL_GetDisplayBounds(displayIndex, &usableBounds) == 0)) {
        // Otherwise, use 80% of usable bounds and preserve aspect ratio
        SDL_Rect src, dst;
        src.x = src.y = dst.x = dst.y = 0;
        src.w = desiredWidth;
        src.h = desiredHeight;

        dst.w = ((int)(usableBounds.w * 0.80f)) & ~0x1;  // even width
        dst.h = ((int)(usableBounds.h * 0.80f)) & ~0x1;  // even height

        StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

        // Only scale the size down, never up
        if (desiredWidth >= dst.w || desiredHeight >= dst.h) {
            width = dst.w;
            height = dst.h;
        }
        else {
            width = desiredWidth;
            height = desiredHeight;
        }
    }
    else {
        // Oh well, hope for the best
        width = desiredWidth;
        height = desiredHeight;
    }

    x = y = SDL_WINDOWPOS_CENTERED_DISPLAY(displayIndex);
}

void Session::updateOptimalWindowDisplayMode()
{
    SDL_DisplayMode desktopMode, bestMode, mode;
    int displayIndex = SDL_GetWindowDisplayIndex(m_Window);

    // Try the current display mode first. On macOS, this will be the normal
    // scaled desktop resolution setting.
    if (SDL_GetDesktopDisplayMode(displayIndex, &desktopMode) == 0) {
        // If this doesn't fit the selected resolution, use the native
        // resolution of the panel (unscaled).
        if (desktopMode.w < m_ActiveVideoWidth || desktopMode.h < m_ActiveVideoHeight) {
            SDL_Rect safeArea;
            if (!StreamUtils::getNativeDesktopMode(displayIndex, &desktopMode, &safeArea)) {
                return;
            }
        }
    }
    else {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "SDL_GetDesktopDisplayMode() failed: %s",
                    SDL_GetError());
        return;
    }

    // On devices with slow GPUs, we will try to match the display mode
    // to the video stream to offload the scaling work to the display.
    //
    // We also try to match the video resolution if we're using KMSDRM,
    // because scaling on the display is generally higher quality than
    // scaling performed by drmModeSetPlane().
    bool matchVideo;
    if (!Utils::getEnvironmentVariableOverride("MATCH_DISPLAY_MODE_TO_VIDEO", &matchVideo)) {
        matchVideo = WMUtils::isGpuSlow() || QString(SDL_GetCurrentVideoDriver()) == "KMSDRM";
    }

    bestMode = desktopMode;
    bestMode.refresh_rate = 0;
    if (!matchVideo) {
        // Start with the native desktop resolution and try to find
        // the highest refresh rate that our stream FPS evenly divides.
        int numDisplayModes = SDL_GetNumDisplayModes(displayIndex);
        for (int i = 0; i < numDisplayModes; i++) {
            if (SDL_GetDisplayMode(displayIndex, i, &mode) == 0) {
                if (mode.w == desktopMode.w && mode.h == desktopMode.h &&
                    mode.refresh_rate % m_StreamConfig.fps == 0) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Found display mode with desktop resolution: %dx%dx%d",
                                mode.w, mode.h, mode.refresh_rate);
                    if (mode.refresh_rate > bestMode.refresh_rate) {
                        bestMode = mode;
                    }
                }
            }
        }
    }

    // If we didn't find a mode that matched the current resolution and
    // had a high enough refresh rate, start looking for lower resolution
    // modes that can meet the required refresh rate and minimum video
    // resolution. We will also try to pick a display mode that matches
    // aspect ratio closest to the video stream.
    if (bestMode.refresh_rate == 0) {
        float bestModeAspectRatio = 0;
        float videoAspectRatio = (float)m_ActiveVideoWidth / (float)m_ActiveVideoHeight;
        int numDisplayModes = SDL_GetNumDisplayModes(displayIndex);
        for (int i = 0; i < numDisplayModes; i++) {
            if (SDL_GetDisplayMode(displayIndex, i, &mode) == 0) {
                float modeAspectRatio = (float)mode.w / (float)mode.h;
                if (mode.w >= m_ActiveVideoWidth && mode.h >= m_ActiveVideoHeight &&
                        mode.refresh_rate % m_StreamConfig.fps == 0) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Found display mode with video resolution: %dx%dx%d",
                                mode.w, mode.h, mode.refresh_rate);
                    if (mode.refresh_rate >= bestMode.refresh_rate &&
                            (bestModeAspectRatio == 0 || fabs(videoAspectRatio - modeAspectRatio) <= fabs(videoAspectRatio - bestModeAspectRatio))) {
                        bestMode = mode;
                        bestModeAspectRatio = modeAspectRatio;
                    }
                }
            }
        }
    }

    if (bestMode.refresh_rate == 0) {
        // We may find no match if the user has moved a 120 FPS
        // stream onto a 60 Hz monitor (since no refresh rate can
        // divide our FPS setting). We'll stick to the default in
        // this case.
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "No matching display mode found; using desktop mode");
        bestMode = desktopMode;
    }

    if ((SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN) {
        // Only print when the window is actually in full-screen exclusive mode,
        // otherwise we're not actually using the mode we've set here
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Chosen best display mode: %dx%dx%d",
                    bestMode.w, bestMode.h, bestMode.refresh_rate);
    }

    SDL_SetWindowDisplayMode(m_Window, &bestMode);
}

void Session::toggleFullscreen()
{
    if (m_CombinedDisplayActive) {
        // Productivity mode always spans the selected displays in one borderless window.
        // Keeping internal monitor edges out of the windowing system preserves held-button drags.
        return;
    }
    if (m_Preferences->displayMode == StreamingPreferences::DM_SEPARATE &&
        m_LaunchAssignment.present && !m_ExtraMovableWindow) {
        // Separate mode is always borderless fullscreen, never exclusive.
        return;
    }

    const Uint32 fullScreenFlag =
        m_Preferences->displayMode == StreamingPreferences::DM_SEPARATE ?
        SDL_WINDOW_FULLSCREEN_DESKTOP : m_FullScreenFlag;
    bool fullScreen = !(SDL_GetWindowFlags(m_Window) & fullScreenFlag);

#if defined(Q_OS_WIN32) || defined(Q_OS_DARWIN)
    // Destroy the video decoder before toggling full-screen because D3D9 can try
    // to put the window back into full-screen before we've managed to destroy
    // the renderer. This leads to excessive flickering and can cause the window
    // decorations to get messed up as SDL and D3D9 fight over the window style.
    //
    // On Apple Silicon Macs, the AVSampleBufferDisplayLayer may cause WindowServer
    // to deadlock when transitioning out of fullscreen. Destroy the decoder before
    // exiting fullscreen as a workaround. See issue #973.
    SDL_LockMutex(m_DecoderLock);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    SDL_UnlockMutex(m_DecoderLock);

    // Fake that the renderer died to ensure it's re-created even if the window
    // size doesn't change when entering or leaving full-screen mode.
    SDL_Event event;
    event.type = SDL_RENDER_DEVICE_RESET;
    SDL_PushEvent(&event);
#endif

    // Actually enter/leave fullscreen
    SDL_SetWindowFullscreen(m_Window, fullScreen ? fullScreenFlag : 0);

#ifdef Q_OS_DARWIN
    // SDL on macOS has a bug that causes the window size to be reset to crazy
    // large dimensions when exiting out of true fullscreen mode. We can work
    // around the issue by manually resetting the position and size here.
    if (!fullScreen && m_FullScreenFlag == SDL_WINDOW_FULLSCREEN) {
        int x, y, width, height;
        getWindowDimensions(m_StreamConfig.width, m_StreamConfig.height, false, x, y, width, height);
        SDL_SetWindowSize(m_Window, width, height);
        SDL_SetWindowPosition(m_Window, x, y);
    }
#endif

    // Input handler might need to start/stop keyboard grab after changing modes
    m_InputHandler->updateKeyboardGrabState();

    // Input handler might need stop/stop mouse grab after changing modes
    m_InputHandler->updatePointerRegionLock();
}

void Session::notifyMouseEmulationMode(bool enabled)
{
    m_MouseEmulationRefCount += enabled ? 1 : -1;
    SDL_assert(m_MouseEmulationRefCount >= 0);
    updateStatusOverlay();
}

void Session::generateRemoteInputKey()
{
    RAND_bytes(reinterpret_cast<unsigned char*>(m_StreamConfig.remoteInputAesKey),
               sizeof(m_StreamConfig.remoteInputAesKey));

    // Only the first 4 bytes are populated in the RI key IV
    RAND_bytes(reinterpret_cast<unsigned char*>(m_StreamConfig.remoteInputAesIv), 4);
}

void Session::toggleQuickHud()
{
    m_QuickHudVisible = !m_QuickHudVisible;
    updateStatusOverlay();
}

bool Session::isQuickHudVisible() const
{
    return m_QuickHudVisible;
}

bool Session::handleQuickHudKey(SDL_Keycode key)
{
    if (!m_QuickHudVisible) {
        return false;
    }

    if (key == SDLK_ESCAPE) {
        m_QuickHudVisible = false;
        updateStatusOverlay();
        return true;
    }

    if (key < SDLK_1 || key > SDLK_6) {
        return false;
    }

    m_QuickHudVisible = false;
    switch (key) {
    case SDLK_1:
        m_InputHandler->performSpecialKeyCombo(SdlInputHandler::KeyComboToggleMouseMode);
        break;
    case SDLK_2:
    {
        std::lock_guard<std::mutex> lock(m_ClipboardMutex);
        if (m_ClipboardManager) {
            m_ClipboardPaused = !m_ClipboardPaused;
            m_ClipboardManager->setPaused(m_ClipboardPaused);
        }
        break;
    }
    case SDLK_3:
        m_InputHandler->performSpecialKeyCombo(SdlInputHandler::KeyComboToggleStatsOverlay);
        break;
    case SDLK_4:
        m_InputHandler->performSpecialKeyCombo(SdlInputHandler::KeyComboToggleFullScreen);
        break;
    case SDLK_5:
        m_InputHandler->performSpecialKeyCombo(SdlInputHandler::KeyComboToggleMinimize);
        break;
    case SDLK_6:
        m_InputHandler->performSpecialKeyCombo(SdlInputHandler::KeyComboQuit);
        break;
    }

    updateStatusOverlay();
    return true;
}

void Session::updateStatusOverlay()
{
    QByteArray dynamicText;
    if (m_QuickHudVisible) {
        const char* clipboardState = m_ClipboardManager && !m_ClipboardPaused ? "ON" : "OFF";
        dynamicText = QStringLiteral(
                    "Quick HUD [Clipboard: %1 | Ext: %2 | Multi-Display: %3]\n"
                    "[1] Mouse Mode  [2] Pause/Resume Clipboard  [3] Stats  [4] Fullscreen\n"
                    "[5] Minimize  [6] Disconnect  [Esc] Close")
                .arg(clipboardState, m_ExtendedClipboardActive ? "ON" : "OFF",
                     (m_CombinedDisplayActive || m_PerMonitorActive) ? "ON" : "OFF").toUtf8();
    }
    else if (m_Reconnecting) {
        const QString progress = QStringLiteral("(attempt %1/%2), press Esc to cancel")
                .arg(m_ReconnectPolicy.attempt())
                .arg(ReconnectPolicy::k_MaxAttempts);
        dynamicText = (m_ReconnectCountdownSeconds > 0 ?
                    QStringLiteral("Connection lost - reconnecting in %1s %2")
                        .arg(m_ReconnectCountdownSeconds).arg(progress) :
                    QStringLiteral("Connection lost - reconnecting now %1").arg(progress)).toUtf8();

        // The overlay is drawn with video frames, which stop when we disconnect
        SDL_SetWindowTitle(m_Window, dynamicText.constData());
    }
    else if (!m_MonitorFailures.isEmpty()) {
        dynamicText = m_MonitorFailures.join(QStringLiteral("\n")).toUtf8();
    }

    const char* text = nullptr;
    if (!dynamicText.isEmpty()) {
        text = dynamicText.constData();
    }
    else if (!m_DropStatusMessage.isEmpty()) {
        text = m_DropStatusMessage.constData();
    }
    else if (m_MouseEmulationRefCount > 0) {
        text = "Gamepad mouse mode active\nLong press Start to deactivate";
    }
    else if (!m_StreamStartWarning.isEmpty()) {
        text = m_StreamStartWarning.constData();
    }
    else if (m_ConnectionPoor) {
        text = m_StreamConfig.bitrate > 5000 ?
                "Slow connection to PC\nReduce your bitrate" : "Poor connection to PC";
    }

    if (text) {
        m_OverlayManager.updateOverlayText(Overlay::OverlayStatusUpdate, text);
    }
    m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, text != nullptr);
}

class AsyncConnectionStartThread : public QThread
{
public:
    AsyncConnectionStartThread(Session* session, bool reconnecting = false) :
        QThread(nullptr),
        m_Session(session),
        m_IsReconnecting(reconnecting)
    {
        setObjectName("Async Conn Start");
    }

    void run() override
    {
        m_Session->m_AsyncConnectionSuccess = m_Session->startConnectionAsync(m_IsReconnecting);
    }

    Session* m_Session;
    bool m_IsReconnecting;
};

static uint64_t getMonotonicMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool Session::pollReconnectCancelled()
{
    if (m_IsSecondary && productivity::isSecondaryStdinClosed()) {
        m_UserRequestedQuit = true;
    }

    SDL_PumpEvents();

    // Take only the events that can cancel. Window and controller events stay
    // queued for the main loop to process after we reconnect.
    SDL_Event event;
    while (SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_QUIT, SDL_QUIT) > 0) {
        m_UserRequestedQuit = true;
    }
    while (SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_KEYDOWN, SDL_KEYUP) > 0) {
        if (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE) {
            m_UserRequestedQuit = true;
        }
    }

    // Don't replay mouse input made against a frozen picture
    SDL_FlushEvents(SDL_MOUSEMOTION, SDL_MOUSEWHEEL);

    return m_UserRequestedQuit;
}

bool Session::tryReconnect(int errorCode)
{
    if (!m_Preferences->autoReconnect || m_UserRequestedQuit ||
            !m_ReconnectPolicy.onTerminated(errorCode, getMonotonicMs())) {
        return false;
    }

    const QByteArray windowTitle = SDL_GetWindowTitle(m_Window);
    m_Reconnecting = true;
    m_QuickHudVisible = false;
    m_DropStatusMessage.clear();
    m_InputHandler->raiseAllKeys();
    m_InputHandler->releaseAllEmulatedMouseButtons();

    bool connected = false;
    bool firstAttempt = true;
    const int staggerMs = m_IsSecondary ?
        productivity::reconnectStaggerMs(m_MonitorIndex) : 0;
    while (!connected && !m_UserRequestedQuit) {
        const int delayMs = m_ReconnectPolicy.beginAttempt();
        if (delayMs < 0) {
            break;
        }
        const int waitMs = delayMs + (firstAttempt ? staggerMs : 0);
        firstAttempt = false;
        QElapsedTimer delay;
        delay.start();
        while (!pollReconnectCancelled() && delay.elapsed() < waitMs) {
            const int remainingSeconds = (waitMs - static_cast<int>(delay.elapsed()) + 999) / 1000;
            if (m_ReconnectCountdownSeconds != remainingSeconds) {
                m_ReconnectCountdownSeconds = remainingSeconds;
                updateStatusOverlay();
            }
            SDL_Delay(20);
        }
        m_ReconnectCountdownSeconds = 0;
        if (m_UserRequestedQuit) {
            break;
        }
        updateStatusOverlay();

        // Release everything tied to the old connection. After a failed attempt
        // there is nothing left to release and these calls do nothing.
        stopClipboardManager();
        SDL_LockMutex(m_DecoderLock);
        delete m_VideoDecoder;
        m_VideoDecoder = nullptr;
        SDL_UnlockMutex(m_DecoderLock);
        LiStopConnection();

        m_ConnectionPoor = false;
        m_StreamStartWarning.clear();
        m_CombinedDisplayActive = false;
        m_InputHandler->setCombinedDisplayMode(false, m_StreamConfig.width, m_StreamConfig.height);

        // The message counters used as AES-GCM nonces restart with each
        // connection, so the key must never be reused.
        generateRemoteInputKey();

        AsyncConnectionStartThread thread(this, true);
        thread.start();
        while (!thread.wait(20)) {
            if (pollReconnectCancelled()) {
                // LiStartConnection() clears earlier interrupts, so keep asking
                LiInterruptConnection();
            }
        }
        connected = m_AsyncConnectionSuccess && !m_UserRequestedQuit;
    }

    m_Reconnecting = false;
    SDL_SetWindowTitle(m_Window, windowTitle.constData());

    if (connected) {
        m_ReconnectPolicy.onConnected(getMonotonicMs());

        // Ask the main loop to create a decoder for the new stream
        SDL_Event event = {};
        event.type = SDL_RENDER_DEVICE_RESET;
        SDL_PushEvent(&event);
    }
    updateStatusOverlay();
    return connected;
}

QVector<productivity::HostDisplay> Session::fetchDisplayList(NvHTTP& http, QString* error)
{
    for (int attempt = 0;; ++attempt) {
        try {
            QVector<productivity::HostDisplay> list = http.getDisplayList();
            if (error != nullptr) {
                error->clear();
            }
            return list;
        }
        catch (const GfeHttpResponseException& e) {
            const int retryDelay = e.getStatusCode() == 503 ?
                productivity::busyRetryDelayMs(attempt) : -1;
            if (retryDelay >= 0 && !m_UserRequestedQuit.load()) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Host display list is busy (503); retrying");
                QThread::msleep(retryDelay);
                continue;
            }
            if (error != nullptr) {
                *error = e.toQString();
            }
            return {};
        }
        catch (const QtNetworkReplyException& e) {
            const int retryDelay = e.getHttpStatusCode() == 503 ?
                productivity::busyRetryDelayMs(attempt) : -1;
            if (retryDelay >= 0 && !m_UserRequestedQuit.load()) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Host display list is busy (503); retrying");
                QThread::msleep(retryDelay);
                continue;
            }
            if (error != nullptr) {
                *error = e.toQString();
            }
            return {};
        }
        catch (const std::exception& e) {
            if (error != nullptr) {
                *error = QString::fromUtf8(e.what());
            }
            return {};
        }
    }
}

// Called in a non-main thread
bool Session::startConnectionAsync(bool reconnecting)
{
    const auto reportError = [this, reconnecting](const QString& text) {
        if (reconnecting) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Reconnection failed: %s", qPrintable(text));
        }
        else {
            reportLaunchError(text);
        }
    };

    const auto firstStreamWarning = m_LaunchWarnings.size();

    NvAddress activeAddress;
    uint16_t activeHttpsPort = 0;
    QSslCertificate serverCert;
    bool isCaTrusted = false;
    int currentGameId = 0;
    bool isNvidiaServerSoftware = false;
    bool foundSupportedResolution = false;
    bool enableGameOptimizations = false;
    QByteArray siAppVersion;
    int serverCodecModeSupport = 0;
    QByteArray siGfeVersion;
    {
        QReadLocker lock(&m_Computer->lock);
        activeAddress = m_Computer->activeAddress;
        activeHttpsPort = m_Computer->activeHttpsPort;
        serverCert = m_Computer->serverCert;
        isCaTrusted = m_Computer->isCaTrustedIdentity();
        currentGameId = m_Computer->currentGameId;
        isNvidiaServerSoftware = m_Computer->isNvidiaServerSoftware;
        if (isNvidiaServerSoftware) {
            // GFE will set all settings to 720p60 if it doesn't recognize
            // the chosen resolution. Avoid that by disabling SOPS when it
            // is not streaming a supported resolution.
            enableGameOptimizations = false;
            for (const NvDisplayMode &mode : std::as_const(m_Computer->displayModes)) {
                if (mode.width == m_StreamConfig.width &&
                        mode.height == m_StreamConfig.height) {
                    foundSupportedResolution = true;
                    enableGameOptimizations = m_Preferences->gameOptimizations;
                    break;
                }
            }
        }
        else {
            // Always send SOPS to Sunshine because we may repurpose the
            // option to control whether the display mode is adjusted
            enableGameOptimizations = m_Preferences->gameOptimizations;
        }
        siAppVersion = m_Computer->appVersion.toUtf8();
        serverCodecModeSupport = m_Computer->serverCodecModeSupport;
        if (!m_Computer->gfeVersion.isEmpty()) {
            siGfeVersion = m_Computer->gfeVersion.toUtf8();
        }
    }

    if (foundSupportedResolution) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Found host supported resolution: %dx%d",
                    m_StreamConfig.width, m_StreamConfig.height);
    }

    // The UI should have ensured the old game was already quit
    // if we decide to stream a different game.
    Q_ASSERT(reconnecting ||
             currentGameId == 0 ||
             currentGameId == m_App.id);

    const bool separateMode =
        m_Preferences->displayMode == StreamingPreferences::DM_SEPARATE;
    const bool displayRequested =
        separateMode || !m_DisplayId.isEmpty() || m_IsSecondary;
    bool sendDisplay = false;
    if (separateMode) {
        sendDisplay = !m_HostUnsupportedPerMonitor;
    }
    else if (!m_DisplayId.isEmpty()) {
        sendDisplay = true;
    }
    if (m_IsSecondary && !m_HostUnsupportedPerMonitor) {
        sendDisplay = true;
    }

    QString rtspSessionUrl;
    QByteArray bulkToken;
    productivity::HostDisplayAssignment assignment;
    auto startAppWithRetry = [&](NvHTTP& http, const QString& verb, bool sendDisplayNow,
                                 productivity::HostDisplayAssignment* outAssignment) {
        for (int attempt = 0;; ++attempt) {
            try {
                http.startApp(verb,
                              isNvidiaServerSoftware,
                              m_App.id, &m_StreamConfig,
                              enableGameOptimizations,
                              m_Preferences->playAudioOnHost && !m_IsSecondary,
                              m_InputHandler->getAttachedGamepadMask(),
                              !m_Preferences->multiController,
                              rtspSessionUrl,
                              m_DisplayId,
                              sendDisplayNow,
                              m_IsSecondary,
                              outAssignment,
                              &bulkToken);
                return;
            }
            catch (const GfeHttpResponseException& e) {
                const int retryDelay = e.getStatusCode() == 503 ?
                    productivity::busyRetryDelayMs(attempt) : -1;
                if (retryDelay >= 0 && !m_UserRequestedQuit.load()) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Host launch is busy (503); retrying");
                    QThread::msleep(retryDelay);
                    continue;
                }
                throw;
            }
            catch (const QtNetworkReplyException& e) {
                const int retryDelay = e.getHttpStatusCode() == 503 ?
                    productivity::busyRetryDelayMs(attempt) : -1;
                if (retryDelay >= 0 && !m_UserRequestedQuit.load()) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Host launch is busy (503); retrying");
                    QThread::msleep(retryDelay);
                    continue;
                }
                throw;
            }
        }
    };

    try {
        NvHTTP http(activeAddress,
                    activeHttpsPort,
                    serverCert,
                    !isNvidiaServerSoftware,
                    nullptr,
                    isCaTrusted);
        if (reconnecting) {
            // Polling is stopped while streaming, so our saved state predates
            // this session. The host refuses to launch an app that is running.
            currentGameId = http.getCurrentGame(http.getServerInfo(NvHTTP::NVLL_ERROR, true));
            if (currentGameId != 0 && currentGameId != m_App.id) {
                reportError(tr("Host returned error: %1").arg(tr("Another app is running")));
                return false;
            }
        }
        startAppWithRetry(http, currentGameId != 0 ? "resume" : "launch",
                          sendDisplay, &assignment);
    } catch (const GfeHttpResponseException& e) {
        reportError(tr("Host returned error: %1").arg(e.toQString()));
        return false;
    } catch (const QtNetworkReplyException& e) {
        reportError(e.toQString());
        return false;
    }

    m_LaunchAssignment = assignment;
    if (!assignment.present && displayRequested && !m_HostUnsupportedPerMonitor) {
        // Element absent is the host-too-old signal. Use normal single-display
        // behavior and never start children or use virtual-desktop coordinates.
        m_HostUnsupportedPerMonitor = true;
        m_DisplayId.clear();
        clearPerMonitorPlan();
        m_StreamConfig.width = m_Preferences->width;
        m_StreamConfig.height = m_Preferences->height;
        m_StreamConfig.bitrate = m_Preferences->bitrateKbps;
        if (!m_IsSecondary) {
            emitLaunchWarning(tr("This host is too old for per-monitor streaming; using normal single-display mode."));
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Host did not return ProductivityDisplay; using single-display mode");
        }
    }
    else if (assignment.present) {
        m_HostUnsupportedPerMonitor = false;
        m_DisplayId = QString::fromStdString(assignment.id);
        if (!m_HostDisplays.empty()) {
            for (std::size_t i = 0; i < m_HostDisplays.size(); ++i) {
                if (QString::fromStdString(m_HostDisplays[i].id) == m_DisplayId) {
                    m_AssignedHostIndex = static_cast<int>(i);
                    break;
                }
            }
            if (m_AssignedHostIndex >= 0 &&
                static_cast<std::size_t>(m_AssignedHostIndex) < m_HostDisplays.size() &&
                m_HostDisplays[static_cast<std::size_t>(m_AssignedHostIndex)].id ==
                    assignment.id) {
                productivity::HostDisplay& assigned =
                    m_HostDisplays[static_cast<std::size_t>(m_AssignedHostIndex)];
                assigned.id = assignment.id;
                assigned.bounds = assignment.bounds;
                assigned.hasGeometry = true;
                if (assigned.name.empty()) {
                    assigned.name = assignment.id;
                }
                m_DisplayMapping = productivity::mapDisplays(m_HostDisplays, m_LocalDisplays);
                updateDisplayPlanFlags();
            }
        }
        applyPinnedStreamBudget();
    }
    else if (separateMode) {
        clearPerMonitorPlan();
    }

    QByteArray hostnameStr = activeAddress.address().toUtf8();

    SERVER_INFORMATION hostInfo;
    LiInitializeServerInformation(&hostInfo);
    hostInfo.address = hostnameStr.data();
    hostInfo.serverInfoAppVersion = siAppVersion.data();
    hostInfo.serverCodecModeSupport = serverCodecModeSupport;

    // Older GFE versions didn't have this field
    if (!siGfeVersion.isEmpty()) {
        hostInfo.serverInfoGfeVersion = siGfeVersion.data();
    }

    // Older GFE and Sunshine versions didn't have this field
    QByteArray rtspSessionUrlStr;
    if (!rtspSessionUrl.isEmpty()) {
        rtspSessionUrlStr = rtspSessionUrl.toUtf8();
        hostInfo.rtspSessionUrl = rtspSessionUrlStr.data();
    }

    if (m_Preferences->packetSize != 0) {
        // Override default packet size and remote streaming detection
        // NB: Using STREAM_CFG_AUTO will cap our packet size at 1024 for remote hosts.
        m_StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
        m_StreamConfig.packetSize = m_Preferences->packetSize;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using custom packet size: %d bytes",
                    m_Preferences->packetSize);
    }
    else {
        // Use 1392 byte video packets by default
        m_StreamConfig.packetSize = 1392;

        // getAddressReachability() does network I/O, so we only attempt to check
        // reachability if we've already contacted the PC successfully.
        switch (NvComputer::getAddressReachability(activeAddress)) {
        case NvComputer::RI_LAN:
            // This address is on-link, so treat it as a local address
            // even if it's not in RFC 1918 space or it's an IPv6 address.
            m_StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
            break;
        case NvComputer::RI_VPN:
            // It looks like our route to this PC is over a VPN, so cap at 1024 bytes.
            // Treat it as remote even if the target address is in RFC 1918 address space.
            m_StreamConfig.streamingRemotely = STREAM_CFG_REMOTE;
            m_StreamConfig.packetSize = 1024;
            break;
        default:
            // If we don't have reachability info, let moonlight-common-c decide.
            m_StreamConfig.streamingRemotely = STREAM_CFG_AUTO;
            break;
        }
    }

    // If the user has chosen YUV444 without adjusting the bitrate but the host doesn't
    // support YUV444 streaming, use the default non-444 bitrate for the stream instead.
    // This should provide equivalent image quality for YUV420 as the stream would have
    // had if the host supported YUV444 (though obviously with 4:2:0 subsampling).
    // If the user has adjusted the bitrate from default, we'll assume they really wanted
    // that value and not second guess them.
    if (m_Preferences->enableYUV444 &&
        m_Preferences->autoAdjustBitrate &&
        !(m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_YUV444)) {
        int defaultYuv444Bitrate = StreamingPreferences::getDefaultBitrate(m_StreamConfig.width,
                                                                           m_StreamConfig.height,
                                                                           m_StreamConfig.fps,
                                                                           true);
        int maxSliderBitrate = m_Preferences->unlockBitrate ? 500000 : 150000;
        int clampedYuv444Bitrate = qBound(500, defaultYuv444Bitrate, maxSliderBitrate);

        if (m_StreamConfig.bitrate == defaultYuv444Bitrate ||
            m_StreamConfig.bitrate == clampedYuv444Bitrate) {
            int defaultYuv420Bitrate = StreamingPreferences::getDefaultBitrate(m_StreamConfig.width,
                                                                               m_StreamConfig.height,
                                                                               m_StreamConfig.fps,
                                                                               false);
            m_StreamConfig.bitrate = qMin(m_StreamConfig.bitrate, qMax(500, defaultYuv420Bitrate));
        }
    }

    int err = LiStartConnection(&hostInfo, &m_StreamConfig, &k_ConnCallbacks,
                                &m_VideoCallbacks, &m_AudioCallbacks,
                                NULL, 0, NULL, 0);
    if (err != 0) {
        // We already displayed an error dialog in the stage failure
        // listener.
        return false;
    }

    // /displaylist is only available while this client owns a running
    // stream, so fetch it after the primary connection is established.
    if (!reconnecting && !m_HostUnsupportedPerMonitor && m_HostDisplays.empty() &&
        (separateMode || !m_DisplayId.isEmpty() || m_IsSecondary)) {
        QString listError;
        QVector<productivity::HostDisplay> fetched;
        try {
            NvHTTP listHttp(activeAddress,
                            activeHttpsPort,
                            serverCert,
                            !isNvidiaServerSoftware,
                            nullptr,
                            isCaTrusted);
            fetched = fetchDisplayList(listHttp, &listError);
        }
        catch (const GfeHttpResponseException& e) {
            listError = e.toQString();
        }
        catch (const QtNetworkReplyException& e) {
            listError = e.toQString();
        }
        catch (const std::exception& e) {
            listError = QString::fromUtf8(e.what());
        }

        if (!fetched.isEmpty()) {
            m_HostDisplays.clear();
            m_HostDisplays.reserve(static_cast<std::size_t>(fetched.size()));
            for (const productivity::HostDisplay& display : fetched) {
                m_HostDisplays.push_back(display);
            }
            if (m_LaunchAssignment.present) {
                m_DisplayId = QString::fromStdString(m_LaunchAssignment.id);
            }
            chooseAssignedHostDisplay();
            if (m_LaunchAssignment.present && m_AssignedHostIndex >= 0 &&
                static_cast<std::size_t>(m_AssignedHostIndex) < m_HostDisplays.size() &&
                m_HostDisplays[static_cast<std::size_t>(m_AssignedHostIndex)].id ==
                    m_LaunchAssignment.id) {
                productivity::HostDisplay& assigned =
                    m_HostDisplays[static_cast<std::size_t>(m_AssignedHostIndex)];
                assigned.id = m_LaunchAssignment.id;
                assigned.bounds = m_LaunchAssignment.bounds;
                assigned.hasGeometry = true;
                if (assigned.name.empty()) {
                    assigned.name = m_LaunchAssignment.id;
                }
            }
            m_DisplayMapping = productivity::mapDisplays(m_HostDisplays, m_LocalDisplays);
            m_DisplayListLoaded = true;
            updateDisplayPlanFlags();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Fetched %d host display(s); assigned index %d",
                        static_cast<int>(m_HostDisplays.size()), m_AssignedHostIndex);
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Unable to fetch host display list: %s",
                        listError.toUtf8().constData());
            if (!m_IsSecondary && separateMode) {
                emitLaunchWarning(tr("This host did not return a display list; streaming its primary display only."));
            }
        }
    }

    // The Qt view already showed the validation warnings before Session::start().
    if (!m_IsSecondary && m_Preferences->displayMode == StreamingPreferences::DM_COMBINED) {
        int combinedWidth, combinedHeight;
        if ((LiGetHostFeatureFlags() & LI_FF_COMBINED_DISPLAY_V1) &&
                LiGetCurrentStreamDimensions(&combinedWidth, &combinedHeight)) {
            m_CombinedDisplayActive = true;
            m_StreamConfig.width = combinedWidth;
            m_StreamConfig.height = combinedHeight;
            m_InputHandler->setCombinedDisplayMode(true, combinedWidth, combinedHeight);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Combined multi-display streaming active: %dx%d", combinedWidth, combinedHeight);
        }
        else {
            emitLaunchWarning(tr("This host does not support combined-display streaming. Using its normal single-display mode."));
        }
    }

    const bool bulkClipboardEnabled = !m_IsSecondary && m_Preferences->shareClipboard &&
                                      LiIsClipboardNegotiated();
    startBulkConnection(activeAddress, activeHttpsPort, serverCert,
                        bulkToken, bulkClipboardEnabled);

#ifdef Q_OS_WIN32
    if (!m_IsSecondary && m_Preferences->shareClipboard) {
        if (LiIsClipboardNegotiated()) {
            const bool extendedFormats = LiIsClipboardExtendedFormatsNegotiated();
            std::lock_guard<std::mutex> lock(m_ClipboardMutex);
            m_ClipboardManager = std::make_unique<ClipboardManager>();
            if (m_ClipboardManager->start(extendedFormats, m_BulkConnection.get())) {
                m_ExtendedClipboardActive = extendedFormats;
                SDL_EventState(SDL_DROPFILE, SDL_ENABLE);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Encrypted native clipboard sync active");
            }
            else {
                const auto error = QString::fromStdString(m_ClipboardManager->lastStartError());
                emitLaunchWarning(error.isEmpty() ?
                                  tr("Native clipboard synchronization could not start on this client.") :
                                  tr("Clipboard sync could not start on this client: %1").arg(error));
                m_ClipboardManager.reset();
            }
        }
        else {
            emitLaunchWarning(tr("This host does not support encrypted native clipboard synchronization."));
        }
    }
#endif

    for (auto i = firstStreamWarning; i < m_LaunchWarnings.size(); ++i) {
        const auto warning = m_LaunchWarnings.at(i).toUtf8();
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "%s", warning.constData());
        if (!m_StreamStartWarning.isEmpty()) {
            m_StreamStartWarning += '\n';
        }
        m_StreamStartWarning += warning;
    }

    if (m_IsSecondary) {
        std::fputs("PRODUCTIVITY_READY\n", stdout);
        std::fflush(stdout);
    }

    if (!reconnecting) {
        emit connectionStarted();
    }
    return true;
}

void Session::flushWindowEvents()
{
    // Pump events to ensure all pending OS events are posted
    SDL_PumpEvents();

    // Insert a barrier to discard any additional window events.
    // We don't use SDL_FlushEvent() here because it could cause
    // important events to be lost.
    m_FlushingWindowEventsRef++;

    // This event will cause us to set m_FlushingWindowEvents back to false.
    SDL_Event flushEvent = {};
    flushEvent.type = SDL_USEREVENT;
    flushEvent.user.code = SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER;
    SDL_PushEvent(&flushEvent);
}

void Session::setShouldExit(bool quitHostApp)
{
    // If the caller has explicitly asked us to quit the host app,
    // override whatever the preferences say and do it. If the
    // caller doesn't override to force quit, let the preferences
    // dictate what we do.
    if (quitHostApp) {
        m_Preferences->quitAppAfter = true;
    }

    m_ShouldExit = true;
}

void Session::start()
{
    // Wait for any old session to finish cleanup
    s_ActiveSessionSemaphore.acquire();

    // Discard any stale session events left over from a previous session
    drainPendingSessionEvents();

    // We're now active
    s_ActiveSession = this;

    // Initialize the gamepad code with our preferences
    // NB: m_InputHandler must be initialize before starting the connection.
    m_InputHandler = new SdlInputHandler(*m_Preferences, m_StreamConfig.width, m_StreamConfig.height);

    if (m_IsSecondary) {
        productivity::startSecondaryStdinWatcher();
        productivity::setSecondaryStdinCloseHandler([this]() {
            m_UserRequestedQuit.store(true, std::memory_order_relaxed);
            SDL_Event quitEvent = {};
            quitEvent.type = SDL_QUIT;
            quitEvent.quit.timestamp = SDL_GetTicks();
            SDL_PushEvent(&quitEvent);
        });
        if (m_UserRequestedQuit.load() || productivity::isSecondaryStdinClosed()) {
            dispatchDeferredCleanup();
            return;
        }
    }

    // Kick off the async connection thread then return to the caller to pump the event loop
    auto thread = new AsyncConnectionStartThread(this);
    QObject::connect(thread, &QThread::finished, this, &Session::exec);
    QObject::connect(thread, &QThread::finished, thread, &QThread::deleteLater);
    thread->start();
}

QStringList Session::buildChildBaseArguments()
{
    QStringList processArgs = QCoreApplication::arguments();
    if (!processArgs.isEmpty()) {
        processArgs.removeFirst();
    }

    bool hasStreamAction = false;
    for (const QString& arg : std::as_const(processArgs)) {
        if (arg.compare("stream", Qt::CaseInsensitive) == 0) {
            hasStreamAction = true;
            break;
        }
    }

    QStringList args;
    if (hasStreamAction) {
        args = processArgs;
        for (int i = 0; i < args.size();) {
            const QString& arg = args.at(i);
            if (arg == "--display" || arg == "--display-map") {
                args.removeAt(i);
                if (i < args.size()) {
                    args.removeAt(i);
                }
            }
            else if (arg == "--secondary" ||
                     arg.startsWith("--display=") ||
                     arg.startsWith("--display-map=")) {
                args.removeAt(i);
            }
            else {
                ++i;
            }
        }
    }
    else {
        QString host;
        {
            QReadLocker lock(&m_Computer->lock);
            if (!m_Computer->activeAddress.isNull()) {
                host = m_Computer->activeAddress.toString();
            }
            if (host.isEmpty()) {
                host = m_Computer->uuid;
            }
            if (host.isEmpty()) {
                host = m_Computer->name;
            }
        }
        args << "stream" << host << m_App.name;
    }
    return args;
}

void Session::startMonitorProcesses()
{
    if (m_ChildrenStarted) {
        return;
    }
    m_ChildrenStarted = true;
    if (m_IsSecondary ||
        m_Preferences->displayMode != StreamingPreferences::DM_SEPARATE ||
        !m_LaunchAssignment.present ||
        m_HostDisplays.empty() || !m_DisplayListLoaded) {
        return;
    }

    const QString displayMap = QString::fromStdString(
        productivity::serializeDisplayMap(m_HostDisplays, m_LocalDisplays, m_DisplayMapping));
    QVector<MonitorChildSpec> children;
    int childIndex = 1;
    for (std::size_t i = 0; i < m_HostDisplays.size(); ++i) {
        if (static_cast<int>(i) == m_AssignedHostIndex) {
            continue;
        }
        const productivity::HostDisplay& host = m_HostDisplays[i];
        MonitorChildSpec spec;
        spec.displayId = QString::fromStdString(host.id);
        spec.displayName = QString::fromStdString(host.name.empty() ? host.id : host.name);
        spec.childIndex = childIndex++;
        spec.extraArgs << "--display" << spec.displayId
                       << "--display-map" << displayMap
                       << "--secondary";
        children.append(spec);
    }
    if (children.isEmpty()) {
        return;
    }

    m_MonitorProcesses = std::make_unique<MonitorProcesses>();
    m_MonitorProcesses->start(QCoreApplication::applicationFilePath(),
                              buildChildBaseArguments(),
                              children,
                              [](const QString& displayId,
                                 const QString& displayName,
                                 const QString& reason) {
        auto* payload = new MonitorFailurePayload{displayId, displayName, reason};
        SDL_Event event = {};
        event.type = SDL_USEREVENT;
        event.user.code = SDL_CODE_MONITOR_FAILED;
        event.user.data1 = payload;
        SDL_PushEvent(&event);
    },
                              [](bool quitAndExit) {
        auto* payload = new ChildQuitPayload{quitAndExit};
        SDL_Event event = {};
        event.type = SDL_USEREVENT;
        event.user.code = SDL_CODE_CHILD_QUIT;
        event.user.data1 = payload;
        SDL_PushEvent(&event);
    });
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Starting %d monitor child process(es)", static_cast<int>(children.size()));
}

void Session::stopMonitorProcesses()
{
    if (m_MonitorProcesses) {
        m_MonitorProcesses->stop();
        m_MonitorProcesses.reset();
    }
}

void Session::handleMonitorFailure(const QString& displayId,
                                   const QString& displayName,
                                   const QString& reason)
{
    const QString label = displayName.isEmpty() ? displayId : displayName;
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Monitor %s failed: %s",
                 label.toUtf8().constData(), reason.toUtf8().constData());
    m_MonitorFailures.append(tr("Monitor %1 failed: %2").arg(label, reason));
    updateStatusOverlay();
}

void Session::interrupt()
{
    m_UserRequestedQuit.store(true, std::memory_order_relaxed);

    // Stop any connection in progress
    LiInterruptConnection();

    // Inject a quit event to our SDL event loop
    SDL_Event event;
    event.type = SDL_QUIT;
    event.quit.timestamp = SDL_GetTicks();
    SDL_PushEvent(&event);
}

void Session::dispatchDeferredCleanup()
{
    // Stop clipboard production before common-c begins its teardown. Callbacks
    // arriving afterwards are discarded by clClipboardReceived().
    stopClipboardManager();

    // Ending the primary session ends every secondary monitor process. The
    // stdin close also handles the case where this process is killed.
    productivity::setSecondaryStdinCloseHandler(nullptr);
    stopMonitorProcesses();

    // Interrupt the connection immediately so moonlight-common-c does not
    // spawn new termination callbacks before LiStopConnection() runs.
    LiInterruptConnection();

    // Destroy the input handler now. This must be destroyed
    // before allowing the UI to continue execution or it could
    // interfere with SdlGamepadKeyNavigation.
    delete m_InputHandler;
    m_InputHandler = nullptr;

    // Destroy the decoder, since this must be done on the main thread.
    // NB: This must happen before LiStopConnection() for pull-based
    // decoders.
    SDL_LockMutex(m_DecoderLock);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    SDL_UnlockMutex(m_DecoderLock);

    // This must be called after the decoder is deleted, because
    // the renderer may want to interact with the window.
    if (m_Window != nullptr) {
        SDL_DestroyWindow(m_Window);
        m_Window = nullptr;
    }

    // Discard any stale session events before returning to the Qt GUI.
    drainPendingSessionEvents();

    SDL_QuitSubSystem(SDL_INIT_VIDEO);

    // Transfer ownership away from QML GC so deferred cleanup cannot UAF this
    // Session after StreamSegue is popped and destroyed by StackView.
    QQmlEngine::setObjectOwnership(this, QQmlEngine::CppOwnership);

    // Cleanup can take a while, so dispatch it to a worker thread.
    // When it is complete, it will release our s_ActiveSessionSemaphore
    // reference.
    QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this));
}

void Session::exec()
{
    // A secondary child exits as soon as the primary closes its stdin pipe.
    if (m_IsSecondary &&
        (m_UserRequestedQuit.load() || productivity::isSecondaryStdinClosed())) {
        dispatchDeferredCleanup();
        return;
    }

    // If the connection failed, clean up and abort the connection.
    if (!m_AsyncConnectionSuccess) {
        dispatchDeferredCleanup();
        return;
    }

    // Pump the Qt event loop one last time before we create our SDL window
    // This is sometimes necessary for the QML code to process any signals
    // we've emitted from the async connection thread.
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QCoreApplication::sendPostedEvents();
    m_ReconnectPolicy.onConnected(getMonotonicMs());

    if (m_LaunchAssignment.present ||
        (!m_HostDisplays.empty() && !m_LocalDisplays.empty())) {
        m_InputHandler->setProductivityDisplayMap(m_HostDisplays, m_LocalDisplays,
                                                  m_DisplayMapping, m_LaunchAssignment);
    }

    int x, y, width, height;
    if (m_CombinedDisplayActive) {
        SDL_Rect desktopUnion = {};
        bool haveBounds = false;
        for (int i = 0; i < SDL_GetNumVideoDisplays(); i++) {
            SDL_Rect bounds;
            if (SDL_GetDisplayBounds(i, &bounds) != 0) {
                continue;
            }
            if (!haveBounds) {
                desktopUnion = bounds;
                haveBounds = true;
            }
            else {
                int left = SDL_min(desktopUnion.x, bounds.x);
                int top = SDL_min(desktopUnion.y, bounds.y);
                int right = SDL_max(desktopUnion.x + desktopUnion.w, bounds.x + bounds.w);
                int bottom = SDL_max(desktopUnion.y + desktopUnion.h, bounds.y + bounds.h);
                desktopUnion = {left, top, right - left, bottom - top};
            }
        }
        if (!haveBounds || desktopUnion.w <= 0 || desktopUnion.h <= 0) {
            reportLaunchError(tr("Unable to determine local display bounds; combined-display streaming cannot start."));
            dispatchDeferredCleanup();
            return;
        }
        x = desktopUnion.x;
        y = desktopUnion.y;
        width = desktopUnion.w;
        height = desktopUnion.h;
    }
    else if (m_PerMonitorActive && !m_LocalDisplays.empty()) {
        int localIndex = -1;
        if (m_AssignedHostIndex >= 0 &&
            static_cast<std::size_t>(m_AssignedHostIndex) < m_DisplayMapping.hostToLocal.size()) {
            localIndex = m_DisplayMapping.hostToLocal[static_cast<std::size_t>(m_AssignedHostIndex)];
        }
        if (localIndex < 0 || static_cast<std::size_t>(localIndex) >= m_LocalDisplays.size()) {
            m_ExtraMovableWindow = true;
            localIndex = productivity::primaryLocalIndex(m_LocalDisplays);
        }
        if (localIndex >= 0 && static_cast<std::size_t>(localIndex) < m_LocalDisplays.size()) {
            const int sdlDisplay = m_LocalDisplays[static_cast<std::size_t>(localIndex)].index;
            getWindowDimensionsForDisplay(sdlDisplay, m_StreamConfig.width,
                                          m_StreamConfig.height, false, x, y, width, height);
            if (m_ExtraMovableWindow) {
                SDL_Rect usable;
                if (SDL_GetDisplayUsableBounds(sdlDisplay, &usable) == 0) {
                    x = usable.x + (std::max)(0, (usable.w - width) / 2);
                    y = usable.y + (std::max)(0, (usable.h - height) / 2);
                }
            }
        }
        else {
            getWindowDimensions(m_StreamConfig.width, m_StreamConfig.height,
                                false, x, y, width, height);
        }
    }
    else {
        getWindowDimensions(m_StreamConfig.width, m_StreamConfig.height, false, x, y, width, height);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Initial window dimensions: %dx%d", width, height);

    const bool separateFullscreen =
        m_Preferences->displayMode == StreamingPreferences::DM_SEPARATE &&
        m_LaunchAssignment.present && !m_ExtraMovableWindow;
    const bool startFullScreen = separateFullscreen ||
                                 (m_IsFullScreen && !m_CombinedDisplayActive &&
                                  !m_ExtraMovableWindow);
    const Uint32 fullScreenFlag =
        separateFullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : m_FullScreenFlag;

#ifdef STEAM_LINK
    // We need a little delay before creating the window or we will trigger some kind
    // of graphics driver bug on Steam Link that causes a jagged overlay to appear in
    // the top right corner randomly.
    SDL_Delay(500);
#endif

    // Request at least 8 bits per color for GL
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);

    // Disable depth and stencil buffers
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);

    // We always want a resizable window with High DPI enabled
    Uint32 defaultWindowFlags = SDL_WINDOW_ALLOW_HIGHDPI;
    if (m_CombinedDisplayActive) {
        // Do not use exclusive fullscreen or WS_THICKFRAME: one continuous borderless
        // surface spans every monitor cleanly without Windows clamping or top borders.
        defaultWindowFlags |= SDL_WINDOW_BORDERLESS;
    }
    else {
        defaultWindowFlags |= SDL_WINDOW_RESIZABLE;
    }

    // If we're starting in windowed mode and the Moonlight GUI is maximized or
    // minimized, match that with the streaming window.
    if (!startFullScreen && m_QtWindow != nullptr && !m_CombinedDisplayActive) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        // Qt 5.10+ can propagate multiple states together
        if (m_QtWindow->windowStates() & Qt::WindowMaximized) {
            defaultWindowFlags |= SDL_WINDOW_MAXIMIZED;
        }
        if (m_QtWindow->windowStates() & Qt::WindowMinimized) {
            defaultWindowFlags |= SDL_WINDOW_MINIMIZED;
        }
#else
        // Qt 5.9 only supports a single state at a time
        if (m_QtWindow->windowState() == Qt::WindowMaximized) {
            defaultWindowFlags |= SDL_WINDOW_MAXIMIZED;
        }
        else if (m_QtWindow->windowState() == Qt::WindowMinimized) {
            defaultWindowFlags |= SDL_WINDOW_MINIMIZED;
        }
#endif
    }

    // We use only the computer name on macOS to match Apple conventions where the
    // app name is featured in the menu bar and the document name is in the title bar.
    QString computerName;
    {
        QReadLocker lock(&m_Computer->lock);
        computerName = m_Computer->name;
    }
#ifdef Q_OS_DARWIN
    std::string windowName = computerName.toStdString();
#else
    std::string windowName = QString(computerName + " - Moonlight").toStdString();
#endif

    m_Window = SDL_CreateWindow(windowName.c_str(),
                                x,
                                y,
                                width,
                                height,
                                defaultWindowFlags | StreamUtils::getPlatformWindowFlags());
    if (!m_Window) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "SDL_CreateWindow() failed with platform flags: %s",
                    SDL_GetError());

        m_Window = SDL_CreateWindow(windowName.c_str(),
                                    x,
                                    y,
                                    width,
                                    height,
                                    defaultWindowFlags);
        if (!m_Window) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_CreateWindow() failed: %s",
                         SDL_GetError());

            dispatchDeferredCleanup();
            return;
        }
    }

    if (m_CombinedDisplayActive) {
        // Re-apply the exact virtual desktop union in case Windows adjusted the initial
        // CreateWindow rect across monitors with negative coordinates or mixed DPI.
        SDL_SetWindowPosition(m_Window, x, y);
        SDL_SetWindowSize(m_Window, width, height);
    }

    m_InputHandler->setWindow(m_Window);

    QSvgRenderer svgIconRenderer(QString(":/res/moonlight.svg"));
    QImage svgImage(ICON_SIZE, ICON_SIZE, QImage::Format_RGBA8888);
    svgImage.fill(0);

    QPainter svgPainter(&svgImage);
    svgIconRenderer.render(&svgPainter);
    SDL_Surface* iconSurface = SDL_CreateRGBSurfaceWithFormatFrom((void*)svgImage.constBits(),
                                                                  svgImage.width(),
                                                                  svgImage.height(),
                                                                  32,
                                                                  4 * svgImage.width(),
                                                                  SDL_PIXELFORMAT_RGBA32);
#ifndef Q_OS_DARWIN
    // Other platforms seem to preserve our Qt icon when creating a new window.
    if (iconSurface != nullptr) {
        // This must be called before entering full-screen mode on Windows
        // or our icon will not persist when toggling to windowed mode
        SDL_SetWindowIcon(m_Window, iconSurface);
    }
#endif

    // Exclusive single-monitor modes are incompatible with a continuous combined desktop.
    if (!m_CombinedDisplayActive && !separateFullscreen) {
        updateOptimalWindowDisplayMode();
    }

    // Enter full screen if requested. Combined mode already covers all local displays,
    // and extra host monitors always open as normal movable windows.
    if (startFullScreen) {
        SDL_SetWindowFullscreen(m_Window, fullScreenFlag);
    }

    bool needsFirstEnterCapture = false;
    bool needsPostDecoderCreationCapture = false;

    // Avoid capturing the mouse initially for windowed relative mode.
    // We still capture in windowed absolute mode because it doesn't
    // constrain the motion of the cursor. This allows the user to
    // easily reposition or resize the window.
    if ((startFullScreen || m_CombinedDisplayActive) || m_Preferences->absoluteMouseMode) {
        // HACK: For Wayland, we wait until we get the first SDL_WINDOWEVENT_ENTER
        // event where it seems to work consistently on GNOME. For other platforms,
        // especially where SDL may call SDL_RecreateWindow(), we must only capture
        // after the decoder is created.
        if (strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0) {
            // Native Wayland: Capture on SDL_WINDOWEVENT_ENTER
            needsFirstEnterCapture = true;
        }
        else {
            // X11/XWayland: Capture after decoder creation
            needsPostDecoderCreationCapture = true;
        }
    }

    // Disable the screen saver if requested
    if (m_Preferences->keepAwake) {
        SDL_DisableScreenSaver();
    }

    // Hide Qt's fake mouse cursor on EGLFS systems
    if (QGuiApplication::platformName() == "eglfs") {
        QGuiApplication::setOverrideCursor(QCursor(Qt::BlankCursor));
    }

    // Set timer resolution to 1 ms on Windows for greater
    // sleep precision and more accurate callback timing.
    SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "1");

    int currentDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);

    // Now that we're about to stream, any SDL_QUIT event is expected
    // unless it comes from the connection termination callback where
    // (m_UnexpectedTermination is set back to true).
    m_UnexpectedTermination = false;

    // Start rich presence to indicate we're in game
    RichPresenceManager presence(*m_Preferences, m_App.name);

    // Toggle the stats overlay if requested by the user
    m_OverlayManager.setOverlayState(Overlay::OverlayDebug, m_Preferences->showPerformanceOverlay);

    // Switch to async logging mode when we enter the SDL loop
    StreamUtils::enterAsyncLoggingMode();

    if (!m_IsSecondary &&
        m_Preferences->displayMode == StreamingPreferences::DM_SEPARATE) {
        startMonitorProcesses();
    }

    QElapsedTimer streamWarningTimer;
    QElapsedTimer dropStatusTimer;

    // Hijack this thread to be the SDL main thread. We have to do this
    // because we want to suspend all Qt processing until the stream is over.
    SDL_Event event;
    for (;;) {
        if (streamWarningTimer.isValid() && streamWarningTimer.hasExpired(5000)) {
            streamWarningTimer.invalidate();
            m_StreamStartWarning.clear();
            updateStatusOverlay();
        }
        if (dropStatusTimer.isValid() && dropStatusTimer.hasExpired(3000)) {
            dropStatusTimer.invalidate();
            m_DropStatusMessage.clear();
            updateStatusOverlay();
        }

#if SDL_VERSION_ATLEAST(2, 0, 18) && !defined(STEAM_LINK)
        // SDL 2.0.18 has a proper wait event implementation that uses platform
        // support to block on events rather than polling on Windows, macOS, X11,
        // and Wayland. It will fall back to 1 ms polling if a joystick is
        // connected, so we don't use it for STEAM_LINK to ensure we only poll
        // every 10 ms.
        //
        // NB: This behavior was introduced in SDL 2.0.16, but had a few critical
        // issues that could cause indefinite timeouts, delayed joystick detection,
        // and other problems.
        if (!SDL_WaitEventTimeout(&event, 1000)) {
            presence.runCallbacks();
            continue;
        }
#else
        // We explicitly use SDL_PollEvent() and SDL_Delay() because
        // SDL_WaitEvent() has an internal SDL_Delay(10) inside which
        // blocks this thread too long for high polling rate mice and high
        // refresh rate displays.
        if (!SDL_PollEvent(&event)) {
#ifndef STEAM_LINK
            SDL_Delay(1);
#else
            // Waking every 1 ms to process input is too much for the low performance
            // ARM core in the Steam Link, so we will wait 10 ms instead.
            SDL_Delay(10);
#endif
            presence.runCallbacks();
            continue;
        }
#endif
        if (event.type == SDL_DROPFILE) {
            QStringList droppedPaths;
            bool haveBufferedEvent = false;
            for (;;) {
                if (event.drop.file != nullptr) {
                    const QString path = QString::fromUtf8(event.drop.file);
                    if (!path.isEmpty()) {
                        droppedPaths.append(path);
                    }
                }
                SDL_free(event.drop.file);

                if (!SDL_PollEvent(&event)) {
                    break;
                }
                if (event.type != SDL_DROPFILE) {
                    haveBufferedEvent = true;
                    break;
                }
            }

            bool synced = false;
            {
                std::lock_guard<std::mutex> lock(m_ClipboardMutex);
                if (m_ClipboardManager) {
                    synced = m_ClipboardManager->sendDroppedPaths(droppedPaths);
                }
            }
            if (synced) {
                m_DropStatusMessage = tr("Synced %1 dropped item(s) to host clipboard — press Ctrl+V on host")
                        .arg(droppedPaths.size()).toUtf8();
                dropStatusTimer.restart();
                updateStatusOverlay();
            }

            if (!haveBufferedEvent) {
                presence.runCallbacks();
                continue;
            }
        }

        switch (event.type) {
        case SDL_QUIT:
            m_UserRequestedQuit.store(true, std::memory_order_relaxed);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Quit event received");
            goto DispatchDeferredCleanup;

        case SDL_USEREVENT:
            switch (event.user.code) {
            case SDL_CODE_CONNECTION_TERMINATED:
            {
                const int errorCode = static_cast<int>(reinterpret_cast<intptr_t>(event.user.data1));
                if (!tryReconnect(errorCode)) {
                    if (!m_UserRequestedQuit) {
                        handleConnectionTerminated(errorCode);
                    }
                    goto DispatchDeferredCleanup;
                }
                if (m_StreamStartWarning.isEmpty()) {
                    streamWarningTimer.invalidate();
                }
                else {
                    streamWarningTimer.start();
                }
                break;
            }
            case SDL_CODE_CONNECTION_STATUS:
                m_ConnectionPoor = reinterpret_cast<intptr_t>(event.user.data1) == CONN_STATUS_POOR;
                updateStatusOverlay();
                break;
            case SDL_CODE_MONITOR_FAILED:
            {
                auto* failure = static_cast<MonitorFailurePayload*>(event.user.data1);
                if (failure != nullptr) {
                    handleMonitorFailure(failure->displayId, failure->displayName,
                                         failure->reason);
                    delete failure;
                }
                break;
            }
            case SDL_CODE_CHILD_QUIT:
            {
                auto* quit = static_cast<ChildQuitPayload*>(event.user.data1);
                const bool quitAndExit = quit != nullptr && quit->quitAndExit;
                delete quit;
                handleChildQuit(quitAndExit);
                break;
            }
            case SDL_CODE_FRAME_READY:
                if (m_VideoDecoder != nullptr) {
                    m_VideoDecoder->renderFrameOnMainThread();
                }
                break;
            case SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER:
                m_FlushingWindowEventsRef--;
                break;
            case SDL_CODE_GAMECONTROLLER_RUMBLE:
                m_InputHandler->rumble((uint16_t)(uintptr_t)event.user.data1,
                                       (uint16_t)((uintptr_t)event.user.data2 >> 16),
                                       (uint16_t)((uintptr_t)event.user.data2 & 0xFFFF));
                break;
            case SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS:
                m_InputHandler->rumbleTriggers((uint16_t)(uintptr_t)event.user.data1,
                                               (uint16_t)((uintptr_t)event.user.data2 >> 16),
                                               (uint16_t)((uintptr_t)event.user.data2 & 0xFFFF));
                break;
            case SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE:
                m_InputHandler->setMotionEventState((uint16_t)(uintptr_t)event.user.data1,
                                                    (uint8_t)((uintptr_t)event.user.data2 >> 16),
                                                    (uint16_t)((uintptr_t)event.user.data2 & 0xFFFF));
                break;
            case SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED:
                m_InputHandler->setControllerLED((uint16_t)(uintptr_t)event.user.data1,
                                                 (uint8_t)((uintptr_t)event.user.data2 >> 16),
                                                 (uint8_t)((uintptr_t)event.user.data2 >> 8),
                                                 (uint8_t)((uintptr_t)event.user.data2));
                break;
            case SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS:
                m_InputHandler->setAdaptiveTriggers((uint16_t)(uintptr_t)event.user.data1,
                                                    (DualSenseOutputReport *)event.user.data2);
                break;
            case SDL_CODE_MOUSE_EMULATION_TICK:
                m_InputHandler->handleMouseEmulationTick((int)(uintptr_t)event.user.data1);
                break;
            case SDL_CODE_TOUCH_TIMER:
                m_InputHandler->handleTouchTimerExpired((uintptr_t)event.user.data1);
                break;
            default:
                SDL_assert(false);
            }
            break;

        case SDL_WINDOWEVENT:
            // Early handling of some events
            switch (event.window.event) {
            case SDL_WINDOWEVENT_FOCUS_LOST:
                if (m_Preferences->muteOnFocusLoss) {
                    m_AudioMuted.store(true, std::memory_order_relaxed);
                }
                m_InputHandler->notifyFocusLost();
                break;
            case SDL_WINDOWEVENT_FOCUS_GAINED:
                if (m_Preferences->muteOnFocusLoss) {
                    m_AudioMuted.store(false, std::memory_order_relaxed);
                }
                m_InputHandler->notifyFocusGained();
                break;
            case SDL_WINDOWEVENT_LEAVE:
                m_InputHandler->notifyMouseLeave();
                break;
            }

            presence.runCallbacks();

            // Capture the mouse on SDL_WINDOWEVENT_ENTER if needed
            if (needsFirstEnterCapture && event.window.event == SDL_WINDOWEVENT_ENTER) {
                m_InputHandler->setCaptureActive(true);
                needsFirstEnterCapture = false;
            }

            // We want to recreate the decoder for resizes (full-screen toggles) and the initial shown event.
            // We use SDL_WINDOWEVENT_SIZE_CHANGED rather than SDL_WINDOWEVENT_RESIZED because the latter doesn't
            // seem to fire when switching from windowed to full-screen on X11.
            if (event.window.event != SDL_WINDOWEVENT_SIZE_CHANGED &&
                (event.window.event != SDL_WINDOWEVENT_SHOWN || m_VideoDecoder != nullptr)) {
                // Check that the window display hasn't changed. If it has, we want
                // to recreate the decoder to allow it to adapt to the new display.
                // This will allow Pacer to pull the new display refresh rate.
#if SDL_VERSION_ATLEAST(2, 0, 18)
                // On SDL 2.0.18+, there's an event for this specific situation
                if (event.window.event != SDL_WINDOWEVENT_DISPLAY_CHANGED) {
                    break;
                }
#else
                // Prior to SDL 2.0.18, we must check the display index for each window event
                if (SDL_GetWindowDisplayIndex(m_Window) == currentDisplayIndex) {
                    break;
                }
#endif
            }
#ifdef Q_OS_WIN32
            // We can get a resize event after being minimized. Recreating the renderer at that time can cause
            // us to start drawing on the screen even while our window is minimized. Minimizing on Windows also
            // moves the window to -32000, -32000 which can cause a false window display index change. Avoid
            // that whole mess by never recreating the decoder if we're minimized.
            if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
                break;
            }
#endif

            if (m_FlushingWindowEventsRef > 0) {
                // Ignore window events for renderer reset if flushing
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Dropping window event during flush: %d (%d %d)",
                            event.window.event,
                            event.window.data1,
                            event.window.data2);
                break;
            }

            // Allow the renderer to handle the state change without being recreated
            if (m_VideoDecoder) {
                bool forceRecreation = false;

                WINDOW_STATE_CHANGE_INFO windowChangeInfo = {};
                windowChangeInfo.window = m_Window;

                if (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    windowChangeInfo.stateChangeFlags |= WINDOW_STATE_CHANGE_SIZE;

                    windowChangeInfo.width = event.window.data1;
                    windowChangeInfo.height = event.window.data2;
                }

                int newDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);
                if (newDisplayIndex != currentDisplayIndex) {
                    windowChangeInfo.stateChangeFlags |= WINDOW_STATE_CHANGE_DISPLAY;

                    windowChangeInfo.displayIndex = newDisplayIndex;

                    // If the refresh rates have changed, we will need to go through the full
                    // decoder recreation path to ensure Pacer is switched to the new display
                    // and that we apply any V-Sync disablement rules that may be needed for
                    // this display.
                    SDL_DisplayMode oldMode, newMode;
                    if (SDL_GetCurrentDisplayMode(currentDisplayIndex, &oldMode) < 0 ||
                            SDL_GetCurrentDisplayMode(newDisplayIndex, &newMode) < 0 ||
                            oldMode.refresh_rate != newMode.refresh_rate) {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "Forcing renderer recreation due to refresh rate change between displays");
                        forceRecreation = true;
                    }
                }

                if (!forceRecreation && m_VideoDecoder->notifyWindowChanged(&windowChangeInfo)) {
                    // Update the window display mode based on our current monitor
                    // NB: Avoid a useless modeset by only doing this if it changed.
                    if (newDisplayIndex != currentDisplayIndex) {
                        currentDisplayIndex = newDisplayIndex;
                        if (!m_CombinedDisplayActive && !separateFullscreen) {
                            updateOptimalWindowDisplayMode();
                        }
                    }

                    // After a window resize, we need to reset the pointer lock region
                    m_InputHandler->updatePointerRegionLock();

                    break;
                }
            }

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Recreating renderer for window event: %d (%d %d)",
                        event.window.event,
                        event.window.data1,
                        event.window.data2);

            // Fall through
        case SDL_RENDER_DEVICE_RESET:

            if (event.type != SDL_WINDOWEVENT) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Recreating renderer by internal request: %d",
                            event.type);
            }

            SDL_LockMutex(m_DecoderLock);

            // Destroy the old decoder
            delete m_VideoDecoder;

            // Insert a barrier to discard any additional window events
            // that could cause the renderer to be and recreated again.
            // We don't use SDL_FlushEvent() here because it could cause
            // important events to be lost.
            flushWindowEvents();

            // Update the window display mode based on our current monitor
            // NB: Avoid a useless modeset by only doing this if it changed.
            if (currentDisplayIndex != SDL_GetWindowDisplayIndex(m_Window)) {
                currentDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);
                if (!m_CombinedDisplayActive && !separateFullscreen) {
                    updateOptimalWindowDisplayMode();
                }
            }

            // Now that the old decoder is dead, flush any events it may
            // have queued to reset itself (if this reset was the result
            // of device loss or an internal error).
            SDL_PumpEvents();
            SDL_FlushEvent(SDL_RENDER_DEVICE_RESET);

            {
                // If the stream exceeds the display refresh rate (plus some slack),
                // forcefully disable V-sync to allow the stream to render faster
                // than the display.
                int displayHz = StreamUtils::getDisplayRefreshRate(m_Window);
                bool enableVsync = m_Preferences->enableVsync;
                if (displayHz + 5 < m_StreamConfig.fps) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "Disabling V-sync because refresh rate limit exceeded");
                    enableVsync = false;
                }

                // Choose a new decoder (hopefully the same one, but possibly
                // not if a GPU was removed or something).
                if (!chooseDecoder(m_Preferences->videoDecoderSelection,
                                   m_Preferences->rendererSelection,
                                   m_Window, m_ActiveVideoFormat, m_ActiveVideoWidth,
                                   m_ActiveVideoHeight, m_ActiveVideoFrameRate,
                                   enableVsync,
                                   enableVsync && m_Preferences->framePacing,
                                   false,
                                   s_ActiveSession->m_VideoDecoder)) {
                    SDL_UnlockMutex(m_DecoderLock);
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                 "Failed to recreate decoder after reset");
                    m_UnexpectedTermination = true;
                    reportLaunchError(tr("Unable to initialize video decoder. Please check your streaming settings and try again."));
                    goto DispatchDeferredCleanup;
                }

                // As of SDL 2.0.12, SDL_RecreateWindow() doesn't carry over mouse capture
                // or mouse hiding state to the new window. By capturing after the decoder
                // is set up, this ensures the window re-creation is already done.
                if (needsPostDecoderCreationCapture) {
                    m_InputHandler->setCaptureActive(true);
                    needsPostDecoderCreationCapture = false;
                }
            }

            // Start the timeout only after the renderer can show the warning.
            if (!m_StreamStartWarning.isEmpty() && !streamWarningTimer.isValid()) {
                streamWarningTimer.start();
            }
            updateStatusOverlay();

            // Request an IDR frame to complete the reset
            LiRequestIdrFrame();

            // Set HDR mode. We may miss the callback if we're in the middle
            // of recreating our decoder at the time the HDR transition happens.
            m_VideoDecoder->setHdrMode(LiGetCurrentHostDisplayHdrMode());

            // After a window resize, we need to reset the pointer lock region
            m_InputHandler->updatePointerRegionLock();

            SDL_UnlockMutex(m_DecoderLock);
            break;

        case SDL_KEYUP:
        case SDL_KEYDOWN:
            presence.runCallbacks();
            m_InputHandler->handleKeyEvent(&event.key);
            break;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
            presence.runCallbacks();
            m_InputHandler->handleMouseButtonEvent(&event.button);
            break;
        case SDL_MOUSEMOTION:
            m_InputHandler->handleMouseMotionEvent(&event.motion);
            break;
        case SDL_MOUSEWHEEL:
            m_InputHandler->handleMouseWheelEvent(&event.wheel);
            break;
        case SDL_CONTROLLERAXISMOTION:
            m_InputHandler->handleControllerAxisEvent(&event.caxis);
            break;
        case SDL_CONTROLLERBUTTONDOWN:
        case SDL_CONTROLLERBUTTONUP:
            presence.runCallbacks();
            m_InputHandler->handleControllerButtonEvent(&event.cbutton);
            break;
#if SDL_VERSION_ATLEAST(2, 0, 14)
        case SDL_CONTROLLERSENSORUPDATE:
            m_InputHandler->handleControllerSensorEvent(&event.csensor);
            break;
        case SDL_CONTROLLERTOUCHPADDOWN:
        case SDL_CONTROLLERTOUCHPADUP:
        case SDL_CONTROLLERTOUCHPADMOTION:
            m_InputHandler->handleControllerTouchpadEvent(&event.ctouchpad);
            break;
#endif
#if SDL_VERSION_ATLEAST(2, 24, 0)
        case SDL_JOYBATTERYUPDATED:
            m_InputHandler->handleJoystickBatteryEvent(&event.jbattery);
            break;
#endif
        case SDL_CONTROLLERDEVICEADDED:
        case SDL_CONTROLLERDEVICEREMOVED:
            m_InputHandler->handleControllerDeviceEvent(&event.cdevice);
            break;
        case SDL_JOYDEVICEADDED:
            m_InputHandler->handleJoystickArrivalEvent(&event.jdevice);
            break;
        case SDL_FINGERDOWN:
        case SDL_FINGERMOTION:
        case SDL_FINGERUP:
            m_InputHandler->handleTouchFingerEvent(&event.tfinger);
            break;
        case SDL_DISPLAYEVENT:
            switch (event.display.event) {
            case SDL_DISPLAYEVENT_CONNECTED:
            case SDL_DISPLAYEVENT_DISCONNECTED:
                m_InputHandler->updatePointerRegionLock();
                break;
            }
            break;
        }
    }

DispatchDeferredCleanup:
    m_QuickHudVisible = false;
    m_ReconnectCountdownSeconds = 0;

    // Switch back to synchronous logging mode
    StreamUtils::exitAsyncLoggingMode();

    // Uncapture the mouse and hide the window immediately,
    // so we can return to the Qt GUI ASAP.
    m_InputHandler->setCaptureActive(false);
    SDL_EnableScreenSaver();
    SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "0");
    if (QGuiApplication::platformName() == "eglfs") {
        QGuiApplication::restoreOverrideCursor();
    }

    // Raise any keys and emulated mouse buttons that are still down
    m_InputHandler->raiseAllKeys();
    m_InputHandler->releaseAllEmulatedMouseButtons();

    // Propagate state changes from the SDL window back to the Qt window
    //
    // NB: We're making a conscious decision not to propagate the maximized
    // or normal state of the window here. The thinking is that users may
    // routinely maximize the streaming window simply to view the stream
    // in a larger window, but they don't necessarily want the UI in such
    // a large window.
    if (!m_IsSecondary && !m_IsFullScreen && !separateFullscreen &&
        m_QtWindow != nullptr && m_Window != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
            m_QtWindow->setWindowStates(m_QtWindow->windowStates() | Qt::WindowMinimized);
        }
        else if (m_QtWindow->windowStates() & Qt::WindowMinimized) {
            m_QtWindow->setWindowStates(m_QtWindow->windowStates() & ~Qt::WindowMinimized);
        }
#else
        if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
            m_QtWindow->setWindowState(Qt::WindowMinimized);
        }
        else if (m_QtWindow->windowState() & Qt::WindowMinimized) {
            m_QtWindow->setWindowState(Qt::WindowNoState);
        }
#endif
    }

    if (iconSurface != nullptr) {
        SDL_FreeSurface(iconSurface);
    }

    dispatchDeferredCleanup();
}
