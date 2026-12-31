#if defined(_WIN32)
#include "productivity/clipboard.h"
#include "ClipboardSnapshot.h"

#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Bytes = std::vector<std::uint8_t>;
using productivity::clipboard::Manager;

void append32(Bytes &out, std::uint32_t v) {
  for (int s = 0; s < 32; s += 8) out.push_back(static_cast<std::uint8_t>(v >> s));
}

void append64(Bytes &out, std::uint64_t v) {
  for (int s = 0; s < 64; s += 8) out.push_back(static_cast<std::uint8_t>(v >> s));
}

Bytes wideBytes(const std::wstring &text) {
  Bytes out((text.size() + 1) * sizeof(wchar_t), 0);
  std::memcpy(out.data(), text.data(), text.size() * sizeof(wchar_t));
  return out;
}

std::optional<Bytes> readClipboardFormat(UINT format) {
  if (!OpenClipboard(nullptr)) return std::nullopt;
  std::optional<Bytes> result;
  if (HGLOBAL h = static_cast<HGLOBAL>(GetClipboardData(format))) {
    const SIZE_T n = GlobalSize(h);
    if (const void *p = GlobalLock(h)) {
      Bytes b(n);
      std::memcpy(b.data(), p, n);
      GlobalUnlock(h);
      result = std::move(b);
    }
  }
  CloseClipboard();
  return result;
}

std::optional<std::vector<std::wstring>> readClipboardDropFiles() {
  if (!OpenClipboard(nullptr)) return std::nullopt;
  std::optional<std::vector<std::wstring>> result;
  if (HDROP drop = static_cast<HDROP>(GetClipboardData(CF_HDROP))) {
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
    std::vector<std::wstring> paths;
    paths.reserve(count);
    for (UINT i = 0; i < count; ++i) {
      const UINT chars = DragQueryFileW(drop, i, nullptr, 0);
      std::wstring path(chars + 1, L'\0');
      if (DragQueryFileW(drop, i, path.data(), chars + 1) == chars) {
        path.resize(chars);
        paths.push_back(std::move(path));
      }
    }
    result = std::move(paths);
  }
  CloseClipboard();
  return result;
}

bool setClipboardFormatOpen(UINT format, const Bytes &bytes) {
  HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
  if (!h) return false;
  void *p = GlobalLock(h);
  if (!p) {
    GlobalFree(h);
    return false;
  }
  if (!bytes.empty()) {
    std::memcpy(p, bytes.data(), bytes.size());
  }
  GlobalUnlock(h);
  if (!SetClipboardData(format, h)) {
    GlobalFree(h);
    return false;
  }
  return true;
}

bool writeClipboardFormats(const std::vector<std::pair<UINT, Bytes>> &items) {
  if (!OpenClipboard(nullptr)) return false;
  bool ok = EmptyClipboard() != 0;
  for (const auto &item : items) {
    if (!ok) break;
    ok = setClipboardFormatOpen(item.first, item.second);
  }
  CloseClipboard();
  return ok;
}

int makeTempFd(const Bytes &bytes, const std::wstring &tag) {
  wchar_t dir[MAX_PATH + 1]{};
  if (GetTempPathW(MAX_PATH + 1, dir) == 0) return -1;
  std::wstring path = std::wstring(dir) + L"moonlight-clip-smoke-" + tag + L"-" +
                      std::to_wstring(GetCurrentProcessId()) + L".tmp";
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) return -1;
  int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDWR | _O_BINARY);
  if (fd < 0) {
    CloseHandle(h);
    return -1;
  }
  std::size_t off = 0;
  while (off < bytes.size()) {
    const unsigned int chunk = static_cast<unsigned int>(
        (bytes.size() - off) > 65536u ? 65536u : (bytes.size() - off));
    const int wrote = _write(fd, bytes.data() + off, chunk);
    if (wrote <= 0) {
      _close(fd);
      return -1;
    }
    off += static_cast<std::size_t>(wrote);
  }
  if (_lseeki64(fd, 0, SEEK_SET) != 0) {
    _close(fd);
    return -1;
  }
  return fd;
}

struct Outbox {
  std::mutex mu;
  std::condition_variable cv;
  std::optional<Bytes> captured;
  std::uint32_t format = 0;

  void capture(std::uint32_t fmt, std::uint64_t total, int fd) {
    Bytes data(static_cast<std::size_t>(total));
    bool ok = _lseeki64(fd, 0, SEEK_SET) == 0;
    std::size_t off = 0;
    while (ok && off < data.size()) {
      const unsigned int chunk = static_cast<unsigned int>(
          (data.size() - off) > 65536u ? 65536u : (data.size() - off));
      const int got = _read(fd, data.data() + off, chunk);
      if (got <= 0) {
        ok = false;
        break;
      }
      off += static_cast<std::size_t>(got);
    }
    _close(fd);
    if (!ok) return;
    std::lock_guard<std::mutex> lock(mu);
    format = fmt;
    captured = std::move(data);
    cv.notify_one();
  }

  bool waitForCapture(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mu);
    return cv.wait_for(lock, timeout, [&] { return captured.has_value(); });
  }
};

// Receives snapshots from the in-memory SendBufferCallback path.
struct BufferOutbox {
  std::mutex mu;
  std::condition_variable cv;
  std::optional<Bytes> captured;
  std::uint32_t format = 0;
  std::size_t count = 0;

  bool capture(std::uint32_t fmt, Bytes &&bytes) {
    std::lock_guard<std::mutex> lock(mu);
    format = fmt;
    captured = std::move(bytes);
    ++count;
    cv.notify_one();
    return true;
  }

