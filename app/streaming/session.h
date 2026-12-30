#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#include <QByteArray>
#include <QSemaphore>
#include <QQuickWindow>
#include <QStringList>
#include <QVector>

#include <Limelight.h>
#include <opus_multistream.h>
#include "backend/nvcomputer.h"
#include "settings/streamingpreferences.h"
#include "input/input.h"
#include "video/decoder.h"
#include "audio/renderers/renderer.h"
#include "video/overlaymanager.h"

#include "clipboardmanager.h"
#include "bulkconnection.h"
#include "displaymap.h"
#include "reconnectpolicy.h"

class MonitorProcesses;
class NvHTTP;

class Session : public QObject
{
    Q_OBJECT

    friend class SdlInputHandler;
    friend class DeferredSessionCleanupTask;
    friend class AsyncConnectionStartThread;

public:
    explicit Session(QSharedPointer<NvComputer> computer, NvApp& app, StreamingPreferences *preferences = nullptr);
    virtual ~Session();

    Q_INVOKABLE bool initialize(QQuickWindow* qtWindow);
    Q_INVOKABLE void start();
    Q_INVOKABLE void interrupt();
    Q_PROPERTY(QStringList launchWarnings MEMBER m_LaunchWarnings NOTIFY launchWarningsChanged);

    static
    void getDecoderInfo(SDL_Window* window,
                        bool& isHardwareAccelerated, bool& isFullScreenOnly,
                        bool& isHdrSupported, QSize& maxResolution);

    static Session* get()
    {
        return s_ActiveSession;
    }

    Overlay::OverlayManager& getOverlayManager()
    {
        return m_OverlayManager;
    }

    void flushWindowEvents();

    void toggleQuickHud();
    bool isQuickHudVisible() const;
    bool handleQuickHudKey(SDL_Keycode key);

    void setShouldExit(bool quitHostApp = false);

signals:
    void stageStarting(QString stage);

    void stageFailed(QString stage, int errorCode, QString failingPorts);

    void connectionStarted();

    void displayLaunchError(QString text);

    void quitStarting();

    void sessionFinished(int portTestResult);

    void launchWarningsChanged();

private:
    void exec();

    void handleConnectionTerminated(int errorCode);

    void dispatchDeferredCleanup();

    // Reconnection attempts log failures instead of queueing error dialogs that
    // would appear after a later attempt has already succeeded.
    bool startConnectionAsync(bool reconnecting);

    void generateRemoteInputKey();

    // Returns true once the stream is running again.
    bool tryReconnect(int errorCode);

    // Returns true if the user asked to stop while we were offline.
    bool pollReconnectCancelled();

    bool validateLaunch(SDL_Window* testWindow);

    void emitLaunchWarning(QString text);

    void reportLaunchError(const QString& text);

    void loadLocalDisplays();

    void chooseAssignedHostDisplay();

    void updateDisplayPlanFlags();

    void clearPerMonitorPlan();

    void applyMappedStreamBudget();

    void applyPinnedStreamBudget();

    QVector<productivity::HostDisplay> fetchDisplayList(NvHTTP& http, QString* error);

    void startMonitorProcesses();

    void stopMonitorProcesses();

    QStringList buildChildBaseArguments();

    void handleMonitorFailure(const QString& displayId, const QString& displayName,
                              const QString& reason);

    void handleChildQuit(bool quitAndExit);

    IAudioRenderer* createAudioRenderer(const POPUS_MULTISTREAM_CONFIGURATION opusConfig);

    bool initializeAudioRenderer();

    bool testAudio(int audioConfiguration);

    int getAudioRendererCapabilities(int audioConfiguration);

    void getWindowDimensions(int desiredWidth, int desiredHeight, bool onlyPixelPerfect,
                             int& x, int& y,
                             int& width, int& height);

    void getWindowDimensionsForDisplay(int displayIndex,
                                       int desiredWidth, int desiredHeight, bool onlyPixelPerfect,
                                       int& x, int& y,
                                       int& width, int& height);

    void toggleFullscreen();

    void notifyMouseEmulationMode(bool enabled);
    void updateStatusOverlay();
    void stopClipboardManager();
    void startBulkConnection(const NvAddress& address, uint16_t httpsPort,
                             const QSslCertificate& serverCertificate,
                             const QByteArray& token, bool clipboardEnabled);

    void updateOptimalWindowDisplayMode();

    static
    bool chooseDecoder(StreamingPreferences::VideoDecoderSelection vds,
                       StreamingPreferences::RendererSelection renderer,
                       SDL_Window* window, int videoFormat, int width, int height,
                       int frameRate, bool enableVsync, bool enableFramePacing,
                       bool testOnly,
                       IVideoDecoder*& chosenDecoder);

