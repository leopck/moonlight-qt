#include "bulkconnection.h"

#include "backend/identitymanager.h"
#include "SDL_compat.h"

#include <Limelight.h>

#include <QElapsedTimer>
#include <QHostAddress>
#include <QMetaObject>
#include <QPointer>
#include <QScopedPointer>
#include <QTcpServer>
#include <QSslSocket>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <cstdio>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using productivity::bulk::ByteSink;
using productivity::bulk::ByteSource;
using productivity::bulk::ServiceIo;

int closeFd(int fd)
{
    if (fd < 0) {
        return 0;
    }
#ifdef Q_OS_WIN
    return _close(fd);
#else
    return ::close(fd);
#endif
}

int duplicateFd(int fd)
{
#ifdef Q_OS_WIN
    return _dup(fd);
#else
    return ::dup(fd);
#endif
}

class FdSource final : public ByteSource
{
public:
    explicit FdSource(int fd) : m_Fd(fd) {}
    ~FdSource() override { closeFd(m_Fd); }

    Result read(std::uint8_t* out, std::size_t capacity, std::size_t& size) override
    {
        size = 0;
        if (m_Fd < 0) {
            return Result::Error;
        }
        const unsigned int amount = static_cast<unsigned int>(
            (std::min)(capacity, static_cast<std::size_t>(64 * 1024)));
        int result;
        do {
#ifdef Q_OS_WIN
            result = _read(m_Fd, out, amount);
#else
            const ssize_t count = ::read(m_Fd, out, amount);
            result = static_cast<int>(count);
#endif
        } while (result < 0 && errno == EINTR);
        if (result < 0) {
            return Result::Error;
        }
        if (result == 0) {
            return Result::End;
        }
        size = static_cast<std::size_t>(result);
        return Result::Data;
    }

    int release()
    {
        const int result = m_Fd;
        m_Fd = -1;
        return result;
    }

private:
    int m_Fd;
};

class BufferSource final : public ByteSource
{
public:
    explicit BufferSource(std::vector<std::uint8_t>&& bytes) : bytes(std::move(bytes)) {}

    Result read(std::uint8_t* out, std::size_t capacity, std::size_t& size) override
    {
        if (position == bytes.size()) {
            size = 0;
            return Result::End;
        }
        size = (std::min)(capacity, bytes.size() - position);
        std::copy_n(bytes.data() + position, size, out);
        position += size;
        return Result::Data;
    }

    std::vector<std::uint8_t> bytes;
    std::size_t position = 0;
};

FILE* createTemporaryFile()
{
#ifdef Q_OS_WIN
    wchar_t tempDir[MAX_PATH + 1];
    const DWORD length = GetTempPathW(MAX_PATH + 1, tempDir);
    if (length == 0 || length > MAX_PATH) {
        return nullptr;
    }
    static std::atomic_uint serial = 0;
    const DWORD process = GetCurrentProcessId();
    for (unsigned int attempt = 0; attempt < 32; ++attempt) {
        const unsigned int sequence = serial.fetch_add(1, std::memory_order_relaxed);
        const ULONGLONG tick = GetTickCount64();
        wchar_t path[MAX_PATH + 64];
        const int written = _snwprintf_s(path, sizeof(path) / sizeof(path[0]), _TRUNCATE,
            L"%spcb-bulk-%lu-%llx-%u.tmp", tempDir, static_cast<unsigned long>(process),
            static_cast<unsigned long long>(tick), sequence);
        if (written <= 0) {
            return nullptr;
        }
        HANDLE handle = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) {
                continue;
            }
            return nullptr;
        }
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDWR | _O_BINARY);
        if (fd < 0) {
            CloseHandle(handle);
            return nullptr;
        }
        FILE* file = _fdopen(fd, "w+b");
        if (file == nullptr) {
            _close(fd);
            return nullptr;
        }
        return file;
    }
    return nullptr;
#else
    return std::tmpfile();
#endif
}

class TempFileSink final : public ByteSink
{
public:
    TempFileSink() : m_File(createTemporaryFile()) {}
    ~TempFileSink() override { abort(); }

    bool good() const { return m_File != nullptr; }

    bool write(const std::uint8_t* data, std::size_t size) override
    {
        return m_File != nullptr && std::fwrite(data, 1, size, m_File) == size;
    }

