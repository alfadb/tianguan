// SPDX-License-Identifier: GPL-3.0-or-later
// Uses TigerVNC v1.15.0 (GPL-2.0-or-later), without copying its implementation:
// https://github.com/TigerVNC/tigervnc/tree/v1.15.0
// Keep upstream copyright/license files and the build-time OHOS Thread patch
// with corresponding source when distributing the linked binary.
#include "diagnostics.h"
#include "recorder.h"
#include "text_input.h"
#if defined(TIANGUAN_WITH_RDP)
// RDP backend bridge. Only the OHOS target builds FreeRDP; the host target
// defines nothing, so this include (and every RDP reference below) is absent.
#include "rdp_backend.h"
#endif
#if defined(TIANGUAN_WITH_SUNSHINE)
// Sunshine/Moonlight backend bridge. Like RDP it is OHOS-only (it links
// moonlight-common-c and the static OpenSSL prefix); without the macro
// sessionMain() reports the missing backend instead of running the VNC loop.
#include "sunshine_backend.h"
// 视频链路的分段耗时快照（statusJson.perf 的 inFps/decFps/convert/commit）与渲染
// 线程的帧延迟快照（outFps/lag）。两者都是进程级只读快照，只在 Sunshine 目标里
// 有定义；宿主构建不带 TIANGUAN_WITH_SUNSHINE，因此这一整段不会编译。
#include "sunshine_video.h"
#include "render.h"
namespace tianguan {
// Implemented in sunshine_backend.cxx: one "enqueue -> LiSend* returned" latency
// sample (microseconds) from the drain adapter into the backend's 5 s window.
// Only called on the Sunshine backend's input thread.
void sunshineNoteInputQueueLag(unsigned long long lagUs);
// 当前串流最近一次采到的网络 RTT（毫秒）与本串流最小估计；无值时返回 false。
bool sunshineRttStatus(unsigned int* avgMs, unsigned int* minMs);
// 本次串流的累计媒体计数（字节 / 帧数，来自各 sink 的 stats() 快照）；当前没有
// 串流槽时返回 false 且全部输出置 0。见 sunshine_backend.cxx 的实现注释。
bool sunshineMediaStats(unsigned long long* videoBytes,
                        unsigned long long* videoFrames,
                        unsigned long long* audioBytes,
                        unsigned long long* audioPackets,
                        unsigned long long* audioLostPackets);
}  // namespace tianguan
#endif
#include <rfb/CConnection.h>
#include <rfb/CMsgWriter.h>
#include <rfb/CSecurityRSAAES.h>
#include <rfb/Exception.h>
#include <rfb/PixelBuffer.h>
#include <rfb/screenTypes.h>
#include <network/Socket.h>
#include <network/TcpSocket.h>
#include <rdr/Exception.h>
#include <rdr/MemInStream.h>
#include <rdr/MemOutStream.h>
#include <os/Thread.h>
#include <os/Mutex.h>
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <memory>
#include <netdb.h>
#include <poll.h>
#include <random>
#include <set>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>
#include <jpeglib.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#if defined(__MUSL__)
#include <hilog/log.h>
#endif

namespace {
std::string readSmallFile(const std::string& path, size_t limit, bool trim) {
  std::ifstream file(path.c_str(), std::ios::binary);
  if (!file) throw std::runtime_error("cannot open " + path);
  std::string data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  if (data.size() > limit) throw std::runtime_error("file too large: " + path);
  if (trim) {
    while (!data.empty() && (data.back() == '\n' || data.back() == '\r')) data.pop_back();
  }
  return data;
}
std::string jsonValue(const std::string& json, const std::string& key) {
  const std::string needle = "\"" + key + "\"";
  size_t at = json.find(needle);
  if (at == std::string::npos) throw std::runtime_error("missing " + key);
  at = json.find(':', at + needle.size());
  if (at == std::string::npos) throw std::runtime_error("bad " + key);
  ++at;
  while (at < json.size() && (json[at] == ' ' || json[at] == '\t')) ++at;
  if (at < json.size() && json[at] == '"') {
    // Escape-aware: session options carry a password that may contain quotes,
    // backslashes or control characters once the ArkTS side JSON-encodes it.
    // The old plain find('"') would silently truncate such a password.
    std::string out;
    size_t i = at + 1;
    while (i < json.size() && json[i] != '"') {
      const char c = json[i++];
      if (c != '\\') { out.push_back(c); continue; }
      if (i >= json.size()) throw std::runtime_error("bad " + key);
      const char escape = json[i++];
      switch (escape) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
          if (i + 4 > json.size()) throw std::runtime_error("bad " + key);
          unsigned code = 0;
          for (int digit = 0; digit < 4; ++digit) {
            const char h = json[i++];
            code <<= 4;
            if (h >= '0' && h <= '9') code += static_cast<unsigned>(h - '0');
            else if (h >= 'a' && h <= 'f') code += static_cast<unsigned>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') code += static_cast<unsigned>(h - 'A' + 10);
            else throw std::runtime_error("bad " + key);
          }
          // A UTF-16 surrogate pair must become a single code point.
          if (code >= 0xd800 && code <= 0xdbff && i + 6 <= json.size() &&
              json[i] == '\\' && json[i + 1] == 'u') {
            unsigned low = 0;
            size_t j = i + 2;
            bool valid = true;
            for (int digit = 0; digit < 4; ++digit) {
              const char h = json[j++];
              low <<= 4;
              if (h >= '0' && h <= '9') low += static_cast<unsigned>(h - '0');
              else if (h >= 'a' && h <= 'f') low += static_cast<unsigned>(h - 'a' + 10);
              else if (h >= 'A' && h <= 'F') low += static_cast<unsigned>(h - 'A' + 10);
              else { valid = false; break; }
            }
            if (valid && low >= 0xdc00 && low <= 0xdfff) {
              code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
              i = j;
            }
          }
          if (code < 0x80) {
            out.push_back(static_cast<char>(code));
          } else if (code < 0x800) {
            out.push_back(static_cast<char>(0xc0 | (code >> 6)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
          } else if (code < 0x10000) {
            out.push_back(static_cast<char>(0xe0 | (code >> 12)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
          } else {
            out.push_back(static_cast<char>(0xf0 | (code >> 18)));
            out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
          }
          break;
        }
        default: throw std::runtime_error("bad " + key);
      }
    }
    if (i >= json.size()) throw std::runtime_error("bad " + key);
    return out;
  }
  size_t end = at;
  while (end < json.size() && (json[end] == '-' || json[end] == '.' ||
         (json[end] >= '0' && json[end] <= '9'))) ++end;
  if (end == at) throw std::runtime_error("bad " + key);
  return json.substr(at, end - at);
}
struct AddrInfoGuard {
  struct addrinfo* value;
  ~AddrInfoGuard() { if (value) freeaddrinfo(value); }
};
// TigerVNC installs SIGPIPE handling in network::initSockets() behind a plain
// static bool. Two session threads reaching it for the first time would race on
// that flag, so run it exactly once before any TcpSocket is constructed.
void initNetworkOnce() {
  static std::once_flag once;
  std::call_once(once, []() { network::initSockets(); });
}
void wipeString(std::string& value) {
  if (value.empty()) return;
  volatile char* data = &value[0];
  for (size_t i = 0; i < value.size(); ++i) data[i] = 0;
  value.clear();
}
struct WipeGuard {
  std::string& value;
  ~WipeGuard() { wipeString(value); }
};
std::string readPasswordFile(const std::string& path) {
  std::ifstream file(path.c_str(), std::ios::binary);
  if (!file) throw std::runtime_error("cannot read vnc-test.pass");
  std::string data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  if (data.size() > 514) throw std::runtime_error("vnc-test.pass must be 1..512 bytes with an optional trailing LF/CRLF");
  if (data.size() >= 2 && data[data.size() - 2] == '\r' && data[data.size() - 1] == '\n')
    data.resize(data.size() - 2);
  else if (!data.empty() && data.back() == '\n')
    data.resize(data.size() - 1);
  if (data.empty() || data.size() > 512)
    throw std::runtime_error("vnc-test.pass must be 1..512 bytes with an optional trailing LF/CRLF");
  if (data.find('\0') != std::string::npos || data.find('\r') != std::string::npos ||
      data.find('\n') != std::string::npos)
    throw std::runtime_error("vnc-test.pass must be a single line without NUL bytes");
  return data;
}
// A bounded connect keeps the whole network test inside its 20 second budget.
// The connected descriptor is still owned and driven by TigerVNC's TcpSocket.
int connectWithinDeadline(const std::string& host, int port,
                          std::chrono::steady_clock::time_point deadline) {
  struct addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  const std::string service = std::to_string(port);
  struct addrinfo* addresses = nullptr;
  const int resolved = getaddrinfo(host.c_str(), service.c_str(), &hints, &addresses);
  if (resolved != 0 || addresses == nullptr)
    throw std::runtime_error("cannot resolve host " + host);
  AddrInfoGuard guard{addresses};
  int lastError = 0;
  for (struct addrinfo* address = addresses; address != nullptr; address = address->ai_next) {
    const int fd = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
    if (fd < 0) { lastError = errno; continue; }
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
      lastError = errno;
      ::close(fd);
      continue;
    }
    const int result = ::connect(fd, address->ai_addr, address->ai_addrlen);
    if (result == 0) {
      fcntl(fd, F_SETFL, flags);
      return fd;
    }
    if (errno != EINPROGRESS) {
      lastError = errno;
      ::close(fd);
      continue;
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now()).count();
    if (remaining <= 0) {
      ::close(fd);
      throw std::runtime_error("TCP connect timed out after 20s");
    }
    struct pollfd pending;
    pending.fd = fd;
    pending.events = POLLOUT;
    pending.revents = 0;
    int ready;
    do { ready = ::poll(&pending, 1, static_cast<int>(remaining)); } while (ready < 0 && errno == EINTR);
    if (ready <= 0) {
      lastError = ETIMEDOUT;
      ::close(fd);
      continue;
    }
    int socketError = 0;
    socklen_t socketErrorLength = sizeof(socketError);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socketError, &socketErrorLength) != 0)
      socketError = errno;
    if (socketError != 0) {
      lastError = socketError;
      ::close(fd);
      continue;
    }
    fcntl(fd, F_SETFL, flags);
    return fd;
  }
  throw std::runtime_error(std::string("TCP connect failed: ") +
                           (lastError ? std::strerror(lastError) : "no usable address"));
}
bool encodeJpegBuffer(rfb::ModifiablePixelBuffer* framebuffer, int width, int height,
                      const std::string& path, long& outSize, std::string& err) {
  outSize = 0;
  if (framebuffer == nullptr || width <= 0 || height <= 0) {
    err = "no decoded frame";
    return false;
  }
  std::vector<uint8_t> rgb(static_cast<size_t>(width) * height * 3);
  int stride = 0;
  const uint8_t* base = framebuffer->getBuffer(rfb::Rect(0, 0, width, height), &stride);
  if (base == nullptr) {
    err = "framebuffer not readable";
    return false;
  }
  const rfb::PixelFormat pf = framebuffer->getPF();
  // getBuffer() reports the stride in pixels, so convert it to bytes here.
  const size_t rowBytes = static_cast<size_t>(stride) * (pf.bpp / 8);
  for (int y = 0; y < height; ++y)
    pf.rgbFromBuffer(&rgb[static_cast<size_t>(y) * width * 3],
                     base + static_cast<size_t>(y) * rowBytes, width);

  FILE* out = std::fopen(path.c_str(), "wb");
  if (out == nullptr) {
    err = "cannot open snapshot file";
    return false;
  }
  jpeg_compress_struct info;
  jpeg_error_mgr errors;
  info.err = jpeg_std_error(&errors);
  jpeg_create_compress(&info);
  jpeg_stdio_dest(&info, out);
  info.image_width = width;
  info.image_height = height;
  info.input_components = 3;
  info.in_color_space = JCS_RGB;
  jpeg_set_defaults(&info);
  jpeg_set_quality(&info, 85, TRUE);
  jpeg_start_compress(&info, TRUE);
  while (info.next_scanline < info.image_height) {
    JSAMPROW row = &rgb[static_cast<size_t>(info.next_scanline) * width * 3];
    jpeg_write_scanlines(&info, &row, 1);
  }
  jpeg_finish_compress(&info);
  jpeg_destroy_compress(&info);
  std::fclose(out);
  std::ifstream check(path.c_str(), std::ios::binary | std::ios::ate);
  if (!check) {
    err = "snapshot not written";
    return false;
  }
  outSize = static_cast<long>(check.tellg());
  if (outSize <= 0) {
    err = "empty snapshot";
    return false;
  }
  return true;
}
class NetClient : public rfb::CConnection {
public:
  NetClient(const std::string& password, std::string& report,
            const std::string& typesText, const std::string& expectedPin)
    : password(password), report(report), expectedPin(expectedPin), authenticated(false),
      framed(false), updateHasArea(false), centreCovered(false), width(0), height(0),
      needsConfirmation(false), fingerprintMismatch(false) {
    auto types = rfb::parseSecTypes(typesText.c_str());
    if (types.empty()) throw std::runtime_error("no supported security type requested");
    security.SetSecTypes(types);
    setShared(true);
    setPreferredEncoding(0);
  }
  ~NetClient() override { wipeString(password); }
  bool authenticated;
  bool framed;
  int width, height;
  std::string centre;
  bool needsConfirmation;
  bool fingerprintMismatch;
  const std::string& serverPin() const { return fingerprint; }
  // Encode the decoded framebuffer as JPEG so the UI can display a real frame.
  bool saveJpeg(const std::string& path, long& outSize, std::string& err) {
    if (!framed) { outSize = 0; err = "no decoded frame"; return false; }
    return encodeJpegBuffer(getFramebuffer(), width, height, path, outSize, err);
  }
  // Copy the decoded framebuffer as packed RGB for pixel-level comparison.
  bool copyRgb(std::vector<uint8_t>& out) {
    if (!framed || width <= 0 || height <= 0 || getFramebuffer() == nullptr) return false;
    out.resize(static_cast<size_t>(width) * height * 3);
    int stride = 0;
    const uint8_t* base = getFramebuffer()->getBuffer(rfb::Rect(0, 0, width, height), &stride);
    if (base == nullptr) return false;
    const rfb::PixelFormat pf = getFramebuffer()->getPF();
    const size_t rowBytes = static_cast<size_t>(stride) * (pf.bpp / 8);
    for (int y = 0; y < height; ++y)
      pf.rgbFromBuffer(&out[static_cast<size_t>(y) * width * 3],
                       base + static_cast<size_t>(y) * rowBytes, width);
    return true;
  }
  void getUserPasswd(bool secure, std::string* user, std::string* pass) override {
    // Test mode: RA2_256 calls this with user == nullptr and secure == true,
    // while RA2/VncAuth pass a user slot and report secure == false. Accept all
    // of them, and report which shape was used so the weakness stays visible.
    if (pass == nullptr || password.empty())
      throw std::runtime_error("unexpected credential request");
    if (user != nullptr) *user = "";
    report += std::string("credential callback: userSlot=") + (user ? "yes" : "no") +
              (secure ? ", secure=yes" : ", secure=no") + "\n";
    *pass = password;
  }
  bool showMsgBox(rfb::MsgBoxFlags, const char* title, const char* text) override {
    // Identity confirmation: trust only the fingerprint the caller already
    // trusts. Without one we stop before authentication so the UI can ask.
    if (fingerprint.empty()) fingerprint = fingerprintLine(title, text);
    if (expectedPin.empty()) {
      needsConfirmation = true;
      return false;
    }
    if (fingerprint != expectedPin) {
      fingerprintMismatch = true;
      return false;
    }
    report += "fingerprint: " + fingerprint + " (trusted)\n";
    return true;
  }
  void authSuccess() override {
    rfb::CConnection::authSuccess();
    authenticated = true;
    const uint32_t type = csecurity ? csecurity->getType() : rfb::secTypeInvalid;
    // Upstream reports isSecure() only for RA2_256, so classify the negotiated
    // type explicitly instead of trusting that helper.
    const char* label;
    switch (type) {
      case rfb::secTypeRA256:   label = "AES-256 encrypted"; break;
      case rfb::secTypeRA2:     label = "AES-128 encrypted"; break;
      case rfb::secTypeRAne256: label = "NOT encrypted (RA2ne_256)"; break;
      case rfb::secTypeRA2ne:   label = "NOT encrypted (RA2ne)"; break;
      case rfb::secTypeVncAuth: label = "NOT encrypted (VncAuth)"; break;
      default:                  label = "unknown protection"; break;
    }
    report += std::string("PASS authentication complete with ") +
              rfb::secTypeName(type) + " (" + label + ")\n";
    wipeString(password);
  }
  void setCursor(int, int, const rfb::Point&, const uint8_t*) override {}
  void setCursorPos(const rfb::Point&) override {}
  void setColourMapEntries(int, int, uint16_t*) override {
    throw std::runtime_error("indexed colour unsupported");
  }
  void bell() override {}
  void initDone() override {
    if (!authenticated) throw std::runtime_error("initDone before authentication");
    width = server.width();
    height = server.height();
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096)
      throw std::runtime_error("unexpected screen size");
    setFramebuffer(new rfb::ManagedPixelBuffer(server.pf(), width, height));
  }
  bool dataRect(const rfb::Rect& rect, int encoding) override {
    const bool result = rfb::CConnection::dataRect(rect, encoding);
    if (result && rect.area() > 0) {
      updateHasArea = true;
      const int centreX = width / 2;
      const int centreY = height / 2;
      if (rect.tl.x <= centreX && rect.br.x > centreX &&
          rect.tl.y <= centreY && rect.br.y > centreY)
        centreCovered = true;
    }
    return result;
  }
  void framebufferUpdateStart() override {
    rfb::CConnection::framebufferUpdateStart();
    updateHasArea = false;
    centreCovered = false;
  }
  void framebufferUpdateEnd() override {
    CConnection::framebufferUpdateEnd(); // Flush real DecodeManager workers.
    if (framed || !updateHasArea || !centreCovered) return;
    int stride = 0;
    const uint8_t* pixels = getFramebuffer()->getBuffer(
        rfb::Rect(width / 2, height / 2, width / 2 + 1, height / 2 + 1), &stride);
    if (pixels == nullptr) return;
    uint8_t rgb[3];
    getFramebuffer()->getPF().rgbFromBuffer(rgb, pixels, 1);
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%02x%02x%02x", rgb[0], rgb[1], rgb[2]);
    centre = buffer;
    framed = true;
  }
