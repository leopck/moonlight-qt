#include "streaming/bulkconnection.h"
#include "backend/identitymanager.h"

#include <Limelight.h>
#include <SDL.h>

#include <QCoreApplication>
#include <QSslConfiguration>
#include <QSslKey>
#include <QThread>

#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#include <fcntl.h>
#include <io.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

std::atomic<int> failures{0};
#define CHECK(expression) \
    do { \
        if (!(expression)) { \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expression); \
            ++failures; \
        } \
    } while (false)

#ifdef _WIN32
using SocketHandle = SOCKET;
using SocketLength = int;
constexpr SocketHandle invalidSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
using SocketLength = socklen_t;
constexpr SocketHandle invalidSocket = -1;
#endif

struct SocketRuntime
{
    SocketRuntime()
    {
#ifdef _WIN32
        WSADATA data{};
        ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
#endif
    }

    ~SocketRuntime()
    {
#ifdef _WIN32
        if (ready) {
            WSACleanup();
        }
#endif
    }

    bool ready = true;
};

bool validSocket(SocketHandle socket)
{
    return socket != invalidSocket;
}

SocketHandle socketCreateTcp()
{
    return ::socket(AF_INET, SOCK_STREAM, 0);
}

void socketReuseAddress(SocketHandle socket)
{
    int reuse = 1;
    ::setsockopt(socket, SOL_SOCKET, SO_REUSEADDR,
                 reinterpret_cast<const char*>(&reuse), sizeof(reuse));
}

void socketReceiveTimeout(SocketHandle socket, int timeoutMs)
{
#ifdef _WIN32
    DWORD timeout = static_cast<DWORD>(timeoutMs);
#else
    timeval timeout{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
#endif
    ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
                 reinterpret_cast<const char*>(&timeout), static_cast<int>(sizeof(timeout)));
}

int socketPoll(SocketHandle socket, int timeoutMs)
{
    pollfd item{socket, POLLIN, 0};
#ifdef _WIN32
    return WSAPoll(&item, 1, timeoutMs);
#else
    return ::poll(&item, 1, timeoutMs);
#endif
}

std::ptrdiff_t socketReceive(SocketHandle socket, void* data, std::size_t size)
{
    const int amount = static_cast<int>((std::min)(size, static_cast<std::size_t>(0x70000000)));
#ifdef _WIN32
    return static_cast<std::ptrdiff_t>(::recv(socket, static_cast<char*>(data), amount, 0));
#else
    return static_cast<std::ptrdiff_t>(::recv(socket, data, static_cast<size_t>(amount), 0));
#endif
}

std::ptrdiff_t socketSend(SocketHandle socket, const void* data, std::size_t size)
{
    const int amount = static_cast<int>((std::min)(size, static_cast<std::size_t>(0x70000000)));
#ifdef _WIN32
    return static_cast<std::ptrdiff_t>(::send(socket, static_cast<const char*>(data), amount, 0));
#else
    return static_cast<std::ptrdiff_t>(::send(socket, data, static_cast<size_t>(amount), 0));
#endif
}

void socketShutdown(SocketHandle socket)
{
#ifdef _WIN32
    ::shutdown(socket, SD_BOTH);
#else
    ::shutdown(socket, SHUT_RDWR);
#endif
}

void socketClose(SocketHandle socket)
{
#ifdef _WIN32
    ::closesocket(socket);
#else
    ::close(socket);
#endif
}

void fileClose(int fd)
{
#ifdef _WIN32
    _close(fd);
#else
    ::close(fd);
#endif
}

std::ptrdiff_t fileRead(int fd, void* data, std::size_t size)
{
    const unsigned int amount = static_cast<unsigned int>(
        (std::min)(size, static_cast<std::size_t>(0x70000000)));
#ifdef _WIN32
    return static_cast<std::ptrdiff_t>(_read(fd, data, amount));
#else
    return static_cast<std::ptrdiff_t>(::read(fd, data, amount));
#endif
}

int fileDuplicate(int fd)
{
#ifdef _WIN32
    return _dup(fd);
#else
    return ::dup(fd);
#endif
}

void fileReplace(int source, int target)
{
#ifdef _WIN32
    _dup2(source, target);
#else
    ::dup2(source, target);
#endif
}

int createFilePipe(int descriptors[2])
{
#ifdef _WIN32
    return _pipe(descriptors, 4096, _O_BINARY);
#else
    return ::pipe(descriptors);
#endif
}

