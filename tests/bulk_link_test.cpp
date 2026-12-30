#include "productivity/bulk_link.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#ifdef PRODUCTIVITY_BULK_LINK_TLS_TEST
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#endif

namespace {

using productivity::Mux;
using productivity::bulk::ByteSink;
using productivity::bulk::ByteSource;
using productivity::bulk::HttpParseResult;
using productivity::bulk::HttpRequestParser;
using productivity::bulk::HttpResponseParser;
using productivity::bulk::Link;
using productivity::bulk::ServiceIo;

std::atomic<int> failures{0};

#define CHECK(expression) \
  do { \
    if (!(expression)) { \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", \
                   __FILE__, __LINE__, #expression); \
      ++failures; \
    } \
  } while (false)

struct SinkResult {
  bool aborted = false;
  bool finished = false;
};

class MemorySink final : public ByteSink {
public:
  explicit MemorySink(std::shared_ptr<SinkResult> result): result_(std::move(result)) {}

  bool write(const std::uint8_t *data, std::size_t size) override {
    if (result_->aborted || result_->finished) {
      return false;
    }
    bytes.insert(bytes.end(), data, data + size);
    return true;
  }

  bool finish() override {
    if (result_->aborted || result_->finished) {
      return false;
    }
    result_->finished = true;
    return true;
  }

  void abort() noexcept override { result_->aborted = true; }

  std::vector<std::uint8_t> bytes;
  std::shared_ptr<SinkResult> result_;
};

class MemorySource final : public ByteSource {
public:
  explicit MemorySource(std::vector<std::uint8_t> bytes, std::size_t maximum = 0):
      bytes_(std::make_shared<std::vector<std::uint8_t>>(std::move(bytes))),
      maximum_(maximum) {}

  Result read(std::uint8_t *out, std::size_t capacity, std::size_t &size) override {
    if (position_ == bytes_->size()) {
      size = 0;
      return Result::End;
    }
    size = (std::min)(capacity, bytes_->size() - position_);
    if (maximum_ != 0) {
      size = (std::min)(size, maximum_);
    }
    std::copy_n(bytes_->data() + position_, size, out);
    position_ += size;
    return Result::Data;
  }

  std::shared_ptr<std::vector<std::uint8_t>> bytes_;
  std::size_t position_ = 0;
  std::size_t maximum_ = 0;
};

struct Delivered {
  std::uint32_t format = 0;
  std::uint64_t total = 0;
  std::vector<std::uint8_t> bytes;
};

struct Aborted {
  std::uint64_t serial = 0;
  std::uint32_t format = 0;
  std::uint64_t total = 0;
  std::uint32_t reason = 0;
  std::shared_ptr<std::vector<std::uint8_t>> bytes;
  std::size_t position = 0;
};

struct Endpoint {
  explicit Endpoint(Mux::Role role) {
    productivity::bulk::ClipboardCallbacks callbacks;
    callbacks.make_sink = [this](std::uint32_t, std::uint64_t) {
      auto result = std::make_shared<SinkResult>();
      sinks.push_back(result);
      return std::make_unique<MemorySink>(result);
    };
    callbacks.on_received = [this](std::uint32_t format, std::uint64_t total,
                                   std::unique_ptr<ByteSink> sink) {
      auto *memory = dynamic_cast<MemorySink *>(sink.get());
      CHECK(memory != nullptr);
      CHECK(memory->result_->finished);
      CHECK(!memory->result_->aborted);
      if (memory != nullptr) {
        delivered.push_back(Delivered{format, total, std::move(memory->bytes)});
      }
    };
    callbacks.on_sent = [this](std::uint64_t serial) { sent.push_back(serial); };
    callbacks.on_send_aborted = [this](std::uint64_t serial, std::uint32_t format,
                                       std::uint64_t total, std::uint32_t reason,
                                       std::unique_ptr<ByteSource> source) {
      auto *memory = dynamic_cast<MemorySource *>(source.get());
      CHECK(memory != nullptr);
      if (memory != nullptr) {
        aborted.push_back(Aborted{serial, format, total, reason,
                                  memory->bytes_, memory->position_});
      }
    };
    link = std::make_unique<Link>(role, std::move(callbacks));
  }

  void send(std::uint64_t serial, std::uint32_t format,
            const std::vector<std::uint8_t> &bytes, std::size_t maximum = 0) {
    link->sendClipboard(serial, format, bytes.size(),
                        std::make_unique<MemorySource>(bytes, maximum));
  }

  std::unique_ptr<Link> link;
  std::vector<Delivered> delivered;
  std::vector<std::uint64_t> sent;
  std::vector<Aborted> aborted;
  std::vector<std::shared_ptr<SinkResult>> sinks;
};

class Cable {
public:
  bool step(Link &from, Link &to) {
    std::array<std::uint8_t, 32768> buffer{};
    const std::size_t wanted = 1 + random_() % buffer.size();
    const std::size_t amount = from.mux().pull(buffer.data(), wanted);
    if (amount == 0) {
      return false;
    }
    std::size_t position = 0;
    while (position < amount) {
      const std::size_t part = (std::min)(amount - position,
        static_cast<std::size_t>(1 + random_() % 4096));
      CHECK(to.mux().receive(buffer.data() + position, part));
      position += part;
    }
    return true;
  }

  void pump(Link &left, Link &right, std::size_t maximum = 1000000) {
    std::size_t attempts = 0;
    while (attempts++ < maximum) {
      const bool direction = (random_() & 1U) != 0;
      const bool moved = direction ? step(left, right) : step(right, left);
      const bool other = direction ? step(right, left) : step(left, right);
      if (!moved && !other) {
        return;
      }
    }
    CHECK(false && "mux did not become idle");
  }

private:
  std::mt19937 random_{0x71ac09efU};
};

std::vector<std::uint8_t> payload(std::size_t size, std::uint32_t seed) {
  std::vector<std::uint8_t> result(size);
  std::uint32_t value = seed;
  for (std::size_t i = 0; i < size; ++i) {
    value = value * 1664525U + 1013904223U;
    result[i] = static_cast<std::uint8_t>(value >> 24U);
  }
  return result;
}

void testClipboardLimits() {
  CHECK(productivity::bulk::validClipboardSize(1, 0));
  CHECK(productivity::bulk::validClipboardSize(
    1, productivity::bulk::maximum_snapshot_bytes));
  CHECK(!productivity::bulk::validClipboardSize(
    1, productivity::bulk::maximum_snapshot_bytes + 1));
  CHECK(productivity::bulk::validClipboardSize(
    2, productivity::bulk::maximum_file_archive_bytes));
  CHECK(!productivity::bulk::validClipboardSize(
    2, productivity::bulk::maximum_file_archive_bytes + 1));
  CHECK(!productivity::bulk::validClipboardSize(99, 0));

  Endpoint client(Mux::Role::Client);
  client.link->sendClipboard(1, 1, productivity::bulk::maximum_snapshot_bytes + 1,
    std::make_unique<MemorySource>(std::vector<std::uint8_t>{}));
  CHECK(client.link->mux().pull(nullptr, 0) == 0);
  CHECK(!client.link->mux().has_output());
  CHECK(client.aborted.size() == 1);
}

void testConsecutiveCopies() {
  Endpoint client(Mux::Role::Client);
  Endpoint host(Mux::Role::Host);
  Cable cable;
  for (std::uint64_t i = 1; i <= 500; ++i) {
    const auto bytes = payload(16 + static_cast<std::size_t>(i * 7919U % 32768U),
                               static_cast<std::uint32_t>(i));
    client.send(i, 1, bytes, 1 + i % 997);
    cable.pump(*client.link, *host.link);
    CHECK(host.delivered.size() == i);
    CHECK(client.sent.size() == i);
    CHECK(host.delivered.back().bytes == bytes);
    CHECK(host.delivered.back().total == bytes.size());
  }
  for (std::uint64_t i = 501; i <= 1000; ++i) {
    const auto bytes = payload(8 + static_cast<std::size_t>(i * 3137U % 16384U),
                               static_cast<std::uint32_t>(i));
    host.send(i, 1, bytes, 1 + i % 521);
    cable.pump(*client.link, *host.link);
    CHECK(client.delivered.size() == i - 500);
    CHECK(host.sent.size() == i - 500);
    CHECK(client.delivered.back().bytes == bytes);
  }
  CHECK(client.aborted.empty());
  CHECK(host.aborted.empty());
}

void testExactAndReplacement() {
  Endpoint client(Mux::Role::Client);
  Endpoint host(Mux::Role::Host);
  Cable cable;
  const std::vector<std::size_t> sizes{0, 1, 20 * 1024 * 1024};
  for (std::size_t i = 0; i < sizes.size(); ++i) {
    const auto bytes = payload(sizes[i], static_cast<std::uint32_t>(100 + i));
    client.send(i + 1, 1, bytes);
    cable.pump(*client.link, *host.link);
    CHECK(host.delivered.size() == i + 1);
    CHECK(host.delivered.back().bytes == bytes);
  }

  const auto old = payload(8 * 1024 * 1024, 400);
  client.send(20, 2, old, 4096);
  cable.step(*client.link, *host.link);
  cable.step(*host.link, *client.link);
  cable.step(*client.link, *host.link);
  CHECK(host.delivered.size() == 3);
  const std::size_t aborted_before = client.aborted.size();
  const auto newest = payload(17, 401);
  client.send(21, 1, newest);
  CHECK(client.aborted.size() == aborted_before + 1);
  CHECK(client.aborted.back().serial == 20);
  CHECK(client.aborted.back().reason == productivity::bulk::reset_superseded);
  cable.pump(*client.link, *host.link);
  CHECK(host.delivered.size() == 4);
  CHECK(host.delivered.back().bytes == newest);
  CHECK(client.sent.back() == 21);
  CHECK(std::find(client.sent.begin(), client.sent.end(), 20) == client.sent.end());
  CHECK(host.sinks.size() >= 2);
  CHECK(host.sinks[host.sinks.size() - 2]->aborted);
}

void pumpRaw(Mux &from, Link &to) {
  std::array<std::uint8_t, 65549> bytes{};
  for (int i = 0; i < 10000; ++i) {
    const std::size_t amount = from.pull(bytes.data(), 317);
    if (amount == 0) {
      return;
    }
    CHECK(to.mux().receive(bytes.data(), amount));
  }
  CHECK(false && "raw mux did not become idle");
}

void openRaw(Mux &raw, Link &receiver, std::uint32_t format, std::uint64_t total) {
  const auto metadata = productivity::bulk::encodeClipboardMetadata(format, total);
  const std::uint32_t id = raw.open("clipboard/1",
    std::string_view(reinterpret_cast<const char *>(metadata.data()), metadata.size()), false);
  CHECK(id != 0);
  pumpRaw(raw, receiver);
  std::array<std::uint8_t, 65549> output{};
  for (int i = 0; i < 1000; ++i) {
    const std::size_t amount = receiver.mux().pull(output.data(), 211);
    if (amount == 0) {
      break;
    }
    CHECK(raw.receive(output.data(), amount));
  }
}

void testPartialDiscards() {
  const auto data = payload(4096, 800);
  {
    Endpoint client(Mux::Role::Client);
    Mux raw(Mux::Role::Host, {});
    openRaw(raw, *client.link, 1, 10);
    const std::uint32_t id = 2;
    CHECK(raw.write(id, data.data(), 3) == 3);
    raw.finish(id);
    pumpRaw(raw, *client.link);
    CHECK(client.delivered.empty());
    CHECK(!client.sinks.empty() && client.sinks.back()->aborted);
  }
  {
    Endpoint client(Mux::Role::Client);
    Mux raw(Mux::Role::Host, {});
    openRaw(raw, *client.link, 1, 3);
    CHECK(raw.write(2, data.data(), 4) == 4);
    raw.finish(2);
    pumpRaw(raw, *client.link);
    CHECK(client.delivered.empty());
    CHECK(!client.sinks.empty() && client.sinks.back()->aborted);
  }
  {
    Endpoint client(Mux::Role::Client);
    Mux raw(Mux::Role::Host, {});
    openRaw(raw, *client.link, 1, data.size());
    CHECK(raw.write(2, data.data(), 100) == 100);
    raw.reset(2, 77);
    pumpRaw(raw, *client.link);
    CHECK(client.delivered.empty());
    CHECK(!client.sinks.empty() && client.sinks.back()->aborted);
  }
  {
    Endpoint client(Mux::Role::Client);
    Mux raw(Mux::Role::Host, {});
    openRaw(raw, *client.link, 1, data.size());
    CHECK(raw.write(2, data.data(), 100) == 100);
    client.link->connectionLost();
    CHECK(client.delivered.empty());
    CHECK(!client.sinks.empty() && client.sinks.back()->aborted);
  }
}

class PipeIo final : public ServiceIo {
public:
  Result read(std::uint8_t *out, std::size_t capacity, std::size_t &size) override {
    if (input_position == input.size()) {
      size = 0;
      return input_eof ? Result::End : Result::WouldBlock;
    }
    if (read_paused) {
      size = 0;
      return Result::WouldBlock;
    }
    size = (std::min)(capacity, input.size() - input_position);
    if (maximum_read != 0) {
      size = (std::min)(size, maximum_read);
    }
    std::copy_n(input.data() + input_position, size, out);
    input_position += size;
    return Result::Ok;
  }

  Result write(const std::uint8_t *data, std::size_t size,
               std::size_t &written) override {
    if (closed || write_closed) {
      written = 0;
      return Result::Error;
    }
    if (write_paused) {
      written = 0;
      return Result::WouldBlock;
    }
    written = size;
    if (maximum_write != 0) {
      written = (std::min)(written, maximum_write);
    }
    output.insert(output.end(), data, data + written);
    return Result::Ok;
  }

  void closeWrite() override { write_closed = true; }
  void close() override { closed = true; }

  std::vector<std::uint8_t> input;
  std::size_t input_position = 0;
  bool input_eof = false;
  std::size_t maximum_read = 0;
  bool read_paused = false;
  std::vector<std::uint8_t> output;
  std::size_t maximum_write = 0;
  bool write_paused = false;
  bool write_closed = false;
  bool closed = false;
};

struct ServicePair {
  ServicePair() {
    productivity::bulk::ClipboardCallbacks callbacks;
    host_link = std::make_unique<Link>(Mux::Role::Host, callbacks);
    client_link = std::make_unique<Link>(Mux::Role::Client, callbacks,
      [this](std::uint32_t, std::string_view service, std::string_view, bool) {
        CHECK(service == "drive/1");
        auto io = std::make_unique<PipeIo>();
        remote = io.get();
        return io;
      });
    auto io = std::make_unique<PipeIo>();
    local = io.get();
    id = host_link->openService("drive/1", {}, false, std::move(io));
    CHECK(id != 0);
    cable.step(*host_link, *client_link);
    CHECK(remote != nullptr);
  }

  void pumpBounded() {
    std::size_t maximum_local = 0;
    std::size_t maximum_remote = 0;
    for (std::size_t i = 0; i < 300000; ++i) {
      const bool a = cable.step(*host_link, *client_link);
      const bool b = cable.step(*client_link, *host_link);
      auto *pipe = remote == nullptr ? nullptr : client_link->service(remote_id);
      if (remote != nullptr && pipe == nullptr) {
        for (const auto &entry : remote_ids) {
          auto *candidate = client_link->service(entry);
          if (candidate != nullptr) {
            pipe = candidate;
          }
        }
      }
      if (pipe != nullptr) {
        maximum_remote = (std::max)(maximum_remote, pipe->remoteBuffered());
        maximum_local = (std::max)(maximum_local, pipe->localBuffered());
        if (!a && !b && pipe->remoteBuffered() != 0) {
          pipe->localWritable();
        }
        else if (i % 97 == 0 && pipe->remoteBuffered() != 0) {
          pipe->localWritable();
        }
      }
      if (!a && !b && (pipe == nullptr || pipe->remoteBuffered() == 0)) {
        CHECK(maximum_remote <= productivity::bulk::maximum_service_buffer);
        CHECK(maximum_local <= productivity::bulk::maximum_service_buffer);
        return;
      }
    }
    CHECK(false && "service pipe did not drain");
  }

  std::unique_ptr<Link> host_link;
  std::unique_ptr<Link> client_link;
  std::uint32_t id = 0;
  std::uint32_t remote_id = 2;
  std::vector<std::uint32_t> remote_ids{2};
  PipeIo *local = nullptr;
  PipeIo *remote = nullptr;
  Cable cable;
};

void testServiceBackpressure() {
  ServicePair pair;
  pair.local->input = payload(2 * 1024 * 1024 + 93, 901);
  pair.local->input_eof = true;
  pair.local->maximum_read = 31;  // slow local reader
  pair.remote->maximum_write = 37;  // slow local writer
  pair.host_link->serviceReadable(pair.id);
  pair.pumpBounded();
  CHECK(pair.remote->output == pair.local->input);
  CHECK(pair.remote->write_closed);
}

void testServiceHalfClose() {
  ServicePair pair;
  pair.local->input = payload(1000, 902);
  pair.local->input_eof = true;
  pair.host_link->serviceReadable(pair.id);
  pair.host_link->serviceEof(pair.id);
  pair.pumpBounded();
  CHECK(pair.remote->output == pair.local->input);
  CHECK(pair.remote->write_closed);

  pair.remote->input = payload(3000, 903);
  pair.remote->input_eof = true;
  pair.client_link->serviceReadable(pair.remote_id);
  pair.client_link->serviceEof(pair.remote_id);
  pair.pumpBounded();
  CHECK(pair.local->output == pair.remote->input);
  CHECK(pair.local->write_closed);

  ServicePair reverse;
  reverse.remote->input_eof = true;
  reverse.client_link->serviceEof(reverse.remote_id);
  reverse.pumpBounded();
  CHECK(reverse.local->write_closed);

  ServicePair incoming;
  incoming.remote->input_eof = true;
  incoming.client_link->serviceEof(incoming.remote_id);
  incoming.pumpBounded();
  CHECK(incoming.local->write_closed);
}

void testHttp() {
  const std::string token(64, 'a');
  const std::string request = productivity::bulk::buildUpgradeRequest(
    "pc.example:47984", token);
  const std::string response = productivity::bulk::buildUpgradeResponse(101);
  for (std::size_t split = 0; split <= request.size(); ++split) {
    HttpRequestParser parser;
    std::size_t used = 0;
    const HttpParseResult first = parser.receive(
      reinterpret_cast<const std::uint8_t *>(request.data()), split, used);
    CHECK(used == split);
    if (split != request.size()) {
      CHECK(first == HttpParseResult::NeedMore);
      const HttpParseResult second = parser.receive(
        reinterpret_cast<const std::uint8_t *>(request.data() + split),
        request.size() - split, used);
      CHECK(second == HttpParseResult::Complete);
      CHECK(used == request.size() - split);
    }
    else {
      CHECK(first == HttpParseResult::Complete);
    }
    CHECK(parser.validUpgrade());
    CHECK(parser.token() == token);
  }
  for (std::size_t split = 0; split <= response.size(); ++split) {
    HttpResponseParser parser;
    std::size_t used = 0;
    const HttpParseResult first = parser.receive(
      reinterpret_cast<const std::uint8_t *>(response.data()), split, used);
    if (split != response.size()) {
      CHECK(first == HttpParseResult::NeedMore);
      CHECK(parser.receive(reinterpret_cast<const std::uint8_t *>(
        response.data() + split), response.size() - split, used) ==
        HttpParseResult::Complete);
    }
    else {
      CHECK(first == HttpParseResult::Complete);
    }
    CHECK(parser.validUpgrade());
    CHECK(parser.status() == 101);
  }

  HttpRequestParser large_request;
  std::size_t used = 0;
  const std::vector<std::uint8_t> oversized(8 * 1024 + 1, 'x');
  CHECK(large_request.receive(oversized.data(), oversized.size(), used) ==
        HttpParseResult::TooLarge);
  HttpResponseParser large_response;
  CHECK(large_response.receive(oversized.data(), oversized.size(), used) ==
        HttpParseResult::TooLarge);

  for (int status : {403, 404}) {
    const std::string rejected = productivity::bulk::buildUpgradeResponse(status);
    HttpResponseParser parser;
    CHECK(parser.receive(reinterpret_cast<const std::uint8_t *>(rejected.data()),
                         rejected.size(), used) == HttpParseResult::Complete);
    CHECK(parser.status() == status);
    CHECK(!parser.validUpgrade());
  }

  const std::string joined = response + std::string("mux\0bytes", 9);
  HttpResponseParser parser;
  CHECK(parser.receive(reinterpret_cast<const std::uint8_t *>(joined.data()),
                       joined.size(), used) == HttpParseResult::Complete);
  CHECK(used == response.size());
  CHECK(joined.substr(used) == std::string("mux\0bytes", 9));
  CHECK(parser.offeredServices().empty());
  const std::vector<std::string> expected_mic_drive{"mic", "drive"};
  const std::vector<std::string> expected_print_drive_mic{"print", "drive", "mic"};
  const std::string advertised = productivity::bulk::buildUpgradeResponse(
    101, {"mic", "drive", "mic", "future"});
  HttpResponseParser advertised_parser;
  CHECK(advertised_parser.receive(
    reinterpret_cast<const std::uint8_t *>(advertised.data()), advertised.size(), used) ==
    HttpParseResult::Complete);
  CHECK(advertised_parser.offeredServices() == expected_mic_drive);
  CHECK(advertised.find("future") == std::string::npos);

  const std::string custom =
    "HTTP/1.1 101 Switching Protocols\r\n"
    "Connection: Upgrade\r\nUpgrade: productivity-bulk/1\r\n"
    "X-Productivity-Services: print, drive, unknown, mic, print\r\n\r\n";
  HttpResponseParser custom_parser;
  CHECK(custom_parser.receive(
    reinterpret_cast<const std::uint8_t *>(custom.data()), custom.size(), used) ==
    HttpParseResult::Complete);
  CHECK(custom_parser.offeredServices() == expected_print_drive_mic);
  CHECK(productivity::bulk::parseServicesHeader("not-a-service").empty());
}

#ifdef PRODUCTIVITY_BULK_LINK_TLS_TEST

struct Certificate {
  X509 *cert = nullptr;
  EVP_PKEY *key = nullptr;
};

Certificate makeCertificate(const char *name) {
  Certificate result;
  EVP_PKEY_CTX *key_context = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
  CHECK(key_context != nullptr);
  CHECK(EVP_PKEY_keygen_init(key_context) == 1);
  CHECK(EVP_PKEY_CTX_set_rsa_keygen_bits(key_context, 2048) == 1);
  CHECK(EVP_PKEY_keygen(key_context, &result.key) == 1);
  EVP_PKEY_CTX_free(key_context);
  result.cert = X509_new();
  if (result.key == nullptr || result.cert == nullptr) {
    CHECK(false && "creating TLS key pair");
    return result;
  }
  X509_set_version(result.cert, 2);
  ASN1_INTEGER_set(X509_get_serialNumber(result.cert), 1);
  X509_gmtime_adj(X509_getm_notBefore(result.cert), -60);
  X509_gmtime_adj(X509_getm_notAfter(result.cert), 3600);
  X509_set_pubkey(result.cert, result.key);
  X509_NAME *subject = X509_get_subject_name(result.cert);
  X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
    reinterpret_cast<const unsigned char *>(name), -1, -1, 0);
  X509_set_issuer_name(result.cert, subject);
  CHECK(X509_sign(result.cert, result.key, EVP_sha256()) != 0);
  return result;
}

SSL_CTX *makeContext(const Certificate &identity, X509 *trusted) {
  SSL_CTX *context = SSL_CTX_new(TLS_method());
  CHECK(context != nullptr);
  if (context == nullptr) {
    return nullptr;
  }
  CHECK(SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION) == 1);
  CHECK(SSL_CTX_use_certificate(context, identity.cert) == 1);
  CHECK(SSL_CTX_use_PrivateKey(context, identity.key) == 1);
  CHECK(X509_STORE_add_cert(SSL_CTX_get_cert_store(context), trusted) == 1);
  SSL_CTX_set_verify(context, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
  return context;
}

struct TlsSocket {
  ~TlsSocket() {
    if (ssl != nullptr) {
      SSL_free(ssl);  // Abrupt close: no close_notify.
    }
    if (fd >= 0) {
      ::close(fd);
    }
  }
  SSL *ssl = nullptr;
  int fd = -1;
};

bool tlsWrite(SSL *ssl, const void *bytes, std::size_t size) {
  const auto *data = static_cast<const std::uint8_t *>(bytes);
  while (size != 0) {
    const int amount = SSL_write(ssl, data, static_cast<int>(
      (std::min)(size, static_cast<std::size_t>(std::numeric_limits<int>::max()))));
    if (amount <= 0) {
      return false;
    }
    data += amount;
    size -= static_cast<std::size_t>(amount);
  }
  return true;
}

void setSocketTimeout(int fd) {
  timeval timeout{};
  timeout.tv_sec = 5;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}

void pumpTls(Link &link, SSL *ssl) {
  std::array<std::uint8_t, 32768> output{};
  for (int i = 0; i < 100000; ++i) {
    const std::size_t amount = link.mux().pull(output.data(), output.size());
    if (amount == 0) {
      return;
    }
    CHECK(tlsWrite(ssl, output.data(), amount));
  }
  CHECK(false && "TLS mux did not become idle");
}

void runTlsTransfer(SSL *ssl, Mux::Role role, std::uint64_t serial,
                    const std::vector<std::uint8_t> &initial,
                    const std::vector<std::uint8_t> &sent_bytes,
                    const std::vector<std::uint8_t> &expected) {
  Endpoint endpoint(role);
  endpoint.send(serial, 1, sent_bytes, 997);
  if (!initial.empty()) {
    CHECK(endpoint.link->mux().receive(initial.data(), initial.size()));
  }
  pumpTls(*endpoint.link, ssl);
  std::array<std::uint8_t, 32768> input{};
  for (int i = 0; i < 1000 && (endpoint.delivered.empty() || endpoint.sent.empty()); ++i) {
    const int amount = SSL_read(ssl, input.data(), input.size());
    if (amount <= 0) {
      CHECK(false && "TLS connection ended before both copies completed");
      return;
    }
    CHECK(endpoint.link->mux().receive(input.data(), static_cast<std::size_t>(amount)));
    pumpTls(*endpoint.link, ssl);
  }
  CHECK(endpoint.delivered.size() == 1);
  CHECK(endpoint.sent.size() == 1);
  if (!endpoint.delivered.empty()) {
    CHECK(endpoint.delivered.front().bytes == expected);
  }
}

void clientTlsConnection(int listener, const Certificate &client,
                         const Certificate &server, std::uint64_t serial,
                         std::string_view token) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  CHECK(fd >= 0);
  if (fd < 0) {
    return;
  }
  setSocketTimeout(fd);
  sockaddr_in address{};
  socklen_t size = sizeof(address);
  CHECK(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &size) == 0);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  CHECK(::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
  SSL_CTX *context = makeContext(client, server.cert);
  TlsSocket tls;
  tls.fd = fd;
  tls.ssl = SSL_new(context);
  SSL_set_fd(tls.ssl, fd);
  CHECK(SSL_connect(tls.ssl) == 1);
  const std::string request = productivity::bulk::buildUpgradeRequest("localhost", token);
  CHECK(tlsWrite(tls.ssl, request.data(), request.size()));
  HttpResponseParser parser;
  std::vector<std::uint8_t> remaining;
  std::array<std::uint8_t, 8192> input{};
  for (int i = 0; i < 100; ++i) {
    const int amount = SSL_read(tls.ssl, input.data(), input.size());
    CHECK(amount > 0);
    if (amount <= 0) {
      SSL_CTX_free(context);
      return;
    }
    std::size_t consumed = 0;
    const auto result = parser.receive(input.data(), static_cast<std::size_t>(amount), consumed);
    CHECK(result != HttpParseResult::Invalid && result != HttpParseResult::TooLarge);
    if (result != HttpParseResult::Complete) {
      continue;
    }
    CHECK(parser.validUpgrade());
    remaining.assign(input.begin() + consumed, input.begin() + amount);
    break;
  }
  const auto outgoing = payload(12000, static_cast<std::uint32_t>(serial + 20));
  const auto expected = payload(9000, static_cast<std::uint32_t>(serial + 40));
  runTlsTransfer(tls.ssl, Mux::Role::Client, serial, remaining, outgoing, expected);
  SSL_CTX_free(context);
}

void serverTlsConnection(int listener, SSL_CTX *context, std::uint64_t serial,
                         std::string_view token, X509 *client_certificate) {
  const int fd = ::accept(listener, nullptr, nullptr);
  CHECK(fd >= 0);
  if (fd < 0) {
    return;
  }
  setSocketTimeout(fd);
  TlsSocket tls;
  tls.fd = fd;
  tls.ssl = SSL_new(context);
  SSL_set_fd(tls.ssl, fd);
  CHECK(SSL_accept(tls.ssl) == 1);
  X509 *peer = SSL_get_peer_certificate(tls.ssl);
  CHECK(peer != nullptr);
  if (peer != nullptr) {
    CHECK(X509_cmp(peer, client_certificate) == 0);
    X509_free(peer);
  }
  HttpRequestParser parser;
  std::vector<std::uint8_t> remaining;
  std::array<std::uint8_t, 8192> input{};
  bool complete = false;
  for (int i = 0; i < 100 && !complete; ++i) {
    const int amount = SSL_read(tls.ssl, input.data(), input.size());
    CHECK(amount > 0);
    if (amount <= 0) {
      return;
    }
    std::size_t consumed = 0;
    complete = parser.receive(input.data(), static_cast<std::size_t>(amount),
                              consumed) == HttpParseResult::Complete;
    CHECK(parser.validUpgrade() || !complete);
    if (complete) {
      remaining.assign(input.begin() + consumed, input.begin() + amount);
    }
  }
  CHECK(complete);
  CHECK(parser.token() == token);
  const std::string response = productivity::bulk::buildUpgradeResponse(101);
  CHECK(tlsWrite(tls.ssl, response.data(), response.size()));
  const auto outgoing = payload(9000, static_cast<std::uint32_t>(serial + 40));
  const auto expected = payload(12000, static_cast<std::uint32_t>(serial + 20));
  runTlsTransfer(tls.ssl, Mux::Role::Host, serial + 1, remaining, outgoing, expected);
}

void testTlsLoopback() {
  Certificate client = makeCertificate("productivity-test-client");
  Certificate server = makeCertificate("productivity-test-server");
  SSL_CTX *server_context = makeContext(server, client.cert);
  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  CHECK(listener >= 0);
  if (listener < 0 || server_context == nullptr) {
    return;
  }
  int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  CHECK(bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
  CHECK(listen(listener, 4) == 0);
  const std::string token(64, 'c');
  std::thread server_thread([&] {
    serverTlsConnection(listener, server_context, 200, token, client.cert);
    serverTlsConnection(listener, server_context, 300, token, client.cert);
  });
  clientTlsConnection(listener, client, server, 200, token);
  clientTlsConnection(listener, client, server, 300, token);
  server_thread.join();
  close(listener);
  SSL_CTX_free(server_context);
  X509_free(client.cert);
  EVP_PKEY_free(client.key);
  X509_free(server.cert);
  EVP_PKEY_free(server.key);
}

#endif

}  // namespace

int main() {
  testClipboardLimits();
  testConsecutiveCopies();
  testExactAndReplacement();
  testPartialDiscards();
  testServiceBackpressure();
  testServiceHalfClose();
  testHttp();
#ifdef PRODUCTIVITY_BULK_LINK_TLS_TEST
  testTlsLoopback();
#endif
  if (failures.load() != 0) {
    std::fprintf(stderr, "%d bulk link checks failed\n", failures.load());
    return 1;
  }
  std::puts("bulk link tests passed");
  return 0;
}