private:
  static std::string fingerprintLine(const char* title, const char* text) {
    std::string line;
    if (text != nullptr) {
      const std::string prompt(text);
      const std::string label = "Fingerprint:";
      const size_t at = prompt.find(label);
      if (at != std::string::npos) {
        const size_t start = at + label.size();
        const size_t end = prompt.find('\n', start);
        line = prompt.substr(start, end == std::string::npos ? std::string::npos : end - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        while (!line.empty() && line.front() == ' ') line.erase(0, 1);
      }
    }
    if (line.empty() && title != nullptr) line = title;
    if (line.empty()) line = "server prompt carried no Fingerprint line";
    return line;
  }
  std::string password;
  std::string& report;
  std::string expectedPin;
  std::string fingerprint;
  bool updateHasArea;
  bool centreCovered;
};
class Client : public rfb::CConnection {
public:
  explicit Client(bool memoryFixture) : done(false), decoded(false) {
    auto types = rfb::parseSecTypes(memoryFixture ? "None" : "RA2_256");
    security.SetSecTypes(types);
    setShared(true);
    setPreferredEncoding(0);
  }
  bool done;
  bool decoded;
  void getUserPasswd(bool, std::string*, std::string*) override {
    throw std::runtime_error("Credential input disabled");
  }
  bool showMsgBox(rfb::MsgBoxFlags, const char*, const char*) override { return false; }
  void setCursor(int, int, const rfb::Point&, const uint8_t*) override {}
  void setCursorPos(const rfb::Point&) override {}
  void setColourMapEntries(int, int, uint16_t*) override {
    throw std::runtime_error("Unexpected indexed colour");
  }
  void bell() override {}
  void initDone() override {
    if (server.width() != 2 || server.height() != 1)
      throw std::runtime_error("Unexpected fixture dimensions");
    setFramebuffer(new rfb::ManagedPixelBuffer(server.pf(), 2, 1));
  }
  bool dataRect(const rfb::Rect& rect, int encoding) override {
    bool result = CConnection::dataRect(rect, encoding);
    if (result && encoding == 0 && rect == rfb::Rect(0, 0, 2, 1)) decoded = true;
    return result;
  }
  void framebufferUpdateEnd() override {
    CConnection::framebufferUpdateEnd(); // Flush real DecodeManager workers.
    if (!decoded) throw std::runtime_error("Raw rectangle missing");
    int stride;
    const uint8_t* pixels = getFramebuffer()->getBuffer(rfb::Rect(0, 0, 2, 1), &stride);
    uint8_t rgb[6];
    getFramebuffer()->getPF().rgbFromBuffer(rgb, pixels, 2);
    const uint8_t expected[] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    for (unsigned i = 0; i < sizeof(expected); ++i)
      if (rgb[i] != expected[i]) throw std::runtime_error("Raw pixel mismatch");
    done = true;
  }
};
void factory() {
  Client client(false);
  std::unique_ptr<rfb::CSecurity> security(client.security.GetCSecurity(&client, rfb::secTypeRA256));
  if (!dynamic_cast<rfb::CSecurityRSAAES*>(security.get()) || security->getType() != rfb::secTypeRA256)
    throw std::runtime_error("RA2_256 factory mismatch");
}
void raw() {
  // Full fixed server transcript: version, None offer, SecurityResult,
  // ServerInit (2x1, little-endian RGB), then one Raw framebuffer update.
  static const uint8_t transcript[] = {
    'R','F','B',' ','0','0','3','.','0','0','8','\n', 1,1, 0,0,0,0,
    0,2,0,1, 32,24,0,1, 0,255,0,255,0,255,16,8,0,0,0,0,
    0,0,0,7, 'f','i','x','t','u','r','e',
    0,0,0,1, 0,0,0,0,0,2,0,1,0,0,0,0,
    0x33,0x22,0x11,0,0x66,0x55,0x44,0
  };
  rdr::MemInStream input(transcript, sizeof(transcript));
  rdr::MemOutStream output;
  Client client(true);
  client.setStreams(&input, &output);
  client.initialiseProtocol();
  for (unsigned step = 0; !client.done && step < 32; ++step)
    if (!client.processMsg()) throw std::runtime_error("Incomplete memory fixture");
  if (!client.done) throw std::runtime_error("Memory fixture did not finish");
  client.close();
}
struct State {
  State() : condition(&mutex), entered(false), stop(false), exited(false) {}
  os::Mutex mutex;
  os::Condition condition;
  bool entered, stop, exited;
};
class Worker : public os::Thread {
public:
  explicit Worker(State& state) : state(state) {}
  void stop() {
    os::AutoMutex lock(&state.mutex);
    state.stop = true;
    state.condition.broadcast();
  }
protected:
  void worker() override {
    os::AutoMutex lock(&state.mutex);
    state.entered = true;
    state.condition.broadcast();
    while (!state.stop) state.condition.wait();
    state.exited = true;
  }
private:
  State& state;
};
void thread() {
  State state; // Outlives worker and its deletion.
  std::unique_ptr<Worker> worker(new Worker(state));
  worker->start();
  {
    os::AutoMutex lock(&state.mutex);
    while (!state.entered) state.condition.wait();
  }
  worker->stop();
  worker->wait();
  if (worker->isRunning()) throw std::runtime_error("Worker still running");
  {
    os::AutoMutex lock(&state.mutex);
    if (!state.exited) throw std::runtime_error("Worker exit not observed");
  }
  worker.reset();
}
void check(std::string& report, const char* name, void (*test)()) {
  try { test(); report += std::string("PASS ") + name + "\n"; }
  catch (const std::exception& error) {
    report += std::string("FAIL ") + name + ": " + error.what() + "\n";
  }
  catch (...) { report += std::string("FAIL ") + name + ": unknown exception\n"; }
}
}
std::string tianguan::runDiagnostics() {
  std::string report;
  check(report, "RA2_256 real CSecurityRSAAES factory (authentication not tested)", factory);
  check(report, "RFB 3.8 memory Raw 2x1 RGB=112233,445566", raw);
  check(report, "Thread entered -> cooperative stop -> wait -> !running -> delete; exit complete", thread);
  report += "Diagnostics only; no socket connection; device/real RA2 authentication not verified.\n";
  return report;
}
std::string tianguan::runNetworkTest(const std::string& dataDir) {
  std::string report;
  initNetworkOnce();
  try {
    std::string dir = dataDir;
    while (!dir.empty() && dir.back() == '/') dir.pop_back();
    if (dir.empty()) throw std::runtime_error("empty data directory");
    const std::string jsonPath = dir + "/vnc-test.json";
    const std::string passPath = dir + "/vnc-test.pass";
    if (access(jsonPath.c_str(), F_OK) != 0) {
      if (errno == ENOENT) return "SKIP network test: no vnc-test.json\n";
      throw std::runtime_error("cannot access vnc-test.json");
    }
    std::string json;
    try {
      json = readSmallFile(jsonPath, 4096, false);
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string("cannot read vnc-test.json: ") + error.what());
    }
    const std::string host = jsonValue(json, "host");
    const std::string portText = jsonValue(json, "port");
    if (host.empty() || host.size() > 253) throw std::runtime_error("invalid host in vnc-test.json");
    size_t used = 0;
    int port = 0;
    try {
      port = std::stoi(portText, &used);
    } catch (...) {
      throw std::runtime_error("invalid port in vnc-test.json");
    }
    if (used != portText.size() || port < 1 || port > 65535)
      throw std::runtime_error("invalid port in vnc-test.json");

    if (access(passPath.c_str(), F_OK) != 0) {
      if (errno == ENOENT) return "SKIP network test: no vnc-test.pass\n";
      throw std::runtime_error("cannot access vnc-test.pass");
    }
    std::string password = readPasswordFile(passPath);
    WipeGuard passwordGuard{password};

    // Optional "security" field selects the offered types; default keeps the
    // encrypted RA2 family only. Weaker types are opt-in for interoperability tests.
    std::string typesText = "RA2_256,RA2";
    if (json.find("\"security\"") != std::string::npos) {
      typesText = jsonValue(json, "security");
      if (typesText.empty()) throw std::runtime_error("empty security field");
    }
    report += "requested security types: " + typesText + "\n";

    // One budget covers connect, authentication and the first frame.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    const int fd = connectWithinDeadline(host, port, deadline);
    network::TcpSocket socket(fd);
    struct timeval timeout;
    timeout.tv_sec = 20;
    timeout.tv_usec = 0;
    setsockopt(socket.getFd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(socket.getFd(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    report += "PASS TCP connected " + host + ":" + std::to_string(port) + "\n";

    std::string expectedPin;
    if (json.find("\"expectedFingerprint\"") != std::string::npos)
      expectedPin = jsonValue(json, "expectedFingerprint");

    NetClient client(password, report, typesText, expectedPin);
    client.setServerName(host.c_str());
    client.setStreams(&socket.inStream(), &socket.outStream());
    client.initialiseProtocol();
    try {
      while (!client.framed) {
        if (std::chrono::steady_clock::now() >= deadline) {
          if (!client.authenticated)
            throw std::runtime_error("timed out after 20s before authentication completed");
          throw std::runtime_error("timed out after 20s waiting for first frame");
        }
        if (!client.processMsg()) {
          const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - std::chrono::steady_clock::now()).count();
          if (remaining <= 0) continue;
          struct pollfd pending;
          pending.fd = socket.getFd();
          pending.events = POLLIN;
          pending.revents = 0;
          const int wait = remaining > 100 ? 100 : static_cast<int>(remaining);
          int ready;
          do { ready = poll(&pending, 1, wait); } while (ready < 0 && errno == EINTR);
          if (ready < 0) throw std::runtime_error("poll failed");
        }
      }
    } catch (const std::exception&) {
      // An unconfirmed or mismatched identity aborts the handshake on purpose;
      // report it as a decision, not as a generic protocol failure.
      if (client.needsConfirmation) {
        report += "NEEDS_CONFIRMATION: " + client.serverPin() + "\n";
        return report;
      }
      if (client.fingerprintMismatch) {
        report += "FAIL fingerprint mismatch: got " + client.serverPin() +
                  ", expected " + expectedPin + "\n";
        return report;
      }
      throw;
    }

    report += "PASS first frame " + std::to_string(client.width) + "x" +
              std::to_string(client.height) + "\n";
    report += "PASS center pixel " + client.centre + "\n";

    const bool wantSnapshot = json.find("\"snapshot\"") != std::string::npos &&
                              jsonValue(json, "snapshot") == "true";
    if (wantSnapshot) {
      long size = 0;
      std::string error;
      if (client.saveJpeg(dir + "/snapshot.jpg", size, error)) {
        report += "PASS snapshot snapshot.jpg (" + std::to_string(size) + " bytes)\n";
      } else {
        report += "FAIL snapshot: " + error + "\n";
      }
    }

    // Click the top-left corner, then look for a visual change: on a static
    // desktop that corner opens/closes the applications menu, so a changed
    // frame is evidence the click reached the server.
    std::vector<uint8_t> beforeRgb;
    if (wantSnapshot) client.copyRgb(beforeRgb);
    const auto clickAt = [](NetClient& c, int x, int y) {
      c.writer()->writePointerEvent(rfb::Point(x, y), 0);
      c.writer()->writePointerEvent(rfb::Point(x, y), 1);
      c.writer()->writePointerEvent(rfb::Point(x, y), 0);
      c.getOutStream()->flush();
    };
    if (wantSnapshot) {
      // Double-click the target: opening a window is an unambiguous visual
      // change, unlike a single click that may only toggle focus.
      const std::string cx = jsonValue(json, "clickX");
      const std::string cy = jsonValue(json, "clickY");
      const int targetX = cx.empty() ? 50 : std::stoi(cx);
      const int targetY = cy.empty() ? 55 : std::stoi(cy);
      const std::string clicksText = jsonValue(json, "clicks");
      const int clicks = clicksText.empty() ? 2 : std::stoi(clicksText);
      clickAt(client, targetX, targetY);
      for (int i = 1; i < clicks; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        clickAt(client, targetX, targetY);
      }
    }
    client.sendKeyPress(1, 0, 0x61);
    client.sendKeyRelease(1);
    client.writer()->writePointerEvent(rfb::Point(1, 1), 1);
    client.writer()->writePointerEvent(rfb::Point(1, 1), 0);
    client.getOutStream()->flush();
    report += "PASS input sent (key a press/release, pointer 1,1 button1 press/release)\n";

    if (wantSnapshot) {
      // Give the server time to render the click, draining any updates it sends.
      const auto settle = std::chrono::steady_clock::now() + std::chrono::milliseconds(900);
      while (std::chrono::steady_clock::now() < settle) {
        if (!client.processMsg()) {
          pollfd fd{socket.getFd(), POLLIN, 0};
          poll(&fd, 1, 50);
        }
      }
      std::vector<uint8_t> after;
      if (client.copyRgb(after) && after.size() == beforeRgb.size() && !after.empty()) {
        size_t changed = 0;
        int minX = client.width, minY = client.height, maxX = -1, maxY = -1;
        for (int y = 0; y < client.height; ++y) {
          for (int x = 0; x < client.width; ++x) {
            const size_t at = (static_cast<size_t>(y) * client.width + x) * 3;
            if (after[at] != beforeRgb[at] || after[at + 1] != beforeRgb[at + 1] ||
                after[at + 2] != beforeRgb[at + 2]) {
              ++changed;
              if (x < minX) minX = x;
              if (y < minY) minY = y;
              if (x > maxX) maxX = x;
              if (y > maxY) maxY = y;
            }
          }
        }
        if (changed == 0) {
          report += "FAIL input observed: no pixel changed after click\n";
        } else {
          report += "PASS input observed: " + std::to_string(changed) +
                    " pixels changed, bbox (" + std::to_string(minX) + "," +
                    std::to_string(minY) + ")-(" + std::to_string(maxX) + "," +
                    std::to_string(maxY) + ")\n";
        }
      } else {
        report += "FAIL input observation: framebuffer not readable after click\n";
      }
      // Keep the post-click frame as evidence next to the pre-click one.
      long evidenceSize = 0;
      std::string evidenceError;
      client.saveJpeg(dir + "/snapshot-after.jpg", evidenceSize, evidenceError);

      // Keyboard proof: open the applications menu, then move the selection
      // with Down. A changed frame means the key reached the server's X server.
      if (json.find("\"keyboard\"") != std::string::npos && jsonValue(json, "keyboard") == "true") {
        clickAt(client, 10, 10);
        const auto menuSettle = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (std::chrono::steady_clock::now() < menuSettle) {
          if (!client.processMsg()) {
            pollfd fd{socket.getFd(), POLLIN, 0};
            poll(&fd, 1, 50);
          }
        }
        std::vector<uint8_t> menuBefore;
        client.copyRgb(menuBefore);
        client.sendKeyPress(0xff54, 0, 0xff54);
        client.sendKeyRelease(0xff54);
        client.getOutStream()->flush();
        const auto keySettle = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
        while (std::chrono::steady_clock::now() < keySettle) {
          if (!client.processMsg()) {
            pollfd fd{socket.getFd(), POLLIN, 0};
            poll(&fd, 1, 50);
          }
        }
        std::vector<uint8_t> menuAfter;
        if (client.copyRgb(menuAfter) && menuAfter.size() == menuBefore.size() && !menuAfter.empty()) {
          size_t changed = 0;
          for (size_t i = 0; i < menuAfter.size(); i += 3)
            if (menuAfter[i] != menuBefore[i]) ++changed;
          if (changed > 0)
            report += "PASS keyboard observed: " + std::to_string(changed) +
                      " pixels changed after Down key\n";
          else
            report += "FAIL keyboard observed: no change after Down key\n";
        } else {
          report += "FAIL keyboard observed: framebuffer not readable\n";
        }
        long keySize = 0;
        std::string keyError;
        client.saveJpeg(dir + "/snapshot-key.jpg", keySize, keyError);
      }
    }
    client.close();
  } catch (const std::exception& error) {
    report += std::string("FAIL network test: ") + error.what() + "\n";
  } catch (...) {
    report += "FAIL network test: unknown exception\n";
  }
  return report;
}

// ---------------------------------------------------------------------------
// Multi-session live connections + clipboard.
//
// Every session owns its socket, TigerVNC CConnection, worker thread, input
// queue, framebuffer mirror, cursor state, version, generation and clipboard.
// The registry lock is only taken to find/insert/remove map entries. It is
// never held across connect, authentication, socket IO or thread join, so a
// session stuck on the network cannot stall the UI thread or another session.
//
// Only the session thread ever touches the socket: UI-side calls either read a
// protected snapshot or append to a queue, so no lock is ever held during a
// blocking read/write.
// ---------------------------------------------------------------------------
namespace {

// Clipboard text is capped so a hostile or buggy server cannot make one session
// consume arbitrary memory. The contract allows 1 MiB of plain text.
const size_t kClipboardLimit = 1024 * 1024;
// One composed-text event (sendText) carries at most 64 KiB of UTF-8. This is
// far above any IME commit, and bounds both the queued string and the number of
// protocol events one call can produce.
const size_t kTextInputLimit = 64 * 1024;
const size_t kMaxQueuedInputs = 4096;
// Clipboard text that has not reached the server yet is already reported to the
// UI as delivered, so it must survive a connection that is not writable yet.
// Only the newest text is worth keeping (a newer copy supersedes the older one);
// a bigger bound would let one failed connection attempt add one entry each.
const size_t kMaxQueuedClipboards = 1;
// If a consumer that is otherwise up to date has not polled for this many
// framebuffer versions, the accumulated union is likely near the whole screen
// and a full frame is the cheaper (and always correct) answer.
const int kFrameVersionGapFull = 64;

enum SessionPhase {
  PhaseConnecting = 0,
  PhaseConnected,
  PhaseDisconnected,
  PhaseFailed,
  PhaseTrustRequired,
  PhaseReconnecting,
  // Sunshine only: the session is waiting for the user to type the 4-digit PIN
  // shown by the server's web page. It is a "waiting for the user" state like
  // trust-required, not a failure; closing/stopping still tears it down.
  PhasePairingRequired,
  // Sunshine only: the host is running an application this client did not
  // start, so the native backend refuses to /cancel it until the user answers
  // resolveSunshineConfirm() (or the published 30 s timeout expires, treated as
  // "deny"). statusJson().confirm carries what is running and what was asked
  // for; the object disappears when the phase leaves.
  PhaseConfirmRequired
};

const char* phaseName(int phase) {
  switch (phase) {
    case PhaseConnecting: return "connecting";
    case PhaseConnected: return "connected";
    case PhaseDisconnected: return "disconnected";
    case PhaseFailed: return "failed";
    case PhaseTrustRequired: return "trust-required";
    case PhaseReconnecting: return "reconnecting";
    case PhasePairingRequired: return "pairing-required";
    case PhaseConfirmRequired: return "confirm-required";
  }
  return "failed";
}

// steady_clock 微秒（since epoch）。帧镜像的提交时间戳、渲染线程的 lag 都用这
// 一个时钟，两端才能相减；只用整数，不做浮点累积。
inline unsigned long long steadyNowUs() {
  return static_cast<unsigned long long>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Enqueue timestamp (steady_clock microseconds since epoch, 0 = unknown). Used by
// the Sunshine input path to report "queue -> LiSend* returned" latency; the VNC /
// RDP paths ignore it.
inline unsigned long long inputNowUs() {
  return steadyNowUs();
}

struct QueuedInput {
  // 0 = pointer (a=x, b=y, c=mask), 1 = key (a=keysym, b=pressed),
  // 2 = clipboard text (text), 3 = composed text (text, a=code point count),
  // 4 = RDP touch (a = (id << 4) | phase, b = x, c = y; phase 0 = down,
  // 1 = move, 2 = up, 3 = cancel).
  enum Kind { PointerKind = 0, KeyKind = 1, ClipboardKind = 2, TextKind = 3,
              TouchKind = 4 };
  Kind kind;
  int a;
  int b;
  int c;
  unsigned long long queuedAtUs = 0;
  // Pointer only: true when this event changes the button mask (press or
  // release, including a wheel notch). Boundary events are never coalesced or
  // trimmed, so their coordinates and their place in the order are preserved.
  bool boundary;
  std::string text;
};

// --- Frame-pipeline timings (low overhead, per-second summary) -------------
// Every series keeps at most kPerfMaxSamples samples of the CURRENT second; at
// 30-60 fps a pipeline stage is far below that bound. Only the aggregate of the
// last completed second is exposed in the status JSON, so nothing here allocates
// or logs per frame. All values are microseconds.
const size_t kPerfMaxSamples = 512;

enum PerfMetric { PerfDecode = 0, PerfConvert, PerfPixWait, PerfCommit };

struct PerfSeries {
  PerfSeries() : count(0), sum(0), max(0) {}
  void add(double micros) {
    if (count < kPerfMaxSamples) samples[count++] = micros;
    sum += micros;
    if (micros > max) max = micros;
  }
  void reset() {
    count = 0;
    sum = 0;
    max = 0;
  }
  double samples[kPerfMaxSamples];
  size_t count;
  double sum;
  double max;
};

struct PerfSummary {
  PerfSummary() : n(0), mean(0), p50(0), max(0) {}
  size_t n;
  double mean;
  double p50;
  double max;
};

inline PerfSummary summarizeSeries(const PerfSeries& series) {
  PerfSummary out;
  out.n = series.count;
  if (series.count == 0) return out;
  out.mean = series.sum / static_cast<double>(series.count);
  out.max = series.max;
  double sorted[kPerfMaxSamples];
  std::memcpy(sorted, series.samples, sizeof(double) * series.count);
  std::sort(sorted, sorted + series.count);
  out.p50 = sorted[series.count / 2];
  return out;
}

struct PerfSnapshot {
  PerfSnapshot() : frames(0), delivered(0) {}
  PerfSummary decode, convert, pixWait, commit, takeFrame;
  unsigned long long frames;    // framebuffer updates published this window
  unsigned long long delivered; // successful takeFrame handoffs this window
};

// One mutex for all timing state. It is never held while taking any other
// session lock, and taking it while holding state.pix is fine because no path
// holds perf and then waits for pix.
struct PerfStats {
  PerfStats()
    : windowStart(std::chrono::steady_clock::now()), frames(0), delivered(0) {}

  void note(PerfMetric metric, double micros) {
    std::lock_guard<std::mutex> lock(mutex);
    rotateLocked(std::chrono::steady_clock::now());
    switch (metric) {
      case PerfDecode: decode.add(micros); break;
      case PerfConvert: convert.add(micros); break;
      case PerfPixWait: pixWait.add(micros); break;
      case PerfCommit: commit.add(micros); break;
    }
  }
  void noteFrame() {
    std::lock_guard<std::mutex> lock(mutex);
    rotateLocked(std::chrono::steady_clock::now());
    frames++;
  }
  void noteTakeFrame(double micros, bool wasDelivered) {
    std::lock_guard<std::mutex> lock(mutex);
    rotateLocked(std::chrono::steady_clock::now());
    takeFrame.add(micros);
    if (wasDelivered) delivered++;
  }
  PerfSnapshot snapshot() {
    std::lock_guard<std::mutex> lock(mutex);
    rotateLocked(std::chrono::steady_clock::now());
    PerfSnapshot out;
    out.decode = lastDecode;
    out.convert = lastConvert;
    out.pixWait = lastPixWait;
    out.commit = lastCommit;
    out.takeFrame = lastTakeFrame;
    out.frames = lastFrames;
    out.delivered = lastDelivered;
    return out;
  }

private:
  void rotateLocked(std::chrono::steady_clock::time_point now) {
    if (now - windowStart < std::chrono::seconds(1)) return;
    lastDecode = summarizeSeries(decode);
    lastConvert = summarizeSeries(convert);
    lastPixWait = summarizeSeries(pixWait);
    lastCommit = summarizeSeries(commit);
    lastTakeFrame = summarizeSeries(takeFrame);
    lastFrames = frames;
    lastDelivered = delivered;
    decode.reset();
    convert.reset();
    pixWait.reset();
    commit.reset();
    takeFrame.reset();
    frames = 0;
    delivered = 0;
    windowStart = now;
  }

  std::mutex mutex;
  std::chrono::steady_clock::time_point windowStart;
  PerfSeries decode, convert, pixWait, commit, takeFrame;
  unsigned long long frames, delivered;
  PerfSummary lastDecode, lastConvert, lastPixWait, lastCommit, lastTakeFrame;
  unsigned long long lastFrames, lastDelivered;
};

inline double microsSince(std::chrono::steady_clock::time_point start) {
  return static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - start).count()) / 1000.0;
}

std::string jsonEscape(const std::string& text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (size_t i = 0; i < text.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buffer[8];
          std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
          out += buffer;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}
std::string sanitizeLine(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i)
    out.push_back((text[i] == '\n' || text[i] == '\r') ? ' ' : text[i]);
  return out;
}

// The framebuffer is created with exactly the pixel format the server announced
// in ServerInit, but PixelFormat keeps the component layout protected. A thin
// probe makes the negotiated shifts/maxes readable for the status JSON and for
// deciding whether a received rectangle can be copied straight into the BGRA
// mirror. It uses the public PixelFormat copy constructor and reads only this
// object's inherited members.
struct PixelFormatProbe : public rfb::PixelFormat {
  explicit PixelFormatProbe(const rfb::PixelFormat& pf) : rfb::PixelFormat(pf) {}
  int redMaxValue() const { return redMax; }
  int greenMaxValue() const { return greenMax; }
  int blueMaxValue() const { return blueMax; }
  int redShiftValue() const { return redShift; }
  int greenShiftValue() const { return greenShift; }
  int blueShiftValue() const { return blueShift; }
  bool bigEndianValue() const { return bigEndian; }
};

// One-shot record of the negotiated format and the first bytes of the first
// frame of a connection (or of the first frame after a desktop resize). WARN so
// the default device log level shows it. It is emitted once per connection /
// resolution change, never per frame. Host builds (the CLI tests) print to
// stderr instead of hilog.
std::string firstFrameLine(const rfb::PixelFormat& pf, bool directBgrx, int x,
                           int y, int w, int h, bool full, const uint8_t* pixels,
                           size_t pixelCount) {
  char px[8 * 9 + 1];
  size_t used = 0;
  px[0] = '\0';
  const size_t shown = pixelCount < 8 ? pixelCount : 8;
  for (size_t i = 0; i < shown; ++i) {
    const int written =
        std::snprintf(px + used, sizeof(px) - used, "%s%02x%02x%02x%02x",
                      i == 0 ? "" : " ", pixels[i * 4 + 0],
                      pixels[i * 4 + 1], pixels[i * 4 + 2], pixels[i * 4 + 3]);
    if (written < 0 || static_cast<size_t>(written) >= sizeof(px) - used) {
      used = sizeof(px) - 1;
      break;
    }
    used += static_cast<size_t>(written);
  }
  const PixelFormatProbe probe(pf);
  char line[512];
  std::snprintf(line, sizeof(line),
                "first-frame pf bpp=%d depth=%d shifts=%d/%d/%d max=%d/%d/%d "
                "bigEndian=%d direct=%d rect=%d,%d,%d,%d full=%d px8=%s",
                pf.bpp, pf.depth, probe.redShiftValue(), probe.greenShiftValue(),
                probe.blueShiftValue(), probe.redMaxValue(),
                probe.greenMaxValue(), probe.blueMaxValue(),
                probe.bigEndianValue() ? 1 : 0, directBgrx ? 1 : 0, x, y, w, h,
                full ? 1 : 0, px);
  return std::string(line);
}

void emitDiagInfo(const std::string& line) {
#if defined(__MUSL__)
  OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TianguanDiag", "%{public}s", line.c_str());
#else
  std::fprintf(stderr, "I TianguanDiag %s\n", line.c_str());
#endif
}

// Client-initiated desktop resize verdict, per session (VNC
// ExtendedDesktopSize / RDP DISPLAY_CONTROL). "unknown" until the server
// confirms or refuses a request this client sent; beginAttempt() resets it, so
// a reconnect starts over.
enum ResizeSupport {
  ResizeSupportUnknown = 0,
  ResizeSupportOk = 1,
  ResizeSupportRejected = 2
};

// One session. The session thread is the only writer of the framebuffer mirror,
// region and cursor buffers. Every other thread takes the matching mutex for a
// short snapshot. Each lock protects one independent piece of state so status,
// frame taking and input never wait for the network.
struct SessionState {
  SessionState()
    : port(0), protocol("vnc"), stop(false),
      forceReconnect(false), running(false),
      generation(1), phase(PhaseConnecting), releaseEpoch(0),
      needFullRequest(false), retryInMs(0), touchChannelReady(false),
      connected(false), errorCode("none"),
      desktopWidth(0), desktopHeight(0), desktopPending(false),
      desktopAwaiting(false), resizeSupport(ResizeSupportUnknown),
      fbWidth(0), fbHeight(0), version(0), frameGeneration(0), takenVersion(0),
      pixEpoch(0), takenEpoch(0), rectX(0), rectY(0), rectW(0), rectH(0),
      updAny(false), updX0(0), updY0(0), updX1(0), updY1(0),
      pendAny(false),
      pendX0(0), pendY0(0), pendX1(0), pendY1(0), regionFull(false),
      mirrorComplete(false), wantFull(true), commitTimeUs(0),
      pfBpp(0), pfDepth(0), pfRedMax(0), pfGreenMax(0), pfBlueMax(0),
      pfRedShift(0), pfGreenShift(0), pfBlueShift(0), pfBigEndian(false),
      cursorW(0), cursorH(0), cursorHotX(0),
      cursorHotY(0), cursorVersion(0), cursorBlank(false), cursorX(0), cursorY(0),
      clipVersion(0), clipTruncated(false), appliedRelease(0), pointerMask(0),
      lastPointerX(0), lastPointerY(0) {}

  std::string id;
  std::string profileName;
  std::string host;
  int port;
  // "vnc" (default) or "rdp". Set once by launchSession() before the session
  // thread starts, so the session loop may read it without the meta lock.
  std::string protocol;
  // RDP credentials. Kept only so a reconnect can authenticate again; wiped by
  // the reaper together with password, and never written to a log or a status
  // string.
  std::string username;
  std::string domain;
  std::string expectedPin;
  // Kept only so a reconnect can authenticate again; wiped by closeSession and
  // never written to a log or a status string.
  std::string password;
  // Security types offered to the server. Defaults to the encrypted family; a
  // "no password" connection passes "None", which is the only way to talk to a
  // server that advertises nothing but None (type 1).
  std::string securityTypes = "RA2_256,RA2";
  // Sunshine/Moonlight options. Set once by launchSession() before the session
  // thread starts, so the session loop may read them without the meta lock.
  // sunshineStateDir is the app-sandbox absolute path holding the client
  // identity and the pinned server certificate; missing -> failed/protocol.
  std::string sunshineStateDir;
  std::string sunshineApp = "Desktop";
  int sunshineWidth = 1280;
  int sunshineHeight = 720;
  int sunshineFps = 60;
  // 20000 kbps：Moonlight 只在视频码率 >= common-c 的
  // HIGH_AUDIO_BITRATE_THRESHOLD（15000 kbps）时才请求高音质音频
  // （每声道 256 kbps，否则 96 kbps），5000 会让声音明显发闷。
  int sunshineBitrate = 20000;
  std::string sunshineFormats;     // "h264,hevc"; empty = auto by HW decoder
  bool sunshineEncryption = true;  // false = ENCFLG_NONE
  // true（默认）= 等垂直同步；false = 只对 Sunshine 的零拷贝呈现把 EGL swap
  // interval 设为 0（不等 vsync），降低一帧以上的排队延迟。VNC/RDP 不受影响。
  bool sunshineVsync = true;

  std::mutex meta;   // phase/error/retry/generation decisions
  std::mutex input;  // queued input + release epoch + pending lock sync
  std::mutex pix;    // framebuffer mirror, region, cursor, versions
  std::mutex clip;   // clipboard text
  // No client-side PIN slot: the backend generates the pairing code itself and
  // publishes it through pairingPin (meta) only while state=pairing-required.
  // Client-initiated desktop resize. The NAPI thread only records the size; the
  // session thread is the only one that writes the request (VNC
  // CMsgWriter::writeSetDesktopSize / RDP SendMonitorLayout). At most one
  // request is outstanding: desktopPending is the newest size not sent yet,
  // desktopAwaiting means one was sent and its result has not arrived. A new
  // call overwrites desktopPending instead of queueing.
  std::mutex desk;
  int desktopWidth;         // desk
  int desktopHeight;        // desk
  bool desktopPending;      // desk
  bool desktopAwaiting;     // desk
  int resizeSupport;        // desk: ResizeSupport*
  // Sunshine only: a resize is being processed (the session thread is restarting
  // the stream at the new size). Reported as statusJson().resize for the UI
  // ("正在按窗口调整分辨率…"). Cleared by the finish callback or a terminal phase.
  bool resizeActive = false;   // desk
  int resizeWidth = 0;         // desk
  int resizeHeight = 0;        // desk
  // Sunshine only: app-level pause (the application moved to the background).
  // pausePending: the NAPI thread accepted a pause request the session thread has
  // not taken yet. streamPaused: the stream was stopped on purpose and the
  // session is still connected (published as statusJson().streamPaused). Only
  // the session thread clears it (beginAttempt resets all three, and the wrapper
  // clears them when the backend returns).
  bool pausePending = false;   // desk
  bool streamPaused = false;   // desk
  bool resumePending = false;  // desk: resume accepted, session thread not taken
  // Latest application-level foreground intent (desk). Unlike the three flags
  // above it is NOT cleared when the phase leaves connected: it is the session's
  // remembered "the application is in the background" state, written only by
  // pauseSunshineStream()/resumeSunshineStream() and cleared when the session
  // ends. A paused session is (re)paused as soon as it would connect again.
  bool appInBackground = false;  // desk
  PerfStats perf;    // own mutex; timing summaries only

  std::atomic<bool> stop;
  std::atomic<bool> forceReconnect;
  std::atomic<bool> running;
  std::atomic<int> generation;
  std::atomic<int> phase;
  std::atomic<unsigned> releaseEpoch;
  std::atomic<bool> needFullRequest;
  std::atomic<int> retryInMs;
  // RDP touch channel availability for the NAPI thread. The RDP session thread
  // maintains it through the backend's setTouchChannelReady() callback (true
  // while attempt->rdpei is captured, false after a disconnect / teardown), so
  // sendTouch() can answer NOT_READY instead of queueing an event that would be
  // dropped. Only the RDP backend sets it; other protocols leave it false.
  std::atomic<bool> touchChannelReady;

  bool connected;           // meta
  std::string error;        // meta, always a single line
  std::string errorCode;    // meta: none|auth-failed|fingerprint-mismatch|network|
                            //       protocol|session-taken-over (RDP only)|
                            //       pair-failed|cancelled (Sunshine only)
  std::string fingerprint;  // meta
  // Sunshine: /serverinfo appversion and the client-generated 4-digit pairing
  // code. Both are published only while state=pairing-required; the code is
  // cleared when the phase leaves pairing. meta.
  std::string pairingAppVersion;  // meta
  std::string pairingPin;         // meta: "0000".."9999", never logged
  std::string pairingReason;      // meta: not-paired|host-revoked|
                                  //       certificate-changed|pair-failed
  std::string clientCertSha256;   // meta: full "AA:BB:..." client cert digest
  std::string appTitle;           // meta

  // Sunshine only: confirm-required (the host is running an app this client did
  // not start). Published as statusJson().confirm only while
  // phase=confirm-required; cleared when the phase leaves. confirmAnswer is the
  // NAPI-side answer consumed once by the session thread (1 allow, -1 deny, 0
  // none); every new question resets it so a stale answer is never reused.
  std::string confirmKind;           // meta: "cancel-and-start"
  std::string confirmRunningApp;     // meta: running app title ("#<id>" fallback)
  std::string confirmRunningAppName; // meta: same title, for the user-facing text
  std::string confirmTargetApp;      // meta: requested app title
  std::string confirmTargetAppName;  // meta: same title
  int confirmTimeoutMs = 0;          // meta: 30000
  int confirmAnswer = 0;             // meta: 0 none, 1 allow, -1 deny

  // Sunshine 主机光标（本地光标模式）。Sunshine 的 display_cursor 是主机进程级、
  // 跨会话保持的，客户端只能记录：cursorHidden 是本地记录/已确认值；
  // cursorPending=true 表示有一个尚未成功发送的目标值（连接建立后由输入线程补发）。
  bool cursorHidden = false;        // input
  bool cursorPending = false;       // input
  bool cursorDesiredHidden = false;  // input

  // 会话级「音频禁止」标记（Sunshine / RDP）：默认音频开启，重连/换代不重置，
  // 不持久化（会话关闭即消失）。用 shared_ptr<atomic<bool>> 是因为音频 sink /
  // RDP 播放器可能比 SessionState 活得久，不能让它们持有裸指针；指针创建后不再
  // 改换，读取方可以无锁拷贝。VNC 会话也有这个对象，只是 setter 与状态 JSON 不用。
  std::shared_ptr<std::atomic<bool>> audioMuted;

  std::deque<QueuedInput> inputs;  // input
  // syncRemoteLockState(): newest absolute CapsLock/NumLock state for RDP.
  // The NAPI thread overwrites these under the input lock; the RDP session
  // thread consumes them and turns them into a Sync PDU.
  bool lockSyncPending = false;  // input
  bool lockCapsLock = false;     // input
  bool lockNumLock = false;      // input

  int fbWidth, fbHeight;          // pix
  int version;                    // pix
  int frameGeneration;            // pix: connection that produced `version`
  int takenVersion;               // pix: version of the last successful handoff
  // Geometry/layout epoch. Bumped by initDone() and resizeFramebuffer(); the
  // mirror is rebuilt on both, so a partial handoff from before the bump can
  // never be positioned on the current mirror.
  int pixEpoch;                   // pix
  int takenEpoch;                 // pix: pixEpoch of the last successful handoff
  int rectX, rectY, rectW, rectH; // pix (legacy takeRegion only)
  // Layer 1: rects decoded into the in-flight framebuffer update. Only the
  // session thread touches these; the commit in framebufferUpdateEnd() moves
  // them into the delivery layer and clears them.
  bool updAny;                    // pix
  int updX0, updY0, updX1, updY1; // pix
  // Layer 2: union of committed changes not handed to the consumer yet.
  // FramebufferUpdateEnd() only adds to it; only a successful takeFrame()
  // copy clears it.
  bool pendAny;                   // pix
  int pendX0, pendY0, pendX1, pendY1;  // pix
  bool regionFull;                // pix: pending region is the whole screen
  bool mirrorComplete;            // pix: at least one full frame was applied
  bool wantFull;                  // pix
  // 最近一次把像素写进镜像的时刻（steady_clock 微秒，0 = 生产者没打时间戳）。
  // 渲染线程用「取帧时刻 - commitTimeUs」算 lag；VNC/RDP 目前不写这个字段，
  // 因此只有 Sunshine 的帧会被计入延迟统计。随 FrameGrab 一起交给取帧方。
  unsigned long long commitTimeUs;  // pix
  // Pixel format the current framebuffer was created with (from the server's
  // ServerInit). Reported additively by statusJson(); all zero before the first
  // framebuffer exists.
  int pfBpp, pfDepth, pfRedMax, pfGreenMax, pfBlueMax;  // pix
  int pfRedShift, pfGreenShift, pfBlueShift;            // pix
  bool pfBigEndian;                                     // pix
  std::vector<uint8_t> full;      // pix, BGRA, fbWidth * fbHeight * 4
  std::vector<uint8_t> region;    // pix, BGRA, rectW * rectH * 4
  std::vector<uint8_t> cursor;    // pix, RGBA cursor image
  int cursorW, cursorH, cursorHotX, cursorHotY, cursorVersion;  // pix
  bool cursorBlank;               // pix
  int cursorX, cursorY;           // pix

  std::string clipText;    // clip
  int clipVersion;         // clip
  bool clipTruncated;      // clip

  // Owned by the session thread. releaseSessionInput() only bumps releaseEpoch,
  // so the thread can release exactly the keys it actually pressed.
  unsigned appliedRelease;
  std::set<int> pressedKeys;
  // Atomic because sendPointer() reads it as an advisory "button state already
  // sent" when classifying a new event; correctness only needs it to be a
  // recent value, never an exact one.
  std::atomic<int> pointerMask;
  int lastPointerX, lastPointerY;

  // shutdown() from closeSession wakes a read that is blocked waiting for the
  // peer. The slot mutex keeps the descriptor from being closed and reused
  // between the liveness check and the call. shutdown itself never waits.
  struct SocketSlot {
    SocketSlot() : fd(-1), live(false) {}
    std::mutex mutex;
    int fd;
    bool live;
    void attach(int value) {
      std::lock_guard<std::mutex> lock(mutex);
      fd = value;
      live = true;
    }
    void detach() {
      std::lock_guard<std::mutex> lock(mutex);
      live = false;
      fd = -1;
    }
    void interrupt() {
      std::lock_guard<std::mutex> lock(mutex);
      if (live && fd >= 0) ::shutdown(fd, SHUT_RDWR);
    }
  } sock;

  std::thread thread;
};

struct SocketSlotGuard {
  explicit SocketSlotGuard(SessionState::SocketSlot& slot) : slot(slot) {}
  ~SocketSlotGuard() { slot.detach(); }
  SessionState::SocketSlot& slot;
};

// Caller holds state.pix. Records what the framebuffer was actually created
// with, so statusJson() can report the negotiated format without touching the
// client's server object.
void capturePixelFormatLocked(SessionState& state, const rfb::PixelFormat& pf) {
  const PixelFormatProbe probe(pf);
  state.pfBpp = pf.bpp;
  state.pfDepth = pf.depth;
  state.pfRedMax = probe.redMaxValue();
  state.pfGreenMax = probe.greenMaxValue();
  state.pfBlueMax = probe.blueMaxValue();
  state.pfRedShift = probe.redShiftValue();
  state.pfGreenShift = probe.greenShiftValue();
  state.pfBlueShift = probe.blueShiftValue();
  state.pfBigEndian = probe.bigEndianValue();
}

class LiveClient;
// Defined with the session loop below. Declared here because dataRect() drains
// queued input between the rectangles of one framebuffer update.
void drainSessionInput(SessionState& state, LiveClient& client);

std::string pinFromPrompt(const char* title, const char* text) {
  std::string line;
  if (text != nullptr) {
    const std::string prompt(text);
    const std::string label = "Fingerprint:";
    const size_t at = prompt.find(label);
    if (at != std::string::npos) {
      const size_t start = at + label.size();
      const size_t end = prompt.find('\n', start);
      line = prompt.substr(start, end == std::string::npos ? std::string::npos : end - start);
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
      while (!line.empty() && line.front() == ' ') line.erase(0, 1);
    }
  }
  if (line.empty() && title != nullptr) line = title;
  if (line.empty()) line = "server prompt carried no Fingerprint line";
  return line;
}

// The single user-facing text for a rejected server identity. Both backends
// report it, and the VNC exception classifier below matches on it, so the
// status error and the classified phase cannot drift apart.
const char* const kFingerprintMismatchMessage =
    "服务端指纹与已信任值不一致，已拒绝连接";

void setPhase(SessionState& state, int phase, const std::string& error,
              const std::string& errorCode, int retryInMs) {
  std::lock_guard<std::mutex> lock(state.meta);
  state.phase = phase;
  state.error = sanitizeLine(error);
  state.errorCode = errorCode;
  state.retryInMs = retryInMs;
  state.connected = (phase == PhaseConnected);
  state.running = (phase == PhaseConnected);
  // The pairing code/client fingerprint/reason are only shown in
  // pairing-required; leaving that phase clears them.
  if (phase != PhasePairingRequired) {
    state.pairingPin.clear();
    state.pairingReason.clear();
    state.clientCertSha256.clear();
  }
  // The confirm object only exists while state=confirm-required (contract): any
  // other phase clears it together with an answer nobody consumed.
  if (phase != PhaseConfirmRequired) {
    state.confirmKind.clear();
    state.confirmRunningApp.clear();
    state.confirmRunningAppName.clear();
    state.confirmTargetApp.clear();
    state.confirmTargetAppName.clear();
    state.confirmTimeoutMs = 0;
    state.confirmAnswer = 0;
  }
}

// TigerVNC keeps one CConnection per client. This subclass only owns the
// session's rendering, identity checks and clipboard; all protocol work stays
// inside TigerVNC so every session behaves like a normal viewer.
class LiveClient : public rfb::CConnection {
public:
  LiveClient(const std::shared_ptr<SessionState>& state, int generation)
    : state(state), generation(generation), width(0), height(0),
      diagPending(true) {
    {
      // Copy the credentials once so the session thread never re-reads them
      // while closeSession() is wiping the stored copy.
      std::lock_guard<std::mutex> lock(state->meta);
      secret = state->password;
      expectedPin = state->expectedPin;
    }
    auto types = rfb::parseSecTypes(state->securityTypes.c_str());
    security.SetSecTypes(types);
    setShared(true);
    // Raw encoding ships 9 MB per full frame and saturates the link; Tight
    // compresses it and keeps the session usable on a phone-sized link.
    setPreferredEncoding(rfb::encodingTight);
    setQualityLevel(6);
    setCompressLevel(6);
    // Server-drawn cursor for now: claiming local-cursor support without a
    // received shape made the pointer disappear entirely.
    supportsLocalCursor = true;
    supportsCursorPosition = true;
    // Without this the server treats a desktop resize as unsupported and
    // closes the connection ("Client does not support desktop size changes");
    // with it, resizeFramebuffer() below rebuilds the mirror instead.
    supportsDesktopResize = true;
  }
  ~LiveClient() override { wipeString(secret); }

  void getUserPasswd(bool, std::string* user, std::string* pass) override {
    if (pass == nullptr || secret.empty())
      throw std::runtime_error("credential unavailable");
    if (user != nullptr) *user = "";
    *pass = secret;
  }
  bool showMsgBox(rfb::MsgBoxFlags, const char* title, const char* text) override {
    const std::string pin = pinFromPrompt(title, text);
    if (expectedPin.empty())
      throw std::runtime_error("server not trusted yet: " + pin);
    if (pin != expectedPin) {
      // Publish what the server presented even though this attempt is refused:
      // sessionStatus() reports it next to errorCode=fingerprint-mismatch so
      // the user can compare it with the trusted value.
      {
        std::lock_guard<std::mutex> lock(state->meta);
        state->fingerprint = pin;
      }
      throw std::runtime_error(kFingerprintMismatchMessage);
    }
    {
      std::lock_guard<std::mutex> lock(state->meta);
      state->fingerprint = pin;
    }
    return true;
  }
  void authSuccess() override { rfb::CConnection::authSuccess(); }
  // Like every regular viewer, the cursor shape and position are handled here
  // so moving the mouse never turns into a framebuffer update.
  void setCursor(int w, int h, const rfb::Point& hotspot, const uint8_t* data) override {
    if (!isCurrent()) return;
    std::lock_guard<std::mutex> lock(state->pix);
    // A 0x0 cursor is TigerVNC's emptyCursor: "this time I drew the cursor into
    // the framebuffer myself". Recording it (instead of ignoring it) is what
    // lets the UI hide its own cursor layer without ever losing the pointer.
    if (w <= 0 || h <= 0 || data == nullptr) {
      state->cursorBlank = true;
      state->cursorW = 0;
      state->cursorH = 0;
      state->cursorVersion++;
      return;
    }
    if (w > 1024 || h > 1024) return; // keep one bad server from ballooning memory
    state->cursor.assign(data, data + static_cast<size_t>(w) * h * 4);
    state->cursorBlank = false;
    state->cursorW = w;
    state->cursorH = h;
    state->cursorHotX = hotspot.x;
    state->cursorHotY = hotspot.y;
    state->cursorVersion++;
  }
  void setCursorPos(const rfb::Point& pos) override {
    if (!isCurrent()) return;
    std::lock_guard<std::mutex> lock(state->pix);
    state->cursorX = pos.x;
    state->cursorY = pos.y;
  }
  void setColourMapEntries(int, int, uint16_t*) override {
    throw std::runtime_error("indexed colour unsupported");
  }
  void bell() override {}
  void initDone() override {
    const int w = server.width();
    const int h = server.height();
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096)
      throw std::runtime_error("unexpected screen size");
    width = w;
    height = h;
    setFramebuffer(new rfb::ManagedPixelBuffer(server.pf(), w, h));
    {
      // A framebuffer mirror is kept in BGRA so takeFrame() can hand out a full
      // frame at any time without touching the decoder's pixel buffer.
      std::lock_guard<std::mutex> lock(state->pix);
      state->fbWidth = w;
      state->fbHeight = h;
      state->full.assign(static_cast<size_t>(w) * h * 4, 0);
      for (size_t i = 3; i < state->full.size(); i += 4) state->full[i] = 255;
      state->region.clear();
      state->updAny = false;
      state->pendAny = false;
      state->rectX = 0;
      state->rectY = 0;
      state->rectW = 0;
      state->rectH = 0;
      state->regionFull = false;
      state->mirrorComplete = false;
      state->wantFull = true;
      state->pixEpoch++;
      // Until the new connection produces pixels the mirror belongs to the
      // previous generation, but it is not handed out (see takeFrame()).
      state->frameGeneration = generation;
      state->takenVersion = state->version; // old pixels are gone
      state->takenEpoch = state->pixEpoch;
      capturePixelFormatLocked(*state, getFramebuffer()->getPF());
    }
    diagPending = true; // one format/first-frame line per connection
    setPhase(*state, PhaseConnected, "", "none", 0);
  }
  // Called by TigerVNC when the server changes the framebuffer geometry
  // (SetDesktopSize / ExtendedDesktopSize). The base implementation is
  // assert(false), so leaving it unimplemented aborts a debug build on a
  // resize and silently keeps the old size in a release build.
  void resizeFramebuffer() override {
    const int w = server.width();
    const int h = server.height();
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096)
      throw std::runtime_error("unexpected screen size");
    // The server also announces the current size (reasonServer) on every
    // non-incremental update request; same geometry is not a resize and must
    // not throw away the mirror that is about to receive that full update.
    if (w == width && h == height && getFramebuffer() != nullptr) return;
    width = w;
    height = h;
    setFramebuffer(new rfb::ManagedPixelBuffer(server.pf(), w, h));
    {
      std::lock_guard<std::mutex> lock(state->pix);
      state->fbWidth = w;
      state->fbHeight = h;
      state->full.assign(static_cast<size_t>(w) * h * 4, 0);
      for (size_t i = 3; i < state->full.size(); i += 4) state->full[i] = 255;
      state->region.clear();
      // Both dirty layers and the consumer baseline belong to the old
      // geometry; nothing from them may be positioned on the new mirror.
      state->updAny = false;
      state->pendAny = false;
      state->rectX = 0;
      state->rectY = 0;
      state->rectW = 0;
      state->rectH = 0;
      state->regionFull = false;
      state->mirrorComplete = false;
      state->wantFull = true;
      state->version++;
      state->frameGeneration = generation;
      state->pixEpoch++;
      state->takenVersion = state->version;
      state->takenEpoch = state->pixEpoch;
      capturePixelFormatLocked(*state, getFramebuffer()->getPF());
    }
    diagPending = true; // one format/first-frame line per resolution change
    // An idle desktop will not volunteer the new geometry as pixels: ask for
    // one non-incremental update once the session loop gets back to its poll.
    state->needFullRequest = true;
  }
  // Server answer to a client-initiated ExtendedDesktopSize request. Only
  // reasonClient is a verdict on the request this session sent; the regular
  // reasonServer announcements (sent with every non-incremental update) say
  // nothing about our request and must not flip resizeSupport. Record first,
  // then delegate so the base class keeps its geometry update, continuous-
  // updates re-arm and resizeFramebuffer() call unchanged.
  void setExtendedDesktopSize(unsigned reason, unsigned result,
                              int newWidth, int newHeight,
                              const rfb::ScreenSet& layout) override {
    if (reason == rfb::reasonClient) {
      std::lock_guard<std::mutex> lock(state->desk);
      if (state->desktopAwaiting) {
        state->desktopAwaiting = false;
        // result is unsigned in TigerVNC 1.15; resultSuccess (=0) is the only
        // accepted value, every other code (prohibited/no resources/invalid)
        // is a refusal of the client's request.
        state->resizeSupport = (result == rfb::resultSuccess)
                                   ? ResizeSupportOk
                                   : ResizeSupportRejected;
      }
    }
    rfb::CConnection::setExtendedDesktopSize(reason, result, newWidth,
                                             newHeight, layout);
  }
  // Session thread only: the socket and writer may not be touched from NAPI.
  // Sends at most one queued request; the reasonClient answer clears
  // desktopAwaiting in setExtendedDesktopSize(), so the next size is written
  // only after the previous verdict. A newer request that arrived meanwhile is
  // still in desktopPending and replaces nothing (it simply wins).
  void maybeSendDesktopSize() {
    if (writer() == nullptr ||
        static_cast<rfb::CConnection&>(*this).state() !=
            rfb::CConnection::RFBSTATE_NORMAL)
      return;
    // A server that never sent ExtendedDesktopSize cannot be asked; keep the
    // request pending (and resizeSupport "unknown") instead of letting
    // writeSetDesktopSize() throw "Server does not support SetDesktopSize".
    if (!server.supportsSetDesktopSize) return;
    int w = 0, h = 0;
    {
      std::lock_guard<std::mutex> lock(state->desk);
      if (state->desktopAwaiting || !state->desktopPending) return;
      w = state->desktopWidth;
      h = state->desktopHeight;
      state->desktopPending = false;
      state->desktopAwaiting = true;
    }
    rfb::ScreenSet layout;
    layout.add_screen(rfb::Screen(0, 0, 0, w, h, 0));
    try {
      writer()->writeSetDesktopSize(w, h, layout);
      getOutStream()->flush();
    } catch (const std::exception&) {
      // Nothing usable was written (extension vanished or the socket died);
      // report a refusal instead of leaving the session stuck "awaiting".
      std::lock_guard<std::mutex> lock(state->desk);
      state->desktopAwaiting = false;
      state->resizeSupport = ResizeSupportRejected;
    }
  }
  bool dataRect(const rfb::Rect& rect, int encoding) override {
    const bool result = rfb::CConnection::dataRect(rect, encoding);
    // One framebuffer update can carry many rectangles. Drain the queued input
    // between them, so a large update cannot hold a pointer move or a click
    // back until every rectangle was decoded. This runs on the session thread
    // (the only socket owner), each queued input is written as one complete RFB
    // message, and the in-stream is already positioned at the next rectangle
    // boundary when dataRect() returns.
    if (result && isCurrent()) drainSessionInput(*state, *this);
    if (result && rect.area() > 0 && isCurrent()) {
      std::lock_guard<std::mutex> lock(state->pix);
      // Layer 1 only: this is decoded but not yet committed to the mirror.
      // It becomes part of the delivery layer in framebufferUpdateEnd().
      if (!state->updAny) {
        state->updX0 = rect.tl.x;
        state->updY0 = rect.tl.y;
        state->updX1 = rect.br.x;
        state->updY1 = rect.br.y;
        state->updAny = true;
      } else {
        state->updX0 = std::min(state->updX0, rect.tl.x);
        state->updY0 = std::min(state->updY0, rect.tl.y);
        state->updX1 = std::max(state->updX1, rect.br.x);
        state->updY1 = std::max(state->updY1, rect.br.y);
      }
    }
    return result;
  }
  void framebufferUpdateEnd() override {
    // Decode stage: everything from the decode flush to the start of the RGB
    // conversion. The flush is where real DecodeManager workers are joined.
    const auto decodeStart = std::chrono::steady_clock::now();
    CConnection::framebufferUpdateEnd(); // Flush real DecodeManager workers.
    if (!isCurrent() || width <= 0 || height <= 0) {
      // A superseded connection's in-flight rects must not leak into the next
      // update of the current connection.
      std::lock_guard<std::mutex> lock(state->pix);
      state->updAny = false;
      return;
    }
    rfb::ModifiablePixelBuffer* fb = getFramebuffer();
    if (fb == nullptr) {
      std::lock_guard<std::mutex> lock(state->pix);
      state->updAny = false;
      return;
    }

    bool full = false;
    bool haveUpdate = false;
    int ux0 = 0, uy0 = 0, ux1 = 0, uy1 = 0;
    {
      std::lock_guard<std::mutex> lock(state->pix);
      full = state->wantFull;
      haveUpdate = state->updAny;
      ux0 = state->updX0;
      uy0 = state->updY0;
      ux1 = state->updX1;
      uy1 = state->updY1;
      // Layer 1 ends with this update: its rects are committed to the mirror
      // below (same lock section as the version bump) and merged into the
      // delivery layer, or dropped if this update carries no pixels.
      state->updAny = false;
      if (!haveUpdate) {
        // An update can carry only pseudo-rects (for example the DesktopSize
        // the server sends with every non-incremental request). Keep a pending
        // full-frame request for the update that actually has pixels, so a
        // blank just-resized framebuffer is never published as complete.
        return;
      }
      if (full) state->wantFull = false;
    }
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (full) {
      x1 = width;
      y1 = height;
    } else {
      x0 = std::max(0, ux0);
      y0 = std::max(0, uy0);
      x1 = std::min(width, ux1);
      y1 = std::min(height, uy1);
      if (x1 <= x0 || y1 <= y0) return;
    }

    const rfb::Rect target(x0, y0, x1, y1);
    int stride = 0;
    const uint8_t* base = fb->getBuffer(target, &stride);
    if (base == nullptr) {
      std::lock_guard<std::mutex> lock(state->pix);
      state->wantFull = true;
      return;
    }
    const rfb::PixelFormat pf = fb->getPF();
    const size_t rowBytes = static_cast<size_t>(stride) * (pf.bpp / 8);
    const int rw = target.width();
    const int rh = target.height();
    state->perf.note(PerfDecode, microsSince(decodeStart));
    // Convert/copy outside the pixel lock so a status/takeFrame caller is never
    // blocked by a large rectangle. The scratch buffers are LiveClient members:
    // a frame no longer allocates and value-initialises two fresh vectors.
    const auto convertStart = std::chrono::steady_clock::now();
    const PixelFormatProbe layout(pf);
    // 32bpp little-endian BGRX has exactly the byte layout of the BGRA_8888
    // mirror (B,G,R,X -> B,G,R,A), so in that case the rectangle is a straight
    // 4-byte-per-pixel copy with the alpha byte forced to 255. The server's X
    // padding byte is not an alpha value (Xvnc sends 0), and ArkUI/Canvas is
    // not proven to ignore alpha even for an OPAQUE PixelMap, so the copy must
    // not inherit it. depth may be anything as long as the three channels are
    // full 8-bit values.
    const bool directBgrx =
        pf.bpp == 32 && pf.trueColour && pf.isLittleEndian() &&
        layout.redShiftValue() == 16 && layout.greenShiftValue() == 8 &&
        layout.blueShiftValue() == 0 &&
        layout.redMaxValue() == 255 && layout.greenMaxValue() == 255 &&
        layout.blueMaxValue() == 255;
    const size_t rectBytes = static_cast<size_t>(rw) * rh * 4;
    if (convertBuf.size() != rectBytes) convertBuf.resize(rectBytes);
    if (directBgrx) {
      for (int y = 0; y < rh; ++y) {
        const uint8_t* srcRow = base + static_cast<size_t>(y) * rowBytes;
        uint8_t* dstRow = &convertBuf[static_cast<size_t>(y) * rw * 4];
        for (int x = 0; x < rw; ++x) {
          // Load/OR/store through memcpy keeps the access 4-byte-wide without
          // aliasing a uint8_t buffer as uint32_t; -O3 turns this into vector
          // loads/stores. Measured 1920x1200 (-O3): ~0.9 ms, vs ~1.9 ms for
          // memcpy followed by a byte-stride alpha pass.
          uint32_t pixel;
          std::memcpy(&pixel, srcRow + static_cast<size_t>(x) * 4, 4);
          pixel |= 0xff000000u;
          std::memcpy(dstRow + static_cast<size_t>(x) * 4, &pixel, 4);
        }
      }
    } else {
      if (convertRow.size() < static_cast<size_t>(rw) * 3)
        convertRow.resize(static_cast<size_t>(rw) * 3);
      for (int y = 0; y < rh; ++y) {
        pf.rgbFromBuffer(convertRow.data(),
                         base + static_cast<size_t>(y) * rowBytes, rw);
        uint8_t* dst = &convertBuf[static_cast<size_t>(y) * rw * 4];
        for (int x = 0; x < rw; ++x) {
          // HarmonyOS writePixels takes BGRA_8888.
          dst[x * 4 + 0] = convertRow[static_cast<size_t>(x) * 3 + 2];
          dst[x * 4 + 1] = convertRow[static_cast<size_t>(x) * 3 + 1];
          dst[x * 4 + 2] = convertRow[static_cast<size_t>(x) * 3 + 0];
          dst[x * 4 + 3] = 255;
        }
      }
    }
    state->perf.note(PerfConvert, microsSince(convertStart));
    // One-shot diagnostics: read the first bytes of the received rectangle
    // before the commit swaps convertBuf into state->region. Only the frame
    // that is actually published is reported, so the line describes pixels the
    // UI could have seen.
    std::string diagLine;
    if (diagPending) {
      diagLine = firstFrameLine(pf, directBgrx, x0, y0, rw, rh, full,
                                convertBuf.data(),
                                static_cast<size_t>(rw) * rh);
    }
    bool committed = false;
    double pixWaitUs = 0.0;
    double commitUs = 0.0;
    {
      const auto lockStart = std::chrono::steady_clock::now();
      std::lock_guard<std::mutex> lock(state->pix);
      pixWaitUs = microsSince(lockStart);
      const auto commitStart = std::chrono::steady_clock::now();
      // Commit-time check: the conversion ran without the lock, so the UI may
      // have started a reconnect (generation bumped) in the meantime. An old
      // connection must not publish pixels or a version into the new mirror.
      if (!isCurrent()) return;
      if (state->fbWidth != width || state->fbHeight != height) return;
      for (int y = 0; y < rh; ++y) {
        uint8_t* dstRow = &state->full[(static_cast<size_t>(y0 + y) * state->fbWidth + x0) * 4];
        std::memcpy(dstRow, &convertBuf[static_cast<size_t>(y) * rw * 4],
                    static_cast<size_t>(rw) * 4);
      }
      state->region.swap(convertBuf); // legacy takeRegion()/copyRegion()
      state->rectX = x0;
      state->rectY = y0;
      state->rectW = rw;
      state->rectH = rh;
      state->regionFull = full;
      if (full) {
        state->mirrorComplete = true;
        // A whole-screen update covers everything that had accumulated.
        state->pendAny = true;
        state->pendX0 = 0;
        state->pendY0 = 0;
        state->pendX1 = width;
        state->pendY1 = height;
      } else if (!state->pendAny) {
        state->pendX0 = x0;
        state->pendY0 = y0;
        state->pendX1 = x1;
        state->pendY1 = y1;
        state->pendAny = true;
      } else {
        state->pendX0 = std::min(state->pendX0, x0);
        state->pendY0 = std::min(state->pendY0, y0);
        state->pendX1 = std::max(state->pendX1, x1);
        state->pendY1 = std::max(state->pendY1, y1);
      }
      state->version++;
      state->frameGeneration = generation;
      committed = true;
      commitUs = microsSince(commitStart);
    }
    state->perf.note(PerfPixWait, pixWaitUs);
    state->perf.note(PerfCommit, commitUs);
    if (committed) state->perf.noteFrame();
    if (committed && !diagLine.empty()) {
      diagPending = false;
      emitDiagInfo(diagLine);
    }
  }

  // Classic RFB path: ServerCutText carries the text inline.
  void serverCutText(const char* str) override {
    if (str == nullptr) return;
    storeClipboard(str, std::strlen(str));
  }
  // Extended clipboard path (TigerVNC >= 1.10 negotiates it because
  // CConnection always advertises pseudoEncodingExtendedClipboard): the server
  // only announces a change and the data must be requested explicitly.
  void handleClipboardAnnounce(bool available) override {
    if (!available || !isCurrent()) return;
    requestClipboard();
    if (getOutStream() != nullptr && getOutStream()->length() > 0) getOutStream()->flush();
  }
  void handleClipboardData(const char* data) override {
    if (data == nullptr) return;
    storeClipboard(data, std::strlen(data));
  }

