// SPDX-License-Identifier: GPL-3.0-or-later
//
// Remote-page presenter: XComponent(SURFACE) + native EGL/GLES render thread,
// one per session (see render.h). Evolved from the glspike experiment
// (.work/glspike/REPORT.md), which proved this path keeps the application GPU
// allocation flat where Canvas + drawImage leaked one cached texture +
// Vulkan buffer per frame into RenderService.
#include "diagnostics.h"
#include "recorder.h"
#include "render.h"
#include "sunshine_backend.h"
#include "sunshine_video.h"
#include "view_geometry.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <hilog/log.h>
#include <native_image/native_image.h>
#include <native_window/external_window.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

const char* kTag = "TianguanRender";
const unsigned int kDomain = 0x0000;
// Poll cadence while waiting for the next frame. A NONE poll is one mutex +
// a few compares; 250 wakeups/s is negligible next to the 60 fps swap loop
// the spike ran, and catches a new committed version within a few ms.
const int kIdlePollMs = 4;
// 录制期间无新帧时，原本无限期的等待最多等这么久就回来提交一次保底帧（/认领停止）。
const int kRecordingIdleWaitMs = 500;
// Present errors are retried a few times (a resize can transiently fail a
// swap) before the thread gives up; ArkTS re-attaches when that happens.
const int kMaxSwapFailures = 8;
// 帧可用计数封顶：信号只需要知道「还有多少帧待取」，超过上限继续累加没有意义，
// 还可能在长时间挂起后溢出。合并回调后最多 64 帧，够覆盖任何正常积压。
const int kMaxPendingFrames = 64;
// 一次醒来最多排空这么多帧：追上最新一帧的批量上限；超出部分放回计数，下一轮循环
// 立即继续，避免异常积压时在单个循环里长时间占住渲染线程。
const int kMaxDrainFramesPerWake = 8;
// A surface that reports no usable geometry for this many polls (~1 s at the
// idle cadence) is treated as dead; the renderer fails and ArkTS re-attaches.
const int kMaxSurfaceQueryFailures = 250;
// How often the stats snapshot is refreshed while no frames arrive, so an
// idle renderer still reports a current state/fps (decaying to 0).
const int kStatsPublishMs = 250;
// 静态桌面重画（geometryDirty && presented）失败后的重试间隔：窗口错误时不能紧循环
// 重画同一张纹理。
const int kStaticRedrawRetryMs = 16;
// 无窗待命时对 retrySurfaceId 的重试间隔：换绑暂时失败（或窗口尺寸/交换连续报错）后
// 不能永久黑屏——只要目标还在，就每隔这么久重试一次绑定。
const int kRebindRetryMs = 100;

long long NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// ---------------------------------------------------------------------------
// 帧延迟分段统计（5 秒窗口）
//
//   lag           取到帧的时刻 - 镜像提交时间戳（FrameGrab::commitTimeUs）：
//                 画面在镜像里等了多久才被渲染线程取走；
//   pickupToSwap  取到帧到 eglSwapBuffers 返回（拷贝 + 上传 + 绘制 + 提交给
//                 合成器），即渲染线程自己这一段；
//   outFps        窗口内真正上屏（swap 成功）的帧率。
//
// 每帧只做两次 steady_clock 读取和一次直方图自增；P95 用 1 ms 一桶的直方图求，
// 不排序、不留无界样本。结果以进程级快照发布（render.h 的 RenderFramePerf），
// 后端 5 秒汇总行和 statusJson.perf 在任意线程读。
// ---------------------------------------------------------------------------
const size_t kFramePerfBucketCount = 2001;  // 0..1999 ms + >=2000 ms 溢出桶

struct FramePerfHistogram {
  FramePerfHistogram() : count(0), sumUs(0) {
    std::memset(buckets, 0, sizeof(buckets));
  }
  void add(long long us) {
    if (us < 0) return;
    ++count;
    sumUs += us;
    size_t bucket = static_cast<size_t>(us / 1000);
    if (bucket >= kFramePerfBucketCount) bucket = kFramePerfBucketCount - 1;
    if (buckets[bucket] != 0xffffffffu) ++buckets[bucket];
  }
  void reset() {
    count = 0;
    sumUs = 0;
    std::memset(buckets, 0, sizeof(buckets));
  }
  double avgMs() const {
    return count != 0 ? static_cast<double>(sumUs) / static_cast<double>(count) / 1000.0
                      : 0.0;
  }
  double p95Ms() const {
    if (count == 0) return 0.0;
    const long long target = (count * 95 + 99) / 100;
    long long running = 0;
    for (size_t i = 0; i < kFramePerfBucketCount; ++i) {
      running += buckets[i];
      if (running >= target) return static_cast<double>(i);
    }
    return static_cast<double>(kFramePerfBucketCount - 1);
  }
  long long count;
  long long sumUs;
  uint32_t buckets[kFramePerfBucketCount];
};

std::mutex g_framePerfMutex;
tianguan::RenderFramePerf g_framePerf;

std::string JsonEscape(const std::string& text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n') {
      out += "\\n";
    } else if (c == '\r') {
      out += "\\r";
    } else if (static_cast<unsigned char>(c) < 0x20) {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

void LogLine(const char* line) {
  OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag, "%{public}s", line);
}

void LogWarn(const char* line) {
  OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "%{public}s", line);
}

// Diagnostic summaries use DEBUG: they are periodic timings, not errors, and
// must not spam the default log level. One-shot and error lines stay WARN.
void LogDebug(const char* line) {
  OH_LOG_Print(LOG_APP, LOG_DEBUG, kDomain, kTag, "%{public}s", line);
}

long long NowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// ---------------------------------------------------------------------------
// Process-wide EGLDisplay. eglInitialize/eglTerminate are NOT per-thread or
// per-consumer: one renderer terminating the default display would kill every
// other renderer's context (several sessions can present at once). The
// display is therefore initialized once for the whole process and never
// terminated; each renderer destroys only its own EGLSurface/EGLContext and
// native window. Renderers may come and go freely underneath it.
// ---------------------------------------------------------------------------
std::mutex g_displayMutex;
EGLDisplay g_display = EGL_NO_DISPLAY;
bool g_displayTried = false;

EGLDisplay AcquireSharedDisplay() {
  std::lock_guard<std::mutex> lock(g_displayMutex);
  if (g_display != EGL_NO_DISPLAY || g_displayTried) return g_display;
  g_displayTried = true;
  EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  int major = 0;
  int minor = 0;
  if (display == EGL_NO_DISPLAY || eglInitialize(display, &major, &minor) != EGL_TRUE) {
    if (display != EGL_NO_DISPLAY) eglTerminate(display);
    display = eglGetPlatformDisplay(EGL_PLATFORM_OHOS_KHR, EGL_DEFAULT_DISPLAY, nullptr);
    if (display == EGL_NO_DISPLAY ||
        eglInitialize(display, &major, &minor) != EGL_TRUE) {
      if (display != EGL_NO_DISPLAY) eglTerminate(display);
      display = EGL_NO_DISPLAY;
    }
  }
  g_display = display;
  return g_display;
}

// --- Zero-copy surface source (Sunshine) -----------------------------------
//
// OH_NativeImage owns a producer OHNativeWindow that the video decoder renders
// into, and the consumer side that turns the newest buffer into an OES
// external texture. Its frame-available callback runs on an internal thread:
// it may only record the arrival time, bump a pending-frame counter and wake
// the render thread (calling GL or NativeImage from that callback is
// forbidden). The signal is shared_ptr-owned by the Renderer and marked dead
// before the NativeImage is destroyed, so a late callback can never touch a
// freed renderer.
//
// 滞后累积的机制：平台把已经到达的 buffer 按先进先出顺序交给
// UpdateSurfaceImage，每调用一次只前进一帧；帧可用回调却是每帧一次。如果用一个
// 布尔标志合并回调，两次回调只会消费一帧，旧帧就一直留在平台队列里；此后每来一帧
// 仍然只消费一帧，滞后帧数只增不减（卡顿、帧突发、帧率切换都会加一帧），只有重建
// 串流才清零。这就是「连得越久延迟越高，重连后恢复」。所以信号改成计数
// （pendingFrames），渲染线程一次醒来把排队的帧全部取到最新，只绘制最后一帧。
struct Renderer;  // forward declaration for the weak_ptr below

struct ExternalFrameSignal {
  ExternalFrameSignal() : alive(true), lastFrameUs(0) {}
  std::mutex mutex;               // guards alive + owner
  bool alive;
  std::weak_ptr<Renderer> owner;  // set once the shared_ptr exists
  // 已到达但还没被 UpdateSurfaceImage 消费的帧数（封顶 kMaxPendingFrames）。
  // 回调每帧 +1；渲染线程一次醒来整体取走，把「有没有帧」变成「还有多少帧」。
  std::atomic<int> pendingFrames{0};
  std::atomic<long long> lastFrameUs;  // NowUs() at the callback
};

// Defined after Renderer (it needs the complete type to notify its wake cv).
void OnExternalFrameAvailable(void* context);

/** One status snapshot, guarded by the renderer's stats mutex. */
struct RenderStats {
  std::string state = "starting";  // starting|running|suspended|stopped|failed
  std::string surfaceId;
  std::string error;
  long long frames = 0;        // presented frames (successful swaps)
  long long swapFailures = 0;
  long long uploads = 0;       // glTexSubImage2D calls
  long long fullUploads = 0;   // uploads that covered the whole texture
  long long skips = 0;         // polls that found nothing new
  double fps = 0.0;
  int width = 0;               // last seen EGL surface size
  int height = 0;
  int texWidth = 0;            // texture (== remote framebuffer) size
  int texHeight = 0;
  // Presented geometry, exactly the rectangle the last draw used. This is the
  // single source of truth ArkTS maps input from (never recomputed there).
  int contentLeft = 0;   // surface pixels, top-left origin
  int contentTop = 0;
  int contentW = 0;
  int contentH = 0;
  double contentScale = 1.0;   // contentW / texWidth
  double contentScaleY = 1.0;  // contentH / texHeight
  double zoom = 1.0;           // clamped zoom actually used
  double panX = 0.0;           // effective pan after clamping (surface pixels)
  double panY = 0.0;
  int frameVersion = -1;       // last consumed mirror version
  long long elapsedMs = 0;
  int lastEglError = 0;
  bool suspended = false;
};

struct Renderer {
  explicit Renderer(const std::string& id, bool startSuspended)
      : sessionId(id),
        suspended(startSuspended),
        frameSignal(new ExternalFrameSignal()) {}
  const std::string sessionId;
  std::thread thread;  // owned by whoever joins; moved out under `mutex`
  // Control block: park/wake plus thread ownership. The loop re-checks these
  // every iteration and parks while suspended. detach() sets stopRequested
  // and notifies; joining is handed to a reaper so UI callbacks never block
  // on a swap that may be stuck in the driver.
  std::mutex mutex;
  std::condition_variable wake;
  bool suspended;
  bool stopRequested = false;
  // View transform: written by the NAPI thread, read once per loop iteration
  // by the render thread. The mutex only ever guards three doubles (never held
  // during uploads, draws or swaps), and viewDirty asks the idle loop to
  // redraw the already-uploaded texture once after a change.
  std::mutex viewMutex;
  double viewZoom = 1.0;
  double viewPanX = 0.0;
  double viewPanY = 0.0;
  std::atomic<bool> viewDirty{false};
  std::mutex statsMutex;
  RenderStats stats;
  // 录制：最近一次交给 recordingSubmitFrame 的帧参数（仅渲染线程读写）。空闲
  // 重提上一帧与停止时补尾帧都从这里取；矩阵按值保存（调用方可能传栈上数组）。
  unsigned int lastFrameTexture = 0;
  bool lastFrameExternal = false;
  float lastFrameMatrix[16] = {1.0f, 0.0f, 0.0f, 0.0f,
                               0.0f, 1.0f, 0.0f, 0.0f,
                               0.0f, 0.0f, 1.0f, 0.0f,
                               0.0f, 0.0f, 0.0f, 1.0f};
  int lastFrameWidth = 0;
  int lastFrameHeight = 0;
  // --- Zero-copy surface source (Sunshine) --------------------------------
  // Control commands are executed on the render thread (it owns the GL
  // context); the caller blocks on taskDone. At most one command is in flight.
  std::mutex taskMutex;
  std::condition_variable taskDone;
  // 命令槽（只有建源 kind==1 与 swap interval kind==3 走这里；释放走独立的
  // releasePending 请求）。taskId 每条命令递增，调用方与渲染线程靠它认领结果：
  // 渲染线程只在槽位仍属于自己时清槽/发布，晚到的结果绝不覆盖后来的命令。
  int taskKind = 0;  // 0 = none, 1 = create external source, 3 = swap interval
  int taskId = 0;    // 最近一条命令的编号（taskMutex 内递增）
  bool taskTaken = false;  // 渲染线程是否已经取走槽里这一条（调用方撤销时靠它区分）
  bool taskFinished = false;
  int taskDoneId = 0;  // taskFinished 属于哪一条命令
  // kind==1（建源）的结果已经发布、但请求方还没领取：等槽方（kind==3 / 新建源）不得
  // 进槽。没有它时渲染线程一清 taskKind 就开放共享槽，等槽的 swap-interval 投递方可以
  // 抢在建源请求方之前覆盖 taskId/taskFinished/taskDoneId，建源方等满 2 s 返回 false，
  // 但渲染线程已经持着一条没人认领的活源。请求方在领取结果的同一个 taskMutex 临界区
  // 清掉它；退出路径也清。
  bool taskResultPending = false;
  bool taskOk = false;
  unsigned int taskTextureId = 0;
  int taskSwapInterval = 1;  // 受 taskMutex 保护（kind == 3 的参数）
  // 建源命令超时后调用方可能放弃它：调用方在 taskMutex 内记下这条编号，渲染线程建好
  // 源之后、发布之前看到它就回滚，不发布一个没人要的 producer。
  int abandonedId = 0;
  // taskKind != 0 的无锁镜像：等待谓词在 renderer->mutex 下只读这个原子量，避免「持控制
  // 锁再取 taskMutex」的嵌套。投递方与 taskKind 一起置位，执行方与 taskKind 一起清位。
  std::atomic<int> taskPending{0};
  // 本会话生效的 EGL swap interval（0 = 不等 vsync，1 = 等 vsync）。默认 1；只有
  // Sunshine 会话在 sunshineVsync=false 时才设 0（渲染线程执行）。
  std::atomic<int> swapInterval{1};
  NativeWindow* taskWindow = nullptr;
  std::atomic<bool> loopFinished{false};
  // Frame-arrival signal shared with OH_NativeImage's listener callback.
  std::shared_ptr<ExternalFrameSignal> frameSignal;
  // Video size reported by the decoder (surface mode has no stride/format).
  std::atomic<int> sourceWidth{0};
  std::atomic<int> sourceHeight{0};
  std::atomic<bool> externalSourceActive{false};
  // --- 持有零拷贝源期间的跨窗口存活 ---------------------------------------
  // 只要本渲染线程还持有一个活着的零拷贝源，表面销毁/重开就只换绑、不重建线程：
  // externalOwned 由渲染线程在 kind==1 成功后置 true、在释放请求处理完置 false。
  // 下面这些标志全部由 `mutex`（park 谓词用的同一把锁）保护，NAPI 线程的置位与
  // notify 在同一个临界区里完成，避免渲染线程读到 false 之后、真正 wait 之前丢掉
  // 唤醒。surfaceLost / rebindRequested 另外用原子量做无锁快照（渲染线程只在
  // 「准备绘制/swap 之前」读一次；写仍然在 mutex 下）。
  bool externalOwned = false;          // 本线程当前持有活着的零拷贝源
  // 释放带代次：每次成功建源 ++sourceGen，释放请求记下「要释放的那一代」，渲染线程执行
  // 时若代次已经变了就忽略——绝不因为一条迟到的释放销毁后来的源。
  uint64_t sourceGen = 0;
  bool releasePending = false;
  uint64_t releaseTargetGen = 0;
  // 释放完成的代次高水位：只有目标代次的源「已经被实际销毁 / 被明确跳过（无源、代次
  // 已过期）」之后才推进。等待方比较自己请求的代次，绝不把「请求被取走」当作完成。
  uint64_t releaseDoneGen = 0;
  std::atomic<bool> retiring{false};   // 线程正在退出：不再换绑、不再受理新建源/命令
  uint64_t boundSurfaceId = 0;         // 当前 EGL 面绑定的 surfaceId（0 = 无窗）
  // 无窗待命的重试目标（0 = 不重试）：换绑失败时保留请求目标，窗口错误转无窗时记下
  // 出事的表面；detach（真实表面丢失）清零——只有新的 attach 才能恢复。
  uint64_t retrySurfaceId = 0;
  uint64_t pendingSurfaceId = 0;       // 待换绑的新表面
  // 渲染线程已经取走、但还没提交（绑定成功/失败）的那个换绑目标。detach 靠它判断
  // 「B 已被取走、boundSurfaceId 仍是 A」时销毁的是真实目标：命中就撤请求并 ++lostSeq，
  // 让在途提交无法清除 surfaceLost；迟到的旧窗口通知不会碰到这条请求。
  // 取件时写、提交/失败/退出时清。
  uint64_t inFlightSurfaceId = 0;
  uint64_t inFlightSeq = 0;            // 这条在途请求的代次（detach 用它回执 attach 握手）
  // 自动重试也在途，但它不是 attach 请求（没有握手方）：用独立的代次计数登记
  // inFlightSurfaceId/inFlightSeq，detach 命中时同样记 inFlightCancelledSeq 撤销提交，
  // 但**不**回执 rebindDoneReq（没有等待方，乱回执会提前结束真正的 attach 握手）。
  uint64_t retrySeq = 0;
  bool inFlightIsRetry = false;
  // detach 已经报告「当前绑定面被销毁」，但线程此刻正被一个指向别的表面的待绑/在途/
  // 重试请求取代。此时先不置 surfaceLost（否则会把新目标的提交一起废掉），等那个取代
  // 目标也被撤销/销毁、或新绑定提交成功时再结算。mutex 保护。
  bool boundReportedLost = false;
  // 被 detach 撤销的在途换绑代次：bindSurface 在锁内的提交裁决里比对，命中就绝不
  // 发布新绑定（销毁刚建好的 EGL 面/窗口，保持原来的有效绑定）。mutex 保护。
  uint64_t inFlightCancelledSeq = 0;
  // 换绑按「代次」提交：每次 attach 请求 +1，渲染线程只提交自己取件时的那一代；
  // 期望的 suspended 在请求到达时同步写入（之后的 resume/detach 按到达顺序生效），
  // 换绑完成时不再改写它。lostSeq 让「换绑期间发生的 detach」不会被提交抹掉。
  uint64_t rebindSeq = 0;        // 已发出的换绑请求总数
  uint64_t pendingSeq = 0;       // 最新请求的代次
  uint64_t rebindDoneSeq = 0;    // 渲染线程已提交到的最新生效代次
  int rebindDoneResult = 0;      // 0 成功 / 1 失败 / 2 线程退出未处理
  uint64_t lostSeq = 0;          // 每次 detach 或强制进入无窗 +1
  // 渲染线程自行结束时的回收握手：线程在结束前置 true 并取走自己的 std::thread 句柄；
  // 若它先于 attach 回填句柄而结束，attach 回填后看到这个标志就自己 detach。
  bool threadReclaimDone = false;
  std::atomic<bool> surfaceLost{false};      // 表面没了，线程无窗待命
  std::atomic<bool> rebindRequested{false};  // 有新 surfaceId 等着换绑
};

std::mutex g_registryMutex;
std::map<std::string, std::shared_ptr<Renderer>> g_renderers;

void OnExternalFrameAvailable(void* context) {
  ExternalFrameSignal* signal = static_cast<ExternalFrameSignal*>(context);
  if (signal == nullptr) return;
  signal->lastFrameUs.store(NowUs());
  // 记「还有多少帧待取」而不是布尔值：平台队列是先进先出，每次
  // UpdateSurfaceImage 只前进一帧，布尔会把连续回调合并成一次消费。CAS 循环在
  // 封顶（kMaxPendingFrames）以内 +1，失败时 pending 已被更新为当前值。
  int pending = signal->pendingFrames.load(std::memory_order_relaxed);
  while (pending < kMaxPendingFrames &&
         !signal->pendingFrames.compare_exchange_weak(
             pending, pending + 1, std::memory_order_relaxed)) {
  }
  std::shared_ptr<Renderer> owner;
  {
    std::lock_guard<std::mutex> lock(signal->mutex);
    if (!signal->alive) return;
    owner = signal->owner.lock();
  }
  // notify_all does not need the renderer mutex; the loop re-checks the count.
  if (owner) owner->wake.notify_all();
}

std::string EglErrorText(const char* stage, EGLint error) {
  char buffer[256];
  std::snprintf(buffer, sizeof(buffer), "%s failed (egl=0x%04x)", stage,
                static_cast<unsigned int>(error));
  return std::string(buffer);
}

// 停止被拆成两步，供「在判定没有活着的源的那个临界区里预留停止」使用：
//   1) 调用方自己持 renderer->mutex 置 stopRequested（+ notify）：建源检查点与它同锁，
//      谁先拿到锁谁定局，因而不会出现「判无源 → 停线程 → 中途发布 producer」的交错。
//   2) ReapRendererAsync：只做回收（把线程交给 detached reaper），调用方永远不等 join
//      —— 渲染线程可能卡在 eglSwapBuffers 里。渲染器对象靠 shared_ptr 活到 reaper 结束。
void ReapRendererAsync(const std::shared_ptr<Renderer>& renderer, const char* reason) {
  std::thread worker;
  {
    std::lock_guard<std::mutex> lock(renderer->mutex);
    worker = std::move(renderer->thread);
  }
  if (worker.joinable()) {
    try {
      // C++11 has no init-capture, so the movable thread travels through a
      // shared_ptr; the reaper joins it and the last reference dies with it.
      std::shared_ptr<std::thread> holder(new std::thread(std::move(worker)));
      std::thread reaper([holder]() { holder->join(); });
      reaper.detach();
    } catch (const std::exception& error) {
      // Could not spawn a reaper (thread exhaustion): join here as the last
      // resort so the thread is never left unjoined-and-running forever.
      char line[256];
      std::snprintf(line, sizeof(line), "session=%s reaper spawn failed (%s), joining inline",
                    renderer->sessionId.c_str(), error.what());
      LogLine(line);
      worker.join();
    }
  }
  char line[192];
  std::snprintf(line, sizeof(line), "session=%s stop requested (%s)", renderer->sessionId.c_str(),
                reason);
  LogLine(line);
}

GLuint CompileShader(GLenum type, const char* source, std::string& error) {
  GLuint shader = glCreateShader(type);
  if (shader == 0) {
    error = "glCreateShader returned 0";
    return 0;
  }
  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);
  GLint compiled = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
  if (compiled != GL_TRUE) {
    GLint logLength = 0;
    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLength);
    std::string log(static_cast<size_t>(logLength > 1 ? logLength : 1), '\0');
    if (logLength > 1) glGetShaderInfoLog(shader, logLength, nullptr, &log[0]);
    error = std::string("shader compile failed: ") + log.c_str();
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