  bool waitForCapture(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mu);
    return cv.wait_for(lock, timeout, [&] { return captured.has_value(); });
  }
};

// Builds a format-1 snapshot from (kind, data) records in the given order.
Bytes snapshotWire(const std::vector<std::pair<std::uint32_t, Bytes>> &records) {
  std::uint64_t total = 32;
  for (const auto &record : records) total += 16 + record.second.size();
  Bytes wire{'P', 'C', 'B', 'B', 1, 0, 1, 0};
  append32(wire, 32);
  append32(wire, static_cast<std::uint32_t>(records.size()));
  append64(wire, total);
  append64(wire, 0);
  for (const auto &record : records) {
    append32(wire, record.first);
    append32(wire, 0);
    append64(wire, record.second.size());
    wire.insert(wire.end(), record.second.begin(), record.second.end());
  }
  return wire;
}

std::optional<std::wstring> environmentValue(const wchar_t *name) {
  const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
  if (size == 0) return std::nullopt;
  std::wstring value(size, L'\0');
  const DWORD written = GetEnvironmentVariableW(name, value.data(), size);
  value.resize(written);
  return value;
}

// Points TMP and TEMP at a missing directory, so any %TEMP% staging fails.
struct MissingTempDirectory {
  std::wstring path;
  std::optional<std::wstring> savedTmp;
  std::optional<std::wstring> savedTemp;

  MissingTempDirectory()
      : path((std::filesystem::temp_directory_path() /
              (L"moonlight-no-temp-" + std::to_wstring(GetCurrentProcessId()) +
               L"-missing")).wstring()),
        savedTmp(environmentValue(L"TMP")),
        savedTemp(environmentValue(L"TEMP")) {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    SetEnvironmentVariableW(L"TMP", path.c_str());
    SetEnvironmentVariableW(L"TEMP", path.c_str());
  }
  ~MissingTempDirectory() {
    SetEnvironmentVariableW(L"TMP", savedTmp ? savedTmp->c_str() : nullptr);
    SetEnvironmentVariableW(L"TEMP", savedTemp ? savedTemp->c_str() : nullptr);
  }
  MissingTempDirectory(const MissingTempDirectory &) = delete;
  MissingTempDirectory &operator=(const MissingTempDirectory &) = delete;

  bool active() const {
    wchar_t buffer[MAX_PATH + 1]{};
    const DWORD length = GetTempPathW(MAX_PATH + 1, buffer);
    return length != 0 && std::wstring(buffer, length).rfind(path, 0) == 0 &&
           GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
  }
};

void logStartFailure(const char *stage, std::uint32_t err) {
  std::cerr << "Startup failed at " << stage << " (" << err << ")\n";
}
} // namespace