private:
  // A frame from an older connection (reconnect happened, generation moved on)
  // must never reach the buffers of the current one.
  bool isCurrent() const {
    return !state->stop && state->generation.load() == generation;
  }
  // Drop a UTF-8 sequence that the 1 MiB cut split in half.
  static void trimIncompleteUtf8(std::string& text) {
    size_t start = text.size();
    while (start > 0 && (static_cast<unsigned char>(text[start - 1]) & 0xc0) == 0x80)
      --start;
    if (start == 0) return;
    const unsigned char lead = static_cast<unsigned char>(text[start - 1]);
    size_t needed = 0;
    if ((lead & 0x80) == 0) return;
    if ((lead & 0xe0) == 0xc0) needed = 1;
    else if ((lead & 0xf0) == 0xe0) needed = 2;
    else if ((lead & 0xf8) == 0xf0) needed = 3;
    else {
      text.resize(start - 1);
      return;
    }
    if (text.size() - start < needed) text.resize(start - 1);
  }
  void storeClipboard(const char* data, size_t length) {
    if (!isCurrent()) return;
    bool truncated = false;
    if (length > kClipboardLimit) {
      length = kClipboardLimit;
      truncated = true;
    }
    std::string normalized;
    normalized.reserve(length);
    for (size_t i = 0; i < length; ++i) {
      const char c = data[i];
      if (c == '\0') continue;
      // Contract: "\r\n" and "\n" both become "\n".
      if (c == '\r' && i + 1 < length && data[i + 1] == '\n') continue;
      normalized.push_back(c);
    }
    if (truncated) trimIncompleteUtf8(normalized);
    std::lock_guard<std::mutex> lock(state->clip);
    state->clipText.swap(normalized);
    state->clipVersion++;
    state->clipTruncated = truncated;
  }

  std::shared_ptr<SessionState> state;
  int generation;
  int width;
  int height;
  // Session-thread only. Reused scratch for the framebufferUpdateEnd() copy so a
  // per-update rectangle never allocates or zero-fills a new buffer. After the
  // commit swaps convertBuf into state->region, it holds the previous region
  // buffer, which the next update resizes and reuses.
  std::vector<uint8_t> convertRow;
  std::vector<uint8_t> convertBuf;
  // Session-thread only. True until the first published frame of this
  // connection/resolution change has been logged once (WARN).
  bool diagPending;
  std::string secret;
  std::string expectedPin;
};