    static
    void clStageStarting(int stage);

    static
    void clStageFailed(int stage, int errorCode);

    static
    void clConnectionTerminated(int errorCode);

    static
    void clRumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor);

    static
    void clConnectionStatusUpdate(int connectionStatus);

    static
    void clSetHdrMode(bool enabled);

    static
    void clRumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger);

    static
    void clSetMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz);

    static
    void clSetControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b);

    static
    void clSetAdaptiveTriggers(uint16_t controllerNumber, uint8_t eventFlags, uint8_t typeLeft, uint8_t typeRight, uint8_t *left, uint8_t *right);

    static
    void clClipboardReceived(uint32_t formatId, uint64_t totalBytes, int fd);

#ifdef Q_OS_WIN32
    static
    void clClipboardBufferReceived(uint32_t format, const void* data, size_t length);
#endif

    static
    int arInit(int audioConfiguration,
               const POPUS_MULTISTREAM_CONFIGURATION opusConfig,
               void* arContext, int arFlags);

    static
    void arCleanup();

    static
    void arDecodeAndPlaySample(char* sampleData, int sampleLength);

    static
    int drSetup(int videoFormat, int width, int height, int frameRate, void*, int);

    static
    void drCleanup();

    static
    int drSubmitDecodeUnit(PDECODE_UNIT du);

    StreamingPreferences* m_Preferences;
    bool m_IsFullScreen;
    bool m_CombinedDisplayActive = false;
    STREAM_CONFIGURATION m_StreamConfig;
    DECODER_RENDERER_CALLBACKS m_VideoCallbacks;
    AUDIO_RENDERER_CALLBACKS m_AudioCallbacks;
    QSharedPointer<NvComputer> m_Computer;
    NvApp m_App;
    SDL_Window* m_Window;
    IVideoDecoder* m_VideoDecoder;
    SDL_mutex* m_DecoderLock;
    std::atomic<bool> m_AudioMuted;
    Uint32 m_FullScreenFlag;
    QQuickWindow* m_QtWindow;
    bool m_UnexpectedTermination;
    int m_TerminationErrorCode;
    SdlInputHandler* m_InputHandler;
    // Serializes native clipboard callbacks with manager startup and teardown.
    std::mutex m_ClipboardMutex;
    std::unique_ptr<ClipboardManager> m_ClipboardManager;
    std::unique_ptr<BulkConnection> m_BulkConnection;
    int m_MouseEmulationRefCount;
    bool m_ConnectionPoor = false;
    QByteArray m_StreamStartWarning;
    int m_FlushingWindowEventsRef;
    QStringList m_LaunchWarnings;
    bool m_ShouldExit;

    bool m_IsSecondary = false;
    bool m_DisplayListLoaded = false;
    bool m_ChildrenStarted = false;
    bool m_PerMonitorActive = false;
    bool m_ExtraMovableWindow = false;
    bool m_HostUnsupportedPerMonitor = false;
    int m_AssignedHostIndex = -1;
    int m_MonitorIndex = 0;
    QString m_DisplayId;
    std::vector<productivity::HostDisplay> m_HostDisplays;
    std::vector<productivity::LocalDisplay> m_LocalDisplays;
    productivity::DisplayMapping m_DisplayMapping;
    productivity::HostDisplayAssignment m_LaunchAssignment;
    std::unique_ptr<MonitorProcesses> m_MonitorProcesses;
    QStringList m_MonitorFailures;

    bool m_QuickHudVisible = false;
    bool m_ExtendedClipboardActive = false;
    bool m_ClipboardPaused = false;
    QByteArray m_DropStatusMessage;
    ReconnectPolicy m_ReconnectPolicy;
    std::atomic<bool> m_Reconnecting{false};
    std::atomic<bool> m_UserRequestedQuit{false};
    int m_ReconnectCountdownSeconds = 0;

    bool m_AsyncConnectionSuccess;
    int m_PortTestResults;

    int m_ActiveVideoFormat;
    int m_ActiveVideoWidth;
    int m_ActiveVideoHeight;
    int m_ActiveVideoFrameRate;

    OpusMSDecoder* m_OpusDecoder;
    IAudioRenderer* m_AudioRenderer;
    OPUS_MULTISTREAM_CONFIGURATION m_ActiveAudioConfig;
    OPUS_MULTISTREAM_CONFIGURATION m_OriginalAudioConfig;
    int m_AudioSampleCount;
    Uint32 m_DropAudioEndTime;

    Overlay::OverlayManager m_OverlayManager;

    static CONNECTION_LISTENER_CALLBACKS k_ConnCallbacks;
    static Session* s_ActiveSession;
    static QSemaphore s_ActiveSessionSemaphore;
};
