// SPDX-License-Identifier: GPL-3.0-or-later
//
// Sunshine / Moonlight 会话后端（只在 OHOS 目标里编译，TIANGUAN_WITH_SUNSHINE）。
//
// 与 rdp_backend.h 同一套宿主契约：后端自己拥有一次完整的连接尝试
// （身份 -> /serverinfo -> 需要时配对 -> /applist -> /launch -> LiStartConnection
//  -> 断线重连 -> 停止），但它不认识 diagnostics.cxx 的 SessionState，所有状态写入、
// 帧提交和输入出队都通过下面的 SunshineHost 回调完成。宿主的适配层负责和 VNC/RDP
// 完全相同的 stop / generation 语义、phase / errorCode 体系和 BGRA 帧镜像。
//
// 主机会话所有权约束（S-M1 / X1 / X3）。同一 Sunshine 主机同一时刻只允许一个
// 会话窗口，由 ArkTS 层守卫（与 RDP 同账号规则一致）；原生侧不做本机名额互斥。
// 主机上正在运行的应用若不是本会话建立的（没有本会话的归属记录、也没有本会话的
// 续播凭据），绝不自动 /cancel：进入 confirm-required 等用户应答（30 s 超时按
// 拒绝处理），只有用户允许后才执行一次 /cancel + /launch。
//
// 「主机结束串流」类的终止错误码是 0（ML_ERROR_GRACEFUL_TERMINATION，
// Limelight.h:421）与 -1（控制流被对端断开且没有 termination 消息，
// ControlStream.c:1600 / 1369；Sunshine 的 /cancel 与主机端应用退出都走这条）。
// 判定按「终止前正常画面的持续时长」= 最近非黑帧 - 首个非黑帧：< 3000 ms（含
// 从未有画面）视为主机显示会话状态变化（控制台会话被接回、被远程桌面占用等）
// 造成的瞬时黑屏，自动重连；>= 3000 ms 说明用户已正常观看，按主机主动结束处理，
// 不自动重连。
//
// 自动重连统一预算（S-M2）：除用户停止、认证类失败（PinMismatch/NotPaired）、
// 配对流程（有自己的 3 次换码上限）和用户明确取消外，任何需要重试的失败都计入
// 同一预算——首次失败起 60 秒内最多自动重连 3 次，先到者为准；超预算进入
// failed/network 并等用户手动重连。主机未就绪（RTSP 被拒/超时）另有 90 秒独立
// 预算：它不消耗 3 次额度、也不启动 60 秒窗口，只有 90 秒预算耗尽时才计一次
// 总预算。手动重连、成功连上或换代时清零。
//
// 手动重连与握手（S-M3）：/launch、/resume 与 LiStartConnection 返回后都复核
// generation；握手期间换代由看门狗调用 LiInterruptConnection() 中断，返回后
// 丢弃旧代结果、不进入串流，直接按换代开始下一次尝试。
//
// 线程模型（详见 sunshine_backend.cxx 顶部注释）：
//   * 会话线程：本文件 runSunshineSession()，负责 HTTP 控制面、common-c 的
//     启动/停止，以及连接建立后的等待循环；
//   * 输入线程：连接建立后由后端自开，10ms 节拍调用 host.drainInput()；
//   * common-c 回调线程：视频解码、音频解码、连接终止（终止回调由 common-c
//     自己的 detached 线程投递）；这些回调只写本文件的进程级状态，或调用
//     宿主里持锁的适配函数。
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace tianguan {

// 数值与 diagnostics.cxx 的 SessionPhase 一一对应（适配层 static_assert 校验）。
// 这里重复定义是为了让后端不包含 VNC 侧的翻译单元。PairingRequired 是本次新增的
// 状态：客户端已生成并展示 4 位配对码、正在等用户在主机网页输入；配对请求在飞
// 期间保持该相位，既不算失败也不算已连接。ConfirmRequired 也属于「等用户动作」：
// 主机上正在运行的应用不是本客户端建立的会话，必须由用户明确同意后才能发
// /cancel + /launch（状态 JSON 的 confirm 对象描述这次询问）。
enum SunshinePhase {
  SunshinePhaseConnecting = 0,
  SunshinePhaseConnected = 1,
  SunshinePhaseDisconnected = 2,
  SunshinePhaseFailed = 3,
  SunshinePhaseTrustRequired = 4,
  SunshinePhaseReconnecting = 5,
  SunshinePhasePairingRequired = 6,
  SunshinePhaseConfirmRequired = 7
};

// 一次连接尝试需要的全部参数。调用方在会话线程启动前从 SessionState 拷出。
struct SunshineOptions {
  std::string host;
  // 会话 id（diagnostics 的 sessionId）：主机会话归属记录的持有者标识（决定
  // 「这个主机会话是不是本会话建立的」），不参与协议。调用方必须填。
  std::string sessionId;
  int port = 47989;          // Sunshine 的 HTTP 端口（HTTPS 默认取 port - 5）
  std::string stateDir;      // 应用沙箱绝对路径：身份、服务端 pin 都落在这里
  std::string app = "Desktop";
  int width = 1280;
  int height = 720;
  int fps = 60;
  int bitrate = 5000;        // kbps
  std::string formats;       // "h264,hevc"；空 = 按设备硬解能力自动
  bool encryption = true;    // false -> ENCFLG_NONE（sunshineEncryption=none）
  // 会话级「音频禁止」标记（diagnostics.cxx 的 setAudioMuted）。空指针 = 不静音。
  // 后端只拷贝 shared_ptr：每次连接尝试新建的 sink 按它初始化，运行中由音频
  // 解码回调比较最新值并在一个音频包内切换。
  std::shared_ptr<std::atomic<bool>> audioMuted;
};

// 画面全黑检测（Sunshine 专用，进程级单例，与 common-c 的回调状态同一生命周期）。
//
// 视频 sink 在 AVCodec 输出回调线程里对每一帧做稀疏亮度采样（每 16 行取一行、
// 每 16 像素取一个点，取 R/G/B 平均并忽略 alpha；平均亮度 < 4 判为黑帧），然后
// 只调用 sunshineNoteVideoLuma() 上报该帧的单调时钟毫秒时刻与黑/非黑判定；连续
// 全黑时长由状态读取方在读取时换算，解码线程上不做时间差、不加锁。
//   blackMs        当前连续全黑（或本次尝试迟迟没有帧）的毫秒数，出现非黑帧即清零；
//   lastFrameAgeMs 距最近一帧解码完成的毫秒数；本次尝试还没有帧时等于自视频
//                  setup 以来的毫秒数。
// 这些量只用于诊断/界面提示，不改变视频路径本身。
struct SunshinePictureStatus {
  SunshinePictureStatus() : blackMs(0), lastFrameAgeMs(0) {}
  unsigned long long blackMs;
  unsigned long long lastFrameAgeMs;
};

// 视频解码回调线程每解码出一帧调用一次。frameTimeMs 是单调时钟毫秒，black 是
// 该帧的亮度判定（见上）。只写两个原子时间戳，可在任意线程调用。
void sunshineNoteVideoLuma(unsigned long long frameTimeMs, bool black);
// 状态读取（任意线程）：返回当前尝试的画面状态；没有活动串流时两个量都是 0。
SunshinePictureStatus sunshinePictureStatus();

// 一帧解码结果的矩形（BGRA_8888，stride = w * 4）。和 RdpRect 同义，只是命名空间
// 上属于 Sunshine；视频解码实现通过 SunshineFrameSink 交给宿主。
struct SunshineRect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
  int stride = 0;
  const uint8_t* pixels = nullptr;
};