#ifdef _WIN32
std::wstring pathFromDescriptor(int fd)
{
    const HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
    if (handle == INVALID_HANDLE_VALUE) {
        return {};
    }
    std::vector<wchar_t> path(32768);
    const DWORD length = GetFinalPathNameByHandleW(handle, path.data(),
        static_cast<DWORD>(path.size()), FILE_NAME_NORMALIZED);
    if (length == 0 || length >= path.size()) {
        return {};
    }
    return std::wstring(path.data(), length);
}
#endif

using Clock = std::chrono::steady_clock;

bool waitUntil(const std::function<bool()>& predicate, int timeoutMs = 5000)
{
    const auto end = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (Clock::now() < end) {
        if (predicate()) {
            return true;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
        QThread::msleep(2);
    }
    return predicate();
}

struct Certificate
{
    X509* cert = nullptr;
    EVP_PKEY* key = nullptr;
    QByteArray der;
    QByteArray keyDer;

    ~Certificate()
    {
        X509_free(cert);
        EVP_PKEY_free(key);
    }
};

Certificate makeCertificate(const char* name)
{
    Certificate result;
    EVP_PKEY_CTX* context = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    EVP_PKEY_keygen_init(context);
    EVP_PKEY_CTX_set_rsa_keygen_bits(context, 2048);
    EVP_PKEY_keygen(context, &result.key);
    EVP_PKEY_CTX_free(context);
    result.cert = X509_new();
    X509_set_version(result.cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(result.cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(result.cert), -60);
    X509_gmtime_adj(X509_getm_notAfter(result.cert), 3600);
    X509_set_pubkey(result.cert, result.key);
    X509_NAME* subject = X509_get_subject_name(result.cert);
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>(name), -1, -1, 0);
    X509_set_issuer_name(result.cert, subject);
    CHECK(X509_sign(result.cert, result.key, EVP_sha256()) != 0);
    unsigned char* der = nullptr;
    int size = i2d_X509(result.cert, &der);
    result.der = QByteArray(reinterpret_cast<char*>(der), size);
    OPENSSL_free(der);
    der = nullptr;
    size = i2d_PrivateKey(result.key, &der);
    result.keyDer = QByteArray(reinterpret_cast<char*>(der), size);
    OPENSSL_free(der);
    return result;
}

QSslConfiguration* clientTlsConfiguration = nullptr;
Certificate* serverCertificate = nullptr;
Certificate* clientCertificate = nullptr;

SSL_CTX* makeContext(const Certificate& identity, X509* trusted, bool server)
{
    SSL_CTX* context = SSL_CTX_new(TLS_method());
    CHECK(context != nullptr);
    SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION);
    CHECK(SSL_CTX_use_certificate(context, identity.cert) == 1);
    CHECK(SSL_CTX_use_PrivateKey(context, identity.key) == 1);
    CHECK(X509_STORE_add_cert(SSL_CTX_get_cert_store(context), trusted) == 1);
    SSL_CTX_set_verify(context, server ? SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT :
                                        SSL_VERIFY_PEER, nullptr);
    return context;
}

bool writeTls(SSL* ssl, const void* data, std::size_t size)
{
    const auto* bytes = static_cast<const unsigned char*>(data);
    while (size != 0) {
        const int amount = SSL_write(ssl, bytes, static_cast<int>(size));
        if (amount <= 0) {
            return false;
        }
        bytes += amount;
        size -= static_cast<std::size_t>(amount);
    }
    return true;
}