    bool finish() override
    {
        return m_File != nullptr && std::fflush(m_File) == 0 && std::fseek(m_File, 0, SEEK_SET) == 0;
    }

    void abort() noexcept override
    {
        if (m_File != nullptr) {
            std::fclose(m_File);
            m_File = nullptr;
        }
    }

    int releaseFd()
    {
        return m_File == nullptr ? -1 : duplicateFd(//
#ifdef Q_OS_WIN
            _fileno(m_File)
#else
            fileno(m_File)
#endif
        );
    }

private:
    FILE* m_File;
};

QString computeSpkiId(const QSslCertificate& cert)
{
    struct Deleter
    {
        static void cleanup(PSERVER_IDENTITY id) { LiFreeServerIdentity(id); }
    };
    if (cert.isNull()) {
        return {};
    }
    const QByteArray pem = cert.toPem();
    PSERVER_IDENTITY raw = nullptr;
    const int status = LiComputeServerIdentityFromCert(pem.constData(), nullptr, 0, &raw);
    QScopedPointer<SERVER_IDENTITY, Deleter> id(raw);
    return status == LI_SID_OK && id && id->serverId != nullptr ?
        QString::fromUtf8(id->serverId) : QString();
}

void reportService(const char* name, bool ready, const char* reason = nullptr)
{
    if (ready) {
        std::printf("PRODUCTIVITY_SERVICE %s ready\n", name);
    }
    else {
        std::printf("PRODUCTIVITY_SERVICE %s unavailable%s%s\n", name,
                    reason != nullptr ? " " : "", reason != nullptr ? reason : "");
    }
    std::fflush(stdout);
}

} // namespace

class BulkConnection::Worker final : public QObject
{
public:
    Worker(BulkConnection& owner, Config config, Callbacks callbacks) :
        m_Owner(owner), m_Config(std::move(config)), m_Callbacks(std::move(callbacks)) {}

    void initialize()
    {
        connectSocket();
        m_Watchdog.callOnTimeout(this, [this] { onWatchdog(); });
        m_Watchdog.start(m_Config.timings.watchdogIntervalMs);
        m_ReconnectTimer.callOnTimeout(this, [this] { connectSocket(); });
        m_ReconnectTimer.setSingleShot(true);
        m_PingTimer.callOnTimeout(this, [this] {
            if (m_Link) {
                m_Link->mux().ping(++m_PingCookie);
                pumpOutput();
            }
        });
        m_PingTimer.setSingleShot(false);
    }

    void shutdown()
    {
        m_ReconnectTimer.stop();
        m_Watchdog.stop();
        m_PingTimer.stop();
        dropConnection(false);
        if (m_MicServer) {
            m_MicServer->close();
        }
        const auto sockets = std::move(m_ServiceSockets);
        m_ServiceSockets.clear();
        for (const auto& entry : sockets) {
            if (entry.second != nullptr) {
                entry.second->abort();
                entry.second->deleteLater();
            }
        }
        m_Link.reset();
        abortPending();
        if (QThread* thread = QThread::currentThread()) {
            thread->quit();
        }
    }

    void processQueue()
    {
        std::deque<QueuedSend> pending;
        {
            std::lock_guard<std::mutex> lock(m_Owner.m_PendingMutex);
            pending.swap(m_Owner.m_Pending);
        }
        for (auto& item : pending) {
            if (!m_Link || !m_Owner.m_Up.load(std::memory_order_acquire) ||
                    m_Owner.m_Stopping.load(std::memory_order_acquire)) {
                abortQueued(std::move(item));
                continue;
            }
            std::unique_ptr<ByteSource> source;
            if (item.fd >= 0) {
                source = std::make_unique<FdSource>(item.fd);
                item.fd = -1;
            }
            else {
                source = std::move(item.source);
            }
            {
                std::lock_guard<std::mutex> lock(m_Owner.m_PendingMutex);
                m_Link->sendClipboard(item.serial, item.format, item.total, std::move(source));
            }
            pumpOutput();
        }
    }

private:
    class QtServiceIo final : public ServiceIo
    {
    public:
        explicit QtServiceIo(QTcpSocket* socket) : m_Socket(socket) {}

