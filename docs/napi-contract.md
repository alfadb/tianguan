# NAPI 接口契约（多会话 + 剪贴板）

本文件定义 `libtianguan_diag` 在下一阶段对外暴露的接口。原生与 ArkTS 两侧都以此为准；改动必须先改本文件。

新增 NAPI 导出时，除本文件与 `app/native/napi_bridge.cxx`（`properties[]` 与 `napi_define_properties` 的计数）外，还必须同步 ArkTS 侧类型声明 `app/entry/src/main/cpp/types/libtianguan_diag/index.d.ts`（ArkTS 构建按它校验导出）。

| 接口 | 说明 |
|---|---|
| `logLine(tag: string, message: string): void` | **诊断日志出口**：非调试版设备上 ArkTS 的 `hilog.*` 输出不可见，而原生 `OH_LOG_Print` 正常；ArkTS 侧的诊断日志统一经此以 W 级输出（`tag` ≤ 256、`message` ≤ 1024 字节，遇 NUL 截断，空串忽略）。不抛异常、无返回值、不影响会话。 |

## 设计原则

- **每个运行期会话有独立 id**：所有运行期接口第一个参数都是 `sessionId`（字符串，由 `createSession` 返回）。
- **代次号防串线**：每次重连 `generation` 加一。迟到的帧、迟到的输入、针对旧连接的身份确认都必须被拒绝。
- **像素所有权在 ArkTS**：调用方提供 `ArrayBuffer`，原生只往里写，不把内部缓冲指针交出去。
- **状态结构化**：返回 JSON，界面不解析英文错误串。

## 会话生命周期

| 接口 | 说明 |
|---|---|
| `createSession(optionsJson: string): string` | 创建会话并异步连接。返回 `sessionId`；返回不代表已连上，状态用 `sessionStatus` 查。 |
| `closeSession(sessionId: string): string` | **非阻塞**：立即摘除会话、停止读、清输入，线程回收交给后台。返回 `CLOSED` / `INVALID_SESSION`。重复关闭安全。 |
| `pendingCloses(): number` | 尚未完成线程回收的已关闭会话数。退出流程轮询到 0 或期限（当前 3 秒）后强退。 |
| `listSessions(): string` | 返回 JSON 数组，每项含 id、state、width、height、generation、profileName，**以及 `host`/`port`**（用于给孤儿会话恢复端点，信任确认依赖它）。 |
| `sessionStatus(sessionId: string): string` | 返回该会话状态 JSON。 |
| `reconnectSession(sessionId: string): string` | 立即重连，`generation` 递增。`state=trust-required` 调用时把已展示的 `fingerprint` 记为信任锚。 |
| `forgetTrustedFingerprint(sessionId: string): string` | 清空该会话的 `expectedPin` 与 `fingerprint`，并按与 `reconnectSession` 相同的逻辑立即重连（`generation` 递增）。返回 `OK` / `INVALID_SESSION`。 |
| `pauseSunshineStream(sessionId: string): boolean` | **Sunshine/Moonlight 专用**：记录「应用退到后台」并暂停正在跑的串流（停媒体、**不发 `/cancel`**，主机上的应用继续运行，会话保持 `state=connected` 并出现 `streamPaused: true`）。意图对所有相位都记录（连接中/重连中不会起新流）；`true` = 这次新排入了暂停请求；`false` = 会话不存在 / 不是 Sunshine / 只记录了意图（未连接、已在暂停或续播中）。 |
| `resumeSunshineStream(sessionId: string, windowVisible?: boolean): boolean` | **Sunshine/Moonlight 专用**：记录「应用回前台」并续播暂停的串流，走与分辨率调整相同的 `/resume` 续播路径（失败才回退 `cancel + launch`，且只在应用仍在前台时回退）。`windowVisible` 缺省 `true`；为 `false`（会话页已销毁、没有 surface）时不排续播，保持暂停，只清后台意图——否则会在没有 surface 时落入 Buffer 模式。`true` = 这次新排入了续播请求；`false` = 会话不存在 / 不是 Sunshine / 当前没有暂停（或已在续播）/ `windowVisible=false`。会话线程领取续播请求时清除 `streamPaused`；领取时应用仍在后台则丢弃该续播。 |
| `resolveSunshineConfirm(sessionId: string, allow: boolean): boolean` | **Sunshine/Moonlight 专用**：回答 `state=confirm-required` 的「主机正在运行别的应用」确认。`allow=true` = 结束主机上正在运行的应用并启动请求的应用；`allow=false` = 取消（与 30 秒无应答等价），会话随后以 `state=disconnected` + `errorCode=cancelled` 结束。**同步**返回：`true` = 已受理；`false` = 会话不存在 / 不是 Sunshine / 不在 `confirm-required`（已应答或已超时）。 |
| `setAudioMuted(sessionId: string, muted: boolean): boolean` | **Sunshine / RDP 专用**：记录会话级「音频禁止」标记并立即作用到正在播放的音频输出。`true` = 会话存在且协议是 `sunshine` / `rdp`（未连接时也返回 `true`：标记已记录，之后每次连接尝试都按它来）；`false` = 会话不存在或协议是 VNC（什么都不做）。默认 `false`（音频开启）；原生标记是会话级的，重连/换代不重置，也不是 `createSession` 的 option。**持久化在 ArkTS 层**：开关状态按连接写入连接记录（`audioMuted`），打开该连接时在 `createSession` 之后立即调用 `setAudioMuted(sessionId, 记录值)` 回填。语义与状态字段见「音频禁止」。 |
| `startRecording(sessionId: string, outPath: string, width: number, height: number, remoteAudio: boolean, microphone: boolean, echoCancel: number, stems: boolean): string` | **同步**：为该会话启动原生录制，输出 MP4 到 `outPath`；`width`/`height` 是远端帧尺寸，`remoteAudio`/`microphone` 选择远端音频与本地麦克风音轨。`echoCancel` 选择回声消除模式：`0` 不处理、`1` 使用系统回声消除（采集源 `VOICE_COMMUNICATION`，手机/平板）、`2` 使用应用内 speexdsp 回声消除（采集源 `MIC`，PC/2in1）；只接受 `0`/`1`/`2`，其它值返回 `{"ok":false,"error":"..."}`（中文说明）。`stems`（布尔，缺省/非分轨为 `false`）为 `false` 时只写一条混轨；为 `true` 时按可用音频源分轨写入三条音轨（混轨 / 远程 / 麦克风）；缺失或非布尔返回 `{"ok":false,"error":"..."}`（中文说明）。返回 JSON：成功 `{"ok":true}`；失败 `{"ok":false,"error":"..."}`（`error` 来自 `recordingStart` 的 `errorMsg`，已做 JSON 转义）。参数缺失或类型不符同样返回 `{"ok":false,"error":"..."}`，`error` 为中文说明。录制进度见 `sessionStatus` 的 `recording` 字段。 |
| `stopRecording(sessionId: string): string` | **同步**：请求结束该会话的录制（编码器排空、写封装尾，由后台/渲染线程异步完成，用 `recording` 字段观察 `finalizing` → `saved`/`error`）。返回 JSON：成功 `{"ok":true}`；失败 `{"ok":false,"error":"..."}`（参数缺失/无效，或该会话没有录制记录）。 |

`optionsJson` 字段：

```json
{ "host": "192.168.50.62", "port": 5901,
  "protocol": "rdp",          // 可选，"vnc"（缺省）| "rdp" | "sunshine"
  "username": "…",            // 可选，仅 RDP
  "domain": "…",              // 可选，仅 RDP，可空
  "password": "…",            // 可选，短生命周期，不落盘、不入日志
  "expectedFingerprint": "…", // 可选，来自信任库；VNC 与 RDP 都使用
  "security": "None",         // 可选，默认 "RA2_256,RA2"；仅 VNC
  "name": "测试机",
  // 以下仅在 protocol="sunshine" 时生效
  "sunshineStateDir": "/data/storage/el2/base/files/sunshine",
  "sunshineApp": "Desktop",   // 可选，默认 "Desktop"
  "sunshineWidth": 1280, "sunshineHeight": 720, "sunshineFps": 60,
  "sunshineBitrate": 20000,   // 可选，默认 1280/720/60/20000（bitrate 单位 kbps）
  "sunshineFormats": "h264,hevc", // 可选，缺省按设备硬解能力自动
  "sunshineEncryption": "none",  // 可选，默认 ENCFLG_ALL；"none" 关闭
  "sunshineVsync": false,        // 可选，默认 true（等 vsync）；false 仅对零拷贝呈现关闭 vsync
  "sunshineHostCursorHidden": false }  // 可选，上次记录的主机光标隐藏状态
```

`protocol` 选择原生后端：缺省或 `"vnc"` 走 RFB，`"rdp"` 走 FreeRDP，`"sunshine"` 走 Moonlight（Sunshine 服务端）。`username`/`domain` 只在 RDP 下有意义（`domain` 可空），用于 RDP 登录；VNC 与 Sunshine 忽略这两个字段。RDP **必须**带 `password`（没有「无需密码」语义）。`security`（RFB 安全类型）只用于 VNC。`expectedFingerprint` 两种协议都用于服务端证书指纹固定：VNC 是 RA2 指纹，RDP 是服务端 X.509 证书的 SHA-256 指纹（小写、字节间用 `-` 连接，如 `84-64-…`）；RDP 首次连接（该字段为空）会以 `state=trust-required` 结束本次尝试并带出 `fingerprint`，不自动重试，界面确认后由 `reconnectSession` 重连，后续连接必须带该 pin。RDP 与 VNC 复用同一套会话状态（`connecting`/`connected`/`failed`/`reconnecting` 等）与 `errorCode`（`auth-failed`/`fingerprint-mismatch`/`protocol`/`network`；RDP 另有 `session-taken-over`），因此界面的失败提示与密码重输流程对两种协议一致。

### Sunshine/Moonlight