class MemorySource final : public productivity::bulk::ByteSource
{
public:
    explicit MemorySource(std::vector<std::uint8_t> bytes) : bytes(std::move(bytes)) {}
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

class MemorySink final : public productivity::bulk::ByteSink
{
public:
    bool write(const std::uint8_t* data, std::size_t size) override
    {
        bytes.insert(bytes.end(), data, data + size);
        return true;
    }
    bool finish() override { return true; }
    void abort() noexcept override { aborted = true; }
    std::vector<std::uint8_t> bytes;
    bool aborted = false;
};

struct HostState
{
    std::vector<std::uint8_t> received;
    bool sent = false;
};

class HostSession
{
public:
    HostSession(SocketHandle listener, SSL_CTX* context, std::string token,
                std::vector<std::string_view> services = {}) :
        token_(std::move(token)), offered_services_(std::move(services))
    {
        fd_ = accept(listener, nullptr, nullptr);
        if (!validSocket(fd_)) {
            return;
        }
        socketReceiveTimeout(fd_, 2000);
        ssl_ = SSL_new(context);
        SSL_set_fd(ssl_, static_cast<int>(fd_));
        if (SSL_accept(ssl_) != 1) {
            return;
        }
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
        X509* peer = SSL_get1_peer_certificate(ssl_);
#else
        X509* peer = SSL_get_peer_certificate(ssl_);
#endif
        CHECK(peer != nullptr && X509_cmp(peer, clientCertificate->cert) == 0);
        X509_free(peer);
        productivity::bulk::HttpRequestParser parser;
        std::array<std::uint8_t, 32768> input{};
        bool complete = false;
        for (int i = 0; i < 100 && !complete; ++i) {
            const int amount = SSL_read(ssl_, input.data(), static_cast<int>(input.size()));
            if (amount <= 0) {
                return;
            }
            std::size_t consumed = 0;
            complete = parser.receive(input.data(), static_cast<std::size_t>(amount),
                                      consumed) == productivity::bulk::HttpParseResult::Complete;
            if (complete) {
                initial_.assign(input.begin() + consumed, input.begin() + amount);
            }
        }
        if (!complete) {
            return;
        }
        requestHost_ = std::string(parser.header("Host"));
        validUpgrade_ = parser.validUpgrade() && parser.token() == token_;
        const int status = validUpgrade_ ? 101 : 403;
        const std::string response = productivity::bulk::buildUpgradeResponse(status, offered_services_);
        if (!writeTls(ssl_, response.data(), response.size()) || !validUpgrade_) {
            return;
        }
        productivity::bulk::ClipboardCallbacks callbacks;
        callbacks.make_sink = [](std::uint32_t, std::uint64_t) {
            return std::make_unique<MemorySink>();
        };
        callbacks.on_received = [this](std::uint32_t, std::uint64_t,
                                       std::unique_ptr<productivity::bulk::ByteSink> sink) {
            state_.received = static_cast<MemorySink*>(sink.get())->bytes;
        };
        callbacks.on_sent = [this](std::uint64_t) { state_.sent = true; };
        link_ = std::make_unique<productivity::bulk::Link>(
            productivity::Mux::Role::Host, std::move(callbacks));
        if (!initial_.empty()) {
            link_->mux().receive(initial_.data(), initial_.size());
        }
    }

    ~HostSession()
    {
        if (ssl_ != nullptr) {
            SSL_free(ssl_);
        }
        if (validSocket(fd_)) {
            socketClose(fd_);
        }
    }

    bool upgraded() const { return link_ != nullptr; }
    bool validUpgrade() const { return validUpgrade_; }
    const std::string& requestHost() const { return requestHost_; }
    HostState& state() { return state_; }
    productivity::bulk::Link& link() { return *link_; }

    void send(const std::vector<std::uint8_t>& bytes)
    {
        link_->sendClipboard(1, 1, bytes.size(), std::make_unique<MemorySource>(bytes));
    }

    bool spin()
    {
        if (!link_) {
            return false;
        }
        std::array<std::uint8_t, 32768> bytes{};
        do {
            const std::size_t amount = link_->mux().pull(bytes.data(), bytes.size());
            if (amount != 0 && !writeTls(ssl_, bytes.data(), amount)) {
                return false;
            }
        } while (link_->mux().has_output());
        if (socketPoll(fd_, 2) <= 0 && SSL_pending(ssl_) == 0) {
            return true;
        }
        const int amount = SSL_read(ssl_, bytes.data(), static_cast<int>(bytes.size()));
        if (amount <= 0) {
            return false;
        }
        return link_->mux().receive(bytes.data(), static_cast<std::size_t>(amount));
    }