        Result read(std::uint8_t* out, std::size_t capacity, std::size_t& size) override
        {
            size = 0;
            if (m_Socket == nullptr) {
                return Result::Error;
            }
            if (m_Socket->bytesAvailable() == 0) {
                return m_Socket->state() == QAbstractSocket::UnconnectedState ?
                    Result::End : Result::WouldBlock;
            }
            const qint64 result = m_Socket->read(reinterpret_cast<char*>(out),
                static_cast<qint64>((std::min)(capacity, static_cast<std::size_t>(64 * 1024))));
            if (result < 0) {
                return Result::Error;
            }
            if (result == 0) {
                return m_Socket->state() == QAbstractSocket::UnconnectedState ?
                    Result::End : Result::WouldBlock;
            }
            size = static_cast<std::size_t>(result);
            return Result::Ok;
        }

        Result write(const std::uint8_t* data, std::size_t size,
                     std::size_t& written) override
        {
            written = 0;
            if (m_Socket == nullptr) {
                return Result::Error;
            }
            const qint64 backlog = m_Socket->bytesToWrite();
            if (backlog >= static_cast<qint64>(productivity::bulk::maximum_service_buffer)) {
                return Result::WouldBlock;
            }
            const qint64 offered = (std::min)(static_cast<qint64>(size),
                static_cast<qint64>(productivity::bulk::maximum_service_buffer) - backlog);
            const qint64 result = m_Socket->write(reinterpret_cast<const char*>(data), offered);
            if (result < 0) {
                return Result::Error;
            }
            written = static_cast<std::size_t>(result);
            return result == 0 ? Result::WouldBlock : Result::Ok;
        }

        void closeWrite() override
        {
            if (m_Socket == nullptr || !m_Socket->isValid()) {
                return;
            }
            m_WriteClosed = true;
            if (m_Socket->bytesToWrite() == 0) {
                shutdownWrite(m_Socket);
                return;
            }
            // Qt still holds the end of the data. Shutting down now would lose it.
            // The socket is its own receiver, so this survives the worker's disconnect().
            QTcpSocket* socket = m_Socket;
            QObject::connect(socket, &QTcpSocket::bytesWritten, socket, [socket](qint64) {
                if (socket->bytesToWrite() == 0 && socket->isValid()) {
                    shutdownWrite(socket);
                }
            });
        }

        void close() override
        {
            if (m_Socket == nullptr) {
                return;
            }
            if (m_WriteClosed && m_Socket->bytesToWrite() != 0) {
                // Complete data: let Qt deliver the rest before it closes.
                m_Socket->disconnectFromHost();
            }
            else {
                m_Socket->abort();
            }
        }

    private:
        static void shutdownWrite(QTcpSocket* socket)
        {
#ifdef Q_OS_WIN
            ::shutdown(static_cast<SOCKET>(socket->socketDescriptor()), SD_SEND);
#else
            ::shutdown(static_cast<int>(socket->socketDescriptor()), SHUT_WR);
#endif
        }

        QPointer<QTcpSocket> m_Socket;
        bool m_WriteClosed = false;
    };

    // Deletes a finished socket after it has delivered everything it accepted.
    static void releaseSocket(QTcpSocket* socket)
    {
        if (socket->state() != QAbstractSocket::ClosingState) {
            socket->abort();
            socket->deleteLater();
            return;
        }
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        // A helper that stops reading must not keep the socket forever.
        QTimer::singleShot(10000, socket, [socket] {
            socket->abort();
            socket->deleteLater();
        });
    }