int main() {
  const char *opt = std::getenv("SUNSHINE_NATIVE_WINDOWS_CLIPBOARD_TEST");
  if (!opt || std::strcmp(opt, "1") != 0) {
    std::cout << "Skipped (set SUNSHINE_NATIVE_WINDOWS_CLIPBOARD_TEST=1)\n";
    return 0;
  }

  // 1. Receive-first at zero initial sequence, no echo.
  {
    Manager receiver;
    Outbox echo;
    if (!receiver.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { echo.capture(f, t, fd); },
            {}, logStartFailure)) {
      std::cerr << "FAIL [1]: receiver.start()\n";
      return 1;
    }

    const Bytes expected = wideBytes(L"Moonlight MSVC receive-first \u03bb");
    const std::uint64_t total = 48 + expected.size();
    Bytes wire{'P', 'C', 'B', 'B', 1, 0, 1, 0, 32, 0, 0, 0, 1, 0, 0, 0};
    append64(wire, total);
    append64(wire, 0);
    append32(wire, 1);
    append32(wire, 0);
    append64(wire, expected.size());
    wire.insert(wire.end(), expected.begin(), expected.end());

    const int fd = makeTempFd(wire, L"rx1");
    if (fd < 0 || !receiver.applyRemote(productivity::clipboard::kSnapshotFormatId, total, fd)) {
      std::cerr << "FAIL [1]: applyRemote()\n";
      return 2;
    }

    bool matched = false;
    for (int i = 0; i < 100; ++i) {
      if (readClipboardFormat(CF_UNICODETEXT) == expected) {
        matched = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!matched) {
      std::cerr << "FAIL [1]: remote Unicode did not land on Windows clipboard\n";
      return 3;
    }
    if (echo.waitForCapture(std::chrono::milliseconds(150))) {
      std::cerr << "FAIL [1]: remote apply triggered outbound echo\n";
      return 4;
    }
    receiver.stop();
  }

  // 2. Capture padded CF_UNICODETEXT with non-zero trailing heap garbage.
  {
    Manager source;
    Outbox outbound;
    if (!source.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { outbound.capture(f, t, fd); },
            {}, logStartFailure)) {
      std::cerr << "FAIL [2]: source.start()\n";
      return 5;
    }

    const Bytes expected = wideBytes(L"Padded Ctrl+C \u03c6");
    Bytes padded = expected;
    padded.insert(padded.end(), {0xDE, 0xAD, 0xBE, 0xEF, 0x11, 0x22});
    if (!writeClipboardFormats({{CF_UNICODETEXT, padded}})) {
      std::cerr << "FAIL [2]: writeClipboardFormats()\n";
      return 6;
    }
    if (!outbound.waitForCapture(std::chrono::seconds(5)) ||
        outbound.format != productivity::clipboard::kSnapshotFormatId ||
        outbound.captured->size() != 48 + expected.size() ||
        std::memcmp(outbound.captured->data() + 48, expected.data(), expected.size()) != 0) {
      std::cerr << "FAIL [2]: padded Unicode capture mismatch\n";
      return 7;
    }
    source.stop();
  }

  // 3. Multi-format snapshot (Unicode + HTML + PNG + DIB) full round-trip with MSVC.
  {
    const UINT htmlFmt = RegisterClipboardFormatW(L"HTML Format");
    const UINT pngFmt = RegisterClipboardFormatW(L"PNG");
    if (htmlFmt == 0 || pngFmt == 0) {
      std::cerr << "FAIL [3]: RegisterClipboardFormatW\n";
      return 8;
    }
    const Bytes expectedText = wideBytes(L"Rich + image \U0001F4BB");
    const std::string htmlStr = "Version:0.9\r\nStartHTML:00000000\r\nEndHTML:00000038\r\n<b>Hi</b>";
    const Bytes expectedHtml(htmlStr.begin(), htmlStr.end());
    const Bytes expectedPng{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 1, 2, 3, 4};
    Bytes expectedDib(40 + 16, 0);
    expectedDib[0] = 40; // BITMAPINFOHEADER.biSize
    expectedDib[4] = 2;  // width = 2
    expectedDib[8] = 2;  // height = 2
    expectedDib[12] = 1; // planes = 1
    expectedDib[14] = 32;// bitCount = 32

    Manager source;
    Outbox outbound;
    if (!source.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { outbound.capture(f, t, fd); },
            {}, logStartFailure)) {
      std::cerr << "FAIL [3]: source.start()\n";
      return 9;
    }
    if (!writeClipboardFormats({
            {CF_UNICODETEXT, expectedText},
            {htmlFmt, expectedHtml},
            {pngFmt, expectedPng},
            {CF_DIB, expectedDib},
        })) {
      std::cerr << "FAIL [3]: writeClipboardFormats()\n";
      return 10;
    }
    if (!outbound.waitForCapture(std::chrono::seconds(5)) ||
        outbound.format != productivity::clipboard::kSnapshotFormatId) {
      std::cerr << "FAIL [3]: multi-format capture failed\n";
      return 11;
    }
    source.stop();

    writeClipboardFormats({});
    Manager receiver;
    Outbox echo;
    if (!receiver.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { echo.capture(f, t, fd); },
            {}, logStartFailure)) {
      std::cerr << "FAIL [3]: receiver.start()\n";
      return 12;
    }
    const int fd = makeTempFd(*outbound.captured, L"rx3");
    if (fd < 0 || !receiver.applyRemote(outbound.format, outbound.captured->size(), fd)) {
      std::cerr << "FAIL [3]: applyRemote()\n";
      return 13;
    }
    bool matched = false;
    for (int i = 0; i < 100; ++i) {
      if (readClipboardFormat(pngFmt) == expectedPng &&
          readClipboardFormat(CF_UNICODETEXT) == expectedText &&
          readClipboardFormat(htmlFmt) == expectedHtml &&
          readClipboardFormat(CF_DIB) == expectedDib) {
        matched = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!matched || echo.waitForCapture(std::chrono::milliseconds(150))) {
      std::cerr << "FAIL [3]: multi-format round-trip or echo check failed\n";
      return 14;
    }
    receiver.stop();
  }

  // 4. Explorer CF_HDROP directory + binary file archive staging & extraction with MSVC.
  {
    namespace fs = std::filesystem;
    const fs::path srcRoot = fs::temp_directory_path() /
        (L"moonlight-msvc-drop-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(srcRoot, ec);
    fs::create_directories(srcRoot / L"sub", ec);
    const Bytes binaryPayload{0x00, 0x01, 0x7F, 0x80, 0xFE, 0xFF, 'M', 'L', 'P'};
    {
      std::ofstream out(srcRoot / L"sub" / L"data.bin", std::ios::binary);
      out.write(reinterpret_cast<const char *>(binaryPayload.data()),
                static_cast<std::streamsize>(binaryPayload.size()));
    }

    const std::wstring rootPath = srcRoot.wstring();
    Bytes dropBytes(sizeof(DROPFILES) + (rootPath.size() + 2) * sizeof(wchar_t), 0);
    DROPFILES header{};
    header.pFiles = sizeof(DROPFILES);
    header.fWide = TRUE;
    std::memcpy(dropBytes.data(), &header, sizeof(header));
    std::memcpy(dropBytes.data() + sizeof(DROPFILES), rootPath.data(),
                rootPath.size() * sizeof(wchar_t));

    Manager source;
    Outbox outbound;
    if (!source.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { outbound.capture(f, t, fd); },
            {}, logStartFailure)) {
      std::cerr << "FAIL [4]: source.start()\n";
      return 15;
    }
    if (!writeClipboardFormats({{CF_HDROP, dropBytes}})) {
      std::cerr << "FAIL [4]: writeClipboardFormats(CF_HDROP)\n";
      return 16;
    }
    if (!outbound.waitForCapture(std::chrono::seconds(5)) ||
        outbound.format != productivity::clipboard::kFileArchiveFormatId) {
      std::cerr << "FAIL [4]: CF_HDROP archive capture failed\n";
      return 17;
    }
    source.stop();

    writeClipboardFormats({});
    Manager receiver;
    Outbox echo;
    if (!receiver.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { echo.capture(f, t, fd); },
            {}, logStartFailure)) {
      std::cerr << "FAIL [4]: receiver.start()\n";
      return 18;
    }
    const int fd = makeTempFd(*outbound.captured, L"rx4");
    if (fd < 0 || !receiver.applyRemote(outbound.format, outbound.captured->size(), fd)) {
      std::cerr << "FAIL [4]: applyRemote(CF_HDROP)\n";
      return 19;
    }
    std::optional<std::vector<std::wstring>> staged;
    for (int i = 0; i < 100; ++i) {
      staged = readClipboardDropFiles();
      if (staged.has_value() && staged->size() == 1 && staged->front() != rootPath) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!staged.has_value() || staged->size() != 1) {
      std::cerr << "FAIL [4]: staged CF_HDROP not applied\n";
      return 20;
    }
    Bytes extracted;
    {
      std::ifstream in(fs::path(staged->front()) / L"sub" / L"data.bin", std::ios::binary);
      extracted.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    if (extracted != binaryPayload || echo.waitForCapture(std::chrono::milliseconds(150))) {
      std::cerr << "FAIL [4]: extracted binary mismatch or echo detected\n";
      return 21;
    }
    receiver.stop();
    fs::remove_all(srcRoot, ec);
  }

  // 5. Verify %TEMP% DELETE_ON_CLOSE + _dup + fclose lifetime and zero temp-file leak.
  {
    wchar_t dir[MAX_PATH + 1]{};
    if (GetTempPathW(MAX_PATH + 1, dir) == 0) {
      std::cerr << "FAIL [5]: GetTempPathW\n";
      return 22;
    }
    const std::wstring path = std::wstring(dir) + L"moonlight-delclose-" +
                              std::to_wstring(GetCurrentProcessId()) + L".tmp";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      std::cerr << "FAIL [5]: CreateFileW\n";
      return 23;
    }
    int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDWR | _O_BINARY);
    FILE *f = fd >= 0 ? _fdopen(fd, "w+b") : nullptr;
    if (!f) {
      if (fd >= 0) _close(fd); else CloseHandle(h);
      std::cerr << "FAIL [5]: _fdopen\n";
      return 24;
    }
    const char msg[] = "dup-survives-fclose";
    std::fwrite(msg, 1, sizeof(msg), f);
    std::fflush(f);
    _fseeki64(f, 0, SEEK_SET);
    int dupFd = _dup(_fileno(f));
    std::fclose(f);
    char buf[sizeof(msg)]{};
    const int got = dupFd >= 0 ? _read(dupFd, buf, sizeof(buf)) : -1;
    if (dupFd >= 0) _close(dupFd);
    if (got != static_cast<int>(sizeof(msg)) || std::memcmp(buf, msg, sizeof(msg)) != 0) {
      std::cerr << "FAIL [5]: duplicated fd read mismatch\n";
      return 25;
    }
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
      std::cerr << "FAIL [5]: DELETE_ON_CLOSE temp file leaked\n";
      return 26;
    }
  }

  // 6. In-memory fast path: a snapshot <= 4 MiB moves through RAM in both
  //    directions with every %TEMP% file creation forced to fail.
  {
    using productivity::clipboard::kSnapshotFormatId;
    const UINT pngFmt = RegisterClipboardFormatW(L"PNG");
    const Bytes text = wideBytes(L"Moonlight in-memory \u03bb\U0001F680");
    Bytes image(192u * 1024u + 3u);
    for (std::size_t i = 0; i < image.size(); ++i) {
      image[i] = static_cast<std::uint8_t>((i * 29u + 1u) & 0xFFu);
    }
    const Bytes wire = snapshotWire({{1, text}, {5, image}});
    MissingTempDirectory noTemp;
    if (pngFmt == 0 || wire.size() > productivity::clipboard::kInMemoryStagingMaxBytes ||
        !noTemp.active()) {
      std::cerr << "FAIL [6]: fixture or TMP redirection\n";
      return 27;
    }

    Manager source;
    Outbox outbound;
    BufferOutbox outboundBuffers;
    if (!source.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { outbound.capture(f, t, fd); },
            {}, logStartFailure,
            [&](std::uint32_t f, Bytes &&b) { return outboundBuffers.capture(f, std::move(b)); })) {
      std::cerr << "FAIL [6]: source.start()\n";
      return 28;
    }
    if (!writeClipboardFormats({{CF_UNICODETEXT, text}, {pngFmt, image}})) {
      std::cerr << "FAIL [6]: writeClipboardFormats()\n";
      return 29;
    }
    if (!outboundBuffers.waitForCapture(std::chrono::seconds(5)) ||
        outboundBuffers.format != kSnapshotFormatId || *outboundBuffers.captured != wire) {
      std::cerr << "FAIL [6]: in-memory capture missing or wire bytes differ\n";
      return 30;
    }
    source.stop();
    const auto sent = source.telemetry();
    if (outbound.waitForCapture(std::chrono::milliseconds(1)) || sent.captureCount != 1 ||
        sent.inMemoryCaptures < 1 || sent.diskCaptures != 0 || sent.bytesSent != wire.size()) {
      std::cerr << "FAIL [6]: capture used the fd path or telemetry is wrong\n";
      return 31;
    }

    writeClipboardFormats({});
    Manager receiver;
    Outbox echo;
    BufferOutbox echoBuffers;
    if (!receiver.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { echo.capture(f, t, fd); },
            {}, logStartFailure,
            [&](std::uint32_t f, Bytes &&b) { return echoBuffers.capture(f, std::move(b)); })) {
      std::cerr << "FAIL [6]: receiver.start()\n";
      return 32;
    }
    if (!receiver.applyRemoteBuffer(kSnapshotFormatId, wire)) {
      std::cerr << "FAIL [6]: applyRemoteBuffer()\n";
      return 33;
    }
    bool matched = false;
    for (int i = 0; i < 100; ++i) {
      if (readClipboardFormat(pngFmt) == image && readClipboardFormat(CF_UNICODETEXT) == text) {
        matched = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!matched) {
      std::cerr << "FAIL [6]: in-memory snapshot did not land on Windows clipboard\n";
      return 34;
    }
    if (echo.waitForCapture(std::chrono::milliseconds(150)) ||
        echoBuffers.waitForCapture(std::chrono::milliseconds(1))) {
      std::cerr << "FAIL [6]: in-memory apply triggered outbound echo\n";
      return 35;
    }
    receiver.stop();
    const auto received = receiver.telemetry();
    if (received.applyCount != 1 || received.inMemoryApplies < 1 || received.diskApplies != 0 ||
        received.bytesReceived != wire.size() || received.captureCount != 0) {
      std::cerr << "FAIL [6]: apply telemetry is wrong\n";
      return 36;
    }
  }

  // 7. A snapshot above 4 MiB keeps the %TEMP% fd path even with a buffer
  //    callback, and applyRemoteBuffer rejects oversized or non-snapshot input.
  {
    using productivity::clipboard::kSnapshotFormatId;
    const UINT pngFmt = RegisterClipboardFormatW(L"PNG");
    const Bytes text = wideBytes(L"Five MiB image");
    const Bytes image(5u * 1024u * 1024u, 0x5A);
    const Bytes wire = snapshotWire({{1, text}, {5, image}});

    Manager source;
    Outbox outbound;
    BufferOutbox outboundBuffers;
    if (pngFmt == 0 ||
        !source.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { outbound.capture(f, t, fd); },
            {}, logStartFailure,
            [&](std::uint32_t f, Bytes &&b) { return outboundBuffers.capture(f, std::move(b)); })) {
      std::cerr << "FAIL [7]: source.start()\n";
      return 37;
    }
    if (!writeClipboardFormats({{CF_UNICODETEXT, text}, {pngFmt, image}})) {
      std::cerr << "FAIL [7]: writeClipboardFormats()\n";
      return 38;
    }
    if (!outbound.waitForCapture(std::chrono::seconds(10)) ||
        outbound.format != kSnapshotFormatId || *outbound.captured != wire) {
      std::cerr << "FAIL [7]: large snapshot did not use the fd path\n";
      return 39;
    }
    source.stop();
    const auto sent = source.telemetry();
    if (outboundBuffers.count != 0 || sent.diskCaptures != 1 || sent.inMemoryCaptures != 0 ||
        sent.bytesSent != wire.size()) {
      std::cerr << "FAIL [7]: large capture telemetry is wrong\n";
      return 40;
    }

    writeClipboardFormats({});
    Manager receiver;
    Outbox echo;
    if (!receiver.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { echo.capture(f, t, fd); },
            {}, logStartFailure)) {
      std::cerr << "FAIL [7]: receiver.start()\n";
      return 41;
    }
    const Bytes tinySnapshot = snapshotWire({{1, text}});
    if (receiver.applyRemoteBuffer(kSnapshotFormatId, wire) ||
        receiver.applyRemoteBuffer(productivity::clipboard::kFileArchiveFormatId, tinySnapshot) ||
        receiver.applyRemoteBuffer(kSnapshotFormatId, Bytes(tinySnapshot.begin(), tinySnapshot.begin() + 31))) {
      std::cerr << "FAIL [7]: applyRemoteBuffer accepted invalid input\n";
      return 42;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    receiver.stop();
    if (readClipboardFormat(CF_UNICODETEXT).has_value() || receiver.telemetry().applyCount != 0) {
      std::cerr << "FAIL [7]: rejected buffer changed the clipboard\n";
      return 43;
    }
  }

  // 8. RC5 kinds: image/svg+xml (8) and XML Spreadsheet (9) round-trip with
  //    CF_UNICODETEXT through the in-memory fast path, with no echo.
  {
    using productivity::clipboard::kSnapshotFormatId;
    const UINT svgFmt = RegisterClipboardFormatW(L"image/svg+xml");
    const UINT sheetFmt = RegisterClipboardFormatW(L"XML Spreadsheet");
    const Bytes text = wideBytes(L"Cell A1\tCell B1 \u03bb");
    const std::string svgSource =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\">"
        "<rect width=\"8\" height=\"8\" fill=\"#76b900\"/></svg>";
    const std::string sheetSource =
        "<?xml version=\"1.0\"?>\r\n"
        "<Workbook xmlns=\"urn:schemas-microsoft-com:office:spreadsheet\" "
        "xmlns:ss=\"urn:schemas-microsoft-com:office:spreadsheet\">"
        "<Worksheet ss:Name=\"Sheet1\"><Table><Row>"
        "<Cell><Data ss:Type=\"String\">Cell A1</Data></Cell>"
        "<Cell ss:Formula=\"=1+1\"><Data ss:Type=\"Number\">2</Data></Cell>"
        "</Row></Table></Worksheet></Workbook>";
    const Bytes svg(svgSource.begin(), svgSource.end());
    const Bytes sheet(sheetSource.begin(), sheetSource.end());
    // Capture walks the format table in kind order: text, SVG, XML Spreadsheet.
    const Bytes wire = snapshotWire({{1, text}, {8, svg}, {9, sheet}});
    MissingTempDirectory noTemp;
    if (svgFmt == 0 || sheetFmt == 0 ||
        wire.size() > productivity::clipboard::kInMemoryStagingMaxBytes || !noTemp.active()) {
      std::cerr << "FAIL [8]: fixture or TMP redirection\n";
      return 44;
    }

    Manager source;
    Outbox outbound;
    BufferOutbox outboundBuffers;
    if (!source.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { outbound.capture(f, t, fd); },
            {}, logStartFailure,
            [&](std::uint32_t f, Bytes &&b) { return outboundBuffers.capture(f, std::move(b)); })) {
      std::cerr << "FAIL [8]: source.start()\n";
      return 45;
    }
    if (!writeClipboardFormats({{CF_UNICODETEXT, text}, {svgFmt, svg}, {sheetFmt, sheet}})) {
      std::cerr << "FAIL [8]: writeClipboardFormats()\n";
      return 46;
    }
    if (!outboundBuffers.waitForCapture(std::chrono::seconds(5)) ||
        outboundBuffers.format != kSnapshotFormatId || *outboundBuffers.captured != wire) {
      std::cerr << "FAIL [8]: in-memory capture missing or wire bytes differ\n";
      return 47;
    }
    source.stop();
    const auto sent = source.telemetry();
    if (outbound.waitForCapture(std::chrono::milliseconds(1)) || sent.captureCount != 1 ||
        sent.inMemoryCaptures < 1 || sent.diskCaptures != 0 || sent.bytesSent != wire.size()) {
      std::cerr << "FAIL [8]: capture used the fd path or telemetry is wrong\n";
      return 48;
    }

    writeClipboardFormats({});
    Manager receiver;
    Outbox echo;
    BufferOutbox echoBuffers;
    if (!receiver.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { echo.capture(f, t, fd); },
            {}, logStartFailure,
            [&](std::uint32_t f, Bytes &&b) { return echoBuffers.capture(f, std::move(b)); })) {
      std::cerr << "FAIL [8]: receiver.start()\n";
      return 49;
    }
    if (!receiver.applyRemoteBuffer(kSnapshotFormatId, wire)) {
      std::cerr << "FAIL [8]: applyRemoteBuffer()\n";
      return 50;
    }
    bool matched = false;
    for (int i = 0; i < 100; ++i) {
      if (readClipboardFormat(sheetFmt) == sheet && readClipboardFormat(svgFmt) == svg &&
          readClipboardFormat(CF_UNICODETEXT) == text) {
        matched = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!matched) {
      std::cerr << "FAIL [8]: SVG/XML Spreadsheet snapshot did not land on Windows clipboard\n";
      return 51;
    }
    if (echo.waitForCapture(std::chrono::milliseconds(150)) ||
        echoBuffers.waitForCapture(std::chrono::milliseconds(1))) {
      std::cerr << "FAIL [8]: SVG/XML Spreadsheet apply triggered outbound echo\n";
      return 52;
    }
    receiver.stop();
    const auto received = receiver.telemetry();
    if (received.applyCount != 1 || received.inMemoryApplies < 1 || received.diskApplies != 0 ||
        received.bytesReceived != wire.size() || received.captureCount != 0) {
      std::cerr << "FAIL [8]: apply telemetry is wrong\n";
      return 53;
    }
  }

  // 9. RC6 legacy mode filters SVG and XML Spreadsheet but keeps exact text.
  {
    using productivity::clipboard::kSnapshotFormatId;
    const UINT svgFmt = RegisterClipboardFormatW(L"image/svg+xml");
    const UINT sheetFmt = RegisterClipboardFormatW(L"XML Spreadsheet");
    const Bytes text = wideBytes(L"Legacy peer text \u03bb");
    const Bytes svg{'<', 's', 'v', 'g', '/', '>'};
    const Bytes sheet{'<', 'W', 'o', 'r', 'k', 'b', 'o', 'o', 'k', '/', '>'};
    const Bytes textOnlyWire = snapshotWire({{1, text}});
    productivity::clipboard::StartOptions options;
    options.allowExtendedFormats = false;

    Manager source;
    Outbox outbound;
    if (svgFmt == 0 || sheetFmt == 0 ||
        !source.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { outbound.capture(f, t, fd); },
            {}, logStartFailure, {}, options)) {
      std::cerr << "FAIL [9]: legacy source.start()\n";
      return 54;
    }
    if (!writeClipboardFormats({{CF_UNICODETEXT, text}, {svgFmt, svg}, {sheetFmt, sheet}})) {
      std::cerr << "FAIL [9]: writeClipboardFormats()\n";
      return 55;
    }
    if (!outbound.waitForCapture(std::chrono::seconds(5)) ||
        outbound.format != kSnapshotFormatId || *outbound.captured != textOnlyWire) {
      std::cerr << "FAIL [9]: extended formats were not filtered correctly\n";
      return 56;
    }
    source.stop();
  }

  // 10. RC6 skips unknown kind 42, then applies the following Unicode entry.
  {
    using productivity::clipboard::kSnapshotFormatId;
    writeClipboardFormats({});
    Manager receiver;
    Outbox echo;
    if (!receiver.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { echo.capture(f, t, fd); },
            {}, logStartFailure)) {
      std::cerr << "FAIL [10]: receiver.start()\n";
      return 57;
    }
    const Bytes unknown{'u', 'n', 'k', 'n', 'o', 'w', 'n', '-', '4', '2'};
    const Bytes text = wideBytes(L"Text after unknown kind 42");
    const Bytes wire = snapshotWire({{42, unknown}, {1, text}});
    if (!receiver.applyRemoteBuffer(kSnapshotFormatId, wire)) {
      std::cerr << "FAIL [10]: applyRemoteBuffer() rejected unknown-kind snapshot\n";
      return 58;
    }
    bool matched = false;
    for (int i = 0; i < 100; ++i) {
      if (readClipboardFormat(CF_UNICODETEXT) == text) {
        matched = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!matched || receiver.telemetry().applyCount != 1) {
      std::cerr << "FAIL [10]: text after unknown kind did not land\n";
      return 59;
    }
    if (echo.waitForCapture(std::chrono::milliseconds(150))) {
      std::cerr << "FAIL [10]: unknown-kind apply triggered outbound echo\n";
      return 60;
    }
    receiver.stop();
  }

  // 11. Read-only mode rejects buffer and fd applies without changing local text.
  {
    using productivity::clipboard::kSnapshotFormatId;
    const Bytes localText = wideBytes(L"Local read-only baseline");
    const Bytes remoteText = wideBytes(L"Remote write must not land");
    if (!writeClipboardFormats({{CF_UNICODETEXT, localText}})) {
      std::cerr << "FAIL [11]: local clipboard baseline\n";
      return 61;
    }
    productivity::clipboard::StartOptions options;
    options.allowRemoteApply = false;
    Manager receiver;
    Outbox outbound;
    if (!receiver.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { outbound.capture(f, t, fd); },
            {}, logStartFailure, {}, options)) {
      std::cerr << "FAIL [11]: read-only receiver.start()\n";
      return 62;
    }
    const Bytes wire = snapshotWire({{1, remoteText}});
    if (receiver.applyRemoteBuffer(kSnapshotFormatId, wire)) {
      std::cerr << "FAIL [11]: read-only mode accepted a buffer\n";
      return 63;
    }
    const int fd = makeTempFd(wire, L"read-only");
    if (fd < 0) {
      std::cerr << "FAIL [11]: makeTempFd()\n";
      return 64;
    }
    const bool accepted = receiver.applyRemote(kSnapshotFormatId, wire.size(), fd);