// Bounded, stop-aware TCP connect: a blocking connect() to an unreachable host
// can take minutes, which would make closeSession() wait just as long.
int connectForSession(SessionState& state, bool& stopped) {
  stopped = false;
  initNetworkOnce();
  struct addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  const std::string service = std::to_string(state.port);
  struct addrinfo* addresses = nullptr;
  // getaddrinfo() itself cannot be interrupted; this is the one remaining
  // blocking call in the connect path and normally returns immediately.
  const int resolved = getaddrinfo(state.host.c_str(), service.c_str(), &hints, &addresses);
  if (resolved != 0 || addresses == nullptr)
    throw std::runtime_error("cannot resolve host " + state.host);
  AddrInfoGuard guard{addresses};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
  int lastError = 0;
  for (struct addrinfo* address = addresses; address != nullptr; address = address->ai_next) {
    const int fd = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
    if (fd < 0) { lastError = errno; continue; }
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
      lastError = errno;
      ::close(fd);
      continue;
    }
    const int result = ::connect(fd, address->ai_addr, address->ai_addrlen);
    if (result == 0) {
      fcntl(fd, F_SETFL, flags);
      return fd;
    }
    if (errno != EINPROGRESS) {
      lastError = errno;
      ::close(fd);
      continue;
    }
    bool usable = false;
    while (true) {
      if (state.stop) {
        ::close(fd);
        stopped = true;
        return -1;
      }
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now()).count();
      if (remaining <= 0) {
        lastError = ETIMEDOUT;
        ::close(fd);
        break;
      }
      struct pollfd pending;
      pending.fd = fd;
      pending.events = POLLOUT;
      pending.revents = 0;
      const int wait = remaining > 100 ? 100 : static_cast<int>(remaining);
      int ready;
      do { ready = ::poll(&pending, 1, wait); } while (ready < 0 && errno == EINTR);
      if (ready < 0) {
        lastError = errno;
        ::close(fd);
        break;
      }
      if (ready == 0) continue; // checked stop again
      int socketError = 0;
      socklen_t socketErrorLength = sizeof(socketError);
      if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socketError, &socketErrorLength) != 0)
        socketError = errno;
      if (socketError != 0) {
        lastError = socketError;
        ::close(fd);
        break;
      }
      fcntl(fd, F_SETFL, flags);
      usable = true;
      break;
    }
    if (usable) return fd;
  }
  if (stopped) return -1;
  throw std::runtime_error(std::string("TCP connect failed: ") +
                           (lastError ? std::strerror(lastError) : "no usable address"));
}

bool sleepUnlessStopped(SessionState& state, int milliseconds) {
  const auto until = std::chrono::steady_clock::now() +
                     std::chrono::milliseconds(milliseconds);
  while (std::chrono::steady_clock::now() < until) {
    // A stop or a manual reconnect must interrupt the retry backoff.
    if (state.stop) return false;
    if (state.forceReconnect.exchange(false)) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return true;
}

void waitForReconnect(SessionState& state) {
  while (!state.stop) {
    if (state.forceReconnect.exchange(false)) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

// Returns the generation this attempt will run under. Manual reconnectSession()
// already bumped it; only the automatic retry path bumps it here, so exactly one
// increment happens per new connection attempt.
int beginAttempt(SessionState& state, int& lastApplied) {
  int generation;
  {
    std::lock_guard<std::mutex> lock(state.meta);
    if (state.generation.load() == lastApplied) state.generation++;
    generation = state.generation.load();
    lastApplied = generation;
    state.retryInMs = 0;
  }
  {
    // A request describes the framebuffer of one connection; the new connection
    // starts from "unknown" again (contract) and any unsent/awaited request of
    // the old socket is dropped.
    std::lock_guard<std::mutex> lock(state.desk);
    state.resizeSupport = ResizeSupportUnknown;
    state.desktopWidth = 0;
    state.desktopHeight = 0;
    state.desktopPending = false;
    state.desktopAwaiting = false;
    // A pause belongs to the stream of one attempt; a fresh attempt starts
    // unpaused (the session thread also clears these when its pause wait ends).
    state.pausePending = false;
    state.streamPaused = false;
    state.resumePending = false;
  }
  return generation;
}

// Same policy as keepQueuedInputOnRelease(), named for the connection case:
// clipboard text was already reported to the caller as delivered and is not
// tied to a socket, so it may outlive a connection. Pointer and key input is
// tied to the connection (or to buttons the user already released) and must not
// leak into the next one.
inline bool keepQueuedInputOnReconnect(int kind) {
  return tianguan::keepQueuedInputOnRelease(kind);
}

// Caller holds state.input. Drops the oldest queued clipboard items beyond the
// bound so a socket that keeps failing cannot accumulate one text per attempt.
// Each dropped text is a real loss of text the UI believes was delivered, so it
// is logged instead of vanishing silently.
void trimQueuedClipboardItemsLocked(SessionState& state) {
  size_t count = 0;
  for (std::deque<QueuedInput>::const_iterator it = state.inputs.begin();
       it != state.inputs.end(); ++it) {
    if (keepQueuedInputOnReconnect(static_cast<int>(it->kind))) ++count;
  }
  for (std::deque<QueuedInput>::iterator it = state.inputs.begin();
       it != state.inputs.end() && count > kMaxQueuedClipboards;) {
    if (keepQueuedInputOnReconnect(static_cast<int>(it->kind))) {
      std::fprintf(stderr,
                   "tianguan: session %s dropped oldest queued clipboard item "
                   "(%zu > %zu)\n",
                   state.id.c_str(), count, kMaxQueuedClipboards);
      std::fflush(stderr);
      it = state.inputs.erase(it);
      --count;
    } else {
      ++it;
    }
  }
}

// A new connection must start with no keys held, but clipboard text is not
// tied to the old socket: it stays queued until the new connection reaches
// RFBSTATE_NORMAL. Pointer/key/text items from the old connection are dropped.
void clearQueuedInputForReconnect(SessionState& state) {
  std::lock_guard<std::mutex> lock(state.input);
  std::deque<QueuedInput> kept;
  for (std::deque<QueuedInput>::const_iterator it = state.inputs.begin();
       it != state.inputs.end(); ++it) {
    if (keepQueuedInputOnReconnect(static_cast<int>(it->kind)))
      kept.push_back(*it);
  }
  state.inputs.swap(kept);
  trimQueuedClipboardItemsLocked(state);
}

// Put the clipboard items swapped out by drainSessionInput() back at the front
// of the queue (relative order preserved) so the next connection sends them.
// Pointer/key/text items are intentionally not requeued: sending them on a
// connection that is not writable yet would be meaningless.
void requeueClipboardInput(SessionState& state, std::deque<QueuedInput>& pending) {
  std::deque<QueuedInput> kept;
  for (std::deque<QueuedInput>::const_iterator it = pending.begin();
       it != pending.end(); ++it) {
    if (keepQueuedInputOnReconnect(static_cast<int>(it->kind)))
      kept.push_back(*it);
  }
  if (kept.empty()) return;
  std::lock_guard<std::mutex> lock(state.input);
  for (std::deque<QueuedInput>::reverse_iterator it = kept.rbegin();
       it != kept.rend(); ++it)
    state.inputs.push_front(*it);
  trimQueuedClipboardItemsLocked(state);
}

void drainSessionInput(SessionState& state, LiveClient& client) {
  std::deque<QueuedInput> pending;
  const unsigned targetRelease = state.releaseEpoch.load();
  {
    std::lock_guard<std::mutex> lock(state.input);
    if (state.inputs.empty() && targetRelease == state.appliedRelease) return;
    pending.swap(state.inputs);
  }
  // The session pointer member hides CConnection::state(), so qualify the call.
  if (static_cast<rfb::CConnection&>(client).state() != rfb::CConnection::RFBSTATE_NORMAL ||
      client.writer() == nullptr || client.getOutStream() == nullptr) {
    // Not writable yet (handshake or reconnect). Pointer/key/text input would be
    // meaningless now, but clipboard text was already reported to the caller as
    // delivered: keep it queued (bounded) so the next writable connection sends
    // it instead of losing it forever.
    requeueClipboardInput(state, pending);
    return;
  }
  for (std::deque<QueuedInput>::const_iterator it = pending.begin(); it != pending.end(); ++it) {
    if (it->kind == QueuedInput::PointerKind) {
      client.writer()->writePointerEvent(rfb::Point(it->a, it->b),
                                         static_cast<uint16_t>(it->c));
      state.pointerMask = it->c;
      state.lastPointerX = it->a;
      state.lastPointerY = it->b;
    } else if (it->kind == QueuedInput::KeyKind) {
      if (it->b != 0) {
        // CConnection::sendKeyRelease() looks the press up by system key code,
        // so register it under the keysym as well; a press under 0 would make
        // every release miss downKeys[] and be dropped (stuck Ctrl/Shift/Alt).
        client.sendKeyPress(it->a, 0, static_cast<uint32_t>(it->a));
        state.pressedKeys.insert(it->a);
      } else {
        client.sendKeyRelease(it->a);
        state.pressedKeys.erase(it->a);
      }
    } else if (it->kind == QueuedInput::TextKind) {
      // One keysym press/release pair per Unicode code point. keysymdef.h:82-84
      // reserves 0x01000000 | U+XXXX for U+0100..U+10FFFF (so U+1F600 becomes
      // 0x011F600); U+0000..U+00FF keep their legacy Latin-1 keysym, which is
      // the code point itself (keysymdef.h:71-72,86-90). The server allocates a
      // keycode for an unmatched keysym (vncInput.c:486-509) and matches the
      // immediately following release by that same keysym (vncInput.c:409-421).
      // Nothing is added to state.pressedKeys: every key is released at once.
      std::vector<uint32_t> codePoints;
      if (!tianguan::utf8ToCodePoints(it->text, codePoints)) continue;
      for (size_t i = 0; i < codePoints.size(); ++i) {
        const uint32_t keysym = codePoints[i] <= 0xFF
                                    ? codePoints[i]
                                    : (0x01000000u | codePoints[i]);
        client.sendKeyPress(static_cast<int>(keysym), 0, keysym);
        client.sendKeyRelease(static_cast<int>(keysym));
      }
    } else {
      // Announce before providing: an extended-clipboard server only accepts
      // data from the client that currently owns the clipboard, and that
      // ownership is established by the clipboard notify. announceClipboard()
      // also falls back cleanly to the classic ClientCutText path.
      client.announceClipboard(true);
      client.sendClipboardData(it->text.c_str());
    }
  }
  if (targetRelease != state.appliedRelease) {
    // releaseSessionInput(): release exactly what this session pressed.
    for (std::set<int>::const_iterator it = state.pressedKeys.begin();
         it != state.pressedKeys.end(); ++it)
      client.sendKeyRelease(*it);
    state.pressedKeys.clear();
    if (state.pointerMask != 0)
      client.writer()->writePointerEvent(rfb::Point(state.lastPointerX, state.lastPointerY), 0);
    state.pointerMask = 0;
    state.appliedRelease = targetRelease;
  }
  client.getOutStream()->flush();
}

// VNC / RFB session loop. This is the original sessionMain() body, kept
// verbatim; only the name changed so sessionMain() can dispatch on protocol.
void runVncSession(std::shared_ptr<SessionState> state) {
  int lastApplied = 0;
  int backoffMs = 1000;
  while (!state->stop) {
    const int generation = beginAttempt(*state, lastApplied);
    setPhase(*state, PhaseConnecting, "", "none", 0);
    try {
      bool stopped = false;
      const int fd = connectForSession(*state, stopped);
      if (stopped) break;
      network::TcpSocket socket(fd);
      struct timeval timeout;
      timeout.tv_sec = 10;
      timeout.tv_usec = 0;
      setsockopt(socket.getFd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      setsockopt(socket.getFd(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
      state->sock.attach(fd);
      bool manualReconnect = false;
      {
        SocketSlotGuard slotGuard(state->sock);
        LiveClient client(state, generation);
        client.setServerName(state->host.c_str());
        client.setStreams(&socket.inStream(), &socket.outStream());
        client.initialiseProtocol();
        backoffMs = 1000;
        {
          // Drop pointer/key/text input queued for the previous connection and start
          // with no keys held: a press from the old socket must not leak into
          // this one. Clipboard text is connection-independent and was already
          // reported to the UI as delivered, so it stays queued for this
          // connection (see drainSessionInput()).
          clearQueuedInputForReconnect(*state);
        }
        state->appliedRelease = state->releaseEpoch.load();
        state->pressedKeys.clear();
        state->pointerMask = 0;
        while (!state->stop) {
          if (state->forceReconnect.exchange(false)) {
            // reconnectSession() already bumped the generation; reconnect now
            // instead of sleeping through the retry backoff.
            manualReconnect = true;
            break;
          }
          const bool more = client.processMsg();
          // Flush protocol replies produced inside processMsg (for example the
          // extended-clipboard capability answer) without waiting for input.
          if (client.getOutStream() != nullptr && client.getOutStream()->length() > 0)
            client.getOutStream()->flush();
          drainSessionInput(*state, client);
          // Client-initiated resize (requestDesktopSize): writer/socket belong
          // to this thread, and at most one request is ever in flight.
          client.maybeSendDesktopSize();
          // A fresh view needs a non-incremental request; otherwise an idle
          // desktop never sends a full frame and the view stays mostly black.
          if (state->needFullRequest.exchange(false)) {
            int w = 0, h = 0;
            {
              std::lock_guard<std::mutex> lock(state->pix);
              w = state->fbWidth;
              h = state->fbHeight;
            }
            // Qualified for the same reason as in drainSessionInput().
            if (static_cast<rfb::CConnection&>(client).state() ==
                    rfb::CConnection::RFBSTATE_NORMAL &&
                client.writer() != nullptr && w > 0 && h > 0) {
              client.writer()->writeFramebufferUpdateRequest(rfb::Rect(0, 0, w, h), false);
              client.getOutStream()->flush();
              std::lock_guard<std::mutex> lock(state->pix);
              state->wantFull = true;
            }
          }
          if (!more) {
            struct pollfd pending;
            pending.fd = socket.getFd();
            pending.events = POLLIN;
            pending.revents = 0;
            // Short timeout: queued input must reach the server promptly even
            // when the desktop is idle and sends nothing.
            if (::poll(&pending, 1, 1) < 0 && errno != EINTR)
              throw std::runtime_error("socket poll failed");
          }
        }
        {
          std::lock_guard<std::mutex> lock(state->meta);
          state->connected = false;
          state->running = false;
        }
        client.close();
      }
      state->sock.detach();
      if (state->stop) break;
      if (manualReconnect) continue;
      setPhase(*state, PhaseReconnecting, "connection closed", "network", backoffMs);
      if (!sleepUnlessStopped(*state, backoffMs)) {
        if (state->stop) break;
        continue; // manual reconnect: retry immediately
      }
      backoffMs = std::min(backoffMs * 2, 4000);
    } catch (const rfb::auth_error& error) {
      // Wrong credentials will not fix themselves; wait for reconnectSession().
      setPhase(*state, PhaseFailed, error.what(), "auth-failed", 0);
      waitForReconnect(*state);
    } catch (const std::exception& error) {
      const std::string message = sanitizeLine(error.what());
      const std::string trustPrefix = "server not trusted yet: ";
      if (message.compare(0, trustPrefix.size(), trustPrefix) == 0) {
        {
          std::lock_guard<std::mutex> lock(state->meta);
          state->phase = PhaseTrustRequired;
          state->error = message;
          state->errorCode = "fingerprint-mismatch";
          state->fingerprint = message.substr(trustPrefix.size());
          state->retryInMs = 0;
          state->connected = false;
          state->running = false;
        }
        // Contract: the UI confirms the fingerprint, saves it, and calls
        // reconnectSession(); retrying before that would only spin.
        waitForReconnect(*state);
        continue;
      }
      if (message == kFingerprintMismatchMessage) {
        setPhase(*state, PhaseFailed, message, "fingerprint-mismatch", 0);
        waitForReconnect(*state);
        continue;
      }
      const bool protocolError = dynamic_cast<const rfb::protocol_error*>(&error) != nullptr ||
                                 message.find("unexpected screen size") != std::string::npos ||
                                 message.find("indexed colour") != std::string::npos;
      if (protocolError) {
        setPhase(*state, PhaseFailed, message, "protocol", 0);
        waitForReconnect(*state);
        continue;
      }
      setPhase(*state, PhaseReconnecting, message, "network", backoffMs);
      if (!sleepUnlessStopped(*state, backoffMs)) {
        if (state->stop) break;
        continue;
      }
      backoffMs = std::min(backoffMs * 2, 4000);
    } catch (...) {
      setPhase(*state, PhaseReconnecting, "unknown session error", "network", backoffMs);
      if (!sleepUnlessStopped(*state, backoffMs) && state->stop) break;
      backoffMs = std::min(backoffMs * 2, 4000);
    }
  }
  {
    std::lock_guard<std::mutex> lock(state->meta);
    state->connected = false;
    state->running = false;
    state->retryInMs = 0;
    if (state->phase != PhaseFailed && state->phase != PhaseTrustRequired)
      state->phase = PhaseDisconnected;
  }
}

// ---------------------------------------------------------------------------
// RDP bridge (only compiled into the OHOS target, TIANGUAN_WITH_RDP)
//
// rdp_backend.cxx owns the FreeRDP context and the connect/event loop. These
// thin adapters translate its callbacks into SessionState writes using exactly
// the invariants of the VNC path:
//   * resizeFrame mirrors initDone()/resizeFramebuffer(): rebuild the mirror,
//     clear both dirty layers and the consumer baseline, pixEpoch++, version++,
//     wantFull=true, mirrorComplete=false;
//   * commitFrame mirrors framebufferUpdateEnd(): copy every rectangle, then
//     one version bump, frameGeneration=generation, pending union, region.
// The VNC code itself is untouched, so its behavior cannot change.
// ---------------------------------------------------------------------------
#if defined(TIANGUAN_WITH_RDP)

// The adapter passes RdpPhase values straight to setPhase(), so the two enums
// must stay numerically identical.
static_assert(static_cast<int>(PhaseConnecting) ==
                  static_cast<int>(tianguan::RdpPhaseConnecting),
              "RDP phase mapping changed");
static_assert(static_cast<int>(PhaseConnected) ==
                  static_cast<int>(tianguan::RdpPhaseConnected),
              "RDP phase mapping changed");
static_assert(static_cast<int>(PhaseDisconnected) ==
                  static_cast<int>(tianguan::RdpPhaseDisconnected),
              "RDP phase mapping changed");
static_assert(static_cast<int>(PhaseFailed) ==
                  static_cast<int>(tianguan::RdpPhaseFailed),
              "RDP phase mapping changed");
static_assert(static_cast<int>(PhaseTrustRequired) ==
                  static_cast<int>(tianguan::RdpPhaseTrustRequired),
              "RDP phase mapping changed");
static_assert(static_cast<int>(PhaseReconnecting) ==
                  static_cast<int>(tianguan::RdpPhaseReconnecting),
              "RDP phase mapping changed");

bool rdpHostStopRequested(void* user) {
  return static_cast<SessionState*>(user)->stop.load();
}

int rdpHostGeneration(void* user) {
  return static_cast<SessionState*>(user)->generation.load();
}

int rdpHostBeginAttempt(void* user, int* lastApplied) {
  SessionState& state = *static_cast<SessionState*>(user);
  // Act on a pending manual reconnect now: reconnectSession() already bumped
  // the generation, and leaving forceReconnect set would make the next backoff
  // or waitForReconnect() exit spuriously. This is the RDP equivalent of the
  // VNC loop consuming the flag in its loop body / sleep helpers.
  state.forceReconnect = false;
  return beginAttempt(state, *lastApplied);
}

void rdpHostSetPhase(void* user, int phase, const char* error,
                     const char* errorCode, int retryInMs) {
  // RDP terminal failures pass their code through unchanged; the backend owns
  // the classification (auth-failed / fingerprint-mismatch / protocol /
  // session-taken-over) and this adapter only stores it, so statusJson() emits
  // it verbatim. session-taken-over is always PhaseFailed (state=failed); the
  // end-of-session cleanup below keeps PhaseFailed intact and never turns it
  // into PhaseDisconnected.
  setPhase(*static_cast<SessionState*>(user), phase,
           error != nullptr ? error : "",
           errorCode != nullptr ? errorCode : "none", retryInMs);
}

bool rdpHostSleepUnlessStopped(void* user, int milliseconds) {
  return sleepUnlessStopped(*static_cast<SessionState*>(user), milliseconds);
}

void rdpHostWaitForReconnect(void* user) {
  waitForReconnect(*static_cast<SessionState*>(user));
}

// The pinned fingerprint for this endpoint, read under the meta lock for every
// attempt: reconnectSession() may have pinned a confirmed fingerprint after the
// session thread copied its options.
void rdpHostCurrentPin(void* user, std::string* out) {
  if (out == nullptr) return;
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.meta);
  *out = state.expectedPin;
}

// First contact with an RDP server's certificate (TOFU). Mirrors the VNC path's
// trust-required state: the fingerprint is published for the UI, the session is
// not connected, and the caller refuses the attempt.
void rdpHostSetTrustRequired(void* user, int generation, const char* fingerprint) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.meta);
  if (state.stop || state.generation.load() != generation) return;
  state.phase = PhaseTrustRequired;
  state.fingerprint = fingerprint != nullptr ? fingerprint : "";
  state.error = "server not trusted yet: " + state.fingerprint;
  state.errorCode = "fingerprint-mismatch";
  state.retryInMs = 0;
  state.connected = false;
  state.running = false;
}

// A certificate that does not match the pin is still the identity the server
// presents right now. Publish it next to errorCode=fingerprint-mismatch (the
// same meta lock and generation guard as the trust-required path) so the UI can
// show what was seen instead of only that something differed.
void rdpHostObserveFingerprint(void* user, int generation,
                               const char* fingerprint) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.meta);
  if (state.stop || state.generation.load() != generation) return;
  state.fingerprint = fingerprint != nullptr ? fingerprint : "";
}

void rdpResizeFrame(void* user, int generation, int width, int height) {
  SessionState& state = *static_cast<SessionState*>(user);
  if (width <= 0 || height <= 0 || width > 4096 || height > 4096) return;
  std::lock_guard<std::mutex> lock(state.pix);
  if (state.stop || state.generation.load() != generation) return;
  state.fbWidth = width;
  state.fbHeight = height;
  state.full.assign(static_cast<size_t>(width) * height * 4, 0);
  for (size_t i = 3; i < state.full.size(); i += 4) state.full[i] = 255;
  state.region.clear();
  // Both dirty layers and the consumer baseline belong to the old geometry;
  // nothing from them may be positioned on the new mirror.
  state.updAny = false;
  state.pendAny = false;
  state.rectX = 0;
  state.rectY = 0;
  state.rectW = 0;
  state.rectH = 0;
  state.regionFull = false;
  state.mirrorComplete = false;
  state.wantFull = true;
  state.version++;
  state.frameGeneration = generation;
  state.pixEpoch++;
  state.takenVersion = state.version;
  state.takenEpoch = state.pixEpoch;
  // RDP delivers a BGRA_8888 little-endian surface; report the same fields the
  // VNC path fills from the negotiated RFB pixel format.
  state.pfBpp = 32;
  state.pfDepth = 24;
  state.pfRedMax = 255;
  state.pfGreenMax = 255;
  state.pfBlueMax = 255;
  state.pfRedShift = 16;
  state.pfGreenShift = 8;
  state.pfBlueShift = 0;
  state.pfBigEndian = false;
}

void rdpCommitFrame(void* user, int generation, const tianguan::RdpRect* rects,
                    size_t count, int width, int height) {
  if (rects == nullptr || count == 0) return;
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.pix);
  if (state.stop || state.generation.load() != generation) return;
  if (state.fbWidth != width || state.fbHeight != height) return;
  const size_t mirrorBytes = static_cast<size_t>(width) * height * 4;
  if (state.full.size() < mirrorBytes) return;
  // Same meaning as framebufferUpdateEnd(): while wantFull is set the update is
  // treated as the whole desktop (a fresh view), whatever rectangles it carries.
  const bool full = state.wantFull;
  bool any = false;
  int ux0 = 0, uy0 = 0, ux1 = 0, uy1 = 0;
  for (size_t i = 0; i < count; ++i) {
    const tianguan::RdpRect& rect = rects[i];
    if (rect.pixels == nullptr || rect.w <= 0 || rect.h <= 0 ||
        rect.stride < rect.w * 4)
      continue;
    const int x = std::max(0, rect.x);
    const int y = std::max(0, rect.y);
    const int x1 = std::min(width, rect.x + rect.w);
    const int y1 = std::min(height, rect.y + rect.h);
    if (x1 <= x || y1 <= y) continue;
    const int copyW = x1 - x;
    const int copyH = y1 - y;
    const uint8_t* src = rect.pixels +
                         static_cast<size_t>(y - rect.y) * rect.stride +
                         static_cast<size_t>(x - rect.x) * 4;
    for (int row = 0; row < copyH; ++row) {
      uint8_t* dstRow = &state.full[(static_cast<size_t>(y + row) * width + x) * 4];
      const uint8_t* srcRow = src + static_cast<size_t>(row) * rect.stride;
      for (int col = 0; col < copyW; ++col) {
        // FreeRDP's BGRA32 primary buffer has the BGRA byte layout already; be
        // explicit about alpha instead of trusting the X/A padding byte.
        uint32_t pixel;
        std::memcpy(&pixel, srcRow + static_cast<size_t>(col) * 4, 4);
        pixel |= 0xff000000u;
        std::memcpy(dstRow + static_cast<size_t>(col) * 4, &pixel, 4);
      }
    }
    if (!any) {
      ux0 = x;
      uy0 = y;
      ux1 = x1;
      uy1 = y1;
      any = true;
    } else {
      ux0 = std::min(ux0, x);
      uy0 = std::min(uy0, y);
      ux1 = std::max(ux1, x1);
      uy1 = std::max(uy1, y1);
    }
  }
  if (!any) return;
  if (full) {
    // framebufferUpdateEnd() uses the whole screen as the published rectangle
    // when wantFull is set.
    state.region = state.full;
    state.rectX = 0;
    state.rectY = 0;
    state.rectW = width;
    state.rectH = height;
    state.regionFull = true;
    state.mirrorComplete = true;
    state.pendAny = true;
    state.pendX0 = 0;
    state.pendY0 = 0;
    state.pendX1 = width;
    state.pendY1 = height;
    state.wantFull = false;
  } else {
    const int rw = ux1 - ux0;
    const int rh = uy1 - uy0;
    state.region.resize(static_cast<size_t>(rw) * rh * 4);
    for (int row = 0; row < rh; ++row) {
      std::memcpy(&state.region[static_cast<size_t>(row) * rw * 4],
                  &state.full[(static_cast<size_t>(uy0 + row) * width + ux0) * 4],
                  static_cast<size_t>(rw) * 4);
    }
    state.rectX = ux0;
    state.rectY = uy0;
    state.rectW = rw;
    state.rectH = rh;
    state.regionFull = false;
    if (!state.pendAny) {
      state.pendX0 = ux0;
      state.pendY0 = uy0;
      state.pendX1 = ux1;
      state.pendY1 = uy1;
      state.pendAny = true;
    } else {
      state.pendX0 = std::min(state.pendX0, ux0);
      state.pendY0 = std::min(state.pendY0, uy0);
      state.pendX1 = std::max(state.pendX1, ux1);
      state.pendY1 = std::max(state.pendY1, uy1);
    }
  }
  state.version++;
  state.frameGeneration = generation;
}