    void connectSocket()
    {
        if (m_Owner.m_Stopping.load(std::memory_order_acquire) || m_Socket != nullptr ||
                m_Config.token.size() != 64 || m_Config.httpsPort == 0) {
            return;
        }
        m_AttemptElapsed.start();
        m_AttemptStarted = true;
        m_Socket = new QSslSocket(this);
        QSslConfiguration tls = IdentityManager::get()->getSslConfig();
        tls.setSslOption(QSsl::SslOptionDisableSessionTickets, true);
        tls.setSslOption(QSsl::SslOptionDisableSessionSharing, true);
        tls.setSslOption(QSsl::SslOptionDisableSessionPersistence, true);
        m_Socket->setSslConfiguration(tls);
        QSslSocket* socket = m_Socket;
        connect(socket, &QSslSocket::encrypted, this, [this, socket] {
            if (socket != m_Socket) {
                return;
            }
            // Microphone packets are small and must not wait to be combined.
            socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
            QString host = m_Config.hostName;
            const QHostAddress literal(host);
            if (literal.protocol() == QAbstractSocket::IPv6Protocol) {
                host = QLatin1Char('[') + host + QLatin1Char(']');
            }
            host += QLatin1Char(':') + QString::number(m_Config.httpsPort);
            const std::string request = productivity::bulk::buildUpgradeRequest(
                host.toUtf8().constData(), m_Config.token.constData());
            m_Response = productivity::bulk::HttpResponseParser{};
            m_Socket->write(request.data(), static_cast<qint64>(request.size()));
        });
        connect(socket, &QSslSocket::readyRead, this, [this, socket] {
            if (socket == m_Socket) {
                m_LastReceive.start();
                onReadyRead();
            }
        });
        connect(socket, &QSslSocket::bytesWritten, this, [this, socket](qint64) {
            if (socket == m_Socket) {
                pumpOutput();
            }
        });
        connect(socket, &QSslSocket::disconnected, this, [this, socket] {
            if (socket == m_Socket) {
                dropConnection(true);
            }
        });
        connect(socket, &QSslSocket::errorOccurred, this,
                [this, socket](QAbstractSocket::SocketError error) {
            if (socket == m_Socket && error != QAbstractSocket::RemoteHostClosedError) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Productivity bulk connection failed: %s",
                            socket->errorString().toUtf8().constData());
                socket->abort();
                dropConnection(true);
            }
        });
        connect(socket, &QSslSocket::sslErrors, this,
                [this](const QList<QSslError>& errors) {
            if (m_Config.serverCertificate.isNull()) {
                return;
            }
            bool exact = true;
            for (const QSslError& error : errors) {
                if (error.certificate() != m_Config.serverCertificate) {
                    exact = false;
                    break;
                }
            }
            if (exact) {
                m_Socket->ignoreSslErrors(errors);
                return;
            }
            const QList<QSslCertificate> chain = m_Socket->peerCertificateChain();
            if (chain.size() != 1 || chain.first().isNull()) {
                return;
            }
            bool renewed = true;
            for (const QSslError& error : errors) {
                if (error.certificate() != chain.first()) {
                    renewed = false;
                    break;
                }
            }
            const QString expected = computeSpkiId(m_Config.serverCertificate);
            if (renewed && !expected.isEmpty() && expected == computeSpkiId(chain.first())) {
                m_Socket->ignoreSslErrors(errors);
            }
        });
        m_Socket->connectToHostEncrypted(m_Config.hostName, m_Config.httpsPort);
    }

    void onReadyRead()
    {
        if (m_Socket == nullptr) {
            return;
        }
        const QByteArray bytes = m_Socket->readAll();
        const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.constData());
        std::size_t size = static_cast<std::size_t>(bytes.size());
        if (!m_Link) {
            std::size_t consumed = 0;
            const auto result = m_Response.receive(data, size, consumed);
            if (result == productivity::bulk::HttpParseResult::NeedMore) {
                return;
            }
            if (result != productivity::bulk::HttpParseResult::Complete ||
                    !m_Response.validUpgrade()) {
                if (result == productivity::bulk::HttpParseResult::Complete) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Productivity bulk upgrade refused with HTTP %d",
                                m_Response.status());
                }
                else {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "Invalid productivity bulk upgrade response");
                }
                m_Socket->abort();
                dropConnection(true);
                return;
            }
            makeLink();
            data += consumed;
            size -= consumed;
        }
        if (size != 0 && m_Link && !m_Link->mux().receive(data, size)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Productivity mux protocol error: %s",
                        m_Link->mux().last_error());
            m_Socket->abort();
            dropConnection(true);
            return;
        }
        pumpOutput();
        cleanupServices();
    }

    void makeLink()
    {
        productivity::bulk::ClipboardCallbacks callbacks;
        callbacks.make_sink = [this](std::uint32_t, std::uint64_t) -> std::unique_ptr<ByteSink> {
            if (!m_Config.clipboardEnabled) {
                return nullptr;
            }
            auto sink = std::make_unique<TempFileSink>();
            return sink->good() ? std::unique_ptr<ByteSink>(std::move(sink)) : nullptr;
        };
        callbacks.on_received = [this](std::uint32_t format, std::uint64_t total,
                                       std::unique_ptr<ByteSink> sink) {
            auto* file = static_cast<TempFileSink*>(sink.get());
            const int fd = file->releaseFd();
            if (fd >= 0 && m_Callbacks.onClipboard &&
                    !m_Owner.m_Stopping.load(std::memory_order_acquire)) {
                m_Callbacks.onClipboard(format, total, fd);
            }
            else {
                closeFd(fd);
            }
        };
        callbacks.on_send_aborted = [this](std::uint64_t serial, std::uint32_t format,
                                           std::uint64_t total, std::uint32_t,
                                           std::unique_ptr<ByteSource> source) {
            abortSource(serial, format, total, std::move(source));
        };
        m_Link = std::make_unique<productivity::bulk::Link>(productivity::Mux::Role::Client,
            std::move(callbacks),
            [this](std::uint32_t id, std::string_view service, std::string_view, bool)
                -> std::unique_ptr<ServiceIo> {
            if (service != "drive/1" && service != "print/1") {
                return nullptr;
            }
            const quint16 port = service == "drive/1" ? m_Config.services.drive :
                m_Config.services.print;
            if (port == 0) {
                return nullptr;
            }
            auto* socket = new QTcpSocket(this);
            auto io = std::make_unique<QtServiceIo>(socket);
            registerServiceSocket(id, socket);
            socket->connectToHost(QHostAddress::LocalHost, port);
            return io;
        });
        m_Owner.m_Up.store(true, std::memory_order_release);
        m_ReconnectFailures = 0;
        m_LastReceive.start();
        m_PingTimer.start(m_Config.timings.pingIntervalMs);
        startServices();
        processQueue();
    }

    void dropConnection(bool reconnect)
    {
        QSslSocket* socket = m_Socket;
        m_Socket = nullptr;
        m_PingTimer.stop();
        const bool wasUp = m_Owner.m_Up.exchange(false, std::memory_order_acq_rel);
        if (m_Link) {
            m_Link->connectionLost();
            m_Link.reset();
        }
        abortPending();
        stopServices(wasUp);
        if (socket != nullptr) {
            socket->disconnect(this);
            socket->abort();
            socket->deleteLater();
        }
        cleanupServices();
        if (reconnect && !m_Owner.m_Stopping.load(std::memory_order_acquire)) {
            const int delay = m_ReconnectFailures < 4 ?
                m_Config.timings.reconnectDelaysMs[m_ReconnectFailures] :
                m_Config.timings.steadyReconnectDelayMs;
            if (m_ReconnectFailures < 1000) {
                ++m_ReconnectFailures;
            }
            m_ReconnectTimer.start(delay);
        }
    }

    void onWatchdog()
    {
        if (m_Owner.m_Stopping.load(std::memory_order_acquire)) {
            return;
        }
        if (m_Link && m_LastReceive.isValid() &&
                m_LastReceive.elapsed() >= m_Config.timings.silenceTimeoutMs) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Productivity bulk connection timed out");
            if (m_Socket) {
                m_Socket->abort();
            }
            dropConnection(true);
        }
        else if (!m_Link && m_Socket && m_AttemptStarted &&
                 m_AttemptElapsed.elapsed() >= m_Config.timings.connectTimeoutMs) {
            m_Socket->abort();
            dropConnection(true);
        }
    }

    void pumpOutput()
    {
        if (!m_Link || !m_Socket || !m_Socket->isEncrypted()) {
            return;
        }
        std::array<std::uint8_t, 16 * 1024> output{};
        while (m_Link->mux().has_output() && m_Socket->bytesToWrite() < 64 * 1024) {
            const std::size_t amount = m_Link->mux().pull(output.data(), output.size());
            if (amount == 0) {
                break;
            }
            m_Socket->write(reinterpret_cast<const char*>(output.data()),
                            static_cast<qint64>(amount));
        }
        cleanupServices();
    }

    bool serviceOffered(const std::string& name) const {
        const auto offered = m_Response.offeredServices();
        return std::find(offered.begin(), offered.end(), name) != offered.end();
    }

    void startServices()
    {
        if (m_Config.services.drive != 0) {
            const bool offered = serviceOffered("drive");
            reportService("drive", offered, offered ? nullptr : "host-disabled");
        }
        if (m_Config.services.print != 0) {
            const bool offered = serviceOffered("print");
            reportService("print", offered, offered ? nullptr : "host-disabled");
        }
        if (m_Config.services.mic != 0) {
            if (!serviceOffered("mic")) {
                reportService("mic", false, "host-disabled");
                return;
            }
            m_MicServer = new QTcpServer(this);
            connect(m_MicServer, &QTcpServer::newConnection, this, [this] {
                while (m_MicServer && m_Link && m_MicServer->hasPendingConnections()) {
                    QTcpSocket* socket = m_MicServer->nextPendingConnection();
                    if (socket == nullptr) {
                        continue;
                    }
                    auto io = std::make_unique<QtServiceIo>(socket);
                    const std::uint32_t id = m_Link->openService(
                        "mic/1", {}, true, std::move(io));
                    if (id == 0) {
                        socket->abort();
                        socket->deleteLater();
                        continue;
                    }
                    registerServiceSocket(id, socket);
                    pumpOutput();
                }
            });
            const bool listening = m_MicServer->listen(QHostAddress::LocalHost,
                                                         m_Config.services.mic);
            reportService("mic", listening, listening ? nullptr : "port busy");
        }
    }

    void stopServices(bool report)
    {
        if (m_MicServer) {
            m_MicServer->close();
            m_MicServer->deleteLater();
            m_MicServer = nullptr;
        }
        const auto sockets = std::move(m_ServiceSockets);
        m_ServiceSockets.clear();
        for (const auto& entry : sockets) {
            if (entry.second != nullptr) {
                entry.second->abort();
                entry.second->deleteLater();
            }
        }
        if (report) {
            if (m_Config.services.drive != 0) {
                reportService("drive", false, "connection lost");
            }
            if (m_Config.services.print != 0) {
                reportService("print", false, "connection lost");
            }
            if (m_Config.services.mic != 0) {
                reportService("mic", false, "connection lost");
            }
        }
    }

    void registerServiceSocket(std::uint32_t id, QTcpSocket* socket)
    {
        m_ServiceSockets.emplace(id, socket);
        // Without a limit Qt would read a whole shared file into memory while
        // the network sends it.
        socket->setReadBufferSize(static_cast<qint64>(productivity::bulk::maximum_service_buffer));
        socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        connect(socket, &QTcpSocket::readyRead, this, [this, id] {
            if (m_Link) {
                m_Link->serviceReadable(id);
                pumpOutput();
                cleanupServices();
            }
        });
        connect(socket, &QTcpSocket::bytesWritten, this, [this, id](qint64) {
            if (m_Link) {
                m_Link->serviceWritable(id);
                pumpOutput();
                cleanupServices();
            }
        });
        // QTcpSocket has no read-only half close. Existing helpers frame
        // complete requests and do not expect a reply after their own EOF.
        connect(socket, &QTcpSocket::disconnected, this, [this, id] {
            if (m_Link) {
                m_Link->serviceEof(id);
                pumpOutput();
                cleanupServices();
            }
        });
        connect(socket, &QTcpSocket::errorOccurred, this,
                [this, id](QAbstractSocket::SocketError error) {
            if (error == QAbstractSocket::RemoteHostClosedError) {
                return;
            }
            if (m_Link) {
                m_Link->serviceError(id);
                pumpOutput();
                cleanupServices();
            }
        });
    }

    void cleanupServices()
    {
        if (!m_Link) {
            return;
        }
        std::vector<std::uint32_t> closed;
        for (const auto& entry : m_ServiceSockets) {
            auto* pipe = m_Link->service(entry.first);
            if (pipe == nullptr || pipe->closed()) {
                closed.push_back(entry.first);
            }
        }
        for (std::uint32_t id : closed) {
            QTcpSocket* socket = m_ServiceSockets.at(id);
            m_ServiceSockets.erase(id);
            m_Link->removeService(id);
            if (socket != nullptr) {
                socket->disconnect(this);
                releaseSocket(socket);
            }
        }
    }

    void abortSource(std::uint64_t serial, std::uint32_t format, std::uint64_t total,
                     std::unique_ptr<ByteSource> source)
    {
        if (m_Owner.m_Stopping.load(std::memory_order_acquire)) {
            return;
        }
        if (auto* file = dynamic_cast<FdSource*>(source.get())) {
            const int fd = file->release();
            if (m_Callbacks.onSendAborted) {
                m_Callbacks.onSendAborted(serial, format, total, fd);
                return;
            }
            closeFd(fd);
            return;
        }
        auto* buffer = static_cast<BufferSource*>(source.get());
        if (m_Callbacks.onBufferAborted) {
            m_Callbacks.onBufferAborted(serial, format, std::move(buffer->bytes));
        }
    }

    void abortQueued(QueuedSend item)
    {
        if (item.fd >= 0) {
            abortSource(item.serial, item.format, item.total,
                        std::make_unique<FdSource>(item.fd));
            item.fd = -1;
        }
        else {
            abortSource(item.serial, item.format, item.total, std::move(item.source));
        }
    }

    void abortPending()
    {
        std::deque<QueuedSend> pending;
        {
            std::lock_guard<std::mutex> lock(m_Owner.m_PendingMutex);
            pending.swap(m_Owner.m_Pending);
        }
        for (auto& item : pending) {
            abortQueued(std::move(item));
        }
    }

    BulkConnection& m_Owner;
    Config m_Config;
    Callbacks m_Callbacks;
    QSslSocket* m_Socket = nullptr;
    std::unique_ptr<productivity::bulk::Link> m_Link;
    productivity::bulk::HttpResponseParser m_Response;
    QTcpServer* m_MicServer = nullptr;
    std::map<std::uint32_t, QTcpSocket*> m_ServiceSockets;
    QTimer m_ReconnectTimer{this};
    QTimer m_Watchdog{this};
    QTimer m_PingTimer{this};
    QElapsedTimer m_LastReceive;
    QElapsedTimer m_AttemptElapsed;
    bool m_AttemptStarted = false;
    int m_ReconnectFailures = 0;
    std::uint64_t m_PingCookie = 0;
};

