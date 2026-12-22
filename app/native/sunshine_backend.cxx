// SPDX-License-Identifier: GPL-3.0-or-later
//
// Sunshine / Moonlight 会话后端（只在 OHOS 目标里编译，TIANGUAN_WITH_SUNSHINE）。
//
// 一次连接尝试（每个 generation 一个，结构对齐 rdp_backend.cxx）：
//
//   beginAttempt -> connecting -> load_or_create_identity(state_dir)
//     -> NvHttpClient(http_port=会话端口, https_port=端口-5 仅作明文缺失时的回退)
//     -> get_server_info()：明文 HttpsPort 优先；该 host 无 pin / 主机撤销本机 /
//        主机证书变化 -> 自动恢复：删除本地 pin、为该 host 轮换客户端证书、
//        生成并展示 4 位配对码 -> /pair（用户到主机网页输入同码）；每次自动换码
//        重试都再换一张证书，主机上上次失败留下的记录属于旧证书。
//        pair_status==1 但本地没有 pin -> 视为未配对（不信任主机的自述）
//     -> get_app_list()：按标题匹配 -> /launch（mode=WxHxFPS，拿 rikey/rikeyid）
//     -> LiStartConnection()（视频/音频/连接回调 + 输入线程）
//     -> 连上 -> 等终止/停止/换代 -> LiStopConnection -> 退避重连
//   stop 时：看门狗线程在启动阶段用 LiInterruptConnection() 打断阻塞的握手，
//   会话线程在连接建立后 10ms 内自己发现停止并 LiStopConnection()。手动重连
//   （换代）同样由看门狗中断握手：LiStartConnection 返回后复核 generation，
//   丢弃旧代结果并按换代进入下一次尝试。
//
// 为什么停止路径不是「另一个线程调 LiStopConnection()」：common-c 明确写着
// LiStopConnection()/LiStartConnection() 都不是线程安全的（它们共用全局 stage 和
// 流对象），文档给出的唯一跨线程中止手段是 LiInterruptConnection()。因此看门狗只
// 调 LiInterruptConnection()，LiStopConnection() 始终由持有串流的那条线程调用；
// 这样也避免了两个线程同时拆 enet/RTSP 状态。
//
// 线程清单：
//   * 会话线程：runSunshineSession() 及其 runMediaStream()（HTTP 控制面 + common-c
//     启停 + 连接期间的等待循环），宿主 setPhase/resizeFrame 在这里调用；
//   * 看门狗线程：只在 LiStartConnection() 期间存在，50ms 检查一次 stop 与
//     generation（换代同样中断握手）；
//   * 输入线程：连上后存在，10ms 节拍 host.drainInput() -> LiSend*()；
//   * common-c 回调线程：视频/音频解码线程 + 终止通知的 detached 线程。视频 setup 会
//     调 host.resizeFrame()，其余回调只写本文件的进程级状态。
// 宿主函数都只做「取会话锁 + 短拷贝」，任何线程调用都不会长阻塞，见
// diagnostics.cxx 适配层的注释。
//
// 进程级单例：moonlight-common-c 的回调没有 context 指针，且整库是进程级状态。
// 因此本文件同一时刻只允许一个串流（g_streamMutex），回调通过 g_media 读写当前
// 尝试；g_media 是进程生命周期对象，迟到的终止通知不会踩到已释放的栈对象。
#include "sunshine_backend.h"

#include <Limelight.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <multimedia/player_framework/native_avcapability.h>
#include <multimedia/player_framework/native_avcodec_base.h>

#if defined(__MUSL__)
#include <hilog/log.h>
#endif

#include "render.h"
#include "sunshine/nv_http.h"
#include "sunshine_audio.h"
#include "sunshine_video.h"

namespace tianguan {
namespace {

// 与 rdp_backend.cxx 相同的日志策略：一次性/错误信息走 WARN，周期统计走 DEBUG。
// 任何日志都不打印 PIN、rikey、私钥或剪贴板内容。
void logWarn(const std::string& line) {
#if defined(__MUSL__)
  OH_LOG_Print(LOG_APP, LOG_WARN, 0, "TianguanDiag", "%{public}s", line.c_str());
#else
  std::fprintf(stderr, "W TianguanDiag %s\n", line.c_str());
  std::fflush(stderr);
#endif
}

void logDebug(const std::string& line) {
#if defined(__MUSL__)
  OH_LOG_Print(LOG_APP, LOG_DEBUG, 0, "TianguanDiag", "%{public}s", line.c_str());
#else
  std::fprintf(stderr, "D TianguanDiag %s\n", line.c_str());
  std::fflush(stderr);
#endif
}

// common-c 里少数「已经在掉帧/积压」的提示（单帧耗时超过 10 ms、队列满）默认
// 只是 DEBUG，按默认日志级别看不到；把它们升成 WARN，但每秒最多一条，避免长
// 会话里刷屏。其余消息保持原来的 DEBUG。
std::mutex g_moonlightWarnMutex;
unsigned long long g_moonlightWarnLastMs = 0;

std::string formatText(const char* format, ...) {
  char buffer[512];
  va_list args;
  va_start(args, format);
  std::vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  return std::string(buffer);
}

void wipeString(std::string& value) {
  if (value.empty()) return;
  volatile char* data = &value[0];
  for (size_t i = 0; i < value.size(); ++i) data[i] = 0;
  value.clear();
}

// 单调时钟毫秒：只用于计算「多久没有非黑帧 / 多久没有帧」这类时长，不受系统
// 时间调整影响。与 VNC/RDP 的时长统计同一口径。
unsigned long long monotonicMillis() {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return static_cast<unsigned long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

// 墙钟时间（真机日志对照用）：HH:MM:SS.mmm。
std::string wallClockText() {
  struct timespec now;
  ::clock_gettime(CLOCK_REALTIME, &now);
  struct tm local;
  ::localtime_r(&now.tv_sec, &local);
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%02d:%02d:%02d.%03d", local.tm_hour,
                local.tm_min, local.tm_sec,
                static_cast<int>(now.tv_nsec / 1000000));
  return std::string(buffer);
}

const char* phaseLabel(int phase) {
  switch (phase) {
    case SunshinePhaseConnecting: return "connecting";
    case SunshinePhaseConnected: return "connected";
    case SunshinePhaseDisconnected: return "disconnected";
    case SunshinePhaseFailed: return "failed";
    case SunshinePhaseTrustRequired: return "trust-required";
    case SunshinePhaseReconnecting: return "reconnecting";
    case SunshinePhasePairingRequired: return "pairing-required";
    case SunshinePhaseConfirmRequired: return "confirm-required";
    default: return "(none)";
  }
}

// 上一次上报的阶段，只用于「每次 phase 变化都打一条 W 级日志」。
std::atomic<int> g_lastPhase(-1);

void logPhaseTransition(int phase, const std::string& error, const char* errorCode,
                        int retryInMs) {
  const int previous = g_lastPhase.exchange(phase);
  if (previous == phase) return;
  logWarn(formatText("sunshine phase %s -> %s at %s (retryInMs=%d, errorCode=%s)%s%s",
                     phaseLabel(previous), phaseLabel(phase),
                     wallClockText().c_str(), retryInMs,
                     errorCode != nullptr ? errorCode : "none",
                     error.empty() ? "" : ", error: ", error.c_str()));
}

// 所有阶段上报都走这里：先 W 级记一条带时间的转换日志，再写宿主状态。
// （真机上 D 级不可见，没有这条日志就无法把 UI 显示时间和终止/重连时刻对上。）
void setHostPhase(const SunshineHost& host, int phase, const std::string& error,
                  const char* errorCode, int retryInMs) {
  logPhaseTransition(phase, error, errorCode, retryInMs);
  host.setPhase(host.user, phase, error.c_str(), errorCode, retryInMs);
}

// 服务端消息可能带换行；状态 JSON 的 error 必须是单行（与 VNC/RDP 路径一致）。
std::string sanitizeLine(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i)
    out.push_back((text[i] == '\n' || text[i] == '\r') ? ' ' : text[i]);
  return out;
}

// ---------------------------------------------------------------------------
// keysym -> Win32 虚拟键码
//
// ArkTS 侧发来的是 X11 keysym（与 VNC/RDP 路径完全一致）。Moonlight 的
// LiSendKeyboardEvent() 收的是 Win32 VK，所以这里只做一次纯映射；大小写与
// Shift 后的符号都落到「US 布局上同一个物理键」，由 UI 单独发送的 Shift 键决定
// 最终字符（和 rdp_backend.cxx 的 scancode 表同一策略）。
// ---------------------------------------------------------------------------
enum {
  VK_BACK = 0x08,
  VK_TAB = 0x09,
  VK_CLEAR = 0x0C,
  VK_RETURN = 0x0D,
  VK_PAUSE = 0x13,
  VK_CAPITAL = 0x14,
  VK_ESCAPE = 0x1B,
  VK_SPACE = 0x20,
  VK_PRIOR = 0x21,
  VK_NEXT = 0x22,
  VK_END = 0x23,
  VK_HOME = 0x24,
  VK_LEFT = 0x25,
  VK_UP = 0x26,
  VK_RIGHT = 0x27,
  VK_DOWN = 0x28,
  VK_SNAPSHOT = 0x2C,
  VK_INSERT = 0x2D,
  VK_DELETE = 0x2E,
  VK_LWIN = 0x5B,
  VK_RWIN = 0x5C,
  VK_APPS = 0x5D,
  VK_NUMPAD0 = 0x60,
  VK_NUMPAD9 = 0x69,
  VK_MULTIPLY = 0x6A,
  VK_ADD = 0x6B,
  VK_SEPARATOR = 0x6C,
  VK_SUBTRACT = 0x6D,
  VK_DECIMAL = 0x6E,
  VK_DIVIDE = 0x6F,
  VK_F1 = 0x70,
  VK_F24 = 0x87,
  VK_NUMLOCK = 0x90,
  VK_SCROLL = 0x91,
  VK_LSHIFT = 0xA0,
  VK_RSHIFT = 0xA1,
  VK_LCONTROL = 0xA2,
  VK_RCONTROL = 0xA3,
  VK_LMENU = 0xA4,
  VK_RMENU = 0xA5,
  VK_OEM_1 = 0xBA,
  VK_OEM_PLUS = 0xBB,
  VK_OEM_COMMA = 0xBC,
  VK_OEM_MINUS = 0xBD,
  VK_OEM_PERIOD = 0xBE,
  VK_OEM_2 = 0xBF,
  VK_OEM_3 = 0xC0,
  VK_OEM_4 = 0xDB,
  VK_OEM_5 = 0xDC,
  VK_OEM_6 = 0xDD,
  VK_OEM_7 = 0xDE,
  VK_OEM_102 = 0xE2
};

short keysymToVk(int keysym) {
  if (keysym >= 'a' && keysym <= 'z')
    return static_cast<short>(keysym - 'a' + 'A');
  if (keysym >= 'A' && keysym <= 'Z') return static_cast<short>(keysym);
  if (keysym >= '0' && keysym <= '9') return static_cast<short>(keysym);
  // 可打印 ASCII：Shift 后的符号映射到同一个物理键。
  switch (keysym) {
    case ' ': return VK_SPACE;
    case '-':
    case '_': return VK_OEM_MINUS;
    case '=':
    case '+': return VK_OEM_PLUS;
    case '[':
    case '{': return VK_OEM_4;
    case ']':
    case '}': return VK_OEM_6;
    case '\\':
    case '|': return VK_OEM_5;
    case ';':
    case ':': return VK_OEM_1;
    case '\'':
    case '"': return VK_OEM_7;
    case '`':
    case '~': return VK_OEM_3;
    case ',':
    case '<': return VK_OEM_COMMA;
    case '.':
    case '>': return VK_OEM_PERIOD;
    case '/':
    case '?': return VK_OEM_2;
    case '!': return static_cast<short>('1');
    case '@': return static_cast<short>('2');
    case '#': return static_cast<short>('3');
    case '$': return static_cast<short>('4');
    case '%': return static_cast<short>('5');
    case '^': return static_cast<short>('6');
    case '&': return static_cast<short>('7');
    case '*': return static_cast<short>('8');
    case '(': return static_cast<short>('9');
    case ')': return static_cast<short>('0');
    default: break;
  }
  // F1..F24 与小键盘数字是连续区间，先按区间算，避免 40 行 case。
  if (keysym >= 0xFFBE && keysym <= 0xFFD5)
    return static_cast<short>(VK_F1 + (keysym - 0xFFBE));
  if (keysym >= 0xFFB0 && keysym <= 0xFFB9)
    return static_cast<short>(VK_NUMPAD0 + (keysym - 0xFFB0));
  switch (keysym) {
    // 编辑键 / 方向键 / 导航键
    case 0xFF08: return VK_BACK;      // BackSpace
    case 0xFF09: return VK_TAB;       // Tab
    case 0xFE20: return VK_TAB;       // ISO_Left_Tab（Shift+Tab，Shift 由 UI 单发）
    case 0xFF0A: return VK_RETURN;    // Linefeed
    case 0xFF0D: return VK_RETURN;    // Return
    case 0xFF1B: return VK_ESCAPE;    // Escape
    case 0xFF50: return VK_HOME;      // Home
    case 0xFF51: return VK_LEFT;      // Left
    case 0xFF52: return VK_UP;        // Up
    case 0xFF53: return VK_RIGHT;     // Right
    case 0xFF54: return VK_DOWN;      // Down
    case 0xFF55: return VK_PRIOR;     // Page_Up
    case 0xFF56: return VK_NEXT;      // Page_Down
    case 0xFF57: return VK_END;       // End
    case 0xFF63: return VK_INSERT;    // Insert
    case 0xFFFF: return VK_DELETE;    // Delete
    case 0xFF0B: return VK_CLEAR;     // Clear
    case 0xFF61: return VK_SNAPSHOT;  // Print
    case 0xFF15: return VK_SNAPSHOT;  // Sys_Req
    case 0xFF13: return VK_PAUSE;     // Pause
    case 0xFF67: return VK_APPS;      // Menu
    case 0xFF7E: return VK_RMENU;     // Mode_switch（AltGr）
    // 锁定键
    case 0xFFE5: return VK_CAPITAL;   // Caps_Lock
    case 0xFF7F: return VK_NUMLOCK;   // Num_Lock
    case 0xFF14: return VK_SCROLL;    // Scroll_Lock
    // 修饰键
    case 0xFFE1: return VK_LSHIFT;    // Shift_L
    case 0xFFE2: return VK_RSHIFT;    // Shift_R
    case 0xFFE3: return VK_LCONTROL;  // Control_L
    case 0xFFE4: return VK_RCONTROL;  // Control_R
    case 0xFFE7: return VK_LWIN;      // Meta_L
    case 0xFFE8: return VK_RWIN;      // Meta_R
    case 0xFFE9: return VK_LMENU;     // Alt_L
    case 0xFFEA: return VK_RMENU;     // Alt_R
    case 0xFFEB: return VK_LWIN;      // Super_L
    case 0xFFEC: return VK_RWIN;      // Super_R
    // 小键盘（KP_0..KP_9 已在上面按区间处理）
    case 0xFFAA: return VK_MULTIPLY;  // KP_Multiply
    case 0xFFAB: return VK_ADD;       // KP_Add
    case 0xFFAC: return VK_SEPARATOR; // KP_Separator
    case 0xFFAD: return VK_SUBTRACT;  // KP_Subtract
    case 0xFFAE: return VK_DECIMAL;   // KP_Decimal
    case 0xFFAF: return VK_DIVIDE;    // KP_Divide
    case 0xFF8D: return VK_RETURN;    // KP_Enter
    case 0xFFBD: return VK_OEM_PLUS;  // KP_Equal
    case 0xFF80: return VK_SPACE;     // KP_Space
    case 0xFF95: return VK_HOME;      // KP_Home
    case 0xFF96: return VK_LEFT;      // KP_Left
    case 0xFF97: return VK_UP;        // KP_Up
    case 0xFF98: return VK_RIGHT;     // KP_Right
    case 0xFF99: return VK_DOWN;      // KP_Down
    case 0xFF9A: return VK_PRIOR;     // KP_Page_Up
    case 0xFF9B: return VK_NEXT;      // KP_Page_Down
    case 0xFF9C: return VK_END;       // KP_End
    case 0xFF9E: return VK_INSERT;    // KP_Insert
    case 0xFF9F: return VK_DELETE;    // KP_Delete
    default: return 0;
  }
}

// 该 VK 是否修饰键，以及它在 LiSendKeyboardEvent() 的 modifiers 里对应的位。
// 返回 0 表示普通键。
char modifierBitForVk(short vk) {
  switch (vk) {
    case VK_LSHIFT:
    case VK_RSHIFT: return MODIFIER_SHIFT;
    case VK_LCONTROL:
    case VK_RCONTROL: return MODIFIER_CTRL;
    case VK_LMENU:
    case VK_RMENU: return MODIFIER_ALT;
    case VK_LWIN:
    case VK_RWIN: return MODIFIER_META;
    default: return 0;
  }
}

// ---------------------------------------------------------------------------
// 输入翻译：共享队列 -> Moonlight 输入事件
//
// 只在输入线程里读写（streamWidth_/streamHeight_ 例外：视频 setup 在 common-c
// 线程写，这里读，所以用 atomic）。pointerMask_/modifiers_ 记录本端已经发出去的
// 状态，release 时按此精确抬起。RFB mask 约定与 rdp_backend.cxx 一致：
// bit0 左键、bit1 中键、bit2 右键、bit3 滚轮上、bit4 滚轮下。
// ---------------------------------------------------------------------------
// 输入延迟窗口（5 秒）：从「入队」到「LiSend* 返回」的间隔，以及发送次数/失败数。
// 只在后端输入线程上读写（drain 适配层在 sink 调用返回后调用 noteLag()），所以
// 不需要锁；窗口满后由 takeStats() 一次性取走并清零。
struct InputWindowStats {
  InputWindowStats() : avgMs(0), p95Ms(0), samples(0), sendCalls(0), sendFail(0) {}
  double avgMs;
  double p95Ms;
  size_t samples;
  unsigned long long sendCalls;
  unsigned long long sendFail;
};

// ---------------------------------------------------------------------------
// 手柄透传（单只手柄，controller number 0 / mask 0x0001）
//
// 输入 API（LiSend*）是线程安全的、内部排队，所以 NAPI 线程直接调用即可；这里
// 只用一把锁保护「是否已 arrival / 上次状态 / 5 秒窗口计数」。状态按串流尝试
// 复位：会话停止/断开/换代时若已 arrival，会话线程补一条 mask=0 的空事件移除。
// ---------------------------------------------------------------------------
struct GamepadState {
  std::mutex mutex;
  bool arrived = false;
  bool hasLast = false;
  uint32_t lastButtons = 0;
  uint8_t lastLeftTrigger = 0;
  uint8_t lastRightTrigger = 0;
  int lastLeftX = 0;
  int lastLeftY = 0;
  int lastRightX = 0;
  int lastRightY = 0;
  unsigned long long updates = 0;  // 5 秒窗口内的状态更新次数
};
GamepadState g_gamepad;

// arrival 声明的按键与能力：A/B/X/Y、方向、LB/RB、Play/Back、LS/RS 按下、Special。
const uint32_t kGamepadArrivalButtons =
    A_FLAG | B_FLAG | X_FLAG | Y_FLAG | UP_FLAG | DOWN_FLAG | LEFT_FLAG |
    RIGHT_FLAG | LB_FLAG | RB_FLAG | PLAY_FLAG | BACK_FLAG | LS_CLK_FLAG |
    RS_CLK_FLAG | SPECIAL_FLAG;
const uint16_t kGamepadArrivalCapabilities =
    static_cast<uint16_t>(LI_CCAP_ANALOG_TRIGGERS | LI_CCAP_RUMBLE);

// 震动回调日志限频（鸿蒙没有传给手柄的震动通道，只记录）：最多每 2 秒一行。
std::atomic<unsigned long long> g_lastRumbleLogMs(0);
std::atomic<unsigned long long> g_rumbleDropped(0);

void logRumbleThrottled(const std::string& line) {
  const unsigned long long now = monotonicMillis();
  const unsigned long long last = g_lastRumbleLogMs.load();
  if (last != 0 && now - last < 2000) {
    g_rumbleDropped.fetch_add(1);
    return;
  }
  g_lastRumbleLogMs.store(now);
  const unsigned long long dropped = g_rumbleDropped.exchange(0);
  logWarn(dropped > 0 ? formatText("%s (+%llu similar suppressed)", line.c_str(),
                                   dropped)
                      : line);
}

// 鼠标按键窗口统计（5 秒）：按下/抬起/合成抬起/纯移动事件的次数。只读日志用，
// 不参与任何输入逻辑。
struct MouseWindowStats {
  MouseWindowStats()
      : press(0), release(0), releaseSynth(0), moveEvents(0) {}
  unsigned long long press;
  unsigned long long release;
  unsigned long long releaseSynth;
  unsigned long long moveEvents;
};

class InputTranslator {
 public:
  InputTranslator()
      : streamWidth_(1280), streamHeight_(720), pointerMask_(0), modifiers_(0),
        dropLogs_(0), lastX_(0), lastY_(0), lagCount_(0), lagSumUs_(0),
        sendCalls_(0), sendFail_(0), lastButtonEventMs_(0), buttonLogSecond_(0),
        buttonLogLines_(0), buttonLogSkipped_(0), pressCount_(0), releaseCount_(0),
        releaseSynthCount_(0), moveEventCount_(0) {}

  // 一条「入队 -> 发送返回」的延迟样本（微秒）。只在输入线程调用。
  void noteLag(unsigned long long lagUs) {
    if (lagCount_ < kLagSamples) lagUs_[lagCount_] = lagUs;
    if (lagCount_ < kLagSamples) ++lagCount_;
    lagSumUs_ += lagUs;
  }

  // 取走并清空当前 5 秒窗口；avg/p95 以毫秒返回。
  InputWindowStats takeStats() {
    InputWindowStats stats;
    stats.samples = lagCount_;
    stats.sendCalls = sendCalls_;
    stats.sendFail = sendFail_;
    if (lagCount_ > 0) {
      stats.avgMs = static_cast<double>(lagSumUs_) / lagCount_ / 1000.0;
      std::vector<unsigned long long> ordered(lagUs_, lagUs_ + lagCount_);
      std::sort(ordered.begin(), ordered.end());
      const size_t index =
          static_cast<size_t>((static_cast<double>(ordered.size() - 1)) * 0.95);
      stats.p95Ms = static_cast<double>(ordered[index]) / 1000.0;
    }
    lagCount_ = 0;
    lagSumUs_ = 0;
    sendCalls_ = 0;
    sendFail_ = 0;
    return stats;
  }

  // 取走并清空鼠标按键窗口（5 秒汇总日志用）。
  MouseWindowStats takeMouseStats() {
    MouseWindowStats stats;
    stats.press = pressCount_;
    stats.release = releaseCount_;
    stats.releaseSynth = releaseSynthCount_;
    stats.moveEvents = moveEventCount_;
    pressCount_ = 0;
    releaseCount_ = 0;
    releaseSynthCount_ = 0;
    moveEventCount_ = 0;
    return stats;
  }

  void setStreamSize(int width, int height) {
    if (width > 0) streamWidth_.store(width);
    if (height > 0) streamHeight_.store(height);
  }

  void reset() {
    pressedKeys_.clear();
    pointerMask_ = 0;
    modifiers_ = 0;
    dropLogs_ = 0;
  }

  void pointer(int x, int y, int mask) {
    int width = streamWidth_.load();
    int height = streamHeight_.load();
    if (width <= 0) width = 1280;
    if (height <= 0) height = 720;
    x = std::max(0, std::min(x, width - 1));
    y = std::max(0, std::min(y, height - 1));
    // 绝对坐标：x/y 已是远端像素，参考尺寸取「当前流」的最新尺寸（setStreamSize()
    // 在每次视频 setup 里更新，分辨率调整后自然跟随）。
    noteSend(LiSendMousePositionEvent(static_cast<short>(x), static_cast<short>(y),
                                      static_cast<short>(width),
                                      static_cast<short>(height)));
    lastX_ = x;
    lastY_ = y;
    const int held = mask & 7;
    const int changed = held ^ (pointerMask_ & 7);
    if ((changed & 1) != 0)
      buttonEvent("LEFT", (held & 1) != 0, x, y, "mask",
                  LiSendMouseButtonEvent((held & 1) != 0 ? BUTTON_ACTION_PRESS
                                                        : BUTTON_ACTION_RELEASE,
                                         BUTTON_LEFT));
    if ((changed & 2) != 0)
      buttonEvent("MIDDLE", (held & 2) != 0, x, y, "mask",
                  LiSendMouseButtonEvent((held & 2) != 0 ? BUTTON_ACTION_PRESS
                                                        : BUTTON_ACTION_RELEASE,
                                         BUTTON_MIDDLE));
    if ((changed & 4) != 0)
      buttonEvent("RIGHT", (held & 4) != 0, x, y, "mask",
                  LiSendMouseButtonEvent((held & 4) != 0 ? BUTTON_ACTION_PRESS
                                                        : BUTTON_ACTION_RELEASE,
                                         BUTTON_RIGHT));
    if (changed == 0 && (mask & 0x18) == 0) ++moveEventCount_;
    pointerMask_ = held;
    // 一个 mask 最多带一个方向的滚轮位；两个都有时按上滚处理（与 RDP 路径一致）。
    if ((mask & 8) != 0)
      noteSend(LiSendScrollEvent(1));
    else if ((mask & 16) != 0)
      noteSend(LiSendScrollEvent(-1));
  }

  void key(int keysym, int pressed) {
    const short vk = keysymToVk(keysym);
    if (vk == 0) {
      // 未映射的键丢弃；只在开头打几条，避免按住一个键刷满日志。
      if (dropLogs_ < 8) {
        ++dropLogs_;
        logWarn(formatText("sunshine dropped key keysym 0x%04X: no VK mapping",
                           static_cast<unsigned>(keysym)));
      }
      return;
    }
    const char bit = modifierBitForVk(vk);
    if (pressed != 0) {
      // 修饰键本身按下时，modifiers 里还不包含它自己。
      noteSend(LiSendKeyboardEvent(vk, KEY_ACTION_DOWN, modifiers_));
      pressedKeys_.insert(vk);
      if (bit != 0) modifiers_ = static_cast<char>(modifiers_ | bit);
    } else {
      if (bit != 0) modifiers_ = static_cast<char>(modifiers_ & ~bit);
      noteSend(LiSendKeyboardEvent(vk, KEY_ACTION_UP, modifiers_));
      pressedKeys_.erase(vk);
    }
  }