- `sunshineStateDir` 是**必填**的客户端状态目录（应用沙箱绝对路径）：客户端证书/私钥、uniqueid、以及配对后固定的服务端证书与指纹都落在这里。**缺失时 `createSession` 仍然成功**，会话以 `state=failed`、`errorCode="protocol"` 出现，`error` 说明缺少状态目录（界面需要一个会话才能展示这条错误；`createSession` 直接返回 `ERROR:` 的路径无法显示在会话列表里）。
- `port` 对 Sunshine 是**明文 HTTP（nvhttp）端口**（Sunshine 默认 47989）。HTTPS 端口默认取 `port - 5`（即 47984）；若按该端口探测 HTTPS 失败、且 `/serverinfo` 公布了不同的 `HttpsPort`，则改用服务端公布的值重建客户端再探；RTSP 端口由 `/launch` 的 `sessionUrl0` 决定。
- `sunshineApp` 与 `/applist` 的标题做**不区分大小写的包含匹配**，找不到就用第一个应用；实际启动的标题通过状态 JSON 的可选字段 `app` 回传。
- `sunshineWidth`/`sunshineHeight`/`sunshineFps`/`sunshineBitrate` 默认 1280/720/60/20000 kbps，即 `/launch` 的 `mode=WxHxFPS`。默认码率取 20000 是因为 Moonlight 只有在视频码率 ≥ 15000 kbps（common-c `Limelight-internal.h` 的 `HIGH_AUDIO_BITRATE_THRESHOLD`）时才请求高音质音频（每声道 256 kbps，否则 96 kbps）。
- `sunshineFormats` 缺省时自动选择：H.264 恒有；HEVC 需要设备有 `video/hevc` 硬解**且**服务端 `/serverinfo` 声明支持（否则协商会失败）。显式给出时按给定值（`h264` / `hevc`，`h265` 为 `hevc` 的别名）。
- `sunshineEncryption` 缺省为 `ENCFLG_ALL`（音视频都加密）；传 `"none"` 时关成 `ENCFLG_NONE`（远端输入加密始终开启，无法关闭）。
- `sunshineVsync`（布尔，缺省 `true`）：`false` 时**只对 Sunshine 的零拷贝呈现**把该会话的 EGL swap interval 设为 0（不等垂直同步），可去掉一帧以上的呈现排队；VNC/RDP 与 Buffer 回退路径始终是默认的 1。设置只在本会话的外部纹理源创建成功后生效，释放时恢复为 1。平台对 swap interval 没有查询接口（`eglSwapInterval` 即使被钳制也返回成功），判断是否真的生效要看 `perf.swap`/`outFps`：若 `swap` 仍集中在约一个刷新周期、`outFps` 仍≈屏幕刷新率，说明系统忽略了该设置。
- **残留会话**：服务端上一条会话没被取消时，`/launch` 会返回 `status_code=400: An app is already running on this host`（旧版本直接把这条当成「连接已断开」）。现在按 Moonlight 客户端的通行做法处理：`/serverinfo` 的 `state=SUNSHINE_SERVER_BUSY` 且 `currentgame` 等于要启动的应用 ID → 用 `/resume` 接管续播（参数与 `/launch` 相同，服务端上的应用继续跑）；BUSY 但是别的应用 → 先 `/cancel`，每 500ms 轮询 `/serverinfo`、最多 10 秒等服务端回到空闲，再按服务端当时的状态用 `/resume`（仍指向同一应用）或 `/launch`。`/launch` 仍返回 400 且消息含 `already running` 时，再执行一次同样的「cancel → 等空闲 → launch/resume」，只重试一次；`/cancel` 自身失败只记日志，不让会话失败。
- 停止/关窗（含 `closeSession` 打断会话线程）、`reconnectSession` 换代、对端结束或网络断开，只要本次尝试走到过 `/launch`，都会尽力向服务端发 `/cancel`；进程被杀来不及发的情况由上面的连接时处理兜底。**例外**：应用退到后台的主动暂停（`pauseSunshineStream`）不发 `/cancel`（主机上的应用继续运行）；暂停期间用户断开仍按上面的规则尽力发 `/cancel`。
- **应用退到后台的暂停/续播**：`pauseSunshineStream` / `resumeSunshineStream`（仅 Sunshine；停流不通知主机、会话保持 `state=connected` + `streamPaused=true`，回前台走与分辨率调整相同的 `/resume` 路径）。契约、状态字段与「只对非 2in1 设备生效是 ArkTS 侧取舍」见下面「应用前后台与串流暂停（Sunshine）」。
- **主机结束串流时的重连规则**：`connectionTerminated(0)` 是 `ML_ERROR_GRACEFUL_TERMINATION`（`Limelight.h:421`，主机主动结束）；`connectionTerminated(-1)` 是控制流被对端断开且没有 termination 消息（`ControlStream.c:1600` 的 `ENET_EVENT_TYPE_DISCONNECT`，另有 `ControlStream.c:1369` 的断开握手超时），Sunshine 的 `/cancel` 与主机端应用退出都走这条，协议层无法与真正的网络中断区分。两者都按「终止前正常画面的持续时长」（首个非黑帧到最近非黑帧的跨度）判定：**< 3000 ms（含从未有画面）** → 视为主机显示会话状态变化（控制台会话被接回、被远程桌面占用等）造成的瞬时黑屏，会话进入 `state=reconnecting`，按 2s/4s/8s 退避自动重连，每次重新走 `/serverinfo` →（必要时 `/resume`，或 `/cancel`→等空闲）→`/launch`；**最多自动重连 3 次**，仍失败则 `state=failed`、`errorCode="network"`，`error` 固定为「主机多次结束串流且始终无画面：请确认主机控制台已登录（未被远程桌面占用）后重试」，由用户手动重连。**≥ 3000 ms** → 用户已正常观看，按主机主动结束处理：不自动重连，停在 `state=disconnected`（`error`「主机结束了串流」），保留会话供用户手动重连。其它错误码（网络中断、无视频流量等）的重连策略不变（`reconnecting` + 1s/2s/4s 退避）。代价：若纯网络中断先以 -1 到达、且此前已正常观看 ≥3 秒，会停在下线状态而不是自动重连，需用户手动重连。
- **重连快路径**（减少「终止到首帧」的等待）：主机结束类终止（0/-1）**立即**进入 `state=reconnecting`（在任何 HTTP 之前，UI 1 秒内就能显示「正在重新连接…」），并且不再向服务端发 `/cancel`（真机上这里白等过一次 10.5 s 超时）。重连期间复用首次连接学到的 HTTPS 端口与已固定的证书，**只走 HTTPS `/serverinfo` 快路径**：单次 5 s 超时，失败 1 s 退避重试，最多持续 60 s；只有拿到确定答案（成功，或 401/403 表明服务端撤销了客户端授权而转去配对——服务端证书仍通过 pin 校验时同样如此，或用户停止）才离开，超时类失败**不退回**明文+HTTPS 的长探测（首次连接路径不变，仍 10 s）。本会话首次 `/applist` 匹配到的应用 ID 会被缓存，重连不再拉 `/applist`（仅当 `/launch` 用缓存 ID 报 404 时重拉一次并重试）。RTSP 握手阶段失败（主机尚未就绪）保持 1 s 退避重试，但计入上面 60 s 的总预算，W 级日志打印「主机尚未就绪，第 n 次重试」；预算耗尽则 `failed/network` + 原有提示。每次 phase 变化都会打一条带墙钟时间的 W 级日志；`/launch` 后 5 s 还没有首帧也会打一行 W 级日志说明当前阶段（RTSP/控制流/视频）。
- Sunshine 的生命周期与重连日志（serverinfo、配对阶段、launch/resume/cancel、终止及错误码、自动重连 n/3、放弃原因）与每 5 秒一条的媒体统计都用 **W 级**输出（hilog 默认可见）；更细的诊断仍是 D 级。
- 音频能力位声明 `CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION`：音频实现按 `samplesPerFrame` 解码、支持任意 Opus 帧长；刻意不声明 `CAPABILITY_SLOW_OPUS_DECODER`（服务端会按「解码器很慢」降级帧长/音质，本实现是实时解码，不需要降级）。


`security` 是向服务端声明的 RFB 安全类型（逗号分隔）。默认只声明加密的 `RA2_256,RA2`；**服务器若只公布 `None`(1)**，必须显式传 `"None"`，否则握手会以 `No matching security types` 失败。界面在「该服务器无需密码」勾选时传 `None`。RDP 没有对应的「无需密码」选项，界面也不显示该勾选。

## 状态 JSON

```json
{ "id": "s1", "state": "connecting|connected|disconnected|failed|trust-required|reconnecting|pairing-required|confirm-required",
  "error": "", "errorCode": "none|auth-failed|fingerprint-mismatch|network|protocol|session-taken-over|pair-failed|cancelled",
  "width": 1920, "height": 1200, "generation": 3,
  "version": 118, "cursor": {"w":16,"h":23,"hotX":2,"hotY":0,"blank":false,"version":4},
  "clipboard": { "version": 7 },
  "retryInMs": 4000, "fingerprint": "84-64-…", "pixelBytes": 9216000,
  "resizeSupport": "unknown",
  "pictureBlack": false,
  "pairing": { "host": "192.168.50.62", "appVersion": "7.1.431.-1", "pin": "0427", "clientCertSha256": "a1b2c3…", "reason": "certificate-changed" },
  "confirm": { "kind": "cancel-and-start", "runningApp": "steam", "runningAppName": "Steam",
    "targetApp": "desktop", "targetAppName": "Desktop", "timeoutMs": 30000 },
  "app": "Desktop",
  "resize": { "width": 1600, "height": 900 },
  "streamPaused": false,
  "remoteCursorHidden": false,
  "audioMuted": false,
  "recording": { "state": "idle" } }
```