void rdpSetCursor(void* user, int generation, int width, int height, int hotX,
                  int hotY, const uint8_t* rgba) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.pix);
  if (state.stop || state.generation.load() != generation) return;
  if (rgba == nullptr || width <= 0 || height <= 0 || width > 1024 ||
      height > 1024) {
    state.cursorBlank = true;
    state.cursorW = 0;
    state.cursorH = 0;
    state.cursorVersion++;
    return;
  }
  state.cursor.assign(rgba, rgba + static_cast<size_t>(width) * height * 4);
  state.cursorBlank = false;
  state.cursorW = width;
  state.cursorH = height;
  state.cursorHotX = std::max(0, std::min(hotX, width - 1));
  state.cursorHotY = std::max(0, std::min(hotY, height - 1));
  state.cursorVersion++;
}

void rdpSetCursorBlank(void* user, int generation) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.pix);
  if (state.stop || state.generation.load() != generation) return;
  state.cursorBlank = true;
  state.cursorW = 0;
  state.cursorH = 0;
  state.cursorVersion++;
}

void rdpSetCursorPos(void* user, int generation, int x, int y) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.pix);
  if (state.stop || state.generation.load() != generation) return;
  state.cursorX = x;
  state.cursorY = y;
}

unsigned rdpPrepareInput(void* user) {
  SessionState& state = *static_cast<SessionState*>(user);
  // Same reset as a fresh VNC connection: drop pointer/key/text input from the
  // previous connection, keep connection-independent clipboard text.
  clearQueuedInputForReconnect(state);
  return state.releaseEpoch.load();
}

void rdpDrainInput(void* user, const tianguan::RdpInputSink* sink,
                   unsigned* appliedRelease) {
  if (sink == nullptr || appliedRelease == nullptr) return;
  SessionState& state = *static_cast<SessionState*>(user);
  std::deque<QueuedInput> pending;
  const unsigned targetRelease = state.releaseEpoch.load();
  {
    std::lock_guard<std::mutex> lock(state.input);
    if (state.inputs.empty() && targetRelease == *appliedRelease) return;
    pending.swap(state.inputs);
  }
  for (std::deque<QueuedInput>::const_iterator it = pending.begin();
       it != pending.end(); ++it) {
    if (it->kind == QueuedInput::PointerKind) {
      if (sink->pointer != nullptr) sink->pointer(sink->ctx, it->a, it->b, it->c);
    } else if (it->kind == QueuedInput::TouchKind) {
      // a = (id << 4) | phase, b = x, c = y.
      if (sink->touch != nullptr) {
        sink->touch(sink->ctx, it->a & 0xF, it->a >> 4, it->b, it->c);
      }
    } else if (it->kind == QueuedInput::KeyKind) {
      if (sink->key != nullptr) sink->key(sink->ctx, it->a, it->b);
    } else if (it->kind == QueuedInput::TextKind) {
      // RDP Unicode keyboard events, one per UTF-16 code unit (the backend
      // decodes the already-validated text). The text itself is never logged.
      if (sink->text != nullptr) sink->text(sink->ctx, it->text);
    } else {
      // cliprdr: the backend stores the text as its local clipboard and
      // announces it to the server. It never logs the text itself.
      if (sink->clipboard != nullptr) sink->clipboard(sink->ctx, it->text.c_str());
    }
  }
  if (targetRelease != *appliedRelease) {
    // releaseSessionInput(): release exactly what this attempt pressed.
    if (sink->release != nullptr) sink->release(sink->ctx);
    *appliedRelease = targetRelease;
  }
}

// syncRemoteLockState() adapter for RDP: the session thread takes the newest
// absolute lock state and clears the pending flag in one step. A value queued
// while disconnected stays pending for the next connection that reaches the
// event loop.
bool rdpTakeLockSyncRequest(void* user, bool* capsLock, bool* numLock) {
  if (capsLock == nullptr || numLock == nullptr) return false;
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.input);
  if (!state.lockSyncPending) return false;
  state.lockSyncPending = false;
  *capsLock = state.lockCapsLock;
  *numLock = state.lockNumLock;
  return true;
}

void rdpConsumeFullRequest(void* user) {
  SessionState& state = *static_cast<SessionState*>(user);
  if (!state.needFullRequest.exchange(false)) return;
  std::lock_guard<std::mutex> lock(state.pix);
  state.wantFull = true;
}

// requestDesktopSize() adapter for RDP: the FreeRDP session thread (inside its
// event loop) is the only caller. Same one-request-at-a-time policy as the VNC
// path: hand out the newest queued size only when nothing is in flight, and
// mark it in flight under the desk lock.
bool rdpTakeDesktopSizeRequest(void* user, int* width, int* height) {
  if (width == nullptr || height == nullptr) return false;
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.desk);
  if (state.desktopAwaiting || !state.desktopPending) return false;
  state.desktopPending = false;
  state.desktopAwaiting = true;
  *width = state.desktopWidth;
  *height = state.desktopHeight;
  return true;
}

// Finish the in-flight RDP layout request. applied == true is the only positive
// acknowledgement RDP offers (a DesktopResize arrived); applied == false rolls
// the flag back after a PDU that could not be sent, leaving resizeSupport
// "unknown". A stale generation returns without touching the new attempt's
// state (beginAttempt() already reset it).
void rdpFinishDesktopSizeRequest(void* user, int generation, int width,
                                int height, bool applied) {
  (void)width;
  (void)height;
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.desk);
  if (state.stop || state.generation.load() != generation) return;
  if (!state.desktopAwaiting) return;
  state.desktopAwaiting = false;
  if (applied) state.resizeSupport = ResizeSupportOk;
}

// Mirror "attempt->rdpei != nullptr" for the NAPI thread so sendTouch() can
// answer NOT_READY while the RDPEI dynamic channel is not established. Set on
// the session thread from the channel-connected / -disconnected handlers and
// cleared when the attempt ends.
void rdpSetTouchChannelReady(void* user, bool ready) {
  SessionState& state = *static_cast<SessionState*>(user);
  state.touchChannelReady.store(ready);
}

// Drop a UTF-8 sequence that the 1 MiB cut split in half. The VNC clipboard
// handler has the same rule; RDP text arrives as UTF-16 and can be cut at the
// same bound once converted.
void trimIncompleteUtf8ForRdp(std::string& text) {
  size_t start = text.size();
  while (start > 0 && (static_cast<unsigned char>(text[start - 1]) & 0xc0) == 0x80)
    --start;
  if (start == 0) return;
  const unsigned char lead = static_cast<unsigned char>(text[start - 1]);
  size_t needed = 0;
  if ((lead & 0x80) == 0) return;
  if ((lead & 0xe0) == 0xc0) needed = 1;
  else if ((lead & 0xf0) == 0xe0) needed = 2;
  else if ((lead & 0xf8) == 0xf0) needed = 3;
  else {
    text.resize(start - 1);
    return;
  }
  if (text.size() - start < needed) text.resize(start - 1);
}

// Remote clipboard text received through cliprdr (remote copy -> local copy).
// This writes clipText/clipVersion with the exact contract of the VNC path's
// storeClipboard: NUL removed, CRLF folded to LF, 1 MiB cap, UTF-8 cut trimmed.
// The generation is re-checked under the clip lock so a manual reconnect that
// bumped it between the callback and the write cannot leak stale text into the
// new connection's clipboard.
void rdpSinkClipboard(void* user, int generation, const char* text,
                      size_t length) {
  if (text == nullptr) return;
  SessionState& state = *static_cast<SessionState*>(user);
  if (state.stop || state.generation.load() != generation) return;
  bool truncated = false;
  if (length > kClipboardLimit) {
    length = kClipboardLimit;
    truncated = true;
  }
  std::string normalized;
  normalized.reserve(length);
  for (size_t i = 0; i < length; ++i) {
    const char c = text[i];
    if (c == '\0') continue;
    if (c == '\r' && i + 1 < length && text[i + 1] == '\n') continue;
    normalized.push_back(c);
  }
  if (truncated) trimIncompleteUtf8ForRdp(normalized);
  std::lock_guard<std::mutex> lock(state.clip);
  if (state.stop || state.generation.load() != generation) return;
  state.clipText.swap(normalized);
  state.clipVersion++;
  state.clipTruncated = truncated;
}

// RDP equivalent of the VNC session loop: copy the credentials once (under the
// meta lock), build the bridge, run, then write the same terminal state the VNC
// loop writes when it returns.
void runRdpSession(const std::shared_ptr<SessionState>& state) {
  tianguan::RdpOptions options;
  {
    std::lock_guard<std::mutex> lock(state->meta);
    options.host = state->host;
    options.port = state->port;
    options.username = state->username;
    options.domain = state->domain;
    options.password = state->password;
    // 会话级音频开关：只拷贝 shared_ptr（指针创建后不再改换），整个重连循环
    // 共用这一份；标记的最新值由 rdpsnd 播放器从原子量读到。空指针 = 不静音。
    options.audioMuted = state->audioMuted;
    // 录制用的会话 id：rdpsnd 播放器把本应播放的 PCM 按这个 id 送给录制。
    options.sessionId = state->id;
  }
  // The copies live only for this call; wipe them when it returns (the reaper
  // wipes the stored copies after the thread is joined).
  WipeGuard usernameGuard{options.username};
  WipeGuard domainGuard{options.domain};
  WipeGuard passwordGuard{options.password};

  tianguan::RdpHost bridge;
  bridge.user = state.get();
  bridge.stopRequested = rdpHostStopRequested;
  bridge.generation = rdpHostGeneration;
  bridge.beginAttempt = rdpHostBeginAttempt;
  bridge.setPhase = rdpHostSetPhase;
  bridge.sleepUnlessStopped = rdpHostSleepUnlessStopped;
  bridge.waitForReconnect = rdpHostWaitForReconnect;
  bridge.currentPin = rdpHostCurrentPin;
  bridge.setTrustRequired = rdpHostSetTrustRequired;
  bridge.observeFingerprint = rdpHostObserveFingerprint;
  bridge.resizeFrame = rdpResizeFrame;
  bridge.commitFrame = rdpCommitFrame;
  bridge.setCursor = rdpSetCursor;
  bridge.setCursorBlank = rdpSetCursorBlank;
  bridge.setCursorPos = rdpSetCursorPos;
  bridge.prepareInput = rdpPrepareInput;
  bridge.drainInput = rdpDrainInput;
  bridge.takeLockSyncRequest = rdpTakeLockSyncRequest;
  bridge.consumeFullRequest = rdpConsumeFullRequest;
  bridge.takeDesktopSizeRequest = rdpTakeDesktopSizeRequest;
  bridge.finishDesktopSizeRequest = rdpFinishDesktopSizeRequest;
  bridge.sinkClipboard = rdpSinkClipboard;
  bridge.setTouchChannelReady = rdpSetTouchChannelReady;

  tianguan::runRdpSession(bridge, options);

  // No attempt is alive any more: the touch channel cannot still be ready.
  state->touchChannelReady.store(false);
  {
    std::lock_guard<std::mutex> lock(state->meta);
    state->connected = false;
    state->running = false;
    state->retryInMs = 0;
    if (state->phase != PhaseFailed && state->phase != PhaseTrustRequired)
      state->phase = PhaseDisconnected;
  }
}

#endif  // TIANGUAN_WITH_RDP

// ---------------------------------------------------------------------------
// Sunshine bridge (only compiled into the OHOS target, TIANGUAN_WITH_SUNSHINE)
//
// sunshine_backend.cxx owns the whole attempt: identity, /serverinfo, /pair,
// /applist, /launch and the common-c stream. These adapters translate its
// callbacks into SessionState writes with exactly the invariants of the RDP
// adapters above:
//   * setPhase / beginAttempt / sleepUnlessStopped / waitForReconnect are the
//     same helpers the RDP path uses;
//   * resizeFrame / commitFrame mirror rdpResizeFrame / rdpCommitFrame (same
//     BGRA mirror, same delivery union, same generation guard). They are
//     duplicated rather than factored out so the RDP/VNC code stays untouched;
//   * setPairingCode publishes the client-generated 4-digit pairing code while
//     the phase is pairing-required; there is no client-side PIN entry path.
// Every one of these functions only takes one short-lived session lock, so they
// are safe from the backend's own input thread and from common-c's callback
// threads (the backend never calls them from a thread that holds another lock).
// ---------------------------------------------------------------------------
#if defined(TIANGUAN_WITH_SUNSHINE)

// The adapter passes SunshinePhase values straight to setPhase(), so the two
// enums must stay numerically identical (pairing-required is the new value).
static_assert(static_cast<int>(PhaseConnecting) ==
                  static_cast<int>(tianguan::SunshinePhaseConnecting),
              "Sunshine phase mapping changed");
static_assert(static_cast<int>(PhaseConnected) ==
                  static_cast<int>(tianguan::SunshinePhaseConnected),
              "Sunshine phase mapping changed");
static_assert(static_cast<int>(PhaseDisconnected) ==
                  static_cast<int>(tianguan::SunshinePhaseDisconnected),
              "Sunshine phase mapping changed");
static_assert(static_cast<int>(PhaseFailed) ==
                  static_cast<int>(tianguan::SunshinePhaseFailed),
              "Sunshine phase mapping changed");
static_assert(static_cast<int>(PhaseTrustRequired) ==
                  static_cast<int>(tianguan::SunshinePhaseTrustRequired),
              "Sunshine phase mapping changed");
static_assert(static_cast<int>(PhaseReconnecting) ==
                  static_cast<int>(tianguan::SunshinePhaseReconnecting),
              "Sunshine phase mapping changed");
static_assert(static_cast<int>(PhasePairingRequired) ==
                  static_cast<int>(tianguan::SunshinePhasePairingRequired),
              "Sunshine phase mapping changed");
static_assert(static_cast<int>(PhaseConfirmRequired) ==
                  static_cast<int>(tianguan::SunshinePhaseConfirmRequired),
              "Sunshine phase mapping changed");

bool sunshineHostStopRequested(void* user) {
  SessionState& state = *static_cast<SessionState*>(user);
  return state.stop.load();
}

int sunshineHostGeneration(void* user) {
  return static_cast<SessionState*>(user)->generation.load();
}

// A manual reconnect must act exactly like it does on the RDP path: reconnect
// now. A fresh attempt has not launched a host session yet.
int sunshineHostBeginAttempt(void* user, int* lastApplied) {
  SessionState& state = *static_cast<SessionState*>(user);
  state.forceReconnect = false;
  return beginAttempt(state, *lastApplied);
}

void sunshineHostSetPhase(void* user, int phase, const char* error,
                          const char* errorCode, int retryInMs) {
  SessionState& state = *static_cast<SessionState*>(user);
  setPhase(state, phase, error != nullptr ? error : "",
           errorCode != nullptr ? errorCode : "none", retryInMs);
  // A terminal phase ends any in-progress resize: drop its in-flight flag and the
  // statusJson resize pair (a successful restart clears them via finish()).
  if (phase == tianguan::SunshinePhaseFailed ||
      phase == tianguan::SunshinePhaseDisconnected) {
    std::lock_guard<std::mutex> lock(state.desk);
    state.resizeActive = false;
    state.desktopAwaiting = false;
  }
  // The pause state only exists while the session reports connected. Any other
  // phase (reconnecting while the resume starts, failed, disconnected, ...) ends
  // it; leaving stale flags here would publish streamPaused under a state where
  // no stream is being held for the user.
  if (phase != tianguan::SunshinePhaseConnected) {
    std::lock_guard<std::mutex> lock(state.desk);
    state.pausePending = false;
    state.streamPaused = false;
    state.resumePending = false;
  }
}

// requestDesktopSize() adapter for Sunshine: the session thread takes the newest
// queued size every 200 ms, one request at a time (same slot as RDP/VNC). Taking
// it marks the request in-flight and publishes the resize pair for statusJson.
bool sunshineTakeDesktopSizeRequest(void* user, int* width, int* height) {
  if (width == nullptr || height == nullptr) return false;
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.desk);
  if (state.desktopAwaiting || !state.desktopPending) return false;
  state.desktopPending = false;
  state.desktopAwaiting = true;
  state.resizeActive = true;
  state.resizeWidth = state.desktopWidth;
  state.resizeHeight = state.desktopHeight;
  *width = state.desktopWidth;
  *height = state.desktopHeight;
  return true;
}

// Host-cursor toggle: the backend's input thread peeks the pending desired value
// (the chord is sent with LiSend* there) and confirms it with noteCursorHidden().
bool sunshineTakeCursorHiddenRequest(void* user, bool* hidden) {
  if (hidden == nullptr) return false;
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.input);
  if (state.stop || !state.cursorPending) return false;
  *hidden = state.cursorDesiredHidden;
  return true;
}

void sunshineNoteCursorHidden(void* user, int generation, bool hidden) {
  (void)generation;
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.input);
  if (state.stop) return;
  if (state.cursorPending && state.cursorDesiredHidden == hidden) {
    state.cursorHidden = hidden;
    state.cursorPending = false;
  }
}

// Finish the in-flight resize. Sunshine has no server answer for a size change:
// applied == true means the restarted stream reached connectionStarted (positive
// ack -> resizeSupport "ok"); applied == false (failure/terminal) just clears the
// in-flight flag and the resize pair, leaving resizeSupport "unknown".
void sunshineFinishDesktopSizeRequest(void* user, int generation, int width,
                                      int height, bool applied) {
  (void)width;
  (void)height;
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.desk);
  if (state.stop || state.generation.load() != generation) return;
  const bool wasAwaiting = state.desktopAwaiting;
  state.desktopAwaiting = false;
  state.resizeActive = false;
  if (applied && wasAwaiting) state.resizeSupport = ResizeSupportOk;
}

// pauseSunshineStream() adapter: the session thread consumes the request in its
// 200 ms poll while connected, then stops the media without a /cancel.
bool sunshineHostTakePauseRequest(void* user) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.desk);
  if (!state.pausePending) return false;
  state.pausePending = false;
  return true;
}

// Wait (stop/generation aware, 100 ms poll like waitForReconnect) for the user to
// bring the app back to the foreground. A resume request that arrives while the
// application is still in the background is discarded here (the caller logs it
// and keeps waiting): the latest foreground/background intent wins, so a rapid
// foreground->background must not leave a resume that runs in the background.
tianguan::PauseWaitResult sunshineHostWaitForPauseResume(void* user, int generation) {
  SessionState& state = *static_cast<SessionState*>(user);
  for (;;) {
    if (state.stop.load()) break;
    if (state.generation.load() != generation) break;
    {
      std::lock_guard<std::mutex> lock(state.desk);
      if (state.resumePending) {
        state.resumePending = false;
        if (state.appInBackground) {
          // Keep streamPaused: the session is still paused and must stay so.
          return tianguan::PauseWaitStillBackground;
        }
        state.streamPaused = false;
        return tianguan::PauseWaitResume;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  // Stop or reconnect: the pause no longer exists. A later attempt starts from a
  // clean state (beginAttempt() repeats this reset). appInBackground is kept:
  // it describes the application, not this attempt.
  std::lock_guard<std::mutex> lock(state.desk);
  state.pausePending = false;
  state.streamPaused = false;
  state.resumePending = false;
  return tianguan::PauseWaitAborted;
}

bool sunshineHostAppInBackground(void* user) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.desk);
  return state.appInBackground;
}

// Atomic "may we start/keep a stream now?" check used right before a new stream,
// a /resume fallback or a continuation is committed. When the application is in
// the background it re-marks the session as paused (so a later foreground will
// resume it) and drops any unconsumed pause/resume request.
bool sunshineHostConfirmForeground(void* user) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.desk);
  if (!state.appInBackground) return true;
  state.streamPaused = true;
  state.pausePending = false;
  state.resumePending = false;
  return false;
}

// Wait until the application returns to the foreground (or the session stops).
// Used at the top of the attempt loop so no control-plane/stream work (and in
// particular no cancel+launch) happens while the application is in the
// background.
bool sunshineHostWaitForForeground(void* user) {
  SessionState& state = *static_cast<SessionState*>(user);
  for (;;) {
    if (state.stop.load()) return false;
    {
      std::lock_guard<std::mutex> lock(state.desk);
      if (!state.appInBackground) return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

bool sunshineHostSleepUnlessStopped(void* user, int milliseconds) {
  return sleepUnlessStopped(*static_cast<SessionState*>(user), milliseconds);
}

void sunshineHostWaitForReconnect(void* user) {
  waitForReconnect(*static_cast<SessionState*>(user));
}

// pairing-required: the backend publishes the 4-digit code it generated here
// (empty clears it). The code is only displayed while the phase is
// pairing-required; it is never logged.
void sunshineHostSetPairingCode(void* user, int generation, const char* pin) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.meta);
  if (state.stop || state.generation.load() != generation) return;
  state.pairingPin = pin != nullptr ? pin : "";
}

void sunshineHostSetClientCertFingerprint(void* user, int generation,
                                          const char* sha256) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.meta);
  if (state.stop || state.generation.load() != generation) return;
  state.clientCertSha256 = sha256 != nullptr ? sha256 : "";
}

void sunshineHostSetPairingReason(void* user, int generation, const char* reason) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.meta);
  if (state.stop || state.generation.load() != generation) return;
  state.pairingReason = reason != nullptr ? reason : "";
}

void sunshineHostSetAppVersion(void* user, int generation,
                               const char* appVersion) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.meta);
  if (state.stop || state.generation.load() != generation) return;
  state.pairingAppVersion = appVersion != nullptr ? appVersion : "";
}

void sunshineHostSetAppTitle(void* user, int generation, const char* title) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.meta);
  if (state.stop || state.generation.load() != generation) return;
  state.appTitle = title != nullptr ? title : "";
}

// confirm-required: the backend publishes the question before it enters the
// phase (so the UI never sees confirm-required with an empty confirm object).
// Any answer left over from a previous question is dropped here.
void sunshineHostSetConfirmRequired(void* user, int generation, const char* kind,
                                    const char* runningApp,
                                    const char* runningAppName,
                                    const char* targetApp,
                                    const char* targetAppName, int timeoutMs) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.meta);
  if (state.stop || state.generation.load() != generation) return;
  state.confirmKind = kind != nullptr ? kind : "";
  state.confirmRunningApp = runningApp != nullptr ? runningApp : "";
  state.confirmRunningAppName = runningAppName != nullptr ? runningAppName : "";
  state.confirmTargetApp = targetApp != nullptr ? targetApp : "";
  state.confirmTargetAppName = targetAppName != nullptr ? targetAppName : "";
  state.confirmTimeoutMs = timeoutMs;
  state.confirmAnswer = 0;
}

// The session thread polls this while it waits for the user (100 ms). Only a
// session that is currently in confirm-required can answer; each answer is
// consumed exactly once.
int sunshineHostTakeConfirmAnswer(void* user) {
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.meta);
  if (state.phase.load() != PhaseConfirmRequired) return 0;
  const int answer = state.confirmAnswer;
  state.confirmAnswer = 0;
  return answer;
}

// Same body as rdpResizeFrame(): rebuild the mirror and reset every dirty layer
// and the consumer baseline so nothing from the old geometry survives.
void sunshineResizeFrame(void* user, int generation, int width, int height) {
  SessionState& state = *static_cast<SessionState*>(user);
  if (width <= 0 || height <= 0 || width > 4096 || height > 4096) return;
  std::lock_guard<std::mutex> lock(state.pix);
  if (state.stop || state.generation.load() != generation) return;
  state.fbWidth = width;
  state.fbHeight = height;
  state.full.assign(static_cast<size_t>(width) * height * 4, 0);
  for (size_t i = 3; i < state.full.size(); i += 4) state.full[i] = 255;
  state.region.clear();
  state.updAny = false;
  state.pendAny = false;
  state.rectX = 0;
  state.rectY = 0;
  state.rectW = 0;
  state.rectH = 0;
  state.regionFull = false;
  state.mirrorComplete = false;
  state.wantFull = true;
  state.commitTimeUs = 0;  // 新镜像还没有任何一帧被提交
  state.version++;
  state.frameGeneration = generation;
  state.pixEpoch++;
  state.takenVersion = state.version;
  state.takenEpoch = state.pixEpoch;
  // Same contract as RDP: the decoded surface is BGRA_8888 little-endian.
  state.pfBpp = 32;
  state.pfDepth = 24;
  state.pfRedMax = 255;
  state.pfGreenMax = 255;
  state.pfBlueMax = 255;
  state.pfRedShift = 16;
  state.pfGreenShift = 8;
  state.pfBlueShift = 0;
  state.pfBigEndian = false;
}

// Same body as rdpCommitFrame(): copy every rectangle into the BGRA mirror,
// then one version bump, pending union and the region copy. Sunshine decodes on
// its own video thread, but the sink serializes submissions and the pix lock
// makes one writer at a time impossible to violate. A generation mismatch (the
// stream was torn down between decode and commit) drops the frame.
void sunshineCommitFrame(void* user, int generation,
                         const tianguan::SunshineRect* rects, size_t count,
                         int width, int height) {
  if (rects == nullptr || count == 0) return;
  SessionState& state = *static_cast<SessionState*>(user);
  std::lock_guard<std::mutex> lock(state.pix);
  if (state.stop || state.generation.load() != generation) return;
  if (state.fbWidth != width || state.fbHeight != height) return;
  const size_t mirrorBytes = static_cast<size_t>(width) * height * 4;
  if (state.full.size() < mirrorBytes) return;
  const bool full = state.wantFull;
  bool any = false;
  int ux0 = 0, uy0 = 0, ux1 = 0, uy1 = 0;
  for (size_t i = 0; i < count; ++i) {
    const tianguan::SunshineRect& rect = rects[i];
    if (rect.pixels == nullptr || rect.w <= 0 || rect.h <= 0 ||
        rect.stride < rect.w * 4)
      continue;
    const int x = std::max(0, rect.x);
    const int y = std::max(0, rect.y);
    const int x1 = std::min(width, rect.x + rect.w);
    const int y1 = std::min(height, rect.y + rect.h);
    if (x1 <= x || y1 <= y) continue;
    const int copyW = x1 - x;
    const int copyH = y1 - y;
    const uint8_t* src = rect.pixels +
                         static_cast<size_t>(y - rect.y) * rect.stride +
                         static_cast<size_t>(x - rect.x) * 4;
    for (int row = 0; row < copyH; ++row) {
      uint8_t* dstRow = &state.full[(static_cast<size_t>(y + row) * width + x) * 4];
      const uint8_t* srcRow = src + static_cast<size_t>(row) * rect.stride;
      for (int col = 0; col < copyW; ++col) {
        uint32_t pixel;
        std::memcpy(&pixel, srcRow + static_cast<size_t>(col) * 4, 4);
        pixel |= 0xff000000u;
        std::memcpy(dstRow + static_cast<size_t>(col) * 4, &pixel, 4);
      }
    }
    if (!any) {
      ux0 = x;
      uy0 = y;
      ux1 = x1;
      uy1 = y1;
      any = true;
    } else {
      ux0 = std::min(ux0, x);
      uy0 = std::min(uy0, y);
      ux1 = std::max(ux1, x1);
      uy1 = std::max(uy1, y1);
    }
  }
  if (!any) return;
  if (full) {
    state.region = state.full;
    state.rectX = 0;
    state.rectY = 0;
    state.rectW = width;
    state.rectH = height;
    state.regionFull = true;
    state.mirrorComplete = true;
    state.pendAny = true;
    state.pendX0 = 0;
    state.pendY0 = 0;
    state.pendX1 = width;
    state.pendY1 = height;
    state.wantFull = false;
  } else {
    const int rw = ux1 - ux0;
    const int rh = uy1 - uy0;
    state.region.resize(static_cast<size_t>(rw) * rh * 4);
    for (int row = 0; row < rh; ++row) {
      std::memcpy(&state.region[static_cast<size_t>(row) * rw * 4],
                  &state.full[(static_cast<size_t>(uy0 + row) * width + ux0) * 4],
                  static_cast<size_t>(rw) * 4);
    }
    state.rectX = ux0;
    state.rectY = uy0;
    state.rectW = rw;
    state.rectH = rh;
    state.regionFull = false;
    if (!state.pendAny) {
      state.pendX0 = ux0;
      state.pendY0 = uy0;
      state.pendX1 = ux1;
      state.pendY1 = uy1;
      state.pendAny = true;
    } else {
      state.pendX0 = std::min(state.pendX0, ux0);
      state.pendY0 = std::min(state.pendY0, uy0);
      state.pendX1 = std::max(state.pendX1, ux1);
      state.pendY1 = std::max(state.pendY1, uy1);
    }
  }
  state.version++;
  state.frameGeneration = generation;
  // 分段耗时：记下这帧进镜像的时刻，渲染线程取帧时算 lag = now - commitTimeUs。
  // 在 pix 锁内写，和 version++ 属于同一次提交，取帧方读到的两者一定配套。
  state.commitTimeUs = steadyNowUs();
}