  void release() {
    // 合成所有已按下键的抬起；修饰键先把自己的位摘掉再发，和 key() 的规则一致。
    for (std::set<short>::const_iterator it = pressedKeys_.begin();
         it != pressedKeys_.end(); ++it) {
      const char bit = modifierBitForVk(*it);
      const char mods = bit != 0 ? static_cast<char>(modifiers_ & ~bit) : modifiers_;
      noteSend(LiSendKeyboardEvent(*it, KEY_ACTION_UP, mods));
    }
    pressedKeys_.clear();
    modifiers_ = 0;
    const int held = pointerMask_ & 7;
    if ((held & 1) != 0)
      buttonEvent("LEFT", false, lastX_, lastY_, "release-synth",
                  LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_LEFT));
    if ((held & 2) != 0)
      buttonEvent("MIDDLE", false, lastX_, lastY_, "release-synth",
                  LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_MIDDLE));
    if ((held & 4) != 0)
      buttonEvent("RIGHT", false, lastX_, lastY_, "release-synth",
                  LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_RIGHT));
    pointerMask_ = 0;
  }

  // Moonlight 协议没有剪贴板通道：setClipboard 的文本出队后直接丢弃。
  void clipboard(const char*) {}

  // 整串已组好的 UTF-8 文本一次交给 Moonlight；库自己的发送线程按 32 字节/
  // 码点切包（InputStream.c），这里不要切。返回值非 0 只记返回值与字节数，
  // 绝不记文本内容（可能是密码）。
  void text(const std::string& text) {
    const unsigned int bytes = static_cast<unsigned int>(text.size());
    const int result = LiSendUtf8TextEvent(text.data(), bytes);
    noteSend(result);
    if (result != 0)
      logWarn(formatText("sunshine text input failed: result=%d bytes=%u", result,
                         bytes));
  }

 private:
  // 每次 LiSend* 调用都计数；返回非 0（如 -2 输入流未就绪）单独累计，便于在
  // W 级日志里区分「没在发」和「发了但没被接收」。
  void noteSend(int result) {
    ++sendCalls_;
    if (result != 0) ++sendFail_;
  }

  // 鼠标按键状态变化日志（W 级，每秒最多 40 行；超出的只计数，在下一行末尾汇总）。
  // 只观察，不影响发送：result 已经由调用处的 LiSendMouseButtonEvent 返回。
  void buttonEvent(const char* button, bool press, int x, int y,
                   const char* source, int result) {
    noteSend(result);
    // release() 合成（releaseEpoch/失焦）的抬起单独计数，便于和真实 mask 变化区分。
    if (press) {
      ++pressCount_;
    } else {
      ++releaseCount_;
      if (std::strcmp(source, "release-synth") == 0) ++releaseSynthCount_;
    }
    const unsigned long long now = monotonicMillis();
    const unsigned long long dt =
        lastButtonEventMs_ == 0 ? 0 : now - lastButtonEventMs_;
    lastButtonEventMs_ = now;
    if (now / 1000 != buttonLogSecond_) {
      buttonLogSecond_ = now / 1000;
      buttonLogLines_ = 0;
    }
    if (buttonLogLines_ >= 40) {
      ++buttonLogSkipped_;
      return;
    }
    ++buttonLogLines_;
    std::string suffix;
    if (buttonLogSkipped_ > 0) {
      suffix = formatText(" (+%llu skipped)", buttonLogSkipped_);
      buttonLogSkipped_ = 0;
    }
    logWarn(formatText(
        "sunshine mouse: %s %s at (%d,%d) dt=%llums src=%s%s%s", button,
        press ? "press" : "release", x, y, dt, source,
        result != 0 ? " send_failed" : "", suffix.c_str()));
  }

  static const size_t kLagSamples = 4096;
  std::atomic<int> streamWidth_;
  std::atomic<int> streamHeight_;
  std::set<short> pressedKeys_;
  int pointerMask_;
  char modifiers_;
  int dropLogs_;
  int lastX_;
  int lastY_;
  unsigned long long lagUs_[kLagSamples];
  size_t lagCount_;
  unsigned long long lagSumUs_;
  unsigned long long sendCalls_;
  unsigned long long sendFail_;
  unsigned long long lastButtonEventMs_;
  unsigned long long buttonLogSecond_;
  int buttonLogLines_;
  unsigned long long buttonLogSkipped_;
  unsigned long long pressCount_;
  unsigned long long releaseCount_;
  unsigned long long releaseSynthCount_;
  unsigned long long moveEventCount_;
};

// ---------------------------------------------------------------------------
// 进程级串流状态（moonlight-common-c 是进程级单例，回调没有 context）
// ---------------------------------------------------------------------------
struct MediaContext {
  MediaContext()
      : host(nullptr), generation(0), video(nullptr), audio(nullptr),
        audioMuted(), active(false), audioMuteApplied(false), started(false),
        terminated(false), terminationCode(0),
        failedStage(0), failedStageError(0), pictureFrameMs(0),
        pictureBlackStartMs(0), pictureFirstNonBlackMs(0),
        pictureLastNonBlackMs(0), pictureFirstFrameMs(0),
        terminationPictureMs(0), currentStage(0),
        firstFrameTimeoutLogged(false), negotiatedVideoFormat(0), rttAvgMs(0),
        rttMinMs(0), rttValid(false) {}

  const SunshineHost* host;
  int generation;
  SunshineVideoSink* video;
  SunshineAudioSink* audio;
  // 会话级用户音频静音标记的拷贝（SunshineOptions::audioMuted）；空指针 = 不静音。
  // 只在会话线程于起流前赋值（此时没有音频回调），音频解码线程只读。
  std::shared_ptr<std::atomic<bool>> audioMuted;
  InputTranslator input;

  std::atomic<bool> active;   // 串流期间为 true，LiStopConnection 之后置 false
  // sink 已经应用的用户静音值：只在 audioDecodeCallback（common-c 音频解码线程）
  // 上读写，用来判断标记变化后是否需要切换 sink。
  std::atomic<bool> audioMuteApplied;
  std::atomic<bool> started;  // connectionStarted 已触发
  std::atomic<bool> terminated;
  std::atomic<int> terminationCode;
  std::atomic<int> failedStage;
  std::atomic<int> failedStageError;
  // 画面全黑检测（见 sunshine_backend.h）：视频解码回调线程只写这两个时间戳，
  // 状态轮询线程读取后换算成 blackMs / lastFrameAgeMs，采样路径不加锁。
  //   pictureFrameMs        最近一帧解码完成时刻（0 = 本次尝试还没有帧）；
  //   pictureBlackStartMs   本次尝试 video setup 的时刻：从未出现非黑帧时
  //                         「连续全黑/无帧」从这里起算；
  //   pictureFirstNonBlackMs 本次尝试首个非黑帧的时刻（0 = 还没有非黑帧）；
  //   pictureLastNonBlackMs  最近一次非黑帧的时刻（0 = 本次尝试还没有非黑帧）。
  std::atomic<unsigned long long> pictureFrameMs;
  std::atomic<unsigned long long> pictureBlackStartMs;
  std::atomic<unsigned long long> pictureFirstNonBlackMs;
  std::atomic<unsigned long long> pictureLastNonBlackMs;
  //   pictureFirstFrameMs    本次尝试首个解码帧（不论黑白）的时刻（0 = 还没有帧）；
  //                          黑屏探针从未判出非黑帧时，作为「有画面」的兜底起点。
  std::atomic<unsigned long long> pictureFirstFrameMs;
  // 终止那一刻的「本次会话正常画面持续时长」快照（最近非黑帧 - 首个非黑帧；
  // 0 = 从未有画面）。connectionTerminated() 里写入，会话线程据此区分
  // 「瞬时黑屏（主机显示会话变化）」和「用户已正常观看后的主机主动结束」。
  std::atomic<unsigned long long> terminationPictureMs;
  // 「launch 后 5 秒还没有首帧」的诊断：当前初始化阶段（stageStarting 更新）与
  // 只打一次的标记，便于判断慢在 RTSP/控制流/视频哪一段。
  std::atomic<int> currentStage;
  std::atomic<bool> firstFrameTimeoutLogged;
  // 当前流实际协商到的 VIDEO_FORMAT_*（videoSetup 成功时写入）；分辨率调整时的
  // 码率系数按它判断 HEVC。0 = 还没有协商过。
  std::atomic<int> negotiatedVideoFormat;
  // 网络往返时延（common-c 的 ENet 统计，LiGetEstimatedRttInfo）：平均 RTT 与
  // 「本窗口最小估计」（avg - variance，接口没有单独的 min 字段）。只在
  // LiStartConnection..LiStopConnection 之间的输入线程里采样，NAPI 线程只读。
  std::atomic<unsigned int> rttAvgMs;
  std::atomic<unsigned int> rttMinMs;
  std::atomic<bool> rttValid;

  std::mutex textMutex;
  std::string terminationText;
};

// 同一时刻只允许一个串流：common-c 的全局状态（流对象、stage、回调）是单例。
std::timed_mutex g_streamMutex;
MediaContext g_media;
// 本次会话线程已经执行的「主机结束串流且无画面」自动重连次数。会话线程写、
// 输入线程的限频媒体统计读（所以用原子量）；0 表示当前没有在自动重连。
std::atomic<int> g_autoReconnects(0);

// ---------------------------------------------------------------------------
// common-c 回调
// ---------------------------------------------------------------------------
int videoSetupCallback(int videoFormat, int width, int height, int redrawRate,
                       void* context, int flags) {
  (void)context;
  (void)flags;
  MediaContext& media = g_media;
  if (!media.active.load() || media.video == nullptr) return -1;
  // 黑屏计时从本次视频 setup 开始：首帧迟迟不来也要能被判成「没有画面」。
  // 之后每帧由视频 sink 在解码回调线程里更新（见 sunshineNoteVideoLuma）。
  media.pictureFrameMs.store(0);
  media.pictureFirstNonBlackMs.store(0);
  media.pictureLastNonBlackMs.store(0);
  media.pictureFirstFrameMs.store(0);
  media.pictureBlackStartMs.store(monotonicMillis());
  const bool ok = media.video->setup(videoFormat, width, height, redrawRate);
  if (!ok) {
    logWarn(formatText("sunshine video setup failed: format=0x%X %dx%d@%d",
                       videoFormat, width, height, redrawRate));
    return -1;
  }
  // 记录协商到的格式：resize 的码率缩放用它判断 HEVC（H265/Main10 家族）。
  media.negotiatedVideoFormat.store(videoFormat);
  // 先把几何交给宿主（重建镜像），再让解码器出帧；输入线程的参考分辨率也在这里更新。
  media.input.setStreamSize(width, height);
  if (media.host != nullptr && media.host->resizeFrame != nullptr)
    media.host->resizeFrame(media.host->user, media.generation, width, height);
  logDebug(formatText("sunshine video setup: format=0x%X %dx%d@%d", videoFormat,
                      width, height, redrawRate));
  return 0;
}

int videoSubmitCallback(PDECODE_UNIT decodeUnit) {
  MediaContext& media = g_media;
  if (!media.active.load() || media.video == nullptr) return DR_OK;
  return media.video->submitDecodeUnit(decodeUnit);
}

void videoStopCallback(void) {
  MediaContext& media = g_media;
  if (media.video != nullptr) media.video->stop();
}

int audioInitCallback(int audioConfiguration,
                      const POPUS_MULTISTREAM_CONFIGURATION opusConfig,
                      void* context, int flags) {
  (void)context;
  (void)flags;
  MediaContext& media = g_media;
  if (media.audio == nullptr) return 0;
  return media.audio->init(audioConfiguration, opusConfig);
}

void audioDecodeCallback(char* sampleData, int sampleLength) {
  MediaContext& media = g_media;
  if (!media.active.load() || media.audio == nullptr) return;
  // 会话级用户静音：每个音频包比较一次标记与 sink 已应用的值（Sunshine 恒定发
  // 音频包），不同才切换，所以运行中拨开关在一个音频包间隔内生效；空指针永不静音。
  if (media.audioMuted) {
    const bool muted = media.audioMuted->load();
    if (muted != media.audioMuteApplied.load()) {
      media.audio->setMuted(muted);
      media.audioMuteApplied.store(muted);
    }
  }
  media.audio->decodeAndPlaySample(sampleData, sampleLength);
}

void audioStopCallback(void) {
  MediaContext& media = g_media;
  if (media.audio != nullptr) media.audio->stop();
}

void stageStartingCallback(int stage) {
  if (!g_media.active.load()) return;
  g_media.currentStage.store(stage);
  logDebug(formatText("sunshine stage starting: %s", LiGetStageName(stage)));
}

void stageCompleteCallback(int stage) {
  if (!g_media.active.load()) return;
  logDebug(formatText("sunshine stage complete: %s", LiGetStageName(stage)));
}

void stageFailedCallback(int stage, int errorCode) {
  MediaContext& media = g_media;
  if (!media.active.load()) return;
  media.failedStage.store(stage);
  media.failedStageError.store(errorCode);
  unsigned int portFlags = LiGetPortFlagsFromStage(stage);
  char ports[128];
  ports[0] = '\0';
  LiStringifyPortFlags(portFlags, ", ", ports, sizeof(ports));
  logWarn(formatText("sunshine stage failed: %s (stage %d), error %d%s%s",
                     LiGetStageName(stage), stage, errorCode,
                     ports[0] != '\0' ? ", likely ports: " : "", ports));
}

void rumbleCallback(unsigned short controllerNumber, unsigned short lowFreqMotor,
                    unsigned short highFreqMotor) {
  if (!g_media.active.load()) return;
  // 鸿蒙没有把手柄震动的通道（Vibrator NDK 不接收 Moonlight 的 rumble 语义），
  // 这里只记录限频日志；能力位仍声明 LI_CCAP_RUMBLE，让主机以为手柄支持震动，
  // 以免某些游戏禁用相关特性。
  logRumbleThrottled(formatText(
      "sunshine gamepad: host rumble controller=%u low=%u high=%u "
      "(no haptic channel on this device; ignored)",
      static_cast<unsigned>(controllerNumber), static_cast<unsigned>(lowFreqMotor),
      static_cast<unsigned>(highFreqMotor)));
}

void rumbleTriggersCallback(uint16_t controllerNumber, uint16_t leftTriggerMotor,
                            uint16_t rightTriggerMotor) {
  if (!g_media.active.load()) return;
  logRumbleThrottled(formatText(
      "sunshine gamepad: host trigger rumble controller=%u left=%u right=%u "
      "(no haptic channel on this device; ignored)",
      static_cast<unsigned>(controllerNumber),
      static_cast<unsigned>(leftTriggerMotor),
      static_cast<unsigned>(rightTriggerMotor)));
}

void connectionStartedCallback(void) {
  MediaContext& media = g_media;
  if (!media.active.load() || media.host == nullptr) return;
  media.started.store(true);
  // S-M3：握手中用户已经手动换代时不能发布 connected——新 attempt 拥有当前
  // 状态，旧代的结果（即使成功）必须被丢弃。LiStartConnection 返回后的复核会
  // 拆掉这条流并按换代处理。
  if (media.host->generation != nullptr &&
      media.host->generation(media.host->user) != media.generation)
    return;
  // 该回调在 LiStartConnection() 内部、会话线程上触发，所以直接写宿主状态是安全的。
  setHostPhase(*media.host, SunshinePhaseConnected, "", "none", 0);
  // 按新尺寸重启的串流已经建立：这是 Sunshine 的唯一正 ack（没有服务端应答）。
  // 没有 in-flight 请求时该调用是空操作。
  if (media.host->finishDesktopSizeRequest != nullptr)
    media.host->finishDesktopSizeRequest(media.host->user, media.generation, 0, 0, true);
  logWarn("sunshine connection established");
}

void connectionTerminatedCallback(int errorCode) {
  MediaContext& media = g_media;
  unsigned int portFlags = LiGetPortFlagsFromTerminationErrorCode(errorCode);
  char ports[128];
  ports[0] = '\0';
  LiStringifyPortFlags(portFlags, ", ", ports, sizeof(ports));
  const std::string text =
      formatText("串流已终止（错误码 %d%s%s）", errorCode,
                 ports[0] != '\0' ? "，可能被占用的端口：" : "", ports);
  {
    std::lock_guard<std::mutex> lock(media.textMutex);
    media.terminationText = text;
  }
  media.terminationCode.store(errorCode);
  // 终止那一刻快照「本次会话正常画面持续了多久」= 最近非黑帧 - 首个非黑帧
  // （0 = 本次会话从未出现非黑帧）。上层据此区分「用户已正常观看后的主机主动
  // 结束」和「主机显示会话状态变化造成的瞬时黑屏（要自动重连）」。
  // 黑屏探针从未判出非黑帧时，退到「首帧 → 最近一帧」兜底，避免长会话被算成 0。
  const unsigned long long firstNonBlack = media.pictureFirstNonBlackMs.load();
  const unsigned long long lastNonBlack = media.pictureLastNonBlackMs.load();
  const unsigned long long firstFrame = media.pictureFirstFrameMs.load();
  const unsigned long long lastFrame = media.pictureFrameMs.load();
  const unsigned long long first = firstNonBlack != 0 ? firstNonBlack : firstFrame;
  const unsigned long long last = firstNonBlack != 0 ? lastNonBlack : lastFrame;
  media.terminationPictureMs.store(
      first != 0 && last >= first ? last - first : 0);
  media.terminated.store(true);
  logWarn("sunshine " + text);
}

void logMessageCallback(const char* format, ...) {
  char message[1024];
  va_list args;
  va_start(args, format);
  std::vsnprintf(message, sizeof(message), format, args);
  va_end(args);
  // common-c 会打印分段行（"...", "done\n"），去掉行尾换行避免日志出现空行。
  std::string line(message);
  while (!line.empty() && (line[line.size() - 1] == '\n' || line[line.size() - 1] == '\r'))
    line.resize(line.size() - 1);
  if (line.empty()) return;
  const bool noteworthy = line.find("took over 10 ms") != std::string::npos ||
                          line.find("queue reached maximum") != std::string::npos;
  if (!noteworthy) {
    logDebug("moonlight: " + line);
    return;
  }
  const unsigned long long now = monotonicMillis();
  bool allowed = false;
  {
    std::lock_guard<std::mutex> lock(g_moonlightWarnMutex);
    if (g_moonlightWarnLastMs == 0 || now - g_moonlightWarnLastMs >= 1000) {
      g_moonlightWarnLastMs = now;
      allowed = true;
    }
  }
  if (allowed) logWarn("moonlight: " + line);
}

void setHdrModeCallback(bool hdrEnabled) {
  if (!g_media.active.load()) return;
  logDebug(std::string("sunshine host HDR mode: ") + (hdrEnabled ? "on" : "off"));
}

// ---------------------------------------------------------------------------
// 能力探测与参数解析
// ---------------------------------------------------------------------------

// 设备是否有 HEVC 硬解：OH_AVCodec_GetCapabilityByCategory(OH_AVCODEC_MIMETYPE_VIDEO_HEVC,
// false, HARDWARE) != nullptr。
//
// 视频路径现在直链 OHOS AVCodec（libnative_media_vdec / _core / _codecbase /
// native_buffer，见 sunshine_video.cxx 与 CMakeLists.txt），所以这里也直接调用，
// 不再用 dlopen/dlsym 运行时解析——那套写法原本只是为了避免新增共享依赖。
// 显式 sunshineFormats 不受这里影响；探测返回空只表示自动模式不选 HEVC。
bool hasHevcHardwareDecoder() {
  return OH_AVCodec_GetCapabilityByCategory(OH_AVCODEC_MIMETYPE_VIDEO_HEVC, false,
                                            HARDWARE) != nullptr;
}

// resize 码率用的编解码系数：以当前流实际协商到的格式为准（H265 / Main10 等
// VIDEO_FORMAT_MASK_H265 内为 HEVC -> 0.7，其余含 H.264 -> 1.0）。首次协商前
// （格式未知）按「自动且设备有 HEVC 硬解」处理，与 chooseVideoFormats() 一致。
bool resizeUsesHevc(const SunshineOptions& options) {
  const int format = g_media.negotiatedVideoFormat.load();
  if (format != 0) return (format & VIDEO_FORMAT_MASK_H265) != 0;
  return options.formats.empty() && hasHevcHardwareDecoder();
}

// "h264,hevc" -> VIDEO_FORMAT_* 掩码。空串返回 0（交给自动探测）。大小写不敏感，
// 允许前后空白。未知名字忽略（parseSessionOptions 已经拒绝过非法值，这里是兜底）。
int parseFormatsMask(const std::string& text) {
  int mask = 0;
  size_t start = 0;
  while (start <= text.size()) {
    size_t end = text.find(',', start);
    if (end == std::string::npos) end = text.size();
    std::string token = text.substr(start, end - start);
    size_t first = 0;
    while (first < token.size() &&
           std::isspace(static_cast<unsigned char>(token[first])) != 0)
      ++first;
    size_t last = token.size();
    while (last > first &&
           std::isspace(static_cast<unsigned char>(token[last - 1])) != 0)
      --last;
    token = token.substr(first, last - first);
    for (size_t i = 0; i < token.size(); ++i)
      token[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(token[i])));
    if (token == "h264")
      mask |= VIDEO_FORMAT_H264;
    else if (token == "hevc" || token == "h265")
      mask |= VIDEO_FORMAT_H265;
    if (end == text.size()) break;
    start = end + 1;
  }
  return mask;
}

// 自动模式：H.264 恒有；HEVC 需要设备有硬解、且服务端声明支持（否则 RTSP 协商
// 会选中一个服务端编不出来的格式，直接失败）。
int chooseVideoFormats(const SunshineOptions& options, uint32_t serverCodecSupport) {
  if (!options.formats.empty()) {
    const int requested = parseFormatsMask(options.formats);
    if (requested != 0) return requested;
  }
  int mask = VIDEO_FORMAT_H264;
  if ((serverCodecSupport & SCM_MASK_HEVC) != 0 && hasHevcHardwareDecoder())
    mask |= VIDEO_FORMAT_H265;
  return mask;
}

std::string videoFormatsText(int mask) {
  std::string text;
  if ((mask & VIDEO_FORMAT_H264) != 0) text += "h264";
  if ((mask & VIDEO_FORMAT_H265) != 0) {
    if (!text.empty()) text += ",";
    text += "hevc";
  }
  if (text.empty()) text = "none";
  return text;
}

bool containsIgnoreCase(const std::string& haystack, const std::string& needle) {
  if (needle.empty()) return false;
  const size_t n = needle.size();
  if (haystack.size() < n) return false;
  for (size_t i = 0; i + n <= haystack.size(); ++i) {
    size_t j = 0;
    while (j < n &&
           std::tolower(static_cast<unsigned char>(haystack[i + j])) ==
               std::tolower(static_cast<unsigned char>(needle[j])))
      ++j;
    if (j == n) return true;
  }
  return false;
}

// 主机网页/诊断用短指纹：取完整 SHA-256 的前 16 个十六进制字符，按字节冒号分隔、
// 大写。完整指纹本身已是 "AA:BB:..." 形式。
std::string shortCertFingerprint(const std::string& full) {
  std::string hex;
  for (size_t i = 0; i < full.size(); ++i) {
    if (full[i] != ':') hex.push_back(full[i]);
  }
  if (hex.size() < 16) return std::string();
  std::string out;
  out.reserve(23);
  for (size_t i = 0; i < 16; ++i) {
    if (i != 0 && (i % 2) == 0) out.push_back(':');
    out.push_back(hex[i]);
  }
  return out;
}

// 按标题不区分大小写「包含」匹配；没有匹配时用第一个应用。
const tg::sunshine::AppInfo* pickApp(
    const std::vector<tg::sunshine::AppInfo>& apps, const std::string& wanted) {
  if (apps.empty()) return nullptr;
  for (size_t i = 0; i < apps.size(); ++i) {
    if (containsIgnoreCase(apps[i].title, wanted)) return &apps[i];
  }
  return &apps[0];
}

bool parseHexBytes(const std::string& text, uint8_t* output, size_t outputLength) {
  std::string digits = text;
  if (digits.size() > 2 && digits[0] == '0' &&
      (digits[1] == 'x' || digits[1] == 'X'))
    digits = digits.substr(2);
  if (digits.size() != outputLength * 2) return false;
  for (size_t i = 0; i < outputLength; ++i) {
    int high = 0;
    int low = 0;
    for (int half = 0; half < 2; ++half) {
      const char c = digits[i * 2 + static_cast<size_t>(half)];
      int value = -1;
      if (c >= '0' && c <= '9') value = c - '0';
      else if (c >= 'a' && c <= 'f') value = c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') value = c - 'A' + 10;
      if (value < 0) return false;
      if (half == 0) high = value;
      else low = value;
    }
    output[i] = static_cast<uint8_t>((high << 4) | low);
  }
  return true;
}

// 构造 NvHttpClient 的选项。https_port 为 0 时交给 /serverinfo 的 HttpsPort 发现。
tg::sunshine::NvHttpClient::Options makeClientOptions(
    const SunshineOptions& options, uint16_t httpsPort, int timeoutMs) {
  tg::sunshine::NvHttpClient::Options clientOptions;
  clientOptions.host = options.host;
  clientOptions.http_port = static_cast<uint16_t>(options.port);
  clientOptions.https_port = httpsPort;
  clientOptions.state_dir = options.stateDir;
  // 首次连接给 10 s（局域网首次 TLS/RTSP 探测可能慢）；重连路径收到 5 s，
  // 失败就重试而不是干等一次超时（真机上曾出现单次请求 10.5 s 的超时）。
  clientOptions.connect_timeout_ms = timeoutMs;
  clientOptions.io_timeout_ms = timeoutMs;
  // getservercert 阶段服务端会挂起到网页端提交 PIN，单独给 5 分钟（不随重连缩短）。
  clientOptions.pin_wait_ms = 300000;
  // pin 迁移/提交与并发写者冲突时的 W 级日志出口（nvhttp 内部没有自己的日志设施）。
  clientOptions.log_warn = [](const std::string& line) { logWarn(line); };
  return clientOptions;
}

void pairProgress(const tg::sunshine::PairStageRecord& stage) {
  if (stage.ok) {
    // 配对是一次性生命周期事件，用 W 级保证真机日志可见（D 级在手机上被过滤）。
    logWarn(formatText("sunshine pair stage %s ok (%lld ms)", stage.name.c_str(),
                       stage.elapsed_ms));
  } else {
    logWarn(formatText("sunshine pair stage %s failed (%lld ms): %s",
                       stage.name.c_str(), stage.elapsed_ms, stage.detail.c_str()));
  }
}

// ---------------------------------------------------------------------------
// 残留会话（/launch 报 "An app is already running"）
//
// 服务端上一条会话没被 /cancel 掉时，/launch 返回 status_code=400
// "An app is already running on this host"。Moonlight 客户端的通行做法：
//   * 要启动的应用就是服务端正在跑的那个 -> /resume 接管续播（参数同 /launch）；
//   * 服务端在跑别的应用 -> 先 /cancel，等服务端回到空闲，再 /launch；
//   * /cancel 自身失败只记日志，绝不让会话失败。
// ---------------------------------------------------------------------------

bool serverBusy(const tg::sunshine::ServerInfo& info) {
  return info.state == "SUNSHINE_SERVER_BUSY";
}

// /launch 的「应用已在运行」判定：Sunshine 用 status_code=400 + 该文案。
bool launchAlreadyRunning(const tg::sunshine::NvError& error) {
  if (error.nv_status_code() != 400) return false;
  return containsIgnoreCase(error.status_message(), "already running") ||
         containsIgnoreCase(error.what(), "already running");
}

// 尽力清理（停止/收尾路径）：服务端可能已经自行清理，任何失败只记日志，绝不让
// 异常逃出会话线程。
void cancelServerSessionBestEffort(tg::sunshine::NvHttpClient& client) {
  try {
    client.cancel();
    logWarn("sunshine: host session cancelled");
  } catch (const std::exception& error) {
    // 取消失败不致命，但它是重连流程的一部分，真机上要能看到（W 级）。
    logWarn(std::string("sunshine cancel failed (ignored): ") + error.what());
  }
}