- `state=trust-required` 时附带 `fingerprint`，界面据此展示确认；确认写入 ArkTS 侧信任库后由界面调用 `reconnectSession`。
- `state=pairing-required`（Sunshine 专用）时附带 `pairing: {host, appVersion, pin?, clientCertSha256?, reason?}`：客户端自动生成 4 位配对码，放在 `pin`（字符串，保留前导零；进入该状态的第一拍可能尚未生成，字段暂缺），界面直接显示给用户，由用户在主机 Sunshine 网页端「PIN」页输入。`clientCertSha256` 是本设备客户端证书的完整 SHA-256 指纹（仅 pairing-required 相位；主机拒绝指引的 `error` 里只显示前 16 位），用于在主机网页端定位并删除本设备的记录。`reason` 是进入配对的原因：`not-paired`（尚未配对）、`host-revoked`（主机已移除本设备，正在重新配对）、`certificate-changed`（主机证书已变化，正在重新配对）、`pair-failed`（上次配对失败，已更换新的配对码）；缺省时界面不显示原因行。它是「等用户动作」的状态（与 `trust-required` 同级），不是失败；配对进行期间相位保持 `pairing-required`，关窗/停止/`closeSession` 都能打断它。
- `state=confirm-required`（Sunshine 专用）时附带 `confirm: {kind, runningApp, runningAppName, targetApp, targetAppName, timeoutMs}`：主机上已经在运行别的应用，原生侧等用户决定是否结束它并启动本会话请求的应用。`kind` 当前固定为 `"cancel-and-start"`；`runningApp`/`targetApp` 是应用 ID（或可执行名），`runningAppName`/`targetAppName` 是界面显示名；`timeoutMs` 是应答预算（当前 30000）。界面显示中央确认卡片，两个按钮分别调用 `resolveSunshineConfirm(sessionId, true)`（结束并启动）和 `resolveSunshineConfirm(sessionId, false)`（取消）。**30 秒无应答视同拒绝**（与 `allow=false` 等价）；离开该相位时 `confirm` 对象清空。它是「等用户动作」的状态，不是失败。
- `errorCode=cancelled`（Sunshine 专用，相位 `disconnected`）：用户在「结束并启动」确认里点了「取消」，或 30 秒无应答。`error` 为「已取消：主机正在运行 <名>」；界面按用户取消处理（关闭会话页 / 回主列表，连接卡片回到「未连接」），**不显示为失败**。
- `errorCode=pair-failed`（Sunshine 专用）表示上一次配对失败：配对码输错或 5 分钟内网页端未确认时，原生侧自动生成**新的配对码**，相位仍是 `state=pairing-required`，`error` 带服务端消息；界面刷新显示 `pairing.pin` 即可，**不需要**重连，也没有提交接口。外层 `PairError` 兜底分支也可能以 `state=reconnecting` + `pair-failed` 出现，界面不应假定两者绑定。连续两次传输层失败会转为 `state=failed` + `errorCode="network"`。
- **服务端撤销客户端授权**（Sunshine）：HTTPS 请求返回 401/403 且服务端证书仍通过本地 pin 校验时，视为主机已移除本客户端的授权，不是网络故障。会话保留服务端 pin 并进入配对流程（`state=pairing-required`，客户端生成并显示新的配对码，由用户在主机网页输入）；配对第五阶段照常校验服务端证书，**不再**按 `errorCode="network"` 退避重试。
- `app`（Sunshine 专用，可选）是 `/applist` 实际匹配并启动的应用标题；没有匹配时会回退到第一个应用，与请求的 `sunshineApp` 可能不同。
- `remoteCursorHidden`（Sunshine 专用，布尔）：本地记录的「主机光标是否已隐藏」（本地光标模式）。Sunshine 把光标画在视频里，延迟等于视频链路；隐藏主机光标后由客户端显示本地系统光标。该状态是主机进程级、跨会话保持、**客户端无法查询**，只能由客户端记录（ArkTS 持久化到连接条目，下次 `createSession` 通过 `sunshineHostCursorHidden` 传回）；Sunshine 进程重启后会回到「显示」，此时界面应把记录重置为 `false` 后再切换。
- `audioMuted`（Sunshine / RDP 专用，布尔）：会话级「音频禁止」标记，与连接状态无关，这两种协议的状态 JSON **恒输出** `"audioMuted":true|false`；VNC 不输出该键。默认 `false`（音频开启）；原生标记是**会话级**的，重连/换代不重置，也不是 `createSession` 的 option；只能由 `setAudioMuted()` 修改。**按连接的持久化不在原生层**：ArkTS 把开关状态写进连接记录（`audioMuted`），打开该连接时在建会话后立即用 `setAudioMuted(sessionId, 记录值)` 回填；该接口在未连接时调用也会记录标记，对之后每次连接尝试生效，旧记录 / 缺省字段按 `false` 处理。静音时 Sunshine 与 RDP 的音频包照常接收、解码，只是本地输出静音（Sunshine 的 Opus 解码器状态保持连续，恢复时无痕）。
- `recording`（所有会话恒有对象，位于 `audioMuted` 之后）：值原样取自原生 `recordingStatusJson(sessionId)`，是对象而非字符串。`state` 取值：`idle`（该会话没有录制 / 尚未开始，原生此时只返回 `{"state":"idle"}`，其余字段缺省，调用方按 0 / 空串读）、`recording`（正在录制）、`finalizing`（已请求停止，正在排空编码器并写封装尾）、`saved`（录制已完成，文件可播放/分享）、`error`（启动或封装失败，看 `error`）。其余字段仅在 `state != "idle"` 时出现：`elapsedMs` 已录制时长（毫秒；`recording` 期间实时增长，停止后冻结）、`path` 输出 MP4 路径、`width`/`height` 启动录制时给定的远端帧尺寸、`audioTracks` 写入的音频轨数量（仅在有音频轨时出现；单轨为 1，分轨录音为 3 条：混轨 / 远程 / 麦克风）、`error` 最近一次错误文本（无错误为空串）。由 `startRecording`/`stopRecording` 驱动；`closeSession` 在会话移出会话表 / 销毁前调用原生 `recordingRelease` 结束并释放该会话的录制。
- `resize`（Sunshine 专用，可选）表示**正在**按 `requestDesktopSize` 的新尺寸重启串流：`{width, height}` 是目标分辨率。出现该字段时界面可显示「正在按窗口调整分辨率…」；新尺寸的串流 `connectionStarted` 后该字段消失（`resizeSupport` 变为 `"ok"`），重启失败/会话终态时也会消失。
- `streamPaused`（Sunshine 专用，可选，缺省按 `false` 读）：`true` 表示**暂停已受理、续播请求尚未被会话线程领取**（不是「媒体已经拆完」）。此时 `state` 仍是 `connected`、`error` 为「已暂停（应用在后台）」，主机上的应用继续运行（没有发 `/cancel`）；会话线程在等「回前台续播 / 停止 / 换代」，领取续播请求或阶段离开 `connected` 时该字段消失。只在非 2in1 设备上由 EntryAbility 的应用级前后台监听按需调用（PC 后台不受该约束，保持既有行为）。
- `state=failed` 且 `errorCode=fingerprint-mismatch` 时也附带当前观测到的 `fingerprint`（VNC 与 RDP 一致）：它是本次连接中服务端实际出示的指纹，供界面与已信任值对比展示。
- `errorCode` 是枚举；`error` 只用于辅助显示。指纹不一致时 `error` 统一为「服务端指纹与已信任值不一致，已拒绝连接」。
- `errorCode=session-taken-over` 只出现在 RDP：同一 Windows 账号已有另一个远程会话，服务端用 `ERRINFO_DISCONNECTED_BY_OTHER_CONNECTION` 结束了本连接（连接阶段或已连接之后都可能发生）。会话为 `state=failed`，且原生后端**不会自动重连**——自动重连会反过来顶掉另一个窗口，形成两个会话互相接管、最终远端会话不可用的循环。`error` 固定为「该账号的远程会话已被其它连接接管：同一 Windows 账号只允许一个远程会话」，界面提示后由用户手动调用 `reconnectSession`。
- `resizeSupport` 按会话独立维护，重连后复位为 `"unknown"`：`"ok"` 表示服务端已按客户端请求确认/应用过至少一次（VNC：收到 `reasonClient` 的成功答复；RDP：收到与在途请求对应的 `DesktopResize`）；`"rejected"` 只可能来自 VNC（服务端明确拒绝）。RDP 协议没有拒绝应答，请求被忽略时保持 `"unknown"`，界面必须自行超时并停用该会话的自动跟随。
- `pictureBlack`（Sunshine 专用，仅 `state=connected` 时出现）：布尔。视频解码路径在解码回调线程里对每一帧做稀疏亮度采样（每 16 行取一行、每 16 像素取一个点，取 R/G/B 平均并忽略 alpha），平均亮度 < 4 视为黑帧；连续全黑或本次尝试迟迟没有帧达到 3000 ms 时为 `true`，出现任一非黑帧后立即变为 `false`。常见原因是主机控制台上没有可用的登录会话（例如正被另一个远程桌面会话占用，Windows 把控制台会话搬走），界面可据此提示用户去主机上断开远程桌面或重新登录控制台。VNC/RDP 不产生该字段；未连接时不出现（读取方应按 `false` 处理）。

### 分段耗时（`perf`）

`perf` 是所有协议都有的对象：`{windowMs, frames, delivered, decode, convert, pixWait, commit, takeFrame}`，每个 timing 子对象是 `{n, mean, p50, max}`（微秒），表示最近一个 1 秒窗口的摘要；`frames`/`delivered` 是该窗口的提交帧数与 `takeFrame` 交付数。

`protocol="sunshine"` 且 `state=connected` 时，同一个 `perf` 对象里**追加**（不新增重复的 `perf` 键）最近一个 5 秒窗口的视频链路分段耗时，单位毫秒：