// ---------------------------------------------------------------------------
// 零拷贝（Surface 模式）视频路径的转发层：视频 sink 的三个回调直接落到渲染层的
// 外部纹理源接口（render.h）。VNC/RDP 与 Sunshine 的 Buffer 模式完全不经过这里。
// ---------------------------------------------------------------------------

// 申请外部纹理源。渲染表面还没 attach（或窗口被隐藏）时 renderCreateExternalSource
// 会等待/失败，这里把失败原样交给视频路径，由它回退 Buffer 模式。
bool sunshineAcquireExternalSource(void* user, int generation, unsigned int* textureId,
                                   void** nativeWindow) {
  SessionState& state = *static_cast<SessionState*>(user);
  if (textureId == nullptr || nativeWindow == nullptr) return false;
  if (state.stop || state.generation.load() != generation) return false;
  NativeWindow* window = nullptr;
  if (!tianguan::renderCreateExternalSource(state.id, textureId, &window)) return false;
  if (window == nullptr) return false;
  // sunshineVsync=false：只把本会话（零拷贝呈现）的 swap interval 设成 0。放在
  // 外部纹理源创建成功之后，Buffer 回退路径与 VNC/RDP 因此始终是默认的 1。
  tianguan::renderSetSwapInterval(state.id, state.sunshineVsync ? 1 : 0);
  *nativeWindow = window;
  return true;
}

// Surface 模式没有像素写进 BGRA 镜像：这里只按新尺寸重建（全黑的）镜像并更新状态
// 宽高（statusJson.width/height 与 ArkTS 取帧缓冲尺寸靠它），渲染线程另用
// renderSetExternalSourceSize 更新 contain 几何。因此 Sunshine 会话下任何读像素的
// 功能（takeFrame/copyRegion）拿到的是黑图，见 docs/napi-contract.md。
void sunshineSetSourceSize(void* user, int generation, int width, int height) {
  SessionState& state = *static_cast<SessionState*>(user);
  if (state.stop || state.generation.load() != generation) return;
  sunshineResizeFrame(user, generation, width, height);
  tianguan::renderSetExternalSourceSize(state.id, width, height);
}

void sunshineReleaseExternalSource(void* user, int generation) {
  SessionState& state = *static_cast<SessionState*>(user);
  (void)generation;
  // 视频路径保证此时解码器已经 Destroy，渲染线程可以安全销毁 NativeImage。
  tianguan::renderReleaseExternalSource(state.id);
}

unsigned sunshinePrepareInput(void* user) {
  SessionState& state = *static_cast<SessionState*>(user);
  clearQueuedInputForReconnect(state);
  return state.releaseEpoch.load();
}

// Same body as rdpDrainInput(): swap the queue out under the input lock and feed
// the backend's sink. Clipboard text is dequeued and dropped by the backend
// (Moonlight has no clipboard channel); the protocol comment lives there.
void sunshineDrainInput(void* user, const tianguan::SunshineInputSink* sink,
                        unsigned* appliedRelease) {
  if (sink == nullptr || appliedRelease == nullptr) return;
  SessionState& state = *static_cast<SessionState*>(user);
  std::deque<QueuedInput> pending;
  const unsigned targetRelease = state.releaseEpoch.load();
  {
    std::lock_guard<std::mutex> lock(state.input);
    if (state.inputs.empty() && targetRelease == *appliedRelease) return;
    pending.swap(state.inputs);
  }
  for (std::deque<QueuedInput>::const_iterator it = pending.begin();
       it != pending.end(); ++it) {
    if (it->kind == QueuedInput::PointerKind) {
      if (sink->pointer != nullptr) sink->pointer(sink->ctx, it->a, it->b, it->c);
    } else if (it->kind == QueuedInput::KeyKind) {
      if (sink->key != nullptr) sink->key(sink->ctx, it->a, it->b);
    } else if (it->kind == QueuedInput::TextKind) {
      // One LiSendUtf8TextEvent for the whole string; Moonlight's own sender
      // thread splits it into packets. The text itself is never logged.
      if (sink->text != nullptr) sink->text(sink->ctx, it->text);
    } else {
      if (sink->clipboard != nullptr) sink->clipboard(sink->ctx, it->text.c_str());
    }
    // The sink call above is synchronous: it returns after the LiSend* calls it
    // makes have returned. That instant is the end of the "queue -> send" sample.
    const unsigned long long nowUs = inputNowUs();
    if (it->queuedAtUs != 0 && nowUs >= it->queuedAtUs)
      tianguan::sunshineNoteInputQueueLag(nowUs - it->queuedAtUs);
  }
  if (targetRelease != *appliedRelease) {
    if (sink->release != nullptr) sink->release(sink->ctx);
    *appliedRelease = targetRelease;
  }
}

// Sunshine equivalent of runRdpSession(): copy the options once, build the
// bridge, run, then write the same terminal state the VNC/RDP loops write.
void runSunshineSession(const std::shared_ptr<SessionState>& state) {
  tianguan::SunshineOptions options;
  {
    std::lock_guard<std::mutex> lock(state->meta);
    options.host = state->host;
    // The session id is the owner marker of this session's host-session
    // ownership record: only the session that launched the app may /resume it or
    // /cancel it without asking the user (S-M1).
    options.sessionId = state->id;
    options.port = state->port;
    options.stateDir = state->sunshineStateDir;
    options.app = state->sunshineApp;
    options.width = state->sunshineWidth;
    options.height = state->sunshineHeight;
    options.fps = state->sunshineFps;
    options.bitrate = state->sunshineBitrate;
    options.formats = state->sunshineFormats;
    options.encryption = state->sunshineEncryption;
    // 会话级音频开关：拷贝 shared_ptr（不是值），会话线程之后能无锁看到
    // setAudioMuted() 的最新值；每次连接尝试新建的 sink 都按它初始化。
    options.audioMuted = state->audioMuted;
  }

  tianguan::SunshineHost bridge;
  bridge.user = state.get();
  bridge.stopRequested = sunshineHostStopRequested;
  bridge.generation = sunshineHostGeneration;
  bridge.beginAttempt = sunshineHostBeginAttempt;
  bridge.setPhase = sunshineHostSetPhase;
  bridge.sleepUnlessStopped = sunshineHostSleepUnlessStopped;
  bridge.waitForReconnect = sunshineHostWaitForReconnect;
  bridge.setPairingCode = sunshineHostSetPairingCode;
  bridge.setPairingReason = sunshineHostSetPairingReason;
  bridge.setClientCertFingerprint = sunshineHostSetClientCertFingerprint;
  bridge.setServerAppVersion = sunshineHostSetAppVersion;
  bridge.setAppTitle = sunshineHostSetAppTitle;
  bridge.setConfirmRequired = sunshineHostSetConfirmRequired;
  bridge.takeConfirmAnswer = sunshineHostTakeConfirmAnswer;
  bridge.resizeFrame = sunshineResizeFrame;
  bridge.commitFrame = sunshineCommitFrame;
  bridge.acquireExternalSource = sunshineAcquireExternalSource;
  bridge.setSourceSize = sunshineSetSourceSize;
  bridge.releaseExternalSource = sunshineReleaseExternalSource;
  bridge.takeDesktopSizeRequest = sunshineTakeDesktopSizeRequest;
  bridge.finishDesktopSizeRequest = sunshineFinishDesktopSizeRequest;
  bridge.takePauseRequest = sunshineHostTakePauseRequest;
  bridge.waitForPauseResume = sunshineHostWaitForPauseResume;
  bridge.appInBackground = sunshineHostAppInBackground;
  bridge.confirmForeground = sunshineHostConfirmForeground;
  bridge.waitForForeground = sunshineHostWaitForForeground;
  bridge.takeCursorHiddenRequest = sunshineTakeCursorHiddenRequest;
  bridge.noteCursorHidden = sunshineNoteCursorHidden;
  bridge.prepareInput = sunshinePrepareInput;
  bridge.drainInput = sunshineDrainInput;

  tianguan::runSunshineSession(bridge, options);

  {
    // No in-flight resize or pause can survive the session thread.
    std::lock_guard<std::mutex> lock(state->desk);
    state->resizeActive = false;
    state->desktopAwaiting = false;
    state->pausePending = false;
    state->streamPaused = false;
    state->resumePending = false;
    // The session is ending: its remembered foreground intent dies with it.
    state->appInBackground = false;
  }
  {
    std::lock_guard<std::mutex> lock(state->meta);
    state->connected = false;
    state->running = false;
    state->retryInMs = 0;
    // The pairing code/reason die with the session thread.
    state->pairingPin.clear();
    state->pairingReason.clear();
    // A confirm dialog cannot outlive its session thread either.
    state->confirmKind.clear();
    state->confirmRunningApp.clear();
    state->confirmRunningAppName.clear();
    state->confirmTargetApp.clear();
    state->confirmTargetAppName.clear();
    state->confirmTimeoutMs = 0;
    state->confirmAnswer = 0;
    if (state->phase != PhaseFailed && state->phase != PhaseTrustRequired)
      state->phase = PhaseDisconnected;
  }
}

#endif  // TIANGUAN_WITH_SUNSHINE

// Entry point of one session thread. The VNC body lives in runVncSession() and
// is unchanged; RDP sessions go to the FreeRDP backend.
void sessionMain(std::shared_ptr<SessionState> state) {
#if defined(TIANGUAN_WITH_RDP)
  if (state->protocol == "rdp") {
    runRdpSession(state);
    return;
  }
#else
  if (state->protocol == "rdp") {
    // The host build deliberately does not link FreeRDP (the host OpenSSL is a
    // shared system library and incompatible with the OHOS static prefix).
    // Fail honestly instead of silently running the VNC loop against port 3389.
    setPhase(*state, PhaseFailed, "RDP support is not compiled into this build",
             "protocol", 0);
    waitForReconnect(*state);
    std::lock_guard<std::mutex> lock(state->meta);
    state->connected = false;
    state->running = false;
    state->retryInMs = 0;
    if (state->phase != PhaseFailed) state->phase = PhaseDisconnected;
    return;
  }
#endif
  // Sunshine (Moonlight) sessions. The OHOS target compiles in the backend
  // (identity -> /serverinfo -> /pair -> /applist -> /launch -> common-c);
  // without TIANGUAN_WITH_SUNSHINE (the host build) fail explicitly instead of
  // silently running the VNC loop against Sunshine's ports: VNC/RDP ports and
  // handshakes are entirely different from Sunshine's.
#if defined(TIANGUAN_WITH_SUNSHINE)
  if (state->protocol == "sunshine") {
    runSunshineSession(state);
    return;
  }
#else
  if (state->protocol == "sunshine") {
    setPhase(*state, PhaseFailed, "Sunshine support is not compiled into this build",
             "protocol", 0);
    waitForReconnect(*state);
    std::lock_guard<std::mutex> lock(state->meta);
    state->connected = false;
    state->running = false;
    state->retryInMs = 0;
    if (state->phase != PhaseFailed) state->phase = PhaseDisconnected;
    return;
  }
#endif
  runVncSession(state);
}

// The registry lock only guards map lookups/inserts/removes. Every caller takes
// a shared_ptr copy and releases the lock before doing anything else, so no
// network IO, authentication or join can run while it is held.
struct SessionRegistry {
  SessionRegistry() : nextSeq(0) {}
  std::mutex mutex;
  std::map<std::string, std::shared_ptr<SessionState> > sessions;
  std::string defaultId;
  unsigned nextSeq;

  std::shared_ptr<SessionState> find(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex);
    std::map<std::string, std::shared_ptr<SessionState> >::iterator it = sessions.find(id);
    if (it == sessions.end()) return std::shared_ptr<SessionState>();
    return it->second;
  }
  std::shared_ptr<SessionState> findDefault() {
    std::lock_guard<std::mutex> lock(mutex);
    if (defaultId.empty()) return std::shared_ptr<SessionState>();
    std::map<std::string, std::shared_ptr<SessionState> >::iterator it = sessions.find(defaultId);
    if (it == sessions.end()) return std::shared_ptr<SessionState>();
    return it->second;
  }
  std::string insert(const std::shared_ptr<SessionState>& state, bool makeDefault) {
    std::lock_guard<std::mutex> lock(mutex);
    if (makeDefault && !defaultId.empty()) return std::string();
    std::string id;
    do {
      id = makeSessionId(++nextSeq);
    } while (sessions.find(id) != sessions.end());
    state->id = id;
    sessions[id] = state;
    if (makeDefault) defaultId = id;
    return id;
  }
  std::shared_ptr<SessionState> take(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex);
    std::map<std::string, std::shared_ptr<SessionState> >::iterator it = sessions.find(id);
    if (it == sessions.end()) return std::shared_ptr<SessionState>();
    std::shared_ptr<SessionState> state = it->second;
    sessions.erase(it);
    if (defaultId == id) defaultId.clear();
    return state;
  }
  std::vector<std::pair<std::string, std::shared_ptr<SessionState> > > snapshot() {
    std::lock_guard<std::mutex> lock(mutex);
    std::vector<std::pair<std::string, std::shared_ptr<SessionState> > > out;
    out.reserve(sessions.size());
    for (std::map<std::string, std::shared_ptr<SessionState> >::const_iterator it =
             sessions.begin(); it != sessions.end(); ++it)
      out.push_back(*it);
    return out;
  }

private:
  static unsigned randomSuffix() {
    static std::mutex lock;
    static std::mt19937 generator(seed());
    std::lock_guard<std::mutex> guard(lock);
    return generator() & 0xffffu;
  }
  static unsigned seed() {
    unsigned value = 0;
    try {
      std::random_device device;
      value = device();
    } catch (...) {
      value = 0;
    }
    if (value == 0) {
      value = static_cast<unsigned>(
          std::chrono::steady_clock::now().time_since_epoch().count());
      value ^= static_cast<unsigned>(reinterpret_cast<uintptr_t>(&value));
    }
    return value;
  }
  static std::string makeSessionId(unsigned sequence) {
    char suffix[8];
    std::snprintf(suffix, sizeof(suffix), "%04x", randomSuffix());
    return "s" + std::to_string(sequence) + "-" + suffix;
  }
};
SessionRegistry g_sessions;

struct SessionOptions {
  SessionOptions() : port(0), protocol("vnc") {}
  std::string host;
  int port;
  std::string protocol;
  std::string username;
  std::string domain;
  std::string password;
  std::string expectedPin;
  std::string name;
  std::string securityTypes = "RA2_256,RA2";
  // Sunshine/Moonlight (protocol == "sunshine").
  std::string sunshineStateDir;
  std::string sunshineApp = "Desktop";
  int sunshineWidth = 1280;
  int sunshineHeight = 720;
  int sunshineFps = 60;
  // 20000 kbps：Moonlight 只在视频码率 >= common-c 的
  // HIGH_AUDIO_BITRATE_THRESHOLD（15000 kbps）时才请求高音质音频
  // （每声道 256 kbps，否则 96 kbps），5000 会让声音明显发闷。
  int sunshineBitrate = 20000;
  std::string sunshineFormats;
  bool sunshineEncryption = true;
  // Sunshine only: 默认等 vsync；false 时零拷贝呈现把 swap interval 设为 0。
  bool sunshineVsync = true;
  // 上次记录的主机光标隐藏状态（Sunshine 的 display_cursor 客户端无法查询，只能
  // 记录并由 ArkTS 持久化到连接条目；主机进程重启后会回到「显示」）。
  bool sunshineHostCursorHidden = false;
};

// Reads an optional JSON boolean option (bare true/false, or the strings
// "true"/"false"/"1"/"0" for callers that stringify everything). Returns false
// only when the key is present but not a recognised boolean.
bool readBoolOption(const std::string& json, const char* key, bool* out) {
  const std::string needle = "\"" + std::string(key) + "\"";
  size_t at = json.find(needle);
  if (at == std::string::npos) return true;  // absent: keep the default
  at = json.find(':', at + needle.size());
  if (at == std::string::npos) return false;
  ++at;
  while (at < json.size() && (json[at] == ' ' || json[at] == '\t')) ++at;
  std::string token;
  if (at < json.size() && json[at] == '"') {
    const size_t end = json.find('"', at + 1);
    if (end == std::string::npos) return false;
    token = json.substr(at + 1, end - at - 1);
  } else {
    size_t end = at;
    while (end < json.size() &&
           (std::isalnum(static_cast<unsigned char>(json[end])) != 0))
      ++end;
    token = json.substr(at, end - at);
  }
  if (token == "true" || token == "1") {
    *out = true;
    return true;
  }
  if (token == "false" || token == "0") {
    *out = false;
    return true;
  }
  return false;
}

// Reads an optional integer option. Missing key -> *out untouched (keeps the
// default). Present but not an integer in [minValue, maxValue] -> false with an
// "invalid <label>" error, exactly like the existing port validation.
bool readIntOption(const std::string& json, const char* key, int minValue,
                   int maxValue, int* out, std::string& error,
                   const char* label) {
  if (json.find("\"" + std::string(key) + "\"") == std::string::npos) return true;
  const std::string text = jsonValue(json, key);
  size_t used = 0;
  int value = 0;
  try {
    value = std::stoi(text, &used);
  } catch (...) {
    error = std::string("invalid ") + label;
    return false;
  }
  if (used != text.size() || value < minValue || value > maxValue) {
    error = std::string("invalid ") + label;
    return false;
  }
  *out = value;
  return true;
}

bool parseSessionOptions(const std::string& json, SessionOptions& options,
                         std::string& error) {
  try {
    options.host = jsonValue(json, "host");
    const std::string portText = jsonValue(json, "port");
    size_t used = 0;
    int port = 0;
    try {
      port = std::stoi(portText, &used);
    } catch (...) {
      error = "invalid port";
      return false;
    }
    if (used != portText.size() || port < 1 || port > 65535) {
      error = "invalid port";
      return false;
    }
    options.port = port;
    if (json.find("\"protocol\"") != std::string::npos)
      options.protocol = jsonValue(json, "protocol");
    if (json.find("\"username\"") != std::string::npos)
      options.username = jsonValue(json, "username");
    if (json.find("\"domain\"") != std::string::npos)
      options.domain = jsonValue(json, "domain");
    if (json.find("\"password\"") != std::string::npos)
      options.password = jsonValue(json, "password");
    if (json.find("\"expectedFingerprint\"") != std::string::npos)
      options.expectedPin = jsonValue(json, "expectedFingerprint");
    if (json.find("\"name\"") != std::string::npos)
      options.name = jsonValue(json, "name");
    if (json.find("\"security\"") != std::string::npos) {
      const std::string requested = jsonValue(json, "security");
      if (!requested.empty()) options.securityTypes = requested;
    }
    // Sunshine/Moonlight options. They are only honoured for
    // protocol="sunshine", but parsing them unconditionally keeps the error
    // reporting identical (and harmless) for the other protocols.
    if (json.find("\"sunshineStateDir\"") != std::string::npos)
      options.sunshineStateDir = jsonValue(json, "sunshineStateDir");
    if (json.find("\"sunshineApp\"") != std::string::npos)
      options.sunshineApp = jsonValue(json, "sunshineApp");
    if (!readIntOption(json, "sunshineWidth", 1, 4096, &options.sunshineWidth,
                       error, "sunshine width") ||
        !readIntOption(json, "sunshineHeight", 1, 4096, &options.sunshineHeight,
                       error, "sunshine height") ||
        !readIntOption(json, "sunshineFps", 1, 480, &options.sunshineFps, error,
                       "sunshine fps") ||
        !readIntOption(json, "sunshineBitrate", 1, 200000,
                       &options.sunshineBitrate, error, "sunshine bitrate"))
      return false;
    if (json.find("\"sunshineFormats\"") != std::string::npos)
      options.sunshineFormats = jsonValue(json, "sunshineFormats");
    if (json.find("\"sunshineEncryption\"") != std::string::npos) {
      const std::string requested = jsonValue(json, "sunshineEncryption");
      if (!requested.empty()) options.sunshineEncryption = requested != "none";
    }
    if (!readBoolOption(json, "sunshineHostCursorHidden",
                        &options.sunshineHostCursorHidden)) {
      error = "invalid sunshine host cursor state";
      return false;
    }
    if (!readBoolOption(json, "sunshineVsync", &options.sunshineVsync)) {
      error = "invalid sunshine vsync";
      return false;
    }
  } catch (const std::exception& failure) {
    error = sanitizeLine(failure.what());
    return false;
  }
  if (options.host.empty() || options.host.size() > 253) {
    error = "invalid host";
    return false;
  }
  if (options.protocol != "vnc" && options.protocol != "rdp" &&
      options.protocol != "sunshine") {
    error = "unsupported protocol";
    return false;
  }
  if (options.username.size() > 256 || options.domain.size() > 256) {
    error = "credential too long";
    return false;
  }
  if (options.username.find('\0') != std::string::npos ||
      options.domain.find('\0') != std::string::npos) {
    error = "credential contains NUL";
    return false;
  }
  if (options.password.size() > 512) {
    error = "password too long";
    return false;
  }
  if (options.password.find('\0') != std::string::npos) {
    error = "password contains NUL";
    return false;
  }
  if (options.expectedPin.size() > 256) {
    error = "fingerprint too long";
    return false;
  }
  if (options.name.size() > 128) {
    error = "name too long";
    return false;
  }
  if (options.securityTypes.size() > 256) {
    error = "security types too long";
    return false;
  }
  // Sunshine/Moonlight. An empty sunshineStateDir is accepted here on purpose:
  // the session is still created and then fails with errorCode=protocol plus an
  // `error` that names the missing directory, because the UI needs a session in
  // order to show that message (createSession() ERROR: strings are not shown in
  // the session list).
  if (options.sunshineStateDir.size() > 4096) {
    error = "sunshine state dir too long";
    return false;
  }
  if (options.sunshineStateDir.find('\0') != std::string::npos) {
    error = "sunshine state dir contains NUL";
    return false;
  }
  if (!options.sunshineStateDir.empty() && options.sunshineStateDir[0] != '/') {
    error = "sunshine state dir must be an absolute path";
    return false;
  }
  if (options.sunshineApp.size() > 256) {
    error = "sunshine app too long";
    return false;
  }
  if (options.sunshineApp.find('\0') != std::string::npos) {
    error = "sunshine app contains NUL";
    return false;
  }
  if (options.sunshineFormats.size() > 64) {
    error = "sunshine formats too long";
    return false;
  }
  if (!options.sunshineFormats.empty()) {
    // "h264" / "hevc" (alias "h265"), comma separated, case insensitive.
    size_t start = 0;
    while (true) {
      size_t end = options.sunshineFormats.find(',', start);
      if (end == std::string::npos) end = options.sunshineFormats.size();
      std::string token = options.sunshineFormats.substr(start, end - start);
      for (size_t i = 0; i < token.size(); ++i)
        token[i] = static_cast<char>(
            std::tolower(static_cast<unsigned char>(token[i])));
      if (token != "h264" && token != "hevc" && token != "h265") {
        error = "unsupported sunshine format";
        return false;
      }
      if (end == options.sunshineFormats.size()) break;
      start = end + 1;
    }
  }
  return true;
}

std::shared_ptr<SessionState> launchSession(const SessionOptions& options,
                                            bool makeDefault,
                                            std::string& error) {
  std::shared_ptr<SessionState> state(new SessionState);
  state->host = options.host;
  state->port = options.port;
  state->protocol = options.protocol;
  state->username = options.username;
  state->domain = options.domain;
  state->password = options.password;
  state->expectedPin = options.expectedPin;
  state->profileName = options.name.empty() ? "session" : options.name;
  state->securityTypes = options.securityTypes;
  state->sunshineStateDir = options.sunshineStateDir;
  state->sunshineApp = options.sunshineApp;
  state->sunshineWidth = options.sunshineWidth;
  state->sunshineHeight = options.sunshineHeight;
  state->sunshineFps = options.sunshineFps;
  state->sunshineBitrate = options.sunshineBitrate;
  state->sunshineFormats = options.sunshineFormats;
  state->sunshineEncryption = options.sunshineEncryption;
  state->sunshineVsync = options.sunshineVsync;
  state->cursorHidden = options.sunshineHostCursorHidden;
  // 会话级音频开关：默认开启，之后只改原子量、不改指针（重连/换代保留）。
  state->audioMuted = std::make_shared<std::atomic<bool>>(false);
  // Start the thread before publishing the session so closeSession() can never
  // find a session whose thread is still not joinable.
  try {
    state->thread = std::thread(sessionMain, state);
  } catch (...) {
    error = "cannot start session thread";
    wipeString(state->password);
    wipeString(state->username);
    wipeString(state->domain);
    return std::shared_ptr<SessionState>();
  }
  const std::string id = g_sessions.insert(state, makeDefault);
  if (id.empty()) {
    // The legacy default slot was taken between the check and the insert.
    state->stop = true;
    state->sock.interrupt();
    if (state->thread.joinable()) state->thread.join();
    wipeString(state->password);
    wipeString(state->username);
    wipeString(state->domain);
    error = "already running";
    return std::shared_ptr<SessionState>();
  }
  return state;
}

std::string perfSeriesJson(const PerfSummary& summary) {
  char numbers[128];
  std::snprintf(numbers, sizeof(numbers),
                "{\"n\":%zu,\"mean\":%.3f,\"p50\":%.3f,\"max\":%.3f}",
                summary.n, summary.mean, summary.p50, summary.max);
  return numbers;
}

// Additive status field: the summary of the last completed one-second window.
// Timings are microseconds; frames/delivered are counts in that window.
// extraFields (already-formatted "k":v pairs, no braces) is appended when
// non-empty: Sunshine adds its 5 s pipeline summary there so the existing perf
// object keeps its shape and the JSON has no duplicate "perf" key.
std::string perfJson(const PerfSnapshot& snapshot,
                     const std::string& extraFields = std::string()) {
  std::string out = "{\"windowMs\":1000,\"frames\":" +
                    std::to_string(snapshot.frames) +
                    ",\"delivered\":" + std::to_string(snapshot.delivered);
  out += ",\"decode\":" + perfSeriesJson(snapshot.decode);
  out += ",\"convert\":" + perfSeriesJson(snapshot.convert);
  out += ",\"pixWait\":" + perfSeriesJson(snapshot.pixWait);
  out += ",\"commit\":" + perfSeriesJson(snapshot.commit);
  out += ",\"takeFrame\":" + perfSeriesJson(snapshot.takeFrame);
  if (!extraFields.empty()) out += "," + extraFields;
  out += "}";
  return out;
}

// Additive status field: the pixel format the framebuffer was created with,
// i.e. what the server actually negotiated. All zero before a framebuffer
// exists. Written next to the perf object; existing fields keep their order.
std::string pixelFormatJson(int bpp, int depth, int redMax, int greenMax,
                            int blueMax, bool bigEndian, int redShift,
                            int greenShift, int blueShift) {
  std::string out = "{\"bpp\":" + std::to_string(bpp);
  out += ",\"depth\":" + std::to_string(depth);
  out += ",\"redMax\":" + std::to_string(redMax);
  out += ",\"greenMax\":" + std::to_string(greenMax);
  out += ",\"blueMax\":" + std::to_string(blueMax);
  out += ",\"bigEndian\":" + std::string(bigEndian ? "true" : "false");
  out += ",\"redShift\":" + std::to_string(redShift);
  out += ",\"greenShift\":" + std::to_string(greenShift);
  out += ",\"blueShift\":" + std::to_string(blueShift) + "}";
  return out;
}

const char* resizeSupportName(int value) {
  switch (value) {
    case ResizeSupportOk:
      return "ok";
    case ResizeSupportRejected:
      return "rejected";
    default:
      return "unknown";
  }
}