    bool readSilently()
    {
        if (socketPoll(fd_, 2) <= 0) {
            return true;
        }
        std::array<std::uint8_t, 32768> bytes{};
        return SSL_read(ssl_, bytes.data(), static_cast<int>(bytes.size())) > 0;
    }

private:
    SocketHandle fd_ = invalidSocket;
    SSL* ssl_ = nullptr;
    std::string token_;
    std::vector<std::string_view> offered_services_;
    std::string requestHost_;
    std::vector<std::uint8_t> initial_;
    bool validUpgrade_ = false;
    std::unique_ptr<productivity::bulk::Link> link_;
    HostState state_;
};

class HostServer
{
public:
    HostServer(const std::function<void(HostSession&)>& handler = {},
               bool acceptToken = true, int connections = 1, quint16 requestedPort = 0,
               std::vector<std::string_view> services = {}) :
        context_(makeContext(*serverCertificate, clientCertificate->cert, true))
    {
        listener_ = socketCreateTcp();
        socketReuseAddress(listener_);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(requestedPort);
        CHECK(bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        CHECK(listen(listener_, 8) == 0);
        SocketLength size = sizeof(address);
        CHECK(getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size) == 0);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this, handler, acceptToken, connections, services] {
            for (int i = 0; i < connections; ++i) {
                HostSession session(listener_, context_, std::string(64, 'a'), services);
                ++attempts_;
                requestHost_ = session.requestHost();
                if (acceptToken && handler) {
                    handler(session);
                }
            }
            closing_.store(true);
        });
    }

    ~HostServer()
    {
        if (validSocket(listener_)) {
            socketShutdown(listener_);
            socketClose(listener_);
            listener_ = invalidSocket;
        }
        if (thread_.joinable()) {
            thread_.join();
        }
        if (context_ != nullptr) {
            SSL_CTX_free(context_);
        }
    }

    quint16 port() const { return port_; }
    std::string requestHost() const { return requestHost_; }
    int attempts() const { return attempts_.load(); }
    bool closing() const { return closing_.load(); }

private:
    SocketHandle listener_ = invalidSocket;
    SSL_CTX* context_ = nullptr;
    std::thread thread_;
    quint16 port_ = 0;
    std::atomic<int> attempts_{0};
    std::atomic<bool> closing_{false};
    std::string requestHost_;
};

std::vector<std::uint8_t> bytes(size_t size, unsigned seed)
{
    std::vector<std::uint8_t> result(size);
    for (size_t i = 0; i < size; ++i) {
        result[i] = static_cast<std::uint8_t>((i * 73U + seed) & 0xffU);
    }
    return result;
}

struct ReceivedClipboard
{
    std::mutex mutex;
    std::vector<std::uint8_t> bytes;
#ifdef _WIN32
    std::wstring temporaryPath;
#endif
    std::atomic<int> count{0};
};

BulkConnection::Callbacks clientCallbacks(ReceivedClipboard& received)
{
    BulkConnection::Callbacks callbacks;
    callbacks.onClipboard = [&received](std::uint32_t, std::uint64_t total, int fd) {
        std::vector<std::uint8_t> data(static_cast<size_t>(total));
        size_t position = 0;
        while (position < data.size()) {
            const std::ptrdiff_t amount = fileRead(fd, data.data() + position, data.size() - position);
            if (amount <= 0) {
                break;
            }
            position += static_cast<size_t>(amount);
        }
#ifdef _WIN32
        const std::wstring temporaryPath = pathFromDescriptor(fd);
#endif
        fileClose(fd);
        data.resize(position);
        {
            std::lock_guard<std::mutex> lock(received.mutex);
            received.bytes = std::move(data);
#ifdef _WIN32
            received.temporaryPath = temporaryPath;
#endif
        }
        ++received.count;
    };
    return callbacks;
}

BulkConnection::Config basicConfig(const HostServer& server)
{
    BulkConnection::Config config;
    config.hostName = "127.0.0.1";
    config.httpsPort = server.port();
    config.serverCertificate = QSslCertificate(serverCertificate->der, QSsl::Der);
    config.token = QByteArray(64, 'a');
    config.clipboardEnabled = true;
    return config;
}

class HostServiceIo final : public productivity::bulk::ServiceIo
{
public:
    Result read(std::uint8_t* out, std::size_t capacity, std::size_t& size) override
    {
        if (position == output.size()) {
            size = 0;
            return ended ? Result::End : Result::WouldBlock;
        }
        size = (std::min)(capacity, output.size() - position);
        std::copy_n(output.data() + position, size, out);
        position += size;
        return Result::Ok;
    }

    Result write(const std::uint8_t* data, std::size_t size,
                 std::size_t& written) override
    {
        input.insert(input.end(), data, data + size);
        written = size;
        return Result::Ok;
    }

    void closeWrite() override { flags->halfClosed = true; }
    void close() override { flags->closed = true; }