| 字段 | 含义 |
| --- | --- |
| `inFps` / `decFps` / `outFps` | 输入（common-c 交付）帧率 / 解码输出帧率 / 实际上屏帧率（`outFps` 由渲染线程统计，窗口内 swap 成功数 / 窗口长度） |
| `netToSubmitMsAvg` | common-c 入队（`enqueueTimeUs`）到 `submitDecodeUnit` 被调用的平均耗时 |
| `submitToOutputMsAvg` | 送进 AVCodec 到对应帧输出回调的平均耗时（按 PTS 配对） |
| `convertMsAvg` | 输出回调里 NV12/NV21 → BGRA 的 libswscale 转换平均耗时 |
| `commitMsAvg` | `commitFrame`（含镜像拷贝）平均耗时 |
| `lagMsAvg` / `lagMsP95` | Buffer 模式：镜像提交时间戳到渲染线程取走该帧的滞后；Surface 模式：帧可用回调到完成 `UpdateSurfaceImage`（见「零拷贝」一节） |
| `captureToSwapMsAvg` / `captureToSwapMsP95` | 端到端延迟：`eglSwapBuffers` 返回到**最近一帧**的主机抓屏时刻（`DECODE_UNIT.presentationTimeUs`）。该字段的时间基是主机 RTP 时钟（`Limelight.h:169-171`「epoch 为主机第一帧抓屏」；common-c 由 RTP 90kHz 时间戳直接换算，见 `RtpVideoQueue.c:158`，并不做主机↔客户端时钟换算），所以客户端用「首包接收时刻 − 该时间戳」的滑动最小值估计两端偏移后再相减（估计值偏低约最小单向延迟）；PTS 无效或结果异常（>2 s 或 < −5 ms）时不采样 |
| `receiveToSwapMsAvg` | PTS 不可用时的退化度量：`eglSwapBuffers` 返回到该帧首包接收时刻（同属客户端单调时钟，`LiGetMicroseconds()` 时间基） |
| `latencySource` | 上一次 5 秒窗口用的时间源：`1` = presentationTimeUs，`2` = receiveTimeUs 退化，`0` = 无样本 |
| `displayBehindMsAvg` / `displayBehindMsP95` | **仅 Surface 零拷贝**：最近解码帧的 PTS 减去「刚显示到屏幕的那一帧」的 PTS（毫秒），即显示端比解码端旧多少。显示帧的 PTS 来自 `OH_NativeImage_GetTimestamp`（`UpdateSurfaceImage` 成功后读取）；真机核实该返回值本身就是输入 PTS（单位微秒，不是纳秒），按这个 PTS 能在输入推送记录里回查到时采样，回查不到时不采样。`displayBehindMsSamples` 是本窗口样本数，无样本时 avg/p95 为 `0` |
| `submitToShowMsAvg` / `submitToShowMsP95` | **仅 Surface 零拷贝**：`eglSwapBuffers` 返回时刻 − 该显示帧送进 AVCodec 的推送时刻。只有 buffer 时间戳能解释成输入 PTS 时才有样本（`submitToShowMsSamples`）；这一组与 `displayBehindMs` 同源，回答「这块真正显示的 buffer 从推入解码器到上屏用了多久」 |
| `bufferAgeMsAvg` / `bufferAgeMsP95` | **仅 Surface 零拷贝**：PTS 回查不到、且时间戳落在 `steady_clock` 微秒的 `[现在−60 s, 现在+1 s]`（即该设备返回的是系统单调时钟）时的回退口径：`eglSwapBuffers` 返回时刻 − 时间戳（微秒），即显示缓冲的年龄。`bufferAgeMsSamples` 是样本数；与 `submitToShow` 互斥（同一次采样只走其中一条） |
| `tsUninterpreted` / `tsDiscarded` | `tsUninterpreted` 是走 `bufferAge` 回退路径（时间戳不是 PTS、被识别为系统单调时钟）的样本数，用来判断设备实际给的是哪种时间戳；`tsDiscarded` 是 PTS 回查失败且不落在单调时钟窗口、或 `\|值\| > 2000 ms` / 符号异常而丢弃的样本数。两者都是本 5 秒窗口计数，结算后清零 |
| `displayDrainedFrames` | **仅 Surface 零拷贝**：本 5 秒窗口内，渲染线程一次醒来把平台队列排空到最新帧时，消费掉但没有上屏的旧帧数（同一批里除最后一帧外都计入）。正常情况下它只在卡顿、帧突发或帧率切换后短暂出现（每批 0~1 帧）；持续大于 0 说明排空正在追平滞后。Buffer 模式恒为 0 |
| `hostClockOffsetMs` | 主机/客户端时钟偏移估计值本身（毫秒）：`hostToClientOffsetUs` 在窗口结算时的值，即最近 240 帧 `(receiveTimeUs − presentationTimeUs)` 的滑动最小值。它会把整条链路上「均匀增大的延迟」抵消掉（`captureToSwap` 因此可能一直很小），所以单独暴露以供观察它是否随会话时间变大。没有任何配对样本或窗口还没有样本时省略。**绝对值没有意义**（主机时间戳以流开始为零点），只有同一条流内随时间的变化有意义 |
| `rxMinusPtsMsAvg` | 本 5 秒窗口内**新增**的 `(receiveTimeUs − presentationTimeUs)` 样本的平均值（毫秒，窗口结束清零；不是滑动最小值，也不是 240 帧存量均值）。窗口内没有新增样本时省略。与 `hostClockOffsetMs` 合看：前者是原始样本均值，后者是最优路径估计 |
| `rttMsAvg` / `rttMsMin` | 网络往返时延（毫秒，`common-c` 的 ENet 统计 `LiGetEstimatedRttInfo`）：`rttMsAvg` 是最近一个窗口的平均 RTT；接口只给 avg 与 variance，`rttMsMin` 取本串流观察到的最小估计 `max(0, avg − variance)`。只能在 `LiStartConnection()` 与 `LiStopConnection()` 之间采样；ENet 统计还没就绪（刚连上/对端不用 ENet）时这两个字段不出现 |
| `perfWindowMs` | 上述 5 秒窗口的实际长度 |
| `videoBytes` / `videoFrames` | **累计**视频计数（本次串流从起流起，不清零不滚动）：`videoBytes` 是送进解码器的 AnnexB 累计字节（含 SPS/PPS/VPS），`videoFrames` 是成功解码并提交给宿主的累计帧数。只有 Sunshine 会话且串流槽存在时出现；码率（字节/秒）由 ArkTS 侧对两次采样做差分计算，原生侧不提供速率 |
| `audioBytes` / `audioPackets` / `audioLostPackets` | **累计**音频计数（同上语义）：Opus 包累计字节数、收到的 Opus 包数（不是解码后帧数）、common-c 用空包标记的丢包数（PLC 次数）。出现条件同上 |

- 这些都是**只读快照**，读取不等待解码或渲染；窗口没有样本时为 `0`。未连接、还没攒满一个 5 秒窗口、或没有挂载原生渲染器时，对应字段为 `0`（`perfWindowMs=0` 表示解码侧尚未发布过窗口）。
- `videoBytes`/`videoFrames`/`audioBytes`/`audioPackets`/`audioLostPackets` 是**累计值**（不是窗口摘要，也不做速率换算）：通过各媒体槽已有的 `stats()` 快照读取，键只在当前连接尝试已创建媒体槽时出现；媒体槽被释放（未 setup / 已停止）时整段省略。速率（码率 / 网速 / 丢包率）由 ArkTS 侧按两次采样的差分计算；重新起流（含自动重连）后计数从头累计。
- 只有 Sunshine 的帧镜像会写提交时间戳（`commitTimeUs`），所以 `lagMsAvg`/`lagMsP95` 只对 Sunshine 有意义；VNC/RDP 不产生这两个字段。Surface 模式下 `convertMsAvg`/`commitMsAvg` 恒为 0（CPU 转换与镜像拷贝都不存在）。
- 后端同时每 5 秒打一条 W 级日志：`sunshine perf: rtt=…/… inputLag=…/… in=…fps dec=…fps out=…fps netToSubmit=…/… submitToOutput=…/… convert=…/… commit=…/… lag=…/… swap=…/… surface=…/… captureToSwap=…/… receiveToSwap=…/… offset=… rxPts=… behind=…/… submitToShow=…/… (avg/p95 ms, latency=pts|recv|none, window=…ms, dropped=…, drained=…, sendCalls=… sendFail=…)`——`rtt` 是 `avg/min` 网络往返时延（取不到时打印 `rtt=n/a` 并在行尾注明 `rtt unavailable`），`inputLag` 是「入队 → `LiSend*` 返回」的平均/P95（原 `sunshine input:` 行已并入本行），三项放在一起便于区分鼠标传递延迟与画面延迟，其中 `swap` 是「取到帧（Surface 模式是完成 `UpdateSurfaceImage`）到 `eglSwapBuffers` 返回」，`surface` 只在 Surface 模式下非 0（帧可用到 swap 返回），`captureToSwap` 是端到端延迟（见上表，`latency` 标明用的是 PTS 还是退化到首包接收时刻）；`offset` 是窗口结算时的 `hostClockOffsetMs`（无样本 `n/a`），`rxPts` 是本窗口新增 `(receiveTimeUs − presentationTimeUs)` 样本均值（无样本 `n/a`），`behind`/`submitToShow` 是 Surface 模式的显示帧年龄（`submitToShowMsSamples > 0` 时出现）；若时间戳实际是系统单调时钟，则这两项换成 `bufAge=<avg>/<p95>`，两者都无样本时该位置写 `n/a`；`drained` 是本窗口内排空到最新帧时消费但未上屏的旧帧数（上表 `displayDrainedFrames`）。渲染线程自己的 `TianguanRender` 统计行也带 `lag=`/`pickupSwap=`/`captureToSwap=`/`receiveToSwap=`（Surface 模式带 `src=surface`/`frameToSwap=`/`swapInterval=`/`drained=`）。这些数字只用于定位瓶颈，不改变任何渲染或解码行为。

### 重新确认服务端指纹

```
forgetTrustedFingerprint(sessionId: string): string
```

- **同步**返回。会话存在时：清空该会话的期望指纹 `expectedPin` 与已观测指纹 `fingerprint`，然后触发一次与 `reconnectSession` 等价的重连（`generation` 递增，正在退避或等待确认的重连立即进行）。下一次连接因没有期望指纹而停在 `state=trust-required`，并带回当前观测到的服务端指纹，由用户再次确认。返回 `OK`；会话不存在返回 `INVALID_SESSION`。
- 对处于 `failed` / `trust-required` / `connected` / `connecting` 等任何状态的会话都允许调用；清 pin 后一律按重连处理。
- **安全含义**：它只让会话重新展示服务端当前出示的指纹，不自动信任任何指纹，也不读写 ArkTS 侧信任库文件。真正建立信任仍必须由用户在界面上确认、界面写入信任库，再由界面调用 `reconnectSession`（该调用在 `trust-required` 状态下才把当前 `fingerprint` 记为信任锚）。因此它不能把「指纹不一致」直接变成「已连接」。

### Sunshine 配对（配对码）

配对由客户端发起，不调用任何提交接口：连接进入 `state=pairing-required` 后，原生侧自动生成 4 位配对码并放在 `pairing.pin`（字符串，保留前导零）；界面直接显示，用户在主机 Sunshine 网页端「PIN」页输入。