BulkConnection::BulkConnection() = default;

BulkConnection::~BulkConnection()
{
    stop();
}

void BulkConnection::start(const Config& config, Callbacks callbacks)
{
    stop();
    m_Stopping.store(false, std::memory_order_release);
    m_Up.store(false, std::memory_order_release);
    m_Thread = new QThread(this);
    m_Thread->setObjectName("Productivity Bulk");
    m_Worker = new Worker(*this, config, std::move(callbacks));
    m_Worker->moveToThread(m_Thread);
    QObject::connect(m_Thread, &QThread::started, m_Worker,
                     [worker = m_Worker] { worker->initialize(); });
    QObject::connect(m_Thread, &QThread::finished, m_Worker, &QObject::deleteLater);
    m_Thread->start();
}

void BulkConnection::stop()
{
    m_Stopping.store(true, std::memory_order_release);
    m_Up.store(false, std::memory_order_release);
    if (m_Thread == nullptr) {
        std::lock_guard<std::mutex> lock(m_PendingMutex);
        for (auto& item : m_Pending) {
            closeFd(item.fd);
            item.fd = -1;
        }
        m_Pending.clear();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_PendingMutex);
        Worker* worker = m_Worker;
        if (worker != nullptr) {
            QMetaObject::invokeMethod(worker, [worker] { worker->shutdown(); },
                                      Qt::QueuedConnection);
        }
    }
    // shutdown() quits after descriptors and mux callbacks are drained.
    if (!m_Thread->wait(1000)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Productivity bulk worker did not stop within one second");
        m_Thread->wait();
    }
    m_Worker = nullptr;
    delete m_Thread;
    m_Thread = nullptr;
}