    std::vector<std::uint8_t> output;
    std::vector<std::uint8_t> input;
    struct Flags
    {
        bool halfClosed = false;
        bool closed = false;
    };
    std::shared_ptr<Flags> flags = std::make_shared<Flags>();
    std::size_t position = 0;
    bool ended = false;
};

class EchoServer
{
public:
    EchoServer()
    {
        listener_ = socketCreateTcp();
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        CHECK(listen(listener_, 1) == 0);
        SocketLength length = sizeof(address);
        CHECK(getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { run(); });
    }

    ~EchoServer()
    {
        socketShutdown(listener_);
        socketClose(listener_);
        if (validSocket(client_)) {
            socketShutdown(client_);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
        if (validSocket(client_)) {
            socketClose(client_);
            client_ = invalidSocket;
        }
    }

    quint16 port() const { return port_; }
    bool connected() const { return connected_.load(); }

private:
    void run()
    {
        client_ = accept(listener_, nullptr, nullptr);
        if (!validSocket(client_)) {
            return;
        }
        connected_ = true;
        std::array<std::uint8_t, 16384> buffer{};
        while (true) {
            if (socketPoll(client_, 20) <= 0) {
                continue;
            }
            const std::ptrdiff_t amount = socketReceive(client_, buffer.data(), buffer.size());
            if (amount <= 0) {
                break;
            }
            std::ptrdiff_t sent = 0;
            while (sent < amount) {
                const std::ptrdiff_t count = socketSend(client_, buffer.data() + sent,
                                                        static_cast<size_t>(amount - sent));
                if (count <= 0) {
                    return;
                }
                sent += count;
            }
        }
    }

    SocketHandle listener_ = invalidSocket;
    std::atomic<SocketHandle> client_{invalidSocket};
    std::thread thread_;
    quint16 port_ = 0;
    std::atomic<bool> connected_{false};
};

quint16 unusedLoopbackPort()
{
    EchoServer temporary;
    return temporary.port();
}

class StdoutCapture
{
public:
    StdoutCapture()
    {
        std::fflush(stdout);
        saved_ = fileDuplicate(1);
        CHECK(createFilePipe(pipe_) == 0);
        fileReplace(pipe_[1], 1);
        fileClose(pipe_[1]);
        pipe_[1] = -1;
    }

    std::string finish()
    {
        std::fflush(stdout);
        fileReplace(saved_, 1);
        fileClose(saved_);
        saved_ = -1;
        std::string output;
        std::array<char, 1024> buffer{};
        while (true) {
            const std::ptrdiff_t amount = fileRead(pipe_[0], buffer.data(), buffer.size());
            if (amount <= 0) {
                break;
            }
            output.append(buffer.data(), static_cast<size_t>(amount));
        }
        fileClose(pipe_[0]);
        pipe_[0] = -1;
        return output;
    }

private:
    int saved_ = -1;
    int pipe_[2] = {-1, -1};
};

void testAutomaticReconnect()
{
    std::atomic<bool> killFirst{false};
    auto server = std::make_unique<HostServer>([&](HostSession& session) {
        CHECK(session.upgraded());
        while (!killFirst.load() && session.spin()) {
        }
    });
    auto config = basicConfig(*server);
    config.timings.reconnectDelaysMs[0] = 200;
    config.timings.watchdogIntervalMs = 25;
    const quint16 port = server->port();
    BulkConnection client;
    ReceivedClipboard received;
    client.start(config, clientCallbacks(received));
    CHECK(waitUntil([&] { return client.isUp(); }));
    killFirst = true;
    CHECK(waitUntil([&] { return server->closing(); }));
    server.reset();
    const auto disconnected = Clock::now();
    CHECK(waitUntil([&] { return !client.isUp(); }));
    HostServer restarted([](HostSession& session) {
        while (session.spin()) {
        }
    }, true, 1, port);
    CHECK(waitUntil([&] { return client.isUp() && restarted.attempts() == 1; }));
    const auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - disconnected).count();
    CHECK(delay >= 150);
    CHECK(delay < 3000);
    client.stop();
}

void testSilentPeerWatchdog()
{
    HostServer server([](HostSession& session) {
        while (session.readSilently()) {
        }
    });
    auto config = basicConfig(server);
    config.timings.pingIntervalMs = 40;
    config.timings.silenceTimeoutMs = 180;
    config.timings.watchdogIntervalMs = 25;
    config.timings.reconnectDelaysMs[0] = 100;
    BulkConnection client;
    ReceivedClipboard received;
    client.start(config, clientCallbacks(received));
    CHECK(waitUntil([&] { return client.isUp(); }));
    CHECK(waitUntil([&] { return !client.isUp(); }, 3000));
    client.stop();
}