// The mirror is BGRA; uploading those bytes as GL_RGBA swaps red and blue, so
// the fragment shader swizzles them back (.bgr). Forcing alpha to 1 keeps a
// stale alpha byte from dimming the picture.
GLuint BuildProgram(std::string& error) {
  static const char* kVertexSource =
      "attribute vec2 aPosition;\n"
      "attribute vec2 aTexCoord;\n"
      "varying vec2 vTexCoord;\n"
      "void main() {\n"
      "  vTexCoord = aTexCoord;\n"
      "  gl_Position = vec4(aPosition, 0.0, 1.0);\n"
      "}\n";
  static const char* kFragmentSource =
      "precision mediump float;\n"
      "varying vec2 vTexCoord;\n"
      "uniform sampler2D uTexture;\n"
      "void main() {\n"
      "  vec4 texel = texture2D(uTexture, vTexCoord);\n"
      "  gl_FragColor = vec4(texel.bgr, 1.0);\n"
      "}\n";
  GLuint vertex = CompileShader(GL_VERTEX_SHADER, kVertexSource, error);
  if (vertex == 0) return 0;
  GLuint fragment = CompileShader(GL_FRAGMENT_SHADER, kFragmentSource, error);
  if (fragment == 0) {
    glDeleteShader(vertex);
    return 0;
  }
  GLuint program = glCreateProgram();
  if (program == 0) {
    error = "glCreateProgram returned 0";
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    return 0;
  }
  glAttachShader(program, vertex);
  glAttachShader(program, fragment);
  glBindAttribLocation(program, 0, "aPosition");
  glBindAttribLocation(program, 1, "aTexCoord");
  glLinkProgram(program);
  glDeleteShader(vertex);
  glDeleteShader(fragment);
  GLint linked = GL_FALSE;
  glGetProgramiv(program, GL_LINK_STATUS, &linked);
  if (linked != GL_TRUE) {
    GLint logLength = 0;
    glGetProgramiv(program, GL_INFO_LOG_LENGTH, &logLength);
    std::string log(static_cast<size_t>(logLength > 1 ? logLength : 1), '\0');
    if (logLength > 1) glGetProgramInfoLog(program, logLength, nullptr, &log[0]);
    error = std::string("program link failed: ") + log.c_str();
    glDeleteProgram(program);
    return 0;
  }
  return program;
}

// 零拷贝路径的着色器：解码器通过 OH_NativeImage 把帧写进 OES 外部纹理（内容已是
// RGB，vendor 完成色彩转换），所以不做 BGR swizzle。采样坐标必须乘
// OH_NativeImage_GetTransformMatrixV2 的 4x4 矩阵：native_image.h 说明它是
// "transform matrix of the texture image by producer transform type"，包含裁剪
// 区域与翻转/旋转（生产者缓冲自上而下，矩阵里通常就是 scaleY=-1 + 平移 1）。矩阵
// 按列主序原样上传（glUniformMatrix4fv 的 transpose=GL_FALSE），乘在
// vec4(vTexCoord, 0, 1) 左侧；alpha 强制 1。
GLuint BuildExternalProgram(std::string& error) {
  static const char* kVertexSource =
      "attribute vec2 aPosition;\n"
      "attribute vec2 aTexCoord;\n"
      "varying vec2 vTexCoord;\n"
      "void main() {\n"
      "  vTexCoord = aTexCoord;\n"
      "  gl_Position = vec4(aPosition, 0.0, 1.0);\n"
      "}\n";
  static const char* kFragmentSource =
      "#extension GL_OES_EGL_image_external : require\n"
      "precision mediump float;\n"
      "varying vec2 vTexCoord;\n"
      "uniform samplerExternalOES uTexture;\n"
      "uniform mat4 uTexMatrix;\n"
      "void main() {\n"
      "  vec2 uv = (uTexMatrix * vec4(vTexCoord, 0.0, 1.0)).xy;\n"
      "  vec4 texel = texture2D(uTexture, uv);\n"
      "  gl_FragColor = vec4(texel.rgb, 1.0);\n"
      "}\n";
  GLuint vertex = CompileShader(GL_VERTEX_SHADER, kVertexSource, error);
  if (vertex == 0) return 0;
  GLuint fragment = CompileShader(GL_FRAGMENT_SHADER, kFragmentSource, error);
  if (fragment == 0) {
    glDeleteShader(vertex);
    return 0;
  }
  GLuint program = glCreateProgram();
  if (program == 0) {
    error = "glCreateProgram returned 0";
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    return 0;
  }
  glAttachShader(program, vertex);
  glAttachShader(program, fragment);
  glBindAttribLocation(program, 0, "aPosition");
  glBindAttribLocation(program, 1, "aTexCoord");
  glLinkProgram(program);
  glDeleteShader(vertex);
  glDeleteShader(fragment);
  GLint linked = GL_FALSE;
  glGetProgramiv(program, GL_LINK_STATUS, &linked);
  if (linked != GL_TRUE) {
    GLint logLength = 0;
    glGetProgramiv(program, GL_INFO_LOG_LENGTH, &logLength);
    std::string log(static_cast<size_t>(logLength > 1 ? logLength : 1), '\0');
    if (logLength > 1) glGetProgramInfoLog(program, logLength, nullptr, &log[0]);
    error = std::string("external program link failed: ") + log.c_str();
    glDeleteProgram(program);
    return 0;
  }
  return program;
}

