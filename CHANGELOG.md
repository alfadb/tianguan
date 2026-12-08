# 更新日志

本项目遵循 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/) 的风格，版本号采用[语义化版本](https://semver.org/lang/zh-CN/)。

## 未发布

新增第三种协议 Sunshine（Moonlight 客户端，服务端为 Sunshine），并补上获取上游的脚本与 host 侧实验目录。2026-11-28 补上零拷贝呈现、跟随窗口分辨率、光标开关、手柄与延迟度量；同日修复零拷贝会话重开/表面重建后的黑屏与分辨率续播的 `/resume` 连锁，并新增非 2in1 设备的退后台暂停 / 回前台续播。2026-11-29 补上配对信任第一批：pin 记录改为按主机建键、TLS 闸门 fail-closed，配对码改由客户端生成，并把配对恢复改为全自动（删本地旧记录 + 按主机换新客户端证书），主机重复配对记录（Sunshine 2026.906+，上游 #5696）不再锁死本设备。2026-11-29 第二批补上取消权限与会话归属：不再自动取消不是本会话建立的主机会话（新增 `confirm-required` 确认卡片与 `resolveSunshineConfirm`），同一主机只保留一个会话窗口，首连 `/launch` / `/resume` 超时放宽到 30 秒、RTSP「主机未就绪」改为独立 90 秒预算。2026-11-29 末一轮把会话悬浮球的径向菜单改为「最小化 / 全屏 / 设置 ▸ / 关闭」（「断开」改名「关闭」），光标开关收进「设置」二级并新增信息面板与手机横竖屏切换。2026-12-08 把主环再改为手机「键盘 / 设置 ▸」、平板「键盘 / 全屏 / 设置 ▸」、PC「全屏 / 设置 ▸」（删除最小化 / 主列表 / 关闭），并新增手机 / 平板系统软键盘与整串文本发送（`sendText`，VNC / RDP / Sunshine 三协议）。

### 新增

- Sunshine/Moonlight 协议：首次连接用客户端生成的 4 位配对码配对，配对后固定服务端证书指纹，主机换证书或移除本设备时自动重新配对；连接表单提供流畅 / 均衡 / 高清 / 超清四档画质与自定义（宽、高、帧率、码率、H.264/HEVC）；视频经系统 AVCodec 硬解 H.264/HEVC（8-bit）后与 VNC/RDP 共用 EGL/GLES 渲染路径；音频为 Opus（libopus → OH_AudioRenderer）；键鼠按绝对鼠标与物理按键转发；强杀应用后重连可自动接管服务端残留会话。
- 新增 `experiments/sunshine-core/`：host 侧配对、取会话参数与拉流的复现实验。
- Sunshine 视频零拷贝（2026-11-28）：AVCodec 以 Surface 模式把帧直接渲染进 `OH_NativeImage` 的外部纹理，渲染线程按 OES 纹理采样上屏，不再做 CPU 转换、镜像拷贝与逐帧上传；渲染表面未就绪、窗口隐藏或解码器 `SetSurface` 失败时回退原 Buffer 模式。实测 3000×2000 全屏下 CPU 转换 25.6 ms→0、送解码到出帧 P95 82–94 ms→4–5 ms。
- Sunshine 跟随窗口分辨率（2026-11-28，默认开、可关）：内置 74 条主机模式表，按「黑边面积最小 + 缩放接近 1:1」为目标窗口选档，拖动 / 最大化 / 全屏后防抖 700 ms 触发；原生停流后以新分辨率续播（`/resume`，失败才回退 `cancel` 重启），从 resize 请求到新流首帧 11.7–12.5 秒（此前约 20 秒）；码率按像素比 0.8 次方缩放、HEVC 再乘 0.7，钳 15–80 Mbps；调整期间状态 JSON 带 `resize`、界面显示「正在按窗口调整分辨率…」。主机需开启 `dd_configuration_option`。
- Sunshine 黑屏提示与自动重连（2026-11-28）：画面持续全黑 3 秒经 `pictureBlack` 提示「主机控制台可能没有登录会话」；主机结束串流时，终止前画面不足 3 秒则按 2/4/8 秒退避自动重连最多 3 次，已稳定出画则停在断开并显示「连接已断开：主机结束了串流」。重连走 HTTPS 快路径并缓存应用 ID。
- Sunshine 光标开关（2026-11-28）：「远端光标」（默认开，主机把光标画进画面）与「本地光标」（默认关，实验性）两个独立开关；切换远端光标时总是向主机发送一次 Ctrl+Alt+Shift+N，连接时按记录自动对齐，记录错位时点一次开关即可（`setRemoteCursorHidden(force)`）。
- Sunshine 手柄（2026-11-28）：有线与蓝牙 Xbox Series 手柄透传，主机侧表现为虚拟 Xbox 360 手柄（ViGEm）；支持按键、双摇杆（12% 径向死区）、模拟扳机、十字键与 View / Menu / Xbox 键，会话窗失焦或断开时声明移除。未实现震动。
- Sunshine 延迟度量（2026-11-28）：`perf` 追加 5 秒窗口的 `rttMsAvg` / `rttMsMin`、输入入队延迟与抓屏到上屏延迟（`captureToSwap` / `receiveToSwap`）；「低延迟呈现」（不等垂直同步）实测无收益，默认关。
- Sunshine 气泡径向菜单改为两级（2026-11-28）：主环最小化 / 全屏 / 光标▸ / 断开，二级为本地光标 / 远端光标；图标改用系统 Symbol 字形，像素级居中复测 ≤1 px；VNC / RDP 菜单不变。
- 非 2in1 设备前后台暂停 / 续播（2026-11-28）：应用退到后台时暂停 Sunshine 串流、回前台续播（`pauseSunshineStream` / `resumeSunshineStream`，状态 JSON `streamPaused`）。退后台后系统会施加后台网络约束并冻结进程，约 8 秒后串流套接字被中止（错误码 103）；暂停不发 `/cancel`、会话保持 `connected`，后台期间不发起控制面请求，回前台走与分辨率调整相同的 `/resume` 路径。PC（2in1）行为不变。
- 配对改为全自动恢复（2026-11-29）：删除全部手动「忘记配对」入口（卡片菜单项、指纹不匹配面板按钮与 `forgetSunshinePairing` API）。本机没有可信记录、已认证 HTTPS 返回 401/403（主机移除本设备）、服务端证书与本地记录不符（主机重装或换证书）三种情况走同一条路径：自动删除该主机的本地旧 pin、按主机生成新的客户端身份证书（不影响其它主机）、显示新配对码进入配对，用户只需在主机网页「PIN」页输入；状态 JSON 新增 `pairing.reason`（`not-paired` / `host-revoked` / `certificate-changed` / `pair-failed`），面板显示对应原因行。指纹不匹配不再是终态（连续 4 次自动恢复仍不符才报 `protocol`）。每次自动换码重试也换证书，因此主机重复记录缺陷（上游 #5696）不再锁死本设备。已配对主机继续用全局身份，升级不触发配对。
- 主机忙确认卡片与 `resolveSunshineConfirm`（2026-11-29）：主机上正在运行的应用不是本会话建立的时，会话进入 `state=confirm-required`，窗口中央弹确认卡片「主机正在运行：<名>」+「结束并启动」/「取消」，30 秒无应答视同拒绝；只有「结束并启动」才发一次 `/cancel` + `/launch`，取消或超时以 `disconnected` + `errorCode=cancelled` 结束且不发 `/cancel`。状态 JSON 新增 `confirm` 对象（`kind`、`runningApp(Name)`、`targetApp(Name)`、`timeoutMs`）；NAPI 新增同步接口 `resolveSunshineConfirm(sessionId, allow)`。
- 会话信息面板（2026-11-29）：径向菜单「设置」二级的「信息面板」开关在画面左上角显示一块指针穿透、不影响光标逻辑的小面板（默认隐藏；2026-12-08 起开关状态按连接持久化，见「变更」）。行：本地 / 远程分辨率、渲染帧率；Sunshine 会话状态带数据时再加码率（送进解码器的视频字节按 ≥1 s 差分 ×8，解码输入字节的近似）、网速（视频 + 音频字节差分 ×8）与延迟（ENet 估计 RTT，原生每 5 s 采样）；VNC / RDP 只有前三行，速率未算出时显示「—」。
- 手机横竖屏切换（2026-11-29）：径向菜单「设置」二级的「横竖屏」按当前画面方向调窗口 `setPreferredOrientation` 切到另一方向并保持（没有「恢复自动旋转」的第三态，切回需再点一次），旋转后沿用既有画面重排与分辨率跟随；失败只记日志并提示「横竖屏切换失败」。
- Sunshine 串流累计媒体计数（2026-11-29）：状态 JSON 的 `perf` 新增 `videoBytes` / `videoFrames` / `audioBytes` / `audioPackets` / `audioLostPackets`（本次串流从起流起累计、不做速率换算，速率由 ArkTS 侧差分计算），为信息面板的码率 / 网速提供数据，见 `docs/napi-contract.md`。
- 悬浮球「设置」二级新增「音频」开关（2026-12-06，Sunshine / RDP）：排在「远端光标」之后、「信息面板」之前，VNC 会话没有音频、不出现该项。语义是本地静音：远端照常发音频、本地照常解码（解码器状态连续），只把写回调补成静音并丢弃环内积压数据，不累计播放字节 / 欠载统计，恢复后不会先播陈旧 PCM。默认开启；原生只把静音存成会话级标记，断线重连 / 换代不重置。2026-12-08 起开关状态按连接持久化：切换即写连接记录的 `audioMuted`，打开该连接时在建会话后立即用 `setAudioMuted` 回填（见「变更」）。图标开启 `speaker_wave_2` 且按钮带品牌蓝描边，禁止 `speaker_slash`、无描边；点开关后菜单保持展开。二级 5 项沿用 ≥4 项的 118° 张角与大号几何（半径 112 vp、按钮 50 vp，相邻角距 29.5°、圆心距约 57 vp）。NAPI 新增 `setAudioMuted(sessionId, muted)`，导出数 35 → 36；状态 JSON 新增 `audioMuted`（Sunshine / RDP 恒有、VNC 无），ArkTS 类型声明 `app/entry/src/main/cpp/types/libtianguan_diag/index.d.ts` 同步。切换打 W 级 `sunshine audio: muted by user` / `unmuted by user`、`rdp audio: muted by user` / `unmuted by user` 与 `session: audio muted=0|1 (protocol …)`；单测 60 项（原 59）。构建与单测通过；界面 / 状态 / 排布已真机验证（手机 Sunshine 二级 5 项、PC Sunshine 二级 4 项，PC + VNC 不出现该项），静音功能已由用户手动验证正常（2026-12-06）；RDP（PC）上开关出现、静音生效日志到位；平板未验证。
- 手机 / 平板系统软键盘与整串文本发送（2026-12-08）：会话页径向菜单「键盘」（只有手机 / 平板显示）把页面变成输入法客户端——透明全幅锚点获焦后 `inputMethod.getController().attach(true, …)` 弹出系统键盘，**attach 成功后**才订阅输入法事件（先订阅会被拒：`input method client detached. need to be attached first!`）；再点「键盘」、键盘自带收起键或系统返回手势都会解绑。上屏的整串文本经新增 NAPI `sendText(sessionId, text)` 发往远端，退格 / 删除 → Backspace / Delete，完成 / 回车 → Enter，文本中的换行 → Enter；页面不渲染、不回显、不记录上屏内容（可能是密码），日志只有字符数与原生返回值。`sendText` 上限 64 KiB（UTF-8 字节），入队前过滤 NUL，非法 UTF-8 与空文本拒绝，与按键一样在 `releaseSessionInput` / 重连时丢弃，日志不含文本内容。VNC 逐码点发 Unicode keysym 按下即抬起（U+0000–U+00FF 用 Latin-1 keysym，其余 `0x01000000 | 码点`），RDP 逐 UTF-16 码元发 Unicode 键盘事件（`preConnect` 显式打开 `FreeRDP_UnicodeInput`），Sunshine 整串一次 `LiSendUtf8TextEvent`。键盘打开时页面自行避让：悬浮球与径向菜单钳制在键盘上方；画面按最近 60 秒内最后一次远端点击上移到键盘顶边上方 64 vp（没有最近点击则不上移），实现为外层 Stack 的 `translate`，不触发布局重排与远端分辨率跟随。新增 `app/native/text_input.h`（严格 UTF-8 → 码点 / UTF-16 码元）与 host 单测 `app/native/tests/text_input_test.cxx`（`bash scripts/test.sh --native` 两个 ctest）。**已验证**：手机 PLA-AL10 + VNC 62（`ime1` 的 k1ph 轮、`ime2`–`ime4` 的 k2ph 轮、`ime5`–`ime7` 的 k3ph 轮，最终代码 `ime7`）主环 / 设置二级 / 返回键两级 / 点画面键盘保持 / 键盘弹出不重排 / 悬浮球与菜单避让 / 跟随点击上移 / 横屏 / 上屏到 `sendText` 返回 `QUEUED`；PC SLM-W32 + VNC 61（`ime1`，k1pc 轮）主环「全屏 / 设置 ▸」、无键盘入口、设置二级 1 项、全屏往返、标题栏最小化与 ×、物理按键经 `onKeyPreIme` 转发；2026-12-08 用户手动测试手机三协议（VNC / RDP / Sunshine）打字输入通过（手动测试）。**未验证**：横屏下的上移（只测了不上移的情况）；平板；软键盘打开时外接物理键盘；不同输入法之间的差异（页面未订阅预览 / 光标类事件）；系统多任务卡片切换窗口（依据系统行为，未专门取证）；PC 上 RDP / Sunshine 的二级项数（运行态未核对）。证据索引 `.work/bubble-verify/k1ph-INDEX.md` / `k1pc-INDEX.md` / `k2ph-INDEX.md` / `k3ph-INDEX.md`（不入库）。

### 变更

- NAPI 变更：新增 `logLine`、`setRemoteCursorHidden(force)`、`sendGamepadState`、`releaseGamepad`；状态 JSON 增加 `pictureBlack`、`resize`、`remoteCursorHidden` 与 `perf` 的延迟字段（`rttMsAvg` / `rttMsMin` / `captureToSwapMsAvg` / `captureToSwapMsP95` / `latencySource` 等），详见 `docs/napi-contract.md`。
- `detachRenderSurface` 增加 `surfaceId`（十进制字符串）身份核对，迟到的旧窗口通知被忽略（返回 `OK:IGNORED`）；持源的渲染线程在 detach 时无窗待命、attach 时换绑。
- Sunshine 并发修正：建源命令带身份仲裁、释放带源代次、EGL 上下文丢失即失败。
- Sunshine pin 记录改为按主机建键的单文件（`<stateDir>/pins/h-…pin`，内含 host / port / sha256 与服务端证书 PEM），旧 `server-<host>-<port>.pem` / `.sha256` 成对且归属可解析时兼容读取，并在校验通过后迁移（旧文件保留）；记录损坏、归属冲突或多个 `host=` 字段不使用、不覆盖，自动恢复清理时归属冲突也不删除，并把清理失败当作 `protocol` 停下（需人工处理）。
- Sunshine 配对交互改为与上游 Moonlight 一致：客户端自动生成 4 位配对码并显示（状态 JSON `pairing.pin`，保留前导零），用户在主机 Sunshine 网页「PIN」页输入；输错或超时自动换新码并换新客户端证书，最多 3 次，之后等用户手动重连；删除 `submitPin` 接口与 PIN 输入框。
- NAPI：删除 `submitPin`；状态 JSON 的 `pairing` 增加 `pin`、`clientCertSha256` 与 `reason`，详见 `docs/napi-contract.md`。
- 同一 Sunshine 主机只允许一个会话窗口（2026-11-29）：按「协议 sunshine + host（小写，端口不计）」跨连接条目判定，已有会话或在途连接时「连接」「保存并连接」等新建路径改为激活现有窗口（失败 / 断开 / 重连中则先重连）并提示，卡片「⋯」菜单对 Sunshine 隐藏「新建会话」；复制副本、同主机不同端口同样命中。RDP 的同账号规则不变，VNC 多会话不变。原生侧不再做本机串流互斥或排队等待。
- NAPI：导出数 34 → 35（新增 `resolveSunshineConfirm`）；状态 JSON 的 `state` 增加 `confirm-required`、`errorCode` 增加 `cancelled`，并新增 `confirm` 对象，详见 `docs/napi-contract.md`。
- Sunshine 两个光标不能同时关闭（2026-11-29）：关闭最后一个时自动保留/打开另一个并提示「远端光标已关闭，本地光标必须保留」，连接表单同样守卫；切换远端光标立即生效、不需要重连。
- Sunshine 渲染线程退役窗口内的释放请求改为有界等待（2026-11-29）：`renderReleaseExternalSource` 遇到线程正在退出（`retiring`）时旧实现直接返回，调用方可能在旧 `NativeImage` 销毁前就建下一代源，两代资源短暂重叠；现在仍不投递新的释放请求（teardown 会销毁这一代源），但沿用同一条 ≤2 秒的有界等待，等完成代次覆盖这一代或 `loopFinished` 置位后才放行。
- Sunshine 首连等待期间显示「正在主机上启动应用…」（主机拉起应用通常需要 9–10 秒，此前只显示「连接中」）。
- 悬浮球径向菜单改版（2026-11-29）：主环改为「最小化 / 全屏 / 设置 ▸ / 关闭」（手机为「主列表 / 设置 ▸ / 关闭」，无全屏项；平板与 PC 同为四项），「断开」改名「关闭」（同一条 `terminateSelf` 断开路径，只改文案）；原「光标 ▸」二级改为「设置」二级——Sunshine 会话含本地 / 远端光标两个开关，所有协议含「信息面板」，手机再加「横竖屏」，无「返回」项，点气泡或画面收起、重新展开总是从主环开始；二级开关（光标 / 信息面板）切换后菜单保持展开、描边高亮随状态刷新（此前任何按钮动作都收起菜单）。几何两档：任一层有 4 项即用大号（半径 112 / 按钮 50 / 图标 18 vp），否则小号（76 / 44 / 16）；张角 2 项 90°、3 项 110°、4 项 118°；两层菜单均无文字标签、仅图标（2026-11-29 用户要求：原方案里设置二级的常驻小标签胶囊与悬停 / 长按文字提示已全部删除，单测中的标签避让用例随实现一并移除）。图标仍为系统 Symbol 字形，新增设置 `gearshape`、信息面板 `info_circle`、横竖屏 `rectangle_portrait_rotate`。已在 2026-11-29 真机复验（手机 PLA-AL10 的 VNC 62 与 Sunshine 两轮、PC SLM-W32 的 VNC 62 轮；两层无文字标签、两档几何与张角、二级开关不收起与描边随状态刷新、信息面板多行数值刷新、手机横竖屏首次点击即转，均实测通过）。
- 悬浮球「音频」与「信息面板」开关改为按连接持久化（2026-12-08）：两个开关的状态分别写入该连接的 `connections.json` 记录（`audioMuted` / `infoPanelVisible`），切换时立即落盘；旧记录或缺少字段按 `false` 处理（音频开启、信息面板隐藏）。打开该连接时，主列表页在建会话后、开窗前立即调用 `setAudioMuted(sessionId, audioMuted)`——原生接口在会话未连接时也能记录标记，之后每次连接尝试都按它来，所以留在静音的连接重开仍是静音——信息面板则按记录恢复可见性。原生层不变：`setAudioMuted` 仍只是会话级标记，持久化在 ArkTS 层与连接记录。**已由用户手动验证正常（2026-12-08，设备与协议未记录；包 persist1）。**
- 悬浮球主环改造（2026-12-08）：主环删除「最小化」「主列表」「关闭」，手机为「键盘 / 设置 ▸」、平板（非 2in1）为「键盘 / 全屏 / 设置 ▸」、PC（2in1）为「全屏 / 设置 ▸」；手机 / 平板用系统返回键断开会话，手机用系统多任务卡片切换窗口，PC 用标题栏最小化 / ×，全屏时先点「全屏」退回窗口态。主环最多 3 项，所以只有设置二级 ≥4 项时才用大号：二级 <4 项时两级都用小号（半径 76 / 按钮 44 / 图标 16 vp），二级 ≥4 项时两级同用大号（112 / 50 / 18 vp），规则不变。「设置」二级内容与张角规则不变（2 项 90°、3 项 110°、4–5 项 118°）。删除 `minimizeThisWindow()`、`returnToMainList()`、`bubbleMenuDanger()` 与「关闭」的红底危险态样式，`disconnectThisSession()` 保留（失败面板「返回连接列表」在用）。
- NAPI 新增 `sendText(sessionId, text)`（导出数 36 → 37），契约见 `docs/napi-contract.md` 的「输入」。

### 修复

- 悬浮球扇面排布改为「不重叠优先」（2026-12-06）：相邻圆心距要求 ≥ 按钮直径 + 1 vp 余量（避免刚好相切的布局在像素取整后出现亚像素重叠）；首选半径放不下时每次把扇面半径加大 8 vp（最大 160 vp）再找，所有半径都无解才退回「只要求按钮全在画面内」的旧规则。修复手机 + Sunshine 二级 5 项在四角吸附时按钮重叠约 43 px（相邻圆心距 131.8–132.4 px < 175 px）、横屏贴边 148.9 px，以及 PC 主环右下角 64.6 px < 65 px 的亚像素相切；真机复验最小相邻圆心距 179.7 px（手机）/ 69.4 px（PC，按钮直径 65 px），全部按钮在画面内。
- Sunshine 零拷贝会话在手机「主列表 → 打开」（页面重开）与表面重建后永久黑屏（V-B1）：渲染器改为跨窗口存活并换绑表面，解码器输出窗口不变；实测 4 遍重开 0.5–1.6 秒恢复画面。
- 分辨率跟随的「跳过首次尺寸报告」按目标模式判定，回前台不再误触发重启。
- 分辨率重启的 `/resume` 改用专用超时与有限重试，消除 `/resume` 超时 → cancel → RTSP 握手连败的连锁；PC 全屏切换约 20 秒 → 12–14 秒。
- Sunshine TLS 闸门 fail-closed（2026-11-29）：有 pin 必须匹配、无 pin 只允许配对第五阶段（TOFU）；不再把明文 `/serverinfo` 或主机 `PairStatus` 自述当已认证，本地没有 pin 时即使主机自报已配对也进入配对。
- Sunshine 有副作用的决定只采信通过 pin 校验的 HTTPS `/serverinfo`（`/resume` / `/cancel` / `/launch`），明文只用于发现，配对后重读一次；首连优先用明文公布的 `HttpsPort` 发第一条 TLS；HTTP/XML 状态严格解析（空值 / 非数字 / 重复 `status_code` / 溢出不算成功，矛盾以更拒绝者为准）；认证错误类别保留（缺 pin → `pairing-required`，指纹不符 → 自动删本地记录、换新证书并重新配对，已过 pin 校验的 401/403 → `host-revoked` 重新配对）；端口缓存只来自已认证探测，失效后有一次有界重新发现。
- Sunshine 不再自动取消不是本会话建立的主机会话（2026-11-29）：主机 BUSY 时只有归属记录属于本会话且运行的是目标应用才 `/resume` 接管，否则进入 `confirm-required` 等用户决定；`/launch` / `/resume` 发包前先登记归属（超时不撤销，明确失败才撤销），主机变 FREE / 换应用 / 结束本机串流 / 进入人工重连 / 停止收尾即失效。停止与断开发 `/cancel` 前用已认证 `/serverinfo` 复核，只有主机明确 FREE、换了应用或记录不属本会话才跳过（日志带 `current_game` / `appId` / `owned` / `reason`）；`/serverinfo` 读不到时照常尽力 `/cancel`，不把一次抖动误判成别人的会话。
- Sunshine 首连 `/launch` / `/resume` 超时 10 秒 → 30 秒（主机拉起 Desktop 实测 9–10 秒）：旧超时会误判成网络超时，重连看到自己的会话 BUSY 后弹确认卡，甚至连锁到 `/cancel` + RTSP 连败。
- Sunshine 首连 RTSP 握手「主机未就绪」（`ECONNREFUSED` / `ETIMEDOUT`）改为独立预算：从第一次失败起 90 秒、退避 1→2→3 秒（封顶 3 秒），不计入配对「连续 2 次传输失败转 `failed`」的计数，也不走通用网络退避；期间不发 `/cancel` 并保留归属记录，90 秒后以 `failed` + `network` 停下并提示主机未就绪。
- Sunshine 音频丢包走 Opus PLC（2026-11-29）：moonlight-common-c 用空包（`data=NULL` / 长度 0）表示丢包，旧实现直接跳过，每丢一个包就是一段静音或波形断裂；现在对空包调用 libopus 的丢包隐藏生成衔接音频继续播放，首个正常包解码成功前不呼叫 PLC（那时解码器没有可延续的状态）。新增丢包统计，每 5 秒与 stop 时打印 W 级 `sunshine audio: lost packets=N`。
- Sunshine 音频渲染器不可用不再拖垮整条串流（2026-11-29）：`OH_AudioRenderer` 初始化失败时旧实现让 `init` 返回非 0、整条串流失败；现在保留解码器与环形缓冲、降级为静音并返回成功，视频与输入照常，W 日志 `sunshine audio: renderer unavailable (<原因>); streaming video only`。注册渲染器错误回调后，串流中渲染器报错同样降级为静音（写回调只补静音帧），不断流、不重连。
- Sunshine 解码输入 buffer 恰好归还一次（2026-11-29）：所有取得 input buffer 的路径（容量/属性预检失败、`PushInputBuffer` 失败、stop 中断）由 RAII 守卫（`InputBufferGuard`）统一归还，保证每个槽位恰好归还一次；`PushInputBuffer` 失败时错误码不足以判断槽位归属，该索引不再复用并记 E 级 `sunshine video: input buffer index=N lost: PushInputBuffer failed`，同时按丢帧请求同步帧恢复，避免输入槽位越丢越少、丢几次后画面永久冻结。
- Sunshine 自动重连预算统一（2026-11-29）：控制面失败、`/launch` 失败、解码器启动失败、首帧超时、主机结束且不足 3 秒画面等非停止、非认证类、非用户操作的失败计入同一预算——首次失败起 60 秒内最多自动重连 3 次，耗尽后 `failed/network` 并提示「已自动重连 3 次仍未恢复，请检查主机后重试」等手动重连；画面稳定 3 秒后才清零，握手成功但黑屏即断不再无限重连。RTSP「主机未就绪」的 90 秒预算独立，不消耗额度也不占窗口。
- Sunshine 握手期间点「重新连接」不再被旧结果覆盖（2026-11-29）：`/launch`、`/resume`、`LiStartConnection` 返回后复核会话代次，旧结果丢弃（`launch result discarded`）、不取消主机会话、不发布已连接；看门狗发现换代即中断握手，新 attempt 立即开始。
- Sunshine HTTP/XML 响应加上限（2026-11-29）：单个 HTTP 响应 ≤1 MiB、XML 深度 ≤32、节点/属性 ≤65536，超限按主机异常响应处理（计入重连预算、不崩溃）。
- Sunshine 回前台续播改为会话窗口真正可见才触发（2026-11-29）：按 Home 回到应用若落在主列表（会话页被盖住、渲染线程挂起），会话保持暂停、卡片显示「已暂停」，点「打开」后才续播；此前在被盖住的窗口上起流会让硬解输出池无人消费、解码停滞（`input queue full`、0 fps 不自愈）。多任务直接回会话窗照常续播。
- Sunshine 续播 / 连接成功后 3 秒内的尺寸上报只记忆不请求（2026-11-29）：避免页面刚创建、窗口尺寸未稳定时的面积抖动多触发一次分辨率重启（真机重开后多等 10 秒）；宽限期后真正的尺寸变化照常跟随。

### 构建

- 新增 `scripts/fetch-moonlight.sh` 与 `scripts/build-sunshine-deps.sh ohos`：按固定提交获取 moonlight-common-c（含 enet、nanors 子模块）与 libopus v1.6.1，交叉编译到 `.work/sunshine-deps/ohos/prefix`。

### 文档

- README 增补 Sunshine 的功能、设计取舍、已验证 / 未实现 / 未验证、边界与许可说明；`docs/napi-contract.md` 增加 Sunshine 会话参数、配对与状态字段。
- README 的许可章节补充 moonlight-common-c（GPL-3.0，含 MIT 的 enet、nanors）与 libopus（BSD-3）。已验证范围见 README。
- README 同步 2026-12-08 的悬浮球主环改造（删除最小化 / 主列表 / 关闭）与手机 / 平板软键盘 / `sendText`：现行行为、验证状态（k1ph / k1pc / k2ph / k3ph）与未验证边界；旧按钮集的验证记录保留并注明对应的旧结构。

## [1.1.0] - 2026-11-27

会话窗口支持全屏与悬浮操作栏，分辨率可跟随窗口、也可由客户端请求远端调整；补齐键盘映射与指纹校验、连接信任方面的若干修复。

### 新增

- 会话窗口全屏与悬浮操作栏：顶部把手与横向操作栏改为可拖动的悬浮气泡与径向菜单，点击把手才展开，不再顶边悬停触发。
- 分辨率跟随窗口：VNC 与 RDP 支持客户端请求远端变更分辨率，窗口尺寸变化后随之调整；手机与平板同样启用，旋转后按新尺寸重新请求。
- 键盘完整转发：远程窗口位于前台时拦截并转发全部可映射按键，补全 RDP 扫描码映射，小键盘与锁定键解耦，锁定键状态与远端同步。

### 变更

- RDP 同一账号只保留一个会话窗口。
- 同一 VNC 服务器开多个会话时暂停分辨率跟随，重连后重新评估。

### 修复

- 会话窗口方向遵循系统旋转锁定；会话结束后移除多任务卡片。
- 指纹校验不一致后可重新确认，并展示当前指纹供核对。
- 删除连接不再误删共用同一地址的其它连接的信任与密码。
- 会话被其它连接接管时停止自动重连并显示原因，可手动重连；同时修复并发时的插件解析竞争。
- 手机与平板上的气泡菜单，首个按钮回到主列表，不再退到桌面。

## [1.0.0] - 2026-10-26

首个公开版本。API 26（HarmonyOS 7.0+）；应用包支持手机、平板与 PC / 2in1，首发上架仅 PC / 2in1。

### 新增

- VNC（TigerVNC 1.15.0 内核）与 RDP（FreeRDP 3.9.0 内核）双协议远程桌面：VNC 支持 RA2_256 / RA2 / VncAuth，RDP 支持 TLS/NLA 登录、画面、键鼠与中文输入（由远端 Windows 输入法完成）。
- 多会话与多窗口：每个会话独立 socket、线程、帧缓冲、光标与剪贴板；每个会话启动独立窗口实例，Dock 窗口选择器可直接激活，系统托盘常驻（2in1）。
- RDP GFX 图形管线与 H.264/AVC 解码（FFmpeg 7.1.5 静态链接），服务端按内容在 ClearCodec 与 AVC420 之间切换。
- RDP 音频回放（rdpsnd，PCM 与 FFmpeg 可解码的压缩格式）。
- 双向剪贴板：远端 → 本机已验证；本机 → 远端需要 `ohos.permission.READ_PASTEBOARD` 授权，首次打开会话时申请，未授权时停用读取。
- 服务端证书 TOFU：VNC 与 RDP 首次连接展示指纹并要求确认，确认后指纹变化即拒绝连接。
- 手机适配：窄屏布局断点、自动旋转、双指缩放、单指长按映射右键，并与鼠标输入共存。
- 诊断日志分级：周期性统计降为 debug，默认 hilog 级别下稳态不再刷屏。
- 隐私政策与首次启动同意流程；关于面板可查看版本与隐私政策。
- 自动化测试：`scripts/test.sh`（原生几何 CTest + ArkTS 连接逻辑 node 单测）与 `scripts/smoke-device.sh`（真机安装/启动冒烟）。

### 构建

- 新增 `scripts/build-release.sh`，默认产出未签名 `.app`（`app/build/outputs/default/app-default-unsigned.app`）；提供仓外发布材料时可选择签名到 `.work/release/`。