// 从共享会话队列取出的输入事件。后端自己维护按下的键/按钮集合，所以 release
// 能精确抬起它自己按下的东西。
struct SunshineInputSink {
  void* ctx = nullptr;
  // x/y 已是远端像素（宿主按 contain 缩放换算过），mask 是 RFB 约定：
  // bit0 左键、bit1 中键、bit2 右键、bit3 滚轮上、bit4 滚轮下。
  void (*pointer)(void* ctx, int x, int y, int mask) = nullptr;
  void (*key)(void* ctx, int keysym, int pressed) = nullptr;
  // Already-validated UTF-8 composed text (sendText). The backend forwards the
  // whole string with one LiSendUtf8TextEvent call and never logs its content.
  void (*text)(void* ctx, const std::string& text) = nullptr;
  // Moonlight 协议没有剪贴板通道，后端只记录并忽略（注释见 .cxx）。
  void (*clipboard)(void* ctx, const char* text) = nullptr;
  // releaseSessionInput() 推进了释放纪元：抬起本次尝试按下的所有键和按钮。
  void (*release)(void* ctx) = nullptr;
};

// 暂停等待的结果。
enum PauseWaitResult {
  PauseWaitResume = 0,          // 领到续播请求（streamPaused 已清）
  PauseWaitAborted = 1,         // stop 或换代（调用方用 stopRequested 区分）
  PauseWaitStillBackground = 2  // 续播到达时应用仍在后台：请求已丢弃，保持暂停
};

// 会话侧桥。除 stopRequested()/generation() 可在任意线程查询外，全部回调都由
// 后端在会话线程或后端自开的输入线程里调用；宿主实现只用各自会话锁做短临界区，
// 因此从非会话线程调用是安全的（见 diagnostics.cxx 适配层的注释）。
struct SunshineHost {  void* user = nullptr;