- 典型流程：连接 → `sessionStatus` 出现 `state=pairing-required` → 面板显示 `pairing.pin`（第一拍可能先显示「正在生成配对码…」）→ 用户打开主机网页端「PIN」页（通常 `https://<host>:47990/pin`）输入该码 → 主机确认后会话自动进入 `/applist` → `/launch` → `connected`，不需要 `reconnectSession`。
- 配对码 **5 分钟有效**；输错或超时，原生侧自动生成**新的配对码**，相位保持 `pairing-required`，并带 `errorCode="pair-failed"` 与服务端消息；界面刷新显示新码即可，**不需要**重连。
- **主机拒绝本设备证书（重复记录或被禁用）**（Sunshine 2026.9xx 已知问题）：配对第五阶段返回 `Certificate verification failed` / `Client certificate identity is not enabled` 时，`error` 为固定指引：含本设备证书指纹前 16 位，并要求「删掉本设备的全部记录，然后只重试一次」；完整指纹见 `pairing.clientCertSha256`。界面仍以关键字「重复配对记录」识别该分支。这种情况换新配对码没有用：界面应原样显示该 `error`，**不叠加「已更换新的配对码」、不自动重试**；并提示「这是 Sunshine 2026.9xx 的已知问题：请在主机网页端「PIN」页删除本设备的全部记录后只重试一次，每重试一次主机都会新增一条记录」。
- 配对进行期间相位保持 `pairing-required`；离开该状态即表示配对结束（成功、停止或失败）。
- 配对码会出现在状态 JSON 的 `pairing.pin` 中供界面显示；它**不进日志**。
- 本版本配对码完全由客户端生成，界面只负责显示，不需要也没有任何提交接口；旧版「主机网页显示 PIN、客户端输入」的流程已废弃。
- 服务端证书与配对时固定的指纹不一致（Sunshine 的 `PinMismatchError`）：**不再是终态**。原生在进入配对前自动删除本机该主机的旧 pin、换一份本机证书并生成新的配对码；会话进入 `state=pairing-required`，界面展示配对码，用户在主机网页输入即可。若旧包仍返回 `state=failed` + `errorCode="fingerprint-mismatch"`，界面只显示「主机证书已变化，正在准备重新配对…」，不提供任何按钮。证书不匹配仍会拒绝连接，直到自动恢复完成。
- 配对成功后服务端证书与指纹由 native 侧落盘在 `sunshineStateDir`，不经过 ArkTS 信任库；`expectedFingerprint`/`forgetTrustedFingerprint` 只作用于 VNC/RDP 的信任锚，对 Sunshine 无效。
- 连接建立后断线：会话进入 `state=reconnecting` + `errorCode="network"` 并按 1s/2s/4s 退避自动重连（每次重连重新走 `/serverinfo` → `/launch`）；`connected` 期间收到 `generation` 变化（`reconnectSession`）会立即拆流重连。
- 视频用 OHOS AVCodec 硬解：原生渲染器 attach 时走零拷贝 Surface 模式（见「画面」里的说明），否则回退 NV12→BGRA 的 Buffer 模式；音频用 libopus 多流解码 + `OH_AudioRenderer` 播放；`width`/`height` 按协商到的流分辨率出现在状态里。

### 自动重新配对（无需用户操作，只需在主机页输入配对码）

- Sunshine 不提供手动「忘记配对」接口或入口，也不需要在客户端清 pin 或手动重连。
- 进入配对前，原生侧自动删除本机为该主机保存的旧 pin 记录（按主机键，`pins/` 目录下每主机一个单文件：`h-<长度>-<编码主机>.pin`，超长回退 `x-<长度>-<sha256>.pin`），换一份新的本机证书，并生成新的 4 位配对码放进 `pairing.pin`；界面只负责显示，用户在主机 Sunshine 网页端「PIN」页输入。
- 触发自动重新配对的 `pairing.reason`：`not-paired`（尚未配对）、`host-revoked`（主机已移除本设备）、`certificate-changed`（主机证书已变化）、`pair-failed`（上次配对失败，已更换新的配对码）。
- 主机页若因重复记录或本设备被禁用而拒绝本设备证书，自动流程不能清除主机侧记录：按 `error` 指引在主机 PIN 页删掉本设备的全部记录后**只重试一次**；每重试一次主机都会新增一条记录。
- 自动流程只清本机记录，不删除主机侧记录；`fingerprint-mismatch` 不再作为终态，旧包偶发该状态时界面只提示「主机证书已变化，正在准备重新配对…」。

### 主机忙确认（Sunshine）

```
resolveSunshineConfirm(sessionId: string, allow: boolean): boolean
```

- 会话处于 `state=confirm-required` 时，状态 JSON 带 `confirm` 对象（字段见「状态 JSON」）。界面显示「主机正在运行：<runningAppName>」以及「结束并启动」/「取消」两个按钮。
- `allow=true`（结束并启动）：原生侧结束主机上正在运行的应用并启动 `targetApp`，会话离开 `confirm-required`；随后按正常连接流程进入 `connected`（期间可能是 `connecting`/`reconnecting`）。界面在受理后应禁用两个按钮，直到相位变化。
- `allow=false`（取消）：会话以 `state=disconnected`、`errorCode=cancelled`、`error`「已取消：主机正在运行 <名>」结束；界面按用户取消处理（关闭会话页 / 回主列表），**不显示为失败**。
- **30 秒无应答视同拒绝**：`confirm.timeoutMs` 到期且没有调用本接口时，原生侧按 `allow=false` 结束会话，`error` 同上。因此界面不需要自己计时；若用户点得太晚，本接口返回 `false`（相位已结束），随后的状态轮询会带出 `disconnected` + `cancelled`。
- **同步**返回。`true` = 答案已受理；`false` = 会话不存在 / 不是 Sunshine / 当前不在 `confirm-required`（已应答或已超时）。重复调用不会产生第二次副作用。
- 离开 `confirm-required` 时 `confirm` 对象清空；再次进入该相位（例如主机又启动了别的应用）会带新的 `confirm`。

## 画面

```json
takeFrame(sessionId: string, buffer: ArrayBuffer, afterVersion: number, forceFull: boolean): string
```

返回 JSON 元数据，或字符串 `NONE`（无新内容）：

```json
{ "x": 0, "y": 0, "w": 1920, "h": 1200, "version": 119, "generation": 3, "full": true }
```

### 零拷贝（Surface 模式）视频路径

Sunshine 会话在**原生渲染器已 attach** 时走零拷贝路径：AVCodec 用 Surface 模式（`OH_VideoDecoder_SetSurface`）把帧直接渲染进 `OH_NativeImage` 的 `OHNativeWindow`，渲染线程把同一块画面当 OES 外部纹理（`GL_TEXTURE_EXTERNAL_OES` + `samplerExternalOES`，采样坐标乘 `OH_NativeImage_GetTransformMatrixV2`）直接采样上屏。这条路上没有 NV12→BGRA 的 CPU 转换、没有整帧镜像拷贝、也没有每帧 `glTexSubImage2D` 上传。

- **显示滞后与排空**：平台把已经到达的 buffer 按**先进先出**顺序交给 `OH_NativeImage_UpdateSurfaceImage`，每次调用只前进一帧；帧可用回调却是每帧一次。早期实现用一个布尔标志合并回调，两次回调只消费一帧，旧帧从此一直留在平台队列里；此后每来一帧仍然只消费一帧，滞后帧数只增不减（卡顿、帧突发、帧率切换都会加一帧），只有重建串流才清零——这就是「连得越久延迟越高，调整窗口大小重连后恢复」。现在帧可用信号是计数（`pendingFrames`），渲染线程一次醒来最多取 8 帧（超出的放回计数，下一轮立即继续排空），只把最后一帧绘制上屏；常见单帧情况仍是一次 `UpdateSurfaceImage` + 一次 `GetTimestamp`，开销不变。排空时消费但未上屏的旧帧数计入 `displayDrainedFrames`（见 `perf`）与后端 perf 行的 `drained=`。

- **回退**：渲染表面还没 attach（最多等 10 秒）、渲染线程无窗待命（`surfaceLost`）、线程停止 / 退役、或解码器 `SetSurface`/`Configure`/`Prepare` 失败时，视频路径回退到原来的 Buffer 模式，行为与接入零拷贝前完全一致；页面不可见（挂起 / park）**不是**回退条件——线程挂起时仍接受建源命令，建好后重新 park、不取帧不 swap，恢复可见后直接显示。`renderCreateExternalSource` 的拒绝条件是 `stopRequested` / `retiring` / `loopFinished` / `surfaceLost`（表面等待 attach 超过 10 秒或建源命令槽被占用同样返回失败）。日志里写的是 `surface mode (zero-copy)` 还是 `buffer mode NV12`。
- **已知限制**：Surface 模式下没有像素写进 BGRA 帧镜像，所以 `takeFrame`/`copyRegion`/`takeFrameStruct` 在 Sunshine 会话下没有像素可交付（返回 `NONE`；镜像保持全黑，尺寸与状态里的 `width`/`height` 一致，由 `setSourceSize` 更新）；只有原生渲染器（XComponent 呈现）能看到画面。渲染表面重建（`detachRenderSurface` 后重新 `attachRenderSurface`）时，只要渲染线程还持有活着的零拷贝源，线程、EGL 上下文与解码器绑定的生产者窗口都保留——detach 只让线程进入无窗待命，attach 把新表面换绑到同一条线程，画面不等重连即可恢复（见下「原生渲染器 detach（表面身份核对）」）。
- **黑屏检测**：Surface 模式下由渲染线程每 500 ms 把外部纹理画进 32×32 的 FBO 再 `glReadPixels`，按平均亮度判定（< 4 为黑，阈值与 Buffer 模式一致），结果照旧经 `pictureBlack` 字段暴露。
- **统计**：`perf` 的 `convertMsAvg`/`commitMsAvg` 在 Surface 模式下恒为 0（这两段不存在）；`lagMsAvg` 是「帧可用回调 → 完成 `UpdateSurfaceImage`」，`swap` 是「完成 `UpdateSurfaceImage` → `eglSwapBuffers` 返回」，后端 5 秒 W 日志另外多一个 `surface=平均/P95`（帧可用 → swap 返回，含 `eglSwapInterval(1)` 的 vsync 等待）。渲染线程的 `TianguanRender` 统计行在该模式下带 `src=surface` 与 `frameToSwap=`。

- 像素格式固定 **BGRA_8888**，`stride = w * 4`。
- `buffer` 必须至少 `w*h*4`；不足时返回 `ERROR:BUFFER_TOO_SMALL`，不写入。
- `forceFull` 为 true 时返回完整画面。
- `afterVersion` 必须等于上一次成功交付的版本（`takenVersion`，且 `pixEpoch` 一致），否则返回完整画面，而不是局部块。
- 交付基线在 `memcpy` 成功后才推进；`NONE` / `BUFFER_TOO_SMALL` 不推进。

### 原生渲染器 detach（表面身份核对）

```
detachRenderSurface(sessionId: string, surfaceId: string | number, reason?: string): string
```