void RenderLoop(const std::shared_ptr<Renderer> renderer, uint64_t surfaceId,
                const std::string surfaceIdText) {
  OHNativeWindow* window = nullptr;
  EGLDisplay display = EGL_NO_DISPLAY;
  EGLSurface eglSurface = EGL_NO_SURFACE;
  // 无窗待命时保住 EGL 上下文的 1x1 离屏表面：只建一次，之后复用，退出时销毁。
  EGLSurface pbufferSurface = EGL_NO_SURFACE;
  // 离屏表面建不起来（config 的 EGL_SURFACE_TYPE 未必包含 EGL_PBUFFER_BIT）：记住失败，
  // 免得无窗待命期间每 4ms 重试并刷日志；换绑成功后再允许下一次表面丢失重试。
  bool pbufferUnavailable = false;
  EGLContext context = EGL_NO_CONTEXT;
  EGLConfig config = nullptr;
  GLuint texture = 0;
  GLuint program = 0;
  GLuint vertexBuffer = 0;
  // --- Zero-copy surface source (Sunshine) --------------------------------
  // Render-thread-local: the create/release tasks run on this thread with the
  // GL context current, so nothing here is touched from another thread. The
  // BGRA path below is untouched and still used by VNC/RDP and by the Sunshine
  // Buffer-mode fallback.
  bool externalActive = false;
  OH_NativeImage* nativeImage = nullptr;
  uint32_t externalTexture = 0;
  // 外部纹理专用的顶点缓冲：UV 方向与 BGRA 路径相反（v=0 在画面底部），见下面
  // 创建处的注释。绝不能复用 BGRA 的 vertexBuffer，否则 SDK 变换矩阵里的 Y 翻转
  // 会被预先抵消一次，画面上下颠倒。
  GLuint externalVertexBuffer = 0;
  GLuint externalProgram = 0;
  GLint externalTextureLoc = -1;
  GLint externalMatrixLoc = -1;
  float externalTransform[16] = {1.0f, 0.0f, 0.0f, 0.0f,
                                 0.0f, 1.0f, 0.0f, 0.0f,
                                 0.0f, 0.0f, 1.0f, 0.0f,
                                 0.0f, 0.0f, 0.0f, 1.0f};
  // 变换矩阵诊断：第一帧一定打一次，之后只有矩阵变化且距上次 >= 1s 才再打。
  bool loggedTransform = false;
  float lastLoggedTransform[16] = {0.0f};
  long long lastTransformLogMs = 0;
  GLuint lumaFbo = 0;
  GLuint lumaRenderbuffer = 0;
  bool lumaProbeBroken = false;
  long long lastLumaProbeMs = 0;
  long long lastSurfaceFailLogMs = 0;
  // 无窗自动重试：上一次尝试的时刻与失败日志的限频时刻。
  long long lastRebindAttemptMs = 0;
  long long lastRebindFailLogMs = 0;
  // 「源已释放但窗口只是暂时失窗」的保活日志只打一次。
  bool loggedTemporaryLossKeepAlive = false;
  long long lastExternalLogMs = 0;
  long long externalPerfWindowStartUs = NowUs();
  long long externalPerfSwaps = 0;
  // 本窗口内为追到最新帧而消费、但没有上屏的旧帧数（Surface 排空专用）。
  long long externalDrainedFrames = 0;
  const std::shared_ptr<ExternalFrameSignal> frameSignal = renderer->frameSignal;
  FramePerfHistogram externalLag;          // 帧可用 -> UpdateSurfaceImage 完成
  FramePerfHistogram externalPickupSwap;   // UpdateSurfaceImage 完成 -> swap 返回
  FramePerfHistogram externalFrameToSwap;  // 帧可用 -> swap 返回
  // 显示帧年龄（仅 Surface 源）：OH_NativeImage_GetTimestamp 给出刚消费的 buffer
  // 的时间戳，swap 返回后再解释它。三种口径见 render.h 的 RenderFramePerf。
  FramePerfHistogram externalDisplayBehind;
  FramePerfHistogram externalSubmitToShow;
  FramePerfHistogram externalBufferAge;
  long long externalTsUninterpreted = 0;
  long long externalAgeDiscarded = 0;
  int externalTsWarnLines = 0;  // 每条流最开始的 3 帧各打一行 WARN 原始时间戳
  int64_t shownBufferTsUs = 0;  // 本帧 UpdateSurfaceImage 成功后的 buffer 时间戳（PTS µs）
  // 端到端延迟（每次 swap 返回采样一次；VNC/RDP 没有新鲜的 Sunshine 帧时间戳，
  // 因此不会被计入）。captureToSwap 用主机抓屏时刻，拿不到时退化 receiveToSwap。
  FramePerfHistogram latencyCaptureToSwap;
  FramePerfHistogram latencyReceiveToSwap;
  std::string failure;
  // EGL_CONTEXT_LOST：上下文已经不可用。serviceSurfaceRequests 是个 lambda，里面不能
  // break，所以只置这个标志，主循环看到后按失败退出（收尾会按原顺序销毁 NativeImage）。
  bool contextLost = false;
  EGLint lastEglError = EGL_SUCCESS;
  int clientVersion = 3;
  int surfaceWidth = 0;
  int surfaceHeight = 0;
  int texWidth = 0;
  int texHeight = 0;
  // Snapshot of the renderer's view transform, refreshed at the top of every
  // loop iteration (a 3-double copy under the view mutex, ~4 ms apart at most
  // while idle) so a draw never holds that lock.
  double viewZoom = 1.0;
  double viewPanX = 0.0;
  double viewPanY = 0.0;
  int afterVersion = -1;
  bool forceFull = true;
  // geometryDirty: the layout (surface size or texture size) changed, so the
  // next iteration redraws even without new pixels. presentPending: pixels
  // were uploaded but the last swap failed — retry the present, never the
  // upload (the texture already holds that version).
  bool geometryDirty = true;
  bool presentPending = false;
  bool presented = false;  // at least one frame reached the surface
  int surfaceQueryFailures = 0;
  std::vector<uint8_t> staging;
  long long frames = 0;
  long long swapFailures = 0;
  long long uploads = 0;
  long long fullUploads = 0;
  long long skips = 0;
  double fps = 0.0;
  const long long startedAt = NowMs();
  auto fpsWindowStart = std::chrono::steady_clock::now();
  long long fpsWindowFrames = 0;
  long long lastLogMs = startedAt;
  long long lastStatsMs = 0;
  // --- Per-second diagnostic aggregation (debug "TianguanRender" line) -----
  // All values are microseconds and reset every window. lockWait covers every
  // takeFrameStruct call (including NONE polls), copy/upload/swap cover the
  // delivered path, maxFlushGap is the largest interval between two successful
  // eglSwapBuffers in the window. swap times eglSwapBuffers itself, which is
  // where the buffer flush to the compositor happens.
  long long diagWindowStartUs = NowUs();
  long long diagLockWaitSumUs = 0;
  long long diagLockWaitMaxUs = 0;
  long long diagLockWaitN = 0;
  long long diagCopySumUs = 0;
  long long diagCopyMaxUs = 0;
  long long diagCopyN = 0;
  long long diagUploadSumUs = 0;
  long long diagUploadMaxUs = 0;
  long long diagUploadN = 0;
  long long diagSwapSumUs = 0;
  long long diagSwapMaxUs = 0;
  long long diagSwapN = 0;
  long long diagWindowFrames = 0;
  long long diagLastPresentUs = 0;
  long long diagMaxFlushGapUs = 0;
  // --- Frame latency aggregation (5 s window, see kFramePerf*) -------------
  // lag and pickupToSwap are only sampled on the delivered path; outFps counts
  // successful swaps in the window (idle retries are included, they are rare).
  long long framePerfWindowStartUs = NowUs();
  FramePerfHistogram framePerfLag;
  FramePerfHistogram framePerfPickupToSwap;
  long long framePerfSwaps = 0;

  auto setFailure = [&](const std::string& error) {
    failure = error;
    char line[320];
    std::snprintf(line, sizeof(line), "session=%s FAIL %s", renderer->sessionId.c_str(),
                  error.c_str());
    LogLine(line);
  };
  // 持源期间窗口坏掉（失败计数达阈值）：setFailure 会走退出路径、销毁仍然活着的
  // producer，所以改成转入无窗待命，等下一次 attach 换绑。没有外部源（VNC/RDP/Buffer）
  // 时返回 false，调用方维持原来的 setFailure 行为。
  auto goHeadlessOnWindowError = [&](const char* what) -> bool {
    bool owned = false;
    {
      std::lock_guard<std::mutex> lock(renderer->mutex);
      owned = renderer->externalOwned;
      if (owned) {
        renderer->surfaceLost.store(true);
        ++renderer->lostSeq;
        // 记住出事的表面：无窗循环会拿它自动重试，恢复不依赖宿主再 attach。
        renderer->retrySurfaceId = renderer->boundSurfaceId;
      }
    }
    if (!owned) return false;
    renderer->wake.notify_all();
    char line[288];
    std::snprintf(line, sizeof(line),
                  "session=%s window errors while holding a live source (%s); going headless "
                  "instead of failing",
                  renderer->sessionId.c_str(), what);
    LogLine(line);
    return true;
  };
  // 表面尺寸查询：区分「可用 / 零尺寸（窗口还没尺寸，不是故障）/ EGL 查询真的报错」。
  // 只有最后一种才计入失败计数——最小化、拖动窗口时尺寸会短暂为 0，把它当故障会把
  // 持有活源的线程推进无窗甚至按失败退出。
  enum SurfaceQuery { kSurfaceUsable, kSurfaceZeroSize, kSurfaceQueryError };
  auto querySurfaceSize = [&]() -> SurfaceQuery {
    EGLint w = 0;
    EGLint h = 0;
    if (eglQuerySurface(display, eglSurface, EGL_WIDTH, &w) != EGL_TRUE ||
        eglQuerySurface(display, eglSurface, EGL_HEIGHT, &h) != EGL_TRUE) {
      return kSurfaceQueryError;
    }
    if (w <= 0 || h <= 0) return kSurfaceZeroSize;
    if (w != surfaceWidth || h != surfaceHeight) {
      surfaceWidth = w;
      surfaceHeight = h;
      geometryDirty = true;  // letterbox must be recomputed and redrawn
      char line[192];
      std::snprintf(line, sizeof(line), "session=%s surface %dx%d",
                    renderer->sessionId.c_str(), w, h);
      LogLine(line);
    }
    return kSurfaceUsable;
  };
  // Present layout is derived from the TEXTURE's own size — the aspect of the
  // pixels actually stored — never from a not-yet-uploaded mirror geometry.
  auto drawAndSwap = [&]() -> bool {
    if (texture == 0 || texWidth <= 0 || texHeight <= 0) return false;
    // Contain * zoom, panned and clamped, computed once here and reused for
    // the stats report: the picture ArkTS maps input against is exactly the
    // rectangle drawn below. zoom == 1 / pan == 0 reproduces the old contain
    // layout pixel for pixel (including its integer centring).
    const tianguan::ViewGeometry geometry = tianguan::ComputeViewGeometry(
        texWidth, texHeight, surfaceWidth, surfaceHeight, viewZoom, viewPanX, viewPanY);
    const int viewportLeft = tianguan::RoundViewportCoord(geometry.left);
    const int viewportTop = tianguan::RoundViewportCoord(geometry.top);
    glViewport(viewportLeft, surfaceHeight - viewportTop - geometry.contentH, geometry.contentW,
               geometry.contentH);
    {
      // Publish before presenting so a stats read right after a redraw sees
      // the rectangle that was just drawn. Short lock, no GL calls inside.
      std::lock_guard<std::mutex> lock(renderer->statsMutex);
      renderer->stats.contentLeft = viewportLeft;
      renderer->stats.contentTop = viewportTop;
      renderer->stats.contentW = geometry.contentW;
      renderer->stats.contentH = geometry.contentH;
      renderer->stats.contentScale = geometry.contentScale;
      renderer->stats.contentScaleY = geometry.contentScaleY;
      renderer->stats.zoom = geometry.zoom;
      renderer->stats.panX = geometry.panX;
      renderer->stats.panY = geometry.panY;
    }
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glUniform1i(glGetUniformLocation(program, "uTexture"), 0);
    glBindBuffer(GL_ARRAY_BUFFER, vertexBuffer);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                          reinterpret_cast<const void*>(0));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                          reinterpret_cast<const void*>(2 * sizeof(GLfloat)));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    const long long swapStartUs = NowUs();
    const EGLBoolean swapped = eglSwapBuffers(display, eglSurface);
    const long long swapUs = NowUs() - swapStartUs;
    diagSwapSumUs += swapUs;
    diagSwapN += 1;
    if (swapUs > diagSwapMaxUs) diagSwapMaxUs = swapUs;
    if (swapped != EGL_TRUE) {
      lastEglError = eglGetError();
      if (lastEglError == EGL_CONTEXT_LOST) {
        // 第一次读到上下文丢失就不可恢复：立即定失败、让主循环按失败退出（收尾销毁
        // 源，ArkTS 读到 failed 重连）。绝不当普通窗口失败计数或转无窗。
        contextLost = true;
        setFailure("EGL context lost while presenting the surface");
        return false;
      }
      if (renderer->surfaceLost.load() || renderer->rebindRequested.load()) {
        // 窗口已失效/正在换绑：这次失败是它的后果，不计入 kMaxSwapFailures（否则会在
        // detach 被处理之前先把持有活源的线程按失败退出）。调用方看到待处理标志也会
        // 直接回循环顶部。
        return false;
      }
      ++swapFailures;
      char line[192];
      std::snprintf(line, sizeof(line),
                    "session=%s eglSwapBuffers failed (count=%lld egl=0x%04x)",
                    renderer->sessionId.c_str(), swapFailures,
                    static_cast<unsigned int>(lastEglError));
      LogLine(line);
      return false;
    }
    ++frames;
    ++diagWindowFrames;
    ++framePerfSwaps;
    const long long presentedAtUs = NowUs();
    if (diagLastPresentUs != 0 && presentedAtUs - diagLastPresentUs > diagMaxFlushGapUs) {
      diagMaxFlushGapUs = presentedAtUs - diagLastPresentUs;
    }
    diagLastPresentUs = presentedAtUs;
    presented = true;
    presentPending = false;
    // BGRA 镜像按自上而下上传（行 0 在 v=0），显示路径把顶部顶点映射到 v=0；
    // 录制着色器的顶点 UV 是 GL 原生方向（顶部顶点 v=1），所以这里传等价的
    // Y 翻转矩阵（列主序，原样传给 glUniformMatrix4fv），让录制方向与显示一致。
    static const float kRecordingFlipY[16] = {
        1.0f, 0.0f,  0.0f, 0.0f,
        0.0f, -1.0f, 0.0f, 0.0f,
        0.0f, 0.0f,  1.0f, 0.0f,
        0.0f, 1.0f,  0.0f, 1.0f};
    renderer->lastFrameTexture = static_cast<unsigned>(texture);
    renderer->lastFrameExternal = false;
    renderer->lastFrameWidth = texWidth;
    renderer->lastFrameHeight = texHeight;
    std::memcpy(renderer->lastFrameMatrix, kRecordingFlipY,
                sizeof(renderer->lastFrameMatrix));
    tianguan::recordingSubmitFrame(renderer->sessionId.c_str(),
                                    static_cast<unsigned>(texture), false,
                                    kRecordingFlipY, texWidth, texHeight, true);
    return true;
  };
  // Refreshes the fps window and publishes a stats snapshot. Called at a low
  // cadence from EVERY path (frames, skips, resume), so an idle renderer
  // still reports a current state and an fps that decays to 0.
  auto publishStatsIfDue = [&](const char* state) {
    const long long nowMs = NowMs();
    if (lastStatsMs != 0 && nowMs - lastStatsMs < kStatsPublishMs) return;
    lastStatsMs = nowMs;
    const auto now = std::chrono::steady_clock::now();
    const double windowMs =
        std::chrono::duration_cast<std::chrono::microseconds>(now - fpsWindowStart).count() /
        1000.0;
    if (windowMs >= 1000.0) {
      fps = (frames - fpsWindowFrames) * 1000.0 / windowMs;
      fpsWindowFrames = frames;
      fpsWindowStart = now;
    }
    std::lock_guard<std::mutex> lock(renderer->statsMutex);
    renderer->stats.state = state;
    renderer->stats.frames = frames;
    renderer->stats.swapFailures = swapFailures;
    renderer->stats.uploads = uploads;
    renderer->stats.fullUploads = fullUploads;
    renderer->stats.skips = skips;
    renderer->stats.fps = fps;
    renderer->stats.width = surfaceWidth;
    renderer->stats.height = surfaceHeight;
    renderer->stats.texWidth = texWidth;
    renderer->stats.texHeight = texHeight;
    renderer->stats.frameVersion = afterVersion;
    renderer->stats.elapsedMs = nowMs - startedAt;
    renderer->stats.lastEglError = static_cast<int>(lastEglError);
  };
  // Clears the per-second diagnostic window (also used after a suspension, so
  // the parked interval never shows up as a flush gap or as low fps).
  auto resetDiagWindow = [&]() {
    diagWindowStartUs = NowUs();
    diagLockWaitSumUs = 0;
    diagLockWaitMaxUs = 0;
    diagLockWaitN = 0;
    diagCopySumUs = 0;
    diagCopyMaxUs = 0;
    diagCopyN = 0;
    diagUploadSumUs = 0;
    diagUploadMaxUs = 0;
    diagUploadN = 0;
    diagSwapSumUs = 0;
    diagSwapMaxUs = 0;
    diagSwapN = 0;
    diagWindowFrames = 0;
    diagLastPresentUs = 0;
    diagMaxFlushGapUs = 0;
  };
  // One debug line per second (hidden at the default log level). fps is
  // computed on this window's presents; frames/uploads are cumulative.
  // Averages divide by the calls seen in the window (max is the worst single
  // call).
  auto logDiagIfDue = [&]() {
    const long long nowUs = NowUs();
    const long long elapsedUs = nowUs - diagWindowStartUs;
    if (elapsedUs < 1000000) return;
    const double windowSec = static_cast<double>(elapsedUs) / 1000000.0;
    const double windowFps = static_cast<double>(diagWindowFrames) / windowSec;
    const double lockWaitAvg =
        diagLockWaitN != 0 ? static_cast<double>(diagLockWaitSumUs) / diagLockWaitN / 1000.0 : 0.0;
    const double copyAvg =
        diagCopyN != 0 ? static_cast<double>(diagCopySumUs) / diagCopyN / 1000.0 : 0.0;
    const double uploadAvg =
        diagUploadN != 0 ? static_cast<double>(diagUploadSumUs) / diagUploadN / 1000.0 : 0.0;
    const double swapAvg =
        diagSwapN != 0 ? static_cast<double>(diagSwapSumUs) / diagSwapN / 1000.0 : 0.0;
    char line[512];
    std::snprintf(line, sizeof(line),
                  "TianguanRender fps=%.1f frames=%lld uploads=%lld "
                  "lockWaitAvg/Max=%.2f/%.2fms copy=%.2f/%.2fms upload=%.2f/%.2fms "
                  "swap=%.2f/%.2fms maxFlushGap=%.1fms",
                  windowFps, frames, uploads,
                  lockWaitAvg, static_cast<double>(diagLockWaitMaxUs) / 1000.0,
                  copyAvg, static_cast<double>(diagCopyMaxUs) / 1000.0,
                  uploadAvg, static_cast<double>(diagUploadMaxUs) / 1000.0,
                  swapAvg, static_cast<double>(diagSwapMaxUs) / 1000.0,
                  static_cast<double>(diagMaxFlushGapUs) / 1000.0);
    LogDebug(line);
    resetDiagWindow();
  };
  // 零拷贝路径：把当前 OES 外部纹理按 contain 几何画满并提交，统计口径与
  // drawAndSwap 相同（frames/diag/perf 窗口）。与原 BGRA 路径完全独立：原函数
  // 一行未改，VNC/RDP 永远走原路径。
  auto drawExternalAndSwap = [&]() -> bool {
    if (externalTexture == 0 || externalProgram == 0 || texWidth <= 0 || texHeight <= 0)
      return false;
    const tianguan::ViewGeometry geometry = tianguan::ComputeViewGeometry(
        texWidth, texHeight, surfaceWidth, surfaceHeight, viewZoom, viewPanX, viewPanY);
    const int viewportLeft = tianguan::RoundViewportCoord(geometry.left);
    const int viewportTop = tianguan::RoundViewportCoord(geometry.top);
    glViewport(viewportLeft, surfaceHeight - viewportTop - geometry.contentH,
               geometry.contentW, geometry.contentH);
    {
      std::lock_guard<std::mutex> lock(renderer->statsMutex);
      renderer->stats.contentLeft = viewportLeft;
      renderer->stats.contentTop = viewportTop;
      renderer->stats.contentW = geometry.contentW;
      renderer->stats.contentH = geometry.contentH;
      renderer->stats.contentScale = geometry.contentScale;
      renderer->stats.contentScaleY = geometry.contentScaleY;
      renderer->stats.zoom = geometry.zoom;
      renderer->stats.panX = geometry.panX;
      renderer->stats.panY = geometry.panY;
    }
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(externalProgram);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, externalTexture);
    glUniform1i(externalTextureLoc, 0);
    // transpose=GL_FALSE：按列主序原样上传 GetTransformMatrixV2 的矩阵（含裁剪与
    // Y 翻转），着色器里乘在 vec4(vTexCoord,0,1) 左侧。
    glUniformMatrix4fv(externalMatrixLoc, 1, GL_FALSE, externalTransform);
    glBindBuffer(GL_ARRAY_BUFFER, externalVertexBuffer);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                          reinterpret_cast<const void*>(0));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                          reinterpret_cast<const void*>(2 * sizeof(GLfloat)));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    const long long swapStartUs = NowUs();
    const EGLBoolean swapped = eglSwapBuffers(display, eglSurface);
    const long long swapUs = NowUs() - swapStartUs;
    diagSwapSumUs += swapUs;
    diagSwapN += 1;
    if (swapUs > diagSwapMaxUs) diagSwapMaxUs = swapUs;
    if (swapped != EGL_TRUE) {
      lastEglError = eglGetError();
      if (lastEglError == EGL_CONTEXT_LOST) {
        // 第一次读到上下文丢失就不可恢复：立即定失败、让主循环按失败退出（收尾销毁
        // 源，ArkTS 读到 failed 重连）。绝不当普通窗口失败计数或转无窗。
        contextLost = true;
        setFailure("EGL context lost while presenting the surface");
        return false;
      }
      if (renderer->surfaceLost.load() || renderer->rebindRequested.load()) {
        // 同上：窗口失效造成的失败不计入，交给循环顶部去处理丢失/换绑。
        return false;
      }
      ++swapFailures;
      char line[192];
      std::snprintf(line, sizeof(line),
                    "session=%s surface eglSwapBuffers failed (count=%lld egl=0x%04x)",
                    renderer->sessionId.c_str(), swapFailures,
                    static_cast<unsigned int>(lastEglError));
      LogLine(line);
      return false;
    }
    ++frames;
    ++diagWindowFrames;
    ++framePerfSwaps;
    const long long presentedAtUs = NowUs();
    if (diagLastPresentUs != 0 && presentedAtUs - diagLastPresentUs > diagMaxFlushGapUs) {
      diagMaxFlushGapUs = presentedAtUs - diagLastPresentUs;
    }
    diagLastPresentUs = presentedAtUs;
    presented = true;
    presentPending = false;
    // GetTransformMatrixV2 的列主序矩阵拷贝到局部数组再交出，避免指针悬空。
    float recordingMatrix[16];
    std::memcpy(recordingMatrix, externalTransform, sizeof(recordingMatrix));
    renderer->lastFrameTexture = static_cast<unsigned>(externalTexture);
    renderer->lastFrameExternal = true;
    renderer->lastFrameWidth = texWidth;
    renderer->lastFrameHeight = texHeight;
    std::memcpy(renderer->lastFrameMatrix, recordingMatrix,
                sizeof(renderer->lastFrameMatrix));
    tianguan::recordingSubmitFrame(renderer->sessionId.c_str(),
                                    static_cast<unsigned>(externalTexture), true,
                                    recordingMatrix, texWidth, texHeight, true);
    return true;
  };
  // 空闲保底帧：这一轮没有画新帧时把上一帧再交给录制层（newFrame=false，由
  // 录制层按 1000 ms 节流），维持静止画面的时间轴，并让渲染线程在停止时能
  // 认领 finalize。无录制时只多一次加锁查询（零分配）。
  auto submitLastFrameIdle = [&]() {
    if (renderer->lastFrameTexture == 0) return;
    if (!tianguan::recordingActiveFor(renderer->sessionId.c_str())) return;
    tianguan::recordingSubmitFrame(renderer->sessionId.c_str(),
                                   renderer->lastFrameTexture,
                                   renderer->lastFrameExternal,
                                   renderer->lastFrameMatrix,
                                   renderer->lastFrameWidth,
                                   renderer->lastFrameHeight, false);
  };
  // 黑屏检测（Surface 模式没有可采样的 BGRA 镜像）：把外部纹理画进 32x32 的 FBO
  // 再 glReadPixels，按平均亮度判定，结果交给 sunshineNoteVideoLuma，与 Buffer 模式
  // 的采样阈值一致（平均亮度 < 4 为黑）。每 500ms 最多一次，且在正常 swap 之后做，
  // 不进入正常呈现路径。FBO 建不起来就永久停用这个探针（只记一次）。
  auto probeExternalLuma = [&]() {
    if (lumaProbeBroken || externalTexture == 0 || externalProgram == 0) return;
    if (lumaFbo == 0) {
      glGenFramebuffers(1, &lumaFbo);
      glGenRenderbuffers(1, &lumaRenderbuffer);
      glBindRenderbuffer(GL_RENDERBUFFER, lumaRenderbuffer);
      // RGBA4 是 ES2 核心格式，32x32 足够判黑，且读回仍是 8 位。
      glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA4, 32, 32);
      glBindFramebuffer(GL_FRAMEBUFFER, lumaFbo);
      glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER,
                                lumaRenderbuffer);
      const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      if (status != GL_FRAMEBUFFER_COMPLETE) {
        lumaProbeBroken = true;
        char line[192];
        std::snprintf(line, sizeof(line),
                      "session=%s black probe unavailable (fbo=0x%04x)",
                      renderer->sessionId.c_str(), static_cast<unsigned int>(status));
        LogLine(line);
        return;
      }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, lumaFbo);
    glViewport(0, 0, 32, 32);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(externalProgram);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, externalTexture);
    glUniform1i(externalTextureLoc, 0);
    glUniformMatrix4fv(externalMatrixLoc, 1, GL_FALSE, externalTransform);
    glBindBuffer(GL_ARRAY_BUFFER, externalVertexBuffer);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                          reinterpret_cast<const void*>(0));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                          reinterpret_cast<const void*>(2 * sizeof(GLfloat)));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    unsigned char pixels[32 * 32 * 4];
    glReadPixels(0, 0, 32, 32, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    unsigned long long sum = 0;
    for (size_t i = 0; i < sizeof(pixels); i += 4) {
      sum += pixels[i] + pixels[i + 1] + pixels[i + 2];
    }
    const bool black = sum < 4ull * 3 * (sizeof(pixels) / 4);
    tianguan::sunshineNoteVideoLuma(static_cast<unsigned long long>(NowMs()), black);
  };
  // 端到端延迟采样：每次 swap 返回后调用。用「最近一帧」的 Sunshine 时间戳
  // （sunshineLatestFrameTiming，视频线程写、这里读）：
  //   captureToSwap = LiGetMicroseconds() - (presentationTimeUs + 主机/客户端偏移)；
  //   PTS 无效/偏移未估计/结果异常（>2s 或 < -5ms）时退化
  //   receiveToSwap = LiGetMicroseconds() - receiveTimeUs。
  // 快照超过 1s 视为过期（别的会话或上一代连接的残留），不计样本；VNC/RDP 因此
  // 永远不会被计入。
  auto noteEndToEndLatency = [&]() {
    const tianguan::SunshineFrameTiming timing = tianguan::sunshineLatestFrameTiming();
    if (!timing.valid || timing.notedAtUs == 0) return;
    const long long nowUs = static_cast<long long>(LiGetMicroseconds());
    if (nowUs - timing.notedAtUs > 1000000 || nowUs < timing.notedAtUs) return;
    if (timing.presentationTimeUs != 0 && timing.offsetValid) {
      const long long captureToSwap =
          nowUs - timing.presentationTimeUs - timing.hostToClientOffsetUs;
      if (captureToSwap <= 2000000 && captureToSwap >= -5000) {
        latencyCaptureToSwap.add(captureToSwap > 0 ? captureToSwap : 0);
        return;
      }
    }
    if (timing.receiveTimeUs != 0 && nowUs >= timing.receiveTimeUs) {
      const long long receiveToSwap = nowUs - timing.receiveTimeUs;
      if (receiveToSwap <= 2000000) latencyReceiveToSwap.add(receiveToSwap);
    }
  };
  // 显示帧年龄采样（仅 Surface 零拷贝）：UpdateSurfaceImage 成功后
  // OH_NativeImage_GetTimestamp 返回刚消费的那块 buffer 的时间戳。真机原始值
  // 与 OHOS AVCodec 源码（multimedia_av_codec 的
  // HDecoder::NotifySurfaceToRenderOutputBuffer 把 BufferFlushConfig.timestamp
  // 直接设为解码单元的 pts；native_avbuffer_info.h 里 pts 的单位是微秒）一致：
  // 它是**输入 PTS，单位微秒**，不是纳秒，也不是系统单调时钟。
  //   a) 在输入推送记录里按这个 PTS 回查 → submitToShow = swap 返回 - 该帧推入
  //      解码器的时刻（同一 steady_clock 微秒）；displayBehind = 最近解码帧 PTS -
  //      刚显示帧 PTS（同一主机 RTP 时基的流内相对量，不需要主机/客户端偏移）。
  //   b) 回查不到、但值落在 steady_clock 微秒的 [现在-60s, 现在+1s] → 该设备
  //      给的是系统单调时钟；bufferAge = swap 返回 - 时间戳，作为回退口径保留。
  // 两者都进与现有指标相同的 5 秒窗口 / 1 ms 直方图；|值| > 2000 ms 丢弃计数。
  // 每条流前 3 帧把原始值、最新解码 PTS 与 GetTimestamp 可用性打到 WARN，默认
  // 日志级别下也能诊断，不再需要临时开 DEBUG。
  auto noteDisplayedFrameAge = [&](int64_t bufferTimestampUs) {
    const long long swapUs = NowUs();
    const long long tsUs = static_cast<long long>(bufferTimestampUs);
    const tianguan::SunshineFrameTiming timing = tianguan::sunshineLatestFrameTiming();
    bool submitKnown = false;
#if defined(TIANGUAN_WITH_SUNSHINE)
    // timing.notedAtUs 用的是 common-c 的 LiGetMicroseconds()（进程启动偏移的
    // 单调时钟），不能和 steady_clock 的 swapUs 相减；新鲜度判断必须用同一时钟。
    const long long commonNowUs = static_cast<long long>(LiGetMicroseconds());
    long long submitUs = 0;
    submitKnown =
        bufferTimestampUs > 0 && tianguan::sunshineSubmitTimeForPts(tsUs, &submitUs);
#endif
    if (externalTsWarnLines < 3) {
      ++externalTsWarnLines;
      char line[448];
      std::snprintf(line, sizeof(line),
                    "session=%s displayed frame #%d: getTimestamp=%lld (us) "
                    "getTimestampOk=%d submitLookup=%d latestDecodedPts=%lldus "
                    "(offsetValid=%d)",
                    renderer->sessionId.c_str(), externalTsWarnLines,
                    static_cast<long long>(bufferTimestampUs),
                    bufferTimestampUs > 0 ? 1 : 0, submitKnown ? 1 : 0,
                    static_cast<long long>(timing.presentationTimeUs),
                    timing.offsetValid ? 1 : 0);
      LogWarn(line);
    }
    if (bufferTimestampUs <= 0) return;
#if defined(TIANGUAN_WITH_SUNSHINE)
    if (submitKnown) {
      const long long submitToShowUs = swapUs - submitUs;
      if (submitToShowUs < -2000000 || submitToShowUs > 2000000) {
        ++externalAgeDiscarded;
      } else {
        externalSubmitToShow.add(submitToShowUs > 0 ? submitToShowUs : 0);
      }
      // 最近解码帧的 PTS 与显示帧 PTS 的差。快照超过 1 s 视为过期（别的会话/
      // 上一代连接），不计样本；显示帧比最新解码还新（负值）属异常，丢弃计数。
      if (timing.valid && timing.presentationTimeUs != 0 && timing.notedAtUs != 0 &&
          commonNowUs >= timing.notedAtUs &&
          commonNowUs - timing.notedAtUs <= 1000000) {
        const long long behindUs = timing.presentationTimeUs - tsUs;
        if (behindUs < 0 || behindUs > 2000000) {
          ++externalAgeDiscarded;
        } else {
          externalDisplayBehind.add(behindUs);
        }
      }
    } else if (tsUs >= swapUs - 60000000 && tsUs <= swapUs + 1000000) {
      // 时间戳是 steady_clock 微秒：它表示这块 buffer 被生产（显示）的时刻。
      ++externalTsUninterpreted;
      const long long bufferAgeUs = swapUs - tsUs;
      if (bufferAgeUs < -2000000 || bufferAgeUs > 2000000) {
        ++externalAgeDiscarded;
      } else {
        externalBufferAge.add(bufferAgeUs > 0 ? bufferAgeUs : 0);
      }
    } else {
      ++externalAgeDiscarded;
    }
#endif
  };
  auto fillLatencyPerf = [&](tianguan::RenderFramePerf* perf) {
    perf->captureToSwapAvgMs = latencyCaptureToSwap.avgMs();
    perf->captureToSwapP95Ms = latencyCaptureToSwap.p95Ms();
    perf->receiveToSwapAvgMs = latencyReceiveToSwap.avgMs();
    perf->receiveToSwapP95Ms = latencyReceiveToSwap.p95Ms();
    perf->latencySource = latencyCaptureToSwap.count != 0
                              ? 1
                              : (latencyReceiveToSwap.count != 0 ? 2 : 0);
    perf->displayBehindMsAvg = externalDisplayBehind.avgMs();
    perf->displayBehindMsP95 = externalDisplayBehind.p95Ms();
    perf->submitToShowMsAvg = externalSubmitToShow.avgMs();
    perf->submitToShowMsP95 = externalSubmitToShow.p95Ms();
    perf->bufferAgeMsAvg = externalBufferAge.avgMs();
    perf->bufferAgeMsP95 = externalBufferAge.p95Ms();
    perf->displayBehindSamples =
        static_cast<unsigned long long>(externalDisplayBehind.count);
    perf->submitToShowSamples =
        static_cast<unsigned long long>(externalSubmitToShow.count);
    perf->bufferAgeSamples = static_cast<unsigned long long>(externalBufferAge.count);
    perf->tsUninterpreted = static_cast<unsigned long long>(externalTsUninterpreted);
    perf->tsDiscarded = static_cast<unsigned long long>(externalAgeDiscarded);
    perf->framesDroppedByDrain =
        static_cast<unsigned long long>(externalDrainedFrames);
  };
  auto resetLatencyWindow = [&]() {
    latencyCaptureToSwap.reset();
    latencyReceiveToSwap.reset();
    externalDisplayBehind.reset();
    externalSubmitToShow.reset();
    externalBufferAge.reset();
    externalTsUninterpreted = 0;
    externalAgeDiscarded = 0;
    externalDrainedFrames = 0;
  };
  // Surface 模式的 5 秒窗口：发布 RenderFramePerf（后端 5 秒汇总行与 statusJson.perf
  // 读它），并打一条带 src=surface 的统计行。
  auto logExternalStatsIfDue = [&]() {
    const long long nowMs = NowMs();
    if (lastExternalLogMs != 0 && nowMs - lastExternalLogMs < 5000) return;
    lastExternalLogMs = nowMs;
    const long long windowUs = NowUs() - externalPerfWindowStartUs;
    tianguan::RenderFramePerf perf;
    perf.windowMs =
        windowUs > 0 ? static_cast<unsigned long long>(windowUs / 1000) : 0;
    perf.outFps = windowUs > 0
                      ? static_cast<double>(externalPerfSwaps) * 1000000.0 /
                            static_cast<double>(windowUs)
                      : 0.0;
    perf.lagAvgMs = externalLag.avgMs();
    perf.lagP95Ms = externalLag.p95Ms();
    perf.pickupToSwapAvgMs = externalPickupSwap.avgMs();
    perf.pickupToSwapP95Ms = externalPickupSwap.p95Ms();
    perf.frameAvailableToSwapAvgMs = externalFrameToSwap.avgMs();
    perf.frameAvailableToSwapP95Ms = externalFrameToSwap.p95Ms();
    fillLatencyPerf(&perf);
    {
      std::lock_guard<std::mutex> lock(g_framePerfMutex);
      g_framePerf = perf;
    }
    externalLag.reset();
    externalPickupSwap.reset();
    externalFrameToSwap.reset();
    resetLatencyWindow();
    externalPerfSwaps = 0;
    externalPerfWindowStartUs = NowUs();
    char line[1024];
    std::snprintf(line, sizeof(line),
                  "session=%s src=surface frames=%lld fps=%.1f size=%dx%d tex=%dx%d "
                  "lag=%.1f/%.1fms pickupSwap=%.1f/%.1fms frameToSwap=%.1f/%.1fms "
                  "captureToSwap=%.1f/%.1fms receiveToSwap=%.1f/%.1fms latencySrc=%s "
                  "displayBehind=%.1f/%.1fms submitToShow=%.1f/%.1fms "
                  "bufAge=%.1f/%.1fms tsUninterp=%lld tsDiscard=%lld drained=%lld "
                  "swapInterval=%d",
                  renderer->sessionId.c_str(), frames, perf.outFps, surfaceWidth,
                  surfaceHeight, texWidth, texHeight, perf.lagAvgMs, perf.lagP95Ms,
                  perf.pickupToSwapAvgMs, perf.pickupToSwapP95Ms,
                  perf.frameAvailableToSwapAvgMs, perf.frameAvailableToSwapP95Ms,
                  perf.captureToSwapAvgMs, perf.captureToSwapP95Ms,
                  perf.receiveToSwapAvgMs, perf.receiveToSwapP95Ms,
                  perf.latencySource == 1 ? "pts"
                  : (perf.latencySource == 2 ? "recv" : "none"),
                  perf.displayBehindMsAvg, perf.displayBehindMsP95,
                  perf.submitToShowMsAvg, perf.submitToShowMsP95, perf.bufferAgeMsAvg,
                  perf.bufferAgeMsP95,
                  static_cast<long long>(perf.tsUninterpreted),
                  static_cast<long long>(perf.tsDiscarded),
                  static_cast<long long>(perf.framesDroppedByDrain),
                  renderer->swapInterval.load());
    LogDebug(line);
  };
  // 读 taskKind != 0 的无锁镜像：所有等待谓词都在 renderer->mutex 下调用它，若这里再去
  // 取 taskMutex 就成了嵌套；投递方与执行方都同时维护 taskPending（见两处）。
  auto hasPendingTask = [&]() -> bool { return renderer->taskPending.load() != 0; };
  // 销毁外部纹理源（GL 上下文当前）：句柄、纹理、程序、swap interval 与账目一起复位。
  auto destroyExternalSource = [&]() {
    // 先让监听回调失效，再销毁 NativeImage/纹理；调用方保证解码器已经停止。
    {
      std::lock_guard<std::mutex> lock(frameSignal->mutex);
      frameSignal->alive = false;
      frameSignal->owner.reset();
      frameSignal->pendingFrames.store(0);
    }
    if (nativeImage != nullptr) {
      OH_NativeImage_UnsetOnFrameAvailableListener(nativeImage);
      OH_NativeImage_Destroy(&nativeImage);
    }
    if (externalTexture != 0) {
      glDeleteTextures(1, &externalTexture);
      externalTexture = 0;
    }
    if (externalVertexBuffer != 0) {
      glDeleteBuffers(1, &externalVertexBuffer);
      externalVertexBuffer = 0;
    }
    if (externalProgram != 0) {
      glDeleteProgram(externalProgram);
      externalProgram = 0;
    }
    externalActive = false;
    shownBufferTsUs = 0;
    externalTsWarnLines = 0;
    renderer->externalSourceActive.store(false);
    {
      // 源已经销毁：本线程不再持有外部源，之后的 detach/attach 回到原有逻辑。
      std::lock_guard<std::mutex> lock(renderer->mutex);
      renderer->externalOwned = false;
    }
    // 这次唤醒只是提前叫醒；等待方以「完成代次」为准，真正放行在 serviceReleaseRequest
    // 里、销毁返回并推进 releaseDoneGen 之后。
    renderer->wake.notify_all();
    // 回到 vsync 节流：Buffer 回退路径与 VNC/RDP 必须保持默认行为。
    eglSwapInterval(display, 1);
    renderer->swapInterval.store(1);
    texWidth = 0;
    texHeight = 0;
    char line[224];
    std::snprintf(line, sizeof(line),
                  "session=%s surface source released, swapInterval restored to 1",
                  renderer->sessionId.c_str());
    LogLine(line);
  };

  // 推进「释放完成」代次：只在目标代次的源真正销毁 / 被明确跳过之后调用（内部取
  // renderer->mutex），随后由调用方 notify。等待中的 renderReleaseExternalSource 比较
  // 自己请求的代次，因此「请求被取走」不再算完成。
  auto markReleaseDone = [&](uint64_t doneGen) {
    std::lock_guard<std::mutex> lock(renderer->mutex);
    if (renderer->releaseDoneGen < doneGen) renderer->releaseDoneGen = doneGen;
  };

  // 消费挂起的释放请求（带代次）：过期请求只记一条 W，绝不动当前活着的源。
  // 返回 true 表示消费掉了一条请求。
  auto serviceReleaseRequest = [&]() -> bool {
    uint64_t targetGen = 0;
    uint64_t currentGen = 0;
    bool owned = false;
    {
      std::lock_guard<std::mutex> lock(renderer->mutex);
      if (!renderer->releasePending) return false;
      targetGen = renderer->releaseTargetGen;
      // 取件只登记 in-progress：清 pending 让循环不再重复取，完成标记在下面真正做完
      // 之后才推进（等待方看 releaseDoneGen，不看 pending）。
      renderer->releasePending = false;
      currentGen = renderer->sourceGen;
      owned = renderer->externalOwned;
    }
    if (!owned) {
      // 没有活源：空操作，这一代同样算「明确跳过、已完成」。
      markReleaseDone(targetGen);
      renderer->wake.notify_all();
      return true;
    }
    if (currentGen != targetGen) {
      char line[288];
      std::snprintf(line, sizeof(line),
                    "session=%s stale release for source gen %llu (current %llu) ignored",
                    renderer->sessionId.c_str(),
                    static_cast<unsigned long long>(targetGen),
                    static_cast<unsigned long long>(currentGen));
      LogLine(line);
      markReleaseDone(targetGen);  // 明确跳过的过期请求：等待方可以返回
      renderer->wake.notify_all();
      return true;
    }
    destroyExternalSource();
    // 源已经真正销毁，最后才推进完成标记并叫醒等待方。
    markReleaseDone(targetGen);
    renderer->wake.notify_all();
    return true;
  };
  // 在渲染线程执行宿主投递的控制命令（建/销毁外部纹理源）。GL 上下文在这里是当前
  // 的；完成后唤醒阻塞在 taskDone 上的调用方。
  auto processPendingTask = [&]() {
    int kind = 0;
    int takenId = 0;
    {
      std::lock_guard<std::mutex> lock(renderer->taskMutex);
      kind = renderer->taskKind;
      takenId = renderer->taskId;  // 认领这一条：晚到的结果不会覆盖后来的命令
      if (kind != 0) renderer->taskTaken = true;
    }
    if (kind == 0) return;
    bool ok = false;
    if (kind == 1) {
      // 先把挂起的释放做完（它带代次，过期请求会被忽略），再判断能不能建新源：
      // 建源前要在同一个 renderer->mutex 临界区里同时确认「没有要求停止」与「没有
      // 还活着的源」，否则会覆盖仍被解码器使用的旧 NativeImage/纹理。
      serviceReleaseRequest();
      bool stopping = false;
      bool stillOwned = false;
      {
        std::lock_guard<std::mutex> lock(renderer->mutex);
        if (renderer->stopRequested || renderer->retiring) {
          stopping = true;
        } else if (renderer->externalOwned) {
          stillOwned = true;
        }
      }
      const bool createAllowed = !stopping && !stillOwned;
      std::string error;
      if (createAllowed && externalProgram == 0) externalProgram = BuildExternalProgram(error);
      if (stopping) {
        // 不建源：命令以失败完成（统一收尾会把 taskOk=false 发给调用方）。
        char line[224];
        std::snprintf(line, sizeof(line),
                      "session=%s surface source skipped: renderer stopping",
                      renderer->sessionId.c_str());
        LogLine(line);
      } else if (stillOwned) {
        // 还有未被释放的活源：拒绝建源，绝不覆盖活句柄（否则下一轮的旧释放会销毁新源）。
        char line[224];
        std::snprintf(line, sizeof(line),
                      "session=%s surface source create refused: a source is still alive",
                      renderer->sessionId.c_str());
        LogLine(line);
      } else if (externalProgram == 0) {
        char line[320];
        std::snprintf(line, sizeof(line), "session=%s external shader failed: %s",
                      renderer->sessionId.c_str(), error.c_str());
        LogLine(line);
      } else {
        externalTextureLoc = glGetUniformLocation(externalProgram, "uTexture");
        externalMatrixLoc = glGetUniformLocation(externalProgram, "uTexMatrix");
        // 外部纹理的顶点缓冲用 GL 原生 UV 方向（左下角 v=0、左上角 v=1），与
        // OpenHarmony 官方 NativeImage 示例（applications_app_samples 的
        // NdkNativeImage ImageRender::SetupVertexAttributes）一致。原因：
        // OH_NativeImage_GetTransformMatrixV2 返回的 4x4 矩阵已经包含把生产者
        // 自上而下缓冲翻正的 Y 翻转（以及裁剪/旋转），见 native_image.h 里
        // "transform matrix of the texture image by producer transform type"。
        // BGRA 路径的 vertexBuffer 是 v=0 在上（补偿 glTexSubImage2D 的自上而下
        // 上传），若拿来画外部纹理就会把这次翻转预先抵消，画面上下颠倒。
        static const GLfloat kExternalVertices[] = {
            -1.0f, -1.0f, 0.0f, 0.0f,  // 左下 -> uv(0,0)
            1.0f,  -1.0f, 1.0f, 0.0f,  // 右下 -> uv(1,0)
            -1.0f, 1.0f,  0.0f, 1.0f,  // 左上 -> uv(0,1)
            1.0f,  1.0f,  1.0f, 1.0f   // 右上 -> uv(1,1)
        };
        if (externalVertexBuffer == 0) {
          glGenBuffers(1, &externalVertexBuffer);
          glBindBuffer(GL_ARRAY_BUFFER, externalVertexBuffer);
          glBufferData(GL_ARRAY_BUFFER, sizeof(kExternalVertices), kExternalVertices,
                       GL_STATIC_DRAW);
        }
        glGenTextures(1, &externalTexture);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, externalTexture);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        nativeImage = OH_NativeImage_Create(externalTexture, GL_TEXTURE_EXTERNAL_OES);
        if (nativeImage == nullptr) {
          char line[192];
          std::snprintf(line, sizeof(line), "session=%s OH_NativeImage_Create failed",
                        renderer->sessionId.c_str());
          LogLine(line);
        } else {
          {
            std::lock_guard<std::mutex> lock(frameSignal->mutex);
            frameSignal->alive = true;
            frameSignal->owner = renderer;
            frameSignal->pendingFrames.store(0);
          }
          OH_OnFrameAvailableListener listener;
          listener.context = frameSignal.get();
          listener.onFrameAvailable = OnExternalFrameAvailable;
          const int32_t listenerResult =
              OH_NativeImage_SetOnFrameAvailableListener(nativeImage, listener);
          NativeWindow* sourceWindow =
              listenerResult == 0 ? OH_NativeImage_AcquireNativeWindow(nativeImage) : nullptr;
          if (listenerResult != 0 || sourceWindow == nullptr) {
            char line[192];
            std::snprintf(line, sizeof(line),
                          "session=%s surface source window failed (listener=%d)",
                          renderer->sessionId.c_str(), listenerResult);
            LogLine(line);
          } else {
            // 建好了：① 先在 renderer->mutex 下裁决 stop/retiring 并占所有权（不发布），
            // ② 再把「调用方是否已放弃」与「登记结果 + 置 taskFinished」放进同一个 taskMutex
            // 临界区里裁决（中间不留可以让放弃被丢掉的窗口），③ 最后才发布 producer。
            bool refused = false;
            {
              std::lock_guard<std::mutex> lock(renderer->mutex);
              if (renderer->stopRequested || renderer->retiring) {
                refused = true;
              } else {
                renderer->externalOwned = true;
                ++renderer->sourceGen;
              }
            }
            if (refused) {
              // 回滚：不置 externalActive、不发布 producer，交给下面的统一清理块销毁。
              char line[256];
              std::snprintf(line, sizeof(line),
                            "session=%s surface source rolled back (renderer stopping)",
                            renderer->sessionId.c_str());
              LogLine(line);
            } else {
              externalActive = true;
              renderer->externalSourceActive.store(true);
              // 新的一条流（源重建）：显示帧年龄统计从零开始。上一条流
              // OH_NativeImage_GetTimestamp 给的是它的输入 PTS，与这条流刚解码帧的
              // PTS 相减会得出 behind=193ms 这类假值（真机 /resume 后第一个统计窗口）。
              // 只清这一组，延迟/丢帧等其它窗口不受影响。
              externalDisplayBehind.reset();
              externalSubmitToShow.reset();
              externalBufferAge.reset();
              externalTsUninterpreted = 0;
              externalAgeDiscarded = 0;
              loggedTransform = false;  // 新源头：第一帧重新打一次矩阵
              bool abandonedNow = false;
              bool published = false;
              {
                std::lock_guard<std::mutex> lock(renderer->taskMutex);
                if (renderer->abandonedId == takenId || renderer->taskId != takenId) {
                  // 调用方已放弃（或槽位已被后来的命令接管）：不发布、回滚。abandonedId
                  // **不在这里清**——保留到下面的统一收尾，否则收尾会把它误判成「还有
                  // 领取者」而置 taskResultPending，把共享槽永久占住（没人再来领取）。
                  abandonedNow = true;
                } else {
                  ok = true;
                  renderer->taskOk = true;
                  renderer->taskTextureId = externalTexture;
                  renderer->taskWindow = sourceWindow;
                  renderer->taskKind = 0;
                  renderer->taskTaken = false;
                  renderer->taskPending.store(0);
                  renderer->taskDoneId = takenId;
                  renderer->taskFinished = true;
                  // 结果已发布、请求方还没领取：共享槽保持关闭，等槽的 swap-interval
                  // 投递方不能抢在请求方之前覆盖这条结果（见 taskResultPending 注释）。
                  renderer->taskResultPending = true;
                  published = true;
                }
              }
              if (published) renderer->taskDone.notify_all();
              if (abandonedNow) {
                // 调用方已放弃：撤销所有权，交给下面的统一清理块销毁刚建好的源。
                externalActive = false;
                renderer->externalSourceActive.store(false);
                {
                  std::lock_guard<std::mutex> lock(renderer->mutex);
                  renderer->externalOwned = false;
                }
                char line[256];
                std::snprintf(line, sizeof(line),
                              "session=%s surface source rolled back (abandoned by caller)",
                              renderer->sessionId.c_str());
                LogLine(line);
              } else {
                char line[224];
                std::snprintf(line, sizeof(line),
                              "session=%s surface source created (texture=%u)",
                              renderer->sessionId.c_str(), externalTexture);
                LogLine(line);
              }
            }
          }
        }
        if (!ok) {
          // 建到一半失败：把已经建好的东西收干净，避免泄漏。
          {
            std::lock_guard<std::mutex> lock(frameSignal->mutex);
            frameSignal->alive = false;
            frameSignal->owner.reset();
          }
          if (nativeImage != nullptr) {
            OH_NativeImage_UnsetOnFrameAvailableListener(nativeImage);
            OH_NativeImage_Destroy(&nativeImage);
          }
          if (externalTexture != 0) {
            glDeleteTextures(1, &externalTexture);
            externalTexture = 0;
          }
          if (externalVertexBuffer != 0) {
            glDeleteBuffers(1, &externalVertexBuffer);
            externalVertexBuffer = 0;
          }
          if (externalProgram != 0) {
            glDeleteProgram(externalProgram);
            externalProgram = 0;
          }
        }
      }
    } else if (kind == 3) {
      int interval = 1;
      {
        std::lock_guard<std::mutex> lock(renderer->taskMutex);
        interval = renderer->taskSwapInterval;
      }
      if (interval < 0) interval = 0;
      if (interval > 1) interval = 1;
      // 只对本会话生效：eglSwapInterval 作用于当前 context/surface。
      const EGLBoolean applied = eglSwapInterval(display, interval);
      renderer->swapInterval.store(interval);
      ok = applied == EGL_TRUE;
      char line[224];
      std::snprintf(line,
                    sizeof(line),
                    "session=%s swap interval set to %d (vsync %s, egl=%s); if fps stays "
                    "at the panel rate the system clamps it",
                    renderer->sessionId.c_str(), interval,
                    interval == 0 ? "off" : "on",
                    applied == EGL_TRUE ? "ok" : "failed");
      LogLine(line);
    }
    {
      std::lock_guard<std::mutex> lock(renderer->taskMutex);
      // 只有槽位仍属于本条命令、且还没发布过结果时才在这里收尾（建源成功的那一路已经在
      // 上面同一个 taskMutex 临界区里「裁决放弃 + 登记结果」。命令被撤销或槽位被后来的
      // 命令占用时，晚到的结果绝不能覆盖别人。
      if (renderer->taskId == takenId && renderer->taskDoneId != takenId) {
        renderer->taskOk = ok;
        renderer->taskKind = 0;
        renderer->taskTaken = false;
        renderer->taskPending.store(0);
        renderer->taskDoneId = takenId;
        renderer->taskFinished = true;
        // 统一收尾：在同一把 taskMutex 下先判断「是否仍有领取者」——abandonedId == takenId
        // 是请求方在超时分支里写入的「已离开」标记（它不会再读结果）。
        //   - 仍有领取者：建源结果保留到请求方领取（taskResultPending），槽位暂不开放，
        //     否则等槽的 swap-interval 会先覆盖这条回执；
        //   - 已放弃：清本代标记、不置占槽标志，并通知等槽方（下面的 notify_all）。
        // 成功发布的那一路不经过这里（taskDoneId 已写入），它只可能在「未放弃」时发布。
        if (kind == 1) {
          if (renderer->abandonedId == takenId) {
            renderer->abandonedId = 0;
          } else {
            renderer->taskResultPending = true;
          }
        }
      }
    }
    renderer->taskDone.notify_all();
  };

  // 把 EGL context 绑到 targetSurfaceId 上（attach 换绑与无窗自动重试共用）。EGL 调用
  // 全部在 renderer->mutex 之外，只在提交共享状态时短暂持锁。成功时：新句柄生效、旧
  // 窗口面与旧 native window 各释放一次、boundSurfaceId/retrySurfaceId 更新、失败计数
  // 清零，且只有 lostSeq 没变才清 surfaceLost。
  auto bindSurface = [&](uint64_t targetSurfaceId, uint64_t takenLostSeq, uint64_t requestSeq,
                         std::string& errorOut, unsigned int& widthOut,
                         unsigned int& heightOut, bool& reusedOut, bool& abortedOut) -> bool {
    reusedOut = false;
    abortedOut = false;
    OHNativeWindow* newWindow = nullptr;
    EGLSurface newSurface = EGL_NO_SURFACE;
    EGLint eglError = EGL_SUCCESS;
    bool bindFailed = false;
    // 同窗恢复：目标就是当前仍持有的那个窗口面（不是 pbuffer、也不是 NO_SURFACE）时，
    // 不新建第二个 EGLSurface（驱动会拒绝给同一 native window 建第二个面），直接把
    // 上下文重新绑到现有面上。失败再走下面「新建后替换旧面」的常规路径。
    bool sameWindowSurface = false;
    {
      std::lock_guard<std::mutex> lock(renderer->mutex);
      sameWindowSurface = renderer->boundSurfaceId == targetSurfaceId;
    }
    if (sameWindowSurface && eglSurface != EGL_NO_SURFACE && eglSurface != pbufferSurface) {
      if (eglMakeCurrent(display, eglSurface, eglSurface, context) == EGL_TRUE) {
        reusedOut = true;
      } else {
        eglError = eglGetError();  // 先取错误码，再做别的 EGL 调用
        bindFailed = true;
        if (eglError == EGL_CONTEXT_LOST) {
          // 第一次读到上下文丢失就不可恢复：立即定失败并结束本次换绑，不再走下面
          // 「新建窗口面」的常规路径（死上下文只会再报一次），也绝不提交成功。
          contextLost = true;
          errorOut = EglErrorText("eglMakeCurrent (rebind, same window)", eglError);
          setFailure("EGL context lost while rebinding the surface");
        }
      }
    }
    if (contextLost) return false;  // 本代换绑到此结束，不得再提交成功回执
    if (!reusedOut) {
      // 常规路径：新建 native window 与 EGLSurface，并把上下文切过去。
      bindFailed = false;  // 复用尝试留下的失败标记不带进常规路径
      const int32_t createResult =
          OH_NativeWindow_CreateNativeWindowFromSurfaceId(targetSurfaceId, &newWindow);
      if (createResult != 0 || newWindow == nullptr) {
        char text[160];
        std::snprintf(text, sizeof(text),
                      "OH_NativeWindow_CreateNativeWindowFromSurfaceId failed (rc=%d)",
                      createResult);
        errorOut = text;
      } else {
        newSurface = eglCreateWindowSurface(
            display, config, reinterpret_cast<EGLNativeWindowType>(newWindow), nullptr);
        if (newSurface == EGL_NO_SURFACE) {
          eglError = eglGetError();  // 先取错误码，再做别的 EGL 调用
          errorOut = EglErrorText("eglCreateWindowSurface (rebind)", eglError);
        } else if (eglMakeCurrent(display, newSurface, newSurface, context) != EGL_TRUE) {
          eglError = eglGetError();
          bindFailed = true;
          errorOut = EglErrorText("eglMakeCurrent (rebind)", eglError);
        }
      }
    }
    if (!reusedOut && !errorOut.empty()) {
      if (newSurface != EGL_NO_SURFACE &&
          eglDestroySurface(display, newSurface) != EGL_TRUE) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "session=%s eglDestroySurface (failed rebind) failed (egl=0x%04x)",
                      renderer->sessionId.c_str(),
                      static_cast<unsigned int>(eglGetError()));
        LogLine(line);
      }
      if (newWindow != nullptr) OH_NativeWindow_DestroyNativeWindow(newWindow);
      if (bindFailed && eglError == EGL_CONTEXT_LOST) {
        // 上下文真的丢了：换绑救不回来，按失败退出（解码端会结束这条流，下一次
        // attach 重建渲染器与源）。
        contextLost = true;
        setFailure("EGL context lost while rebinding the surface");
      }
      return false;
    }
    // 上下文已经在新表面上：swap interval 针对当前 surface，必须重新应用。
    const int interval = renderer->swapInterval.load();
    if (eglSwapInterval(display, interval) != EGL_TRUE) {
      const EGLint intervalError = eglGetError();  // 先取错误码再做别的 EGL 调用
      char line[256];
      std::snprintf(line, sizeof(line),
                    "session=%s eglSwapInterval(%d) after rebind failed (egl=0x%04x)",
                    renderer->sessionId.c_str(), interval,
                    static_cast<unsigned int>(intervalError));
      LogLine(line);
      if (intervalError == EGL_CONTEXT_LOST) {
        // 上下文丢了：这一代换绑到此结束，绝不提交「绑定成功」或回执成功；刚建好的
        // 窗口面与 native window 当场收回（线程随后失败退出、销毁源）。
        contextLost = true;
        setFailure("EGL context lost while rebinding the surface");
        if (!reusedOut) {
          if (newSurface != EGL_NO_SURFACE &&
              eglDestroySurface(display, newSurface) != EGL_TRUE) {
            char destroyLine[224];
            std::snprintf(destroyLine, sizeof(destroyLine),
                          "session=%s eglDestroySurface (rebind, context lost) failed "
                          "(egl=0x%04x)",
                          renderer->sessionId.c_str(),
                          static_cast<unsigned int>(eglGetError()));
            LogLine(destroyLine);
          }
          if (newWindow != nullptr) OH_NativeWindow_DestroyNativeWindow(newWindow);
        }
        return false;
      }
    }
    // 先换句柄（常规路径），但旧面**暂不销毁**：提交裁决可能要整体回滚。复用路径沿用
    // 现有面，什么都不动（previousSurface 保持 NO_SURFACE、previousWindow 保持 null）。
    EGLSurface previousSurface = EGL_NO_SURFACE;
    OHNativeWindow* previousWindow = nullptr;
    if (!reusedOut) {
      previousSurface = eglSurface;
      previousWindow = window;
      eglSurface = newSurface;
      window = newWindow;
    }
    // 提交裁决与 boundSurfaceId 的写入放在**同一个** renderer->mutex 临界区里。撤销按
    // **目标身份 + 代次**判断：`inFlightCancelledSeq == requestSeq`（这条请求的目标已被
    // detach 撤销）才拒绝发布。lostSeq 只决定是否清 surfaceLost（保持原语义），不再作为
    // 撤销判据——否则一个无关的待绑目标被销毁会把仍然有效的在途绑定误拒掉。
    bool abortPublish = false;
    {
      std::lock_guard<std::mutex> lock(renderer->mutex);
      const bool cancelledBySeq =
          requestSeq != 0 && renderer->inFlightCancelledSeq == requestSeq;
      if (cancelledBySeq) {
        abortPublish = true;
        renderer->inFlightCancelledSeq = 0;
        if (!reusedOut) {
          eglSurface = previousSurface;
          window = previousWindow;
        }
      } else {
        renderer->boundSurfaceId = targetSurfaceId;
        // 新绑定已生效：之前报告的「旧绑定已销毁」结算完毕。
        renderer->boundReportedLost = false;
        // 在途请求已经提交，不再属于任何目标（detach 只在「已取走、未提交」时用它）。
        if (renderer->inFlightSurfaceId == targetSurfaceId) {
          renderer->inFlightSurfaceId = 0;
          renderer->inFlightSeq = 0;
          renderer->inFlightIsRetry = false;
        }
        // 已经绑上同一个窗口：只清掉指向它的重试目标（别的目标的重试请求保留）。
        if (renderer->retrySurfaceId == targetSurfaceId) renderer->retrySurfaceId = 0;
        // 只清掉「本次请求之后没人重新置起」的丢失：换绑/重试期间到达的 detach 会
        // ++lostSeq，此时保留 surfaceLost，线程继续无窗待命。
        if (renderer->lostSeq == takenLostSeq) renderer->surfaceLost.store(false);
        // 自动重试可能替一条挂起的换绑请求完成了**同目标**的绑定：在同一个临界区里替它
        // 回执，否则下一圈会把同一个窗口再绑一次（驱动拒绝给同一 native window 建第二个
        // EGLSurface，接着误判丢失 → 永久黑屏）。
        if (renderer->rebindRequested.load() &&
            renderer->pendingSurfaceId == targetSurfaceId) {
          renderer->rebindRequested.store(false);
          renderer->rebindDoneSeq = renderer->pendingSeq;
          renderer->rebindDoneResult = 0;
        }
      }
    }
    if (abortPublish) {
      // 选择切回的「原有效绑定」：线程已经该转无窗（surfaceLost 或旧绑定已被报告销毁）
      // 时不要再碰那个已销毁的窗口面，直接切 pbuffer（还没建就先解绑，无窗分支会建）；
      // 否则切回旧的窗口面继续呈现它。
      EGLSurface restore = EGL_NO_SURFACE;
      {
        std::lock_guard<std::mutex> lock(renderer->mutex);
        if (renderer->surfaceLost.load() || renderer->boundReportedLost) {
          restore = pbufferSurface;
        } else {
          restore = eglSurface != EGL_NO_SURFACE ? eglSurface : pbufferSurface;
        }
      }
      // 把上下文从「刚建好的新面」切走：原面失败 → pbuffer → 都不行就解绑。**只有确认
      // 切走之后才销毁新面**，否则上下文可能留在已销毁的面上。
      auto switchAway = [&](EGLSurface surface, const char* stage) -> bool {
        const EGLBoolean made =
            surface == EGL_NO_SURFACE
                ? eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)
                : eglMakeCurrent(display, surface, surface, context);
        if (made == EGL_TRUE) return true;
        const EGLint restoreError = eglGetError();
        char line[320];
        std::snprintf(line, sizeof(line),
                      "session=%s eglMakeCurrent (%s, cancelled rebind) failed (egl=0x%04x)",
                      renderer->sessionId.c_str(), stage,
                      static_cast<unsigned int>(restoreError));
        LogLine(line);
        if (restoreError == EGL_CONTEXT_LOST) {
          contextLost = true;
          setFailure("EGL context lost while cancelling a rebind");
        }
        return false;
      };
      // 尝试顺序：原有效绑定 → pbuffer → 解绑（每一步失败都打日志）。只有原面真的
      // 重新成为 current 才保留原绑定；否则原面视为失效。
      EGLSurface currentTarget = EGL_NO_SURFACE;
      bool switchedAway = false;
      bool restoredOld = false;
      if (restore != EGL_NO_SURFACE) {
        switchedAway = switchAway(restore, "restore");
        currentTarget = restore;
        restoredOld = switchedAway && restore == eglSurface;
      }
      if (!switchedAway && pbufferSurface != EGL_NO_SURFACE && restore != pbufferSurface) {
        switchedAway = switchAway(pbufferSurface, "pbuffer fallback");
        if (switchedAway) currentTarget = pbufferSurface;
      }
      if (!switchedAway) {
        switchedAway = switchAway(EGL_NO_SURFACE, "unbind fallback");
        if (switchedAway) currentTarget = EGL_NO_SURFACE;
      }
      if (restoredOld) {
        // 原来的有效绑定还在：只销毁刚建好的新面/窗口，继续在原绑定上呈现。
        if (!reusedOut) {
          if (newSurface != EGL_NO_SURFACE &&
              eglDestroySurface(display, newSurface) != EGL_TRUE) {
            char line[224];
            std::snprintf(line, sizeof(line),
                          "session=%s eglDestroySurface (cancelled rebind) failed (egl=0x%04x)",
                          renderer->sessionId.c_str(),
                          static_cast<unsigned int>(eglGetError()));
            LogLine(line);
          }
          if (newWindow != nullptr) OH_NativeWindow_DestroyNativeWindow(newWindow);
        }
      } else if (switchedAway) {
        // 原面已无法重新成为 current（或它本来就被报告销毁）：把原绑定视为失效——
        // 销毁原面、释放原窗口、清 bound，持源转无窗（无源置 stop），并让软件句柄指向
        // 真正 current 的面，避免在离屏面 / 无 current 的情况下继续正常绘制。
        const EGLSurface staleSurface = eglSurface;
        OHNativeWindow* staleWindow = window;
        const bool staleIsPbuffer = staleSurface == pbufferSurface;
        eglSurface = currentTarget;
        window = nullptr;
        {
          std::lock_guard<std::mutex> lock(renderer->mutex);
          renderer->boundSurfaceId = 0;
          renderer->boundReportedLost = false;
          if (!renderer->stopRequested && !renderer->loopFinished.load() &&
              renderer->externalOwned) {
            renderer->surfaceLost.store(true);
          } else {
            renderer->stopRequested = true;
          }
        }
        if (!staleIsPbuffer && staleSurface != EGL_NO_SURFACE &&
            eglDestroySurface(display, staleSurface) != EGL_TRUE) {
          char line[224];
          std::snprintf(line, sizeof(line),
                        "session=%s eglDestroySurface (stale binding, cancelled rebind) "
                        "failed (egl=0x%04x)",
                        renderer->sessionId.c_str(),
                        static_cast<unsigned int>(eglGetError()));
          LogLine(line);
        }
        if (staleWindow != nullptr) OH_NativeWindow_DestroyNativeWindow(staleWindow);
        if (!reusedOut) {
          if (newSurface != EGL_NO_SURFACE &&
              eglDestroySurface(display, newSurface) != EGL_TRUE) {
            char line[224];
            std::snprintf(line, sizeof(line),
                          "session=%s eglDestroySurface (cancelled rebind) failed (egl=0x%04x)",
                          renderer->sessionId.c_str(),
                          static_cast<unsigned int>(eglGetError()));
            LogLine(line);
          }
          if (newWindow != nullptr) OH_NativeWindow_DestroyNativeWindow(newWindow);
        }
      } else {
        // 三步全败：新面保持 current，旧面/旧窗口此刻不是 current，可安全各释放一次；
        // 然后把当前句柄改成新面，交给退出路径清理（不重复释放）。
        if (!reusedOut) {
          if (previousSurface != EGL_NO_SURFACE && previousSurface != pbufferSurface &&
              eglDestroySurface(display, previousSurface) != EGL_TRUE) {
            char line[224];
            std::snprintf(line, sizeof(line),
                          "session=%s eglDestroySurface (old, cancelled rebind) failed "
                          "(egl=0x%04x)",
                          renderer->sessionId.c_str(),
                          static_cast<unsigned int>(eglGetError()));
            LogLine(line);
          }
          if (previousWindow != nullptr) OH_NativeWindow_DestroyNativeWindow(previousWindow);
          eglSurface = newSurface;
          window = newWindow;
        }
        contextLost = true;
        setFailure("EGL context unusable while cancelling a rebind");
      }
      abortedOut = true;
      errorOut = "rebind cancelled before publish (target surface destroyed)";
      return false;
    }
    // 与初始化时同样的方式重新查询尺寸；失败不致命，主循环会继续重试并计数。
    const SurfaceQuery sizeQuery = querySurfaceSize();
    // 发布成功后才释放旧窗口表面；pbuffer 要留作复用，不动。
    if (previousSurface != EGL_NO_SURFACE && previousSurface != pbufferSurface &&
        eglDestroySurface(display, previousSurface) != EGL_TRUE) {
      char line[224];
      std::snprintf(line, sizeof(line),
                    "session=%s eglDestroySurface (old, rebind) failed (egl=0x%04x)",
                    renderer->sessionId.c_str(),
                    static_cast<unsigned int>(eglGetError()));
      LogLine(line);
    }
    if (previousWindow != nullptr) OH_NativeWindow_DestroyNativeWindow(previousWindow);
    // 让 attach 的握手（每 5ms 轮询）与其它等待方尽快看到回执。
    renderer->wake.notify_all();
    // 实际绑定的 surfaceId 只由渲染线程在提交成功后发布（attach 的换绑/幂等分支不再
    // 写它）：迟到的换绑成功——attach 握手已经超时返回——也能把真实值写回 stats。
    {
      char surfaceText[32];
      std::snprintf(surfaceText, sizeof(surfaceText), "%llu",
                    static_cast<unsigned long long>(targetSurfaceId));
      std::lock_guard<std::mutex> lock(renderer->statsMutex);
      if (renderer->stats.state != "failed") {
        renderer->stats.surfaceId = surfaceText;
      }
    }
    // 新表面没有任何内容：geometryDirty 让下一轮用已经解码好的外部纹理重画一次。
    // presented 故意不清：它是「重画已有纹理」这条路径的前提（presented=false
    // 会让静态桌面在新窗口上一直黑屏到下一帧），presentPending 才是该清的重试。
    geometryDirty = true;
    presentPending = false;
    // 恢复后可能已经回到 BGRA 路径：强制下一帧全量，避免拿旧的 afterVersion 只取部分帧。
    forceFull = true;
    // 下一次表面丢失允许重新尝试建离屏表面（上一次失败可能只是当时不可用）。
    pbufferUnavailable = false;
    // 无窗/失败期间的 swap 失败不该累计到 kMaxSwapFailures。
    swapFailures = 0;
    surfaceQueryFailures = 0;
    resetDiagWindow();
    widthOut = sizeQuery == kSurfaceUsable ? static_cast<unsigned int>(surfaceWidth) : 0u;
    heightOut = sizeQuery == kSurfaceUsable ? static_cast<unsigned int>(surfaceHeight) : 0u;
    return true;
  };

  // --- 表面换绑 / 无窗待命（持有零拷贝源时的跨窗口存活） -------------------
  // NAPI 线程在「本渲染线程持有活着的零拷贝源」时不再销毁这条线程：detach 只置
  // surfaceLost，attach 只置 rebindRequested + pendingSurfaceId。请求在这里被取走
  // （renderer->mutex），所有 EGL/GL 调用都在锁外完成，而且始终是这条线程、这个
  // EGL 上下文——解码器绑定的 NativeImage 与其生产者窗口自始至终不变。
  auto serviceSurfaceRequests = [&]() {
    // 1) 换绑到新表面（按代次提交：只提交自己取件时的那一代）。
    bool wantRebind = false;
    bool alreadyBound = false;
    uint64_t newSurfaceId = 0;
    uint64_t takenSeq = 0;
    uint64_t takenLostSeq = 0;
    {
      std::lock_guard<std::mutex> lock(renderer->mutex);
      if (renderer->rebindRequested.load()) {
        // 先取走请求：换绑失败时保持无窗待命，等下一次 attach 再试。同时记下代次与取件
        // 时的 lostSeq —— 提交时只有 lostSeq 没变才允许清 surfaceLost。
        wantRebind = true;
        newSurfaceId = renderer->pendingSurfaceId;
        takenSeq = renderer->pendingSeq;
        takenLostSeq = renderer->lostSeq;
        renderer->rebindRequested.store(false);
        // 取件时幂等：目标就是当前已经绑定、且没有丢失的窗口 → 不做任何 EGL 操作，
        // 直接在同一个临界区里回执，避免对同一个 native window 建第二个 EGLSurface。
        if (!renderer->surfaceLost.load() && renderer->boundSurfaceId == newSurfaceId) {
          alreadyBound = true;
          if (renderer->retrySurfaceId == newSurfaceId) renderer->retrySurfaceId = 0;
          renderer->rebindDoneSeq = takenSeq;
          renderer->rebindDoneResult = 0;
        } else {
          // 在途目标：提交（bindSurface 成功）或失败时清掉。detach 用它区分「销毁的是
          // 真实目标」还是迟到的旧窗口通知；上一代留下的撤销代次在这里作废。
          renderer->inFlightSurfaceId = newSurfaceId;
          renderer->inFlightSeq = takenSeq;
          renderer->inFlightIsRetry = false;
          renderer->inFlightCancelledSeq = 0;
        }
      }
    }
    if (alreadyBound) {
      char line[224];
      std::snprintf(line, sizeof(line),
                    "session=%s surface rebound skipped (surface already bound at pickup)",
                    renderer->sessionId.c_str());
      LogLine(line);
      renderer->wake.notify_all();
    } else if (wantRebind) {
      std::string rebindError;
      unsigned int reboundWidth = 0;
      unsigned int reboundHeight = 0;
      bool reboundReused = false;
      bool aborted = false;
      if (!bindSurface(newSurfaceId, takenLostSeq, takenSeq, rebindError, reboundWidth,
                       reboundHeight, reboundReused, aborted)) {
        // 失败或撤销：清掉请求（上面已取走）并按情况处理；不 setFailure、不退出线程。
        // 撤销（被 detach 撤销，或换绑期间有别的表面被 detach 销毁）：旧绑定保持有效，
        // 绝不因为一次未发布的提交把活窗口标成丢失；只有旧绑定本身已被报告销毁时才结算。
        {
          std::lock_guard<std::mutex> lock(renderer->mutex);
          // 只在推进代次时回执：bindSurface 可能已经替更新的同目标请求回执过，别倒退。
          if (takenSeq > renderer->rebindDoneSeq) {
            renderer->rebindDoneSeq = takenSeq;
            renderer->rebindDoneResult = 1;
          }
          // 在途请求已经结束（失败/撤销），不再属于任何目标。
          if (renderer->inFlightSurfaceId == newSurfaceId) {
            renderer->inFlightSurfaceId = 0;
            renderer->inFlightSeq = 0;
            renderer->inFlightIsRetry = false;
          }
          if (renderer->inFlightCancelledSeq == takenSeq) {
            renderer->inFlightCancelledSeq = 0;
          }
          if (aborted) {
            if (renderer->boundReportedLost) {
              // 被取代的旧绑定已经确认销毁：现在结算 → 无窗待命 / 置停止。
              renderer->boundReportedLost = false;
              if (!renderer->stopRequested && !renderer->loopFinished.load() &&
                  renderer->externalOwned) {
                renderer->boundSurfaceId = 0;
                renderer->surfaceLost.store(true);
              } else {
                renderer->stopRequested = true;
              }
            }
            // 否则：原来的绑定仍然有效，保持 surfaceLost 不变，继续用它呈现。
          } else if (!contextLost) {
            renderer->surfaceLost.store(true);
            ++renderer->lostSeq;
          }
        }
        char line[384];
        if (aborted) {
          std::snprintf(line, sizeof(line), "session=%s surface rebind cancelled before publish: %s",
                        renderer->sessionId.c_str(), rebindError.c_str());
        } else {
          std::snprintf(line, sizeof(line), "session=%s surface rebind failed: %s",
                        renderer->sessionId.c_str(), rebindError.c_str());
        }
        LogLine(line);
      } else {
        int suspendedSnapshot = 0;
        {
          std::lock_guard<std::mutex> lock(renderer->mutex);
          // 同上：不倒退已提交的代次。
          if (takenSeq > renderer->rebindDoneSeq) {
            renderer->rebindDoneSeq = takenSeq;
            renderer->rebindDoneResult = 0;
          }
          // suspended 一律不写：期望值在 attach 请求到达时同步写入，之后的 resume/detach
          // 按到达顺序生效，换绑完成不能把它们抹掉。
          suspendedSnapshot = renderer->suspended ? 1 : 0;
        }
        char line[224];
        if (reboundReused) {
          std::snprintf(line, sizeof(line), "session=%s surface rebound (reused, %ux%u)",
                        renderer->sessionId.c_str(), reboundWidth, reboundHeight);
        } else {
          std::snprintf(line, sizeof(line), "session=%s surface rebound (%ux%u, suspended=%d)",
                        renderer->sessionId.c_str(), reboundWidth, reboundHeight,
                        suspendedSnapshot);
        }
        LogLine(line);
      }
    }
    // 上下文已经丢失：本代换绑结束，下面的切离屏没有意义（也不再重复报同一个错）。
    if (contextLost) return;
    // 2) 表面丢失：切到 1x1 pbuffer 保住 EGL 上下文（只建一次，之后复用）。
    bool wantHeadless = false;
    {
      std::lock_guard<std::mutex> lock(renderer->mutex);
      wantHeadless = renderer->surfaceLost.load() && !renderer->rebindRequested.load();
    }
    if (!wantHeadless) return;
    // 这一次丢失已经放弃切离屏（建不出来或切不过去）：不再每 4ms 重试，也不再刷日志；
    // 下一次成功换绑后重置。
    if (pbufferUnavailable) return;
    if (pbufferSurface != EGL_NO_SURFACE && eglSurface == pbufferSurface) return;
    if (pbufferSurface == EGL_NO_SURFACE) {
      const EGLint pbufferAttributes[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
      pbufferSurface = eglCreatePbufferSurface(display, config, pbufferAttributes);
      if (pbufferSurface == EGL_NO_SURFACE) {
        pbufferUnavailable = true;
        char line[256];
        std::snprintf(line, sizeof(line),
                      "session=%s eglCreatePbufferSurface (headless) failed (egl=0x%04x); "
                      "staying off-window without a current surface",
                      renderer->sessionId.c_str(),
                      static_cast<unsigned int>(eglGetError()));
        LogLine(line);
        return;
      }
    }
    if (eglMakeCurrent(display, pbufferSurface, pbufferSurface, context) != EGL_TRUE) {
      const EGLint bindError = eglGetError();
      pbufferUnavailable = true;  // 不重试；句柄与旧面保持一致
      char line[288];
      std::snprintf(line, sizeof(line),
                    "session=%s eglMakeCurrent (pbuffer) failed (egl=0x%04x); keeping the "
                    "lost window's surface and handles untouched",
                    renderer->sessionId.c_str(), static_cast<unsigned int>(bindError));
      LogLine(line);
      if (bindError == EGL_CONTEXT_LOST) {
        // 上下文真的没了：这条线程再也画不出东西，也没有上下文可以继续持有外部源。
        // 按失败退出（收尾会销毁 NativeImage，解码端随后结束这条流，下一次 attach 重建）。
        contextLost = true;
        setFailure("EGL context lost while going headless");
      }
      return;
    }
    // 只有成功切到 pbuffer 才转交账面：替换当前 surface 并在下方各释放一次旧窗口面与
    // 旧 native window。
    const EGLSurface lostSurface = eglSurface;
    OHNativeWindow* lostWindow = window;
    eglSurface = pbufferSurface;
    window = nullptr;
    {
      // 无窗待命：当前没有绑定任何窗口 surfaceId（attach 的幂等判断要看它）。绑定已经
      // 不存在，之前「绑定已销毁但被替换目标取代」的记账一并结算掉。
      std::lock_guard<std::mutex> lock(renderer->mutex);
      renderer->boundSurfaceId = 0;
      renderer->boundReportedLost = false;
    }
    if (lostSurface != EGL_NO_SURFACE && lostSurface != pbufferSurface &&
        eglDestroySurface(display, lostSurface) != EGL_TRUE) {
      char line[224];
      std::snprintf(line, sizeof(line),
                    "session=%s eglDestroySurface (lost) failed (egl=0x%04x)",
                    renderer->sessionId.c_str(),
                    static_cast<unsigned int>(eglGetError()));
      LogLine(line);
    }
    if (lostWindow != nullptr) OH_NativeWindow_DestroyNativeWindow(lostWindow);
    char line[192];
    std::snprintf(line, sizeof(line), "session=%s surface lost; renderer stays alive headless",
                  renderer->sessionId.c_str());
    LogLine(line);
  };

  do {
    int32_t result = OH_NativeWindow_CreateNativeWindowFromSurfaceId(surfaceId, &window);
    if (result != 0 || window == nullptr) {
      char buffer[256];
      std::snprintf(buffer, sizeof(buffer),
                    "OH_NativeWindow_CreateNativeWindowFromSurfaceId failed (rc=%d)", result);
      setFailure(buffer);
      break;
    }
    display = AcquireSharedDisplay();
    if (display == EGL_NO_DISPLAY) {
      setFailure("shared EGL display unavailable");
      break;
    }
    // 优先选同时支持窗口与 pbuffer 的 config：无窗待命要用 1x1 pbuffer 保住上下文。
    // 选不到就回退到只要窗口（与原来的 config 完全一致），最后再退一步到 ES2。
    EGLint configAttributes[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE};
    EGLint configCount = 0;
    EGLConfig chosen = nullptr;
    if (eglChooseConfig(display, configAttributes, &chosen, 1, &configCount) != EGL_TRUE ||
        configCount < 1) {
      configAttributes[1] = EGL_WINDOW_BIT;
      configCount = 0;
      if (eglChooseConfig(display, configAttributes, &chosen, 1, &configCount) != EGL_TRUE ||
          configCount < 1) {
        configAttributes[3] = EGL_OPENGL_ES2_BIT;
        clientVersion = 2;
        configCount = 0;
        if (eglChooseConfig(display, configAttributes, &chosen, 1, &configCount) != EGL_TRUE ||
            configCount < 1) {
          setFailure(EglErrorText("eglChooseConfig", eglGetError()));
          break;
        }
      }
    }
    config = chosen;
    eglSurface = eglCreateWindowSurface(
        display, config, reinterpret_cast<EGLNativeWindowType>(window), nullptr);
    if (eglSurface == EGL_NO_SURFACE) {
      setFailure(EglErrorText("eglCreateWindowSurface", eglGetError()));
      break;
    }
    EGLint contextAttributes[] = {EGL_CONTEXT_CLIENT_VERSION, clientVersion, EGL_NONE};
    context = eglCreateContext(display, config, EGL_NO_CONTEXT, contextAttributes);
    if (context == EGL_NO_CONTEXT) {
      setFailure(EglErrorText("eglCreateContext", eglGetError()));
      break;
    }
    if (eglMakeCurrent(display, eglSurface, eglSurface, context) != EGL_TRUE) {
      setFailure(EglErrorText("eglMakeCurrent", eglGetError()));
      break;
    }
    // Present at the surface's vsync: swaps throttle themselves and the idle
    // poll below never swaps at all, so the CPU cost follows the content.
    eglSwapInterval(display, 1);
    querySurfaceSize();
    {
      // 记录「当前 EGL 面绑定的是哪个 surfaceId」：attach 用它识别同一个窗口的重复
      // attach，幂等处理而不重建 EGL 面。
      std::lock_guard<std::mutex> lock(renderer->mutex);
      renderer->boundSurfaceId = surfaceId;
    }
    {
      char line[256];
      std::snprintf(line, sizeof(line),
                    "session=%s surface=%s ES=%d size=%dx%d renderer=%s",
                    renderer->sessionId.c_str(), surfaceIdText.c_str(), clientVersion,
                    surfaceWidth, surfaceHeight,
                    reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
      LogLine(line);
    }
    std::string programError;
    program = BuildProgram(programError);
    if (program == 0) {
      setFailure(programError);
      break;
    }
    static const GLfloat kVertices[] = {
        -1.0f, -1.0f, 0.0f, 1.0f,
        1.0f,  -1.0f, 1.0f, 1.0f,
        -1.0f, 1.0f,  0.0f, 0.0f,
        1.0f,  1.0f,  1.0f, 0.0f};
    glGenBuffers(1, &vertexBuffer);
    glBindBuffer(GL_ARRAY_BUFFER, vertexBuffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kVertices), kVertices, GL_STATIC_DRAW);
    publishStatsIfDue("running");

    while (true) {
      // 释放源是独立请求（带代次、不走命令槽）：先处理，之后才可能执行新的建源命令。
      serviceReleaseRequest();
      // 宿主投递的零拷贝控制命令（建外部纹理源 / swap interval）先执行：GL 上下文在这条
      // 线程上是当前的。没有命令时是一次空检查。
      processPendingTask();
      // 只有「页面真的拆了」才退出：无窗 + 源已释放 + **没有重试目标、也没有挂起请求**。
      // 临时失窗（窗口还在、只是暂时绑不上）时即使源已经释放也要保留线程——它还要在
      // 无窗分支里继续重试换绑，恢复后回到 BGRA 路径呈现（见下面 keepForRebind 的日志）。
      bool exitWhenHeadless = false;
      bool keepForRebind = false;
      {
        std::lock_guard<std::mutex> lock(renderer->mutex);
        const bool headless = renderer->surfaceLost.load();
        // 在途换绑也是目标：还没提交/失败，线程不能在这时退出。真实目标被 detach 撤销
        // 时 inFlightSurfaceId 会被清掉，退出条件随即成立。
        const bool hasTarget = renderer->retrySurfaceId != 0 ||
                               renderer->rebindRequested.load() ||
                               renderer->inFlightSurfaceId != 0;
        if (headless && !renderer->externalOwned) {
          if (hasTarget) {
            keepForRebind = true;
          } else {
            exitWhenHeadless = true;
          }
        }
      }
      if (exitWhenHeadless) break;
      if (keepForRebind && !loggedTemporaryLossKeepAlive) {
        loggedTemporaryLossKeepAlive = true;
        char line[288];
        std::snprintf(line, sizeof(line),
                      "session=%s source released while the window is temporarily lost; "
                      "renderer stays for the rebind",
                      renderer->sessionId.c_str());
        LogLine(line);
      } else if (!keepForRebind) {
        loggedTemporaryLossKeepAlive = false;
      }
      // 表面换绑 / 无窗待命请求（NAPI 线程置位，见 attach/detachRenderSurface）。
      serviceSurfaceRequests();
      // 上下文丢失（在 serviceSurfaceRequests 里置位）：没有可用的 GL 上下文，按失败退出。
      if (contextLost) break;
      // Consume a view transform change first: it must redraw even when no new
      // frame arrives (pan/zoom over a static desktop). Then copy the current
      // transform for this iteration; the lock is released before any query,
      // upload, draw or swap.
      if (renderer->viewDirty.exchange(false)) geometryDirty = true;
      {
        std::lock_guard<std::mutex> lock(renderer->viewMutex);
        viewZoom = renderer->viewZoom;
        viewPanX = renderer->viewPanX;
        viewPanY = renderer->viewPanY;
      }
      logDiagIfDue();
      // 表面丢失（持有零拷贝源时线程跨窗口存活）：不取帧、不绘制、不 swap，只在这里
      // 等换绑 / 停止 / 释放 / 控制命令，并对 retrySurfaceId 自动重试。这一支放在挂起
      // park 之前：surfaceLost && suspended 的线程落在无窗等待里（而不是无限等待的
      // park）。有重试目标时按距下次重试的时间定时唤醒；没有目标也没有挂起请求时
      // 改为事件等待，不再空转。
      if (renderer->surfaceLost.load()) {
        publishStatsIfDue("headless");
        // 无窗自动重试：换绑暂时失败、或窗口错误导致转无窗之后，只要还有重试目标，就
        // 每 kRebindRetryMs 自己再试一次——恢复不依赖宿主再 attach 一次。
        uint64_t retryTarget = 0;
        uint64_t retryLostSeq = 0;
        bool stopping = false;
        {
          std::lock_guard<std::mutex> lock(renderer->mutex);
          retryTarget = renderer->retrySurfaceId;
          retryLostSeq = renderer->lostSeq;
          stopping = renderer->stopRequested || renderer->retiring;
        }
        int waitMs = kIdlePollMs;
        if (retryTarget != 0 && !stopping) {
          const long long nowMs = NowMs();
          if (lastRebindAttemptMs == 0 || nowMs - lastRebindAttemptMs >= kRebindRetryMs) {
            lastRebindAttemptMs = nowMs;
            std::string retryError;
            unsigned int retryWidth = 0;
            unsigned int retryHeight = 0;
            bool retryReused = false;
            bool retryAborted = false;
            // 自动重试同样登记在途身份（独立代次，不占用 attach 握手的代次）：detach 命中
            // 目标时会把这次提交撤销掉，避免把已销毁的目标发布出去。
            uint64_t attemptSeq = 0;
            {
              std::lock_guard<std::mutex> lock(renderer->mutex);
              if (renderer->retrySurfaceId != retryTarget || renderer->stopRequested ||
                  renderer->retiring) {
                // 取件之后目标已被撤销 / 线程要停：本轮不试，下一轮重新取目标。
                continue;
              }
              attemptSeq = ++renderer->retrySeq;
              renderer->inFlightSurfaceId = retryTarget;
              renderer->inFlightSeq = attemptSeq;
              renderer->inFlightIsRetry = true;
              renderer->inFlightCancelledSeq = 0;
            }
            const bool retryPublished =
                bindSurface(retryTarget, retryLostSeq, attemptSeq, retryError, retryWidth,
                            retryHeight, retryReused, retryAborted);
            {
              // 本次尝试结束：清掉在途身份（发布成功时提交块通常已经清过）。
              std::lock_guard<std::mutex> lock(renderer->mutex);
              if (renderer->inFlightIsRetry && renderer->inFlightSeq == attemptSeq) {
                renderer->inFlightSurfaceId = 0;
                renderer->inFlightSeq = 0;
                renderer->inFlightIsRetry = false;
              }
              if (renderer->inFlightCancelledSeq == attemptSeq) {
                renderer->inFlightCancelledSeq = 0;
              }
            }
            if (retryPublished) {
              char line[224];
              if (retryReused) {
                std::snprintf(line, sizeof(line), "session=%s surface rebound (reused, %ux%u)",
                              renderer->sessionId.c_str(), retryWidth, retryHeight);
              } else {
                std::snprintf(line, sizeof(line), "session=%s surface rebound (retry, %ux%u)",
                              renderer->sessionId.c_str(), retryWidth, retryHeight);
              }
              LogLine(line);
              if (contextLost) break;
              continue;  // surfaceLost 已清，回到正常循环
            }
            // 失败/撤销：日志限频（>= 1s 一条），继续等下一次重试。
            if (lastRebindFailLogMs == 0 || nowMs - lastRebindFailLogMs >= 1000) {
              lastRebindFailLogMs = nowMs;
              char line[384];
              if (retryAborted) {
                std::snprintf(line, sizeof(line),
                              "session=%s surface rebind retry cancelled before publish: %s",
                              renderer->sessionId.c_str(), retryError.c_str());
              } else {
                std::snprintf(line, sizeof(line), "session=%s surface rebind retry failed: %s",
                              renderer->sessionId.c_str(), retryError.c_str());
              }
              LogLine(line);
            }
            if (contextLost) break;
          }
          long long remaining = kRebindRetryMs - (NowMs() - lastRebindAttemptMs);
          if (remaining > kIdlePollMs) remaining = kIdlePollMs;
          if (remaining < 1) remaining = 1;
          waitMs = static_cast<int>(remaining);
        }
        std::unique_lock<std::mutex> lock(renderer->mutex);
        if (retryTarget != 0) {
          // 有重试目标：按「距下一次重试」的时间定时等待，同时响应停止/换绑/释放/命令。
          renderer->wake.wait_for(lock, std::chrono::milliseconds(waitMs), [&]() {
            return renderer->stopRequested || renderer->rebindRequested.load() ||
                   renderer->releasePending || hasPendingTask();
          });
        } else {
          // 没有重试目标、也没有挂起的换绑请求：纯事件等待，不再每 4ms 醒一次。
          // 会改变这些条件的写入方（attach / detach / release / 退出）都在
          // renderer->mutex 下或紧邻锁后 notify；hasPendingTask 是原子镜像，投递侧
          // 已经在同一把锁内叫醒过本线程。录制期间改为最多等 kRecordingIdleWaitMs：
          // 无新帧时也要定期回来提交保底帧并认领停止。
          auto headlessPredicate = [&]() {
            return renderer->stopRequested || renderer->rebindRequested.load() ||
                   renderer->retrySurfaceId != 0 || renderer->releasePending ||
                   hasPendingTask();
          };
          if (tianguan::recordingActiveFor(renderer->sessionId.c_str())) {
            renderer->wake.wait_for(
                lock, std::chrono::milliseconds(kRecordingIdleWaitMs),
                headlessPredicate);
          } else {
            renderer->wake.wait(lock, headlessPredicate);
          }
        }
        if (renderer->stopRequested) break;
        resetDiagWindow();
        lock.unlock();
        submitLastFrameIdle();
        continue;
      }
      {
        std::unique_lock<std::mutex> lock(renderer->mutex);
        if (renderer->stopRequested) break;
        if (renderer->suspended) {
          {
            std::lock_guard<std::mutex> statsLock(renderer->statsMutex);
            renderer->stats.state = "suspended";
            renderer->stats.suspended = true;
          }
          // 隐藏窗口的有表面会话（VNC/RDP 也走这一支）原本无限期等待，不会定时空转。
          // detach（surfaceLost）、换绑请求、释放请求、待处理的控制命令都要能叫醒它——
          // 这条线程此刻就在等待里，走不到前面的无窗分支，谓词不成立就会永远睡下去。
          // 录制期间改为最多等 kRecordingIdleWaitMs：无新帧时也要定期回来提交保底帧并
          // 认领停止；无录制时保持原来的无限等待。
          // 醒来后一律回循环顶部处理（请求/命令随即被取走），所以不会空转。
          auto suspendedPredicate = [&]() {
            return renderer->stopRequested || !renderer->suspended ||
                   renderer->rebindRequested.load() || renderer->surfaceLost.load() ||
                   renderer->releasePending || hasPendingTask();
          };
          if (tianguan::recordingActiveFor(renderer->sessionId.c_str())) {
            renderer->wake.wait_for(
                lock, std::chrono::milliseconds(kRecordingIdleWaitMs),
                suspendedPredicate);
          } else {
            renderer->wake.wait(lock, suspendedPredicate);
          }
          if (renderer->stopRequested) break;
          if (renderer->suspended) {
            // 被换绑请求叫醒、但仍在 park：回顶部去换绑（GL 调用不能在这个锁里做）。
            resetDiagWindow();
            lock.unlock();
            submitLastFrameIdle();
            continue;
          }
          // The surface may have changed size while nobody swapped.
          geometryDirty = true;
          // The parked interval is not a content/flush problem: start a fresh
          // diagnostic window instead of reporting it as a huge flush gap.
          resetDiagWindow();
        }
      }
      // 准备绘制/swap 之前再确认一次（原子快照）：表面已丢失、或还有待换绑（例如 park
      // 期间页面重开）时，本轮绝不碰旧表面，回顶部去处理请求。
      if (renderer->surfaceLost.load() || renderer->rebindRequested.load()) continue;
      const SurfaceQuery surfaceQuery = querySurfaceSize();
      if (surfaceQuery == kSurfaceZeroSize) {
        // 窗口暂时没有有效尺寸（最小化、拖动、刚创建）：不是故障——不计失败、不转
        // 无窗、不 setFailure，只跳过本轮绘制，尺寸恢复后自然继续。
        surfaceQueryFailures = 0;
        ++skips;
        submitLastFrameIdle();
        publishStatsIfDue("running");
        std::this_thread::sleep_for(std::chrono::milliseconds(kIdlePollMs));
        continue;
      }
      if (surfaceQuery == kSurfaceQueryError) {
        // EGL 查询真的报错：只有这种才计入失败。
        // Never grab frames in that state: pixels taken from the delivery
        // layer could not be presented and would be lost. Surface events or
        // detach stop this loop; a persistent failure gives up on its own and
        // ArkTS re-attaches.
        ++skips;
        if (renderer->surfaceLost.load() || renderer->rebindRequested.load()) {
          // 窗口正在失效/换绑：这次查询失败是它的后果，不计入 kMaxSurfaceQueryFailures
          // （否则会在 detach 被处理之前先按失败退出、销毁仍然活着的源），回顶部处理。
          continue;
        }
        if (++surfaceQueryFailures >= kMaxSurfaceQueryFailures) {
          if (goHeadlessOnWindowError("eglQuerySurface")) {
            // 持源期间窗口坏掉：转无窗待命（线程、上下文、源都保留），无窗循环自动重试。
            surfaceQueryFailures = 0;
            continue;
          }
          setFailure("surface unusable (eglQuerySurface failed repeatedly)");
          break;
        }
        submitLastFrameIdle();
        publishStatsIfDue("running");
        std::this_thread::sleep_for(std::chrono::milliseconds(kIdlePollMs));
        continue;
      }
      surfaceQueryFailures = 0;
      // 零拷贝（Surface 模式）会话：画面来自 OH_NativeImage 的外部纹理，完全不
      // 读 BGRA 镜像（takeFrameStruct 一次都不调）。本分支与下面的 BGRA 路径互斥，
      // 原路径（VNC/RDP/Sunshine Buffer 回退）逐行未改。
      if (externalActive) {
        const int requestedWidth = renderer->sourceWidth.load();
        const int requestedHeight = renderer->sourceHeight.load();
        if (requestedWidth > 0 && requestedHeight > 0 &&
            (requestedWidth != texWidth || requestedHeight != texHeight)) {
          texWidth = requestedWidth;
          texHeight = requestedHeight;
          geometryDirty = true;
          char line[192];
          std::snprintf(line, sizeof(line), "session=%s surface source %dx%d",
                        renderer->sessionId.c_str(), texWidth, texHeight);
          LogLine(line);
        }
        const int requested = frameSignal->pendingFrames.exchange(0);
        if (requested > 0 && nativeImage != nullptr) {
          // 帧可用回调只增加待取帧数并唤醒；UpdateSurfaceImage / 查询矩阵 / 绘制
          // 都必须在这条线程（GL 上下文当前）做。平台队列是先进先出，每次调用只
          // 前进一帧，所以一次醒来把排队的帧全部取到最新、只绘制最后一帧——否则
          // 两次回调只消费一帧，旧帧一直留在平台队列里，显示滞后只增不减。
          const long long arrivedUs = frameSignal->lastFrameUs.load();
          int toTake = requested;
          if (toTake > kMaxDrainFramesPerWake) {
            toTake = kMaxDrainFramesPerWake;
            // 单轮上限之外的不丢：放回计数，下一次循环看到 pendingFrames != 0
            // 会立即继续排空。
            frameSignal->pendingFrames.fetch_add(requested - toTake);
          }
          int taken = 0;
          int32_t firstUpdateResult = 0;
          long long pickedUpUs = 0;
          for (int i = 0; i < toTake; ++i) {
            const int32_t updateResult = OH_NativeImage_UpdateSurfaceImage(nativeImage);
            if (updateResult != 0) {
              if (taken == 0) firstUpdateResult = updateResult;
              // 第一次就失败沿用原来的失败分支（限频日志、等待新流）；排空到没有
              // 更多缓冲之后的失败只表示取完了，静默结束循环。
              break;
            }
            // 时间戳属于「最近一次 UpdateSurfaceImage 设置的纹理」：更新成功后再
            // 读，才是刚取到这一帧自己的时间戳（真机核实是输入 PTS，µs）。
            const int64_t timestampUs = OH_NativeImage_GetTimestamp(nativeImage);
            if (taken > 0 && timestampUs == shownBufferTsUs) {
              // 平台没有前进（计数虚高，缓冲已被消费）：不是新帧，停止排空。
              break;
            }
            if (taken > 0) ++externalDrainedFrames;  // 上一帧被这一帧取代，不会上屏
            shownBufferTsUs = timestampUs;
            pickedUpUs = NowUs();
            ++taken;
          }
          if (taken > 0) {
            if (arrivedUs > 0 && pickedUpUs >= arrivedUs)
              externalLag.add(pickedUpUs - arrivedUs);
            const int32_t matrixResult =
                OH_NativeImage_GetTransformMatrixV2(nativeImage, externalTransform);
            bool matrixChanged = false;
            if (matrixResult != 0) {
              // 拿不到矩阵时退化为单位矩阵（不自己猜翻转），日志里会明确记一条。
              static const float kIdentityMatrix[16] = {
                  1.0f, 0.0f, 0.0f, 0.0f,
                  0.0f, 1.0f, 0.0f, 0.0f,
                  0.0f, 0.0f, 1.0f, 0.0f,
                  0.0f, 0.0f, 0.0f, 1.0f};
              std::memcpy(externalTransform, kIdentityMatrix, sizeof(externalTransform));
              loggedTransform = false;  // 下一帧仍拿不到就再记一次
            } else {
              matrixChanged = std::memcmp(externalTransform, lastLoggedTransform,
                                          sizeof(externalTransform)) != 0;
            }
            // 诊断（一次性 + 变化时）：矩阵语义是「裁剪区域 + 翻转/旋转」，来自
            // native_image.h 的 "transform matrix of the texture image by producer
            // transform type"。典型值应含 scaleY=-1 或平移 1（列主序）。
            const long long matrixNowMs = NowMs();
            if (!loggedTransform ||
                (matrixChanged && matrixNowMs - lastTransformLogMs >= 1000)) {
              loggedTransform = true;
              lastTransformLogMs = matrixNowMs;
              std::memcpy(lastLoggedTransform, externalTransform,
                          sizeof(lastLoggedTransform));
              char line[400];
              std::snprintf(
                  line, sizeof(line),
                  "session=%s texture transform: %.3f %.3f %.3f %.3f | %.3f %.3f "
                  "%.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f",
                  renderer->sessionId.c_str(), externalTransform[0],
                  externalTransform[1], externalTransform[2], externalTransform[3],
                  externalTransform[4], externalTransform[5], externalTransform[6],
                  externalTransform[7], externalTransform[8], externalTransform[9],
                  externalTransform[10], externalTransform[11], externalTransform[12],
                  externalTransform[13], externalTransform[14], externalTransform[15]);
              LogLine(line);
            }
            if (drawExternalAndSwap()) {
              geometryDirty = false;
              ++externalPerfSwaps;
              if (pickedUpUs != 0) externalPickupSwap.add(NowUs() - pickedUpUs);
              if (arrivedUs > 0 && NowUs() >= arrivedUs)
                externalFrameToSwap.add(NowUs() - arrivedUs);
              // 端到端：swap 已返回，用最近一帧的主机抓屏时刻算 captureToSwap。
              noteEndToEndLatency();
              // 显示帧年龄：swap 已返回，用最后一帧 buffer 的时间戳反查/解释。
              noteDisplayedFrameAge(shownBufferTsUs);
              const long long nowMs = NowMs();
              if (lastLumaProbeMs == 0 || nowMs - lastLumaProbeMs >= 500) {
                lastLumaProbeMs = nowMs;
                probeExternalLuma();
              }
              logExternalStatsIfDue();
            } else if (renderer->surfaceLost.load() ||
                       renderer->rebindRequested.load()) {
              // 失败是窗口失效/换绑引起的（计数已在 drawExternalAndSwap 里跳过）：不按
              // 失败退出，回循环顶部处理丢失/换绑，绝不提前销毁仍然活着的源。
              continue;
            } else if (swapFailures >= kMaxSwapFailures) {
              if (goHeadlessOnWindowError("eglSwapBuffers")) {
                swapFailures = 0;
                continue;
              }
              setFailure(EglErrorText("eglSwapBuffers (repeated)", lastEglError));
              break;
            }
          } else if (firstUpdateResult != 0 &&
                     (lastSurfaceFailLogMs == 0 ||
                      NowMs() - lastSurfaceFailLogMs >= 1000)) {
            lastSurfaceFailLogMs = NowMs();
            // 窗口失效（surface 被销毁后重建）时 UpdateSurfaceImage 会失败。限频
            // 记一条日志并继续按 4ms 轮询；真正恢复需要重新建立串流（见 render.h
            // 里对 renderReleaseExternalSource 的说明）。
            char line[224];
            std::snprintf(line, sizeof(line),
                          "session=%s UpdateSurfaceImage failed (%d); waiting for a new "
                          "stream to re-acquire the source",
                          renderer->sessionId.c_str(), firstUpdateResult);
            LogLine(line);
          }
          publishStatsIfDue("running");
        } else if (geometryDirty && presented && externalTexture != 0) {
          // 尺寸/布局变化或缩放平移：用已经解码好的外部纹理重画一次。
          if (drawExternalAndSwap()) {
            geometryDirty = false;
          } else if (renderer->surfaceLost.load() ||
                     renderer->rebindRequested.load()) {
            // 窗口失效/待换绑：不计入 swapFailures，回顶部处理丢失/换绑。
            continue;
          } else {
            if (swapFailures >= kMaxSwapFailures) {
              if (goHeadlessOnWindowError("eglSwapBuffers (static redraw)")) {
                swapFailures = 0;
                continue;
              }
              setFailure(EglErrorText("eglSwapBuffers (repeated)", lastEglError));
              break;
            }
            // 重画失败后不要紧循环：至少隔一个 idle 轮询周期再试。
            std::this_thread::sleep_for(std::chrono::milliseconds(kStaticRedrawRetryMs));
          }
          publishStatsIfDue("running");
        } else {
          submitLastFrameIdle();
          publishStatsIfDue("running");
          // 等帧：帧可用回调唤醒，4ms 兜底轮询（与 BGRA 路径的空闲节奏一致）。
          std::unique_lock<std::mutex> lock(renderer->mutex);
          renderer->wake.wait_for(lock, std::chrono::milliseconds(kIdlePollMs), [&]() {
            return renderer->stopRequested || renderer->suspended ||
                   frameSignal->pendingFrames.load() != 0 || hasPendingTask();
          });
        }
        continue;
      }
      // 本次轮询的取帧时刻（0 = 本轮没取到帧），pickupToSwap 的起点。
      long long pickupUs = 0;
      tianguan::FrameGrab grab;
      tianguan::FrameGrabTiming grabTiming;
      const tianguan::FrameGrabStatus status = tianguan::takeFrameStruct(
          renderer->sessionId, staging.empty() ? nullptr : staging.data(),
          staging.size(), afterVersion, forceFull, grab, &grabTiming);
      diagLockWaitSumUs += grabTiming.lockWaitUs;
      diagLockWaitN += 1;
      if (grabTiming.lockWaitUs > diagLockWaitMaxUs) diagLockWaitMaxUs = grabTiming.lockWaitUs;
      if (status == tianguan::FrameGrabDelivered) {
        diagCopySumUs += grabTiming.copyUs;
        diagCopyN += 1;
        if (grabTiming.copyUs > diagCopyMaxUs) diagCopyMaxUs = grabTiming.copyUs;
        // 帧延迟 1：镜像提交时刻（producer 打的 commitTimeUs）到本次取到帧。
        // 只有 Sunshine 提交路径会打这个时间戳，其它协议为 0，不计样本。
        pickupUs = NowUs();
        if (grab.commitTimeUs > 0 && pickupUs >= grab.commitTimeUs) {
          framePerfLag.add(pickupUs - grab.commitTimeUs);
        }
      }
      if (status == tianguan::FrameGrabInvalidSession) {
        // The session is gone (window closed / disconnect): stop cleanly.
        setFailure("session closed");
        break;
      }
      if (status == tianguan::FrameGrabTooSmall) {
        // Grow the staging buffer to the full mirror; the next grab is forced
        // full so the resized buffer starts from a complete frame.
        if (grab.fbWidth > 0 && grab.fbHeight > 0 &&
            grab.fbWidth <= 4096 && grab.fbHeight <= 4096) {
          staging.assign(static_cast<size_t>(grab.fbWidth) * grab.fbHeight * 4, 0);
        }
        forceFull = true;
        continue;
      }
      if (status != tianguan::FrameGrabDelivered) {
        // Nothing new to upload. Present only what is already in the texture:
        // a frame whose swap failed (presentPending) or a changed layout
        // (geometryDirty). Otherwise stay idle — no re-upload, no swap.
        ++skips;
        if ((presentPending || (geometryDirty && presented)) && texture != 0) {
          if (drawAndSwap()) {
            geometryDirty = false;
          } else if (renderer->surfaceLost.load() ||
                     renderer->rebindRequested.load()) {
            // 窗口失效造成的失败不计入：回顶部处理丢失/换绑。
            continue;
          } else if (swapFailures >= kMaxSwapFailures) {
            if (goHeadlessOnWindowError("eglSwapBuffers")) {
              swapFailures = 0;
              continue;
            }
            setFailure(EglErrorText("eglSwapBuffers (repeated)", lastEglError));
            break;
          }
        }
        submitLastFrameIdle();
        publishStatsIfDue("running");
        std::this_thread::sleep_for(std::chrono::milliseconds(kIdlePollMs));
        continue;
      }
      // Delivered. A partial region is only handed to us with a known
      // baseline, but the texture may not exist yet (first frame after the
      // ArkTS path ran, or after a renderer restart): demand a full frame.
      if (!grab.full && texture == 0) {
        forceFull = true;
        continue;
      }
      if (texture == 0 || (grab.full && (grab.w != texWidth || grab.h != texHeight))) {
        // First frame or remote resolution change: (re)allocate the texture
        // with the full mirror's geometry. texture == 0 implies grab.full (a
        // partial grab is refused above until the texture exists).
        if (texture == 0) glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, grab.w, grab.h, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        const GLenum allocError = glGetError();
        if (allocError != GL_NO_ERROR) {
          char buffer[192];
          std::snprintf(buffer, sizeof(buffer), "glTexImage2D failed (gl=0x%04x)",
                        static_cast<unsigned int>(allocError));
          setFailure(buffer);
          break;
        }
        texWidth = grab.w;
        texHeight = grab.h;
        geometryDirty = true;
      }
      // Upload what changed. staging rows are packed (w*4) exactly as
      // takeFrameStruct copies them, so no GL_UNPACK_ROW_LENGTH is needed.
      glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
      const long long uploadStartUs = NowUs();
      glTexSubImage2D(GL_TEXTURE_2D, 0, grab.x, grab.y, grab.w, grab.h, GL_RGBA,
                      GL_UNSIGNED_BYTE, staging.data());
      const GLenum uploadError = glGetError();
      const long long uploadUs = NowUs() - uploadStartUs;
      diagUploadSumUs += uploadUs;
      diagUploadN += 1;
      if (uploadUs > diagUploadMaxUs) diagUploadMaxUs = uploadUs;
      if (uploadError != GL_NO_ERROR) {
        char buffer[192];
        std::snprintf(buffer, sizeof(buffer), "glTexSubImage2D failed (gl=0x%04x)",
                      static_cast<unsigned int>(uploadError));
        setFailure(buffer);
        break;
      }
      ++uploads;
      if (grab.full) ++fullUploads;
      afterVersion = grab.version;
      forceFull = false;
      // The pixels are in the texture now; only the present can still fail,
      // and presentPending makes the idle path retry it without re-uploading.
      presentPending = true;
      if (drawAndSwap()) {
        geometryDirty = false;
        // 帧延迟 2：取到这一帧到 eglSwapBuffers 返回（拷贝/上传/绘制都在内）。
        if (pickupUs != 0) framePerfPickupToSwap.add(NowUs() - pickupUs);
        // 端到端延迟（Sunshine Buffer 回退路径）：swap 返回后用最近一帧算。
        noteEndToEndLatency();
      } else if (renderer->surfaceLost.load() || renderer->rebindRequested.load()) {
        // 窗口失效造成的失败不计入：回顶部处理丢失/换绑。
        continue;
      } else if (swapFailures >= kMaxSwapFailures) {
        if (goHeadlessOnWindowError("eglSwapBuffers")) {
          swapFailures = 0;
          continue;
        }
        setFailure(EglErrorText("eglSwapBuffers (repeated)", lastEglError));
        break;
      }

      const long long nowMs = NowMs();
      if (nowMs - lastLogMs >= 5000) {
        lastLogMs = nowMs;
        // 结算 5 秒帧延迟窗口并发布快照（render.h 的 RenderFramePerf）：
        // 后端 5 秒汇总行与 statusJson.perf 都读这份快照。
        const long long perfWindowUs = NowUs() - framePerfWindowStartUs;
        tianguan::RenderFramePerf framePerf;
        framePerf.windowMs =
            perfWindowUs > 0 ? static_cast<unsigned long long>(perfWindowUs / 1000) : 0;
        framePerf.outFps =
            perfWindowUs > 0
                ? static_cast<double>(framePerfSwaps) * 1000000.0 /
                      static_cast<double>(perfWindowUs)
                : 0.0;
        framePerf.lagAvgMs = framePerfLag.avgMs();
        framePerf.lagP95Ms = framePerfLag.p95Ms();
        framePerf.pickupToSwapAvgMs = framePerfPickupToSwap.avgMs();
        framePerf.pickupToSwapP95Ms = framePerfPickupToSwap.p95Ms();
        fillLatencyPerf(&framePerf);
        {
          std::lock_guard<std::mutex> lock(g_framePerfMutex);
          g_framePerf = framePerf;
        }
        framePerfLag.reset();
        framePerfPickupToSwap.reset();
        resetLatencyWindow();
        framePerfSwaps = 0;
        framePerfWindowStartUs = NowUs();
        char line[768];
        std::snprintf(line, sizeof(line),
                      "session=%s frames=%lld fps=%.1f uploads=%lld full=%lld skips=%lld "
                      "swapFail=%lld size=%dx%d tex=%dx%d ver=%d elapsed=%lldms "
                      "lag=%.1f/%.1fms pickupSwap=%.1f/%.1fms captureToSwap=%.1f/%.1fms "
                      "receiveToSwap=%.1f/%.1fms latencySrc=%s",
                      renderer->sessionId.c_str(), frames, fps, uploads, fullUploads, skips,
                      swapFailures, surfaceWidth, surfaceHeight, texWidth, texHeight,
                      afterVersion, nowMs - startedAt, framePerf.lagAvgMs,
                      framePerf.lagP95Ms, framePerf.pickupToSwapAvgMs,
                      framePerf.pickupToSwapP95Ms, framePerf.captureToSwapAvgMs,
                      framePerf.captureToSwapP95Ms, framePerf.receiveToSwapAvgMs,
                      framePerf.receiveToSwapP95Ms,
                      framePerf.latencySource == 1 ? "pts"
                      : (framePerf.latencySource == 2 ? "recv" : "none"));
        LogDebug(line);
      }
      publishStatsIfDue("running");
    }
  } while (false);

  // 退出路径的第一件事：先作废还没被领取的建源结果（关闭命令槽），**再**销毁 NativeImage。
  // 否则请求方可能在这两步之间从 taskWindow 领到一个「源已经随 NativeImage 一起销毁」的
  // 窗口。这里只清结果与命令槽；「线程已结束」（loopFinished）与 retiring 的「不再受理」
  // 在后面的 teardown 末尾/紧接着的块里分别发布——release 的完成信号不能因为这个提前
  // 放行（见 renderReleaseExternalSource 的等待条件）。
  {
    std::lock_guard<std::mutex> lock(renderer->taskMutex);
    renderer->taskFinished = false;
    renderer->taskOk = false;
    renderer->taskDoneId = 0;
    renderer->taskTextureId = 0;
    renderer->taskWindow = nullptr;
    renderer->taskKind = 0;
    renderer->taskPending.store(0);
    renderer->taskTaken = false;
    renderer->taskResultPending = false;
  }
  renderer->taskDone.notify_all();

  // 退出决策已经做出（任何 break 都会走到这里）：先放掉「持有零拷贝源」的所有权，让
  // attach 的换绑条件尽早失效——新的 attach 因此不会把请求投给一条正在销毁
  // NativeImage 的线程，而是走原来的「新建渲染器」路径。还有没被处理的换绑请求就按
  // 「线程退出未处理」（result 2）回报，别让 attach 白等到 200ms 超时。
  {
    std::lock_guard<std::mutex> lock(renderer->mutex);
    renderer->externalOwned = false;
    // retiring：attach 的换绑条件立即失效（不再接受新的换绑/建源）。
    renderer->retiring = true;
    if (renderer->rebindRequested.load() ||
        renderer->pendingSeq > renderer->rebindDoneSeq) {
      renderer->rebindRequested.store(false);
      renderer->rebindDoneSeq = renderer->pendingSeq;
      renderer->rebindDoneResult = 2;
    }
    renderer->wake.notify_all();
  }
  // 叫醒还在等建源结果的请求方：retiring 已置位、结果已作废，它们只会拿到失败。
  renderer->taskDone.notify_all();

  // 零拷贝源的收尾：先让帧可用回调失效（late callback 只碰 shared_ptr 信号），
  // 再销毁 NativeImage 与 OES 纹理。仍在本线程、GL 上下文尚未销毁之前。
  {
    std::lock_guard<std::mutex> lock(frameSignal->mutex);
    frameSignal->alive = false;
    frameSignal->owner.reset();
    frameSignal->pendingFrames.store(0);
  }
  if (nativeImage != nullptr) {
    OH_NativeImage_UnsetOnFrameAvailableListener(nativeImage);
    OH_NativeImage_Destroy(&nativeImage);
  }
  if (lumaFbo != 0) glDeleteFramebuffers(1, &lumaFbo);
  if (lumaRenderbuffer != 0) glDeleteRenderbuffers(1, &lumaRenderbuffer);
  if (externalTexture != 0) glDeleteTextures(1, &externalTexture);
  if (externalVertexBuffer != 0) glDeleteBuffers(1, &externalVertexBuffer);
  if (externalProgram != 0) glDeleteProgram(externalProgram);
  externalActive = false;
  renderer->externalSourceActive.store(false);
  // 源已经销毁：若退出时还有 releasePending，在这里清掉并唤醒——等待中的
  // renderReleaseExternalSource 才会正确返回，而不是等到 2s 超时。退出也把所有已有
  // 代次（上面的销毁已经覆盖了这一代）的释放请求视为完成。
  {
    std::lock_guard<std::mutex> lock(renderer->mutex);
    renderer->externalOwned = false;
    renderer->releasePending = false;
    // 线程要退出了：还没提交的换绑请求不再存在（attach 靠 loopFinished 判定线程已走）。
    renderer->inFlightSurfaceId = 0;
    renderer->inFlightSeq = 0;
    renderer->inFlightIsRetry = false;
    renderer->inFlightCancelledSeq = 0;
    renderer->boundReportedLost = false;
    if (renderer->releaseDoneGen < renderer->sourceGen) {
      renderer->releaseDoneGen = renderer->sourceGen;
    }
  }
  renderer->wake.notify_all();
  // 也叫醒可能在 renderReleaseExternalSource 里等「线程结束 / 本代释放完成」的调用方。
  renderer->wake.notify_all();

  // Tear everything this thread created down, in reverse order. GL objects
  // first (the context is still current), then its EGL surface and context,
  // then the native window. The shared display is intentionally NOT
  // terminated: other renderers (and the spike) keep using it.
  if (texture != 0) glDeleteTextures(1, &texture);
  if (vertexBuffer != 0) glDeleteBuffers(1, &vertexBuffer);
  if (program != 0) glDeleteProgram(program);
  if (display != EGL_NO_DISPLAY) {
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (eglSurface != EGL_NO_SURFACE && eglSurface != pbufferSurface) {
      eglDestroySurface(display, eglSurface);
    }
    // 无窗待命用的离屏表面也一并销毁（它可能已经是 eglSurface，别重复销毁）。
    if (pbufferSurface != EGL_NO_SURFACE &&
        eglDestroySurface(display, pbufferSurface) != EGL_TRUE) {
      char buffer[224];
      std::snprintf(buffer, sizeof(buffer),
                    "session=%s eglDestroySurface (pbuffer) failed (egl=0x%04x)",
                    renderer->sessionId.c_str(),
                    static_cast<unsigned int>(eglGetError()));
      LogLine(buffer);
    }
    if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
  }
  if (window != nullptr) OH_NativeWindow_DestroyNativeWindow(window);

  // 到这里 NativeImage、GL/EGL 资源与 native window 都已销毁，才宣告「线程已结束」。
  // 释放等待方（renderReleaseExternalSource）的 loopFinished 快速出口因此在源清理完成
  // 之后才成立；建源等待方早已被前面的结果作废 + retiring 取消领取。
  {
    std::lock_guard<std::mutex> lock(renderer->taskMutex);
    renderer->loopFinished.store(true);
  }
  renderer->taskDone.notify_all();
  renderer->wake.notify_all();

  {
    std::lock_guard<std::mutex> lock(renderer->statsMutex);
    renderer->stats.state = failure.empty() ? "stopped" : "failed";
    renderer->stats.error = failure;
    renderer->stats.frames = frames;
    renderer->stats.swapFailures = swapFailures;
    renderer->stats.uploads = uploads;
    renderer->stats.fullUploads = fullUploads;
    renderer->stats.skips = skips;
    renderer->stats.fps = fps;
    renderer->stats.width = surfaceWidth;
    renderer->stats.height = surfaceHeight;
    renderer->stats.texWidth = texWidth;
    renderer->stats.texHeight = texHeight;
    renderer->stats.frameVersion = afterVersion;
    renderer->stats.elapsedMs = NowMs() - startedAt;
    renderer->stats.lastEglError = static_cast<int>(lastEglError);
    renderer->stats.suspended = false;
  }
  char line[384];
  std::snprintf(line, sizeof(line),
                "session=%s render thread stopped: state=%s frames=%lld uploads=%lld "
                "skips=%lld elapsed=%lldms surface=%s",
                renderer->sessionId.c_str(), failure.empty() ? "stopped" : "failed",
                frames, uploads, skips, NowMs() - startedAt, surfaceIdText.c_str());
  LogLine(line);

  // 自行退出后的回收：把本线程的 std::thread 句柄取走并 detach——Renderer 可能在任意
  // 线程被销毁，而 joinable 的线程对象会让析构直接 std::terminate。attach 在起线程之后
  // 才回填 renderer->thread，两者都在 renderer->mutex 下：它先回填则由这里取走；这里先
  // 跑（句柄还没回填）则置 threadReclaimDone，让 attach 回填后自行 detach。
  {
    std::thread self;
    {
      std::lock_guard<std::mutex> lock(renderer->mutex);
      renderer->threadReclaimDone = true;
      self = std::move(renderer->thread);
    }
    if (self.joinable()) self.detach();
  }
  // 注册表：干净退出（detach / 替换 / 源释放）时把仍指向本实例的条目摘掉。**失败**退出
  // 不摘：ArkTS 的重连逻辑要能继续从 renderStats 读到 state=failed（VNC/RDP 同样依赖
  // 它）；那条条目会在下一次 attach 的「替换」或 detach 时回收，此时线程对象已经不是
  // joinable，析构安全。
  if (failure.empty()) {
    std::lock_guard<std::mutex> lock(g_registryMutex);
    const auto found = g_renderers.find(renderer->sessionId);
    if (found != g_renderers.end() && found->second.get() == renderer.get()) {
      g_renderers.erase(found);
    }
  }
}

}  // namespace