std::string statusJson(const std::shared_ptr<SessionState>& state) {
  int phase = PhaseFailed;
  int retryInMs = 0;
  std::string error, errorCode, fingerprint;
  std::string pairingAppVersion, pairingPin, pairingReason, clientCertSha256, appTitle;
  std::string confirmKind, confirmRunningApp, confirmRunningAppName;
  std::string confirmTargetApp, confirmTargetAppName;
  int confirmTimeoutMs = 0;
  {
    std::lock_guard<std::mutex> lock(state->meta);
    phase = state->phase.load();
    retryInMs = state->retryInMs.load();
    error = state->error;
    errorCode = state->errorCode;
    fingerprint = state->fingerprint;
    pairingAppVersion = state->pairingAppVersion;
    pairingPin = state->pairingPin;
    pairingReason = state->pairingReason;
    clientCertSha256 = state->clientCertSha256;
    appTitle = state->appTitle;
    confirmKind = state->confirmKind;
    confirmRunningApp = state->confirmRunningApp;
    confirmRunningAppName = state->confirmRunningAppName;
    confirmTargetApp = state->confirmTargetApp;
    confirmTargetAppName = state->confirmTargetAppName;
    confirmTimeoutMs = state->confirmTimeoutMs;
  }
  int width = 0, height = 0, version = 0;
  int cursorW = 0, cursorH = 0, cursorHotX = 0, cursorHotY = 0, cursorVersion = 0;
  int cursorX = 0, cursorY = 0;
  bool cursorBlank = true;
  int pfBpp = 0, pfDepth = 0, pfRedMax = 0, pfGreenMax = 0, pfBlueMax = 0;
  int pfRedShift = 0, pfGreenShift = 0, pfBlueShift = 0;
  bool pfBigEndian = false;
  {
    std::lock_guard<std::mutex> lock(state->pix);
    width = state->fbWidth;
    height = state->fbHeight;
    version = state->version;
    cursorW = state->cursorW;
    cursorH = state->cursorH;
    cursorHotX = state->cursorHotX;
    cursorHotY = state->cursorHotY;
    cursorVersion = state->cursorVersion;
    cursorBlank = state->cursorBlank;
    cursorX = state->cursorX;
    cursorY = state->cursorY;
    pfBpp = state->pfBpp;
    pfDepth = state->pfDepth;
    pfRedMax = state->pfRedMax;
    pfGreenMax = state->pfGreenMax;
    pfBlueMax = state->pfBlueMax;
    pfRedShift = state->pfRedShift;
    pfGreenShift = state->pfGreenShift;
    pfBlueShift = state->pfBlueShift;
    pfBigEndian = state->pfBigEndian;
  }
  int clipVersion = 0;
  bool clipTruncated = false;
  {
    std::lock_guard<std::mutex> lock(state->clip);
    clipVersion = state->clipVersion;
    clipTruncated = state->clipTruncated;
  }
  int resizeSupport = ResizeSupportUnknown;
  bool resizeActive = false;
  int resizeWidth = 0, resizeHeight = 0;
  bool streamPaused = false;
  {
    std::lock_guard<std::mutex> lock(state->desk);
    resizeSupport = state->resizeSupport;
    resizeActive = state->resizeActive;
    resizeWidth = state->resizeWidth;
    resizeHeight = state->resizeHeight;
    streamPaused = state->streamPaused;
  }
  bool remoteCursorHidden = false;
  {
    std::lock_guard<std::mutex> lock(state->input);
    remoteCursorHidden = state->cursorHidden;
  }
  const int generation = state->generation.load();
  std::string out = "{\"id\":\"" + jsonEscape(state->id) + "\",\"state\":\"" +
                    phaseName(phase) + "\",\"error\":\"" + jsonEscape(error) +
                    "\",\"errorCode\":\"" + jsonEscape(errorCode) + "\"";
  out += ",\"width\":" + std::to_string(width) + ",\"height\":" + std::to_string(height);
  out += ",\"generation\":" + std::to_string(generation) +
         ",\"version\":" + std::to_string(version);
  out += ",\"cursor\":{\"w\":" + std::to_string(cursorW) +
         ",\"h\":" + std::to_string(cursorH) +
         ",\"hotX\":" + std::to_string(cursorHotX) +
         ",\"hotY\":" + std::to_string(cursorHotY) +
         ",\"blank\":" + (cursorBlank ? "true" : "false") +
         ",\"version\":" + std::to_string(cursorVersion) +
         ",\"x\":" + std::to_string(cursorX) +
         ",\"y\":" + std::to_string(cursorY) + "}";
  out += ",\"clipboard\":{\"version\":" + std::to_string(clipVersion);
  if (clipTruncated) out += ",\"truncated\":true";
  out += "},\"retryInMs\":" + std::to_string(retryInMs);
  out += ",\"fingerprint\":\"" + jsonEscape(fingerprint) + "\"";
  out += ",\"pixelBytes\":" +
         std::to_string(static_cast<long long>(width) * height * 4);
  // Appended last so every existing field keeps its position and meaning: the
  // perf and pf objects are additive only.
  // Sunshine 且已连接时，把视频链路的分段耗时（5 秒窗口）并进同一个 perf 对象：
  // inFps/decFps/convert/commit/netToSubmit/submitToOutput 来自解码线程的快照
  // （sunshine_video.h），outFps/lag 来自渲染线程的快照（render.h）。两边都是
  // 进程级只读快照，读取不加锁等待解码或渲染。
  std::string perfExtra;
#if defined(TIANGUAN_WITH_SUNSHINE)
  if (state->protocol == "sunshine" && phase == PhaseConnected) {
    const tianguan::SunshineVideoPerf video = tianguan::sunshineVideoPerf();
    const tianguan::RenderFramePerf render = tianguan::renderFramePerf();
    char numbers[1024];
    std::snprintf(numbers, sizeof(numbers),
                  "\"inFps\":%.1f,\"decFps\":%.1f,\"outFps\":%.1f,"
                  "\"lagMsAvg\":%.2f,\"lagMsP95\":%.2f,"
                  "\"convertMsAvg\":%.2f,\"commitMsAvg\":%.2f,"
                  "\"netToSubmitMsAvg\":%.2f,\"submitToOutputMsAvg\":%.2f,"
                  "\"captureToSwapMsAvg\":%.2f,\"captureToSwapMsP95\":%.2f,"
                  "\"receiveToSwapMsAvg\":%.2f,\"latencySource\":%d,"
                  "\"displayBehindMsAvg\":%.2f,\"displayBehindMsP95\":%.2f,"
                  "\"displayBehindMsSamples\":%llu,"
                  "\"submitToShowMsAvg\":%.2f,\"submitToShowMsP95\":%.2f,"
                  "\"submitToShowMsSamples\":%llu,"
                  "\"bufferAgeMsAvg\":%.2f,\"bufferAgeMsP95\":%.2f,"
                  "\"bufferAgeMsSamples\":%llu,"
                  "\"tsUninterpreted\":%llu,\"tsDiscarded\":%llu,"
                  "\"displayDrainedFrames\":%llu,"
                  "\"perfWindowMs\":%llu",
                  video.inFps, video.decFps, render.outFps, render.lagAvgMs,
                  render.lagP95Ms, video.convertAvgMs, video.commitAvgMs,
                  video.netToSubmitAvgMs, video.submitToOutputAvgMs,
                  render.captureToSwapAvgMs, render.captureToSwapP95Ms,
                  render.receiveToSwapAvgMs, render.latencySource,
                  render.displayBehindMsAvg, render.displayBehindMsP95,
                  render.displayBehindSamples, render.submitToShowMsAvg,
                  render.submitToShowMsP95, render.submitToShowSamples,
                  render.bufferAgeMsAvg, render.bufferAgeMsP95,
                  render.bufferAgeSamples, render.tsUninterpreted,
                  render.tsDiscarded, render.framesDroppedByDrain, video.windowMs);
    // 网络 RTT（common-c ENet 统计，后端输入线程每 5 秒采样）：和视频链路分段
    // 耗时放在同一个 perf 对象里，便于区分「鼠标传递延迟」与「画面延迟」。
    unsigned int rttAvg = 0;
    unsigned int rttMin = 0;
    perfExtra = std::string(numbers);
    // 主机/客户端时钟偏移估计值本身与本窗口 (receiveTimeUs - presentationTimeUs)
    // 的新增样本均值：窗口还没有样本时整段省略（可选字段）。绝对值没有意义，
    // 只有同一条流内随时间的变化有意义（主机时间戳以流开始为零点）。
    if (video.hostClockOffsetValid) {
      char offsetNumbers[96];
      std::snprintf(offsetNumbers, sizeof(offsetNumbers),
                    ",\"hostClockOffsetMs\":%.1f", video.hostClockOffsetMs);
      perfExtra += offsetNumbers;
    }
    if (video.rxMinusPtsSamples != 0) {
      char rxPtsNumbers[96];
      std::snprintf(rxPtsNumbers, sizeof(rxPtsNumbers),
                    ",\"rxMinusPtsMsAvg\":%.1f", video.rxMinusPtsMsAvg);
      perfExtra += rxPtsNumbers;
    }
    if (tianguan::sunshineRttStatus(&rttAvg, &rttMin)) {
      char rttNumbers[96];
      std::snprintf(rttNumbers, sizeof(rttNumbers),
                    ",\"rttMsAvg\":%u,\"rttMsMin\":%u", rttAvg, rttMin);
      perfExtra += rttNumbers;
    }
    // 累计媒体计数（本会话从起流起累计，不做速率换算；速率由 ArkTS 侧差分）。
    // 追加在 perf 对象最后，additive；getter 无效（当前没有串流槽）时整段省略，
    // 即这些键只在计数有效时出现——这是契约文档（docs/napi-contract.md）记录的
    // 语义。
    unsigned long long videoBytes = 0;
    unsigned long long videoFrames = 0;
    unsigned long long audioBytes = 0;
    unsigned long long audioPackets = 0;
    unsigned long long audioLostPackets = 0;
    if (tianguan::sunshineMediaStats(&videoBytes, &videoFrames, &audioBytes,
                                     &audioPackets, &audioLostPackets)) {
      char mediaNumbers[192];
      std::snprintf(mediaNumbers, sizeof(mediaNumbers),
                    ",\"videoBytes\":%llu,\"videoFrames\":%llu,"
                    "\"audioBytes\":%llu,\"audioPackets\":%llu,"
                    "\"audioLostPackets\":%llu",
                    videoBytes, videoFrames, audioBytes, audioPackets,
                    audioLostPackets);
      perfExtra += mediaNumbers;
    }
  }
#endif
  out += ",\"perf\":" + perfJson(state->perf.snapshot(), perfExtra);
  out += ",\"pf\":" + pixelFormatJson(pfBpp, pfDepth, pfRedMax, pfGreenMax,
                                     pfBlueMax, pfBigEndian, pfRedShift,
                                     pfGreenShift, pfBlueShift);
  // Additive: verdict on the most recent client-initiated desktop resize
  // (requestDesktopSize). "unknown" also means "nothing asked/settled yet".
  out += ",\"resizeSupport\":\"";
  out += resizeSupportName(resizeSupport);
  out += "\"";
  // Additive, Sunshine only: the client-generated pairing code the user must
  // enter on the host's Sunshine PIN page, the full client certificate SHA-256
  // (uppercase colon-separated) shown by the host, and why pairing was entered.
  // host is the endpoint already shown for the session; appVersion is the
  // server's /serverinfo appversion (empty until the probe succeeded); pin keeps
  // leading zeros.
  if (phase == PhasePairingRequired) {
    out += ",\"pairing\":{\"host\":\"" + jsonEscape(state->host) +
           "\",\"appVersion\":\"" + jsonEscape(pairingAppVersion) +
           "\",\"pin\":\"" + jsonEscape(pairingPin) +
           "\",\"clientCertSha256\":\"" + jsonEscape(clientCertSha256) +
           "\",\"reason\":\"" + jsonEscape(pairingReason) + "\"}";
  }
  // Additive, Sunshine only: the cancel-and-start question. Present exactly
  // while state=confirm-required (contract); resolveSunshineConfirm() answers it,
  // and leaving the phase removes the object. runningAppName is the text the UI
  // shows in "主机正在运行 …"; targetAppName is what the user asked to start.
  if (phase == PhaseConfirmRequired) {
    out += ",\"confirm\":{\"kind\":\"" + jsonEscape(confirmKind) +
           "\",\"runningApp\":\"" + jsonEscape(confirmRunningApp) +
           "\",\"runningAppName\":\"" + jsonEscape(confirmRunningAppName) +
           "\",\"targetApp\":\"" + jsonEscape(confirmTargetApp) +
           "\",\"targetAppName\":\"" + jsonEscape(confirmTargetAppName) +
           "\",\"timeoutMs\":" + std::to_string(confirmTimeoutMs) + "}";
  }
  // Additive, Sunshine only: the /applist title that was actually launched
  // (the requested title may match a different app, or none at all).
  if (!appTitle.empty()) out += ",\"app\":\"" + jsonEscape(appTitle) + "\"";
  // Additive, Sunshine only and only while connected: the picture has been
  // continuously black (or no frame arrived yet) for at least 3 s. Both numbers
  // come from the video decode callback thread as two atomic timestamps, so this
  // read neither locks nor waits. VNC/RDP never emit the field.
#if defined(TIANGUAN_WITH_SUNSHINE)
  if (state->protocol == "sunshine" && phase == PhaseConnected) {
    const tianguan::SunshinePictureStatus picture = tianguan::sunshinePictureStatus();
    out += (picture.blackMs >= 3000 ? ",\"pictureBlack\":true"
                                   : ",\"pictureBlack\":false");
  }
#endif
  // Additive, Sunshine only: an in-progress requestDesktopSize() restart. The UI
  // shows "正在按窗口调整分辨率…" for this pair until the new stream connects.
  if (resizeActive) {
    out += ",\"resize\":{\"width\":" + std::to_string(resizeWidth) +
           ",\"height\":" + std::to_string(resizeHeight) + "}";
  }
  // Additive, Sunshine only: a pause was accepted and the session is waiting for
  // the resume request to be taken by the session thread (streamPaused means
  // "pause accepted, resume not yet claimed", not "the media is already torn
  // down"). state stays "connected" (the host app keeps running, no /cancel is
  // sent). Cleared when the session thread claims the resume, when the phase
  // leaves connected, or when the session ends. Absent means false.
  // Additive, Sunshine only, and only while connected (a transition window may
  // already have re-marked streamPaused while the phase is still reconnecting).
  if (state->protocol == "sunshine" && phase == PhaseConnected && streamPaused)
    out += ",\"streamPaused\":true";
  // Additive, Sunshine only: the locally recorded host-cursor state (the host's
  // display_cursor is process-global and cannot be queried). The UI persists it
  // in the connection entry and passes it back as sunshineHostCursorHidden.
  if (state->protocol == "sunshine")
    out += remoteCursorHidden ? ",\"remoteCursorHidden\":true"
                              : ",\"remoteCursorHidden\":false";
  // Additive, Sunshine / RDP only: the session-level user audio switch. Emitted
  // in every phase (it is a recorded setting, not a stream property); VNC has no
  // audio output and never emits the key.
  if (state->protocol == "sunshine" || state->protocol == "rdp")
    out += state->audioMuted->load() ? ",\"audioMuted\":true"
                                     : ",\"audioMuted\":false";
  // Additive: the native recorder status for this session (always present;
  // {"state":"idle"} when this session is not recording).
  out += ",\"recording\":" + tianguan::recordingStatusJson(state->id.c_str());
  out += "}";
  return out;
}

std::string legacyStatusText() {
  std::shared_ptr<SessionState> state = g_sessions.findDefault();
  if (!state) {
    return "running=0 version=0 size=0x0 rect=0,0,0,0 cursor=0x0,0,0,0 blank=1 cpos=0,0";
  }
  bool running = state->running.load();
  int width = 0, height = 0, version = 0;
  int rectX = 0, rectY = 0, rectW = 0, rectH = 0;
  int cursorW = 0, cursorH = 0, cursorHotX = 0, cursorHotY = 0, cursorVersion = 0;
  int cursorX = 0, cursorY = 0;
  bool cursorBlank = true;
  {
    std::lock_guard<std::mutex> lock(state->pix);
    width = state->fbWidth;
    height = state->fbHeight;
    version = state->version;
    rectX = state->rectX;
    rectY = state->rectY;
    rectW = state->rectW;
    rectH = state->rectH;
    cursorW = state->cursorW;
    cursorH = state->cursorH;
    cursorHotX = state->cursorHotX;
    cursorHotY = state->cursorHotY;
    cursorVersion = state->cursorVersion;
    cursorBlank = state->cursorBlank;
    cursorX = state->cursorX;
    cursorY = state->cursorY;
  }
  std::string error;
  {
    std::lock_guard<std::mutex> lock(state->meta);
    error = state->error;
  }
  std::string text = "running=" + std::string(running ? "1" : "0");
  text += " version=" + std::to_string(version);
  text += " size=" + std::to_string(width) + "x" + std::to_string(height);
  text += " rect=" + std::to_string(rectX) + "," + std::to_string(rectY) + "," +
          std::to_string(rectW) + "," + std::to_string(rectH);
  text += " cursor=" + std::to_string(cursorW) + "x" + std::to_string(cursorH) + "," +
          std::to_string(cursorHotX) + "," + std::to_string(cursorHotY) + "," +
          std::to_string(cursorVersion);
  text += std::string(" blank=") + (cursorBlank ? "1" : "0");
  text += " cpos=" + std::to_string(cursorX) + "," + std::to_string(cursorY);
  if (!error.empty()) text += " error=" + error;
  return text;
}

void trimInputQueue(SessionState& state) {
  // Only repeat motion may be dropped: losing a press, a release or a wheel
  // notch would leave the remote mouse in the wrong state, and a newer motion
  // event always follows. Boundary events (mask changes) and the newest motion
  // of a run are therefore never trimmed.
  // Touch items are never trimmed either (this loop only erases PointerKind):
  // dropping a down or an up would leave the remote contact table stuck with a
  // finger pressed. The queue is drained every event-loop tick, so a backlog
  // beyond the cap is not expected; if touch trimming is ever added here it
  // must never drop a down or an up.
  if (state.inputs.size() <= kMaxQueuedInputs) return;
  for (std::deque<QueuedInput>::iterator it = state.inputs.begin();
       it != state.inputs.end(); ++it) {
    if (it->kind == QueuedInput::PointerKind && !it->boundary) {
      state.inputs.erase(it);
      return;
    }
  }
}

// closeSession() hands the thread join to this detached reaper so the NAPI
// call (and therefore the UI event thread) never waits for the session thread.
// The counter is the only state shared with a caller; polling it never blocks.
// A process that exits while a reaper is still blocked in join() is safe: the
// reaper holds only its own SessionState and this process-lifetime atomic (no
// registry lock, no static destructor), so process teardown just ends the
// thread.
std::atomic<unsigned> g_pendingCloses(0);

void reapClosedSession(std::shared_ptr<SessionState> state) {
  // getaddrinfo() cannot be cancelled, so this may take as long as the
  // resolver does. It runs on the reaper thread, never on the caller.
  if (state->thread.joinable()) state->thread.join();
  state->sock.detach();
  {
    std::lock_guard<std::mutex> lock(state->meta);
    state->connected = false;
    state->running = false;
    if (state->phase != PhaseFailed && state->phase != PhaseTrustRequired)
      state->phase = PhaseDisconnected;
  }
  // Only after the join can no thread read the stored credentials any more.
  wipeString(state->password);
  wipeString(state->username);
  wipeString(state->domain);
  g_pendingCloses.fetch_sub(1, std::memory_order_acq_rel);
}

} // namespace

// ---------------------------------------------------------------------------
// Multi-session API
// ---------------------------------------------------------------------------
// ArkTS-side diagnostic logging. On non-debug device builds ArkTS `hilog.*`
// output is not visible while native OH_LOG_Print is, so ArkTS routes its
// diagnostics through this export. Limits: tag <= 256, message <= 1024 bytes;
// a NUL cuts the string short; empty input is ignored. Logging must never throw
// into ArkTS, so everything unexpected is swallowed.
void tianguan::logLine(const std::string& tag, const std::string& message) {
  try {
    std::string safeTag = tag.substr(0, 256);
    std::string safeMessage = message.substr(0, 1024);
    const size_t tagNul = safeTag.find('\0');
    if (tagNul != std::string::npos) safeTag.resize(tagNul);
    const size_t messageNul = safeMessage.find('\0');
    if (messageNul != std::string::npos) safeMessage.resize(messageNul);
    if (safeTag.empty() || safeMessage.empty()) return;
#if defined(__MUSL__)
    OH_LOG_Print(LOG_APP, LOG_WARN, 0, safeTag.c_str(), "%{public}s",
                 safeMessage.c_str());
#else
    // Host build: no hilog, keep the same W-level line on stderr.
    std::fprintf(stderr, "W %s %s\n", safeTag.c_str(), safeMessage.c_str());
    std::fflush(stderr);
#endif
  } catch (...) {
    // Never propagate anything into ArkTS.
  }
}

std::string tianguan::createSession(const std::string& optionsJson) {
  SessionOptions options;
  std::string error;
  if (!parseSessionOptions(optionsJson, options, error))
    return "ERROR:" + (error.empty() ? std::string("invalid options") : error);
  WipeGuard passwordGuard{options.password};
  WipeGuard usernameGuard{options.username};
  WipeGuard domainGuard{options.domain};
  const std::shared_ptr<SessionState> state = launchSession(options, false, error);
  if (!state) return "ERROR:" + (error.empty() ? std::string("session failed") : error);
  return state->id;
}

std::string tianguan::closeSession(const std::string& sessionId) {
  // Remove first: no new API call can reach this session afterwards. The
  // thread join is not done here: a detached reaper owns it, so this call
  // returns even when the session thread is stuck in the uncancellable
  // getaddrinfo() (F7).
  // Release the session's recorder before the state leaves the table.
  tianguan::recordingRelease(sessionId.c_str());
  const std::shared_ptr<SessionState> state = g_sessions.take(sessionId);
  if (!state) return "INVALID_SESSION";
  state->stop = true;
  // Wake a thread blocked in read(); the connect loop checks stop between
  // short polls, and the reaper waits out anything that cannot be interrupted.
  state->sock.interrupt();
  // The backend no longer blocks on a client PIN slot; stop + the reaper below
  // are enough. The pairing code is cleared by the session-thread wrapper.
  {
    std::lock_guard<std::mutex> lock(state->input);
    state->inputs.clear();
  }
  g_pendingCloses.fetch_add(1, std::memory_order_acq_rel);
  try {
    std::thread(&reapClosedSession, state).detach();
  } catch (...) {
    // Creating the reaper thread can only fail when the process is out of
    // resources. Reap on this thread as a last resort: the close still
    // completes and keeps the lifetime rules intact, at the cost of blocking
    // in that emergency.
    reapClosedSession(state);
  }
  return "CLOSED";
}

size_t tianguan::pendingCloses() {
  return static_cast<size_t>(g_pendingCloses.load(std::memory_order_acquire));
}

std::string tianguan::listSessions() {
  const std::vector<std::pair<std::string, std::shared_ptr<SessionState> > > snapshot =
      g_sessions.snapshot();
  std::string out = "[";
  for (size_t i = 0; i < snapshot.size(); ++i) {
    if (i != 0) out += ",";
    const std::shared_ptr<SessionState>& state = snapshot[i].second;
    int phase = PhaseFailed, width = 0, height = 0;
    {
      std::lock_guard<std::mutex> lock(state->meta);
      phase = state->phase.load();
    }
    {
      std::lock_guard<std::mutex> lock(state->pix);
      width = state->fbWidth;
      height = state->fbHeight;
    }
    out += "{\"id\":\"" + jsonEscape(snapshot[i].first) + "\",\"state\":\"" +
           phaseName(phase) + "\",\"width\":" + std::to_string(width) +
           ",\"height\":" + std::to_string(height) +
           ",\"generation\":" + std::to_string(state->generation.load()) +
           ",\"profileName\":\"" + jsonEscape(state->profileName) +
           "\",\"host\":\"" + jsonEscape(state->host) +
           "\",\"port\":" + std::to_string(state->port) + "}";
  }
  return out + "]";
}

std::string tianguan::sessionStatus(const std::string& sessionId) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) {
    return "{\"id\":\"" + jsonEscape(sessionId) +
           "\",\"state\":\"failed\",\"error\":\"unknown session\","
           "\"errorCode\":\"none\",\"width\":0,\"height\":0,\"generation\":0,"
           "\"version\":0,\"cursor\":{\"w\":0,\"h\":0,\"hotX\":0,\"hotY\":0,"
           "\"blank\":true,\"version\":0},\"clipboard\":{\"version\":0},"
           "\"retryInMs\":0,\"fingerprint\":\"\",\"pixelBytes\":0,"
           "\"perf\":" + perfJson(PerfSnapshot()) +
           ",\"pf\":" + pixelFormatJson(0, 0, 0, 0, 0, false, 0, 0, 0) +
           ",\"resizeSupport\":\"unknown\"}";
  }
  return statusJson(state);
}

// Shared reconnect trigger for reconnectSession() and
// forgetTrustedFingerprint(): one connection attempt per generation. The
// caller holds the meta lock while it edits the trust anchor, so the new
// generation can never be observed with a half-updated pin. beginAttempt()
// then leaves the generation alone (it only bumps the automatic retry path).
void triggerReconnectLocked(SessionState& state) {
  state.generation++;
  state.retryInMs = 0;
  state.forceReconnect = true;
}

std::string tianguan::reconnectSession(const std::string& sessionId) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return "INVALID_SESSION";
  {
    std::lock_guard<std::mutex> lock(state->meta);
    // Contract flow: the UI showed the fingerprint reported by trust-required,
    // the user confirmed it and the UI saved it to its trust store. The only
    // trust anchor the one-argument reconnectSession() can carry is this
    // explicit reconnect, so pin the fingerprint we already observed.
    if (state->phase.load() == PhaseTrustRequired && !state->fingerprint.empty()) {
      state->expectedPin = state->fingerprint;
      state->error.clear();
      state->errorCode = "none";
    }
    triggerReconnectLocked(*state);
  }
  return "OK";
}

// Drops the session's trust anchor and reconnects through the same trigger as
// reconnectSession(). The next attempt therefore runs with no expected
// fingerprint, stops at trust-required and publishes the fingerprint the
// server presents now. This function itself trusts nothing and never touches
// the ArkTS trust store: the user still has to confirm, and the UI still saves
// the pin and calls reconnectSession() afterwards.
std::string tianguan::forgetTrustedFingerprint(const std::string& sessionId) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return "INVALID_SESSION";
  std::lock_guard<std::mutex> lock(state->meta);
  state->expectedPin.clear();
  state->fingerprint.clear();
  triggerReconnectLocked(*state);
  return "OK";
}

// Sunshine only: hide/show the host's cursor. Sunshine draws the cursor inside
// the video (latency = video latency), so the Moonlight client hides the host
// cursor and shows its own. The toggle is a Sunshine shortcut (Ctrl+Alt+Shift+N,
// src/input.cpp apply_shortcut) that flips the process-global display_cursor and
// is not delivered to the desktop. The state persists across sessions, so the
// client records it and ArkTS persists it in the connection entry.
//   * already at the requested state -> true, nothing sent (a pending request for
//     the opposite value is cancelled);
//   * request accepted -> true; the chord is sent by the backend's input thread
//     within ~2 ms (LiSend* is only safe/available there) and the recorded value
//     is updated once the send succeeds;
//   * unknown session / not Sunshine / not connected -> false, but the desired
//     state is still recorded and sent after the next connection is established.
bool tianguan::setRemoteCursorHidden(const std::string& sessionId, bool hidden,
                                    bool force) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return false;
  if (state->protocol != "sunshine") return false;
  bool connected = false;
  {
    std::lock_guard<std::mutex> lock(state->meta);
    connected = state->connected;
  }
  bool previous = false;
  bool willSend = false;
  {
    std::lock_guard<std::mutex> lock(state->input);
    previous = state->cursorHidden;
    if (!force && state->cursorHidden == hidden) {
      // The recorded host state already matches: drop a not-yet-sent request for
      // the opposite value (the host was never toggled).
      state->cursorPending = false;
      return true;
    }
    // force=true (user flipped the UI switch): the record may be inverted, so do
    // not compare — always send one toggle; the record becomes `hidden` once the
    // chord goes out (noteCursorHidden()).
    state->cursorDesiredHidden = hidden;
    state->cursorPending = true;
    willSend = true;
  }
  char line[192];
  std::snprintf(line, sizeof(line),
                "sunshine: set host cursor hidden=%d force=%d (record %d, %s)",
                hidden ? 1 : 0, force ? 1 : 0, previous ? 1 : 0,
                willSend ? (connected ? "chord queued" : "queued until connected")
                         : "no send");
  emitDiagInfo(line);
  return connected;
}