void testRefusedToken()
{
    HostServer server({}, false, 2);
    auto config = basicConfig(server);
    config.token = QByteArray(64, 'b');
    config.timings.reconnectDelaysMs[0] = 80;
    config.timings.watchdogIntervalMs = 25;
    BulkConnection client;
    ReceivedClipboard received;
    client.start(config, clientCallbacks(received));
    CHECK(waitUntil([&] { return server.closing(); }, 4000));
    CHECK(server.attempts() == 2);
    CHECK(!client.isUp());
    client.stop();
}

void testIdleDrive()
{
    const auto payload = bytes(32003, 7);
    EchoServer echo;
    HostServer server([&](HostSession& session) {
        CHECK(session.upgraded());
        auto io = std::make_unique<HostServiceIo>();
        HostServiceIo* state = io.get();
        const std::uint32_t id = session.link().openService("drive/1", {}, false, std::move(io));
        const auto idleUntil = Clock::now() + std::chrono::seconds(5);
        while (Clock::now() < idleUntil) {
            if (!session.spin()) {
                break;
            }
        }
        CHECK(id != 0);
        CHECK(echo.connected());
        const auto flags = state->flags;
        CHECK(!flags->halfClosed);
        state->output = payload;
        session.link().serviceReadable(id);
        while (state->input != payload && session.spin()) {
        }
        CHECK(state->input == payload);
    }, true, 1, 0, {"drive"});
    auto config = basicConfig(server);
    config.services.drive = echo.port();
    ReceivedClipboard received;
    BulkConnection client;
    client.start(config, clientCallbacks(received));
    CHECK(waitUntil([&] { return server.closing(); }, 8000));
    client.stop();
}

// The end of a print job must reach a helper that reads slowly.
void testSlowHelperReceivesEverything()
{
    const auto payload = bytes(6 * 1024 * 1024 + 11, 9);
    SocketHandle listener = socketCreateTcp();
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    CHECK(listen(listener, 1) == 0);
    SocketLength length = sizeof(address);
    CHECK(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    std::vector<std::uint8_t> collected;
    std::atomic<bool> ended{false};
    std::thread helper([&] {
        const SocketHandle socket = accept(listener, nullptr, nullptr);
        if (validSocket(socket)) {
            socketReceiveTimeout(socket, 5000);
            QThread::msleep(200);
            std::array<std::uint8_t, 65536> buffer{};
            for (;;) {
                const std::ptrdiff_t amount = socketReceive(socket, buffer.data(), buffer.size());
                if (amount <= 0) {
                    ended = amount == 0;
                    break;
                }
                collected.insert(collected.end(), buffer.data(), buffer.data() + amount);
                QThread::msleep(1);
            }
            socketClose(socket);
        }
    });
    HostServer server([&](HostSession& session) {
        auto io = std::make_unique<HostServiceIo>();
        io->output = payload;
        io->ended = true;
        const auto flags = io->flags;
        const std::uint32_t id = session.link().openService("drive/1", {}, false, std::move(io));
        CHECK(id != 0);
        while (!flags->closed && session.spin()) {
            session.link().serviceReadable(id);
        }
    }, true, 1, 0, {"drive"});
    auto config = basicConfig(server);
    config.services.drive = ntohs(address.sin_port);
    ReceivedClipboard received;
    BulkConnection client;
    client.start(config, clientCallbacks(received));
    CHECK(waitUntil([&] { return server.closing(); }, 20000));
    client.stop();
    socketShutdown(listener);
    socketClose(listener);
    helper.join();
    CHECK(ended);
    CHECK(collected.size() == payload.size());
    CHECK(collected == payload);
}

void testHelperFailure()
{
    const quint16 unused = unusedLoopbackPort();
    HostServer server([&](HostSession& session) {
        auto io = std::make_unique<HostServiceIo>();
        const auto flags = io->flags;
        const std::uint32_t id = session.link().openService("drive/1", {}, false, std::move(io));
        while (!flags->closed && session.spin()) {
        }
        CHECK(id != 0);
        CHECK(flags->closed);
    }, true, 1, 0, {"drive"});
    auto config = basicConfig(server);
    config.services.drive = unused;
    ReceivedClipboard received;
    BulkConnection client;
    const auto started = Clock::now();
    client.start(config, clientCallbacks(received));
    CHECK(waitUntil([&] { return server.closing(); }, 40000));
    // Windows retries a refused loopback connection for a while first.
    std::printf("missing helper reported after %lld ms\n", static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()));
    client.stop();
}