// 构造一次尝试的 NvHttpClient，并把实际使用的客户端证书指纹发布给状态 JSON。
// 按主机身份（identity-<host 编码>.crt/.key）在构造函数里自动选用；自动配对
// 每次轮换身份后都必须重建 client，TLS 客户端证书与 clientcert 参数才会同源。
std::unique_ptr<tg::sunshine::NvHttpClient> createSunshineClient(
    const SunshineHost& host, const SunshineOptions& options, int generation,
    uint16_t httpsPort, int timeoutMs) {
  std::unique_ptr<tg::sunshine::NvHttpClient> client(
      new tg::sunshine::NvHttpClient(makeClientOptions(options, httpsPort, timeoutMs)));
  if (host.setClientCertFingerprint != nullptr) {
    std::string fingerprint;
    try {
      fingerprint =
          tg::sunshine::summarize_identity(client->identity()).sha256_fingerprint;
    } catch (...) {
      fingerprint.clear();
    }
    host.setClientCertFingerprint(host.user, generation, fingerprint.c_str());
  }
  return client;
}

// 主动取消（cancelAndStartApp、暂停/resize 的失败回退）：认证类别必须原样上抛；
// 其它失败返回 false，调用方必须停止后续 resume/launch，不得进入重启分支。
bool cancelServerSessionActive(tg::sunshine::NvHttpClient& client) {
  try {
    client.cancel();
    logWarn("sunshine: host session cancelled");
    return true;
  } catch (const tg::sunshine::PinAuthError&) {
    throw;  // 缺 pin / 指纹不符：保留类别，外层进入配对/指纹恢复界面
  } catch (const std::exception& error) {
    logWarn(std::string("sunshine cancel failed: ") + error.what());
    return false;
  }
}

// ---------------------------------------------------------------------------
// 主机会话归属（S-M1 / X1 / X3）
//
// 同一 Sunshine 主机只允许一个会话窗口由 ArkTS 层守卫保证（与 RDP 同账号规则一致），
// 原生侧不再做本机名额互斥。
//
// 「主机会话归属记录」记下本会话在某个主机上建立过的应用会话（/launch 或 /resume
// 成功后写入）。主机 BUSY 且运行的应用与记录一致、并且记录持有者就是本会话（或
// 本会话持有一份 /resume 续播凭据）时，才允许 /resume 接管；否则一律进入
// confirm-required 让用户决定。看到主机 FREE、主机在跑别的应用、主机结束了本机
// 串流、或会话进入人工重连时清除本会话的记录（记录带 owner，别的会话清不掉）。
// ---------------------------------------------------------------------------
std::mutex g_host_session_mutex;

// host -> 本会话在该主机上建立过的会话（owner + 应用 ID）。
struct OwnedHostSession {
  std::string sessionId;
  int appId = 0;
};
std::map<std::string, OwnedHostSession> g_owned_host_sessions;

// /launch 或 /resume 成功：记下「这个主机上的会话是本会话建立的」。
void recordOwnedHostSession(const std::string& hostName,
                            const std::string& sessionId, int appId) {
  std::lock_guard<std::mutex> lock(g_host_session_mutex);
  OwnedHostSession& owned = g_owned_host_sessions[hostName];
  owned.sessionId = sessionId;
  owned.appId = appId;
}

// 只清本会话自己的记录（记录带 owner）：别的会话（例如同一主机的另一个窗口）
// 的记录绝不能从本会话清掉，否则对方掉线重连会被当成「无法确认归属」而要求用户
// 先结束自己的应用。
void clearOwnedHostSession(const std::string& hostName,
                           const std::string& sessionId) {
  if (sessionId.empty()) return;
  std::lock_guard<std::mutex> lock(g_host_session_mutex);
  std::map<std::string, OwnedHostSession>::iterator it =
      g_owned_host_sessions.find(hostName);
  if (it != g_owned_host_sessions.end() && it->second.sessionId == sessionId)
    g_owned_host_sessions.erase(it);
}

// 本会话在 host 上建立过的会话运行的应用 ID（0 = 没有记录，或记录属于别的会话）。
int ownedHostAppId(const std::string& hostName, const std::string& sessionId) {
  std::lock_guard<std::mutex> lock(g_host_session_mutex);
  std::map<std::string, OwnedHostSession>::const_iterator it =
      g_owned_host_sessions.find(hostName);
  if (it == g_owned_host_sessions.end() || it->second.sessionId != sessionId)
    return 0;
  return it->second.appId;
}

// 会话进入终态（failed/disconnected）等人工重连前：本会话的归属记录作废（串流
// 已经失败/断开，重连时必须重新证明归属）。会话线程出口的守卫会再兜一次，幂等。
void parkAwaitingReconnect(const SunshineHost& host,
                           const SunshineOptions& options) {
  clearOwnedHostSession(options.host, options.sessionId);
  host.waitForReconnect(host.user);
}

// 停止/断开清理时凭 launched 发 /cancel 之前，先用已认证 /serverinfo 复核主机上
// 跑的还是不是「本会话启动的应用」：长时间暂停/后台期间别的设备可能已经接管了该
// 主机会话，这时按旧 launched 发 /cancel 会误停别人的会话。
//
// 跳过 cancel 只在「主机明确不是本会话」时才允许：
//   * 归属记录不是本会话 / 不是该 appId → reason=record-not-ours；
//   * 主机明确 FREE（Sunshine: currentgame==0）→ reason=host-free；
//   * 主机 BUSY 但 currentgame 明确是别的应用 → reason=other-app。
// serverinfo 读不到（超时/网络/TLS/认证）**不跳过**：一次抖动不能把「本会话刚
// launch 成功、用户正在断开」误判成别人的会话；照常尝试 cancel（cancel 失败只会
// 记日志）。BUSY 且 currentgame==0（刚启动/状态抖动）同样照常 cancel。
// 跳过时打一条带 current_game/appId/owned/reason 的 W 级日志，便于真机定位。
bool cancelHostSessionIfStillOurs(tg::sunshine::NvHttpClient& client,
                                  const SunshineOptions& options, int appId) {
  if (appId <= 0) return false;
  // 先读本会话的归属记录：serverinfo 失败时也要在日志里带上 owned。
  const int owned = ownedHostAppId(options.host, options.sessionId);
  const char* reason = nullptr;
  unsigned currentGame = 0;
  bool hostFree = false;
  std::string detail;
  try {
    const tg::sunshine::ServerInfo info = client.get_server_info_https();
    hostFree = !serverBusy(info);
    currentGame =
        info.current_game > 0 ? static_cast<unsigned>(info.current_game) : 0;
    if (owned != appId)
      reason = "record-not-ours";
    else if (hostFree)
      reason = "host-free";
    else if (currentGame != 0 && currentGame != static_cast<unsigned>(appId))
      reason = "other-app";
  } catch (const std::exception& error) {
    // 读不到主机状态：不能证明主机已经换了应用，按「仍可能是本会话」处理，照常
    // 尝试 cancel；把原因打进日志。
    detail = error.what();
  }
  if (reason != nullptr) {
    logWarn(formatText(
        "sunshine: host session no longer ours; not cancelling (current_game=%u "
        "appId=%u owned=%u reason=%s)",
        currentGame, static_cast<unsigned>(appId),
        static_cast<unsigned>(owned), reason));
    clearOwnedHostSession(options.host, options.sessionId);
    return false;
  }
  if (!detail.empty()) {
    // 复核失败但按裁决继续 cancel：记录原因，下一次真机日志能对上。
    logWarn(formatText(
        "sunshine: serverinfo unavailable (%s); cancelling the host session anyway "
        "(current_game=%u appId=%u owned=%u reason=serverinfo-unavailable)",
        detail.c_str(), currentGame, static_cast<unsigned>(appId),
        static_cast<unsigned>(owned)));
  }
  // 确认是本会话的会话（或无法证明不是）：cancel 前先作废归属记录（会话即将
  // 结束）；pin 不匹配等认证异常由 cancelServerSessionBestEffort 内部吞掉。
  clearOwnedHostSession(options.host, options.sessionId);
  cancelServerSessionBestEffort(client);
  return true;
}

// 主机正在运行的应用标题：/serverinfo 只给 currentgame 的 ID，标题从 /applist
// 里按 ID 找；查不到时退回 "#<id>"（不编造名称）。
std::string appNameForId(const std::vector<tg::sunshine::AppInfo>& apps, int appId) {
  for (size_t i = 0; i < apps.size(); ++i) {
    if (apps[i].id == appId && !apps[i].title.empty()) return apps[i].title;
  }
  if (appId <= 0) return "未知应用";
  return formatText("#%d", appId);
}

// confirm-required 的等待结果。Deny/TimedOut 都按契约「拒绝」收尾（不发 /cancel）。
enum ConfirmOutcome {
  ConfirmAllow = 0,
  ConfirmDeny = 1,
  ConfirmTimedOut = 2,
  ConfirmStopped = 3,
  ConfirmRestarted = 4,
  ConfirmBackground = 5
};

// 主机正在运行不是本客户端建立的会话：绝不自动 /cancel。发布 confirm-required
// （先填 confirm 对象、再切相位，UI 不会看到空对象）并等用户应答或 30 s 超时。
// 离开该相位的清理由调用方完成（setPhase 会清空 confirm 对象）。
ConfirmOutcome waitForSunshineConfirm(const SunshineHost& host, int generation,
                                      const std::string& runningApp,
                                      const std::string& runningAppName,
                                      const std::string& targetApp,
                                      const std::string& targetAppName) {
  const int kConfirmTimeoutMs = 30000;
  logWarn(formatText(
      "sunshine: host is running \"%s\" (not started by this client); asking the "
      "user before cancelling",
      runningAppName.c_str()));
  if (host.setConfirmRequired != nullptr)
    host.setConfirmRequired(host.user, generation, "cancel-and-start",
                            runningApp.c_str(), runningAppName.c_str(),
                            targetApp.c_str(), targetAppName.c_str(),
                            kConfirmTimeoutMs);
  setHostPhase(host, SunshinePhaseConfirmRequired, "", "none", 0);
  const std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() +
      std::chrono::milliseconds(kConfirmTimeoutMs);
  for (;;) {
    if (host.stopRequested(host.user)) return ConfirmStopped;
    if (host.generation != nullptr && host.generation(host.user) != generation)
      return ConfirmRestarted;
    if (host.appInBackground != nullptr && host.appInBackground(host.user))
      return ConfirmBackground;
    const int answer =
        host.takeConfirmAnswer != nullptr ? host.takeConfirmAnswer(host.user) : 0;
    if (answer > 0) {
      logWarn(formatText("sunshine: user %s cancelling the host session",
                         "confirmed"));
      return ConfirmAllow;
    }
    if (answer < 0) {
      logWarn("sunshine: user declined cancelling the host session");
      return ConfirmDeny;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      // 最后再取一次：应答可能刚好在截止前写入，不能把「已受理」的答案丢掉。
      const int lateAnswer =
          host.takeConfirmAnswer != nullptr ? host.takeConfirmAnswer(host.user) : 0;
      if (lateAnswer > 0) {
        logWarn(formatText("sunshine: user %s cancelling the host session",
                           "confirmed"));
        return ConfirmAllow;
      }
      if (lateAnswer < 0) {
        logWarn("sunshine: user declined cancelling the host session");
        return ConfirmDeny;
      }
      logWarn("sunshine: confirm-required timed out; not cancelling");
      return ConfirmTimedOut;
    }
    if (!host.sleepUnlessStopped(host.user, 100)) {
      if (host.stopRequested(host.user)) return ConfirmStopped;
      if (host.generation != nullptr && host.generation(host.user) != generation)
        return ConfirmRestarted;
    }
  }
}

// 轮询已认证的 HTTPS /serverinfo 直到服务端空闲：间隔 500ms、按 deadline 最多
// 10 秒（用时间而不是次数截止，单次探测自己也可能因为网络慢而耗时）。
// 返回 false 表示被 stop/换代打断、HTTPS 刷新失败，或 10 秒后仍 BUSY（未确认
// 空闲）。这些都要求停止本次控制操作，绝不拿明文或陈旧状态去 cancel/launch。
bool waitServerFree(tg::sunshine::NvHttpClient& client, const SunshineHost& host,
                    int generation, tg::sunshine::ServerInfo* info) {
  const std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    if (host.stopRequested(host.user)) return false;
    if (host.generation != nullptr && host.generation(host.user) != generation)
      return false;
    try {
      *info = client.get_server_info_https();
    } catch (const tg::sunshine::PinMismatchError&) {
      // 指纹不一致必须让整次连接失败，不能在这里被当成瞬时错误吞掉。
      throw;
    } catch (const tg::sunshine::NotPairedError&) {
      // 缺 pin 同属认证失败：保留类别，由外层进入配对界面。
      throw;
    } catch (const std::exception& error) {
      logWarn(std::string("sunshine: authenticated serverinfo refresh failed; "
                          "stopping this control operation: ") +
              error.what());
      return false;
    }
    if (!serverBusy(*info)) return true;
    if (!host.sleepUnlessStopped(host.user, 500)) return false;
  }
  logWarn("sunshine: host still busy after 10 s; not confirmed idle, stopping this "
          "control operation");
  return false;
}

// 分辨率跟随的续播（/resume）重试：停流后主机要先拆掉旧会话才会处理 /resume，
// 真机实测约 10.5 s；/launch 与 /resume 的 HTTP 读写超时由 nv_http 单独放宽到
// 30 s（kLaunchIoTimeoutMs），不再继承该 client 的 io_timeout_ms（首连 10000、
// 之后 5000，见 makeClientOptions）——旧值正好卡在「主机还没拆完旧会话」上，
// 一次超时就连锁到 cancel + launch（那时主机端口还没释放、RTSP 握手又连败
// ~20 s）。调用方仍给这次 /resume 一个专用 connect 超时（15000 ms）的 client，
// 这里再做有限重试。预算不能放大：主机其实已结束流时，重试白等的时间会直接加到
// 回退之前。
// 返回 false 表示被 stop/换代打断，调用方应立即结束本次尝试；预算（budgetMs）
// 或次数用尽时把最后一次的异常原样抛出，由调用方原有的 cancel + launch 兜底。
enum ResumeRetryOutcome {
  ResumeRetryOk = 0,           // /resume 成功
  ResumeRetryStopped = 1,      // 被 stop 打断
  ResumeRetryRestarted = 2,    // 被换代打断
  ResumeRetryKeepPaused = 3,   // 应用在后台（或再次转后台）：保持暂停
  ResumeRetryFailed = 4        // 前台情况下重试用尽/失败，由调用方回退
};

bool resumeGenerationExpired(const SunshineHost& host, int generation) {
  return host.generation != nullptr && host.generation(host.user) != generation;
}

bool resumeForeground(const SunshineHost& host) {
  return host.confirmForeground == nullptr || host.confirmForeground(host.user);
}

// 分辨率跟随/暂停续播的 /resume 重试：停流后主机要先拆掉旧会话才会处理
// /resume，真机实测约 10.5 s；/resume 的读写超时由 nv_http 固定为 30 s，这里
// 再做有限重试。每次**实际发包前**核对三件事：stop/换代归属、应用是否仍在前台
// （后台 -> KeepPaused，绝不发请求）、以及重试预算（睡醒后可能已过 deadline）。
// 预算不能放大：主机其实已结束流时，重试白等的时间会直接加到回退之前。
ResumeRetryOutcome resumeWithRetry(const SunshineHost& host, int generation,
                                   tg::sunshine::NvHttpClient& client,
                                   const tg::sunshine::LaunchOptions& options,
                                   tg::sunshine::SessionLaunch* launch,
                                   int budgetMs, const char* tag,
                                   const char* progressText,
                                   std::string* errorText) {
  const int kMaxAttempts = 8;
  const std::chrono::steady_clock::time_point start =
      std::chrono::steady_clock::now();
  const std::chrono::steady_clock::time_point deadline =
      start + std::chrono::milliseconds(budgetMs);
  for (int attempt = 1;; ++attempt) {
    if (host.stopRequested(host.user)) return ResumeRetryStopped;
    if (resumeGenerationExpired(host, generation)) return ResumeRetryRestarted;
    // 每次实际发包前核对意图：后台时 confirmForeground 会登记
    // streamPaused=true，调用方据此转回暂停等待。
    if (!resumeForeground(host)) return ResumeRetryKeepPaused;
    // 睡醒后重试的截止时间复核：已经到点就绝不再发一次完整请求。
    if (attempt > 1 && std::chrono::steady_clock::now() >= deadline)
      return ResumeRetryFailed;
    try {
      *launch = client.resume(options);
      // D3: the HTTP round trip can take the whole /resume timeout (30 s, see
      // nv_http kLaunchIoTimeoutMs). A stop, a manual reconnect or a background
      // transition that arrived meanwhile owns this attempt: discard the result
      // instead of starting a stream that no longer belongs to the current state.
      if (host.stopRequested(host.user)) return ResumeRetryStopped;
      if (resumeGenerationExpired(host, generation))
        return ResumeRetryRestarted;
      if (!resumeForeground(host)) return ResumeRetryKeepPaused;
      const long long elapsedMs = static_cast<long long>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - start).count());
      logWarn(formatText("sunshine: %s via /resume ok (attempt %d, %lld ms)", tag,
                         attempt, elapsedMs));
      return ResumeRetryOk;
    } catch (const tg::sunshine::PinMismatchError&) {
      throw;  // 指纹不一致由调用边界处理（绝不降级为 cancel + launch）
    } catch (const tg::sunshine::NotPairedError&) {
      throw;  // 缺 pin 同属认证失败：保留类别，外层进入配对界面
    } catch (const std::exception& error) {
      // 终审第 3 项：请求在飞的时候 stop/换代发生，这次异常不属于本代，
      // 直接丢弃（调用方按 stop/换代处理），不进入重试或 cancel+launch。
      if (host.stopRequested(host.user)) return ResumeRetryStopped;
      if (resumeGenerationExpired(host, generation))
        return ResumeRetryRestarted;
      // 首次失败后回后台：不要继续在后台重试。
      if (!resumeForeground(host)) return ResumeRetryKeepPaused;
      if (errorText != nullptr) *errorText = error.what();
      const std::chrono::steady_clock::time_point now =
          std::chrono::steady_clock::now();
      const long long elapsedMs = static_cast<long long>(
          std::chrono::duration_cast<std::chrono::milliseconds>(now - start)
              .count());
      const long long leftMs = static_cast<long long>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count());
      logWarn(formatText(
          "sunshine: %s /resume failed (attempt %d, %lld ms elapsed, %lld ms "
          "left): %s",
          tag, attempt, elapsedMs, leftMs > 0 ? leftMs : 0, error.what()));
      // 重试预算：首次尝试总是允许；之后每次重试必须能容下完整的 500ms
      // 重试间隔，否则不再发（避免截止前 100ms 失败、睡完又发一次完整请求）。
      if (now + std::chrono::milliseconds(500) >= deadline ||
          attempt >= kMaxAttempts)
        return ResumeRetryFailed;
      setHostPhase(host, SunshinePhaseReconnecting, progressText, "network", 500);
      // sleepUnlessStopped() 在「手动换代」时也返回 false（它同时是
      // forceReconnect 的唤醒点）。不能一律当成停止：换代要丢弃结果、不
      // cancel、交给调用方进入新 attempt；只有真正 stop 才是 Stopped。
      if (!host.sleepUnlessStopped(host.user, 500)) {
        return host.stopRequested(host.user) ? ResumeRetryStopped
                                             : ResumeRetryRestarted;
      }
    }
  }
}

enum ResumeStreamOutcome {
  ResumeStreamOk = 0,          // /resume 成功，*launch 有效
  ResumeStreamStopped = 1,     // 被 stop 打断：调用方走停止清理（尽力 /cancel）
  ResumeStreamRestarted = 2,   // 被换代打断：丢弃结果，不 cancel、不领 continuation
  ResumeStreamKeepPaused = 3,  // 应用在后台：保持暂停，绝不发新请求
  ResumeStreamFailed = 4       // 前台情况下重试用尽/失败，调用方回退 cancel + launch
};

// 停流后的续播公共路径（/resume + resumeWithRetry + 专用 connect 超时 client）。
// 「分辨率跟随」与「应用回前台」两条路径共用它，失败出口仍是调用方的
// cancel + launch；tag 只影响 W 级日志（"resize" / "paused stream"）。
// 每个出口在产生调用方可见副作用之前复核 stop / generation / 后台意图：
// 停止交给调用方的关闭清理，换代只丢弃结果，后台保持暂停。
ResumeStreamOutcome resumeStoppedStream(
    const SunshineHost& host, int generation, const SunshineOptions& current,
    uint16_t savedHttpsPort, const tg::sunshine::LaunchOptions& options,
    const char* tag, const char* progressText,
    tg::sunshine::SessionLaunch* launch) {
  const std::chrono::steady_clock::time_point start =
      std::chrono::steady_clock::now();
  std::string retryError;
  try {
    const uint16_t httpsPort =
        savedHttpsPort != 0
            ? savedHttpsPort
            : (current.port > 5 && current.port - 5 <= 65535
                   ? static_cast<uint16_t>(current.port - 5)
                   : 0);
    std::unique_ptr<tg::sunshine::NvHttpClient> resumeClient(
        new tg::sunshine::NvHttpClient(
            makeClientOptions(current, httpsPort, 15000)));
    const ResumeRetryOutcome retry =
        resumeWithRetry(host, generation, *resumeClient, options, launch, 12000,
                        tag, progressText, &retryError);
    if (retry == ResumeRetryKeepPaused) return ResumeStreamKeepPaused;
    if (retry == ResumeRetryStopped) return ResumeStreamStopped;
    if (retry == ResumeRetryRestarted) return ResumeStreamRestarted;
    if (retry == ResumeRetryFailed) {
      if (host.stopRequested(host.user)) return ResumeStreamStopped;
      if (resumeGenerationExpired(host, generation))
        return ResumeStreamRestarted;
      if (!resumeForeground(host)) return ResumeStreamKeepPaused;
      const long long failedMs = static_cast<long long>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - start).count());
      logWarn(formatText(
          "sunshine: %s /resume failed after %lld ms (%s); falling back to "
          "cancel + launch",
          tag, failedMs,
          retryError.empty() ? "resume retry budget exhausted"
                             : retryError.c_str()));
      return ResumeStreamFailed;
    }
    // ResumeRetryOk：再复核一次归属与意图（HTTP 返回后状态可能已变化）。
    if (host.stopRequested(host.user)) return ResumeStreamStopped;
    if (resumeGenerationExpired(host, generation))
      return ResumeStreamRestarted;
    if (!resumeForeground(host)) return ResumeStreamKeepPaused;
    const long long resumeMs = static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count());
    logWarn(formatText(
        "sunshine: %s via /resume ok in %lld ms; starting new stream", tag,
        resumeMs));
    return ResumeStreamOk;
  } catch (const tg::sunshine::PinMismatchError&) {
    throw;
  } catch (const tg::sunshine::NotPairedError&) {
    throw;  // 缺 pin 同属认证失败：保留类别，外层进入配对界面
  } catch (const std::exception& error) {
    // 异常出口先复核归属与意图，再决定是否记「失败并回退」。
    if (host.stopRequested(host.user)) return ResumeStreamStopped;
    if (resumeGenerationExpired(host, generation)) return ResumeStreamRestarted;
    if (!resumeForeground(host)) return ResumeStreamKeepPaused;
    const long long failedMs = static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count());
    logWarn(formatText(
        "sunshine: %s /resume failed after %lld ms (%s); falling back to "
        "cancel + launch",
        tag, failedMs, error.what()));
    return ResumeStreamFailed;
  }
}

// /launch 发出前发布「正在主机上启动应用…」：主机拉起应用实测要 9–10 秒，这段
// 时间相位是 connecting、error 为空，界面只能显示「连接中」。/launch 失败/超时的
// 既有错误文案会覆盖它；/resume 路径不调用（续播很快，分辨率重启有自己的文案）。
void announceHostAppLaunch(const SunshineHost& host) {
  setHostPhase(host, SunshinePhaseConnecting, "正在主机上启动应用…", "none", 0);
}

// 发 /launch（或 /resume）之前先登记「本会话正在主机上启动这个应用」：主机拉起
// 应用实测要 9–10 秒，即使 /launch 的读写超时已放宽到 30 秒，读超时仍可能发生。
// 超时说明请求很可能已经到达主机、应用正在启动，这时**保留**归属记录，重连看到
// BUSY+同 appId+本会话记录就走 /resume，不再弹「结束并启动」。
// 明确失败（服务端 HTTP/XML 错误、认证失败、其它非超时错误）→ 撤销这次登记；
// launch/resume 的异常原样上抛。
tg::sunshine::SessionLaunch requestSessionLaunch(
    tg::sunshine::NvHttpClient& client, const SunshineOptions& session, int appId,
    const tg::sunshine::LaunchOptions& options, bool resumeRequest) {
  recordOwnedHostSession(session.host, session.sessionId, appId);
  try {
    tg::sunshine::SessionLaunch result =
        resumeRequest ? client.resume(options) : client.launch(options);
    // 成功：把归属记录收敛为「本会话 + 该 appId」。超时前的 tentative 登记本来
    // 就在，这里再写一次是防御性的——保证无论哪条路径拿到会话，断开复核时记录都
    // 属于本会话，不会因中途的清理竞态丢掉。
    recordOwnedHostSession(session.host, session.sessionId, appId);
    return result;
  } catch (const tg::sunshine::NvTimeoutError&) {
    logWarn(formatText(
        "sunshine: %s request timed out after %d ms; keeping the ownership record "
        "for resume",
        resumeRequest ? "resume" : "launch", tg::sunshine::kLaunchIoTimeoutMs));
    throw;
  } catch (...) {
    clearOwnedHostSession(session.host, session.sessionId);
    throw;
  }
}

// cancel -> 等空闲 -> 启动。cancel 后若服务端仍指向同一个应用，用 /resume 接管
// （参数与 /launch 相同），否则 /launch。返回 false 表示被 stop/换代打断；内部
// launch/resume 的异常原样抛出，调用方只会兜底一次。
// announceLaunch 的含义见 pickAndLaunchApp：只在真正发 /launch 的分支发布
// 「正在主机上启动应用…」，/resume 接管不发布。
bool cancelAndStartApp(tg::sunshine::NvHttpClient& client, const SunshineHost& host,
                       int generation, const SunshineOptions& session,
                       const tg::sunshine::LaunchOptions& options, int appId,
                       tg::sunshine::ServerInfo info,
                       tg::sunshine::SessionLaunch* launch, bool* resumed,
                       bool announceLaunch) {
  if (resumed != nullptr) *resumed = false;
  // 终审第 1 项：应用在后台时绝不 cancel / launch；返回 false 让调用方按
  // aborted 结束本次尝试（回到循环顶部的后台闸门等待回前台）。
  if (host.appInBackground != nullptr && host.appInBackground(host.user)) {
    logWarn("sunshine: application is in the background; not cancelling or launching");
    return false;
  }
  if (!cancelServerSessionActive(client)) {
    // 主动 cancel 失败：主机可能仍持有旧会话，停止后续 resume/launch。
    logWarn("sunshine: cancel failed; not continuing with resume/launch");
    return false;
  }
  if (!waitServerFree(client, host, generation, &info)) return false;
  if (host.appInBackground != nullptr && host.appInBackground(host.user)) {
    logWarn("sunshine: application went to the background while waiting; not launching");
    return false;
  }
  if (info.current_game == appId) {
    *launch = requestSessionLaunch(client, session, appId, options,
                                   /*resumeRequest=*/true);
    if (resumed != nullptr) *resumed = true;
    logWarn("sunshine: resumed the app that was already running on the host");
  } else {
    if (announceLaunch) announceHostAppLaunch(host);
    *launch = requestSessionLaunch(client, session, appId, options,
                                   /*resumeRequest=*/false);
  }
  return true;
}