  bool (*stopRequested)(void* user) = nullptr;
  int (*generation)(void* user) = nullptr;
  // 自动重试时递增 generation（与 RDP 的 beginAttempt 同义）。*lastApplied 由后端持有。
  int (*beginAttempt)(void* user, int* lastApplied) = nullptr;
  // error/errorCode 可为 null，分别表示 "" / "none"。
  void (*setPhase)(void* user, int phase, const char* error,
                   const char* errorCode, int retryInMs) = nullptr;
  bool (*sleepUnlessStopped)(void* user, int milliseconds) = nullptr;
  // 一直等到用户手动重连或停止（用于不会自愈的失败）。
  void (*waitForReconnect)(void* user) = nullptr;
  // pairing-required 阶段由客户端自动生成 4 位配对码并在这里发布（空串表示清除）。
  // 用户到主机 Sunshine 网页的 PIN 页输入同一个码；配对请求期间相位保持
  // pairing-required，状态 JSON 的 pairing.pin 就是它。配对码不打印到日志。
  void (*setPairingCode)(void* user, int generation, const char* pin) = nullptr;
  // 进入配对的原因（状态 JSON pairing.reason）：
  //   "not-paired" / "host-revoked" / "certificate-changed" / "pair-failed"。
  // 空串表示清除（配对成功后）。
  void (*setPairingReason)(void* user, int generation, const char* reason) = nullptr;
  // 客户端证书 SHA-256（完整 64 hex、大写、冒号分隔）：pairing-required 的
  // 状态 JSON pairing.clientCertSha256，以及第五阶段 401 指引中的短指纹来源。
  void (*setClientCertFingerprint)(void* user, int generation,
                                    const char* sha256) = nullptr;
  // /serverinfo 的 appversion，pairing-required 时随状态 JSON 的 pairing 字段展示。
  void (*setServerAppVersion)(void* user, int generation,
                              const char* appVersion) = nullptr;
  // 实际启动的应用标题（/applist 匹配结果），作为状态 JSON 的可选字段。
  void (*setAppTitle)(void* user, int generation, const char* title) = nullptr;

  // confirm-required 的询问内容（契约：状态 JSON 的 confirm 对象）。只在相位进入
  // confirm-required 之前发布一次；离开该相位时宿主清空。runningApp/Name 是主机
  // /serverinfo 的 currentgame 在 /applist 里匹配到的标题（查不到用 "#<id>"），
  // targetApp/Name 是本次要启动的应用标题。kind 目前只有 "cancel-and-start"。
  void (*setConfirmRequired)(void* user, int generation, const char* kind,
                             const char* runningApp, const char* runningAppName,
                             const char* targetApp, const char* targetAppName,
                             int timeoutMs) = nullptr;
  // 取走用户对 confirm-required 的应答（NAPI resolveSunshineConfirm）：1 = 允许
  // 取消并启动，-1 = 拒绝，0 = 还没有应答（取走即清，后端只消费一次）。
  int (*takeConfirmAnswer)(void* user) = nullptr;

  // 重建帧镜像（视频 setup 时调用一次）：语义与 RdpHost::resizeFrame 完全相同。
  void (*resizeFrame)(void* user, int generation, int width, int height) = nullptr;
  // 提交一帧解码结果（BGRA）：语义与 RdpHost::commitFrame 完全相同。
  void (*commitFrame)(void* user, int generation, const SunshineRect* rects,
                      size_t count, int width, int height) = nullptr;
  // 零拷贝视频路径（Sunshine 专用，可选）：由宿主把会话的渲染表面包成外部纹理源。
  //   acquireExternalSource: 成功时填 *textureId（OES 纹理）与 *nativeWindow（给
  //     OH_VideoDecoder_SetSurface 的 OHNativeWindow，用 void* 表示）；返回 false
  //     表示渲染表面还没 attach / 超时 / 被隐藏，视频路径会回退 Buffer 模式。
  //     会在 common-c 视频线程（setup 内）阻塞等待，最长约 10 秒。
  //   setSourceSize: Surface 模式的有效画面尺寸（无 stride/像素格式），宿主据此
  //     更新状态里的宽高并按新尺寸重建（空的）镜像。
  //   releaseExternalSource: 归还外部纹理源；视频路径保证在解码器 Stop/Destroy
  //     之后才调用，宿主可以安全销毁 OH_NativeImage。
  bool (*acquireExternalSource)(void* user, int generation, unsigned int* textureId,
                                void** nativeWindow) = nullptr;
  void (*setSourceSize)(void* user, int generation, int width, int height) = nullptr;
  void (*releaseExternalSource)(void* user, int generation) = nullptr;