void testMicBusyPort()
{
    EchoServer occupied;
    HostServer server([](HostSession& session) {
        while (session.spin()) {
        }
    }, true, 1, 0, {"mic"});
    auto config = basicConfig(server);
    config.services.mic = occupied.port();
    ReceivedClipboard received;
    StdoutCapture capture;
    BulkConnection client;
    client.start(config, clientCallbacks(received));
    CHECK(waitUntil([&] { return client.isUp(); }));
    QThread::msleep(50);
    client.stop();
    const std::string output = capture.finish();
    CHECK(output.find("PRODUCTIVITY_SERVICE mic unavailable port busy") != std::string::npos);
}

void testSendStopRaces()
{
    HostServer server([](HostSession& session) {
        while (session.spin()) {
        }
    }, true, 200);
    auto config = basicConfig(server);
    config.timings.reconnectDelaysMs[0] = 10000;
    ReceivedClipboard received;
    int connected = 0;
    int queued = 0;
    for (int iteration = 0; iteration < 200; ++iteration) {
        BulkConnection client;
        client.start(config, clientCallbacks(received));
        if (!waitUntil([&] { return client.isUp(); }, 1500)) {
            CHECK(false && "race iteration did not connect");
            break;
        }
        ++connected;
        std::thread sender([&] {
            for (int j = 0; j < 20; ++j) {
                queued += client.sendClipboardBuffer(1000 + j, 1, bytes(32, j)) ? 1 : 0;
            }
        });
        std::thread stopper([&] { client.stop(); });
        sender.join();
        stopper.join();
    }
    CHECK(connected == 200);
    CHECK(queued > 0);
}

void stayConnected(HostSession& session)
{
    while (session.spin()) {
    }
}

std::string serviceStatus(BulkConnection::Config config,
                          quint16 micProbePort = 0)
{
    ReceivedClipboard received;
    StdoutCapture captured;
    BulkConnection client;
    client.start(config, clientCallbacks(received));
    CHECK(waitUntil([&] { return client.isUp(); }));
    if (micProbePort != 0) {
        QTcpSocket probe;
        probe.connectToHost(QHostAddress::LocalHost, micProbePort);
        CHECK(!probe.waitForConnected(200));
        probe.abort();
    }
    QThread::msleep(30);
    client.stop();
    return captured.finish();
}

void testServiceOffers()
{
    {
        HostServer server(stayConnected, true, 1, 0, {"drive", "mic"});
        auto config = basicConfig(server);
        config.services.drive = unusedLoopbackPort();
        config.services.mic = unusedLoopbackPort();
        const std::string output = serviceStatus(config);
        CHECK(output.find("PRODUCTIVITY_SERVICE drive ready\n") != std::string::npos);
        CHECK(output.find("PRODUCTIVITY_SERVICE mic ready\n") != std::string::npos);
    }
    {
        HostServer server(stayConnected, true, 1, 0, {"mic"});
        auto config = basicConfig(server);
        config.services.drive = unusedLoopbackPort();
        config.services.mic = unusedLoopbackPort();
        const std::string output = serviceStatus(config);
        CHECK(output.find("PRODUCTIVITY_SERVICE drive unavailable host-disabled\n") != std::string::npos);
        CHECK(output.find("PRODUCTIVITY_SERVICE mic ready\n") != std::string::npos);
    }
    {
        HostServer server(stayConnected, true, 1, 0, {"drive"});
        auto config = basicConfig(server);
        config.services.drive = unusedLoopbackPort();
        config.services.mic = unusedLoopbackPort();
        const std::string output = serviceStatus(config, config.services.mic);
        CHECK(output.find("PRODUCTIVITY_SERVICE drive ready\n") != std::string::npos);
        CHECK(output.find("PRODUCTIVITY_SERVICE mic unavailable host-disabled\n") != std::string::npos);
    }
    {
        HostServer server(stayConnected);
        auto config = basicConfig(server);
        config.services.drive = unusedLoopbackPort();
        const std::string output = serviceStatus(config);
        CHECK(output.find("PRODUCTIVITY_SERVICE drive unavailable host-disabled\n") != std::string::npos);
    }
    {
        HostServer server(stayConnected, true, 1, 0, {"future", "drive", "unknown"});
        auto config = basicConfig(server);
        config.services.drive = unusedLoopbackPort();
        config.services.mic = unusedLoopbackPort();
        const std::string output = serviceStatus(config);
        CHECK(output.find("PRODUCTIVITY_SERVICE drive ready\n") != std::string::npos);
        CHECK(output.find("PRODUCTIVITY_SERVICE mic unavailable host-disabled\n") != std::string::npos);
    }
}