- 渲染线程**持有活着的零拷贝源**时（Sunshine Surface 模式），detach 只让线程进入无窗待命：切 1x1 pbuffer 保住 EGL 上下文，线程、`OH_NativeImage` 与解码器绑定的生产者窗口都不动；注册表条目保留，下一次 `attachRenderSurface` 把新表面换绑到同一条线程（见 `app/native/render.h`）。其它渲染器（VNC/RDP、Buffer 回退、线程已结束）仍按旧逻辑置停止请求、摘表并异步回收。
- `surfaceId` **优先传 `attachRenderSurface` 收到的那个十进制字符串**（surface id 是 uint64，JS number 在 > 2^53 时会把相邻 id 取成同一个值）；number 形式兼容。
- 裁决在渲染线程的控制锁内按**完整目标集合**进行：待绑请求（`rebindRequested` 且 `pendingSurfaceId == X`）→ 在途换绑（已取走、尚未提交的 `inFlightSurfaceId == X`）→ 重试目标（`retrySurfaceId == X`）→ 已绑定（`boundSurfaceId == X`）。**命中任一即真实销毁**：撤掉指向 X 的待绑/在途请求并把失败回执给还在握手的 attach（`rebindDoneResult=1`）、清掉等于 X 的重试目标、推进 `lostSeq`（在途提交无法清除 `surfaceLost`）。随后按状态处理：X 是当前绑定且持源 → 无窗待命；X 是当前绑定但不持源 → 置停止并异步回收；X 只是待绑/在途/重试目标 → 只撤请求，当前绑定不动（无窗待命中的线程本就处于丢失状态，不会重试 X）。
- X 不命中任何目标且线程还绑着别的活表面（或还有别的目标在等）→ 迟到的旧窗口通知：不置 `surfaceLost`、不停线程、不摘表，日志 `session=… detach surface=… ignored (bound=…)`，返回 `OK:IGNORED`。否则把「当前无窗」当作目标处理：持活源 → 保持无窗待命；无源或线程已不在 → 置停止并异步回收。
- `surfaceId = 0`（或无法解析的字符串）：不做身份核对——把当前绑定（或此刻无窗）当作目标，撤销所有待绑/在途/重试请求，再按是否持源走无窗待命或停止回收。`reason` 只用于日志（`surface-destroyed` / `teardown` / `component-destroyed`）。
- 返回 `OK:DETACHED`（无窗待命 / 已置停止 / 只撤了请求）/ `OK:IGNORED` / `OK:NOT_ATTACHED`（该会话没有渲染器）。

```
requestFullFrame(sessionId: string): string
```

请求一次非增量整屏更新（空闲桌面不会主动推全帧，界面就绪后必须调用一次）。

### 远端分辨率（VNC ExtendedDesktopSize / RDP DISPLAY_CONTROL）

```
requestDesktopSize(sessionId: string, width: number, height: number): boolean
```

- **同步**返回。`true`：已受理并交给会话线程发送；`false`：会话不存在、未连接、不是 VNC/RDP，或尺寸非法。尺寸范围：VNC 为 `[1, 4096]`；RDP 为 `[200, 4096]`（MS-RDPEDISP 的 `Width`/`Height` 允许 `200..8192`，会话镜像沿用 4096 上限，低于 200 的请求直接拒绝，不产生非法 PDU）。
- 原生不在 NAPI 线程写 socket：只记录待发尺寸，由各自会话线程消费。
- **同一时刻只挂起一个未决请求**（两种协议一致）：上一个请求还没得到结果时，新的调用只覆盖「尚未发出」的尺寸，不会并发写出两个请求；重连后待发/在途状态与 `resizeSupport` 一起复位。
- **VNC**：会话线程在协议状态 `NORMAL` 时调用 `CMsgWriter::writeSetDesktopSize()`。ScreenSet 固定为一个屏幕：`id=0`、矩形 `(0,0,width,height)`、`flags=0`。服务端是否支持由 `resizeSupport` 异步报告；若服务端从未宣告 ExtendedDesktopSize，请求会留在待发状态并保持 `"unknown"`。服务端也可能给出近似模式（例如偶数化/最接近的可用模式），`width`/`height` 与交付帧以服务端实际采用的几何为准。
- **RDP**：`PreConnect` 打开 `FreeRDP_SupportDisplayControl` 与 `FreeRDP_DynamicResolutionUpdate`（等同参照客户端的 `/dynamic-resolution`），client-common 加载 `disp` 动态通道；服务端打开 `Microsoft::Windows::RDS::DisplayControl` 并下发 caps 后，会话线程构造单个显示器的 `DISPLAY_CONTROL_MONITOR_LAYOUT`（`Flags=PRIMARY`、`Left=Top=0`、`Width/Height=请求值`、`PhysicalWidth/Height=请求值`、orientation/scale 取协商设置）并调用 `DispClientContext::SendMonitorLayout`。FreeRDP 的 disp 插件会把宽度规整为偶数并夹到 `200..8192`，所以奇数宽度可能以相邻偶数值生效。
- **RDP 的判定**：没有接受/拒绝应答。只有收到 `DesktopResize`（服务端应用了新的桌面尺寸）才把 `resizeSupport` 置 `"ok"`；请求被忽略则一直保持 `"unknown"`，由界面超时判定。`"rejected"` 不会由 RDP 产生。
- **Sunshine（Moonlight）**：分辨率只能在 `/launch` 的 `mode` 里指定，所以调整 = **停流 → `/cancel` → 用新尺寸重新 `/launch` → 重启串流**。参数校验：宽高必须为**偶数**、范围 **16–7680**、宽高比不超过 **4:1**（任一方向），否则返回 `false`。会话线程每 200 ms 取一次请求槽：与当前流尺寸相同则直接 ack；不同则立即 `state=reconnecting` 并出现上面的 `resize` 字段，停止当前媒体（**不发 `/cancel`**）后按新尺寸重启。**续播优先**：直接 `GET /resume`（appid 不变、`mode=新WxHxFPS`、码率按下面的公式），用返回的 `sessionUrl0/rikey/rikeyid` 起新流——实测停流→首帧约 11.4 s 且没有 RTSP 失败；`/resume` 失败（HTTP 非 200、`nv_status_code` 4xx、超时等）才退回原路径「`/cancel` → 等空闲 → `/launch`」，并保留陈旧会话清理逻辑。走哪条路径与耗时都打 W 级日志。处理期间到达的新请求只覆盖待发槽（最后一个生效），下一次轮询会再处理。码率按像素同比、带 0.8 次幂与编码系数缩放：
`new = baseBitrate × ((w×h) / (baseW×baseH))^0.8 × (HEVC ? 0.7 : 1.0)`
（base 取 `sunshineWidth/Height/Bitrate`），四舍五入到 1000 kbps 后钳在 **15000–80000 kbps**；帧率与编码格式不变。HEVC 判定取**当前流实际协商到的视频格式**（视频 setup 的 `videoFormat` 落在 `VIDEO_FORMAT_MASK_H265` 内即算，含 Main10），首次协商前按「自动且设备有 HEVC 硬解」处理。以 1080p / 20 Mbps 为基准的示例：1440p HEVC ≈ 22 Mbps、4K HEVC ≈ 42 Mbps、1440p H.264 ≈ 32 Mbps、720p（无论编码）回落到下限 **15 Mbps**。整个调整计入本次会话，不计入「主机结束且无画面」的自动重连次数。
- **Sunshine 的 ack 语义与 RDP 一致**：会话线程「取到」请求时把它标记为 in-flight（`desktopAwaiting`），此时可以再接收新请求但只保留最后一个；正 ack 是新尺寸的串流重新 `connectionStarted`（没有服务端应答），`resizeSupport` 由 `"unknown"` 变 `"ok"`；重启失败/会话终态只清 in-flight 与 `resize` 字段，`resizeSupport` 保持 `"unknown"`，由界面超时判定。
- VNC、RDP 与 Sunshine 都用同一个 `resizeSupport` 字段，因此页面无需按协议分支读取。

### 应用前后台与串流暂停（Sunshine）

```
pauseSunshineStream(sessionId: string): boolean
resumeSunshineStream(sessionId: string, windowVisible?: boolean): boolean
```