enum PickLaunchOutcome {
  PickLaunchStarted = 0,
  PickLaunchAborted = 1,    // stop 或换代：调用方结束/重启本次尝试
  PickLaunchNoApps = 2,     // /applist 为空
  PickLaunchCancelled = 3   // confirm-required 被拒绝/超时：本次连接以
                            // disconnected + errorCode=cancelled 结束，不发 /cancel
};

// 选应用并通过 /launch（或 /resume）启动，处理三件事：
//   * 应用 ID 缓存：本会话首次匹配到的应用缓存在 cachedAppId 里，重连不再拉
//     /applist（实测一次 HTTPS 往返约 5 s）；只有 launch 用缓存 ID 报 404/400
//     「应用不存在」时才重新拉一次 applist 并重试一次。
//   * 主机残留会话的所有权（S-M1 / X1 / X3）：
//       - BUSY 且运行的是目标应用、并且是本机建立过该会话（有本机归属记录）→
//         /resume 接管（原流程，不询问用户）；
//       - 其它情况（别的应用，或同应用但无法确认归属）→ 绝不自动 /cancel：
//         进入 confirm-required，等用户 resolveSunshineConfirm() 或 30 s 超时；
//       - 只有用户 allow=true 后才调用一次 cancelAndStartApp（/cancel + 等空闲 +
//         /launch 或 /resume）。
//   * 缓存 ID 失效时重拉 applist 再试一次。
// 返回 PickLaunchAborted 表示被 stop/换代/后台打断；PickLaunchCancelled 表示
// 用户拒绝或超时（*cancelReason 是主机上正在运行的应用名）。异常原样抛出。
// announceLaunch：首连/手动重连（本次尝试以 connecting 起步）传 true——真正发
// /launch 之前（含 cancelAndStartApp 里的 /launch）发布「正在主机上启动应用…」；
// 自动重连窗口（相位 reconnecting）与分辨率/暂停续播传 false，不覆盖各自的文案。
PickLaunchOutcome pickAndLaunchApp(
    const SunshineHost& host, int generation, tg::sunshine::NvHttpClient& client,
    const SunshineOptions& options, tg::sunshine::ServerInfo* info,
    std::vector<tg::sunshine::AppInfo>* apps, int* cachedAppId,
    std::string* cachedTitle, tg::sunshine::LaunchOptions* launchOptions,
    tg::sunshine::SessionLaunch* launch, bool* resumed,
    std::string* cancelReason, bool announceLaunch) {
  if (*cachedAppId == 0) {
    *apps = client.get_app_list();
    const tg::sunshine::AppInfo* app = pickApp(*apps, options.app);
    if (app == nullptr) return PickLaunchNoApps;
    *cachedAppId = app->id;
    *cachedTitle = app->title;
  }
  launchOptions->app_id = *cachedAppId;
  if (host.setAppTitle != nullptr)
    host.setAppTitle(host.user, generation, cachedTitle->c_str());

  int busyRetry = 0;
  int appRefresh = 0;
  // 配对前那次 /serverinfo 可能已过期；/launch 报 already running 时也要重读。
  bool refreshInfo = serverBusy(*info);
  for (;;) {
    // 忙时只用已认证 HTTPS 重新读一次再决定 resume/confirm。刷新失败则停止本次
    // 控制操作（尤其不能用明文或陈旧状态去 cancel）。
    if (refreshInfo) {
      refreshInfo = false;
      try {
        *info = client.get_server_info_https();
      } catch (const tg::sunshine::PinMismatchError&) {
        throw;
      } catch (const tg::sunshine::NotPairedError&) {
        throw;  // 缺 pin：保留类别，外层进入配对界面
      } catch (const std::exception& error) {
        logWarn(std::string("sunshine: authenticated serverinfo refresh failed; "
                            "stopping this control operation: ") +
                error.what());
        return PickLaunchAborted;
      }
    }
    const bool busy = serverBusy(*info);
    const bool sameApp = busy && info->current_game == *cachedAppId;
    // 只有「目标应用正在跑」且本会话建立过该会话（归属记录的持有者是本会话）才
    // 允许 /resume 接管；本会话的 /resume 续播凭据走上面的快路径，不经过这里。
    const bool owned =
        sameApp && ownedHostAppId(options.host, options.sessionId) == *cachedAppId;
    // 主机空闲、在跑别的应用、或归属无法确认：本会话的归属记录不再成立（只清
    // 本会话自己的记录，别的会话的记录不动）。
    if (!owned) clearOwnedHostSession(options.host, options.sessionId);
    *resumed = owned;
    // 终审第 1 项：控制面期间转入后台时不要再 resume/launch（尤其不能
    // cancel+launch）。返回 aborted 让外层回到后台闸门等待回前台。
    if (host.appInBackground != nullptr && host.appInBackground(host.user)) {
      logWarn("sunshine: application is in the background; not launching the app");
      return PickLaunchAborted;
    }
    try {
      if (*resumed) {
        // 同一个应用还在跑、且是本机建立的会话：/resume 接管续播，参数相同。
        *launch = client.resume(*launchOptions);
        // 续播成功：确保归属记录仍是「本会话 + 该 appId」（断开复核的依据）。
        recordOwnedHostSession(options.host, options.sessionId, *cachedAppId);
      } else if (busy) {
        // 主机在跑别的应用，或同应用但无法确认归属：绝不自动 /cancel。
        const std::string runningName = appNameForId(*apps, info->current_game);
        const std::string targetName =
            cachedTitle->empty() ? options.app : *cachedTitle;
        const ConfirmOutcome confirm = waitForSunshineConfirm(
            host, generation, runningName, runningName, targetName, targetName);
        if (confirm == ConfirmBackground) {
          // 离开 confirm-required（清空 confirm 对象），把控制权交回循环顶部的
          // 后台闸门，回前台后重新走这次控制面。
          setHostPhase(host, SunshinePhaseConnecting, "", "none", 0);
          return PickLaunchAborted;
        }
        if (confirm == ConfirmStopped || confirm == ConfirmRestarted)
          return PickLaunchAborted;
        if (confirm != ConfirmAllow) {
          // 用户拒绝或 30 s 超时：本次连接以 disconnected/cancelled 结束。
          if (cancelReason != nullptr) *cancelReason = runningName;
          return PickLaunchCancelled;
        }
        // 用户已明确允许：只在这里执行一次 /cancel（+ 等空闲 + /launch 或 /resume）。
        setHostPhase(host, SunshinePhaseConnecting, "正在结束主机上的应用…", "none", 0);
        if (!cancelAndStartApp(client, host, generation, options, *launchOptions,
                               *cachedAppId, *info, launch, resumed,
                               announceLaunch))
          return PickLaunchAborted;
        return PickLaunchStarted;
      } else {
        // 发 /launch 前先登记归属（tentative）：主机拉起应用要 9–10 秒，若 HTTP
        // 读超时，重连看到 BUSY+同应用仍能凭本会话记录 /resume 而不是弹确认。
        if (announceLaunch) announceHostAppLaunch(host);
        *launch = requestSessionLaunch(client, options, *cachedAppId,
                                       *launchOptions, /*resumeRequest=*/false);
      }
      return PickLaunchStarted;
    } catch (const tg::sunshine::NvError& error) {
      if (!*resumed && busyRetry == 0 && launchAlreadyRunning(error)) {
        // state 标记与实际不一致：主机上确实有应用在跑。重读一次已认证
        // serverinfo 后按上面的归属规则处理——绝不再自动 cancel。
        ++busyRetry;
        refreshInfo = true;
        logWarn("sunshine: launch reported an app already running; re-reading the "
                "host state instead of cancelling");
        continue;
      }
      if (appRefresh == 0 && *cachedAppId != 0 &&
          (error.nv_status_code() == 404 || error.http_status() == 404)) {
        // 缓存的应用 ID 已被服务端拒绝（应用列表变了）：重新拉一次再试一次。
        ++appRefresh;
        logWarn("sunshine: cached app id rejected by launch; refreshing app list once");
        *apps = client.get_app_list();
        const tg::sunshine::AppInfo* app = pickApp(*apps, options.app);
        if (app == nullptr) return PickLaunchNoApps;
        *cachedAppId = app->id;
        *cachedTitle = app->title;
        launchOptions->app_id = *cachedAppId;
        if (host.setAppTitle != nullptr)
          host.setAppTitle(host.user, generation, cachedTitle->c_str());
        continue;
      }
      throw;
    }
  }
}

// ---------------------------------------------------------------------------
// 串流阶段（LiStartConnection 及其等待/停止）
// ---------------------------------------------------------------------------
struct MediaOutcome {
  MediaOutcome()
      : stopped(false), connected(false), restart(false), resize(false),
        paused(false), resizeWidth(0), resizeHeight(0), terminationCode(0),
        pictureMs(0), failedStage(0), failedStageError(0) {}
  bool stopped;    // 宿主已要求停止
  bool connected;  // LiStartConnection 成功过
  bool restart;    // generation 变化（手动重连），应立即进入下一次尝试
  bool resize;     // 客户端请求按新尺寸重启（窗口调整分辨率）
  bool paused;     // 应用退到后台：已主动停流，等回前台续播（不发 /cancel）
  int resizeWidth;
  int resizeHeight;
  std::string text;  // 启动失败或终止原因
  int terminationCode;        // common-c 终止错误码（0 / -1 = 主机结束类）
  unsigned long long pictureMs;  // 本次会话正常画面持续时长（0 = 从未有画面）
  int failedStage;            // LiStartConnection 失败的阶段（0 = 不是阶段失败）
  int failedStageError;       // 该阶段的 common-c/errno 错误码（0 = 无）
};