bool BulkConnection::isUp() const
{
    return m_Up.load(std::memory_order_acquire);
}

bool BulkConnection::sendClipboard(uint64_t serial, uint32_t format,
                                   uint64_t total, int fd)
{
    if (fd < 0 || !isUp() || m_Stopping.load(std::memory_order_acquire)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(m_PendingMutex);
        if (!isUp() || m_Stopping.load(std::memory_order_acquire)) {
            return false;
        }
        m_Pending.push_back(QueuedSend{serial, format, total, fd, {}});
        QMetaObject::invokeMethod(m_Worker, [worker = m_Worker] { worker->processQueue(); },
                                  Qt::QueuedConnection);
    }
    return true;
}

bool BulkConnection::sendClipboardBuffer(uint64_t serial, std::uint32_t format,
                                         std::vector<std::uint8_t> bytes)
{
    if (!isUp() || m_Stopping.load(std::memory_order_acquire)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(m_PendingMutex);
        if (!isUp() || m_Stopping.load(std::memory_order_acquire)) {
            return false;
        }
        m_Pending.push_back(QueuedSend{serial, format, bytes.size(), -1,
            std::make_unique<BufferSource>(std::move(bytes))});
        QMetaObject::invokeMethod(m_Worker, [worker = m_Worker] { worker->processQueue(); },
                                  Qt::QueuedConnection);
    }
    return true;
}