- **为什么**：手机等非 2in1 设备上，应用整体退到后台约 8 秒后系统会施加后台网络约束并冻结进程（应用没有长时任务），串流套接字被本机中止（`errno 103`），串流以错误终止、回前台才重连。监听由 **EntryAbility** 在 `onCreate` 里注册、`onDestroy` 里注销（`ApplicationContext` 的 `applicationStateChange`），因为会话可以比页面活得久（「气泡 → 主列表 → 打开」期间 Session 仍在、Remote 已销毁）；页面自己不再注册监听，只在 `onPageShow` 和状态自愈分支里读进程级 `AppStorage` 前台标志做兜底。**页面可见性（`onPageShow`/`onPageHide`）不能代替应用前后台**：「气泡 → 主列表」也会让会话页隐藏，但应用仍在前台，不得暂停。后台/前台事件对**所有活会话**逐个调用这一对接口（原生按 `protocol == "sunshine"` 过滤），同一事件只由 EntryAbility 发请求。
- **最新意图随会话存活**：原生在会话级记 `appInBackground`（desk 锁）。`pauseSunshineStream` **无论当前相位是否允许暂停**都先记住「在后台」，只在 `state=connected` 且没有暂停/续播排队时返回 `true`（真正排入暂停）；`resumeSunshineStream` 先记住「在前台」，只有已暂停且未排续播时返回 `true`。相位变化只清 `streamPaused/pausePending/resumePending`，**不清 `appInBackground`**；会话结束才清。
- **后台期间不发起新流 / 不 cancel+launch**：尝试循环顶部先检查 `appInBackground`，在后台就等回前台（100 ms 轮询，stop 可打断）再继续；**每一次实际 `/resume` 发包前（首次与每次重试）**都在会话层复核停止/代次/前台意图：后台 → 置 `streamPaused`、返回「保持暂停」并转暂停等待，绝不发请求；`/resume` 成功、暂停续播失败回退、分辨率续播失败回退、以及新流连上的 `connectionStarted` 都复核这个意图。后台时**不发起新流、不发 `cancel + launch`**；连接/续播途中转后台会回到暂停等待，连上瞬间才发现后台则立刻按暂停处理（只做一次锁内 `confirmForeground`：为假即登记 `streamPaused` 并拆流，为真就照常继续，不会等一个已经错过的前台事件）。
- **撤销未消费的续播**：会话线程领取续播请求时若 `appInBackground` 仍为真，丢弃该请求、保持 `streamPaused=true` 并打日志（快速「后台→前台→后台」不会在后台完成 `/resume`）。
- **续播凭据带代次**：`/resume` 成功后返回的 `sessionUrl0/rikey/rikeyid` 连同当时的 generation 一起缓存；起流前与当前会话 generation 比对，不等（例如在后台等待期间用户手动重连）就丢弃凭据并走新的 attempt，绝不跳过 `beginAttempt` 取旧代。
- **同步**返回。`pauseSunshineStream` 只在会话为 Sunshine、`state=connected` 且当前没有暂停/续播时返回 `true`（排入暂停），其余情况返回 `false`（只记意图、不排请求）；`resumeSunshineStream` **无论 `windowVisible` 如何都先清后台意图**（否则连接中的会话会被后台闸门卡住），只有已暂停、没有在途续播且 `windowVisible` 为真时才排续播并返回 `true`；`windowVisible=false`（会话页已销毁、没有 surface）时保持暂停并返回 `false`，等用户点「打开」后由页面在表面就绪时以默认 `windowVisible=true` 续播，避免无 surface 时落入 Buffer 模式。
- **暂停**：会话线程在 200 ms 轮询里取走请求，按与分辨率调整相同的顺序停止媒体（`LiStopConnection` → 解码器销毁 → 外部源释放），**不发 `/cancel`**；会话保持 `state=connected`，`streamPaused=true`，`error` 为「已暂停（应用在后台）」。暂停期间会话线程等「续播请求 / 停止 / 换代」（100 ms 轮询，语义同 `waitForReconnect`）。`streamPaused` 的语义是「暂停已受理、续播请求尚未被会话线程领取」，不是「媒体已经拆完」。
- **续播**：走与分辨率调整相同的路径——专用 15 s client 的 `/resume` + 有限重试（`resumeWithRetry`），成功后用返回的 `sessionUrl0/rikey/rikeyid` 起新流（尺寸与码率不变）；`/resume` 失败才回退「`/cancel` → 等空闲 → `/launch`」。会话线程领取续播请求时清除 `streamPaused`，续播期间 `state=reconnecting`（`error`「正在恢复串流…」），新流 `connectionStarted` 后回到 `connected`。
- **真实终止优先**：主机终止与暂停请求同时到达时，会话线程取到暂停后立刻再读一次真实终止；已终止则丢弃这次暂停、沿真实终止路径返回（`appInBackground` 仍在，下一次连上会再按暂停处理）。`LiStopConnection()` 自身不会触发终止回调（common-c 在入口置 `alreadyTerminated`），本地主动停流不会被误判成对端终止。
- **续播异常出口也服从 stop/换代**：`/resume` 成功、重试耗尽后的最终失败、其它异常在产生 cancel/continuation 副作用之前复核 stop / generation / 前台意图。stop → 丢弃结果、走关闭清理（尽力 `/cancel`）；换代 → 不 cancel、不领 continuation，直接进入新 attempt；后台 → 「保持暂停」。退避用的 `sleepUnlessStopped` 在**手动换代**时也会返回 false，这里按 `stopRequested` 区分：停止才是 Stopped，否则是 Restarted（丢弃、不 cancel、进新 attempt）。重试的硬截止放在每次非首次实际发包前（睡醒后 `now >= deadline` 就不再发）；`now + 500ms >= deadline` 也在失败时提前结束。**指纹不匹配（PinMismatchError）由两个续播调用边界统一接住**：先裁决 stop/换代，有效代先按「本次尝试走到过 `/launch` 就尽力 cancel」补一次 `/cancel`（证书已换时多半失败，失败只记日志），再进入 `failed/fingerprint-mismatch`（与首连相同的重新配对提示），绝不降级为 `cancel + launch`，也不允许异常逃出会话线程（否则 `std::thread` 会 terminate）。
- **暂停期间用户断开**：按既有规则尽力发 `/cancel`。**暂停期间 `reconnectSession` 换代**：放弃暂停，直接开始新一轮尝试（不复用被暂停的会话）。
- 只改 ArkTS 侧调用条件（`deviceType !== '2in1'`）：PC（2in1）后台不受该约束，保持既有行为不变。原生接口本身不区分设备类型。

### 视图变换（缩放/平移）

```
setViewTransform(sessionId: string, zoom: number, panX: number, panY: number): string
```

- `zoom` 是相对 contain 适配的倍数，默认 `1.0`，原生夹到 `[1, maxZoom]`（当前 `maxZoom=4`），不能缩到比窗口小。
- `panX`/`panY` 单位是 surface 像素，相对居中位置的偏移。内容在某个轴上仍不大于 surface 时该轴忽略 pan（保持居中）；内容大于 surface 时夹在 `[surface-content, 0]`，不会拖出空白。夹取使用当前 surface 的实际尺寸（每帧 `eglQuerySurface`），旋转/改窗口后自动重新夹。
- 返回 `OK`，或 `ERROR:NO_RENDERER` / `ERROR:INVALID_ARGUMENTS`。
- 改视图后会重绘已上传的纹理一次，即使远端没有新帧。

几何的唯一真源是原生：`renderStats(sessionId)` 返回实际绘制矩形，界面必须用它做输入映射，不得自行按 contain 复算：

```json
{ "contentLeft": 40, "contentTop": 0, "contentScale": 1.125, "contentScaleY": 1.125,
  "contentW": 2160, "contentH": 1350, "zoom": 2.0, "panX": -120.0, "panY": 0.0,
  "maxZoom": 4.0 }
```

- `contentLeft`/`contentTop`：绘制矩形左上角（surface 像素，左上原点）。
- `contentScale = contentW / texWidth`，`contentScaleY = contentH / texHeight`；远端坐标 `remoteX = (x - contentLeft) / contentScale`，`remoteY = (y - contentTop) / contentScaleY`。
- `zoom`/`panX`/`panY` 是实际生效值（zoom 已夹、pan 已按当前 surface 夹）。
- `renderStats` 原有字段（state/fps/width/height/texWidth/texHeight/…）含义不变。Canvas 回退路径（`USE_GL_RENDER=false`）没有原生渲染器，不提供这些字段，也不支持缩放。

### 光标

```
copyCursor(sessionId: string, buffer: ArrayBuffer): string
```

- 把该会话当前光标图像（**RGBA_8888**，`stride = w * 4`；尺寸与热点见状态 JSON 的 `cursor`）拷进 `buffer`，返回 `OK <字节数>`。
- 无光标（`cursor.blank=true` 或尚未收到形状）时返回 `OK 0`，按空串 / `NONE` 处理。
- `buffer` 至少 `w*h*4`；原生只写入实际光标字节数，不会超出容量。
- 与状态 JSON 的 `cursor.version` 配合使用：版本不变说明形状未变，不必重复取；版本递增时再取一次。
- 单参数旧形式 `copyCursor(buffer)` 仍等价于「默认会话」。

## 输入

```
sendPointer(sessionId: string, x: number, y: number, mask: number): string
sendKey(sessionId: string, keysym: number, pressed: number): string
sendText(sessionId: string, text: string): string
releaseSessionInput(sessionId: string): string   // 释放按键/按钮并清指针与按键队列；剪贴板待发项保留
```

- 返回 `QUEUED`、`COALESCED`、`NOT_CONNECTED`、`NOT_READY`、`INVALID_SESSION`。
- 纯移动（`mask == 0`）可合并为最新位置；按下/抬起/滚轮不得静默丢弃。
- `sendText`：把已组好的文本（手机输入法上屏的结果）按按键输入发往远端。VNC 逐码点发 Unicode keysym 按下并立即抬起；RDP 逐 UTF-16 码元发 Unicode 键盘事件；Sunshine 整串发一次 UTF-8 文本事件。返回 `QUEUED` / `INVALID_SESSION` / `NOT_CONNECTED` / `FAIL text: …`（空文本、超过 64 KiB、非法 UTF-8）。入队前过滤 NUL 字节；`releaseSessionInput` 与重连时与按键同样丢弃。文本内容不会写入任何日志。

### 触摸注入（RDP 触控屏模式）

```
sendTouch(sessionId: string, phase: number, id: number, x: number, y: number): string
```

- **RDP 专用**，走 MS-RDPEI 触摸通道。会话页「触控屏模式」开启时，单指触摸经此接口发给远端；关闭时页面完全不调用它，触摸走原来的鼠标式路径。
- `phase`：`0` = 按下、`1` = 移动、`2` = 抬起（用户正常抬手）、`3` = 取消。`3` 调 `RdpeiClientContext::TouchCancel`（写 `RDPINPUT_CONTACT_FLAG_UP | RDPINPUT_CONTACT_FLAG_CANCELED`），用于「这根手指被本地手势接管 / 模式切换」：双指捏合时第一指已经注入的按下不会因此被远端读成一次完整单击。正常抬手用 `2`（TouchEnd）。
- `id`：RDPEI 的 externalId，取值 `0..254`。它只是 FreeRDP 记在内部触点槽位旁边的标签（`rdpei_contact()`），`0` 本身合法；线上 PDU 里的 contactId 是槽位下标，由 FreeRDP 分配，不是这个 id。页面把 ArkUI 的 `TouchObject.id` 映射为 `rawId + 1`（`1..254`）。`x`/`y` 为远端桌面像素，越界由原生层夹到画面内。
- 返回 `QUEUED` / `COALESCED`（同一指连续移动合并为最新位置）、`NOT_CONNECTED`、`NOT_READY`（RDPEI 通道尚未建立）、`UNSUPPORTED`（非 RDP 会话）、`INVALID_SESSION` 或 `FAIL touch: …`（phase/id 越界）。按下与抬起永不合并、不会被队列裁剪。
- 通道未建立时返回 `NOT_READY` 并丢弃事件，**不会**退化成鼠标左键点击；页面收到 `NOT_READY` / `UNSUPPORTED` 后把本窗口降级为鼠标式触摸并提示一次，开关偏好不因此改写，下一次开窗重试。通道建立/断开时原生分别回调 `setTouchChannelReady(true/false)`。
- 原生启用方式：`preConnect` 里 `FreeRDP_MultiTouchInput = TRUE`，client-common 据此把 `rdpei` 动态通道加进通道表；通道接口在 `rdpeiChannelConnected` 里保存、`rdpeiChannelDisconnected` 里清空（本客户端不经过 `freerdp_client_OnChannelConnectedEventHandler`，`rdpClientContext::rdpei` 始终为 NULL，因此不能用 `freerdp_client_handle_touch()`——它在通道缺失时会退化成左键点击）。
- 依赖 FreeRDP 上游补丁：`scripts/patches/freerdp-3.9.0-rdpei-11955.patch`（上游 PR #11955 + 0c87a5dd 回移）修正 `rdpei_add_contact()` 在 20 ms 合帧窗口内覆盖 DOWN/UP 的问题，并由 `scripts/build-rdp-deps.sh` 在构建依赖时应用。