void testClipboardOverHostname()
{
    const auto hostBytes = bytes(19000, 2);
    const auto clientBytes = bytes(23000, 3);
    HostServer server([&](HostSession& session) {
        CHECK(session.upgraded());
        if (!session.upgraded()) {
            return;
        }
        session.send(hostBytes);
        while (session.state().received.empty() || !session.state().sent) {
            if (!session.spin()) {
                break;
            }
        }
        CHECK(session.state().received == clientBytes);
    });
    ReceivedClipboard received;
    BulkConnection client;
    auto config = basicConfig(server);
    config.hostName = "localhost";
    client.start(config, clientCallbacks(received));
    // Windows tries ::1 first and needs about two seconds to be refused.
    CHECK(waitUntil([&] { return client.isUp(); }, 10000));
    client.sendClipboardBuffer(1, 1, std::vector<std::uint8_t>(clientBytes));
    CHECK(waitUntil([&] { return received.count.load() == 1 && server.closing(); }, 5000));
    {
        std::lock_guard<std::mutex> lock(received.mutex);
        CHECK(received.bytes == hostBytes);
    }
#ifdef _WIN32
    std::wstring temporaryPath;
    {
        std::lock_guard<std::mutex> lock(received.mutex);
        temporaryPath = received.temporaryPath;
    }
    CHECK(!temporaryPath.empty());
    CHECK(waitUntil([&] {
        if (temporaryPath.empty() || GetFileAttributesW(temporaryPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return false;
        }
        return GetLastError() == ERROR_FILE_NOT_FOUND;
    }, 2000));
#endif
    CHECK(server.requestHost() == "localhost:" + std::to_string(server.port()));
    client.stop();
}

} // namespace

IdentityManager* IdentityManager::s_Im = nullptr;
IdentityManager::IdentityManager() = default;
IdentityManager* IdentityManager::get()
{
    if (s_Im == nullptr) {
        s_Im = new IdentityManager();
    }
    return s_Im;
}
QSslConfiguration IdentityManager::getSslConfig()
{
    return *clientTlsConfiguration;
}

extern "C" int LiComputeServerIdentityFromCert(const char*, const char*, uint16_t,
                                                 PSERVER_IDENTITY* identity)
{
    *identity = nullptr;
    return LI_SID_FAILED;
}
extern "C" void LiFreeServerIdentity(PSERVER_IDENTITY) {}
extern "C" void SDL_LogInfo(int, const char*, ...) {}
extern "C" void SDL_LogWarn(int, const char*, ...) {}

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    SocketRuntime sockets;
    CHECK(sockets.ready);
    Certificate client = makeCertificate("bulk-test-client");
    Certificate server = makeCertificate("localhost");
    clientCertificate = &client;
    serverCertificate = &server;
    clientTlsConfiguration = new QSslConfiguration();
    clientTlsConfiguration->setLocalCertificate(QSslCertificate(client.der, QSsl::Der));
    clientTlsConfiguration->setPrivateKey(QSslKey(client.keyDer, QSsl::Rsa, QSsl::Der));
    clientTlsConfiguration->setCaCertificates({QSslCertificate(server.der, QSsl::Der)});
    testClipboardOverHostname();
    testAutomaticReconnect();
    testSilentPeerWatchdog();
    testRefusedToken();
    testServiceOffers();
    testIdleDrive();
    testSlowHelperReceivesEverything();
    testHelperFailure();
    testMicBusyPort();
    testSendStopRaces();
    delete clientTlsConfiguration;
    delete IdentityManager::get();
    if (failures.load() == 0) {
        std::printf("PASS: 10 bulkconnection cases\n");
    }
    return failures.load() == 0 ? 0 : 1;
}