  // 客户端主动分辨率（NAPI requestDesktopSize）：会话线程在已连接期间每 200ms
  // 取一次。返回 true 时填 width/height，并把请求槽标记为 in-flight；语义与
  // RdpHost 的同名回调一致（一次只处理一个，处理期间到达的新请求只保留最后一个）。
  bool (*takeDesktopSizeRequest)(void* user, int* width, int* height) = nullptr;
  // 结束 in-flight 请求：applied=true 表示按新尺寸重启的串流已经建立（Sunshine
  // 没有服务端应答，这就是正 ack）；false/终态表示失败或会话结束，只清 in-flight
  // 与 resize 标记，不改 resizeSupport（保持 unknown）。
  void (*finishDesktopSizeRequest)(void* user, int generation, int width,
                                   int height, bool applied) = nullptr;

  // 应用整体退到后台的暂停请求（NAPI pauseSunshineStream()）：会话线程在已连接、
  // 串流进行中每 200 ms 取一次。true = 取到一个尚未处理的暂停请求（取走即清）；
  // 停流后不向服务端发 /cancel，主机上的应用继续运行。
  bool (*takePauseRequest)(void* user) = nullptr;
  // 暂停期间等待续播请求（NAPI resumeSunshineStream()）。消费续播时若
  // appInBackground 仍为真，返回 PauseWaitStillBackground 并保留 streamPaused
  // （由调用方记录并继续等待）；返回 PauseWaitAborted 表示被 stop 或换代打断。
  PauseWaitResult (*waitForPauseResume)(void* user, int generation) = nullptr;
  // 应用后台意图（desk 锁）：只由 pause/resume NAPI 改写，不随相位清除。
  bool (*appInBackground)(void* user) = nullptr;
  // 起流/续播副作用前的原子复核：应用在后台时返回 false，并把会话重新标记为
  // 暂停（streamPaused=true，丢弃未消费的暂停/续播请求）。调用方必须回到暂停
  // 等待，绝不能在这个状态下发新流或 cancel+launch。
  bool (*confirmForeground)(void* user) = nullptr;
  // 后台时等回前台（100 ms 轮询）；返回 false 表示被 stop 打断。
  bool (*waitForForeground)(void* user) = nullptr;

  // 主机光标（本地光标模式）：Sunshine 的光标画在视频里，延迟等于视频链路，
  // 所以用「Ctrl+Alt+Shift+N」切换主机全局 display_cursor（Sunshine input.cpp
  // apply_shortcut），再由客户端显示本地系统光标。该状态是主机进程级、跨会话
  // 保持的，客户端只能记录、无法查询。输入线程每 tick 取一次待发送目标：
  // 返回 true 时 *hidden 是目标值（peek，不清除；发送成功后用 noteCursorHidden
  // 确认，失败下一 tick 重试）。
  bool (*takeCursorHiddenRequest)(void* user, bool* hidden) = nullptr;
  // 组合键发送成功：更新本地记录并清掉待发标记。
  void (*noteCursorHidden)(void* user, int generation, bool hidden) = nullptr;

  // 清掉上一次连接遗留的指针/按键输入，返回 releaseEpoch。
  unsigned (*prepareInput)(void* user) = nullptr;
  // 把队列整体换出后逐条喂给 sink；*appliedRelease 在真正释放后推进。
  void (*drainInput)(void* user, const SunshineInputSink* sink,
                     unsigned* appliedRelease) = nullptr;
};

// 手柄透传（Sunshine/Moonlight）。NAPI 线程直接调用（common-c 输入 API 线程安全、
// 内部排队）；未连接（流未建立）时返回 false 且不排队。buttons 是 Moonlight 按钮
// 位图（A_FLAG/B_FLAG/...）；扳机 0..255、摇杆 -32768..32767（越界钳位）。首次
// 调用会先发 arrival（controller 0，mask 0x0001，LI_CTYPE_XBOX）；与上次完全相同的
// 状态不重复发送。
bool sunshineSendGamepad(uint32_t buttons, uint8_t leftTrigger,
                         uint8_t rightTrigger, int leftStickX, int leftStickY,
                         int rightStickX, int rightStickY);
// 移除手柄（窗口失焦/关闭前）：发 mask=0 的空 MC 事件并清「已到达」；没 arrival
// 过时是 no-op。返回 false 表示当前没有可用的输入流。
bool sunshineReleaseGamepad();
// 只抬起所有按键 / 摇杆回中并保留虚拟手柄（失焦 / 隐藏 / 按键取消时）：未 arrival
// 过时什么都不发（绝不触发 arrival）；已到达且上次状态已是中性时不重发。返回 false
// 表示当前没有可用的输入流或发送失败。
bool sunshineReleaseGamepadButtons();

// 阻塞直到宿主要求停止。内部按 generation 执行
// 「serverinfo -> 必要时配对 -> 选应用 -> launch -> 串流 -> 断线退避重试」循环。
void runSunshineSession(const SunshineHost& host, const SunshineOptions& options);

}  // namespace tianguan
