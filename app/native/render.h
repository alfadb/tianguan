// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <string>
// native_window/external_window.h 的 `typedef struct NativeWindow OHNativeWindow;`
// 的全局前置声明：本头文件不引入 OHOS 头，签名里用 NativeWindow*。
struct NativeWindow;
namespace tianguan {

// Remote-page presenter: one native EGL/GLES render thread per session,
// attached to the OHNativeWindow behind that session's XComponent(SURFACE).
//
// The Canvas + drawImage path handed every frame to ArkUI, so RenderService
// cached a texture plus a Vulkan buffer per picture version until the 4096 MB
// application GPU quota killed the process. This renderer owns ONE fixed
// texture, re-uploads only what changed and presents with eglSwapBuffers, so
// its GPU allocation is independent of the number of frames (verified by the
// glspike experiment, .work/glspike/REPORT.md).
//
// Frame source: the renderer is the session's frame consumer. It pulls the
// BGRA mirror through takeFrameStruct() (same lock and delivery baseline as
// the ArkTS takeFrame), packs changed rows into a staging buffer and uploads
// them with glTexSubImage2D. The ArkTS page must therefore NOT call
// takeFrame() while this renderer is attached.
//
// Layout: contain scaling with black letterbox bars, recomputed from the
// actual EGL surface size every frame, so a window resize re-fits the picture
// by itself. On top of that fit sits a per-session view transform: zoom
// (1.0 = the contain fit, up to kMaxViewZoom) and pan in surface pixels.
// Zooming out below the contain fit is impossible; pan is ignored in an axis
// where the content is still smaller than the surface (centred), and clamped
// to the content edges otherwise, so no blank strip can ever be dragged in.
// Geometry (content rectangle, scale) is the single source of truth shared by
// the viewport and renderStats(), see view_geometry.h.
//
// Lifecycle: attach on XComponent surface creation, detach on surface/page
// destruction. detach() only requests a stop and returns immediately — a
// reaper thread joins the render thread, so UI callbacks never wait on a
// swap that may be stuck in the driver. setRenderSurfaceSuspended() parks
// the thread while the window is hidden so nothing swaps into an invisible
// surface; attach() takes the initial suspend state (a surface created while
// the window is hidden starts parked).
//
// EGL display: one process-wide EGLDisplay, initialized once and never
// terminated (eglInitialize is not per-consumer; one renderer terminating it
// would kill every other renderer's context). Each renderer destroys only
// its own EGLSurface, EGLContext and native window. SharedEGLDisplay()
// exposes that display to the spike experiment for the same reason; it
// returns void* so headers stay free of EGL includes.
std::string attachRenderSurface(const std::string& sessionId, const std::string& surfaceId,
                                bool startSuspended = false);
// Unbinds the XComponent surface from this session's render thread. surfaceId is
// the surface the caller holds (the one its XComponent reported), passed as its
// decimal string by ArkTS so the uint64 id stays exact. While the thread owns a
// live zero-copy source the call is resolved against the complete target set —
// pending request, in-flight rebind, retry target and current binding:
//   - a pending/in-flight/retry target is cancelled (and the attach handshake
//     waiting for it is acked as failed), so the thread never keeps binding a
//     window that has already been destroyed;
//   - the current binding goes headless (or, without a live source, is stopped
//     and reaped) unless a newer target supersedes it;
//   - a surface none of these is a late callback from an already replaced
//     window: it is ignored, so it cannot black out the window attached meanwhile.
// surfaceId == 0 skips that identity check (the behaviour before it existed).
// reason only labels the log lines.
std::string detachRenderSurface(const std::string& sessionId, uint64_t surfaceId,
                                const char* reason = "detach");
// JSON snapshot for diagnostics: state, fps, uploads, skipped polls, surface
// and texture size, EGL error, and the presented geometry (contentLeft/
// contentTop/contentScale/contentScaleY/contentW/contentH/zoom/panX/panY/
// maxZoom) ArkTS maps input from. "ERROR:NO_RENDERER" when not attached.
std::string renderStats(const std::string& sessionId);

// 渲染线程侧的分段耗时快照：最近一个有帧的 5 秒窗口，进程级只读（同一时刻只有
// 一个会话在串流，多个渲染器时以最后发布的为准；没有渲染器时全 0）。
//   outFps         实际上屏帧率（成功 eglSwapBuffers 的次数 / 窗口长度）；
//   lagAvgMs/P95Ms 取到帧的时刻减镜像提交时间戳（FrameGrab::commitTimeUs，
//                  steady_clock 微秒），即「画面提交后多久才被取走」；Surface
//                  （零拷贝）源下它是「帧可用回调 -> 完成 UpdateSurfaceImage」；
//   pickupToSwap   取到帧到 eglSwapBuffers 返回（含拷贝/上传/绘制）；Surface 源
//                  下是 UpdateSurfaceImage 完成到 swap 返回；
//   frameAvailableToSwapAvgMs/P95Ms  仅 Surface 源有意义：帧可用回调到 swap 返回
//                  （上面两段之和，含 eglSwapInterval(1) 等待的 vsync）。
//   captureToSwap   端到端延迟：swap 返回时刻 - 最近一帧的主机抓屏时刻（把
//                  presentationTimeUs 用客户端估计的主机/客户端时钟偏移换算到
//                  客户端时钟）；主机 PTS 无效或结果异常时退化为 receiveToSwap
//                  （swap 返回 - 首包接收时刻），latencySource 标明用的哪一个。
//   displayBehindMs 仅 Surface 源：最近解码帧的 PTS 减去「刚显示的那一帧」的
//                  PTS（µs → ms），即显示端比解码端旧多少；需要下面
//                  submitToShow 的 PTS 回查成功才采样。
//   submitToShowMs  仅 Surface 源：swap 返回时刻 - 显示帧送入解码器的时刻。
//                  OH_NativeImage_GetTimestamp 返回的是输入 PTS（µs，真机核实，
//                  见 render.cxx），按它回查推送记录；回查成功才采样。
//   bufferAgeMs     仅 Surface 源：回查不到、但时间戳被识别为 steady_clock 微秒
//                  （[现在-60s, 现在+1s]）时的回退口径：swap 返回时刻 - 时间戳
//                  （即显示缓冲的年龄）。
// 以上三组各自带 *Samples 样本数；窗口无样本时 avg/p95 为 0。tsUninterpreted
// 是「时间戳没能解释成 PTS、走了 bufferAge 路径」的样本数，tsDiscarded 是
// |值| > 2000 ms 或符号异常被丢弃的样本数。
//   framesDroppedByDrain  仅 Surface 源：本 5 秒窗口内为追到最新帧而消费、但没有
//                  上屏的旧帧数（一次醒来排空平台队列时，除最后一帧外都计入）。
//                  正常情况下每批通常只多 0~1 帧；它持续增长说明滞后正在被排空。
struct RenderFramePerf {
  RenderFramePerf()
      : outFps(0.0),
        lagAvgMs(0.0),
        lagP95Ms(0.0),
        pickupToSwapAvgMs(0.0),
        pickupToSwapP95Ms(0.0),
        frameAvailableToSwapAvgMs(0.0),
        frameAvailableToSwapP95Ms(0.0),
        captureToSwapAvgMs(0.0),
        captureToSwapP95Ms(0.0),
        receiveToSwapAvgMs(0.0),
        receiveToSwapP95Ms(0.0),
        latencySource(0),
        displayBehindMsAvg(0.0),
        displayBehindMsP95(0.0),
        submitToShowMsAvg(0.0),
        submitToShowMsP95(0.0),
        bufferAgeMsAvg(0.0),
        bufferAgeMsP95(0.0),
        displayBehindSamples(0),
        submitToShowSamples(0),
        bufferAgeSamples(0),
        tsUninterpreted(0),
        tsDiscarded(0),
        framesDroppedByDrain(0),
        windowMs(0) {}
  double outFps;
  double lagAvgMs;
  double lagP95Ms;
  double pickupToSwapAvgMs;
  double pickupToSwapP95Ms;
  double frameAvailableToSwapAvgMs;
  double frameAvailableToSwapP95Ms;
  double captureToSwapAvgMs;
  double captureToSwapP95Ms;
  double receiveToSwapAvgMs;
  double receiveToSwapP95Ms;
  int latencySource;           // 0 = 无样本, 1 = presentationTimeUs, 2 = receiveTimeUs
  double displayBehindMsAvg;
  double displayBehindMsP95;
  double submitToShowMsAvg;
  double submitToShowMsP95;
  double bufferAgeMsAvg;
  double bufferAgeMsP95;
  unsigned long long displayBehindSamples;
  unsigned long long submitToShowSamples;
  unsigned long long bufferAgeSamples;
  unsigned long long tsUninterpreted;
  unsigned long long tsDiscarded;
  unsigned long long framesDroppedByDrain;  // 仅 Surface：本窗口跳到最新帧时跳过的旧帧
  unsigned long long windowMs;  // 0 = 还没有发布过
};
RenderFramePerf renderFramePerf();

// 零拷贝视频源（Sunshine 的 AVCodec Surface 模式）。解码器直接渲染进
// OH_NativeImage 的 OHNativeWindow，渲染线程把同一块画面当 OES 外部纹理解码出来：
// 没有 NV12->BGRA 转换、没有整帧镜像拷贝、没有 glTexSubImage2D 上传。
//
// renderCreateExternalSource: 等到本会话的渲染 surface attach（最多 10 秒；解码
// 线程调用，会阻塞），然后在渲染线程（GL 上下文当前）建 OES 纹理与 OH_NativeImage，
// 返回纹理 id 与给 OH_VideoDecoder_SetSurface 用的窗口。失败返回 false，调用方必须
// 回退到 Buffer 模式。成功后该会话的渲染线程不再读 BGRA 镜像。
// 挂起（suspended，页面不可见）**不是**失败条件：挂起只是 park，不解除 EGL 上下文；
// 建源命令通过 hasPendingTask() 唤醒线程、在循环顶部执行，完成后线程重新 park，不取帧
// 不 swap；页面恢复可见后直接消费零拷贝帧。只有 stopRequested / retiring /
// loopFinished / surfaceLost 才拒绝建源（surfaceLost 时没有窗口可呈现，等 attach 后重试）。
// renderSetExternalSourceSize: 视频路径报告有效画面尺寸，作为 contain 几何的纹理
// 尺寸（同时发布 texWidth/texHeight，坐标映射继续走 renderStats）。可在任意线程调。
// renderReleaseExternalSource: 在渲染线程销毁 NativeImage 与纹理；调用方必须已经
// 停止解码器（否则解码器会向已销毁的窗口提交帧）。会话没有渲染器时是空操作。
//
// 渲染器生命周期（持有外部源时跨窗口存活）：只要渲染线程还持有一个活着的零拷贝源，
// 销毁或重开 XComponent 就不再销毁这条线程。detach 让线程进入无窗待命（切到 1x1
// pbuffer 保住 EGL 上下文，NativeImage 与解码器绑定的生产者窗口都不动，不取帧、不
// 绘制、不 swap）；attach 则把新 surfaceId 交给同一条线程，在同一个 EGL 上下文里
// 换绑到新表面。解码器的输出窗口因此自始至终不变：换页面（气泡/列表/卡片之间来回）
// 不再黑屏，切后台再回同一窗口也不会让解码器报错。源被释放（或线程失败/停止）后，
// attach/detach 回到原有的「替换 + 新建」逻辑。
bool renderCreateExternalSource(const std::string& sessionId, unsigned int* textureId,
                                NativeWindow** nativeWindow);
void renderSetExternalSourceSize(const std::string& sessionId, int width, int height);
void renderReleaseExternalSource(const std::string& sessionId);

// 按会话设置 EGL swap interval（0 = 不等垂直同步，1 = 等 vsync，默认 1）。只对
// 该会话生效，在渲染线程（GL 上下文当前）执行；其它会话的渲染器不受影响。
// Sunshine 的 sunshineVsync=false 会在这里传 0；释放外部纹理源时恢复为 1，
// 保证 Buffer 回退路径与 VNC/RDP 仍是 vsync 节流。
void renderSetSwapInterval(const std::string& sessionId, int interval);
// Sets this session's view transform. zoom is clamped to [1, kMaxViewZoom];
// panX/panY are surface-pixel offsets from the centred position and are
// clamped against the live surface size while drawing. Returns "OK" or
// "ERROR:NO_RENDERER". The idle render loop redraws the current texture once
// even if no new frame arrives.
std::string setViewTransform(const std::string& sessionId, double zoom, double panX,
                             double panY);
// true = park the render thread (window hidden), false = resume (window
// shown). Returns OK even when no renderer is attached; that state has no
// thread to park. Parking only blocks frame consumption/drawing: the thread
// still wakes for control commands (create/release external source, rebind
// request, suspend flag changes), runs them at the top of the loop with the
// EGL context still current and re-parks without reading or swapping frames.
std::string setRenderSurfaceSuspended(const std::string& sessionId, bool suspended);
// The process-wide EGLDisplay (EGL_NO_DISPLAY as nullptr on failure).
void* SharedEGLDisplay();

}  // namespace tianguan
