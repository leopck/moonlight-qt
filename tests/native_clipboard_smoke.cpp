#if defined(_WIN32)
#include "productivity/clipboard.h"

#include <windows.h>
#include <fcntl.h>
#include <io.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

std::optional<Bytes> readClipboardUnicode() {
  if (!OpenClipboard(nullptr)) return std::nullopt;
  std::optional<Bytes> result;
  if (HGLOBAL h = static_cast<HGLOBAL>(GetClipboardData(CF_UNICODETEXT))) {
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

bool writeClipboardUnicode(const Bytes &bytes) {
  if (!OpenClipboard(nullptr)) return false;
  bool ok = false;
  if (EmptyClipboard()) {
    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes.size())) {
      if (void *p = GlobalLock(h)) {
        std::memcpy(p, bytes.data(), bytes.size());
        GlobalUnlock(h);
        if (SetClipboardData(CF_UNICODETEXT, h)) {
          ok = true;
        } else {
          GlobalFree(h);
        }
      } else {
        GlobalFree(h);
      }
    }
  }
  CloseClipboard();
  return ok;
}

int makeTempFd(const Bytes &bytes) {
  wchar_t dir[MAX_PATH + 1]{};
  if (GetTempPathW(MAX_PATH + 1, dir) == 0) return -1;
  std::wstring path = std::wstring(dir) + L"moonlight-clip-smoke-" +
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
  if (!bytes.empty() && _write(fd, bytes.data(), static_cast<unsigned int>(bytes.size())) !=
                            static_cast<int>(bytes.size())) {
    _close(fd);
    return -1;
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
    const bool ok = _lseeki64(fd, 0, SEEK_SET) == 0 &&
                    (data.empty() ||
                     _read(fd, data.data(), static_cast<unsigned int>(data.size())) ==
                         static_cast<int>(data.size()));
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
            {},
            [](const char *stage, std::uint32_t err) {
              std::cerr << "Startup failed at " << stage << " (" << err << ")\n";
            })) {
      std::cerr << "FAIL: receiver.start()\n";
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

    const int fd = makeTempFd(wire);
    if (fd < 0 || !receiver.applyRemote(productivity::clipboard::kSnapshotFormatId, total, fd)) {
      std::cerr << "FAIL: applyRemote()\n";
      return 2;
    }

    bool matched = false;
    for (int i = 0; i < 100; ++i) {
      if (readClipboardUnicode() == expected) {
        matched = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!matched) {
      std::cerr << "FAIL: remote Unicode did not land on Windows clipboard\n";
      return 3;
    }
    if (echo.waitForCapture(std::chrono::milliseconds(150))) {
      std::cerr << "FAIL: remote apply triggered outbound echo\n";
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
            {},
            [](const char *stage, std::uint32_t err) {
              std::cerr << "Startup failed at " << stage << " (" << err << ")\n";
            })) {
      std::cerr << "FAIL: source.start()\n";
      return 5;
    }

    const Bytes expected = wideBytes(L"Padded Ctrl+C \u03c6");
    Bytes padded = expected;
    padded.insert(padded.end(), {0xDE, 0xAD, 0xBE, 0xEF, 0x11, 0x22});
    if (!writeClipboardUnicode(padded)) {
      std::cerr << "FAIL: writeClipboardUnicode()\n";
      return 6;
    }
    if (!outbound.waitForCapture(std::chrono::seconds(5)) ||
        outbound.format != productivity::clipboard::kSnapshotFormatId ||
        outbound.captured->size() != 48 + expected.size() ||
        std::memcmp(outbound.captured->data() + 48, expected.data(), expected.size()) != 0) {
      std::cerr << "FAIL: padded Unicode capture mismatch\n";
      return 7;
    }
    source.stop();
  }

  std::cout << "PASS: Moonlight MSVC native Win32 clipboard smoke tests (2/2)\n";
  return 0;
}
#else
int main() { return 0; }
#endif