#ifdef _MSC_VER
    const auto prevInvalidParamHandler = _set_thread_local_invalid_parameter_handler(
        [](const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {});
#endif
    const __int64 closedProbe = _lseeki64(fd, 0, SEEK_CUR);
#ifdef _MSC_VER
    _set_thread_local_invalid_parameter_handler(prevInvalidParamHandler);
#endif
    if (accepted || closedProbe != -1) {
      std::cerr << "FAIL [11]: read-only fd was accepted or left open\n";
      return 65;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    if (readClipboardFormat(CF_UNICODETEXT) != localText ||
        receiver.telemetry().applyCount != 0 ||
        outbound.waitForCapture(std::chrono::milliseconds(1))) {
      std::cerr << "FAIL [11]: rejected remote snapshot changed local clipboard\n";
      return 66;
    }
    receiver.stop();
  }

  // 13. The phone clients' portable codec and the native clipboard read each other.
  {
    const std::u16string typed = u"Phone line 1\nline 2 \u03bb";
    const std::wstring pasted = L"Phone line 1\r\nline 2 \u03bb";
    const auto *units = reinterpret_cast<const std::uint16_t *>(typed.data());
    Bytes text(LiClipboardEncodeText(units, typed.size(), nullptr, 0));
    LiClipboardEncodeText(units, typed.size(), text.data(), text.size());
    const LI_CLIP_ITEM item {LI_CLIP_TEXT, text.data(), text.size()};
    Bytes wire(LiClipboardBuildSnapshot(&item, 1, nullptr, 0));
    LiClipboardBuildSnapshot(&item, 1, wire.data(), wire.size());

    writeClipboardFormats({});
    Manager native;
    Outbox outbound;
    BufferOutbox outboundBuffers;
    if (!native.start(
            [&](std::uint32_t f, std::uint64_t t, int fd) { outbound.capture(f, t, fd); },
            {}, logStartFailure,
            [&](std::uint32_t f, Bytes &&b) { return outboundBuffers.capture(f, std::move(b)); })) {
      std::cerr << "FAIL [13]: start()\n";
      return 74;
    }
    if (!native.applyRemoteBuffer(productivity::clipboard::kSnapshotFormatId, wire)) {
      std::cerr << "FAIL [13]: native side rejected the portable snapshot\n";
      return 75;
    }
    bool matched = false;
    for (int i = 0; i < 100 && !matched; ++i) {
      matched = readClipboardFormat(CF_UNICODETEXT) == wideBytes(pasted);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!matched) {
      std::cerr << "FAIL [13]: phone text did not land on the Windows clipboard\n";
      return 76;
    }

    // A plain screenshot: 2x1 pixels, 32 bits, no PNG.
    Bytes dib(40 + 8);
    dib[0] = 40;
    dib[4] = 2;
    dib[8] = 1;
    dib[12] = 1;
    dib[14] = 32;
    const Bytes copied = wideBytes(L"PC\r\ntext");
    if (!writeClipboardFormats({{CF_UNICODETEXT, copied}, {CF_DIB, dib}}) ||
        !outboundBuffers.waitForCapture(std::chrono::seconds(5))) {
      std::cerr << "FAIL [13]: no native capture\n";
      return 77;
    }
    const Bytes &sent = *outboundBuffers.captured;
    LI_CLIP_ITEM items[LI_CLIP_MAX_ITEMS];
    const int count = LiClipboardParseSnapshot(sent.data(), sent.size(), items);
    bool textOk = false;
    bool imageOk = false;
    for (int i = 0; i < count; ++i) {
      if (items[i].kind == LI_CLIP_TEXT) {
        std::u16string read(LiClipboardDecodeText(items[i].data, items[i].size, nullptr, 0), u'\0');
        LiClipboardDecodeText(items[i].data, items[i].size,
                              reinterpret_cast<std::uint16_t *>(read.data()), read.size());
        textOk = read == u"PC\ntext";
      } else if (items[i].kind == LI_CLIP_DIB) {
        std::uint8_t header[LI_CLIP_BMP_HEADER_BYTES];
        imageOk = items[i].size >= dib.size() &&
                  LiClipboardBmpHeader(items[i].data, items[i].size, header) == 0 && header[10] == 54;
      }
    }
    native.stop();
    if (!textOk || !imageOk) {
      std::cerr << "FAIL [13]: portable codec could not read the native snapshot (" << count << " items)\n";
      return 78;
    }
  }

  // 14. A program that announces a copy and adds the content later (as .NET does)
  //     must be able to finish it, and content that is made on request still arrives.
  {
    const std::wstring late = L"Added after 300 ms";
    const std::wstring onRequest = L"Made on request";
    for (const bool answers : {false, true}) {
      Manager native;
      Outbox outbound;
      if (!native.start([&](std::uint32_t f, std::uint64_t t, int fd) { outbound.capture(f, t, fd); }, {},
                        logStartFailure)) {
        std::cerr << "FAIL [14]: start()\n";
        return 79;
      }
      std::atomic<bool> copied {false};
      std::atomic<bool> done {false};
      std::thread program([&]() {
        WNDCLASSW windowClass {};
        windowClass.lpfnWndProc = [](HWND window, UINT message, WPARAM format, LPARAM param) -> LRESULT {
          if (message == WM_RENDERFORMAT && format == CF_UNICODETEXT) {
            setClipboardFormatOpen(CF_UNICODETEXT, wideBytes(L"Made on request"));
            return 0;
          }
          return DefWindowProcW(window, message, format, param);
        };
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.lpszClassName = L"ClipboardSmokeOwner";
        RegisterClassW(&windowClass);
        const HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                            windowClass.hInstance, nullptr);
        if (!window || !OpenClipboard(window)) {
          return;
        }
        EmptyClipboard();
        SetClipboardData(CF_UNICODETEXT, nullptr);
        CloseClipboard();
        if (answers) {
          copied = true;
          while (!done) {
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
              DispatchMessageW(&message);
            }
            Sleep(10);
          }
        } else {
          Sleep(300);
          // The retries that .NET makes, without handling messages in between.
          for (int attempt = 0; attempt < 10 && !copied; ++attempt) {
            if (OpenClipboard(window)) {
              EmptyClipboard();
              copied = setClipboardFormatOpen(CF_UNICODETEXT, wideBytes(late));
              CloseClipboard();
            } else {
              Sleep(100);
            }
          }
        }
        DestroyWindow(window);
      });
      const bool captured = outbound.waitForCapture(std::chrono::seconds(8));
      done = true;
      program.join();
      native.stop();
      if (!copied) {
        std::cerr << "FAIL [14]: clipboard sync blocked another program's copy\n";
        return 80;
      }
      LI_CLIP_ITEM items[LI_CLIP_MAX_ITEMS];
      const Bytes expected = wideBytes(answers ? onRequest : late);
      if (!captured || LiClipboardParseSnapshot(outbound.captured->data(), outbound.captured->size(), items) != 1 ||
          Bytes(static_cast<const std::uint8_t *>(items[0].data),
                static_cast<const std::uint8_t *>(items[0].data) + items[0].size) != expected) {
        std::cerr << "FAIL [14]: content was not sent, case " << answers << "\n";
        return 81;
      }
    }
  }

  // 12. Two sessions that pass each copy on to the other must not send it in circles,
  //     but the same text copied again by the user is sent again.
  {
    Manager first;
    Manager second;
    std::atomic<int> sent{0};
    const auto connect = [&sent](Manager &from, Manager &to, int delayMs) {
      return from.start(
          [&](std::uint32_t f, std::uint64_t t, int fd) {
            ++sent;
            to.applyRemote(f, t, fd);
          },
          {}, logStartFailure,
          [&, delayMs](std::uint32_t f, Bytes &&bytes) {
            // Without a delay each side still handles its own copy and rejects the
            // other one as outdated. Then nothing is passed on and nothing is tested.
            std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
            ++sent;
            return to.applyRemoteBuffer(f, std::move(bytes));
          },
          {});
    };
    if (!connect(first, second, 200) || !connect(second, first, 0)) {
      std::cerr << "FAIL [12]: start()\n";
      return 71;
    }
    const Bytes text = wideBytes(L"Copied once by the user");
    int before = 0;
    for (int round = 0; round < 2; ++round) {
      if (!writeClipboardFormats({{CF_UNICODETEXT, text}})) {
        std::cerr << "FAIL [12]: local copy\n";
        return 72;
      }
      std::this_thread::sleep_for(std::chrono::seconds(4));
      const int now = sent;
      if (now == before || now > before + 4) {
        std::cerr << "FAIL [12]: round " << round << " sent " << now - before << " times\n";
        return 73;
      }
      before = now;
    }
    first.stop();
    second.stop();
    // Which side is first to accept the other's copy depends on timing.
    if (first.telemetry().applyCount + second.telemetry().applyCount == 0) {
      std::cerr << "FAIL [12]: nothing was passed on\n";
      return 75;
    }
    if (readClipboardFormat(CF_UNICODETEXT) != text) {
      std::cerr << "FAIL [12]: the text changed\n";
      return 74;
    }
  }

  std::cout << "PASS: Moonlight MSVC native Win32 clipboard smoke tests (14/14)\n";
  return 0;
}
#else
int main() { return 0; }
#endif