// 会话级「音频禁止」开关（Sunshine / RDP）。标记跨重连/换代保留（beginAttempt()
// 刻意不复位它），不持久化，也不是 createSession() 的 option。NAPI 线程只翻转
// 共享原子量；后端在 sink 创建时读一次初值，并在每个音频包里比较、切换静音。
bool tianguan::setAudioMuted(const std::string& sessionId, bool muted) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return false;
  if (state->protocol != "sunshine" && state->protocol != "rdp") return false;
  state->audioMuted->store(muted);
  char line[160];
  std::snprintf(line, sizeof(line), "session: audio muted=%d (protocol %s)",
                muted ? 1 : 0, state->protocol.c_str());
  emitDiagInfo(line);
  return true;
}

// Gamepad passthrough (Sunshine only). The NAPI thread calls common-c's input API
// directly (it is thread-safe and internally queued); the backend does the arrival
// bookkeeping and dedupes identical states. Values are clamped here: triggers
// 0..255, sticks -32768..32767.
bool tianguan::sendGamepadState(const std::string& sessionId, uint32_t buttons,
                                int leftTrigger, int rightTrigger, int leftStickX,
                                int leftStickY, int rightStickX, int rightStickY) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return false;
  if (state->protocol != "sunshine") return false;
  {
    std::lock_guard<std::mutex> lock(state->meta);
    if (!state->connected) return false;
  }
  const uint8_t lt = static_cast<uint8_t>(std::max(0, std::min(255, leftTrigger)));
  const uint8_t rt = static_cast<uint8_t>(std::max(0, std::min(255, rightTrigger)));
  return tianguan::sunshineSendGamepad(buttons, lt, rt, leftStickX, leftStickY,
                                       rightStickX, rightStickY);
}

bool tianguan::releaseGamepad(const std::string& sessionId) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return false;
  if (state->protocol != "sunshine") return false;
  {
    std::lock_guard<std::mutex> lock(state->meta);
    if (!state->connected) return false;
  }
  return tianguan::sunshineReleaseGamepad();
}

bool tianguan::releaseGamepadButtons(const std::string& sessionId) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return false;
  if (state->protocol != "sunshine") return false;
  {
    std::lock_guard<std::mutex> lock(state->meta);
    if (!state->connected) return false;
  }
  return tianguan::sunshineReleaseGamepadButtons();
}

// Times one takeFrame() call (including calls that return NONE). Declared
// before the pixel lock_guard so its destructor runs after that lock is
// released.
struct TakeFrameTimer {
  explicit TakeFrameTimer(SessionState& state)
      : state(state), start(std::chrono::steady_clock::now()), delivered(false) {}
  ~TakeFrameTimer() {
    state.perf.noteTakeFrame(microsSince(start), delivered);
  }
  void markDelivered() { delivered = true; }
  SessionState& state;
  std::chrono::steady_clock::time_point start;
  bool delivered;
};

// Core of both takeFrame() (JSON, ArkTS) and takeFrameStruct() (struct, the
// native GL renderer): one delivery implementation, one baseline. The timer
// covers every call, including the ones that return NONE.
tianguan::FrameGrabStatus tianguan::takeFrameStruct(const std::string& sessionId, void* dst,
                                                    size_t capacity, int afterVersion,
                                                    bool forceFull, FrameGrab& out,
                                                    FrameGrabTiming* timing) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return FrameGrabInvalidSession;
  TakeFrameTimer perfTimer(*state);
  const std::chrono::steady_clock::time_point lockWaitStart =
      std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lock(state->pix);
  if (timing != nullptr) {
    timing->lockWaitUs = static_cast<long long>(microsSince(lockWaitStart));
    timing->copyUs = 0;
  }
  const int width = state->fbWidth;
  const int height = state->fbHeight;
  const int current = state->version;
  out.fbWidth = width;
  out.fbHeight = height;
  out.generation = state->frameGeneration;
  // 交付的像素属于哪一帧提交：取帧方（渲染线程）用它算 lag。0 表示该镜像没有
  // 提交时间戳（VNC/RDP），此时不统计 lag。
  out.commitTimeUs = static_cast<long long>(state->commitTimeUs);
  if (width <= 0 || height <= 0 || current <= 0) return FrameGrabNone;
  // NONE means "the caller already has the newest version".
  if (!forceFull && afterVersion == current) return FrameGrabNone;
  // A mirror produced by a superseded connection is never handed out: the
  // session thread may still be tearing the old connection down.
  if (state->frameGeneration != state->generation.load()) return FrameGrabNone;
  // The only safe partial handoff is from a known baseline: afterVersion must
  // be the version this session actually delivered last, on the current mirror
  // geometry. Anything else (missed handoff, reconnect, resize, first call)
  // needs the whole mirror.
  const bool baselineKnown =
      afterVersion == state->takenVersion && state->pixEpoch == state->takenEpoch;
  bool full = forceFull || !baselineKnown;
  if (!full && current - afterVersion > kFrameVersionGapFull) full = true;
  if (full) {
    // Without at least one complete frame applied, the mirror can still have
    // unfilled areas; a full copy would show black. Ask the caller to retry.
    if (!state->mirrorComplete) return FrameGrabNone;
    const size_t need = static_cast<size_t>(width) * height * 4;
    if (state->full.size() < need) return FrameGrabNone;
    if (dst == nullptr || capacity < need) return FrameGrabTooSmall;
    const std::chrono::steady_clock::time_point copyStart =
        std::chrono::steady_clock::now();
    std::memcpy(dst, state->full.data(), need);
    if (timing != nullptr) timing->copyUs = static_cast<long long>(microsSince(copyStart));
    state->takenVersion = current;
    state->takenEpoch = state->pixEpoch;
    state->pendAny = false;
    perfTimer.markDelivered();
    out.delivered = true;
    out.full = true;
    out.x = 0;
    out.y = 0;
    out.w = width;
    out.h = height;
    out.version = current;
    out.generation = state->frameGeneration;
    return FrameGrabDelivered;
  }
  // Partial handoff: the delivery layer is the union of every committed change
  // since the last successful handoff, so it covers afterVersion+1..current.
  if (!state->pendAny) return FrameGrabNone;
  int x = std::max(0, state->pendX0);
  int y = std::max(0, state->pendY0);
  int x1 = std::min(width, state->pendX1);
  int y1 = std::min(height, state->pendY1);
  if (x1 <= x || y1 <= y) return FrameGrabNone;
  const int w = x1 - x;
  const int h = y1 - y;
  const size_t need = static_cast<size_t>(w) * h * 4;
  if (dst == nullptr || capacity < need) return FrameGrabTooSmall;
  // Copy the union straight out of the full BGRA mirror (row by row, because
  // the mirror stride is the whole screen).
  const std::chrono::steady_clock::time_point copyStart =
      std::chrono::steady_clock::now();
  uint8_t* outPtr = static_cast<uint8_t*>(dst);
  for (int row = 0; row < h; ++row) {
    std::memcpy(outPtr + static_cast<size_t>(row) * w * 4,
                state->full.data() +
                    (static_cast<size_t>(y + row) * width + x) * 4,
                static_cast<size_t>(w) * 4);
  }
  if (timing != nullptr) timing->copyUs = static_cast<long long>(microsSince(copyStart));
  // Only a successful copy consumes the delivery layer and moves the baseline.
  state->takenVersion = current;
  state->takenEpoch = state->pixEpoch;
  state->pendAny = false;
  perfTimer.markDelivered();
  out.delivered = true;
  out.full = (x == 0 && y == 0 && w == width && h == height);
  out.x = x;
  out.y = y;
  out.w = w;
  out.h = h;
  out.version = current;
  out.generation = state->frameGeneration;
  return FrameGrabDelivered;
}

std::string tianguan::takeFrame(const std::string& sessionId, void* dst,
                                size_t capacity, int afterVersion, bool forceFull) {
  FrameGrab grab;
  const FrameGrabStatus status =
      takeFrameStruct(sessionId, dst, capacity, afterVersion, forceFull, grab);
  switch (status) {
    case FrameGrabInvalidSession:
      return "INVALID_SESSION";
    case FrameGrabNone:
      return "NONE";
    case FrameGrabTooSmall:
      return "ERROR:BUFFER_TOO_SMALL";
    case FrameGrabDelivered:
      break;
  }
  return "{\"x\":" + std::to_string(grab.x) + ",\"y\":" + std::to_string(grab.y) +
         ",\"w\":" + std::to_string(grab.w) + ",\"h\":" + std::to_string(grab.h) +
         ",\"version\":" + std::to_string(grab.version) +
         ",\"generation\":" + std::to_string(grab.generation) +
         ",\"full\":" + (grab.full ? "true" : "false") + "}";
}

size_t tianguan::copyCursorFor(const std::string& sessionId, void* dst, size_t capacity) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return 0;
  std::lock_guard<std::mutex> lock(state->pix);
  const size_t n = std::min(capacity, state->cursor.size());
  if (n > 0 && dst != nullptr) std::memcpy(dst, state->cursor.data(), n);
  return n;
}

std::string tianguan::sendPointer(const std::string& sessionId, int x, int y, int mask) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return "INVALID_SESSION";
  {
    std::lock_guard<std::mutex> lock(state->meta);
    if (!state->connected) return "NOT_CONNECTED";
  }
  std::lock_guard<std::mutex> lock(state->input);
  // Coalesce pointer motion like noVNC does: only the newest position matters,
  // and queuing every move made the remote pointer lag behind the real one.
  // "Motion" is any pointer event without wheel bits (8/16), including a drag
  // move that carries the held-button mask. Only the very tail may be merged,
  // and only when it is itself motion with the SAME mask: a key/clipboard item
  // in between would otherwise be reordered, and a press/release boundary must
  // keep its own coordinates.
  const bool wheel = (mask & 0x18) != 0;
  const bool canMerge = !wheel && !state->inputs.empty() &&
      state->inputs.back().kind == QueuedInput::PointerKind &&
      state->inputs.back().c == mask && !state->inputs.back().boundary;
  if (canMerge) {
    // Only same-mask motion is merged (never a press/release/wheel boundary); the
    // timestamp moves with the newest position so the latency sample measures the
    // age of the information actually sent.
    state->inputs.back().a = x;
    state->inputs.back().b = y;
    state->inputs.back().queuedAtUs = inputNowUs();
    return "COALESCED";
  }
  // Boundary = the button/wheel state differs from the last pointer event that
  // is still queued, or from the state already sent when the queue holds no
  // pointer event. An empty queue plus a held button therefore classifies the
  // next same-mask move as motion, while a release (mask back to 0) stays a
  // boundary. A stale pointerMask can only add an extra boundary, never merge
  // one away, so the advisory read is safe.
  int lastMask = state->pointerMask.load(std::memory_order_relaxed);
  for (size_t i = state->inputs.size(); i > 0; --i) {
    const QueuedInput& item = state->inputs[i - 1];
    if (item.kind == QueuedInput::PointerKind) {
      lastMask = item.c;
      break;
    }
  }
  QueuedInput item;
  item.kind = QueuedInput::PointerKind;
  item.a = x;
  item.b = y;
  item.c = mask;
  item.queuedAtUs = inputNowUs();
  item.boundary = wheel || mask != lastMask;
  state->inputs.push_back(item);
  trimInputQueue(*state);
  return "QUEUED";
}

// Queue one RDPEI touch event (RDP touch-screen mode). phase 0 = down, 1 = move,
// 2 = up, 3 = cancel (RDPEI UP|CANCELED; used when a local gesture takes the
// touch over, so the remote never reads a Down+Up click).
std::string tianguan::sendTouch(const std::string& sessionId, int phase, int id,
                                int x, int y) {
  if (phase < 0 || phase > 3) return "FAIL touch: invalid phase";
  // id is the RDPEI externalId, only the label FreeRDP stores next to its own
  // contact slot: 0 is a legal label (the slot index, not this id, is the wire
  // contactId). 0..254 keeps the range the ArkTS side maps into.
  if (id < 0 || id > 254) return "FAIL touch: invalid id";
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return "INVALID_SESSION";
  // Only the RDP backend has a touch channel; VNC and Sunshine have nothing to
  // send it on, so say so instead of queueing an item nobody drains.
  if (state->protocol != "rdp") return "UNSUPPORTED";
  {
    std::lock_guard<std::mutex> lock(state->meta);
    if (!state->connected) return "NOT_CONNECTED";
  }
  // The channel is a dynamic channel opened after the session connected, and it
  // is re-opened when the connection is rebuilt. Until its interface is
  // captured the session thread can only drop the event, so report that instead
  // and let the page fall back to the mouse-style touch path.
  if (!state->touchChannelReady.load()) return "NOT_READY";
  std::lock_guard<std::mutex> lock(state->input);
  // Only a move may merge, and only with the immediately preceding move of the
  // SAME finger (a down/up on either side is a boundary). A move of finger A
  // must not swallow a move of finger B.
  if (phase == 1 && !state->inputs.empty()) {
    QueuedInput& back = state->inputs.back();
    if (back.kind == QueuedInput::TouchKind && (back.a & 0xF) == 1 &&
        (back.a >> 4) == id) {
      back.b = x;
      back.c = y;
      back.queuedAtUs = inputNowUs();
      return "COALESCED";
    }
  }
  QueuedInput item;
  item.kind = QueuedInput::TouchKind;
  // a = (id << 4) | phase; b/c carry x/y for this kind.
  item.a = (id << 4) | phase;
  item.b = x;
  item.c = y;
  item.queuedAtUs = inputNowUs();
  // boundary only means "pointer mask change"; touch items are protected from
  // trim by their kind instead.
  item.boundary = false;
  state->inputs.push_back(item);
  // Touch items are never trimmed (see trimInputQueue()): dropping a down or an
  // up would leave the remote contact table wrong.
  trimInputQueue(*state);
  return "QUEUED";
}

std::string tianguan::sendKey(const std::string& sessionId, int keysym, int pressed) {
  if (keysym <= 0 || keysym > 0x10ffff) return "FAIL key: invalid keysym";
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return "INVALID_SESSION";
  {
    std::lock_guard<std::mutex> lock(state->meta);
    if (!state->connected) return "NOT_CONNECTED";
  }
  std::lock_guard<std::mutex> lock(state->input);
  QueuedInput item;
  item.kind = QueuedInput::KeyKind;
  item.a = keysym;
  item.b = pressed;
  item.c = 0;
  item.queuedAtUs = inputNowUs();
  item.boundary = false;
  state->inputs.push_back(item);
  return "QUEUED";
}

std::string tianguan::sendText(const std::string& sessionId, const std::string& text) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return "INVALID_SESSION";
  {
    std::lock_guard<std::mutex> lock(state->meta);
    if (!state->connected) return "NOT_CONNECTED";
  }
  // NUL has no key representation and would truncate C-string based protocol
  // paths, so drop it before validating and queueing. The text itself is never
  // logged (it may be a password); only byte / code point counts may be.
  std::string filtered;
  filtered.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i)
    if (text[i] != '\0') filtered.push_back(text[i]);
  if (filtered.empty()) return "FAIL text: empty";
  if (filtered.size() > kTextInputLimit) return "FAIL text: too large";
  std::vector<uint32_t> codePoints;
  if (!tianguan::utf8ToCodePoints(filtered, codePoints))
    return "FAIL text: invalid utf-8";
  std::lock_guard<std::mutex> lock(state->input);
  QueuedInput item;
  item.kind = QueuedInput::TextKind;
  item.a = static_cast<int>(codePoints.size());
  item.b = 0;
  item.c = 0;
  item.queuedAtUs = inputNowUs();
  item.boundary = false;
  item.text = filtered;
  state->inputs.push_back(item);
  return "QUEUED";
}

std::string tianguan::syncRemoteLockState(const std::string& sessionId,
                                          bool capsLock, bool numLock) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return "INVALID_SESSION";
  // The VNC protocol has no lock-state PDU; the RFB client already types the
  // keysym the page sends, so there is nothing to synchronise.
  if (state->protocol != "rdp") return "OK";
  // Keep only the newest absolute state. The session thread consumes it and
  // sends the Sync PDU; a call made while disconnected is sent after the next
  // connection reaches its event loop.
  std::lock_guard<std::mutex> lock(state->input);
  state->lockSyncPending = true;
  state->lockCapsLock = capsLock;
  state->lockNumLock = numLock;
  return "OK";
}

std::string tianguan::releaseSessionInput(const std::string& sessionId) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return "INVALID_SESSION";
  // Drop queued pointer/key/text input and flag the release. Queued clipboard text
  // is kept: it is independent of releasing buttons and was already reported to
  // the caller as delivered, so clearing it would lose that text with no retry.
  // The session thread knows which keys it actually pressed, so it can
  // synthesize the matching releases.
  std::lock_guard<std::mutex> lock(state->input);
  for (std::deque<QueuedInput>::iterator it = state->inputs.begin();
       it != state->inputs.end();) {
    if (tianguan::keepQueuedInputOnRelease(static_cast<int>(it->kind))) {
      ++it;
    } else {
      it = state->inputs.erase(it);
    }
  }
  state->releaseEpoch++;
  return "OK";
}

std::string tianguan::setClipboard(const std::string& sessionId, const std::string& text) {
  if (text.size() > kClipboardLimit) return "ERROR:TOO_LARGE";
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return "INVALID_SESSION";
  {
    std::lock_guard<std::mutex> lock(state->meta);
    if (!state->connected) return "NOT_CONNECTED";
  }
  std::string filtered;
  filtered.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i)
    if (text[i] != '\0') filtered.push_back(text[i]);
  QueuedInput item;
  item.kind = QueuedInput::ClipboardKind;
  item.a = 0;
  item.b = 0;
  item.c = 0;
  item.queuedAtUs = inputNowUs();
  item.boundary = false;
  item.text = filtered;
  std::lock_guard<std::mutex> lock(state->input);
  state->inputs.push_back(item);
  // Keep at most kMaxQueuedClipboards texts: a newer copy supersedes an older
  // one that has not been sent yet, and this also bounds what drainSessionInput
  // can put back while the connection is not writable.
  trimQueuedClipboardItemsLocked(*state);
  return "QUEUED";
}

std::string tianguan::takeClipboard(const std::string& sessionId) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return "";
  std::lock_guard<std::mutex> lock(state->clip);
  std::string text;
  text.swap(state->clipText);
  state->clipTruncated = false;
  return text;
}

// ---------------------------------------------------------------------------
// Legacy single-session wrappers: they all resolve the default session so the
// existing ArkTS pages keep compiling and working until they move to the
// explicit-session API.
// ---------------------------------------------------------------------------
std::string tianguan::requestFullFrame(const std::string& sessionId) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return "INVALID_SESSION";
  {
    std::lock_guard<std::mutex> lock(state->pix);
    state->wantFull = true;
  }
  state->needFullRequest = true;
  return "OK";
}

bool tianguan::requestDesktopSize(const std::string& sessionId, int width,
                                  int height) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return false;
  bool rdp = false;
  bool sunshine = false;
  {
    std::lock_guard<std::mutex> lock(state->meta);
    // The PDU/write must happen on the session thread; require a live
    // connection so a queued request can actually reach it.
    sunshine = state->protocol == "sunshine";
    if (!sunshine) {
      if (!state->connected) return false;
      if (state->protocol != "vnc" && state->protocol != "rdp") return false;
      rdp = state->protocol == "rdp";
    }
  }
  if (sunshine) {
    // Sunshine: the size goes through a full stop + relaunch, so the backend
    // consumes it from the session thread every 200 ms. Validation: even sides,
    // 16..7680, and at most a 4:1 aspect ratio in either direction.
    if (width < 16 || height < 16 || width > 7680 || height > 7680) return false;
    if ((width & 1) != 0 || (height & 1) != 0) return false;
    if (width > height * 4 || height > width * 4) return false;
    bool resizing = false;
    {
      std::lock_guard<std::mutex> lock(state->desk);
      resizing = state->desktopAwaiting;
    }
    {
      // A request may arrive while the previous one is being processed: it only
      // overwrites the pending slot (the newest size wins), so accepting it
      // needs a live connection OR an in-flight resize.
      std::lock_guard<std::mutex> lock(state->meta);
      if (!state->connected && !resizing) return false;
    }
    std::lock_guard<std::mutex> lock(state->desk);
    state->desktopWidth = width;
    state->desktopHeight = height;
    state->desktopPending = true;
    return true;
  }
  // RDP (MS-RDPEDISP / DISPLAY_CONTROL): Width and Height are 200..8192; the
  // session mirror keeps the same 4096 cap as VNC. VNC itself has no lower
  // bound beyond 1. Refuse instead of writing an invalid monitor layout.
  const int minSide = rdp ? 200 : 1;
  if (width < minSide || height < minSide || width > 4096 || height > 4096)
    return false;
  std::lock_guard<std::mutex> lock(state->desk);
  // Coalesce at the source: only the newest size matters while the previous
  // request is still unsent, and the session thread sends at most one at a
  // time (desktopAwaiting), so two resize PDUs never overlap.
  state->desktopWidth = width;
  state->desktopHeight = height;
  state->desktopPending = true;
  return true;
}

// Sunshine only: pause the stream because the application moved to the
// background. Accepted only for a connected session that is not already paused
// or resuming; the session thread then stops the media WITHOUT /cancel and
// keeps the session connected until resumeSunshineStream().
bool tianguan::pauseSunshineStream(const std::string& sessionId) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return false;
  // Lock order meta -> desk, the same order beginAttempt/statusJson use.
  std::lock_guard<std::mutex> metaLock(state->meta);
  if (state->protocol != "sunshine") return false;
  std::lock_guard<std::mutex> deskLock(state->desk);
  // Record the LATEST application intent regardless of the current phase: a
  // connecting/reconnecting session must remember that it has to pause as soon
  // as it would otherwise start a stream (the session thread re-checks this at
  // the attempt gate and again right after connecting).
  state->appInBackground = true;
  // Only a live, currently running stream accepts a pause request. While paused
  // or while a resume is queued there is nothing new to queue (a queued resume
  // will be discarded by the session thread when it sees appInBackground).
  if (!state->connected) return false;
  if (state->pausePending || state->streamPaused || state->resumePending)
    return false;
  state->pausePending = true;
  // Published immediately: the UI needs to know a resume will be required even
  // if the user returns before the next status poll.
  state->streamPaused = true;
  return true;
}

// Sunshine only: resume a paused stream. The session thread performs the actual
// /resume (falling back to cancel + launch); the status leaves streamPaused as
// soon as that request is taken (accepted == pause queued, resume not yet taken).
bool tianguan::resumeSunshineStream(const std::string& sessionId,
                                    bool windowVisible) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return false;
  std::lock_guard<std::mutex> metaLock(state->meta);
  if (state->protocol != "sunshine") return false;
  std::lock_guard<std::mutex> deskLock(state->desk);
  // The latest intent wins even when the session is not paused (this also
  // cancels a pending attempt deferral): never leaves a stale "background".
  // This must happen regardless of windowVisible, otherwise a connecting
  // session with no window would stay blocked at the background gate.
  state->appInBackground = false;
  // A resume without a visible window must not start a stream: the native
  // renderer would fall back to Buffer mode with no surface. Keep the session
  // paused; when the user opens the window the page resumes it with a surface.
  if (!windowVisible) return false;
  // Only one request at a time: a duplicate foreground callback while the
  // first resume is still queued is a no-op.
  if (!state->streamPaused || state->resumePending) return false;
  state->resumePending = true;
  return true;
}

// Sunshine only: answer the confirm-required question (contract). Synchronous:
// true means the answer was accepted (the session thread will consume it exactly
// once), false means there is nothing to answer — unknown session, not Sunshine,
// or the phase is not confirm-required (already answered / timed out / left).
// allow=false ends the attempt in disconnected/cancelled without /cancel; the
// backend treats the published 30 s timeout the same way.
bool tianguan::resolveSunshineConfirm(const std::string& sessionId, bool allow) {
  const std::shared_ptr<SessionState> state = g_sessions.find(sessionId);
  if (!state) return false;
  // Same short meta-only critical section as the other Sunshine NAPI helpers.
  std::lock_guard<std::mutex> lock(state->meta);
  if (state->protocol != "sunshine") return false;
  if (state->stop.load()) return false;
  if (state->phase.load() != PhaseConfirmRequired) return false;
  state->confirmAnswer = allow ? 1 : -1;
  return true;
}

std::string tianguan::startSession(const std::string& dataDir) {
  if (g_sessions.findDefault()) return "ALREADY_RUNNING";
  std::string dir = dataDir;
  while (!dir.empty() && dir.back() == '/') dir.pop_back();
  std::string json;
  try {
    json = readSmallFile(dir + "/vnc-test.json", 4096, false);
  } catch (...) {
    return "FAIL session: no vnc-test.json";
  }
  SessionOptions options;
  try {
    options.host = jsonValue(json, "host");
    const std::string portText = jsonValue(json, "port");
    size_t used = 0;
    options.port = std::stoi(portText, &used);
    if (used != portText.size() || options.port < 1 || options.port > 65535)
      throw std::runtime_error("invalid port in vnc-test.json");
    if (json.find("\"expectedFingerprint\"") != std::string::npos)
      options.expectedPin = jsonValue(json, "expectedFingerprint");
    if (json.find("\"security\"") != std::string::npos) {
      const std::string requested = jsonValue(json, "security");
      if (!requested.empty()) options.securityTypes = requested;
    }
  } catch (const std::exception& error) {
    return std::string("FAIL session: ") + error.what();
  }
  try {
    options.password = readPasswordFile(dir + "/vnc-test.pass");
  } catch (...) {
    return "FAIL session: no vnc-test.pass";
  }
  WipeGuard passwordGuard{options.password};
  options.name = "default";
  std::string error;
  const std::shared_ptr<SessionState> state = launchSession(options, true, error);
  if (!state) {
    if (error == "already running") return "ALREADY_RUNNING";
    return std::string("FAIL session: ") + error;
  }
  return "STARTED";
}

std::string tianguan::stopSession() {
  const std::shared_ptr<SessionState> state = g_sessions.findDefault();
  if (state) closeSession(state->id);
  return "STOPPED";
}

std::string tianguan::sessionStatus() {
  return legacyStatusText();
}

std::string tianguan::sendPointer(int x, int y, int mask, bool) {
  const std::shared_ptr<SessionState> state = g_sessions.findDefault();
  if (!state) return "NOT_CONNECTED";
  return sendPointer(state->id, x, y, mask);
}

std::string tianguan::sendKey(int keysym, int pressed, bool) {
  const std::shared_ptr<SessionState> state = g_sessions.findDefault();
  if (!state) return "NOT_CONNECTED";
  return sendKey(state->id, keysym, pressed);
}

std::string tianguan::requestFullFrame() {
  const std::shared_ptr<SessionState> state = g_sessions.findDefault();
  if (state) requestFullFrame(state->id);
  return "OK";
}

size_t tianguan::copyRegion(void* dst, size_t capacity) {
  const std::shared_ptr<SessionState> state = g_sessions.findDefault();
  if (!state) return 0;
  std::lock_guard<std::mutex> lock(state->pix);
  const size_t n = std::min(capacity, state->region.size());
  if (n > 0 && dst != nullptr) std::memcpy(dst, state->region.data(), n);
  return n;
}

size_t tianguan::copyCursor(void* dst, size_t capacity) {
  const std::shared_ptr<SessionState> state = g_sessions.findDefault();
  if (!state) return 0;
  std::lock_guard<std::mutex> lock(state->pix);
  const size_t n = std::min(capacity, state->cursor.size());
  if (n > 0 && dst != nullptr) std::memcpy(dst, state->cursor.data(), n);
  return n;
}

std::string tianguan::takeRegion(void* dst, size_t capacity) {
  const std::shared_ptr<SessionState> state = g_sessions.findDefault();
  if (!state) return "NONE";
  std::lock_guard<std::mutex> lock(state->pix);
  const int current = state->version;
  if (current == state->takenVersion) return "NONE";
  const size_t need = state->region.size();
  if (need == 0 || dst == nullptr || need > capacity) return "NONE";
  std::memcpy(dst, state->region.data(), need);
  state->takenVersion = current;
  state->takenEpoch = state->pixEpoch;
  // Legacy path: takeFrame() owns the delivery union; do not consume it here.
  return std::to_string(state->rectX) + "," + std::to_string(state->rectY) + "," +
         std::to_string(state->rectW) + "," + std::to_string(state->rectH);
}