void* tianguan::SharedEGLDisplay() {
  return AcquireSharedDisplay();
}

// 最近一个有帧的 5 秒窗口的帧延迟快照（见 render.h）。读的是算好的值，锁只保护
// 一个 40 字节的结构；没有渲染器时全 0（windowMs == 0）。
tianguan::RenderFramePerf tianguan::renderFramePerf() {
  std::lock_guard<std::mutex> lock(g_framePerfMutex);
  return g_framePerf;
}

namespace tianguan {

std::string attachRenderSurface(const std::string& sessionId, const std::string& surfaceId,
                                bool startSuspended) {
  if (sessionId.empty()) return "ERROR:INVALID_SESSION";
  uint64_t parsed = 0;
  if (surfaceId.empty() || surfaceId.size() > 32) return "ERROR:INVALID_SURFACE_ID";
  for (size_t i = 0; i < surfaceId.size(); ++i) {
    if (surfaceId[i] < '0' || surfaceId[i] > '9') return "ERROR:INVALID_SURFACE_ID";
  }
  parsed = std::strtoull(surfaceId.c_str(), nullptr, 10);
  if (parsed == 0) return "ERROR:INVALID_SURFACE_ID";

  // 本会话的渲染线程已经持有一个活着的零拷贝源（Surface 模式）：表面只是换了个实例
  // 而已，绝不销毁线程、也不新建线程，只把新 surfaceId 交给原线程换绑——同一线程、
  // 同一 EGL 上下文，解码器绑定的 NativeImage 生产者窗口因此不变。其它情况（VNC/RDP、
  // Buffer 回退、还没建源、线程已结束或已请求停止）继续走下面的「替换 + 新建」。
  std::shared_ptr<Renderer> previous;  // 替换路径下要异步回收的旧实例（已预留停止）
  {
    std::shared_ptr<Renderer> existing;
    {
      std::lock_guard<std::mutex> lock(g_registryMutex);
      const auto found = g_renderers.find(sessionId);
      if (found != g_renderers.end()) existing = found->second;
    }
    if (existing) {
      // 判定与置位都在 existing->mutex 的同一个临界区里：换绑 / 幂等 / 替换三选一。
      enum AttachDecision { kRebind, kSurfaceAlreadyBound, kSurfaceAlreadyPending, kReplace };
      AttachDecision decision = kReplace;
      uint64_t mySeq = 0;
      {
        std::lock_guard<std::mutex> lock(existing->mutex);
        if (!existing->stopRequested && !existing->loopFinished.load() &&
            existing->externalOwned && !existing->retiring) {
          // 期望的 park 状态在请求到达时就写进去：之后到达的 resume/detach 按到达顺序
          // 覆盖它；换绑完成时不再改写 suspended，所以不会把更新的意图抹掉。
          existing->suspended = startSuspended;
          if (!existing->surfaceLost.load() && existing->boundSurfaceId == parsed) {
            // 同一个仍然绑定着的窗口：幂等，不重建 EGL 面。
            decision = kSurfaceAlreadyBound;
          } else if (existing->retrySurfaceId == parsed) {
            // 同一个目标已经在途 / 正在无窗自动重试：不登记新代次，只更新挂起状态。
            decision = kSurfaceAlreadyPending;
          } else {
            existing->pendingSurfaceId = parsed;
            // 无窗自动重试的目标：换绑失败后无窗循环会拿它自己再试，不用等下一次 attach。
            existing->retrySurfaceId = parsed;
            mySeq = ++existing->rebindSeq;
            existing->pendingSeq = mySeq;
            existing->rebindRequested.store(true);
            decision = kRebind;
          }
        } else {
          // 替换：在判「没有活着的源 / 已停止 / 正在退出」的同一个临界区里预留停止。
          // 建源检查点与它同锁（谁先拿到锁谁定局），因此不会出现「判无源 → 停线程 →
          // 建源中途发布 producer → 随即销毁」。
          existing->stopRequested = true;
          previous = existing;
        }
        existing->wake.notify_all();
      }
      if (decision == kSurfaceAlreadyBound || decision == kSurfaceAlreadyPending) {
        // 幂等：只同步 suspended（state / error / surfaceId 归渲染线程独占发布，
        // surfaceId 由它在实际绑定提交后写）。
        {
          std::lock_guard<std::mutex> lock(existing->statsMutex);
          if (existing->stats.state != "failed") {
            existing->stats.suspended = startSuspended;
          }
        }
        char line[224];
        std::snprintf(line, sizeof(line), "session=%s attach surface=%s suspended=%d (%s)",
                      sessionId.c_str(), surfaceId.c_str(), startSuspended ? 1 : 0,
                      decision == kSurfaceAlreadyBound ? "surface already bound"
                                                       : "surface already pending");
        LogLine(line);
        return "OK:ATTACHED";
      }
      if (decision == kRebind) {
        // 握手：等渲染线程提交到指定代次，或发现线程已经不在。最多 200ms、每 5ms 一次。
        enum RebindWait { kRebindReported, kRebindThreadGone, kRebindTimedOut };
        auto awaitRebind = [&](uint64_t seq, int& resultOut) -> RebindWait {
          const auto deadline =
              std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
          while (true) {
            {
              std::lock_guard<std::mutex> lock(existing->mutex);
              if (existing->rebindDoneSeq >= seq) {
                resultOut = existing->rebindDoneResult;
                return kRebindReported;
              }
              if (existing->stopRequested || existing->loopFinished.load() ||
                  !existing->externalOwned || existing->retiring) {
                return kRebindThreadGone;
              }
            }
            if (std::chrono::steady_clock::now() >= deadline) return kRebindTimedOut;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
          }
        };
        int result = -1;
        RebindWait wait = awaitRebind(mySeq, result);
        bool gone = wait == kRebindThreadGone || (wait == kRebindReported && result == 2);
        // G2：握手判定「线程已不在/无源」后不盲目停线程——在**预留停止的同一次加锁**里
        // 按当时的状态重新仲裁：若它又有了活源（解码重启与换面交错），就转成一个新的
        // 换绑请求；否则在同一临界区里置 stopRequested。最多重仲裁 2 次。
        bool stoppedByArbitration = false;
        bool leftPending = false;
        for (int round = 0; gone && round < 2; ++round) {
          bool rearbitrated = false;
          uint64_t seq2 = 0;
          {
            std::lock_guard<std::mutex> lock(existing->mutex);
            if (!existing->stopRequested && !existing->loopFinished.load() &&
                existing->externalOwned && !existing->retiring) {
              existing->suspended = startSuspended;
              existing->pendingSurfaceId = parsed;
              existing->retrySurfaceId = parsed;
              seq2 = ++existing->rebindSeq;
              existing->pendingSeq = seq2;
              existing->rebindRequested.store(true);
              rearbitrated = true;
            } else {
              // 这条线程确实不再服务：撤掉未取走的请求并预留停止（同一临界区）。
              existing->rebindRequested.store(false);
              existing->stopRequested = true;
              stoppedByArbitration = true;
            }
            existing->wake.notify_all();
          }
          if (!rearbitrated) break;
          result = -1;
          wait = awaitRebind(seq2, result);
          gone = wait == kRebindThreadGone || (wait == kRebindReported && result == 2);
        }
        if (gone && !stoppedByArbitration) {
          // 重仲裁次数用尽仍「已不在」：最后一次同样在**同一个临界区**里「判定 + 置位」，
          // 不得先判定、放锁、稍后再置 stop。
          {
            std::lock_guard<std::mutex> lock(existing->mutex);
            if (!existing->stopRequested && !existing->loopFinished.load() &&
                existing->externalOwned && !existing->retiring) {
              // 它又活了：绝不杀活源。登记最后一次换绑并把它当作 pending 返回，交给
              // 无窗自动重试/下一次事件收尾。
              existing->suspended = startSuspended;
              existing->pendingSurfaceId = parsed;
              existing->retrySurfaceId = parsed;
              existing->pendingSeq = ++existing->rebindSeq;
              existing->rebindRequested.store(true);
              leftPending = true;
            } else {
              existing->rebindRequested.store(false);
              existing->stopRequested = true;
              stoppedByArbitration = true;
            }
            existing->wake.notify_all();
          }
        }
        if (gone && leftPending) {
          char line[224];
          std::snprintf(line, sizeof(line), "session=%s attach surface=%s: rebind pending",
                        sessionId.c_str(), surfaceId.c_str());
          LogLine(line);
          return "OK:ATTACHED";
        }
        if (gone) {
          previous = existing;
          char line[224];
          std::snprintf(line, sizeof(line),
                        "session=%s attach surface=%s: live renderer gone; starting a new one",
                        sessionId.c_str(), surfaceId.c_str());
          LogLine(line);
        } else if (wait == kRebindTimedOut) {
          char line[224];
          std::snprintf(line, sizeof(line), "session=%s attach surface=%s: rebind pending",
                        sessionId.c_str(), surfaceId.c_str());
          LogLine(line);
          return "OK:ATTACHED";
        } else {
          // state / error / surfaceId 都由渲染线程独占发布：这里只在「换绑成功且未处于
          // failed」时同步 suspended，绝不把已发布的 failed 改回去，也不预写 surfaceId
          // （实际绑定的值由渲染线程在提交成功后写回）。
          if (result == 0) {
            std::lock_guard<std::mutex> lock(existing->statsMutex);
            if (existing->stats.state != "failed") {
              existing->stats.suspended = startSuspended;
            }
          }
          char line[224];
          if (result != 0) {
            std::snprintf(line, sizeof(line),
                          "session=%s attach surface=%s: rebind failed on the render thread; "
                          "renderer stays headless",
                          sessionId.c_str(), surfaceId.c_str());
          } else {
            std::snprintf(line, sizeof(line),
                          "session=%s attach surface=%s suspended=%d (rebinding live renderer)",
                          sessionId.c_str(), surfaceId.c_str(), startSuspended ? 1 : 0);
          }
          LogLine(line);
          return "OK:ATTACHED";
        }
      }
    }
  }

  std::shared_ptr<Renderer> renderer(new Renderer(sessionId, startSuspended));
  // The frame-available callback reaches the renderer through this weak_ptr, so
  // a callback that races with renderer teardown cannot resurrect or touch a
  // freed object.
  renderer->frameSignal->owner = renderer;
  {
    std::lock_guard<std::mutex> lock(renderer->statsMutex);
    renderer->stats.state = "starting";
    renderer->stats.surfaceId = surfaceId;
    renderer->stats.suspended = startSuspended;
  }
  // Spawn the thread BEFORE publishing the renderer, so a concurrent detach
  // can always see (and hand off) a fully constructed thread. 回填句柄走 renderer->mutex：
  // 渲染线程自行退出时会取走它并 detach（见 RenderLoop 末尾），两条路都在同一把锁下。
  try {
    std::thread started(RenderLoop, renderer, parsed, surfaceId);
    std::lock_guard<std::mutex> lock(renderer->mutex);
    renderer->thread = std::move(started);
    if (renderer->threadReclaimDone && renderer->thread.joinable()) {
      // 线程已经跑完回收（拿到锁时句柄还没回填）：由这里接管 detach，保证 Renderer
      // 析构时线程对象不是 joinable。
      renderer->thread.detach();
    }
  } catch (const std::exception& error) {
    std::lock_guard<std::mutex> lock(renderer->statsMutex);
    renderer->stats.state = "failed";
    renderer->stats.error = std::string("std::thread: ") + error.what();
    return "ERROR:THREAD_START";
  }
  // Replace any previous renderer for this session (a dead one from a failed
  // surface, or a live one when the surface was recreated in one step).
  {
    std::lock_guard<std::mutex> lock(g_registryMutex);
    const auto found = g_renderers.find(sessionId);
    if (found != g_renderers.end()) g_renderers.erase(found);
    g_renderers[sessionId] = renderer;
  }
  // previous（若有）的停止请求已经在判「没有活着的源」的临界区里预留好了，这里只做
  // 异步回收：摘表在上面完成，join 交给 reaper，调用方不等。
  if (previous) ReapRendererAsync(previous, "replaced by new attach");
  char line[192];
  std::snprintf(line, sizeof(line), "session=%s attach surface=%s suspended=%d",
                sessionId.c_str(), surfaceId.c_str(), startSuspended ? 1 : 0);
  LogLine(line);
  return "OK:ATTACHED";
}

std::string detachRenderSurface(const std::string& sessionId, uint64_t surfaceId,
                                const char* reason) {
  std::shared_ptr<Renderer> renderer;
  {
    std::lock_guard<std::mutex> lock(g_registryMutex);
    const auto found = g_renderers.find(sessionId);
    if (found == g_renderers.end()) return "OK:NOT_ATTACHED";
    renderer = found->second;
  }
  // 表面销毁按「完整目标集合」裁决，全部在 renderer->mutex 里完成：
  //   待绑请求（rebindRequested && pendingSurfaceId == X）→ 在途换绑（inFlightSurfaceId == X）
  //   → 重试目标（retrySurfaceId == X）→ 已绑定（boundSurfaceId == X）。
  // X 命中任一 = 真实销毁：撤掉指向 X 的待绑/在途请求（回执失败，结束 attach 握手）、
  // 清掉等于 X 的重试目标、++lostSeq（让在途提交无法清除 surfaceLost）。随后：
  //   - X 是当前绑定且线程持源 → 无窗待命（线程/EGL 上下文/零拷贝源都保留）；
  //   - X 是当前绑定但不持源 → 原有「置 stop + 异步回收」；
  //   - X 只是待绑/在途/重试目标 → 只撤请求，不动当前绑定（无窗待命中的线程本来
  //     就处于 surfaceLost，++lostSeq 保证在途提交清不掉它，也不会再重试 X）。
  // X 不命中任何目标：当前绑着别的表面（或还有别的目标）→ 迟到的旧窗口通知，忽略
  // （不停线程、不摘表）；当前无窗且没有任何目标 → 线程尚未绑定 / 无窗空等，按旧行为
  // 处理（保守）。surfaceId == 0：不核对身份，按引入身份核对之前的旧行为处理。
  bool headless = false;
  bool stopped = false;
  bool ignored = false;
  bool cancelledRequest = false;
  bool superseded = false;
  uint64_t boundSnapshot = 0;
  {
    // 判定与置位在同一个 renderer->mutex 临界区里完成：
    //   - 线程活着且还持有一个活着的零拷贝源 → 只标记无窗待命；
    //   - 否则就在这个临界区里预留停止（置 stopRequested）：建源检查点与它同锁，所以
    //     不会出现「判无源 → 停线程 → 建源中途发布 producer → 随即销毁」。
    std::lock_guard<std::mutex> lock(renderer->mutex);
    const bool identityKnown = surfaceId != 0;
    const bool alive = !renderer->stopRequested && !renderer->loopFinished.load();
    boundSnapshot = renderer->boundSurfaceId;
    bool pendingMatch = false;
    bool inFlightMatch = false;
    bool retryMatch = false;
    bool boundMatch = false;
    bool hasOtherTarget = false;
    if (identityKnown) {
      pendingMatch =
          renderer->rebindRequested.load() && renderer->pendingSurfaceId == surfaceId;
      inFlightMatch = renderer->inFlightSurfaceId == surfaceId;
      retryMatch = renderer->retrySurfaceId == surfaceId;
      boundMatch = renderer->boundSurfaceId == surfaceId;
      hasOtherTarget = (renderer->rebindRequested.load() && !pendingMatch) ||
                       (renderer->inFlightSurfaceId != 0 && !inFlightMatch) ||
                       (renderer->retrySurfaceId != 0 && !retryMatch);
      if (!pendingMatch && !inFlightMatch && !retryMatch && !boundMatch) {
        // 不命中任何目标：只有线程还活着、并且已经绑着别的活表面（或还有别的目标在
        // 等）时才能判定为迟到的旧窗口通知。线程已经不在时没有需要保护的活绑定，按
        // 旧逻辑清理；当前无窗且没有任何目标时（线程刚起、还没绑上 X，或线程已无窗
        // 空等）无法证明这条通知是旧的，也按旧行为处理。
        if (alive && (renderer->boundSurfaceId != 0 || hasOtherTarget)) {
          ignored = true;
        } else {
          boundMatch = true;  // 「线程此刻无窗」：把它当作当前目标
        }
      }
    } else {
      // 0 = 不做身份核对：把「当前绑定/无窗」当作目标，并撤销所有待绑/在途/重试请求。
      boundMatch = true;
    }
    if (!ignored) {
      // X 可能同时是待绑/在途/重试目标（同目标重复 attach）：一并撤掉，回执失败让
      // 还在 awaitRebind 的 attach 立刻结束握手（它每 5ms 轮询这两个字段）。
      uint64_t ackSeq = 0;
      if (!identityKnown || pendingMatch) {
        if (renderer->rebindRequested.load()) {
          renderer->rebindRequested.store(false);
          cancelledRequest = true;
          if (renderer->pendingSeq > ackSeq) ackSeq = renderer->pendingSeq;
        }
      }
      if (!identityKnown || inFlightMatch) {
        if (renderer->inFlightSurfaceId != 0) {
          cancelledRequest = true;
          const bool retryRequest = renderer->inFlightIsRetry;
          // 记下被撤销的代次：如果这次 EGL 绑定已经/正在成功，bindSurface 的提交裁决
          // 会看到它而拒绝发布（否则会对已销毁的目标呈现）。
          renderer->inFlightCancelledSeq = renderer->inFlightSeq;
          // 自动重试没有 attach 握手在等，不能拿它的代次去推进 rebindDoneSeq。
          if (!retryRequest && renderer->inFlightSeq > ackSeq) {
            ackSeq = renderer->inFlightSeq;
          }
          renderer->inFlightSurfaceId = 0;
          renderer->inFlightSeq = 0;
          renderer->inFlightIsRetry = false;
        }
      }
      if (!identityKnown || retryMatch) {
        if (renderer->retrySurfaceId != 0) {
          renderer->retrySurfaceId = 0;
          cancelledRequest = true;
        }
      }
      if (ackSeq > renderer->rebindDoneSeq) {
        renderer->rebindDoneSeq = ackSeq;
        renderer->rebindDoneResult = 1;
      }
      // 已被更新的目标取代的旧绑定：线程马上要换绑到新表面，此时标记丢失 + ++lostSeq
      // 会把新提交也一起废掉（surfaceLost 保留 → 新窗口黑屏）。这种情况只撤与 X 相关
      // 的请求，其它一概不动；但把「绑定已销毁」记账下来——如果那个取代目标随后也
      // 销毁/被撤销，就必须结算成无窗，不能继续把已销毁的旧面当活面呈现。
      superseded = alive && identityKnown && boundMatch && hasOtherTarget;
      if (superseded) {
        renderer->boundReportedLost = true;
      } else {
        // lostSeq 只在「当前绑定」或「在途目标」真的被销毁时推进：它唯一的用途是让
        // 在途提交不清 surfaceLost。仅撤销一个待绑/重试目标并不会让已绑定或即将绑定
        // 的窗口失效——推进它会让随后成功提交的 B 永远保留 surfaceLost（黑屏）。
        if (boundMatch || inFlightMatch) ++renderer->lostSeq;
        if (boundMatch) {
          // 真实销毁当前绑定：之前的「被取代」记账到此结算。
          renderer->boundReportedLost = false;
          if (alive && renderer->externalOwned) {
            renderer->boundSurfaceId = 0;
            renderer->surfaceLost.store(true);
            headless = true;
          } else {
            renderer->stopRequested = true;
            stopped = true;
          }
        } else if (cancelledRequest && renderer->boundReportedLost) {
          // 之前的 detach 已报告「原绑定面被销毁」，当时它正被这条指向别的表面的目标
          // 取代；现在那个取代目标也销毁/被撤销，原绑定无法恢复 → 结算：持源转无窗，
          // 无源置 stop + 回收。否则线程会把已销毁的旧面当活面继续呈现。
          renderer->boundReportedLost = false;
          if (alive && renderer->externalOwned) {
            renderer->boundSurfaceId = 0;
            renderer->surfaceLost.store(true);
            headless = true;
          } else {
            renderer->stopRequested = true;
            stopped = true;
          }
        } else if (!alive) {
          // 线程已经不在（已请求停止/已退出）：没有需要保护的活绑定，按旧逻辑清理，
          // 不让注册表里的死条目留到会话结束。
          renderer->stopRequested = true;
          stopped = true;
        }
        // 其余情况（X 只是待绑/在途/重试目标，线程还活着、旧绑定没有被报告销毁）：
        // 只撤请求，当前绑定不动。无窗待命中的线程已处于 surfaceLost，在途提交被
        // ++lostSeq / inFlightCancelledSeq 挡住、不会发布到销毁的目标上。
      }
    }
    // 置位与 notify 在同一把锁下（park / 无窗等待用的就是这把锁）。
    renderer->wake.notify_all();
  }
  const std::string surfaceText = std::to_string(surfaceId);
  const std::string boundText = std::to_string(boundSnapshot);
  if (ignored) {
    // 只写日志，不动 surfaceLost / 线程 / 注册表：新窗口继续用当前绑定呈现。
    char line[256];
    std::snprintf(line, sizeof(line), "session=%s detach surface=%s ignored (bound=%s)",
                  sessionId.c_str(), surfaceText.c_str(), boundText.c_str());
    LogLine(line);
    return "OK:IGNORED";
  }
  if (superseded) {
    char line[288];
    std::snprintf(line, sizeof(line),
                  "session=%s detach surface=%s: current binding superseded by a newer "
                  "target, binding left untouched (bound=%s)",
                  sessionId.c_str(), surfaceText.c_str(), boundText.c_str());
    LogLine(line);
    return "OK:DETACHED";
  }
  if (cancelledRequest && !headless && !stopped) {
    char line[256];
    std::snprintf(line, sizeof(line),
                  "session=%s detach surface=%s: rebind/retry target cancelled (bound=%s)",
                  sessionId.c_str(), surfaceText.c_str(), boundText.c_str());
    LogLine(line);
    return "OK:DETACHED";
  }
  if (headless) {
    char line[288];
    std::snprintf(line, sizeof(line),
                  "session=%s detach surface: renderer stays alive headless (reason=%s)",
                  sessionId.c_str(), reason != nullptr ? reason : "detach");
    LogLine(line);
    return "OK:DETACHED";
  }
  {
    std::lock_guard<std::mutex> lock(g_registryMutex);
    const auto found = g_renderers.find(sessionId);
    if (found != g_renderers.end() && found->second.get() == renderer.get()) {
      g_renderers.erase(found);
    }
  }
  // Joining happens on a reaper thread; this call returns immediately so UI
  // callbacks (surface destroyed, page teardown) never wait on the driver.
  ReapRendererAsync(renderer, reason != nullptr ? reason : "detach");
  return "OK:DETACHED";
}

std::string renderStats(const std::string& sessionId) {
  std::shared_ptr<Renderer> renderer;
  {
    std::lock_guard<std::mutex> lock(g_registryMutex);
    const auto found = g_renderers.find(sessionId);
    if (found == g_renderers.end()) return "ERROR:NO_RENDERER";
    renderer = found->second;
  }
  RenderStats snapshot;
  {
    // statsMutex first, then the control mutex — the same order everywhere.
    std::lock_guard<std::mutex> lock(renderer->statsMutex);
    snapshot = renderer->stats;
  }
  {
    std::lock_guard<std::mutex> lock(renderer->mutex);
    snapshot.suspended = renderer->suspended;
  }
  char buffer[1536];
  std::snprintf(
      buffer, sizeof(buffer),
      "{\"state\":\"%s\",\"surfaceId\":\"%s\",\"error\":\"%s\",\"frames\":%lld,"
      "\"swapFailures\":%lld,\"uploads\":%lld,\"fullUploads\":%lld,\"skips\":%lld,"
      "\"fps\":%.1f,\"width\":%d,\"height\":%d,\"texWidth\":%d,\"texHeight\":%d,"
      "\"frameVersion\":%d,\"elapsedMs\":%lld,\"lastEglError\":%d,\"suspended\":%s,"
      "\"contentLeft\":%d,\"contentTop\":%d,\"contentScale\":%.6f,"
      "\"contentScaleY\":%.6f,\"contentW\":%d,\"contentH\":%d,"
      "\"zoom\":%.4f,\"panX\":%.3f,\"panY\":%.3f,\"maxZoom\":%.1f}",
      JsonEscape(snapshot.state).c_str(), JsonEscape(snapshot.surfaceId).c_str(),
      JsonEscape(snapshot.error).c_str(), snapshot.frames, snapshot.swapFailures,
      snapshot.uploads, snapshot.fullUploads, snapshot.skips, snapshot.fps,
      snapshot.width, snapshot.height, snapshot.texWidth, snapshot.texHeight,
      snapshot.frameVersion, snapshot.elapsedMs, snapshot.lastEglError,
      snapshot.suspended ? "true" : "false", snapshot.contentLeft, snapshot.contentTop,
      snapshot.contentScale, snapshot.contentScaleY, snapshot.contentW, snapshot.contentH,
      snapshot.zoom, snapshot.panX, snapshot.panY, kMaxViewZoom);
  return std::string(buffer);
}

std::string setViewTransform(const std::string& sessionId, double zoom, double panX,
                             double panY) {
  std::shared_ptr<Renderer> renderer;
  {
    std::lock_guard<std::mutex> lock(g_registryMutex);
    const auto found = g_renderers.find(sessionId);
    if (found == g_renderers.end()) return "ERROR:NO_RENDERER";
    renderer = found->second;
  }
  // Zoom is clamped here (contract: [1, kMaxViewZoom]); pan is stored as
  // requested and clamped against the live surface size while drawing, so a
  // rotation/resize automatically re-clamps it instead of leaving a gap.
  const double clampedZoom = ClampViewZoom(zoom);
  const double safePanX = std::isfinite(panX) ? panX : 0.0;
  const double safePanY = std::isfinite(panY) ? panY : 0.0;
  {
    std::lock_guard<std::mutex> lock(renderer->viewMutex);
    renderer->viewZoom = clampedZoom;
    renderer->viewPanX = safePanX;
    renderer->viewPanY = safePanY;
  }
  // Redraw the already-uploaded texture on the next loop iteration even when
  // the session is idle (no new frames arriving).
  renderer->viewDirty.store(true);
  return "OK";
}

std::string setRenderSurfaceSuspended(const std::string& sessionId, bool suspended) {
  std::shared_ptr<Renderer> renderer;
  {
    std::lock_guard<std::mutex> lock(g_registryMutex);
    const auto found = g_renderers.find(sessionId);
    if (found == g_renderers.end()) return "OK:NO_RENDERER";
    renderer = found->second;
  }
  {
    std::lock_guard<std::mutex> lock(renderer->mutex);
    renderer->suspended = suspended;
  }
  // 唤醒渲染线程：resume 时若它正处于无窗待命（surfaceLost）且有 retrySurfaceId，
  // 这次唤醒不会让 wait_for 提前返回（谓词不含 suspended），但无窗等待最长只有
  // kIdlePollMs，重试检查因此在下次唤醒时立即发生。
  renderer->wake.notify_all();
  {
    std::lock_guard<std::mutex> lock(renderer->statsMutex);
    renderer->stats.suspended = suspended;
    if (suspended && renderer->stats.state == "running") {
      renderer->stats.state = "suspended";
    } else if (!suspended && renderer->stats.state == "suspended") {
      // The loop republishes "running" on its next iteration; set it here so
      // an immediate stats read after resume is not stale.
      renderer->stats.state = "running";
    }
  }
  char line[192];
  std::snprintf(line, sizeof(line), "session=%s render %s", sessionId.c_str(),
                suspended ? "suspended" : "resumed");
  LogLine(line);
  return suspended ? "OK:SUSPENDED" : "OK:RESUMED";
}

namespace {

std::shared_ptr<Renderer> FindRenderer(const std::string& sessionId) {
  std::lock_guard<std::mutex> lock(g_registryMutex);
  const auto found = g_renderers.find(sessionId);
  return found == g_renderers.end() ? std::shared_ptr<Renderer>() : found->second;
}

void RenderLogLine(const std::string& line) { LogLine(line.c_str()); }

}  // namespace

bool renderCreateExternalSource(const std::string& sessionId, unsigned int* textureId,
                                NativeWindow** nativeWindow) {
  if (sessionId.empty() || textureId == nullptr || nativeWindow == nullptr) return false;
  // 解码线程在第一次 setup 时调用：ArkTS 的 XComponent surface 可能还没 attach，
  // 这里最多等 10 秒（每 20ms 查一次注册表）。等不到就让调用方回退 Buffer 模式。
  // 两段等待各有预算：注册表 ≤10s，命令结果另算 ≤2s（不和注册表等待叠成一个 10s）。
  const auto registryDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  std::shared_ptr<Renderer> renderer;
  while (std::chrono::steady_clock::now() < registryDeadline) {
    renderer = FindRenderer(sessionId);
    if (renderer) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  if (!renderer) {
    RenderLogLine("render surface not attached within 10s; surface source unavailable");
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(renderer->mutex);
    if (renderer->stopRequested || renderer->retiring || renderer->loopFinished.load()) {
      return false;
    }
    // 注意：suspended（页面不可见、渲染线程 park）**不是**拒绝条件。park 的等待谓词
    // 含 hasPendingTask()，这条命令会叫醒它；线程在循环顶部执行建源（park 不解绑
    // EGL 上下文，建 NativeImage/纹理时上下文仍 current），完成后重新 park、不取帧
    // 不 swap。页面恢复可见后照常消费零拷贝帧——与 PC 最小化后原地恢复是同一状态。
    // 表面已经丢失（渲染线程无窗待命）：现在建的源没有窗口可呈现，直接失败让视频
    // 路径回退 Buffer 模式；等 attach 换绑成功后再建。
    if (renderer->surfaceLost.load()) {
      RenderLogLine("render surface lost; surface source unavailable");
      return false;
    }
  }
  int myId = 0;
  {
    std::lock_guard<std::mutex> lock(renderer->taskMutex);
    // 上一条建源结果还没被它的请求方领取时同样不能进槽：否则会覆盖那条结果。
    // retiring（线程正在退出、不再受理命令）同样直接失败，不占槽。
    if (renderer->taskKind != 0 || renderer->taskResultPending || renderer->retiring ||
        renderer->loopFinished.load())
      return false;
    renderer->taskKind = 1;
    myId = ++renderer->taskId;
    renderer->taskTaken = false;
    renderer->taskPending.store(1);
    renderer->taskOk = false;
    renderer->taskFinished = false;
    renderer->taskDoneId = 0;
    renderer->taskTextureId = 0;
    renderer->taskWindow = nullptr;
  }
  {
    // 投递之后再取控制锁通知：让「taskKind/taskPending 已置位」对在 renderer->mutex
    // 下求值的等待谓词有 happens-before，消除丢唤醒。
    std::lock_guard<std::mutex> lock(renderer->mutex);
    renderer->wake.notify_all();
  }
  bool success = false;
  bool abandoned = false;
  bool cancelled = false;
  bool claimed = false;
  {
    const auto taskDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    std::unique_lock<std::mutex> lock(renderer->taskMutex);
    renderer->taskDone.wait_until(lock, taskDeadline, [&]() {
      return (renderer->taskFinished && renderer->taskDoneId == myId) ||
             renderer->loopFinished.load() || renderer->retiring;
    });
    if (renderer->taskFinished && renderer->taskDoneId == myId) {
      success = renderer->taskOk;
      if (success) {
        *textureId = renderer->taskTextureId;
        *nativeWindow = renderer->taskWindow;
      }
      // 在读取结果的同一个临界区里领取它：共享槽现在才开放，等槽的 swap-interval
      // 投递方不会抢在领取之前覆盖 taskId/taskFinished/taskDoneId。
      renderer->taskResultPending = false;
      claimed = true;
    } else if (!renderer->loopFinished.load() && !renderer->retiring) {
      // 2 秒没有结果：撤销或放弃这一条，绝不覆盖槽位里后来写入的命令。
      // retiring/loopFinished 时线程已在退出，结果已被退出路径作废，这里不再做
      // 超时记账（否则会留下误导性的「取消/放弃」日志与状态）。
      if (renderer->taskId == myId && !renderer->taskTaken) {
        // 还没被渲染线程取走：直接清槽撤销，它不会再执行。
        renderer->taskKind = 0;
        renderer->taskPending.store(0);
        cancelled = true;
      } else {
        // 已被取走：标记放弃，渲染线程建好源之后看到它就会自己回滚、不发布 producer。
        if (renderer->taskId == myId) renderer->abandonedId = myId;
        abandoned = true;
      }
      // 超时后这条结果不再属于任何人；清掉占位，避免把共享槽永久锁死。
      renderer->taskResultPending = false;
    }
  }
  if (claimed) {
    // 叫醒等空槽的投递方（swap interval 的 wait_until 现在才允许进槽）。
    renderer->taskDone.notify_all();
  }
  if (cancelled) {
    RenderLogLine("surface source creation cancelled before the render thread picked it up");
    // 槽位已空：叫醒等空槽的投递方（swap interval 的 wait_until 只看 taskKind），
    // 让它立即重试而不是等满自己的预算。
    renderer->taskDone.notify_all();
  } else if (abandoned) {
    // 已放弃：**不**额外发全局释放请求。渲染线程会按 abandonedId 回滚「这条命令
    // 刚建成的源」；按采样时的 sourceGen 释放会误伤此刻仍然活着的、属于解码器的源。
    char line[224];
    std::snprintf(line, sizeof(line),
                  "session=%s surface source creation timed out; abandoned", sessionId.c_str());
    RenderLogLine(line);
  }
  return success;
}

void renderSetExternalSourceSize(const std::string& sessionId, int width, int height) {
  if (width <= 0 || height <= 0) return;
  const std::shared_ptr<Renderer> renderer = FindRenderer(sessionId);
  if (!renderer) return;
  // 只记录尺寸并唤醒渲染线程：下一帧（或这一次的空闲轮询）会把 contain 几何按新
  // 尺寸重算，再经 drawExternalAndSwap/publishStatsIfDue 发布到 renderStats。
  renderer->sourceWidth.store(width);
  renderer->sourceHeight.store(height);
  renderer->wake.notify_all();
}

void renderReleaseExternalSource(const std::string& sessionId) {
  const std::shared_ptr<Renderer> renderer = FindRenderer(sessionId);
  if (!renderer) return;
  // 释放不占用命令槽，而且带代次：只请求释放「当前这一代」的源，渲染线程执行时若
  // 代次已经变了（迟到的请求）就忽略，绝不销毁后来的源。
  uint64_t myGen = 0;
  {
    std::lock_guard<std::mutex> lock(renderer->mutex);
    // 线程已经结束：teardown 销毁了这一代源，loopFinished 会让下面的等待谓词立即
    // 成立，直接返回。
    if (renderer->loopFinished.load()) return;
    myGen = renderer->sourceGen;
    // 线程正在退出（retiring）：不再投递新的释放请求（teardown 会销毁这一代
    // 源），但也不能立刻返回——旧的 NativeImage 此时可能还没销毁，马上放行调用方
    // 会让两代资源短暂重叠。跳过投递，仍沿用下面同一条有界等待：完成代次覆盖这一
    // 代或 loopFinished 置位才返回。退出路径在销毁 NativeImage 之后推进
    // releaseDoneGen 并唤醒这里。
    if (!renderer->retiring) {
      renderer->releasePending = true;
      renderer->releaseTargetGen = myGen;
      renderer->wake.notify_all();
    }
  }
  // 最多等 2 秒：等**这一代**的源被实际销毁 / 被明确跳过、或线程结束——请求被取走
  // 不算完成（否则可能在 NativeImage 销毁前就放行下一次建源）。
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  bool acknowledged = false;
  {
    std::unique_lock<std::mutex> lock(renderer->mutex);
    acknowledged = renderer->wake.wait_until(lock, deadline, [&]() {
      return renderer->releaseDoneGen >= myGen || renderer->loopFinished.load();
    });
  }
  if (!acknowledged) {
    // 线程没在预算内完成：明确留一条日志（源可能还在销毁，也可能还没被取走；调用方
    // 已经在停止解码器，线程下一次醒来/做完会推进完成代次）。
    char line[224];
    std::snprintf(line, sizeof(line),
                  "session=%s surface source release not acknowledged within 2s",
                  sessionId.c_str());
    RenderLogLine(line);
  }
}

void renderSetSwapInterval(const std::string& sessionId, int interval) {
  if (interval < 0) interval = 0;
  if (interval > 1) interval = 1;
  const std::shared_ptr<Renderer> renderer = FindRenderer(sessionId);
  if (!renderer) return;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  int myId = 0;
  {
    std::unique_lock<std::mutex> lock(renderer->taskMutex);
    // 等上一个控制命令结束（正常不会有）；渲染线程已结束/正在退出就什么都不用做。
    // 建源结果还没被请求方领取时同样算「槽位被占」：否则会覆盖那条结果。
    const bool slotFree = renderer->taskDone.wait_until(lock, deadline, [&]() {
      return (renderer->taskKind == 0 && !renderer->taskResultPending) ||
             renderer->loopFinished.load() || renderer->retiring;
    });
    if (renderer->loopFinished.load() || renderer->retiring) return;
    if (!slotFree) {
      // 上一条命令还占着槽：放弃本次，绝不覆盖它（覆盖会让那条命令的调用方拿到别人的
      // 结果）。swap interval 是尽力而为的设置。
      char line[224];
      std::snprintf(line, sizeof(line),
                    "session=%s swap interval %d skipped: the command slot is still busy",
                    sessionId.c_str(), interval);
      RenderLogLine(line);
      return;
    }
    renderer->taskKind = 3;
    myId = ++renderer->taskId;
    renderer->taskTaken = false;
    renderer->taskSwapInterval = interval;
    renderer->taskPending.store(1);
    renderer->taskOk = false;
    renderer->taskFinished = false;
    renderer->taskDoneId = 0;
  }
  {
    // 投递之后再取控制锁通知（与 park / 无窗等待的谓词同一把锁），消除丢唤醒。
    std::lock_guard<std::mutex> lock(renderer->mutex);
    renderer->wake.notify_all();
  }
  {
    std::unique_lock<std::mutex> lock(renderer->taskMutex);
    renderer->taskDone.wait_until(lock, deadline, [&]() {
      return (renderer->taskFinished && renderer->taskDoneId == myId) ||
             renderer->loopFinished.load();
    });
  }
}

}  // namespace tianguan
