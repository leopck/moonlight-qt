#if defined(_WIN32)
#include "productivity/clipboard.h"

#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>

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

  std::cout << "PASS: Moonlight MSVC native Win32 clipboard smoke tests (5/5)\n";
  return 0;
}
#else
int main() { return 0; }
#endif