// 在 stop 可打断的前提下最多等 timeoutMs 拿到进程级串流槽，避免两条 Sunshine
// 会话同时驱动 common-c 的全局状态。返回 false 表示没拿到（stop、换代或超时）。
bool acquireStreamSlot(const SunshineHost& host, int generation, int timeoutMs) {
  const std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (!g_streamMutex.try_lock()) {
    if (host.stopRequested(host.user)) return false;
    // 手动重连（换代）也要中断等待：旧 attempt 已经不属于当前代。
    if (host.generation != nullptr && host.generation(host.user) != generation)
      return false;
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return true;
}

// RTSP 握手失败里「主机还没就绪」这一类：TCP 连接被拒/超时。common-c 把 connect
// 的 errno 直接当作 stageFailed 的错误码（RtspConnection.c:414），所以 Sunshine
// 的应用还没拉起 RTSP 端口时通常就是 ECONNREFUSED；其它失败类型（RTSP 状态码、
// 主机不可达、编解码协商失败等）保持原规则。
bool rtspFailureIsHostNotReady(const MediaOutcome& outcome) {
  if (outcome.failedStage != STAGE_RTSP_HANDSHAKE) return false;
  const int code = outcome.failedStageError;
  return code == ECONNREFUSED || code == ETIMEDOUT;
}

// 「画面已稳定 >= 3000 ms」的一次性回调（runMediaStream 流运行中触发，见其参数）。
typedef void (*PictureStableCallback)(void* ctx, unsigned long long stableMs);

MediaOutcome runMediaStream(const SunshineHost& host, const SunshineOptions& options,
                            const std::string& appVersion,
                            const std::string& gfeVersion, int codecSupport,
                            const std::string& sessionUrl,
                             const std::string& rikey, uint32_t rikeyid,
                             int generation, PictureStableCallback onPictureStable,
                             void* onPictureStableCtx) {
  MediaOutcome outcome;
  // 「画面已稳定 >= 3 s」只在流运行中判定一次（首个非黑帧——没有则首个解码帧
  // ——到现在 >= 3000 ms），命中即回调一次，之后不再重复。不依赖任何返回路径，
  // 暂停/主动停流/换代时同样已经触发过。
  bool pictureStableNoted = onPictureStable == nullptr;
  auto notePictureStable = [&]() {
    if (pictureStableNoted) return;
    const unsigned long long firstNonBlack = g_media.pictureFirstNonBlackMs.load();
    const unsigned long long first =
        firstNonBlack != 0 ? firstNonBlack : g_media.pictureFirstFrameMs.load();
    if (first == 0) return;
    const unsigned long long stableMs = monotonicMillis() - first;
    if (stableMs < 3000) return;
    pictureStableNoted = true;
    onPictureStable(onPictureStableCtx, stableMs);
  };

  uint8_t key[16];
  std::memset(key, 0, sizeof(key));
  if (!parseHexBytes(rikey, key, sizeof(key))) {
    outcome.text = "launch 返回的 rikey 不是 32 位十六进制";
    return outcome;
  }
  // 服务端把 rikeyid 当大端 32 位数读：IV 前 4 字节 = rikeyid 大端，其余 0。
  char iv[16];
  std::memset(iv, 0, sizeof(iv));
  iv[0] = static_cast<char>((rikeyid >> 24) & 0xFF);
  iv[1] = static_cast<char>((rikeyid >> 16) & 0xFF);
  iv[2] = static_cast<char>((rikeyid >> 8) & 0xFF);
  iv[3] = static_cast<char>(rikeyid & 0xFF);

  if (!acquireStreamSlot(host, generation, 10000)) {
    if (host.stopRequested(host.user)) {
      outcome.stopped = true;
    } else if (host.generation != nullptr &&
               host.generation(host.user) != generation) {
      // S-M3：等槽期间用户手动换代：旧 attempt 的结果直接丢弃。
      outcome.restart = true;
    } else {
      outcome.text = "已有另一个 Sunshine 串流在运行（moonlight-common-c 是进程级单例）";
    }
    return outcome;
  }
  // 从这一行起独占串流槽；下面的 return 都走这个 unique_lock 的析构。
  std::unique_lock<std::timed_mutex> slot(g_streamMutex, std::adopt_lock);

  // /launch 到拿到串流槽之间也可能发生手动换代：此时绝不能带着旧代身份起流。
  if (host.generation != nullptr && host.generation(host.user) != generation) {
    logWarn("sunshine: launch result discarded (generation changed)");
    outcome.restart = true;
    return outcome;
  }

  std::unique_ptr<SunshineVideoSink> video(SunshineVideoSink::create());
  std::unique_ptr<SunshineAudioSink> audio(SunshineAudioSink::create());

  MediaContext& media = g_media;
  media.host = &host;
  media.generation = generation;
  media.video = video.get();
  media.audio = audio.get();
  // 录制用的会话 id：写回调把本应播放的 PCM 按这个 id 送给录制。
  audio->setSessionId(options.sessionId);
  // 会话级用户静音：拷贝标记并使新 sink 立刻按当前值静音（空指针 = 不静音）。
  // 运行中的切换由 audioDecodeCallback 按音频包应用。
  media.audioMuted = options.audioMuted;
  const bool initialMuted = options.audioMuted && options.audioMuted->load();
  audio->setMuted(initialMuted);
  media.audioMuteApplied.store(initialMuted);
  media.started.store(false);
  media.terminated.store(false);
  media.terminationCode.store(0);
  media.failedStage.store(0);
  media.failedStageError.store(0);
  // 画面全黑检测也按尝试复位；真正的计时起点在 videoSetupCallback。
  media.pictureFrameMs.store(0);
  media.pictureFirstNonBlackMs.store(0);
  media.pictureLastNonBlackMs.store(0);
  media.pictureFirstFrameMs.store(0);
  media.pictureBlackStartMs.store(0);
  media.terminationPictureMs.store(0);
  media.currentStage.store(0);
  media.firstFrameTimeoutLogged.store(false);
  media.rttAvgMs.store(0);
  media.rttMinMs.store(0);
  media.rttValid.store(false);
  {
    std::lock_guard<std::mutex> lock(g_gamepad.mutex);
    g_gamepad.arrived = false;
    g_gamepad.hasLast = false;
    g_gamepad.updates = 0;
    g_gamepad.lastButtons = 0;
  }
  media.input.reset();
  {
    std::lock_guard<std::mutex> lock(media.textMutex);
    media.terminationText.clear();
  }

  SunshineFrameSink frameSink;
  frameSink.user = const_cast<SunshineHost*>(&host);
  frameSink.resize = [](void* user, int frameGeneration, int width, int height) {
    const SunshineHost* sinkHost = static_cast<const SunshineHost*>(user);
    if (sinkHost->resizeFrame != nullptr)
      sinkHost->resizeFrame(sinkHost->user, frameGeneration, width, height);
  };
  frameSink.commit = [](void* user, int frameGeneration,
                        const SunshineRect* rects, size_t count, int width,
                        int height) {
    const SunshineHost* sinkHost = static_cast<const SunshineHost*>(user);
    if (sinkHost->commitFrame != nullptr)
      sinkHost->commitFrame(sinkHost->user, frameGeneration, rects, count,
                            width, height);
  };
  // 零拷贝（Surface 模式）桥接：视频 sink 只会转调宿主的同名回调，宿主不实现时
  // 视频路径回退 Buffer 模式。
  frameSink.acquireExternalSource = [](void* user, int frameGeneration,
                                       unsigned int* textureId,
                                       void** nativeWindow) -> bool {
    const SunshineHost* sinkHost = static_cast<const SunshineHost*>(user);
    if (sinkHost->acquireExternalSource == nullptr) return false;
    return sinkHost->acquireExternalSource(sinkHost->user, frameGeneration, textureId,
                                           nativeWindow);
  };
  frameSink.setSourceSize = [](void* user, int frameGeneration, int width, int height) {
    const SunshineHost* sinkHost = static_cast<const SunshineHost*>(user);
    if (sinkHost->setSourceSize != nullptr)
      sinkHost->setSourceSize(sinkHost->user, frameGeneration, width, height);
  };
  frameSink.releaseExternalSource = [](void* user, int frameGeneration) {
    const SunshineHost* sinkHost = static_cast<const SunshineHost*>(user);
    if (sinkHost->releaseExternalSource != nullptr)
      sinkHost->releaseExternalSource(sinkHost->user, frameGeneration);
  };
  video->bindFrameSink(frameSink, generation);

  const int videoFormats = chooseVideoFormats(options, static_cast<uint32_t>(codecSupport));
  if (videoFormats == 0) {
    outcome.text = "没有可用的视频格式（设备无 H.264/HEVC 硬解且未指定 sunshineFormats）";
    return outcome;
  }

  SERVER_INFORMATION serverInfo;
  LiInitializeServerInformation(&serverInfo);
  serverInfo.address = options.host.c_str();
  serverInfo.serverInfoAppVersion = appVersion.c_str();
  serverInfo.serverInfoGfeVersion = gfeVersion.empty() ? nullptr : gfeVersion.c_str();
  serverInfo.rtspSessionUrl = sessionUrl.c_str();
  serverInfo.serverCodecModeSupport = codecSupport;

  STREAM_CONFIGURATION streamConfig;
  LiInitializeStreamConfiguration(&streamConfig);
  streamConfig.width = options.width;
  streamConfig.height = options.height;
  streamConfig.fps = options.fps;
  streamConfig.bitrate = options.bitrate;
  // moonlight-qt：1392 字节视频包，远端/局域网由 common-c 的 STREAM_CFG_AUTO 判定。
  streamConfig.packetSize = 1392;
  streamConfig.streamingRemotely = STREAM_CFG_AUTO;
  streamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
  streamConfig.supportedVideoFormats = videoFormats;
  streamConfig.clientRefreshRateX100 = 0;
  streamConfig.colorSpace = COLORSPACE_REC_709;
  streamConfig.colorRange = COLOR_RANGE_LIMITED;
  streamConfig.encryptionFlags = options.encryption ? ENCFLG_ALL : ENCFLG_NONE;
  std::memcpy(streamConfig.remoteInputAesKey, key, sizeof(streamConfig.remoteInputAesKey));
  std::memcpy(streamConfig.remoteInputAesIv, iv, sizeof(streamConfig.remoteInputAesIv));

  DECODER_RENDERER_CALLBACKS videoCallbacks;
  LiInitializeVideoCallbacks(&videoCallbacks);
  videoCallbacks.setup = videoSetupCallback;
  videoCallbacks.submitDecodeUnit = videoSubmitCallback;
  videoCallbacks.stop = videoStopCallback;
  // 硬件解码器是异步出帧的（submitDecodeUnit 只是把解码单元交给 AVCodec），
  // 但 common-c 的同步回调语义仍然成立：返回 DR_OK 表示这一帧已经收下，像素在
  // AVCodec 输出回调线程里经 SunshineVideoSink 交给宿主。capabilities=0 表示
  // 不用拉模式；输入队列有界（满了返回 DR_NEED_IDR），所以不做参考帧失效。
  videoCallbacks.capabilities = 0;

  AUDIO_RENDERER_CALLBACKS audioCallbacks;
  LiInitializeAudioCallbacks(&audioCallbacks);
  audioCallbacks.init = audioInitCallback;
  audioCallbacks.decodeAndPlaySample = audioDecodeCallback;
  audioCallbacks.stop = audioStopCallback;
  // 音频实现按 opusConfig->samplesPerFrame 解码，能处理任意帧长，所以声明
  // CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION：服务端可以根据网络状况调整
  // Opus 帧长（比如 10ms/20ms 混用）而不必退回到最短帧，音质与码率控制都更好。
  // 刻意不设 CAPABILITY_SLOW_OPUS_DECODER——那一位会让服务端按「解码器很慢」
  // 降级（加长帧时长/牺牲音质），本实现的解码是实时拉模式，不需要也不应该降级。
  audioCallbacks.capabilities = CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION;

  CONNECTION_LISTENER_CALLBACKS connectionCallbacks;
  LiInitializeConnectionCallbacks(&connectionCallbacks);
  connectionCallbacks.stageStarting = stageStartingCallback;
  connectionCallbacks.stageComplete = stageCompleteCallback;
  connectionCallbacks.stageFailed = stageFailedCallback;
  connectionCallbacks.connectionStarted = connectionStartedCallback;
  connectionCallbacks.connectionTerminated = connectionTerminatedCallback;
  connectionCallbacks.logMessage = logMessageCallback;
  connectionCallbacks.setHdrMode = setHdrModeCallback;
  connectionCallbacks.rumble = rumbleCallback;
  connectionCallbacks.rumbleTriggers = rumbleTriggersCallback;

  logWarn(formatText(
      "sunshine connecting: host=%s, mode=%dx%dx%d, %d kbps, formats=%s, "
      "encryption=%s, appversion=%s",
      options.host.c_str(), options.width, options.height, options.fps,
      options.bitrate, videoFormatsText(videoFormats).c_str(),
      options.encryption ? "all" : "none", appVersion.c_str()));

  media.active.store(true);

  // 看门狗：LiStartConnection 内的握手可能阻塞数秒（RTSP/enet 重试）。common-c
  // 文档给的跨线程中止手段只有 LiInterruptConnection()；LiStopConnection() 由会话
  // 线程在启动返回后自己调用。
  const std::chrono::steady_clock::time_point streamStart =
      std::chrono::steady_clock::now();
  std::atomic<bool> startReturned(false);
  std::thread watchdog;
  try {
    watchdog = std::thread([&host, &startReturned, &media, streamStart, generation]() {
      while (!startReturned.load()) {
        if (host.stopRequested(host.user)) {
          LiInterruptConnection();
          return;
        }
        // S-M3：握手中用户手动重连（换代）同样必须立即打断，旧代握手的结果
        // （成功或失败）都不能进入新 attempt。
        if (host.generation != nullptr && host.generation(host.user) != generation) {
          LiInterruptConnection();
          return;
        }
        // launch 后 5 秒还没连上：打一行 W 级日志说明卡在哪个阶段（RTSP/控制流/
        // 视频），否则真机上只能看到黑屏，不知道慢在哪。只打一次。
        if (!media.started.load() && !media.firstFrameTimeoutLogged.load()) {
          const long long elapsedMs = static_cast<long long>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - streamStart).count());
          if (elapsedMs >= 5000) {
            media.firstFrameTimeoutLogged.store(true);
            const int stage = media.currentStage.load();
            logWarn(formatText(
                "sunshine: no first frame %lld ms after launch; setup at stage %s "
                "(stage %d), established=0",
                elapsedMs, LiGetStageName(stage), stage));
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
    });
  } catch (...) {
    // No watchdog means a stop could not interrupt a blocked handshake, so do
    // not start at all. Clearing active first keeps late callbacks away from
    // the sinks that are about to be released.
    media.active.store(false);
    outcome.text = "无法创建 Sunshine 串流看门狗线程";
    return outcome;
  }

  const int startResult = LiStartConnection(
      &serverInfo, &streamConfig, &connectionCallbacks, &videoCallbacks,
      &audioCallbacks, nullptr, 0, nullptr, 0);
  startReturned.store(true);
  if (watchdog.joinable()) watchdog.join();

  if (startResult != 0) {
    // 启动失败：LiStartConnection 的 Cleanup 已经调过一次 LiStopConnection()，
    // 再调一次是空操作（stage 已回到 0），与实验客户端一致。
    LiStopConnection();
    media.active.store(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    // 失败阶段与 common-c/errno 错误码必须一起带出 runMediaStream：调用方用它们
    // 区分「RTSP 握手时主机还没就绪（连接被拒/超时）」和别的启动失败（契约 C）。
    // 这一路径在成功路径之前 return，不填的话 rtspFailureIsHostNotReady() 永远
    // 匹配不到。
    outcome.failedStage = media.failedStage.load();
    outcome.failedStageError = media.failedStageError.load();
    if (host.stopRequested(host.user)) {
      outcome.stopped = true;
      return outcome;
    }
    // S-M3：握手失败时用户已经手动换代——这次失败属于旧代，丢弃结果（不设
    // 失败阶段/文案），交给外层按换代进入新 attempt。
    if (host.generation != nullptr && host.generation(host.user) != generation) {
      logWarn("sunshine: launch result discarded (generation changed)");
      outcome.restart = true;
      return outcome;
    }
    const int failedStage = outcome.failedStage;
    if (failedStage != 0) {
      unsigned int portFlags = LiGetPortFlagsFromStage(failedStage);
      char ports[128];
      ports[0] = '\0';
      LiStringifyPortFlags(portFlags, ", ", ports, sizeof(ports));
      outcome.text = formatText(
          "Sunshine 串流启动失败（阶段「%s」，错误码 %d%s%s）",
          LiGetStageName(failedStage), outcome.failedStageError,
          ports[0] != '\0' ? "，可能被占用的端口：" : "", ports);
    } else {
      outcome.text = formatText("Sunshine 串流启动失败（LiStartConnection 返回 %d）",
                                startResult);
    }
    return outcome;
  }

  // S-M3：握手成功返回时用户已经手动换代。旧代结果必须丢弃：拆掉刚建立的流、
  // 不进入等待/输入阶段，也不发布 connected（connectionStartedCallback 已代次
  // 守卫），交给外层按换代开始新 attempt。归属记录保留，新 attempt 可 /resume。
  if (host.generation != nullptr && host.generation(host.user) != generation) {
    logWarn("sunshine: launch result discarded (generation changed)");
    if (g_media.started.load()) sunshineReleaseGamepad();
    LiStopConnection();
    media.active.store(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    outcome.restart = true;
    return outcome;
  }

  outcome.connected = true;

  // 上一次后台事件可能发生在连接/续播途中（暂停请求在非 connected 相位只记
  // 意图、不排队）：连上后立刻按暂停处理，绝不让新流在后台跑起来。输入线程
  // 即使已经建立，也会在下面的 teardown 里退出。
  // 只做**一次** desk 锁内的 confirmForeground 裁决：它为真→前台，照常继续；
  // 为假→仍在后台，同时已登记 streamPaused=true（之后的前台事件能排 resume），
  // 这时才拆流进入暂停等待。不能再先读 appInBackground 再忽略返回值：前台
  // 可能恰好在两步之间清掉后台位，导致等一个已经错过的前台事件。
  if (host.confirmForeground != nullptr && !host.confirmForeground(host.user)) {
    logWarn(
        "sunshine: stream connected while the application is in the background; "
        "pausing immediately");
    setHostPhase(host, SunshinePhaseConnected, "已暂停（应用在后台）", "none", 0);
    outcome.paused = true;
  }

  // 输入线程：10ms 节拍把共享队列翻译成 Moonlight 输入事件。它只调用宿主的
  // drainInput（取会话 input 锁、换出队列、逐条回调），不碰会话线程的 socket。
  const unsigned appliedRelease = host.prepareInput != nullptr
                                      ? host.prepareInput(host.user)
                                      : 0;
  unsigned applied = appliedRelease;
  SunshineInputSink inputSink;
  inputSink.ctx = &media.input;
  inputSink.pointer = [](void* ctx, int x, int y, int mask) {
    static_cast<InputTranslator*>(ctx)->pointer(x, y, mask);
  };
  inputSink.key = [](void* ctx, int keysym, int pressed) {
    static_cast<InputTranslator*>(ctx)->key(keysym, pressed);
  };
  inputSink.clipboard = [](void* ctx, const char* text) {
    static_cast<InputTranslator*>(ctx)->clipboard(text);
  };
  inputSink.text = [](void* ctx, const std::string& text) {
    static_cast<InputTranslator*>(ctx)->text(text);
  };
  inputSink.release = [](void* ctx) { static_cast<InputTranslator*>(ctx)->release(); };

  std::atomic<bool> inputDone(false);
  std::thread inputThread;
  try {
    inputThread = std::thread(
        [&host, &media, &inputSink, &applied, &inputDone, streamStart, generation]() {
      int ticks = 0;
      int cursorToggleLogs = 0;
      while (!inputDone.load()) {
        if (host.stopRequested(host.user) || media.terminated.load()) break;
        // drainInput() 内部逐条调用 sink -> LiSend*，返回即已发出；这里紧接着只做
        // 2 ms 的兜底轮询等待（不做任何额外 sleep 或攒批），把输入延迟压到最低。
        if (host.drainInput != nullptr)
          host.drainInput(host.user, &inputSink, &applied);
        // 主机光标切换（本地光标模式）：Sunshine input.cpp apply_shortcut 只在
        // shortcutFlags == SHORTCUT 时翻转全局 display_cursor，而 shortcutFlags
        // 是由「修饰键本身」的按下/抬起事件经 update_shortcutFlags 维护的。只发
        // 一个带修饰位标记的 N 键不会触发快捷键，N 还会被传给桌面。所以这里按
        // 真实按键顺序模拟：Ctrl↓ Alt↓ Shift↓ N↓ N↑ Shift↑ Alt↑ Ctrl↑。
        // 必须在输入流就绪后发送，所以放在这里（2 ms 节拍）；任一步返回非 0 立即
        // 中止并保持待发，下一 tick 重试。该路径直接调用 LiSendKeyboardEvent、
        // 不经过 InputTranslator::key()，因此不会污染它对修饰键/按下键的跟踪。
        if (host.takeCursorHiddenRequest != nullptr) {
          bool hidden = false;
          if (host.takeCursorHiddenRequest(host.user, &hidden)) {
            struct ChordStep {
              short key;
              char action;
              char modifiers;
            };
            const ChordStep steps[] = {
                {0x11, KEY_ACTION_DOWN, static_cast<char>(MODIFIER_CTRL)},
                {0x12, KEY_ACTION_DOWN,
                 static_cast<char>(MODIFIER_CTRL | MODIFIER_ALT)},
                {0x10, KEY_ACTION_DOWN,
                 static_cast<char>(MODIFIER_CTRL | MODIFIER_ALT | MODIFIER_SHIFT)},
                {0x4E, KEY_ACTION_DOWN,
                 static_cast<char>(MODIFIER_CTRL | MODIFIER_ALT | MODIFIER_SHIFT)},
                {0x4E, KEY_ACTION_UP,
                 static_cast<char>(MODIFIER_CTRL | MODIFIER_ALT | MODIFIER_SHIFT)},
                {0x10, KEY_ACTION_UP,
                 static_cast<char>(MODIFIER_CTRL | MODIFIER_ALT)},
                {0x12, KEY_ACTION_UP, static_cast<char>(MODIFIER_CTRL)},
                {0x11, KEY_ACTION_UP, static_cast<char>(0)},
            };
            const size_t stepCount = sizeof(steps) / sizeof(steps[0]);
            std::string codes;
            size_t failedStep = stepCount;
            for (size_t i = 0; i < stepCount; ++i) {
              const int result = LiSendKeyboardEvent(
                  steps[i].key, steps[i].action, steps[i].modifiers);
              codes += formatText("%s%d", i == 0 ? "" : "/", result);
              if (result != 0) {
                failedStep = i;
                break;  // 中止：保持待发，下一 tick 重试整串
              }
            }
            if (failedStep == stepCount) {
              logWarn(formatText(
                  "sunshine: host cursor %s (Ctrl+Alt+Shift+N, rc=%s)",
                  hidden ? "hidden" : "shown", codes.c_str()));
              if (host.noteCursorHidden != nullptr)
                host.noteCursorHidden(host.user, generation, hidden);
            } else if (cursorToggleLogs < 3) {
              ++cursorToggleLogs;
              logWarn(formatText(
                  "sunshine: host cursor toggle aborted at step %llu (rc=%s); "
                  "will retry",
                  static_cast<unsigned long long>(failedStep), codes.c_str()));
            }
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        // 连上了但 5 秒还没有任何解码帧：打一行 W 级日志（只打一次），说明卡在
        // 视频阶段，而不是让用户对着黑屏猜。
        if (!media.firstFrameTimeoutLogged.load() &&
            media.pictureFrameMs.load() == 0) {
          const long long elapsedMs = static_cast<long long>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - streamStart).count());
          if (media.started.load() && elapsedMs >= 5000) {
            media.firstFrameTimeoutLogged.store(true);
            const int stage = media.currentStage.load();
            logWarn(formatText(
                "sunshine: established but no decoded frame %lld ms after launch; "
                "last stage %s (stage %d)",
                elapsedMs, LiGetStageName(stage), stage));
          }
        }
        // 每 5 秒打一次媒体计数（只读计数，不含任何画面内容）。2 ms 节拍下
        // 2500 个 tick = 5 秒。
        if (++ticks % 2500 == 0 && media.video != nullptr) {
          const SunshineVideoStats videoStats = media.video->stats();
          const SunshineAudioStats audioStats =
              media.audio != nullptr ? media.audio->stats() : SunshineAudioStats();
          const SunshinePictureStatus picture = sunshinePictureStatus();
          // 媒体统计也走 W：手机上默认看不到 D 级，无法确认帧/音频/重连计数。
          // 限频不变（每 500 个 10ms 节拍 = 5 秒一次）。
          logWarn(formatText(
              "sunshine media: frames=%llu (idr %llu), video bytes=%llu, audio "
              "packets=%llu, audio bytes=%llu, black=%llums, last frame=%llums, "
              "autoReconnects=%d",
              videoStats.frames, videoStats.idrFrames, videoStats.bytes,
              audioStats.packets, audioStats.bytes, picture.blackMs,
              picture.lastFrameAgeMs, g_autoReconnects.load()));
          // 输入延迟窗口（入队 -> LiSend* 返回）与网络 RTT 一起放进下面的 perf
          // 行，方便一行对照「鼠标传递延迟」和「画面延迟」。LiGetEstimatedRttInfo
          // 只能在 LiStartConnection()/LiStopConnection() 之间调用（输入线程正好
          // 只在这个窗口里运行）；它内部是 ENet 统计的 trylock + 原子缓存，不阻塞。
          const InputWindowStats inputStats = media.input.takeStats();
          uint32_t rttMs = 0;
          uint32_t rttVarianceMs = 0;
          const bool rttOk = LiGetEstimatedRttInfo(&rttMs, &rttVarianceMs);
          std::string rttText = "n/a";
          if (rttOk) {
            // 接口只给 avg 与 variance（enet roundTripTime/Variance，毫秒），没有
            // 单独的 min：本窗口最小估计取 max(0, avg - variance)，并保留本次串流
            // 观察到的最小值。
            const unsigned int minEstimate =
                rttMs > rttVarianceMs ? rttMs - rttVarianceMs : 0;
            const unsigned int previousMin = media.rttMinMs.load();
            const unsigned int sessionMin =
                previousMin == 0 ? minEstimate : std::min(previousMin, minEstimate);
            media.rttAvgMs.store(rttMs);
            media.rttMinMs.store(sessionMin);
            media.rttValid.store(true);
            rttText = formatText("%u/%u", rttMs, sessionMin);
          }
          // 视频链路分段耗时（同一 5 秒窗口，avg/p95 毫秒）：
          //   解码侧（sunshine_video.cxx）netToSubmit / submitToOutput / convert /
          //     commit 与 in/dec 帧率；
          //   渲染侧（render.cxx）实际上屏帧率 out、取帧滞后 lag、取帧到 swap 返回
          //     的 swap；Surface（零拷贝）源下 lag=帧可用->UpdateSurfaceImage，
          //     swap=UpdateSurfaceImage->swap，surface=帧可用->swap（另含 vsync 等待）。
          // 两边都是进程级只读快照，读它不阻塞解码或渲染线程。
          const SunshineVideoPerf videoPerf = sunshineVideoPerf();
          const RenderFramePerf renderPerf = renderFramePerf();
          // 主机/客户端时钟偏移估计值本身：滑动最小值会把整条链路上均匀增大的
          // 延迟抵消掉（captureToSwap 因此可能一直很小），所以把它和本窗口
          // (receiveTimeUs - presentationTimeUs) 的新增样本均值单独打出来，
          // 看它是否随会话时间变大。绝对值没有意义（主机时间戳以流开始为零点），
          // 只有同一条流内随时间的变化有意义。
          const std::string offsetText =
              videoPerf.hostClockOffsetValid
                  ? formatText("%.1f", videoPerf.hostClockOffsetMs)
                  : std::string("n/a");
          const std::string rxPtsText =
              videoPerf.rxMinusPtsSamples != 0
                  ? formatText("%.1f", videoPerf.rxMinusPtsMsAvg)
                  : std::string("n/a");
          // 显示帧年龄：有 PTS 回查样本时打 behind/submitToShow，只有单调时钟
          // 解释时打 bufAge；都没有写 n/a。
          std::string displayAgeText;
          if (renderPerf.submitToShowSamples != 0) {
            displayAgeText = formatText(
                "behind=%.1f/%.1f submitToShow=%.1f/%.1f",
                renderPerf.displayBehindMsAvg, renderPerf.displayBehindMsP95,
                renderPerf.submitToShowMsAvg, renderPerf.submitToShowMsP95);
          } else if (renderPerf.bufferAgeSamples != 0) {
            displayAgeText =
                formatText("bufAge=%.1f/%.1f", renderPerf.bufferAgeMsAvg,
                           renderPerf.bufferAgeMsP95);
          } else {
            displayAgeText = "n/a";
          }
          logWarn(formatText(
              "sunshine perf: rtt=%s inputLag=%.2f/%.2f "
              "in=%.1ffps dec=%.1ffps out=%.1ffps "
              "netToSubmit=%.1f/%.1f submitToOutput=%.1f/%.1f convert=%.1f/%.1f "
              "commit=%.1f/%.1f lag=%.1f/%.1f swap=%.1f/%.1f surface=%.1f/%.1f "
              "captureToSwap=%.1f/%.1f receiveToSwap=%.1f/%.1f "
              "offset=%s rxPts=%s %s "
              "(avg/p95 ms, latency=%s, window=%llums, dropped=%llu, "
              "drained=%llu, sendCalls=%llu sendFail=%llu%s)",
              rttText.c_str(), inputStats.avgMs, inputStats.p95Ms,
              videoPerf.inFps, videoPerf.decFps, renderPerf.outFps,
              videoPerf.netToSubmitAvgMs, videoPerf.netToSubmitP95Ms,
              videoPerf.submitToOutputAvgMs, videoPerf.submitToOutputP95Ms,
              videoPerf.convertAvgMs, videoPerf.convertP95Ms,
              videoPerf.commitAvgMs, videoPerf.commitP95Ms,
              renderPerf.lagAvgMs, renderPerf.lagP95Ms,
              renderPerf.pickupToSwapAvgMs, renderPerf.pickupToSwapP95Ms,
              renderPerf.frameAvailableToSwapAvgMs,
              renderPerf.frameAvailableToSwapP95Ms, renderPerf.captureToSwapAvgMs,
              renderPerf.captureToSwapP95Ms, renderPerf.receiveToSwapAvgMs,
              renderPerf.receiveToSwapP95Ms,
              offsetText.c_str(), rxPtsText.c_str(), displayAgeText.c_str(),
              renderPerf.latencySource == 1 ? "pts"
              : (renderPerf.latencySource == 2 ? "recv" : "none"),
              videoPerf.windowMs, videoPerf.droppedUnits,
              renderPerf.framesDroppedByDrain, inputStats.sendCalls,
              inputStats.sendFail,
              rttOk ? "" : ", rtt unavailable (ENet stats not ready yet)"));
          // 鼠标按键窗口汇总：真实按下/抬起、releaseEpoch/失焦合成的抬起、纯移动
          // 事件次数。只做日志，用来排查「按住移动时锁定丢失」这类多余按键问题。
          // 手柄窗口汇总：本次窗口内的状态更新次数与最后一次按钮位图。NAPI 线程
          // 直接写（同一把锁），这里取走并清零。
          unsigned long long padUpdates = 0;
          uint32_t padButtons = 0;
          {
            std::lock_guard<std::mutex> lock(g_gamepad.mutex);
            padUpdates = g_gamepad.updates;
            padButtons = g_gamepad.lastButtons;
            g_gamepad.updates = 0;
          }
          logWarn(formatText("sunshine gamepad: updates=%llu lastButtons=0x%08X",
                             padUpdates, padButtons));
          const MouseWindowStats mouseStats = media.input.takeMouseStats();
          logWarn(formatText(
              "sunshine mouse: press=%llu release=%llu releaseSynth=%llu "
              "moveEvents=%llu",
              mouseStats.press, mouseStats.release, mouseStats.releaseSynth,
              mouseStats.moveEvents));
        }
      }
        });
  } catch (...) {
    // Degraded but safe: keep the stream, drop the input for this attempt. The
    // stream slot and every sink stay owned by this thread, so nothing dangles.
    logWarn("sunshine: cannot create the input thread; input disabled for this stream");
  }

  // 连接期间的等待循环：停止、对端终止、换代（手动重连）、分辨率调整或
  // 应用退到后台的暂停请求。
  int pollTicks = 0;
  while (!outcome.paused && !host.stopRequested(host.user) &&
         !media.terminated.load()) {
    const int currentGeneration =
        host.generation != nullptr ? host.generation(host.user) : generation;
    if (currentGeneration != generation) {
      outcome.restart = true;
      break;
    }
    // 每 200ms（20 个 10ms 节拍）取一次客户端请求。
    if (++pollTicks >= 20) {
      pollTicks = 0;
      notePictureStable();
      // 应用整体退到后台：主动停流，但**不发 /cancel**（主机上的应用继续运行），
      // 会话保持 connected（statusJson 的 streamPaused=true），由外层循环等待
      // 回前台后的续播请求。停流顺序与外层 resize 分支完全一致。
      if (host.takePauseRequest != nullptr && host.takePauseRequest(host.user)) {
        // 仲裁（终审第 2 项）：取到暂停后立刻再读一次真实终止。主机可能刚好
        // 结束串流并已回调 terminated；此时这次暂停不成立，必须沿真实终止路径
        // 返回，否则回前台会把主机已结束的应用重新 /resume 起来。
        // LiStopConnection() 自身不会触发该回调：common-c 在它入口就把
        // alreadyTerminated 置真（Connection.c:69-71、158-170），本地的主动
        // 停流不会被当成对端终止。
        if (media.terminated.load()) {
          logWarn(formatText(
              "sunshine: pause request dropped; the stream terminated concurrently "
              "(code %d)",
              media.terminationCode.load()));
          break;
        }
        logWarn(
            "sunshine: pause requested; stopping the stream for the background "
            "application");
        setHostPhase(host, SunshinePhaseConnected, "已暂停（应用在后台）", "none", 0);
        outcome.paused = true;
        break;
      }
      // 客户端主动分辨率请求。take 之后请求槽处于 in-flight，处理期间再来的
      // 请求只覆盖待发槽（最后一个生效），下一次轮询会再处理——与 RDP 的请求槽
      // 语义一致。
      if (host.takeDesktopSizeRequest != nullptr) {
        int resizeWidth = 0;
        int resizeHeight = 0;
        if (host.takeDesktopSizeRequest(host.user, &resizeWidth, &resizeHeight)) {
          if (resizeWidth == options.width && resizeHeight == options.height) {
            // 和当前流尺寸相同：不需要重启，直接 ack。
            if (host.finishDesktopSizeRequest != nullptr)
              host.finishDesktopSizeRequest(host.user, generation, resizeWidth,
                                            resizeHeight, true);
          } else {
            // 立即进入 reconnecting（适配层在 take 时已写好 resize 标记）；真正的
            // 停流/重新 launch 由外层循环完成。
            logWarn(formatText("sunshine: resize request %dx%d (current %dx%d)",
                               resizeWidth, resizeHeight, options.width,
                               options.height));
            setHostPhase(host, SunshinePhaseReconnecting,
                         "正在按窗口调整分辨率…", "none", 0);
            outcome.resize = true;
            outcome.resizeWidth = resizeWidth;
            outcome.resizeHeight = resizeHeight;
            break;
          }
        }
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  // 停止/断开/换代：若本次已把手柄「插上」主机，补一条 mask=0 的空事件移除，
  // 避免主机端留下一个一直按住的虚拟手柄。
  if (g_media.started.load()) sunshineReleaseGamepad();

  inputDone.store(true);
  if (inputThread.joinable()) inputThread.join();
  // 刚过 3 s 就被终止的流：退出轮询后再判一次，不让清零依赖终止回调。
  notePictureStable();

  // stop 路径：会话线程自己拆流（LiStopConnection 会 LiInterruptConnection()、
  // 停并 join 视频/音频线程），随后宿主才允许释放本对象。
  LiStopConnection();
  media.active.store(false);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  // 终审第 2 项的后备仲裁：如果真实终止回调在「取暂停」之后、停流之前到达，
  // 这次暂停必须让位给真实终止（terminated 只会由对端终止回调写入；
  // LiStopConnection 自身不会触发它，见上面的 alreadyTerminated 说明）。
  if (outcome.paused && media.terminated.load()) {
    logWarn(formatText(
        "sunshine: pause superseded by the concurrent stream termination (code %d)",
        media.terminationCode.load()));
    outcome.paused = false;
  }

  outcome.stopped = host.stopRequested(host.user);
  {
    std::lock_guard<std::mutex> lock(media.textMutex);
    outcome.text = media.terminationText;
  }
  if (outcome.text.empty())
    outcome.text = "串流已结束";
  // 终止原因与「本次会话是否交付过画面」（connectionTerminated 时的快照）。
  outcome.terminationCode = media.terminationCode.load();
  outcome.pictureMs = media.terminationPictureMs.load();
  outcome.failedStage = media.failedStage.load();
  outcome.failedStageError = media.failedStageError.load();
  return outcome;
}

}  // namespace

// 输入队列延迟样本：由 diagnostics.cxx 的 drain 适配层在每次 sink 调用（即
// LiSend* 返回）之后调用，入参是「入队 -> 发送返回」的微秒数。只在后端输入线程
// 上调用，所以直接写 InputTranslator 的窗口，不加锁。
void sunshineNoteInputQueueLag(unsigned long long lagUs) {
  if (!g_media.active.load()) return;
  g_media.input.noteLag(lagUs);
}

namespace {

// 发送手柄状态（调用方已持 g_gamepad.mutex）：与上次完全相同不重发；成功后
// 记录 last 并累加 updates。`sent`（可空）回传是否真的发了一个包。
bool sendGamepadStateLocked(uint32_t buttons, uint8_t leftTrigger,
                            uint8_t rightTrigger, short lx, short ly, short rx,
                            short ry, bool* sent) {
  if (g_gamepad.hasLast && buttons == g_gamepad.lastButtons &&
      leftTrigger == g_gamepad.lastLeftTrigger &&
      rightTrigger == g_gamepad.lastRightTrigger && lx == g_gamepad.lastLeftX &&
      ly == g_gamepad.lastLeftY && rx == g_gamepad.lastRightX &&
      ry == g_gamepad.lastRightY) {
    if (sent != nullptr) *sent = false;
    return true;  // 与上次完全相同的状态：不重复发送
  }
  const int result = LiSendMultiControllerEvent(
      0, 0x0001, static_cast<int>(buttons), leftTrigger, rightTrigger, lx, ly, rx,
      ry);
  if (result != 0) {
    logWarn(formatText("sunshine gamepad: state send failed (%d)", result));
    if (sent != nullptr) *sent = false;
    return false;
  }
  g_gamepad.hasLast = true;
  g_gamepad.lastButtons = buttons;
  g_gamepad.lastLeftTrigger = leftTrigger;
  g_gamepad.lastRightTrigger = rightTrigger;
  g_gamepad.lastLeftX = lx;
  g_gamepad.lastLeftY = ly;
  g_gamepad.lastRightX = rx;
  g_gamepad.lastRightY = ry;
  ++g_gamepad.updates;
  if (sent != nullptr) *sent = true;
  return true;
}

}  // namespace

// 手柄透传：NAPI 线程直接调用。见 sunshine_backend.h 的说明。
bool sunshineSendGamepad(uint32_t buttons, uint8_t leftTrigger,
                         uint8_t rightTrigger, int leftStickX, int leftStickY,
                         int rightStickX, int rightStickY) {
  if (!g_media.active.load() || !g_media.started.load()) return false;
  const short lx = static_cast<short>(std::max(-32768, std::min(32767, leftStickX)));
  const short ly = static_cast<short>(std::max(-32768, std::min(32767, leftStickY)));
  const short rx = static_cast<short>(std::max(-32768, std::min(32767, rightStickX)));
  const short ry = static_cast<short>(std::max(-32768, std::min(32767, rightStickY)));
  std::lock_guard<std::mutex> lock(g_gamepad.mutex);
  if (!g_gamepad.arrived) {
    const int result = LiSendControllerArrivalEvent(
        0, 0x0001, LI_CTYPE_XBOX, kGamepadArrivalButtons,
        kGamepadArrivalCapabilities);
    if (result != 0) {
      logWarn(formatText("sunshine gamepad: arrival failed (%d); will retry", result));
      return false;
    }
    g_gamepad.arrived = true;
    logWarn("sunshine gamepad: arrival (controller 0, Xbox, analog triggers + rumble)");
  }
  return sendGamepadStateLocked(buttons, leftTrigger, rightTrigger, lx, ly, rx, ry,
                                nullptr);
}

bool sunshineReleaseGamepadButtons() {
  if (!g_media.active.load() || !g_media.started.load()) return false;
  std::lock_guard<std::mutex> lock(g_gamepad.mutex);
  // 未 arrival：什么都不发，绝不触发 arrival（主机不会因重新到达而卡许可查询）。
  if (!g_gamepad.arrived) return true;
  bool sent = false;
  const bool ok = sendGamepadStateLocked(0, 0, 0, 0, 0, 0, 0, &sent);
  if (ok && sent) {
    logWarn("sunshine gamepad: buttons released (controller 0)");
  }
  return ok;
}

bool sunshineReleaseGamepad() {
  if (!g_media.active.load() || !g_media.started.load()) return false;
  std::lock_guard<std::mutex> lock(g_gamepad.mutex);
  if (!g_gamepad.arrived) return true;
  const int result = LiSendMultiControllerEvent(0, 0x0000, 0, 0, 0, 0, 0, 0, 0);
  g_gamepad.arrived = false;
  g_gamepad.hasLast = false;
  if (result == 0) {
    logWarn("sunshine gamepad: removed (controller 0)");
  } else {
    logWarn(formatText("sunshine gamepad: removal failed (%d)", result));
  }
  return result == 0;
}

// 当前串流最近一次采到的网络 RTT（毫秒）与本串流观察到的最小估计；还没采到
// （ENet 统计未就绪 / 未连接）时返回 false。NAPI 线程可调用，只读原子量。
bool sunshineRttStatus(unsigned int* avgMs, unsigned int* minMs) {
  if (!g_media.rttValid.load()) return false;
  if (avgMs != nullptr) *avgMs = g_media.rttAvgMs.load();
  if (minMs != nullptr) *minMs = g_media.rttMinMs.load();
  return true;
}

// 本次串流的累计媒体计数（statusJson.perf 的 videoBytes/videoFrames/audio*）。
// 返回值语义：true 表示本次连接尝试已创建媒体槽、计数有效（槽在起流前创建、
// LiStopConnection 之后才释放，只在计数被 stop() 清零后归 0）；false 表示当前
// 没有串流槽（未 setup / 已停止），此时全部输出置 0。视频槽或音频槽单独为空
// （理论上不会发生，两者同点创建）时对应部分输出 0，不影响返回值。只通过各
// sink 已有的 stats() 快照入口读取（内部短暂持锁拷贝计数），不新增锁。
bool sunshineMediaStats(unsigned long long* videoBytes,
                        unsigned long long* videoFrames,
                        unsigned long long* audioBytes,
                        unsigned long long* audioPackets,
                        unsigned long long* audioLostPackets) {
  if (g_media.video == nullptr && g_media.audio == nullptr) {
    if (videoBytes != nullptr) *videoBytes = 0;
    if (videoFrames != nullptr) *videoFrames = 0;
    if (audioBytes != nullptr) *audioBytes = 0;
    if (audioPackets != nullptr) *audioPackets = 0;
    if (audioLostPackets != nullptr) *audioLostPackets = 0;
    return false;
  }
  const SunshineVideoStats video =
      g_media.video != nullptr ? g_media.video->stats() : SunshineVideoStats();
  const SunshineAudioStats audio =
      g_media.audio != nullptr ? g_media.audio->stats() : SunshineAudioStats();
  if (videoBytes != nullptr) *videoBytes = video.bytes;
  if (videoFrames != nullptr) *videoFrames = video.frames;
  if (audioBytes != nullptr) *audioBytes = audio.bytes;
  if (audioPackets != nullptr) *audioPackets = audio.packets;
  if (audioLostPackets != nullptr) *audioLostPackets = audio.lostPackets;
  return true;
}

// 视频解码回调线程每帧上报一次（见 sunshine_backend.h）。这里只写原子时间戳：
// 不读时钟、不加锁，所以对解码线程的开销是一次 store。
void sunshineNoteVideoLuma(unsigned long long frameTimeMs, bool black) {
  MediaContext& media = g_media;
  if (!media.active.load()) return;
  media.pictureFrameMs.store(frameTimeMs);
  if (media.pictureFirstFrameMs.load() == 0)
    media.pictureFirstFrameMs.store(frameTimeMs);
  // 非黑帧把「连续全黑/无帧」的起点推进到这一刻；黑帧不动它，时长自然增长。
  // 同时记下首个与最近一个非黑帧的时刻，终止时用两者的差衡量「正常画面持续了
  // 多久」（只有视频输出回调线程会调这里，先读后写不需要 CAS）。
  if (!black) {
    if (media.pictureFirstNonBlackMs.load() == 0)
      media.pictureFirstNonBlackMs.store(frameTimeMs);
    media.pictureLastNonBlackMs.store(frameTimeMs);
  }
}

// 状态读取方（statusJson 的 NAPI 线程）在读取时换算时长；时间戳都是进程级原子
// 量，因此这里不需要任何锁，也不会和视频回调线程互相等待。
SunshinePictureStatus sunshinePictureStatus() {
  SunshinePictureStatus status;
  if (!g_media.active.load()) return status;
  const unsigned long long now = monotonicMillis();
  const unsigned long long frameMs = g_media.pictureFrameMs.load();
  const unsigned long long lastNonBlack = g_media.pictureLastNonBlackMs.load();
  const unsigned long long blackStart = g_media.pictureBlackStartMs.load();
  // blackMs 从最近一次非黑帧（本次尝试从未出现非黑帧时是 video setup）起算：
  // 全黑帧持续到达、或者根本没有帧，它都会增长；任何非黑帧都把它清零。
  const unsigned long long baseline = lastNonBlack != 0 ? lastNonBlack : blackStart;
  if (baseline != 0) status.blackMs = now - baseline;
  if (frameMs != 0) {
    status.lastFrameAgeMs = now - frameMs;
  } else if (baseline != 0) {
    // 本次尝试还没有任何帧：从视频 setup 起算「没有画面」的时长。
    status.lastFrameAgeMs = now - baseline;
  }
  return status;
}

enum ProbeOutcome {
  ProbeOk = 0,
  ProbeNeedPair = 1,  // HTTPS 返回 401/403：客户端证书不再被接受（确定性失败）
  ProbeStopped = 2    // stop 或换代
};

// 重连专用 /serverinfo 探测：只用 HTTPS 快路径（单次 5 s 超时），失败退避 1 s
// 重试、最多持续 60 s；只有拿到确定答案才离开：
//   * 成功；* 401/403（证书不再被接受，交给配对流程）；* stop/换代。
// 超时/网络类失败不再退回「明文 + HTTPS」的长探测——真机上正是那一步多花了 20 s。
ProbeOutcome probeHttpsWithRetry(const SunshineHost& host, int generation,
                                 tg::sunshine::NvHttpClient& client,
                                 tg::sunshine::ServerInfo* info) {
  const std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(60);
  int tries = 0;
  // 缓存端口连续失败时给一次有界的重新发现机会：明文探测重新拿 HttpsPort，并用
  // pin 校验的 HTTPS 确认。只做一次，避免长期停在 network 重试。
  bool rediscovered = false;
  for (;;) {
    if (host.stopRequested(host.user)) return ProbeStopped;
    if (host.generation != nullptr && host.generation(host.user) != generation)
      return ProbeStopped;
    std::string errorText;
    try {
      *info = client.get_server_info_https();
      if (tries > 0)
        logWarn(formatText("sunshine: HTTPS serverinfo succeeded after %d retries", tries));
      return ProbeOk;
    } catch (const tg::sunshine::PinMismatchError&) {
      throw;  // 指纹不一致：交给外层统一自动恢复（删记录 -> 换证书 -> 重新配对）
    } catch (const tg::sunshine::NotPairedError&) {
      // 该 host 在本机没有 pin：快路径无法认证，补一次完整探测（明文拿 HttpsPort 与
      // appversion）后进入配对流程。
      return ProbeNeedPair;
    } catch (const tg::sunshine::NvError& error) {
      // 未授权：HTTP 401/403，或 HTTP 2xx + XML status_code 401/403。
      // HTTP 500 + XML 403 只是服务端错误，不转配对。
      const int http = error.http_status();
      const bool http_unauthorized = http == 401 || http == 403;
      const bool xml_unauthorized =
          http >= 200 && http < 300 &&
          (error.nv_status_code() == 401 || error.nv_status_code() == 403);
      if (http_unauthorized || xml_unauthorized) return ProbeNeedPair;
      errorText = error.what();
    } catch (const std::exception& error) {
      errorText = error.what();
    }
    ++tries;
    if (std::chrono::steady_clock::now() >= deadline) {
      logWarn(formatText("sunshine: serverinfo still unreachable after 60 s (%s)",
                         errorText.c_str()));
      throw tg::sunshine::NvError(
          "60 秒内无法连接 Sunshine 服务端（" + errorText + "）", 0, -1, "", "");
    }
    if (!rediscovered && tries >= 3) {
      rediscovered = true;
      logWarn("sunshine: cached HTTPS port keeps failing; rediscovering the server");
      try {
        const tg::sunshine::ServerInfoProbe full = client.get_server_info();
        if (full.https_ok) {
          *info = full.https;
          logWarn(formatText("sunshine: rediscovered HTTPS serverinfo on port %u",
                             static_cast<unsigned>(client.current_https_port())));
          return ProbeOk;
        }
        if (full.https_unpaired) return ProbeNeedPair;
        errorText = full.http_ok ? std::string("HTTPS serverinfo unavailable")
                                 : (!full.http_error.empty() ? full.http_error
                                                             : full.https_error);
      } catch (const tg::sunshine::PinMismatchError&) {
        throw;
      } catch (const tg::sunshine::NotPairedError&) {
        return ProbeNeedPair;
      } catch (const std::exception& error) {
        errorText = error.what();
      }
    }
    logWarn(formatText(
        "sunshine: serverinfo probe failed (try %d): %s; retry in 1000 ms", tries,
        errorText.c_str()));
    if (!host.sleepUnlessStopped(host.user, 1000)) return ProbeStopped;
  }
}

// S-M2：自动重连统一预算。除用户停止、认证类失败（PinMismatch/NotPaired）、
// 配对流程（有自己的 3 次换码上限）、用户明确取消，以及 RTSP「主机未就绪」
// （走自己的 90 秒预算，只有该预算耗尽才计一次）外，任何导致重试的失败都计入
// 这里：首次失败起 60 秒内最多自动重连 3 次，两个上限先到者为准。手动重连、
// 换代、或画面稳定 >= 3 s 时 reset()（握手成功本身不清零）。RTSP「主机未就绪」
// 等待期间 60 秒窗口暂停计时。attempts 只用于日志/退避，不表示「第几次尝试」。
struct AutoReconnectBudget {
  static const int kMaxAttempts = 3;
  static const int kWindowMs = 60000;

  void reset() {
    attempts = 0;
    started = false;
    windowPaused = false;
  }

  bool exhausted() {
    if (!started) return false;
    return attempts >= kMaxAttempts || windowExpired();
  }

  // 60 秒窗口单独判断：进入新 attempt 前只需它来决定「不再发起新的重连」
  // （次数上限留到该次尝试失败后统一判断）。
  bool windowExpired() const {
    return started && !windowPaused && elapsedMs() >= kWindowMs;
  }

  // RTSP「主机未就绪」等待期间暂停 60 秒窗口：等待可能长达 90 s，不应吃掉窗口。
  // 进入等待时 pauseWindow()，离开（连上/换代/90 s 耗尽）时 resumeWindow() 把窗口
  // 起点后移同样的时长；未启动的预算不受影响。
  void pauseWindow() {
    if (!started || windowPaused) return;
    windowPaused = true;
    pausedAt = std::chrono::steady_clock::now();
  }

  void resumeWindow() {
    if (!started || !windowPaused) return;
    start += std::chrono::steady_clock::now() - pausedAt;
    windowPaused = false;
  }

  // 记一次可自动恢复的失败；started 建立第一次失败的起算点。
  void noteFailure() {
    if (!started) {
      started = true;
      start = std::chrono::steady_clock::now();
    }
    ++attempts;
  }

  long long elapsedMs() const {
    if (!started) return 0;
    const auto end = windowPaused ? pausedAt : std::chrono::steady_clock::now();
    return static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(end - start)
            .count());
  }

  int attempts = 0;
  bool started = false;
  bool windowPaused = false;
  std::chrono::steady_clock::time_point start;
  std::chrono::steady_clock::time_point pausedAt;
};

void runSunshineSession(const SunshineHost& host, const SunshineOptions& options) {
  // 最后防线：runSunshineSession 从会话线程入口直接调用，任何异常逃出都会让
  // std::thread std::terminate。循环体内的正常路径由循环末尾的 catch 链按认证/
  // 网络类别映射；这里只兜住循环之外（例如主机回调自身抛锁异常）的残余路径。
  try {
  // 缺少状态目录属于配置错误：会话进入 failed/protocol 并等用户重连，绝不落到 VNC
  // 循环上（端口和握手完全不同）。
  if (options.stateDir.empty()) {
    setHostPhase(host, SunshinePhaseFailed,
                 "缺少 Sunshine 状态目录（sunshineStateDir，须传应用沙箱绝对路径）",
                 "protocol", 0);
    parkAwaitingReconnect(host, options);
    return;
  }

  g_lastPhase.store(-1);
  // 会话内可变副本：分辨率调整会改宽高与码率（原始 options 只作为缩放基准）。
  SunshineOptions current = options;
  // 码率缩放基准：会话选项里的原始分辨率与码率。
  const long long basePixels =
      static_cast<long long>(options.width) * options.height;
  const int baseBitrate = options.bitrate;
  int lastApplied = 0;
  int backoffMs = 1000;
  // 首次连接与重连分开对待：首次走完整 /serverinfo（明文探测 HttpsPort + HTTPS，
  // 10 s 超时）；之后直接用学到/缓存的值走 HTTPS 快路径（4 s 超时）。
  bool firstAttempt = true;
  uint16_t savedHttpsPort = 0;
  // 自动恢复的配对原因：PinMismatchError 的 catch 在删除旧记录后把它置为
  // "certificate-changed"，下一次尝试进入配对时覆盖“从当前状态推断”的原因。
  std::string pendingPairReason;
  // 本次恢复前本地是否真的有过该 host 的 pin（PinMismatch 路径在 catch 里已经
  // 删掉了记录，has_server_pin 看不到，只能在这里记住）。
  bool pendingHadLocalPin = false;
  // 连续「服务端证书与本地记录不一致」的自动恢复次数（有界，防病态主机死循环）。
  int certificateChangedRecoveries = 0;
  // 本会话缓存的目标应用（首次 /applist 匹配结果）。重连不再拉 /applist，
  // 除非 /launch 用缓存 ID 报 404（应用列表变了）才重拉一次。apps 留在这个
  // 作用域里，confirm 对象用它把 currentgame 的 ID 换成人能看懂的应用标题。
  int cachedAppId = 0;
  std::string cachedAppTitle;
  std::vector<tg::sunshine::AppInfo> apps;
  // 自动重连总预算（S-M2）：非 stop、非认证类、非用户操作的失败共用它
  // （RTSP「主机未就绪」失败除外，见下面的 90 秒独立预算）。
  AutoReconnectBudget reconnectBudget;
  // RTSP 握手「主机尚未就绪」（连接被拒/超时类）的独立预算（契约 C）：从第一次
  // 失败起算 90 s，退避 1→2→3 s（封顶 3 s）；连接成功后重置。这个预算**不**消耗
  // 自动重连的 3 次额度、也不启动 60 秒窗口（PC 首连可能要十几秒到一分多钟才能
  // 就绪）；只有 90 秒预算耗尽时才把这一次失败计入总预算一份。
  // 等待期间统一预算的 60 s 窗口暂停计时（reconnectBudget.pauseWindow()）。
  int rtspNotReadyRetries = 0;
  std::chrono::steady_clock::time_point rtspNotReadyStart =
      std::chrono::steady_clock::now();
  int rtspNotReadyBackoffMs = 1000;

  int generation = 0;
  // 手动重连（换代）检测：beginAttempt() 只在自动重试路径递增 generation，
  // 手动 reconnectSession() 已经先递增过——所以进入新 attempt 前 live !=
  // lastApplied 就是用户手动重连。
  auto generationChanged = [&host, &generation]() -> bool {
    return host.generation != nullptr && host.generation(host.user) != generation;
  };
  // 预算耗尽的统一收尾：W 级日志 + failed/network + 统一文案 + 等用户手动重连。
  auto exhaustAutoReconnectBudget = [&]() {
    logWarn(formatText(
        "sunshine: auto-reconnect budget exhausted (attempts=%d, elapsed=%d ms)",
        reconnectBudget.attempts,
        static_cast<int>(reconnectBudget.elapsedMs())));
    setHostPhase(host, SunshinePhaseFailed,
                 "已自动重连 3 次仍未恢复，请检查主机后重试", "network", 0);
    parkAwaitingReconnect(host, current);
    reconnectBudget.reset();
    rtspNotReadyRetries = 0;
    rtspNotReadyBackoffMs = 1000;
    g_autoReconnects.store(0);
  };
  // 记一次可自动恢复的失败并判断还能否再自动重连：预算耗尽时按上面的统一收尾
  // 处理并返回 false，调用方直接 continue。成功连上/手动重连处会 reset()。
  auto noteAutoReconnectFailure = [&]() -> bool {
    if (reconnectBudget.exhausted()) {
      exhaustAutoReconnectBudget();
      return false;
    }
    reconnectBudget.noteFailure();
    g_autoReconnects.store(reconnectBudget.attempts);
    return true;
  };
  // 分辨率调整的续跑标记：下一次尝试沿用同一个 generation，并且不重置请求槽
  // （beginAttempt 会清 desktopPending/desktopAwaiting，而 in-flight 与处理期间
  // 到达的最新请求必须保留）。
  bool resizeContinuation = false;
  // 续跑来自哪条路径：只用于下一次迭代的 W 级日志（"resize" / "pause"）。
  const char* continuationTag = "resize";
  // 分辨率调整续播成功后，下一次迭代直接用它起流（跳过 identity/probe/applist）。
  bool pendingResumeLaunch = false;
  // 这份 /resume 凭据属于哪一代：消费前必须与当前会话 generation 相等，
  // 否则（例如等前台期间用户手动重连）必须丢弃并进入新 attempt。
  int resumeLaunchGeneration = -1;
  tg::sunshine::SessionLaunch resumeLaunch;
  std::string resumeAppVersion;
  std::string resumeGfeVersion;
  int resumeCodecSupport = 0;
  // 暂停等待状态：串流已按暂停请求停掉，会话保持 connected，等续播/停止/换代。
  // 这段等待放在循环顶部，resize 失败转暂停等路径也复用它。
  bool pausedWaiting = false;
  // 本会话是否已经走到过 /launch（或 /resume 拿到会话）：停止时据此决定是否
  // 尽力 /cancel；后台闸门在停流前退出时也用它。
  bool launched = false;
  // 最近一次串流的 appversion/gfeversion/codec 能力：暂停等待在循环顶部，
  // 这里留一份副本供 /resume 使用（info 只活在单次迭代里）。
  std::string lastAppVersion;
  std::string lastGfeVersion;
  int lastCodecSupport = 0;
  // 客户端跨迭代保留：续播路径不重建它（后续的 cancel/launch 还要用）。
  std::unique_ptr<tg::sunshine::NvHttpClient> client;
  while (!host.stopRequested(host.user)) {
    // 整个循环体（含后台闸门、暂停等待/续播、凭据校验与各次控制面）都在同一个
    // try 内：active cancel / resumeStoppedStream / 主机回调抛出的任何异常都由
    // 循环末尾的 catch 链统一映射，绝不让异常逃出会话线程（std::thread 会
    // std::terminate）。
    try {
    // 终审第 1 项：应用在后台时不发起任何新的控制面/串流尝试（更不允许在
    // 后台 cancel+launch）。回前台后再继续；已有串流的暂停由 runMediaStream
    // 的等待循环处理，暂停中的续播由下面的 pausedWaiting 处理。
    if (host.appInBackground != nullptr && host.appInBackground(host.user)) {
      logWarn(
          "sunshine: application is in the background; deferring the stream "
          "attempt");
      if (!host.waitForForeground(host.user)) {
        // 后台等待可能很久：别的设备可能已接管主机会话，停止时先复核归属。
        if (launched && client != nullptr)
          cancelHostSessionIfStillOurs(*client, current, cachedAppId);
        break;
      }
      logWarn(
          "sunshine: application returned to the foreground; continuing the "
          "stream attempt");
    }
    if (pausedWaiting) {
      // 暂停等待是「保持 connected + streamPaused」的状态（resize 失败转进来
      // 时也要恢复这个相位）。续播调用在主 try 之外，PinMismatchError 绝不能
      // 逃出会话线程入口（std::thread 会 std::terminate），所以就地成对处理。
      setHostPhase(host, SunshinePhaseConnected, "已暂停（应用在后台）", "none", 0);
      const int waitResult = host.waitForPauseResume(host.user, generation);
      if (waitResult == PauseWaitStillBackground) {
        logWarn(
            "sunshine: resume request dropped because the application is still in "
            "the background");
        continue;
      }
      if (waitResult == PauseWaitAborted) {
        if (host.stopRequested(host.user)) {
          logWarn(
              "sunshine: session closed while the stream was paused; verifying the "
              "host session before cancelling");
          // 长时间暂停后别的设备可能已经接管：只有主机上跑的还是本会话的应用
          // 且本会话归属记录仍在时才 cancel。
          if (launched && client != nullptr)
            cancelHostSessionIfStillOurs(*client, current, cachedAppId);
          launched = false;
          break;
        }
        logWarn(
            "sunshine: reconnect requested while the stream was paused; "
            "restarting the attempt");
        pausedWaiting = false;
        reconnectBudget.reset();  // 用户手动重连：清零自动重连预算
        continue;  // 手动换代：回到循环顶部的 beginAttempt
      }
      // 领到续播请求：再原子复核一次应用是否仍在前台（后台事件可能刚发生）。
      if (!host.confirmForeground(host.user)) {
        logWarn(
            "sunshine: application went back to the background before the resume; "
            "staying paused");
        continue;
      }
      logWarn(
          "sunshine: resume requested (application in foreground); resuming the "
          "stream");
      setHostPhase(host, SunshinePhaseReconnecting, "正在恢复串流…", "none", 0);
      tg::sunshine::LaunchOptions pauseResumeOptions;
      pauseResumeOptions.app_id = cachedAppId;
      pauseResumeOptions.width = current.width;
      pauseResumeOptions.height = current.height;
      pauseResumeOptions.fps = current.fps;
      tg::sunshine::SessionLaunch pausedResumeLaunch;
      ResumeStreamOutcome pauseResume = ResumeStreamFailed;
      try {
        pauseResume = resumeStoppedStream(
            host, generation, current, savedHttpsPort, pauseResumeOptions,
            "paused stream", "正在恢复串流…", &pausedResumeLaunch);
      } catch (const tg::sunshine::PinMismatchError& error) {
        // 主机证书变了：不再停在指纹终态，直接走自动恢复（删除本地旧记录，
        // 下一轮会换一张新的客户端证书并重新配对）。暂停中的主机会话先尽力 cancel。
        if (host.stopRequested(host.user)) {
          logWarn(
              "sunshine: session closed during a paused resume with a certificate "
              "mismatch; not cancelling (host identity changed)");
          // 主机证书都变了，旧会话不再可信：不发 cancel，只丢弃本会话归属。
          clearOwnedHostSession(current.host, options.sessionId);
          launched = false;
          break;
        }
        if (resumeGenerationExpired(host, generation)) {
          logWarn(
              "sunshine: certificate mismatch on an old generation while resuming "
              "a paused stream; discarding");
          pausedWaiting = false;
          continue;
        }
        pausedWaiting = false;
        if (launched && client != nullptr) {
          logWarn(
              "sunshine: certificate mismatch during a paused resume; cancelling "
              "the host session (best effort)");
          cancelServerSessionBestEffort(*client);
        }
        launched = false;
        size_t removed = 0;
        std::string conflict;
        try {
          tg::sunshine::forget_server_pin(current.stateDir, current.host, &removed,
                                          &conflict);
        } catch (const std::exception& dropError) {
          conflict = dropError.what();
        }
        if (!conflict.empty()) {
          setHostPhase(host, SunshinePhaseFailed,
                       std::string("无法清理本地配对记录（需人工处理）：") + conflict,
                       "protocol", 0);
          parkAwaitingReconnect(host, current);
          continue;
        }
        if (++certificateChangedRecoveries > 3) {
          // 有界：主机证书在四次自动恢复内仍与刚固定的记录不一致。旧记录已删，
          // 用户重新连接会重新配对（不是 manual forget，也不是终态等待）。
          setHostPhase(host, SunshinePhaseFailed,
                       std::string("主机证书反复变化，无法自动恢复（") + error.what() +
                           "）；请检查主机后重新连接",
                       "protocol", 0);
          parkAwaitingReconnect(host, current);
          continue;
        }
        pendingPairReason = "certificate-changed";
        pendingHadLocalPin = true;
        logWarn(formatText(
            "sunshine: server certificate changed for host %s; automatic re-pairing",
            current.host.c_str()));
        setHostPhase(host, SunshinePhasePairingRequired,
                     "主机证书已变化，正在自动重新配对", "none", 0);
        continue;
      } catch (const tg::sunshine::NotPairedError&) {
        // 缺 pin（例如同一 host 的另一个会话刚完成恢复）：停止暂停续播，进入配对；
        // 尽力 cancel 只记日志，绝不回退 cancel + launch。
        if (host.stopRequested(host.user)) {
          if (launched && client != nullptr)
            cancelHostSessionIfStillOurs(*client, current, cachedAppId);
          launched = false;
          break;
        }
        if (resumeGenerationExpired(host, generation)) {
          logWarn(
              "sunshine: not-paired error on an old generation while resuming a "
              "paused stream; discarding");
          pausedWaiting = false;
          continue;
        }
        pausedWaiting = false;
        if (launched && client != nullptr) cancelServerSessionBestEffort(*client);
        launched = false;
        pendingPairReason = "not-paired";
        setHostPhase(host, SunshinePhasePairingRequired,
                     "该主机尚未配对（本机没有可信证书），将自动生成配对码",
                     "none", 0);
        continue;
      } catch (const std::exception& error) {
        // 兜底：暂停分支的其它异常也绝不能逃出会话线程入口。
        const std::string message =
            formatText("Sunshine 会话错误：%s", error.what());
        logWarn(message);
        if (host.stopRequested(host.user)) {
          if (launched && client != nullptr)
            cancelHostSessionIfStillOurs(*client, current, cachedAppId);
          break;
        }
        pausedWaiting = false;
        if (!noteAutoReconnectFailure()) continue;
        setHostPhase(host, SunshinePhaseReconnecting, message, "network",
                     backoffMs);
        if (!host.sleepUnlessStopped(host.user, backoffMs)) {
          if (host.stopRequested(host.user)) {
            if (launched && client != nullptr)
              cancelHostSessionIfStillOurs(*client, current, cachedAppId);
            break;
          }
        }
        backoffMs = std::min(backoffMs * 2, 4000);
        continue;
      }
      if (pauseResume == ResumeStreamKeepPaused) {
        logWarn(
            "sunshine: application in the background before the pause resume; "
            "staying paused");
        setHostPhase(host, SunshinePhaseConnected, "已暂停（应用在后台）", "none", 0);
        continue;  // streamPaused 已由 confirmForeground 置真
      }
      if (pauseResume == ResumeStreamOk) {
        // 终审第 1b 项：/resume 途中又回后台时不领 continuation（否则会在
        // 后台起新流）；回到暂停等待，回前台后重新续播。
        if (!host.confirmForeground(host.user)) {
          logWarn(
              "sunshine: backgrounded during the pause resume; keeping the stream "
              "paused instead of starting the new stream");
          setHostPhase(host, SunshinePhaseConnected, "已暂停（应用在后台）", "none", 0);
          continue;
        }
        pausedWaiting = false;
        resumeLaunch = pausedResumeLaunch;
        resumeLaunchGeneration = generation;
        resumeAppVersion = lastAppVersion;
        resumeGfeVersion = lastGfeVersion;
        resumeCodecSupport = lastCodecSupport;
        pendingResumeLaunch = true;
        resizeContinuation = true;
        continuationTag = "pause";
        continue;
      }
      if (pauseResume == ResumeStreamStopped) {
        logWarn(
            "sunshine: session closed while resuming the paused stream; verifying "
            "the host session before cancelling");
        if (launched && client != nullptr)
          cancelHostSessionIfStillOurs(*client, current, cachedAppId);
        launched = false;
        break;
      }
      if (pauseResume == ResumeStreamRestarted) {
        logWarn(
            "sunshine: reconnect requested while resuming the paused stream; "
            "discarding the old result");
        pausedWaiting = false;
        continue;  // 手动换代：无 cancel、无 continuation，进入新 attempt
      }
      // ResumeStreamFailed：回退 cancel+launch 前复核后台意图。
      if (!host.confirmForeground(host.user)) {
        logWarn(
            "sunshine: backgrounded during the pause resume; keeping the stream "
            "paused instead of cancel + launch");
        setHostPhase(host, SunshinePhaseConnected, "已暂停（应用在后台）", "none", 0);
        continue;
      }
      // 先退出暂停等待状态：下面的主动 cancel 若抛出认证异常，外层 catch 的
      // continue 也会进入新的探测/配对 attempt，而不是再次回到“已暂停”等待。
      // 长时间暂停后主机会话可能已被别的设备接管：先复核归属，不是本会话的应用
      // 就绝不 cancel（返回 false 走下面的重连分支，下一轮会按 BUSY/无归属询问）。
      pausedWaiting = false;
      if (launched && client != nullptr &&
          !cancelHostSessionIfStillOurs(*client, current, cachedAppId)) {
        // 主动 cancel 失败或归属已不属于本会话：不得进入暂停续播的重启分支。
        logWarn(
            "sunshine: cancel failed or the host session is no longer ours after the "
            "paused resume; stopping this control operation");
        if (!noteAutoReconnectFailure()) continue;
        setHostPhase(host, SunshinePhaseReconnecting, "取消失败，正在重新连接", "network",
                     backoffMs);
        if (!host.sleepUnlessStopped(host.user, backoffMs)) {
          if (host.stopRequested(host.user)) break;
        }
        backoffMs = std::min(backoffMs * 2, 4000);
        continue;
      }
      launched = false;
      resizeContinuation = true;
      continuationTag = "pause";
      continue;
    }
    // 续播凭据带代次：后台闸门可能等了很久，期间用户手动重连会让这份
    // /resume sessionUrl/rikey 过期。丢弃它并让本轮走新的 beginAttempt。
    if (pendingResumeLaunch) {
      const int liveGeneration =
          host.generation != nullptr ? host.generation(host.user) : generation;
      if (resumeLaunchGeneration != liveGeneration) {
        logWarn(
            "sunshine: discarding resume credentials from an older generation");
        pendingResumeLaunch = false;
        resizeContinuation = false;
      }
    }
    const bool continuation = resizeContinuation;
    resizeContinuation = false;
    if (!continuation) {
      // 手动重连已经先递增过 generation（自动重试由 beginAttempt 自己递增），
      // 所以 live != lastApplied 就是用户点了「重新连接」：清零自动重连预算。
      const int liveBeforeAttempt =
          host.generation != nullptr ? host.generation(host.user) : lastApplied;
      const bool manualReconnect =
          lastApplied != 0 && liveBeforeAttempt != lastApplied;
      generation = host.beginAttempt(host.user, &lastApplied);
      if (manualReconnect) {
        reconnectBudget.reset();
        rtspNotReadyRetries = 0;
        rtspNotReadyBackoffMs = 1000;
        g_autoReconnects.store(0);
      }
      // 60 秒窗口已经过去时不再发起新的自动重连尝试（与 3 次上限取先到者）。
      // 次数上限不在这里判断：attempts == 3 时那次重试仍应执行。
      if (reconnectBudget.windowExpired()) {
        exhaustAutoReconnectBudget();
        continue;
      }
      // 新一轮尝试从「还没拿到 /launch / /resume 会话」开始。launched 只描述
      // 本次尝试：不能把上一代残留的 true 带进本轮的探测/配对阶段，否则
      // 探测阶段就遇到 pin 错（或用户停止）时会误发一次 /cancel。
      launched = false;
    }
    // 自动重连窗口里不要先跳回 connecting：UI 的「正在重新连接…」只在
    // reconnecting 状态显示，探测/重试期间保持该状态直到真正连上。分辨率调整
    // 同理，保持 reconnecting 直到新尺寸的串流建立。
    if (reconnectBudget.attempts == 0 && !continuation)
      setHostPhase(host, SunshinePhaseConnecting, "", "none", 0);

      // 本次尝试要用的服务端信息与 launch 结果。分辨率调整的续播（/resume 已在
      // 上一次迭代末尾拿到新的 sessionUrl0/rikey）直接复用，跳过整段控制面。
      tg::sunshine::ServerInfo info;
      tg::sunshine::SessionLaunch launch;
      bool startReady = false;
      bool resumedFastPath = false;
      if (pendingResumeLaunch) {
        pendingResumeLaunch = false;
        resumedFastPath = true;
        // 这次起流用的是上一轮 /resume 已拿到的会话（同一 generation 的
        // continuation，不经过 beginAttempt）：本次尝试同样算「已启动」。
        launched = true;
        launch = resumeLaunch;
        info.appversion = resumeAppVersion;
        info.gfe_version = resumeGfeVersion;
        info.server_codec_mode_support = static_cast<uint32_t>(resumeCodecSupport);
        logWarn(formatText(
            "sunshine: %s continuation (%dx%d) uses the /resume session",
            continuationTag, current.width, current.height));
        startReady = true;
      }
      if (!startReady) {
      // 1. 客户端身份（证书/私钥/uniqueid），缺失时生成并落盘。
      const tg::sunshine::Identity identity =
          tg::sunshine::load_or_create_identity(current.stateDir);
      logDebug(formatText("sunshine identity ready (created_now=%d)",
                          identity.created_now ? 1 : 0));

      // 2. nvhttp 客户端：http_port = 会话端口；首连的 HTTPS 端口先按「端口-5」
      //    猜一个只作回退，真正的端口由本次明文 /serverinfo 的 HttpsPort 优先决定
      //    （get_server_info 内部），重连则复用上次成功探测到的端口。
      //    构造时自动选用按主机身份（identity-<host 编码>.crt/.key，存在时）或
      //    全局身份；自动配对轮换身份后会重建 client。
      const int probeTimeoutMs = firstAttempt ? 10000 : 5000;
      uint16_t httpsPort = savedHttpsPort != 0
                               ? savedHttpsPort
                               : (options.port > 5 && options.port - 5 <= 65535
                                      ? static_cast<uint16_t>(options.port - 5)
                                      : 0);
      // 客户端证书 SHA-256（完整大写冒号分隔）由 createSunshineClient 在构造后
      // 立即发布：pairing-required 状态 JSON 与第五阶段 401 指引文案共用实际身份。
      client = createSunshineClient(host, current, generation, httpsPort,
                                    probeTimeoutMs);

      // 3. /serverinfo。明文只用于发现 HttpsPort 与配对提示；决定 resume/cancel/
      //    launch 的 state/current_game 必须来自通过 pin 校验的 HTTPS 应答。
      //    首连：完整探测（明文 + HTTPS），10 s 超时；重连：HTTPS 快路径 + 1 s
      //    退避重试（见 probeHttpsWithRetry），失败不把明文状态当依据。
      tg::sunshine::ServerInfoProbe probe;
      bool httpsInfo = false;      // info 是否来自已认证 HTTPS
      bool pairingNeeded = false;  // HTTPS 因本机没有该 host 的 pin 被拒
      bool needFullProbe = firstAttempt;
      if (!firstAttempt) {
        if (savedHttpsPort == 0) {
          // 还没学到可用的 HTTPS 端口：做一次完整探测。
          needFullProbe = true;
        } else {
          const ProbeOutcome probeOutcome =
              probeHttpsWithRetry(host, generation, *client, &info);
          if (probeOutcome == ProbeStopped) {
            if (host.stopRequested(host.user)) break;
            continue;  // 手动换代
          }
          if (probeOutcome == ProbeOk) {
            probe.https_ok = true;
            probe.https_port_used = client->current_https_port();
            httpsInfo = true;
          } else {
            // 401/403：服务端不再信任客户端证书。补一次完整探测拿 HttpsPort 与
            // appversion，再交给下面的配对流程（确定答案，不是超时兜底）。
            logWarn("sunshine: server rejected the client certificate; full probe for pairing");
            needFullProbe = true;
          }
        }
      }
      if (needFullProbe) {
        probe = client->get_server_info();
        if (probe.https_ok) {
          info = probe.https;
          httpsInfo = true;
        } else if (probe.https_unpaired) {
          // 明文只提供发现信息/配对提示；其 state/current_game 不参与控制决策。
          info = probe.http;
          pairingNeeded = true;
        } else if (!probe.http_ok) {
          const std::string detail =
              !probe.http_error.empty() ? probe.http_error : probe.https_error;
          if (!noteAutoReconnectFailure()) continue;
          setHostPhase(host, SunshinePhaseReconnecting,
                       "无法连接 Sunshine 服务端：" + detail, "network", backoffMs);
          if (!host.sleepUnlessStopped(host.user, backoffMs)) {
            if (host.stopRequested(host.user)) break;
          }
          backoffMs = std::min(backoffMs * 2, 4000);
          continue;
        } else {
          // 明文成功但 HTTPS 不可认证（已有 pin 时通常是网络/TLS 问题）：不得拿
          // 明文的 state/current_game 做任何控制决定，停止本次控制操作。
          logWarn(
              "sunshine: HTTPS serverinfo unavailable; plaintext state is not used for "
              "control decisions");
          if (!noteAutoReconnectFailure()) continue;
          setHostPhase(host, SunshinePhaseReconnecting,
                       "无法通过认证读取主机状态；本次不执行启动/取消操作", "network",
                       backoffMs);
          if (!host.sleepUnlessStopped(host.user, backoffMs)) {
            if (host.stopRequested(host.user)) break;
          }
          backoffMs = std::min(backoffMs * 2, 4000);
          continue;
        }
      }
      // 只缓存实际成功请求过的 HTTPS 端口（明文公布/猜测的端口不算）。
      if (httpsInfo) {
        const uint16_t usedPort = client->current_https_port();
        if (usedPort != 0) savedHttpsPort = usedPort;
      }
      firstAttempt = false;
      if (!info.appversion.empty() && host.setServerAppVersion != nullptr)
        host.setServerAppVersion(host.user, generation, info.appversion.c_str());
      if (httpsInfo) {
        // 生命周期日志统一用 W 级：真机默认只显示 W 及以上，D 级的诊断在手机上
        // 看不到。只打印状态/版本，不含 PIN、rikey、证书或剪贴板内容。
        logWarn(formatText("sunshine serverinfo: state=%s, pairStatus=%d, appversion=%s",
                           info.state.empty() ? "(unset)" : info.state.c_str(),
                           info.pair_status, info.appversion.c_str()));
      }

      // 4. 配对判定不能信服务端的 pair_status 自述：服务端只认客户端证书，不看
      //    本机按 host 建的 pin 记录；同一主机换 host 字符串/端口时服务端会认为
      //    「已配对」（pair_status=1），但本机对这个 host 没有 pin，TLS 只认证了
      //    客户端、没有认证服务端。因此 pair_status==1 但本地没有该 host 的 pin 时
      //    同样进入配对流程。
      const bool locallyPinned =
          tg::sunshine::has_server_pin(current.stateDir, current.host);
      const bool mustPair =
          pairingNeeded || (httpsInfo && (info.pair_status != 1 || !locallyPinned));
      if (mustPair) {
        // pairing.reason：本地没有该 host 的记录 = not-paired；pin 存在但仍被主机
        // 拒绝（401/403）或主机自述未配对 = host-revoked；服务端证书与本地记录
        // 不一致由 PinMismatchError 的 catch 预置为 certificate-changed。
        std::string pairReason = pendingPairReason;
        pendingPairReason.clear();
        if (pairReason.empty()) pairReason = locallyPinned ? "host-revoked" : "not-paired";
        if (pairReason == "host-revoked" && !locallyPinned) pairReason = "not-paired";
        // 恢复前本地是否有记录：决定「身份轮换失败时能否继续用当前证书配对」。
        // host-revoked 时 pin 还在磁盘上；certificate-changed 的 catch 已删掉记录，
        // 由 pendingHadLocalPin 带过来。
        const bool hadLocalPin =
            pendingHadLocalPin || tg::sunshine::has_server_pin(current.stateDir, current.host);
        pendingHadLocalPin = false;
        if (host.setPairingReason != nullptr)
          host.setPairingReason(host.user, generation, pairReason.c_str());
        if (pairingNeeded && locallyPinned) {
          // 服务端证书已通过 pin 校验，但明确返回 401/403：服务端撤销了本客户端
          // 的授权（主机删了本机）。删除本地记录、换新证书后自动重新配对。
          logWarn(formatText(
              "sunshine: server revoked this client's authorization for host %s; "
              "automatic recovery",
              current.host.c_str()));
        } else if (pairingNeeded || !locallyPinned) {
          logWarn(formatText(
              "sunshine: no trusted certificate for host %s; pairing required",
              current.host.c_str()));
        } else {
          logWarn(formatText(
              "sunshine: host %s no longer reports this client as paired; automatic "
              "recovery",
              current.host.c_str()));
        }
        bool paired = false;
        bool terminal = false;
        bool phaseEntered = false;
        bool waitForManualReconnect = false;
        int autoRecodeCount = 0;        // 本轮配对已自动换码次数（上限 3）
        int transportPairFailures = 0;  // 连续传输失败只在本轮配对内累计
        bool firstPairAttempt = true;
        // 当前这张客户端证书是否已经用在过一次 pair 请求里（主机可能已登记它）。
        bool identityUsedInPairing = false;
        // Enter pairing-required only after the first code is generated and
        // published, so the UI never sees state=pairing-required with an empty
        // pin. The client generates the code below; the phase stays
        // pairing-required for the whole in-flight pair request (getservercert
        // hangs until the user submits the same code on the host's PIN page).
        // Only success moves to connecting.
        while (!paired) {
          if (host.stopRequested(host.user)) {
            if (host.setPairingCode != nullptr)
              host.setPairingCode(host.user, generation, "");
            break;
          }
          if (host.generation != nullptr && host.generation(host.user) != generation) {
            // 手动换代：丢弃本次配对结果，交给外层新 attempt。
            if (host.setPairingCode != nullptr)
              host.setPairingCode(host.user, generation, "");
            break;
          }
          if (firstPairAttempt) {
            // ① 删除该 host 的本地旧记录：主机删了本机、本机记录丢失、主机证书
            //    变化三种原因都从这里统一自动恢复，不需要任何手动「忘记配对」。
            size_t removed = 0;
            std::string conflict;
            bool deleted = false;
            try {
              deleted = tg::sunshine::forget_server_pin(current.stateDir, current.host,
                                                        &removed, &conflict);
            } catch (const std::exception& error) {
              conflict = error.what();
            }
            if (!conflict.empty()) {
              // 归属冲突：记录不属于这个 host，继续配对也会被记录检查拒绝。
              logWarn("sunshine: cannot drop the local pin record for host " +
                      current.host + ": " + conflict);
              if (host.setPairingCode != nullptr)
                host.setPairingCode(host.user, generation, "");
              setHostPhase(host, SunshinePhaseFailed,
                           std::string("无法清理本地配对记录（需人工处理）：") + conflict,
                           "protocol", 0);
              parkAwaitingReconnect(host, current);
              terminal = true;
              break;
            }
            if (!deleted) {
              logWarn(formatText(
                  "sunshine: local pin cleanup for host %s was incomplete (residue or "
                  "failed deletions); pairing continues",
                  current.host.c_str()));
            } else if (removed > 0) {
              logWarn(formatText("sunshine: dropped %zu local pin file(s) for host %s",
                                 removed, current.host.c_str()));
            }
            firstPairAttempt = false;
          }
          // ② 每次尝试（含自动换码）都换一张新证书：上一次半途失败留在主机上的
          //    记录属于旧证书，不会把下一轮锁死（Sunshine issue #5696）。
          std::string rotateError;
          const bool rotated = tg::sunshine::rotate_host_identity(
              current.stateDir, current.host, &rotateError);
          if (rotated) {
            logWarn("sunshine: client identity rotated for host " + current.host);
            // ③ 重建 client：TLS 客户端证书与 clientcert 参数必须用新身份。
            try {
              client = createSunshineClient(host, current, generation, httpsPort,
                                            probeTimeoutMs);
            } catch (const std::exception& error) {
              logWarn(std::string("sunshine: cannot load the rotated client identity: ") +
                      error.what());
              if (host.setPairingCode != nullptr)
                host.setPairingCode(host.user, generation, "");
              setHostPhase(host, SunshinePhaseFailed,
                           std::string("无法加载新的客户端身份：") + error.what(),
                           "protocol", 0);
              parkAwaitingReconnect(host, current);
              terminal = true;
              break;
            }
            identityUsedInPairing = false;
          } else {
            // 旧证书不能安全复用：本次恢复前本地有过该 host 的 pin（刚删掉记录）
            // 或这张证书已经用在过一次失败的 pair 里时，主机上很可能已有它的
            // 记录；再配一次会重现 Sunshine #5696（同证书重复记录 → 401 锁死）。
            // 只有「本次 episode 第一次尝试且恢复前本地没有记录」（首次配对）才
            // 允许用当前证书继续。
            const bool reuseUnsafe = hadLocalPin || identityUsedInPairing;
            logWarn("sunshine: rotating client identity for host " + current.host +
                    " failed: " + rotateError +
                    (reuseUnsafe
                         ? " (aborting: the current certificate may already be recorded "
                           "on the host)"
                         : " (pairing continues with the current identity)"));
            if (reuseUnsafe) {
              logWarn("sunshine: cannot rotate the client identity for host " +
                      current.host +
                      "; aborting this pairing attempt instead of reusing the old "
                      "certificate");
              if (host.setPairingCode != nullptr)
                host.setPairingCode(host.user, generation, "");
              setHostPhase(host, SunshinePhaseFailed,
                           "无法为本机生成新的客户端证书，请稍后重试", "protocol", 0);
              parkAwaitingReconnect(host, current);
              terminal = true;
              break;
            }
          }
          std::string pin;
          try {
            // 生成 4 位配对码后立即发起配对，不再等待用户在客户端输入。
            pin = tg::sunshine::generate_pairing_code();
          } catch (const std::exception& error) {
            logWarn(std::string("sunshine: cannot generate a pairing code: ") + error.what());
            if (host.setPairingCode != nullptr)
              host.setPairingCode(host.user, generation, "");
            setHostPhase(host, SunshinePhaseFailed, "无法生成配对码（随机源不可用）",
                         "protocol", 0);
            parkAwaitingReconnect(host, current);
            terminal = true;
            break;
          }
          if (host.setPairingCode != nullptr)
            host.setPairingCode(host.user, generation, pin.c_str());
          if (!phaseEntered) {
            // 先发布配对码再进入 pairing-required：状态 JSON 第一次出现 pairing
            // 对象时就带有 pin，不会出现“相位已进入、码还没到”的空窗。
            setHostPhase(host, SunshinePhasePairingRequired, "", "none", 0);
            phaseEntered = true;
          }
          logWarn(formatText("sunshine: pairing code generated for host %s",
                             current.host.c_str()));
          // 相位保持 pairing-required：主机在用户到网页提交配对码之前不会响应
          // getservercert，界面据此一直显示这个码。
          identityUsedInPairing = true;  // 这张证书即将（或已经）被主机看到
          try {
            client->pair(pin, "Tianguan", pairProgress);
            paired = true;
            transportPairFailures = 0;
            certificateChangedRecoveries = 0;
            pendingPairReason.clear();
            if (host.setPairingCode != nullptr)
              host.setPairingCode(host.user, generation, "");
            if (host.setPairingReason != nullptr)
              host.setPairingReason(host.user, generation, "");
            logWarn("sunshine pairing succeeded");
            setHostPhase(host, SunshinePhaseConnecting, "正在连接", "none", 0);
          } catch (const tg::sunshine::PinMismatchError&) {
            // 配对期间主机换了服务端证书：保留类别交给外层统一自动恢复
            // （删除记录 -> 换客户端证书 -> 重新配对）。
            wipeString(pin);
            if (host.setPairingCode != nullptr)
              host.setPairingCode(host.user, generation, "");
            throw;
          } catch (const tg::sunshine::NotPairedError&) {
            // 本地记录在配对期间被删除（例如同一 host 的另一个会话）：下一轮
            // 重新走自动恢复，不算失败。
            wipeString(pin);
            if (host.setPairingCode != nullptr)
              host.setPairingCode(host.user, generation, "");
            pendingPairReason = "not-paired";
            paired = false;
            break;
          } catch (const tg::sunshine::PairRecordError& error) {
            // 本地记录损坏/归属冲突/写入失败：确定性失败，停在这里等人工处理。
            wipeString(pin);
            if (host.setPairingCode != nullptr)
              host.setPairingCode(host.user, generation, "");
            setHostPhase(host, SunshinePhaseFailed,
                         std::string("配对记录错误：") + error.what(),
                         "protocol", 0);
            parkAwaitingReconnect(host, current);
            terminal = true;
          } catch (const tg::sunshine::PairConflictError& error) {
            // 另一会话/写者并发改动了 pin 记录。旧码已失效：达到自动换码上限时
            // 保留最后文案并等用户重连；否则换新身份 + 新码重试。
            wipeString(pin);
            transportPairFailures = 0;
            const std::string message =
                std::string("配对未生效：") + error.what();
            if (host.setPairingReason != nullptr)
              host.setPairingReason(host.user, generation, "pair-failed");
            if (autoRecodeCount >= 3) {
              setHostPhase(host, SunshinePhasePairingRequired,
                           message + "。请检查主机后点击重新连接", "pair-failed", 0);
              waitForManualReconnect = true;
            } else {
              ++autoRecodeCount;
              if (host.setPairingCode != nullptr)
                host.setPairingCode(host.user, generation, "");
              logWarn("sunshine: pairing record conflict; rotating the client identity "
                      "and generating a new code");
              setHostPhase(host, SunshinePhasePairingRequired, message,
                           "pair-failed", 0);
            }
          } catch (const tg::sunshine::PairError& error) {
            wipeString(pin);
            // 第五阶段 401 + 这些特征说明主机拒绝了本设备的证书：重复记录或
            // 该证书被禁用（Sunshine issue #5696）。自动换码重试会换一张新证书，
            // 所以这里也走自动重试；连续 3 次仍失败才停下来给指引。
            const bool certificateRejected =
                error.stage() == "pairchallenge" &&
                (error.nv_status_code() == 401 || error.http_status() == 401) &&
                (containsIgnoreCase(error.status_message(),
                                    "Certificate verification failed") ||
                 containsIgnoreCase(error.status_message(), "not enabled"));
            const bool transportFailure = error.http_status() == 0;
            if (transportFailure) {
              ++transportPairFailures;
            } else {
              transportPairFailures = 0;
            }
            std::string message;
            if (certificateRejected) {
              logWarn(
                  "sunshine: pairing rejected by host (certificate not enabled); "
                  "rotating the client identity and generating a new code");
              std::string shortFingerprint;
              try {
                shortFingerprint = shortCertFingerprint(
                    tg::sunshine::summarize_identity(client->identity())
                        .sha256_fingerprint);
              } catch (...) {
                shortFingerprint.clear();
              }
              message =
                  "主机拒绝了本设备的证书：主机上留有本机证书的重复配对记录，或该"
                  "证书被禁用（Sunshine 2026.906 起的已知问题）。请到主机 Sunshine "
                  "网页端「PIN」页把本机证书的全部记录删除（不要只删多余的），"
                  "然后点击重新连接重试。本机证书指纹：" +
                  (shortFingerprint.empty() ? std::string("（无法读取）")
                                            : shortFingerprint);
            } else {
              message = std::string("配对失败：") + error.what();
            }
            if (host.setPairingReason != nullptr)
              host.setPairingReason(host.user, generation, "pair-failed");
            if (transportFailure && transportPairFailures >= 2) {
              if (host.setPairingCode != nullptr)
                host.setPairingCode(host.user, generation, "");
              setHostPhase(host, SunshinePhaseFailed, message, "network", 0);
              parkAwaitingReconnect(host, current);
              terminal = true;
            } else if (autoRecodeCount >= 3) {
              // 连续自动换码已达 3 次：保留当前码和最后的失败文案，等用户检查
              // 主机后手动重连；不再自动发起新的 getservercert。
              setHostPhase(host, SunshinePhasePairingRequired,
                           message + "。请检查主机后点击重新连接",
                           "pair-failed", 0);
              waitForManualReconnect = true;
            } else {
              // 主机页输错/超时/证书被拒：回到 pairing-required，换新身份 + 新码重试。
              ++autoRecodeCount;
              if (host.setPairingCode != nullptr)
                host.setPairingCode(host.user, generation, "");
              logWarn("sunshine: pairing failed; rotating the client identity and "
                      "generating a new code");
              setHostPhase(host, SunshinePhasePairingRequired, message,
                           "pair-failed", 0);
            }
          }
          wipeString(pin);
          // 配对请求在飞期间可能发生了手动换代：即使成功也丢弃旧代结果。
          if (host.generation != nullptr && host.generation(host.user) != generation) {
            if (host.setPairingCode != nullptr)
              host.setPairingCode(host.user, generation, "");
            paired = false;
            break;
          }
          if (waitForManualReconnect) break;
          if (terminal) break;
        }
        if (waitForManualReconnect) {
          if (host.stopRequested(host.user)) break;
          // 若等待期间已经手动换代，直接进入新 attempt，不再多等一次。
          if (host.generation != nullptr && host.generation(host.user) != generation)
            continue;
          parkAwaitingReconnect(host, current);
          continue;  // 用户手动重连后重新尝试
        }
        if (terminal) continue;
        if (!paired) {
          if (host.stopRequested(host.user)) break;
          continue;  // 手动重连换代
        }
        // 配对成功后必须重新读取一次已认证 HTTPS serverinfo 再继续：此前的 info
        // 可能来自明文（仅发现信息），不能用来决定 resume/cancel/launch。
        try {
          info = client->get_server_info_https();
        } catch (const tg::sunshine::PinMismatchError&) {
          throw;  // 保留类别：外层统一自动恢复（删记录 -> 换证书 -> 重新配对）
        } catch (const tg::sunshine::NotPairedError&) {
          logWarn(formatText(
              "sunshine: no trusted certificate for host %s; pairing required",
              current.host.c_str()));
          pendingPairReason = "not-paired";
          setHostPhase(host, SunshinePhasePairingRequired,
                       "配对后仍读不到可信证书，正在重新生成配对码", "none", 0);
          continue;
        } catch (const std::exception& error) {
          logWarn(std::string("sunshine: authenticated serverinfo after pairing failed: ") +
                  error.what());
          if (!noteAutoReconnectFailure()) continue;
          setHostPhase(host, SunshinePhaseReconnecting,
                       "配对成功但无法读取主机状态，正在重试", "network", backoffMs);
          if (!host.sleepUnlessStopped(host.user, backoffMs)) {
            if (host.stopRequested(host.user)) break;
          }
          backoffMs = std::min(backoffMs * 2, 4000);
          continue;
        }
        httpsInfo = true;
        certificateChangedRecoveries = 0;
        pendingPairReason.clear();
        const uint16_t usedPort = client->current_https_port();
        if (usedPort != 0) savedHttpsPort = usedPort;
        if (host.setServerAppVersion != nullptr && !info.appversion.empty())
          host.setServerAppVersion(host.user, generation, info.appversion.c_str());
        logWarn(formatText("sunshine serverinfo: state=%s, pairStatus=%d, appversion=%s",
                           info.state.empty() ? "(unset)" : info.state.c_str(),
                           info.pair_status, info.appversion.c_str()));
        logWarn(formatText("sunshine: certificate pinned for host %s (port %u)",
                           current.host.c_str(),
                           static_cast<unsigned>(usedPort)));
      } else if (httpsInfo) {
        logWarn(formatText("sunshine: certificate pinned for host %s (port %u)",
                           current.host.c_str(),
                           static_cast<unsigned>(probe.https_port_used)));
      }

      if (info.appversion.empty()) {
        setHostPhase(host, SunshinePhaseFailed,
                     "服务端 /serverinfo 缺少 appversion，无法建立 Moonlight 会话",
                     "protocol", 0);
        parkAwaitingReconnect(host, current);
        continue;
      }
      if (info.server_codec_mode_support == 0) {
        // 没有编解码能力位时 common-c 的 LiStartConnection 会直接失败；在
        // /launch 之前就报出来，避免无意义地启动服务端应用。
        setHostPhase(host, SunshinePhaseFailed,
                     "服务端 /serverinfo 未声明 ServerCodecModeSupport，无法协商视频格式",
                     "protocol", 0);
        parkAwaitingReconnect(host, current);
        continue;
      }

      // 5/6. 应用与启动：首次拉 /applist 并缓存目标应用 ID，重连直接用缓存 ID；
      //       /launch 处理主机残留会话（本机建立的同应用 -> resume；否则
      //       confirm-required），缓存 ID 失效时重拉 applist 再试一次（见
      //       pickAndLaunchApp）。
      if (cachedAppId != 0) {
        logWarn(formatText("sunshine: reusing cached app \"%s\" (#%d), skipping /applist",
                           cachedAppTitle.c_str(), cachedAppId));
      }
      tg::sunshine::LaunchOptions launchOptions;
      launchOptions.width = current.width;
      launchOptions.height = current.height;
      launchOptions.fps = current.fps;
      bool resumed = false;
      std::string cancelReason;
      // 首连/手动重连：本次尝试以 connecting 起步（与上面置 connecting 的条件相同），
      // /launch 前发布「正在主机上启动应用…」；自动重连窗口与分辨率/暂停续播保持
      // 各自的相位与文案。
      const bool announceLaunch = reconnectBudget.attempts == 0 && !continuation;
      const PickLaunchOutcome pickOutcome = pickAndLaunchApp(
          host, generation, *client, current, &info, &apps, &cachedAppId,
          &cachedAppTitle, &launchOptions, &launch, &resumed, &cancelReason,
          announceLaunch);
      if (pickOutcome == PickLaunchAborted) {
        if (host.stopRequested(host.user)) break;
        // 手动换代 / 转入后台不是失败；其它（认证已通过的 serverinfo 刷新失败、
        // 取消失败等）属于可自动恢复的失败，计入统一预算。
        if (!generationChanged() &&
            !(host.appInBackground != nullptr && host.appInBackground(host.user))) {
          if (!noteAutoReconnectFailure()) continue;
        }
        continue;
      }
      if (pickOutcome == PickLaunchCancelled) {
        // 用户拒绝或 30 s 超时（超时视同拒绝）：本次连接以 disconnected 结束，
        // 不发 /cancel，主机上正在运行的应用继续运行。
        setHostPhase(host, SunshinePhaseDisconnected,
                     "已取消：主机正在运行 " +
                         (cancelReason.empty() ? std::string("该应用") : cancelReason),
                     "cancelled", 0);
        parkAwaitingReconnect(host, current);
        continue;
      }
      if (pickOutcome == PickLaunchNoApps) {
        setHostPhase(host, SunshinePhaseFailed,
                     "服务端应用列表为空，无法启动 Sunshine 应用", "protocol", 0);
        parkAwaitingReconnect(host, current);
        continue;
      }
      // S-M3：(a) /launch 与 /resume 返回后复查代次。用户已经手动重连时旧代
      // 的结果必须丢弃：不记归属、不进入串流，按换代重新开始。
      if (generationChanged()) {
        logWarn("sunshine: launch result discarded (generation changed)");
        continue;
      }
      // /launch（或 /resume 接管）已成功：从这一刻起本次尝试持有主机会话，
      // 停止/换代时必须按「走到过 /launch」的规则尽力 /cancel。
      launched = true;
      // 记录「这个主机上的会话是本会话建立的」：掉线重连时可以在主机 BUSY 且运行
      // 同一应用的情况下 /resume 接管而不用询问用户是否取消（记录带 owner，
      // 别的会话不能凭它 resume）。
      recordOwnedHostSession(current.host, options.sessionId, cachedAppId);
      logWarn(formatText("sunshine launch: app=\"%s\" (id %d), resumed=%d, sessionUrl set=%d",
                         cachedAppTitle.c_str(), cachedAppId, resumed ? 1 : 0,
                         launch.session_url0.empty() ? 0 : 1));
      }  // !startReady（控制面）

      // /resume 续播快路径（resize/暂停续播）不经过上面的控制面，但会话仍然
      // 是本会话建立的：补记一次归属（对已有记录是幂等更新）。
      if (resumedFastPath)
        recordOwnedHostSession(current.host, options.sessionId, cachedAppId);

      logWarn(formatText("sunshine stream start: %dx%d @ %d fps, %d kbps, resume=%d",
                         current.width, current.height, current.fps,
                         current.bitrate, resumedFastPath ? 1 : 0));
      // 留存 /resume 需要的服务端版本信息（launched 已在拿到会话的路径置真）。
      lastAppVersion = info.appversion;
      lastGfeVersion = info.gfe_version;
      lastCodecSupport = static_cast<int>(info.server_codec_mode_support);

      // 7. 串流（阻塞到终止 / 停止 / 换代）。
      const MediaOutcome outcome =
          runMediaStream(host, current, info.appversion, info.gfe_version,
                         static_cast<int>(info.server_codec_mode_support),
                         launch.session_url0, launch.rikey, launch.rikeyid,
                         generation,
                         // 画面稳定 >= 3 s：流运行中清零一次自动重连预算。
                         [](void* ctx, unsigned long long stableMs) {
                           static_cast<AutoReconnectBudget*>(ctx)->reset();
                           g_autoReconnects.store(0);
                           logWarn(formatText(
                               "sunshine: auto-reconnect budget cleared (picture "
                               "stable for %d ms)",
                               static_cast<int>(stableMs)));
                         },
                         &reconnectBudget);
      backoffMs = 1000;
      // 连接成功（或用户手动换代重新开始）后重置 RTSP「主机尚未就绪」的独立预算。
      if (outcome.connected || outcome.restart) {
        rtspNotReadyRetries = 0;
        rtspNotReadyBackoffMs = 1000;
        reconnectBudget.resumeWindow();  // 离开「主机未就绪」等待
      }
      // S-M2：握手成功**不**清零自动重连总预算——「主机显示会话被占用 → 握手成功
      // → 黑屏 <3 s 被主机结束」每轮都握手成功，若在此清零就会 2 s 退避无限循环。
      // 清零只在 runMediaStream 流运行中「画面稳定 >= 3 s」时经 onPictureStable
      // 回调执行一次（见上）；<3 s 无画面被主机结束继续计一次失败。
      // 应用退到后台：runMediaStream 已按暂停请求停流（顺序与 resize 分支相同），
      // 没有向主机发 /cancel，会话保持 connected。等待/续播逻辑在循环顶部的
      // pausedWaiting 块（resize 失败转暂停也用同一条路径）。
      if (outcome.paused && !outcome.stopped) {
        logWarn(
            "sunshine: stream paused (application in background); waiting for "
            "resume");
        pausedWaiting = true;
        continue;
      }
      // 分辨率调整（窗口拖动/最大化/全屏）：停流 -> /cancel -> 用新尺寸重新
      // launch（Moonlight 的分辨率只能在 launch 时指定）。整个调整沿用同一个
      // generation（不重置请求槽），也不计入 network 重连次数。
      if (outcome.resize && !outcome.stopped) {
        const int newWidth = outcome.resizeWidth;
        const int newHeight = outcome.resizeHeight;
        // new = baseBitrate × (pixels/basePixels)^0.8 × (HEVC ? 0.7 : 1.0)。
        // 0.8 次幂让码率随像素增长得比线性慢；HEVC 再打 0.7（同画质更省）。
        const double ratio =
            basePixels > 0
                ? static_cast<double>(newWidth) * newHeight /
                      static_cast<double>(basePixels)
                : 1.0;
        const bool hevc = resizeUsesHevc(options);
        const double codecFactor = hevc ? 0.7 : 1.0;
        const double raw = static_cast<double>(baseBitrate) *
                           std::pow(ratio, 0.8) * codecFactor;
        long long rounded = 0;
        if (!std::isfinite(raw)) {
          // NaN/inf 按钳位处理：NaN 落最小值，+inf 落最大值。
          rounded = raw > 0.0 ? 80000 : 15000;
        } else {
          rounded = static_cast<long long>(std::llround(raw / 1000.0)) * 1000;
        }
        // 四舍五入到 1000 kbps，再钳在 15000..80000。
        rounded = std::max(15000LL, std::min(80000LL, rounded));
        const int newBitrate = static_cast<int>(rounded);
        logWarn(formatText(
            "sunshine: resize request %dx%d -> ratio %.3f, codec %s (factor %.1f), "
            "scaled bitrate %d kbps (base %dx%d %d kbps)",
            newWidth, newHeight, ratio, hevc ? "HEVC" : "H.264", codecFactor,
            newBitrate, options.width, options.height, baseBitrate));
        current.width = newWidth;
        current.height = newHeight;
        current.bitrate = newBitrate;
        // 续播优先：/resume 带新 mode，Sunshine 返回新的 sessionUrl0/rikey/
        // rikeyid，新流按新分辨率出画。实测停流→首帧约 11.4 s、0 次 RTSP 失败；
        // 而「cancel → 立即再 launch」会撞上陈旧会话，RTSP 握手要等 ~20 s。
        tg::sunshine::LaunchOptions resumeOptions;
        resumeOptions.app_id = cachedAppId;
        resumeOptions.width = newWidth;
        resumeOptions.height = newHeight;
        resumeOptions.fps = current.fps;
        // 停流后主机要拆掉旧会话才会处理 /resume（真机约 10.5 s）。/resume 的
        // 读写超时由 nv_http 单独放宽到 30 s（kLaunchIoTimeoutMs），不再受共享
        // client 的 10 s / 5 s 限制；这里仍用一个专用 connect 超时（15000 ms）的
        // client 交给 resumeWithRetry 重试，用完即弃，不改 makeClientOptions 的
        // 全局默认值（首连与重连的既有节奏保持不变）。
        // 专用 client 的构造也放在 resumeStoppedStream 的 try 里：这一段的任何
        // 失败都走原有的 cancel + launch 回退，而不是落到外层「会话错误 + 退避重连」。
        tg::sunshine::SessionLaunch resumedLaunch;
        const ResumeStreamOutcome resizeResume = resumeStoppedStream(
            host, generation, current, savedHttpsPort, resumeOptions, "resize",
            "正在恢复分辨率…", &resumedLaunch);
        if (resizeResume == ResumeStreamKeepPaused) {
          logWarn(
              "sunshine: application in the background before the resize resume; "
              "keeping the stream paused");
          pausedWaiting = true;
          setHostPhase(host, SunshinePhaseConnected, "已暂停（应用在后台）", "none", 0);
          continue;  // streamPaused 已由 confirmForeground 置真
        }
        if (resizeResume == ResumeStreamOk) {
          // 终审第 1b 项：/resume 途中又回后台时不领 continuation、不 cancel，
          // 只回到暂停等待；回前台后由暂停路径重新续播。
          if (!host.confirmForeground(host.user)) {
            logWarn(
                "sunshine: backgrounded during the resize resume; keeping the "
                "stream paused instead of starting the new stream");
            pausedWaiting = true;
            setHostPhase(host, SunshinePhaseConnected, "已暂停（应用在后台）", "none", 0);
            continue;
          }
          resumeLaunch = resumedLaunch;
          resumeLaunchGeneration = generation;
          resumeAppVersion = info.appversion;
          resumeGfeVersion = info.gfe_version;
          resumeCodecSupport = static_cast<int>(info.server_codec_mode_support);
          pendingResumeLaunch = true;
          resizeContinuation = true;
          continuationTag = "resize";
          continue;
        }
        if (resizeResume == ResumeStreamStopped) {
          // 终审第 3 项：/resume 期间被停止（含成功后的 D3 复核），丢弃结果，
          // 走停止清理：先复核主机会话是否仍属于本会话再决定是否 cancel。
          logWarn(
              "sunshine: session closed while resuming the resized stream; "
              "verifying the host session before cancelling");
          if (launched && client != nullptr)
            cancelHostSessionIfStillOurs(*client, current, cachedAppId);
          launched = false;
          break;
        }
        if (resizeResume == ResumeStreamRestarted) {
          // 终审第 3 项：旧代结果直接丢弃：不 cancel、不领 continuation，
          // 回到循环顶部按新代重连。
          logWarn(
              "sunshine: reconnect requested while resuming the resized stream; "
              "discarding the old result");
          continue;
        }
        // ResumeStreamFailed：回退 cancel+launch 前复核后台意图。
        if (!host.confirmForeground(host.user)) {
          logWarn(
              "sunshine: backgrounded during the resize resume; keeping the stream "
              "paused instead of cancel + launch");
          pausedWaiting = true;
          setHostPhase(host, SunshinePhaseConnected, "已暂停（应用在后台）", "none", 0);
          continue;
        }
        // 回退 cancel+launch 前先复核主机会话是否仍属于本会话（别误停别人的）。
        if (launched && client != nullptr &&
            !cancelHostSessionIfStillOurs(*client, current, cachedAppId)) {
          // 主动 cancel 失败或归属已不属于本会话：不得进入 resize 的重启分支。
          logWarn(
              "sunshine: cancel failed or the host session is no longer ours after the "
              "resize resume; stopping this control operation");
          if (!noteAutoReconnectFailure()) continue;
          setHostPhase(host, SunshinePhaseReconnecting, "取消失败，正在重新连接",
                       "network", backoffMs);
          if (!host.sleepUnlessStopped(host.user, backoffMs)) {
            if (host.stopRequested(host.user)) break;
          }
          backoffMs = std::min(backoffMs * 2, 4000);
          continue;
        }
        launched = false;
        resizeContinuation = true;
        continuationTag = "resize";
        continue;
      }
      // 主机已经结束串流（0/-1）时它自己已经清理过会话，再 /cancel 只会白等一次
      // 网络超时（真机实测 10.5 s）。只有客户端主动停止、或其它错误码（服务端上
      // 可能还留着会话）才发 /cancel。closeSession() 只置 stop 并唤醒本线程，
      // cancel 仍由会话线程在这里发出；进程被杀来不及发的情况由连接时的残留会话
      // 处理兜底（见 pickAndLaunchApp）。
      const bool hostEndedStream =
          outcome.connected &&
          (outcome.terminationCode == 0 || outcome.terminationCode == -1);
      // 「主机未就绪」的 RTSP 重试链：不 cancel（那会杀掉主机上正在启动的应用），
      // 保持归属记录，继续 90 s 预算内的重试；只有用户 stop 才按停止清理处理。
      const bool hostNotReadyRtsp =
          !outcome.connected && rtspFailureIsHostNotReady(outcome);
      if (hostEndedStream && !outcome.stopped) {
        // 主机结束了本机串流：主机会话已经不在本会话手里，归属记录立即作废，
        // 重连时必须重新证明归属——否则会凭旧 appId 自动 /resume，之后正常关窗
        // 还会按旧 launched 误 cancel 别的设备的会话。
        // 用户同时 stop 时不能先清：停止清理要用这条记录复核「主机上跑的是不是
        // 本会话启动的应用」（主机可能只是断开了控制流、应用仍在跑，主机会话
        // 仍属本会话），由 cancelHostSessionIfStillOurs() 收尾清记录。
        clearOwnedHostSession(current.host, options.sessionId);
      }
      if (outcome.stopped) {
        // 停止清理：长时间暂停/后台后别的设备可能已接管主机会话，先复核再 cancel。
        if (client != nullptr)
          cancelHostSessionIfStillOurs(*client, current, cachedAppId);
      } else if (!outcome.restart && !hostEndedStream && !hostNotReadyRtsp) {
        if (client != nullptr) cancelServerSessionBestEffort(*client);
      }
      launched = false;
      if (outcome.stopped) break;
      if (outcome.restart) {
        // 用户手动重连（换代）：旧 attempt 的结果已丢弃，预算清零后进入新 attempt。
        reconnectBudget.reset();
        g_autoReconnects.store(0);
        continue;
      }

      if (!outcome.connected) {
        // 首连/重连时主机可能还没把 RTSP 端口拉起来（应用正在启动）：「连接被拒/
        // 超时类」的握手失败走自己的 90 s 独立预算（契约 C：从第一次失败起 90 s，
        // 退避 1→2→3 s 封顶 3 s），**不**消耗自动重连的 3 次额度、也不启动它的
        // 60 秒窗口——PC 首连可能要十几秒到一分多钟才能就绪。只有 90 秒预算耗尽
        // 时才把这一次失败计入总预算一份，由总预算决定继续还是 failed。
        if (rtspFailureIsHostNotReady(outcome)) {
          const std::chrono::steady_clock::time_point now =
              std::chrono::steady_clock::now();
          if (rtspNotReadyRetries == 0) {
            rtspNotReadyStart = now;
            reconnectBudget.pauseWindow();  // 未就绪等待期间 60 s 窗口暂停计时
          }
          const long long elapsedMs = static_cast<long long>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  now - rtspNotReadyStart).count());
          const long long leftMs = 90000 - elapsedMs;
          if (elapsedMs >= 90000) {
            rtspNotReadyRetries = 0;
            rtspNotReadyBackoffMs = 1000;
            reconnectBudget.resumeWindow();  // 离开未就绪等待，窗口恢复计时
            logWarn(formatText(
                "sunshine: host still not ready for RTSP after 90 s (%lld ms); "
                "stopping the retry",
                elapsedMs));
            // 90 秒独立预算耗尽：只在这里计入统一预算一次。总预算耗尽时
            // noteAutoReconnectFailure() 已切 failed/network 并等手动重连；
            // 仍允许重连时重新起算一段 90 秒预算继续等主机就绪。
            if (!noteAutoReconnectFailure()) continue;
            setHostPhase(host, SunshinePhaseReconnecting, outcome.text, "network",
                         rtspNotReadyBackoffMs);
            if (!host.sleepUnlessStopped(host.user, rtspNotReadyBackoffMs)) {
              if (host.stopRequested(host.user)) break;
            }
            rtspNotReadyBackoffMs = std::min(rtspNotReadyBackoffMs + 1000, 3000);
            continue;
          }
          ++rtspNotReadyRetries;
          logWarn(formatText(
              "sunshine: 主机尚未就绪，第 %d 次重试（剩余 %d ms）",
              rtspNotReadyRetries, leftMs > 0 ? static_cast<int>(leftMs) : 0));
          setHostPhase(host, SunshinePhaseReconnecting, outcome.text, "network",
                       rtspNotReadyBackoffMs);
          if (!host.sleepUnlessStopped(host.user, rtspNotReadyBackoffMs)) {
            if (host.stopRequested(host.user)) break;
          }
          rtspNotReadyBackoffMs = std::min(rtspNotReadyBackoffMs + 1000, 3000);
          continue;
        }
        // 其它启动失败计入统一自动重连预算（3 次 / 60 s，先到者为准）。预算耗尽
        // 时 noteAutoReconnectFailure() 已切 failed/network 并等手动重连。
        if (!noteAutoReconnectFailure()) continue;
        // 启动失败：网络类退避重试；stop 已在 outcome 里。
        setHostPhase(host, SunshinePhaseReconnecting,
                     outcome.text.empty() ? std::string("Sunshine 串流启动失败") : outcome.text,
                     "network", backoffMs);
        if (!host.sleepUnlessStopped(host.user, backoffMs)) {
          if (host.stopRequested(host.user)) break;
        }
        backoffMs = std::min(backoffMs * 2, 4000);
        continue;
      }

      // 连接建立后被终止。先归类「主机结束串流」类的错误码：
      //   * 0  = ML_ERROR_GRACEFUL_TERMINATION（Limelight.h:421）：主机主动结束；
      //   * -1 = Limelight.h 里没有这个常量，它来自控制流：ControlStream.c:1600
      //          （ENET_EVENT_TYPE_DISCONNECT，即对端断开且没有 termination 消息）
      //          与 ControlStream.c:1369（断开握手超时）。Sunshine 的 /cancel、
      //          主机端应用退出都走这条；它与「真正的网络中断」在协议层不可区分。
      // 两者都按「终止前正常画面持续了多久」判定：
      //   * < 3 秒（含从未有画面）：用户还没看到稳定画面，视为主机显示会话状态
      //     变化（控制台会话被接回/远程桌面占用等）造成的瞬时黑屏 -> 自动重连；
      //   * >= 3 秒：用户已经正常观看 -> 主机主动结束，不自动重连。
      if (hostEndedStream && outcome.pictureMs >= 3000) {
        // 用户已经看到 >=3 秒正常画面：主机主动结束（关游戏、/cancel 等）。
        // 不自动重连，停在 disconnected，保留会话供手动重连。
        // （预算已在画面稳定 >= 3 s 时经 onPictureStable 回调清零。）
        logWarn(formatText(
            "sunshine: host ended the stream after %llu ms of picture; no auto "
            "reconnect",
            outcome.pictureMs));
        setHostPhase(host, SunshinePhaseDisconnected, "主机结束了串流", "none", 0);
        parkAwaitingReconnect(host, current);
        continue;
      }
      if (hostEndedStream) {
        // 主机结束串流、但正常画面不到 3 秒（或从未有画面）：典型场景是主机
        // 显示会话被接回/远程桌面占用（tscon 等），串流被主机踢掉，客户端只会
        // 看到黑屏。按「主机显示会话状态变化」处理：走统一自动重连预算
        // （3 次 / 60 s，2/4/8s 退避），每次重新走 /serverinfo ->（resume/cancel）
        // -> /launch。
        if (!noteAutoReconnectFailure()) continue;
        const int delayMs = 2000 << (reconnectBudget.attempts - 1);  // 2s / 4s / 8s
        logWarn(formatText(
            "sunshine: host ended the stream after %llu ms of picture (<3000 ms); "
            "auto reconnect %d/3 in %d ms",
            outcome.pictureMs, reconnectBudget.attempts, delayMs));
        setHostPhase(
            host, SunshinePhaseReconnecting,
            formatText("主机结束了串流且没有画面，%d 秒后自动重连（%d/3）",
                       delayMs / 1000, reconnectBudget.attempts),
            "network", delayMs);
        if (!host.sleepUnlessStopped(host.user, delayMs)) {
          if (host.stopRequested(host.user)) break;
        }
        continue;
      }

      // 其它错误码（网络中断、无视频流量等）：同样计入统一预算，保持
      // reconnecting + 1s..4s 退避重连，/cancel 已在上面发过。
      if (!noteAutoReconnectFailure()) continue;
      setHostPhase(host, SunshinePhaseReconnecting, outcome.text, "network",
                   backoffMs);
      if (!host.sleepUnlessStopped(host.user, backoffMs)) {
        if (host.stopRequested(host.user)) break;
      }
      backoffMs = std::min(backoffMs * 2, 4000);
    } catch (const tg::sunshine::PinMismatchError& error) {
      // 已固定的服务端证书与本次 TLS 握手不一致（主机重装/证书轮换）：不再停在
      // failed/fingerprint-mismatch，直接走自动恢复：删除该 host 的本地旧记录，
      // 下一轮换一张新的客户端证书并重新配对。
      if (host.stopRequested(host.user)) break;
      if (resumeGenerationExpired(host, generation)) {
        logWarn(
            "sunshine: certificate mismatch on an old generation; discarding");
        continue;
      }
      // 本次尝试走到过 /launch（或 /resume 拿到会话）时，按既有规则尽力
      // cancel 主机会话；证书已换时多半失败，cancelServerSessionBestEffort 内部吞掉。
      if (launched && client != nullptr) {
        logWarn(
            "sunshine: certificate mismatch; cancelling the host session (best "
            "effort)");
        cancelServerSessionBestEffort(*client);
      }
      launched = false;
      size_t removed = 0;
      std::string conflict;
      try {
        tg::sunshine::forget_server_pin(current.stateDir, current.host, &removed,
                                        &conflict);
      } catch (const std::exception& dropError) {
        conflict = dropError.what();
      }
      if (!conflict.empty()) {
        setHostPhase(host, SunshinePhaseFailed,
                     std::string("无法清理本地配对记录（需人工处理）：") + conflict,
                     "protocol", 0);
        parkAwaitingReconnect(host, current);
        continue;
      }
      if (++certificateChangedRecoveries > 3) {
        // 有界：连续四次自动恢复仍对不上主机证书。旧记录已删，用户重新连接会
        // 重新配对（不是 manual forget，也不是 fingerprint-mismatch 终态）。
        setHostPhase(
            host, SunshinePhaseFailed,
            std::string("主机证书反复变化，无法自动恢复（") + error.what() +
                "）；请检查主机后重新连接",
            "protocol", 0);
        parkAwaitingReconnect(host, current);
        continue;
      }
      pendingPairReason = "certificate-changed";
      pendingHadLocalPin = true;
      if (host.setPairingReason != nullptr)
        host.setPairingReason(host.user, generation, "certificate-changed");
      logWarn(formatText(
          "sunshine: server certificate changed for host %s; automatic re-pairing",
          current.host.c_str()));
      setHostPhase(host, SunshinePhasePairingRequired,
                   "主机证书已变化，正在自动重新配对", "none", 0);
      continue;
    } catch (const tg::sunshine::NotPairedError& error) {
      // 该 host 在本机没有 pin（例如同一 host 的另一个会话刚完成自动恢复，或
      // 同一主机换了 host 字符串）：TLS 在发出请求前就被拒。下一轮探测会进入
      // 配对流程；不发明新相位，也不把它当成网络错误无限退避。
      if (host.stopRequested(host.user)) break;
      if (resumeGenerationExpired(host, generation)) {
        logWarn("sunshine: not-paired error on an old generation; discarding");
        continue;
      }
      logWarn(formatText(
          "sunshine: no trusted certificate for host %s; pairing required",
          current.host.c_str()));
      pendingPairReason = "not-paired";
      setHostPhase(host, SunshinePhasePairingRequired,
                   "该主机尚未配对（本机没有可信证书），将自动生成配对码",
                   "none", 0);
      continue;
    } catch (const tg::sunshine::PairError& error) {
      // 配对循环内部已归类；这里只是兜底，避免把异常漏成 unknown。
      setHostPhase(host, SunshinePhaseReconnecting,
                   std::string("配对失败：") + error.what(), "pair-failed",
                   backoffMs);
      if (!host.sleepUnlessStopped(host.user, backoffMs)) {
        if (host.stopRequested(host.user)) break;
      }
      backoffMs = std::min(backoffMs * 2, 4000);
    } catch (const tg::sunshine::NvError& error) {
      const std::string message = sanitizeLine(error.what());
      logWarn("sunshine nvhttp error: " + message);
      if (host.stopRequested(host.user)) break;
      if (error.http_status() == 0) {
        // 传输层失败（含超过 1 MiB / XML 过复杂的「主机异常响应」）：可自动恢复，
        // 计入统一预算。
        if (resumeGenerationExpired(host, generation)) continue;
        if (!noteAutoReconnectFailure()) continue;
        setHostPhase(host, SunshinePhaseReconnecting, message, "network",
                     backoffMs);
        if (!host.sleepUnlessStopped(host.user, backoffMs)) {
          if (host.stopRequested(host.user)) break;
        }
        backoffMs = std::min(backoffMs * 2, 4000);
      } else {
        setHostPhase(host, SunshinePhaseFailed, message, "protocol", 0);
        parkAwaitingReconnect(host, current);
      }
    } catch (const std::exception& error) {
      const std::string message = formatText("Sunshine 会话错误：%s", error.what());
      logWarn(message);
      if (host.stopRequested(host.user)) break;
      if (resumeGenerationExpired(host, generation)) continue;
      if (!noteAutoReconnectFailure()) continue;
      setHostPhase(host, SunshinePhaseReconnecting, message, "network",
                   backoffMs);
      if (!host.sleepUnlessStopped(host.user, backoffMs)) {
        if (host.stopRequested(host.user)) break;
      }
      backoffMs = std::min(backoffMs * 2, 4000);
    }
  }

  // 会话线程退出都是因为 stop（其它终态都在 parkAwaitingReconnect 后继续循环）：
  // 只清本会话自己的归属记录，别的会话（例如同一主机的另一个窗口）的记录不动，
  // 否则对方掉线重连会被要求「先结束自己的应用」。
  if (host.stopRequested(host.user))
    clearOwnedHostSession(options.host, options.sessionId);

  // 终态不在这里写 phase：宿主的适配层按和 RDP 完全相同的规则收尾
  // （failed / trust-required 保持原样，其余收成 disconnected）。
  {
    std::lock_guard<std::mutex> lock(g_media.textMutex);
    g_media.terminationText.clear();
  }
  } catch (const std::exception& error) {
    // 只兜循环之外的残余异常（走到这里说明会话线程已经无法继续正常循环）。
    try {
      logWarn(std::string("sunshine: session thread aborted by an unexpected exception: ") +
              error.what());
      setHostPhase(host, SunshinePhaseFailed,
                   "Sunshine 会话线程异常终止，请重试", "protocol", 0);
      parkAwaitingReconnect(host, options);
    } catch (...) {
    }
  } catch (...) {
    try {
      logWarn("sunshine: session thread aborted by an unknown exception");
    } catch (...) {
    }
  }
}

}  // namespace tianguan