### 主机光标（本地光标模式）

```
setRemoteCursorHidden(sessionId: string, hidden: boolean, force?: boolean): boolean
```

- **Sunshine/Moonlight 专用**。Sunshine 的光标编在视频里，跟随延迟等于视频链路；隐藏主机光标后由客户端显示本地系统光标。切换方式是发送 Sunshine 快捷键 **Ctrl+Alt+Shift+N**（`src/input.cpp` 的 `apply_shortcut` 翻转主机全局 `display_cursor`，且该组合键不传给桌面）。注意必须**真实按下/抬起修饰键**（`Ctrl↓ Alt↓ Shift↓ N↓ N↑ Shift↑ Alt↑ Ctrl↑`，每步 `LiSendKeyboardEvent`）：Sunshine 的 `shortcutFlags` 由修饰键本身的按下/抬起事件维护，只发一个带修饰位标记的 N 键不会触发快捷键、N 还会被传给桌面。
- `force` 可选，默认 `false`：**界面开关点击时传 `true`**——不与本地记录比较，**总是**发送一次切换序列（记录可能已与主机状态相反，比较会让开关永远对不上），发送成功后把记录设为目标值；缺省/`false` 是自动对齐语义（连接时用）：记录与目标相同就不发，不同才发。
- **同步**返回。会话已是目标状态（仅 `force=false`）→ `true`（不发送；同时取消尚未发出的反向请求）；请求被受理 → `true`（组合键由后端输入线程在 ~2 ms 内发出，发送成功后 `remoteCursorHidden` 才更新）；会话不存在 / 非 Sunshine / 未连接 → `false`（未连接时仍记录「期望状态」，连接建立后补发一次）。
- 状态是**主机进程级、跨会话保持**的，客户端无法查询：原生只记录，ArkTS 负责持久化到连接条目并通过 `sunshineHostCursorHidden` 传回。**Sunshine 重启后会回到「显示」**；记录与真实状态不一致时（例如「开本地光标时远端光标仍在」「关本地光标时看不到任何光标」），用 `force=true` 点一次远端光标开关即可对齐（先按该开关的期望值调用，记录会被校正）。
- 发送与前后状态均打 W 级日志；不涉及 PIN/密钥。

- **Sunshine 输入低延迟**：输入线程每 **2 ms** 轮询一次共享队列（条件唤醒尚未接入，2 ms 即兜底上限），`drainInput` 内逐条同步调用 `LiSend*`，返回后立刻处理下一条，不做攒批或额外 sleep。绝对坐标用 `LiSendMousePositionEvent(x, y, 流宽, 流高)`，参考尺寸取**当前流**的最新值（分辨率调整后随视频 setup 更新）。同 mask 且非 boundary 的尾部移动才会合并（保留最新位置与时间戳），按下/抬起/滚轮等 boundary 事件永不合并或丢弃。该平均/P95 以 `inputLag=` 与 `sendCalls=`/`sendFail=` 的形式并入上面的 `sunshine perf:` 5 秒行（不再单独打 `sunshine input:` 行）：`inputLag` 是「入队 → `LiSend*` 返回」的间隔（`QueuedInput` 带 `steady_clock` 入队时刻），`sendFail` 单独统计 `LiSend*` 返回非 0（如 -2 输入流未就绪）的次数。

### 音频禁止（Sunshine / RDP）

```
setAudioMuted(sessionId: string, muted: boolean): boolean
```

- **Sunshine / RDP 专用**。记录会话级「音频禁止」标记；`true` = 会话存在且协议是 `sunshine` / `rdp`，`false` = 会话不存在或协议是 VNC（什么都不做）。未连接时调用同样返回 `true`：标记已记录，之后每次连接尝试都按它来。
- 标记默认 `false`（音频开启），原生只把它存成**会话级**标记：重连/换代不重置，也不是 `createSession` 的 option。**按连接的持久化在 ArkTS 层**——开关状态写入连接记录的 `audioMuted`（`connections.json`），打开该连接时在 `createSession` 之后立即调用 `setAudioMuted(sessionId, 记录值)`；原生接口在未连接时调用也会记录标记，之后每次连接尝试都按它来，旧记录 / 缺省字段按 `false` 处理。状态 JSON 的 `audioMuted` 在两种协议下**恒输出**（与连接状态无关），VNC 不输出该键。
- 静音语义：音频包照常接收、解码（Sunshine 的 Opus 解码器状态保持连续，恢复时无痕），只是本地输出静音——Sunshine 与 RDP 的写回调都整块补静音并丢弃环内积压数据，不累计播放/欠载统计（RDP 的 Play/解码照常入环，恢复后不会先播陈旧 PCM）。运行中切换在一个音频包间隔内生效。

### RDP 锁定状态同步

```
syncRemoteLockState(sessionId: string, capsLock: boolean, numLock: boolean): string
```

- 同步返回 `OK` / `INVALID_SESSION`（会话不存在）。
- RDP：把 `capsLock` / `numLock` 作为**绝对状态**，由会话线程通过 FreeRDP 的 Client Synchronize Event（`freerdp_input_send_synchronize_event`，toggleFlags 含 `KBD_SYNC_CAPS_LOCK` / `KBD_SYNC_NUM_LOCK`）发给远端。调用方在 NAPI 线程只登记新值，不写 socket；新值覆盖尚未发送的旧值；若当前未连接，最新值保留到下一次连接进入事件循环后发送。本调用不改变本机状态，也不等待远端确认。
- RDP 上 CapsLock（`0xFFE5`）与 NumLock（`0xFF7F`）的键事件不再转发（静默忽略：不产生扫描码、不计入未映射丢键数、不打丢弃日志）；远端锁定状态只由本接口设置。ScrollLock 仍按原样转发。
- VNC：不做任何事，返回 `OK`（RFB 直接发送 keysym，没有锁定状态 PDU）。

## 手柄（Sunshine）

```
sendGamepadState(sessionId: string, buttons: number, leftTrigger: number,
                 rightTrigger: number, leftStickX: number, leftStickY: number,
                 rightStickX: number, rightStickY: number): boolean
releaseGamepad(sessionId: string): boolean
releaseGamepadButtons(sessionId: string): boolean
```

- **Sunshine/Moonlight 专用**。`buttons` 是 Moonlight 按钮位图，按 **32 位无符号**读取（ArkTS 用 `number | 0` 传）；扳机 `0–255`、摇杆 `-32768…32767`（原生钳位）。非 Sunshine / 未连接返回 `false`，不排队。
- `LiSend*` 输入 API 线程安全、内部排队，所以 NAPI 线程**直接调用**即可，无需另起线程；同一节拍内多次调用自然只保留最新一条。
- 首次收到某手柄的状态时先发 **arrival**：`controllerNumber=0`、`activeGamepadMask=0x0001`、`LI_CTYPE_XBOX`、支持键 `A|B|X|Y|UP|DOWN|LEFT|RIGHT|LB|RB|PLAY|BACK|LS|RS|SPECIAL`、能力 `LI_CCAP_ANALOG_TRIGGERS|LI_CCAP_RUMBLE`；随后用 `LiSendMultiControllerEvent(0, 0x0001, buttons, lt, rt, lx, ly, rx, ry)` 发送状态。**与上次完全相同的状态不重复发送**。
- `releaseGamepad`：发送 mask=0 的空 MC 事件并清「已到达」标记（真正结束串流时调用：断开 / 离开 connected / 换代 / 页面销毁前；窗口失焦 / 页面隐藏 / 按键取消不调用）；会话停止/断开/换代时若已到达也会自动补发一次移除。
- `releaseGamepadButtons`：**只抬键**，发送中性状态（`LiSendMultiControllerEvent(0, 0x0001, 0, 0, 0, 0, 0, 0, 0)`，掩码保留、按键/摇杆归零）并**保持「已到达」为真**，虚拟手柄不被移除；窗口失焦 / 页面隐藏 / 按键取消时调用，下次手柄输入不会重新发 arrival。控制器尚未 arrival 时**什么都不发**（绝不触发 arrival），已到达但上次状态本就全 0 时也不重发。返回 false 表示当前没有可用的输入流或发送失败。与 `releaseGamepad` 的分工：前者保留虚拟手柄、只把状态归中（串流仍在运行时用）；后者声明移除（真正结束串流时用，下次手柄输入会重新 arrival）。
- 按钮位图：`A=0x1000 B=0x2000 X=0x4000 Y=0x8000`、`UP=0x1 DOWN=0x2 LEFT=0x4 RIGHT=0x8`、`LB=0x100 RB=0x200`、`PLAY=0x10 BACK=0x20`、`LS=0x40 RS=0x80`、`SPECIAL=0x400`。ArkTS 侧负责把鸿蒙键码（实测 USB Xbox Series：2301/2302/2304/2305/2307/2308/2311/2312/2313/2314/2315、2012–2015）映射成这些位，摇杆用 X/Y/Z/RZ（±1）、扳机用 BRAKE/GAS（0–1）换算到上述范围。
- **无震动输出**：主机下发的 `rumble` / `rumbleTriggers` 回调只打 W 级限频日志（鸿蒙侧没有把 Moonlight 震动语义传给手柄的通道），不会实际震动；能力位仍声明 `LI_CCAP_RUMBLE` 以免游戏禁用相关特性。
- 日志：arrival/removal 各一行 W 级；每 5 秒汇总 `sunshine gamepad: updates=N lastButtons=0x…`。

## 剪贴板

| 接口 | 说明 |
|---|---|
| `setClipboard(sessionId: string, text: string): string` | 把本地文本作为 ClientCutText 发给服务端。 |
| `takeClipboard(sessionId: string): string` | 取走服务端最近一次 ServerCutText 的文本并清空；无内容返回空串。 |
| `takeClipboardOrNull(sessionId: string): string \| null` | **ArkTS 包装层提供**（`diag/SessionApi.ets`）：原生只导出 `takeClipboard`，包装层在它抛错或返回非字符串时给 `null`，并保持原有「空串 = 确实没内容」的语义。调用方必须区分两者：`null` 时不得推进已消费版本，应下一轮重试。 |

- 仅支持纯文本；`\n` 与 `\r\n` 归一化为 `\n`。
- 服务端送来的文本长度上限 1 MiB，超出截断并在状态 JSON 记 `clipboardTruncated: true`。

## 兼容性

旧的单会话接口（无 `sessionId`）在过渡期保留，等价于「默认会话」，但新界面不得依赖。
