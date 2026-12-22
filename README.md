# 天关 / Tianguan（TG）

**HarmonyOS 上的原生 VNC / RDP / Sunshine 远程桌面客户端。**

GPL-3.0-or-later · 当前版本 1.1.0 · API 26+ · 包内支持手机 / 平板 / PC（2in1）；1.0.0 上架只勾 PC/2in1，1.1.0 起纳入手机与平板

![天关的连接列表](docs/store/screenshots/pc-01-main.png)

天关把每个远程会话做成一个独立窗口，从 Dock 或系统窗口选择器直接切换，主窗口只负责连接管理。它连接运行 VNC 或 RDP 服务的主机，包括 Windows、Linux 与树莓派；也可以连接运行 Sunshine 的主机，以 Moonlight 串流协议低延迟查看桌面。

画面经原生 EGL/GLES 渲染，不经过 WebView。VNC 已在鸿蒙 PC 与手机验证，RDP 与 Sunshine 已在鸿蒙 PC 验证；手机上的 Sunshine 会话与界面已验证（范围见下文「当前状态」的已验证清单），三协议的手机软键盘打字输入已由用户手动测试通过（2026-12-08）。1.0.0 已上架 AppGallery；仓库不提供预编译安装包。

Tianguan (TG) is a native VNC, RDP and Sunshine client for HarmonyOS. Its name comes from a star gate in the *Jin Shu* (Book of Jin). It also connects to hosts running Sunshine through the Moonlight streaming protocol. The 1.0.0 release targets PC and 2-in-1 devices only; 1.1.0 adds phone and tablet support. It is an independent community project, not affiliated with or endorsed by Huawei.

## 功能

连接以卡片列表呈现，保存过的主机按分组排列，可按名称或 `host:port` 搜索。每张卡片单独记录协议与端口，VNC、RDP 与 Sunshine 分开保存。密码存入系统密钥库，不写入配置文件。

每个会话对应一个独立窗口，拥有自己的 socket、线程、帧缓冲与剪贴板；关闭窗口即结束会话。2in1 上主窗口可驻留系统托盘，Dock 与系统窗口选择器各有一张卡片。

RDP 走 GFX 图形管线与 H.264/AVC 解码，VNC 解码原始像素，Sunshine 的视频经系统硬解后以外部纹理直接采样（渲染表面未就绪时回退为 BGRA），三者共用同一条原生 EGL/GLES 渲染路径，画面经 XComponent(SURFACE) 直出。三种协议都支持双指缩放与平移。

RDP 经 rdpsnd 输出 PCM 音频，实测 44.1 kHz 立体声；VNC 协议不包含音频通道，VNC 会话没有声音；Sunshine 的音频为 Opus，经 OH_AudioRenderer 播放。剪贴板双向同步纯文本，单次上限 1 MiB，`\r\n` 归一为 `\n`；本机 → 远端需 `READ_PASTEBOARD` 授权；Sunshine 协议没有剪贴板通道，Sunshine 会话不支持剪贴板同步。

Sunshine 连接运行 Sunshine 的主机，默认端口 47989。首次连接需配对：连接后应用显示一个 4 位配对码，到主机 Sunshine 网页端「PIN」页输入即可；输错或超时会自动更换配对码。配对后固定服务端证书指纹；主机换证书或移除了本设备时，点连接会自动重新配对（应用显示新的配对码，主机网页输入即可）。连接表单提供「画质」档位：流畅 1280×720 / 60 fps / 15 Mbps、均衡 1920×1080 / 60 fps / 20 Mbps（默认）、高清 2560×1440 / 60 fps / 40 Mbps、超清 3840×2160 / 60 fps / 80 Mbps，另有自定义（宽、高、帧率、码率、视频编码 自动/H.264/HEVC）；分辨率、帧率、码率在重连后生效。视频经系统硬解（H.264/HEVC，8-bit），与 VNC/RDP 共用渲染路径（呈现细节见下）；音频为 Opus，码率低于 15 Mbps 时降为普通音质（协议规定）。键鼠为绝对鼠标加键盘（X11 keysym → Win32 VK），按物理按键转发；手机 / 平板上也可用系统软键盘把整串文本经 UTF-8 文本事件发往远端。应用名手填，默认「Desktop」。Sunshine 会话默认跟随窗口改分辨率（可关），关闭时分辨率由画质档位决定。

Sunshine 的视频默认走零拷贝：系统硬解以 Surface 模式把帧写进 OH_NativeImage 的外部纹理，渲染线程直接采样上屏，不再做 CPU 转换、镜像拷贝与逐帧上传；渲染表面未就绪时回退到原来的 Buffer 模式，VNC / RDP 路径不变。

跟随窗口分辨率的实现：内置 74 条主机模式表（16:9 / 16:10 / 3:2 / 4:3 / 21:9 / 32:9 / 竖屏 / 手机 / 平板 / 折叠屏），按「黑边面积最小 + 缩放接近 1:1」为目标窗口选档，拖动、最大化、全屏后停稳约 700 ms 触发；原生停流后以新分辨率续播，失败才回退到取消重启，每次约 13–15 秒（其中约 9 秒是主机切换显示配置的固有耗时）。码率按像素比 0.8 次方缩放、HEVC 再乘 0.7，钳 15–80 Mbps；调整期间显示「正在按窗口调整分辨率…」。前提是主机 Sunshine 打开 `dd_configuration_option`，否则主机不切分辨率、画面只被缩放。

Sunshine 的光标有「远端光标」（默认开，主机把光标画进画面）与「本地光标」（默认关，实验性：显示本地箭头，更跟手但形状固定）两个独立开关，「本地光标」仅 PC / 2in1 提供——它只控制系统鼠标指针，手机 / 平板没有系统指针（见 `app/README.md` 的「光标」），切换远端光标时向主机发一次 Ctrl+Alt+Shift+N。画面持续全黑 3 秒提示「主机控制台可能没有登录会话」；主机结束串流时，终止前画面不足 3 秒就自动重连（最多 3 次，2/4/8 秒退避），已稳定出画则停在断开并显示「连接已断开：主机结束了串流」。

Sunshine 支持有线与蓝牙 Xbox Series 手柄，主机侧表现为虚拟 Xbox 360 手柄，按键、双摇杆、模拟扳机、十字键与 View / Menu / Xbox 键都可用；鸿蒙没有手柄震动接口，目前不震动，手机与平板未适配。

窗口宽度低于 600 vp 时（手机与较窄的 2in1 窗口）采用单列布局，旋转后重新排列，支持双指缩放。长按约 0.5 秒映射为右键；返回键断开会话（软键盘打开时第一次返回先收键盘）。在手机与平板上可用气泡菜单的「键盘」打开系统软键盘直接打字，上屏的整串文本经 `sendText` 发往远端，退格 / 删除 / 完成转发为按键；页面不渲染也不记录输入内容，PC（2in1）不显示该入口；PC 的 Sunshine 会话气泡菜单另有「粘贴到远端」（主环「全屏 / 粘贴到远端 / 设置 ▸」），点击后读取本机剪贴板纯文本经 `sendText` 发往远端，VNC / RDP 与手机 / 平板不显示该条目。键盘打开时悬浮球与菜单停在键盘上方，画面按最近 60 秒内最后一次远端点击上移，不改变布局与远端分辨率。

会话页悬浮球「设置 ▸」二级菜单新增「录屏」（VNC / RDP / Sunshine 都显示；2026-12-22 实现，未发版）：点开后可选「远程主机音频」（VNC 没有远程音频，不显示）与「本地麦克风」，默认关，点「开始录制」后画面左上角显示红点与已录时长，点指示器或菜单项「停止录制」结束。渲染线程在每帧上屏后把同一帧按远端原分辨率再画进 H.264 硬件编码器（30 fps 上限，关键帧间隔 2 s），远端分辨率中途变化时按当前远端尺寸在编码画面内等比缩放并居中留黑边（编码尺寸保持开始录制时的远端分辨率），静止画面每 1 秒重提上一帧保底、停止时补最后一帧；远程音频与麦克风重采样后混成一条 AAC-LC 音轨，封装成 MP4 写到应用沙箱 `filesDir/recordings/`（文件名 `TG-yyyymmdd-hhmmss.mp4`），停止后经系统弹窗确认存入相册「视频」，成功后删除沙箱文件，取消则丢弃。同时录「远程主机音频」与「本地麦克风」且本机外放时做回声消除：手机 / 平板用系统回声消除（麦克风采集源 `AUDIOSTREAM_SOURCE_TYPE_VOICE_COMMUNICATION`），PC（2in1）用应用内软件回声消除（speexdsp MDF，采集源仍为普通 `MIC`）；`startRecording` 第 7 个参数 `echoCancel` 选模式（0 不处理 / 1 系统 / 2 软件），由 `RecordingControl.ets` 的 `recordingEchoCancelMode` 按 `deviceInfo.deviceType` 选择。录屏弹层另有「分轨录音（远程 / 麦克风 / 混轨）」复选框（默认关，关时与之前单轨混轨完全一致；远程主机音频或本地麦克风任一可用时显示，VNC 只有麦克风时也显示）：仅当「远程主机音频」与「本地麦克风」同时勾选时该 Checkbox 才可用（其它情况置灰，可用性由 `RecordingControl.ets` 的纯函数决定）；分轨已勾选时，取消「远程主机音频」或「本地麦克风」任一，分轨自动变为未勾选并置灰，重新勾回音频源不会自动勾回（`Remote.ets` 的 `syncRecordingStemsAvailability()`，两个音频源 Checkbox 的 `onChange` 调用）；只有两路都开且勾选分轨时才产生三条 AAC 48 kHz 音轨，顺序固定为混轨（128 kbps 立体声，必有）→ 远程分轨（96 kbps 立体声）→ 麦克风分轨（64 kbps 单声道），其它任何情况都只有一条混轨（128 kbps 立体声），不会出现只选一路也产生两条重复轨；混轨 = 远程 + 回声消除后的麦克风，远程分轨 = 远程原始音频，麦克风分轨 = 回声消除后的麦克风；绝大多数播放器与 ffmpeg 默认播第一条混轨（ffmpeg 按声道数→码率选轨），文件体积比单轨每分钟约多 1.2 MB。

![RDP 会话：Windows 桌面](docs/store/screenshots/pc-02-rdp.png)

![VNC 会话：Linux 桌面](docs/store/screenshots/pc-03-vnc.png)

## 设计取舍

做天关的直接原因是 HarmonyOS 上缺少可直接使用的原生远程桌面客户端。取舍集中在渲染、会话、身份校验、输入、项目边界与上游依赖六处。

- 原生渲染而非 WebView：画面经 XComponent(SURFACE) + EGL/GLES 直出，避免每帧拷贝与额外一层 JS 桥。Sunshine 更进一步：视频由 AVCodec Surface 模式直接写进 OH_NativeImage 的外部纹理、渲染线程采样上屏，连 CPU 转换与镜像拷贝都省掉；VNC/RDP 与 Sunshine 共用同一个渲染器，但只有 Sunshine 走这条外部纹理路径，渲染表面未就绪时它也回退到原来的 BGRA 上传。
- 一个会话一个 UIAbility（`launchType: "multiton"`）：窗口即会话，关窗即断开，避免窗口关闭后连接仍留在后台的状态。
- 身份校验用 TOFU 指纹而不是证书链：VNC 侧上游只提供 64 位截断指纹，RDP 侧为 SHA-256。
- 输入以按键转发为主、中文交给远端输入法：PC 上不实现 IME 组合输入，只按物理按键转发；手机 / 平板没有物理键盘，改为把系统输入法上屏的整串文本经 `sendText` 发往远端（VNC / RDP / Sunshine 各自拆成 keysym / Unicode 键盘事件 / UTF-8 文本事件），页面不渲染输入内容。
- 上游不 vendor：TigerVNC 与 FreeRDP 按固定版本、moonlight-common-c 按固定提交（上游没有 tag）由脚本获取并交叉编译，libopus 同样由脚本按固定提交获取，libspeexdsp 1.2.1（录屏的软件回声消除，BSD-3）也由脚本按固定 sha256 获取；仓库只保留脚本。
- 流媒体内核复用 moonlight-common-c，配对、HTTP 与证书层自写：RTSP/RTP 收流与音视频解包交给上游内核，nvhttp 端点、`/pair` 握手与服务端证书指纹固定由项目自己实现。

## 名字：天关

天关是《晋书·卷十一·天文志上》记载的一颗星，原文为「天关一星，在五车南，亦曰天门，日月之所行也，主边事，主关闭。」原文见 [维基文库](https://zh.wikisource.org/zh-hans/晉書/卷011)。它在五车之南，又名天门；「日月之所行」指日月运行经过此处，「主边事，主关闭」指其掌管边关与门户启闭。

远程桌面的语义与此接近：跨过网络进入另一台机器，连接与断开对应门的开合。这条联系是产品层面的引申，古义以上面的引文为准。

命名沿用一套星官体例：项目所有者另一套以星官命名的项目「太一」先用了「柱史」「阁道」等名字，天关是这套体例里选出的下一个星官名。选名约束是可查古籍原文、能配合太一体系、不与已有名字重复、英文用拼音。

英文名 Tianguan，简称 TG；仓库 [alfadb/tianguan](https://github.com/alfadb/tianguan)，包名 `cn.alfadb.tianguan`。曾用名「鸿桌 / HongDesk（HD）」已不再使用；中科院的爱因斯坦探针卫星也叫「天关」，两者只是同名。天关是独立社区项目，非华为官方，与华为没有隶属或背书关系。

## 当前状态

1.0.0 已覆盖安装到 PC 与手机（`install -r`，连接与密钥库保留）；PC 上 VNC 与 RDP、手机上 VNC 各一条连接均已复测连通。Sunshine 为 1.1.0 之后新增，尚未发版。1.0.0 已上架 AppGallery（2026-11-27 用户确认在架，记录日期 2026-11-05）。1.1.0（versionCode 110）的本地发版材料已备：版本号已写入 `app/AppScope/app.json5` 与 `app/build-profile.json5`（两处必须同改，product 覆盖 `app.json5`），CHANGELOG 已增补；发布证书与 Profile 已办，发布签名包 `.work/release/app-default-signed.app` 已产出并通过 `hap-sign-tool verify-app` 验签；尚未提审。本次计划把手机与平板纳入同一应用的「支持设备」：包内 `deviceTypes` 一直是 `phone/tablet/2in1`，纳入手机/平板不需要改包、不需要重建包配置，只需在 AGC 勾选。APP 备案办理中（2026-11-27 用户确认）。版权材料按 2026-11-27 核实的口径：AGC 勾「手机」后，版本信息里的「应用版权证书或代理证书」在发布范围含中国大陆时必选，该栏接受《免责函》《计算机软件著作权登记证书》《APP电子版权认证证书》《软件著作权认证证书》，须在提审前备妥其中一种；官方未给「可后补/承诺」通道，且该栏必选的说法与《应用资质审核要求》80301 把软著列为「非必选资质」存在冲突，建议提审前用 AGC 工单确认《免责函》/《APP电子版权认证证书》能否满足该栏。版本变更见 [CHANGELOG.md](CHANGELOG.md)。

已验证：

- VNC 连接真实服务端，完成 RA2_256 认证、画面与键鼠交互；RA2 与 VncAuth 的协商在 PC 上覆盖过。
- RDP 连接 Windows，完成 NLA 登录，画面、键鼠、剪贴板（双向，含手机端）、音频与 GFX + H.264/AVC 均实测通过。
- Sunshine 配对（2026-11-29，新流程：应用显示配对码、主机网页输入）：手机真机四个场景全过——首次配对成功；重连 11.4 秒出画；主机真实更换服务端证书后点连接自动重新配对（自动删本地旧记录、换新本机证书、显示新配对码，原因行「主机证书已变化」）；主机删除本设备后点连接自动恢复（原因行「主机已移除本设备」）；配对码未进日志。默认档位下协商到 HEVC，1920×1080@60 出画，首帧在配对完成后约 2 秒；H.264 与 HEVC 均出画。
- Sunshine 键盘解锁 Windows 锁屏、鼠标可用（用户实测）；音频可听，视频码率 20 Mbps 时音频为高音质档（每声道 256 kbps，设备统计约 200 包/秒），用户反馈音质明显优于 5 Mbps 时。
- 手机（PLA-AL10 + Windows 主机）上的 Sunshine 会话与界面（2026-11-28 至 2026-12-08）：串流出画与重连（直连首帧约 11–12 秒）、零拷贝页面重开（「主列表 → 打开」4 遍 0.5–1.6 秒恢复画面）、按 Home 退后台暂停 / 回前台续播、气泡径向菜单与「设置」二级（2026-12-06 起 5 项：本地 / 远端光标、音频、信息面板、横竖屏；2026-12-09 起手机为 4 项、不含本地光标，见 `app/README.md` 的「光标」）、信息面板刷新、手机「横竖屏」切换，以及「音频」开关的界面与状态保持；2026-12-08 用户在手机上手动测试三协议（含 Sunshine）打字输入通过（手动测试）。静音功能由用户手动验证正常，但设备与协议未记录。证据见 `app/README.md` 的「Sunshine 接入（2026-11-27）」与「验证边界」的「Sunshine 零拷贝页面重开（V-B1）修复（2026-11-28）」「手机后台限制实测（2026-11-28）」「Sunshine 暂停/续播与挂起建源最终验收（2026-11-29）」「悬浮球径向菜单改版真机复验（2026-11-29）」「悬浮球音频开关与扇面不重叠排布（2026-12-06）」。
- 手机软键盘与整串文本发送（2026-12-08，手机 PLA-AL10 + VNC 62）：径向菜单「键盘」打开系统软键盘，候选上屏「你」经 `sendText` 返回 `QUEUED`；键盘弹出 1099 px 时页面不重排、远端分辨率不变，悬浮球与菜单停在键盘上方，点下方再开键盘画面整体上移 691 px；返回键第一次收键盘、第二次断开回主列表。PC（SLM-W32 + VNC 61，`ime1` 包）主环为「全屏 / 设置 ▸」、无键盘入口，设置二级 1 项，全屏往返、标题栏最小化 / × 与物理按键转发正常。2026-12-08 用户在手机上手动测试三协议（VNC / RDP / Sunshine）打字输入通过（手动测试）。
- Sunshine 强杀应用后重连可自动接管残留会话（约 4 秒出画）；画质档位切换生效；原有 VNC 卡片回归正常。
- Sunshine 视频零拷贝（2026-11-28，鸿蒙 PC SLM-W32 + Windows 主机 192.168.50.12）：3000×2000 全屏实测，CPU 转换 25.6 ms → 0，送解码到出帧 P95 由 82–94 ms 降到 4–5 ms；VNC / RDP 路径不变。
- Sunshine 跟随窗口分辨率（2026-11-28，同上）：拖动窗口、最大化、全屏三步实测，按目标窗口选档后停流续播，远端分辨率与窗口一致、无黑边，每次调整约 13–15 秒；码率按像素比缩放生效。
- Sunshine 手柄（2026-11-28，同上）：有线与蓝牙 Xbox Series 手柄透传，主机侧识别为虚拟 Xbox 360 手柄；《暗黑破坏神 2》实测按键、双摇杆、模拟扳机与十字键在游戏内可用。
- 多会话、多窗口、Dock 窗口选择器与 2in1 系统托盘可用；关窗即断开会话。
- GL 呈现连续采样 3 分钟，显存平稳，无 GPU 错误。
- 滚轮经 `onAxisEvent` 转发为 RFB 按钮 4 / 5，PC 真机实测滚动正常。
- 会话录屏（2026-12-22，未发版；历史轮次 PC SLM-W32 四轮 `record1`–`record4`、手机 PLA-AL10 一轮 `record2`；最终代码为 `record11`（分轨录音联动取消），签名包 `.work/tianguan-signed/tianguan-1.1.0-debug-record11-signed.hap` sha256 `fd4d3678d321d25b641f605e2559eb946cbb42fdc159d8a30990b4b3731f9c98`，已 `install -r` 到手机 PLA-AL10（PC SLM-W32 离线未装），未签名 HAP sha256 `5a5d022812b14f4bd5aa043255029224881b3dd34a13250e11f33231af543608`；`record10` 包（签名包 sha256 `744ca352ba414ee62e39115a17b46a61473584e01f7e4001c3761a54eb7c5766`，未签名 HAP sha256 `4a64609de7a53b63eb06dd922c71f1c835b67246991495f3bdcb1e4d393f5fbd`）已被 `record11` 取代，`record9` 包（签名包 sha256 `d4a9dee3f14629e38f28e9654837cb65ac8d46a5afa720711af6dcef96549d1a`，未签名 HAP sha256 `2d41a95a3fb10b2bfc08af3f6ec55867f236bcefa18a76c3db0ad9fafb111002`）已被 `record10` 取代，`record7` 包（签名包 sha256 `5db4bae45d17d96e46b51935b8f2cd5517d0befe41fe4905a955c6bf6e20e301`，未签名 HAP sha256 `06badf3828490bdc0fff52a186e9680c952ce4add0b537b9add12a94d7343bdf`）已被 `record9` 取代）：PC `record3` Sunshine 双开关 20 s 录得 H.264 1680×1050、`r_frame_rate=30/1`、420 帧、20.30 s、解码 0 告警、PTS 全部落在 1/30 s 网格，AAC 48 kHz 立体声 20.37 s；`record4` 录制中流 1680×1050→1280×960 时左右各留 140 px 纯黑边、居中无拉伸（与实时截图等比假设差 2.47、拉伸 8.54），文件仍 1680×1050 / 30 fps / 39.23 s、解码 0 告警；`record2` 静止画面 10 s→10.033 s / 12 帧、颜色正确、录制开销 in/out 22.675/22.600 → 22.475/22.500 fps（−0.9%/−0.4%）、`dropped=0`、60 s 长录 6,127,968 B / 1249 视频帧 / 2830 音频帧；手机 VNC 静止 10 s→H.264 892×1920、12 帧、10.03 s、解码 0 告警、允许后入相册且沙箱文件删除，VNC+麦克风录得 AAC LC 48 kHz 2 声道 127.9 kbps / 11.39 s（volumedetect mean −50.9 dB / max −27.4 dB，底噪非数字静音），录制中按返回键由原生自动收尾留下 4.96 s 可播放 MP4（无保存框，短约 1.3 s），画面 / 触摸 / 软键盘 / 音频开关 / 横竖屏回归正常、pid 不变。`record4` 之后的改动：麦克风回声消除（手机 / 平板系统模式、PC 软件模式）——`record5` 用户手测「手机效果还行，PC 上消除过度直接变杂音」，PC 改软件回声消除后 `record6` 用户手测「手机和 PC 基本都正常了」；播放器被打断后自动恢复（`record7`）用户手测「正常了」；最终构建 `cmake --build .work/hap-native-ohos --target tianguan_diag -j 4` 退出 0、`bash scripts/test.sh` ALL PASS（ctest 4/4：view_geometry、text_input、record_mixer（104 checks）、recorder_aec；ArkTS 82/82）、`bash app/build.sh` BUILD SUCCESSFUL。**最终用户手测结论（2026-12-22，PLA-AL10 与 SLM-W32，协议未逐项记录）**：远程真实发声能被录入；回声消除后手机与 PC 都基本正常；打断恢复后切回有声音。**分轨录音真机验证——上一版 `record9`（2026-12-22/23，手机 PLA-AL10，已被 `record10` 取代，历史证据 `.work/record-verify/stems/INDEX.md`，不入库）**：S1 RDP 18 远程、麦克风、分轨全开 12.6 s → 1 视频（h264 892×1920 30/1）+ 3 音频（index1 aac 48000 stereo 127785 bps、index2 stereo 95839 bps、index3 mono 63959 bps，三轨均 12.608 s），`ffmpeg -v error -map 0 -f null -` 0 行，ffmpeg 默认选中 index1 混轨，hilog `audio: 3 audio track(s)`、无 AddTrack 失败，远程轨数字静音（远端未发声）、麦克风轨与混轨非静音（max ≈ −52 dB）；S2 VNC 62 麦克风 + 分轨 10.6 s（旧规则）→ 1 视频 + 2 音频（混轨 / 麦克风 mono 63963 bps），0 告警，默认混轨，旧规则下曾出现混轨与麦克风轨重复、已改为仅一路时不出分轨，新规则下 VNC + 麦克风只有一条混轨（已由 `record10` 的 N2 复测通过）；S3 RDP 仅远程、分轨不勾 10.5 s → 1 视频 + 1 音频，与旧版一致；收尾回主列表、hilog 恢复、沙箱清空、三文件入相册。**分轨录音真机复测（2026-12-23，手机 PLA-AL10，`record10`（已被 `record11` 取代），证据 `.work/record-verify/stems2/INDEX.md`，不入库）**：Checkbox 始终显示、`.enabled(recordingStemsAvailable())`，不满足时 `opacity 0.4` 置灰；原生侧 `stems = opts.stems && opts.remoteAudio && opts.microphone`，分轨请求但未满足时记 info 日志 `audio: stems requested but needs both remote and microphone; using single mixed track`。N1 VNC 62 只勾本地麦克风 → 分轨 Checkbox enabled=false（置灰），RDP 18 只勾麦克风 → enabled=false、再勾远程主机音频 → enabled=true（dumpLayout 原文 + 截图 N1-*.jpeg）；N2 RDP 18 两路 + 分轨全勾后取消远程主机音频 → Checkbox 保持 checked 但置灰；录 10.56 s → 1 视频 + 1 音频（aac stereo 127744 bps），`audio: 1 audio track(s)`，解码 0 告警，默认混轨；N3 RDP 18 两路 + 分轨 → 1 视频 + 3 音频（混轨 stereo 127742 / 远程 stereo 95807 / 麦克风 mono 63955 bps），各 10.517 s，`audio: 3 audio track(s)`，解码 0 告警，ffmpeg 默认选混轨；收尾正常。**分轨录音联动取消真机复测（2026-12-23，手机 PLA-AL10，`record11`，证据 `.work/record-verify/stems3/INDEX.md`，不入库）**：L1 依次勾选远程主机音频、本地麦克风、分轨后 dumpLayout 三项 `enabled=true`、`checked=true`；L2 取消「远程主机音频」→ 分轨 `enabled=false`、`checked=false`（截图 `L2-remote-off.jpeg`）；L3 重新勾回远程主机音频 → 分轨 `enabled=true`、`checked=false`（不自动勾回）；L4 两路 + 分轨勾上后取消「本地麦克风」→ 分轨 `enabled=false`、`checked=false`（截图 `L4b-mic-off.jpeg`）；L5 取消关闭弹层、回主列表、沙箱无新文件、pid 不变。证据见 `app/README.md` 的「会话录屏（2026-12-22）」与 `.work/record-verify/`（不入库）。

未实现：

- VNC 的 X509Vnc：客户端没有 VeNCrypt/TLS 通道，依赖构建未启用 GnuTLS；服务端身份目前只做指纹 TOFU。
- RDP 的磁盘、打印机、智能卡、摄像头与多显示器重定向：通道未接入，当前只有画面、键鼠、剪贴板与音频。
- Sunshine 的剪贴板同步：协议没有该通道，双向同步对 Sunshine 会话不可用；PC 端提供单向「粘贴到远端」，见 `app/README.md`。
- Sunshine 的相对鼠标：未接入。
- PC 上映射表之外的文本输入：软键盘入口只在手机 / 平板；PC 的 Sunshine 会话可用「粘贴到远端」发送剪贴板纯文本，其余仍只按物理按键映射表转发。
- Sunshine 的 AV1、HDR / 10-bit：均未接入。
- Sunshine 的应用列表选择：当前手填应用名。
- Sunshine 的手柄震动：鸿蒙侧没有把手柄震动语义传给手柄的接口，主机下发的震动回调只记日志。
- Sunshine 手柄在手机与平板上的使用：未实现，目前只接了鸿蒙 PC 的键码与轴映射。
- 录屏的后台持续录制：分轨录音开关在两路同时勾选时可额外保留远程 / 麦克风分轨（默认仍是单轨混轨），但应用退后台时系统可能挂起进程，录制会出现时间跳跃。

未验证：

- RDP 服务端指纹变化后的拒绝路径：只有代码审查；构造该场景要更换或伪造服务端证书，尚未在真机复现。
- 平板上的 Sunshine 会话。
- Sunshine 的长时间稳定性、多会话与断线重连：流媒体内核为进程级单例，同时只允许一路 Sunshine 串流。
- Sunshine 的 5.1 / 7.1 声道。
- 蓝牙手柄在其它系统版本上的表现：实测机型为鸿蒙 PC SLM-W32（API 26），蓝牙模式下部分按键与轴在别的系统版本可能映射不全。
- 有线手柄的震动：客户端没有震动输出通道，未实测。
- 平板上的软键盘与文本输入、横屏下的画面上移、软键盘打开时外接物理键盘、不同输入法的差异：三协议打字输入已由用户手动测试通过（2026-12-08，手动测试），其余未验证。
- PC 上 RDP / Sunshine 的二级菜单项数：本轮 PC 运行态只核对了 VNC 的 1 项。
- 录屏（2026-12-22，未发版）：远端真实发声的定量电平；PC 软件回声消除的定量 ERLE（只有合成信号宿主单测与用户听感）；手机上 `record2` 之后的 3 处修正（视频时间戳网格、麦克风采集器回调、录制视口随流尺寸）已含在 `record7` 包中，本轮手测未逐项定量复测；平板；横屏下录制；录制中会话页面重建导致 GL 上下文变化；停止时设备日志仍有 1 条 `AVCodecAudioCodecImpl ProduceInputBuffer isRunning_ false` E 级框架日志（不影响文件）；流重启 / 重连期间录到黑屏（与会话显示一致）；强杀或直接关窗时 MP4 可能无文件尾、退后台挂起时间跳跃、保存到相册必须经系统弹窗；分轨录音未验证 PC 上的分轨（`record11` 未装到 PC）、相册播放器实际默认播哪一轨（只验证了轨道顺序与 ffmpeg 的选轨）、远端真实发声时的分轨内容，以及三条音轨对音画同步无影响是否成立（未单独测，三轨时间戳同源）。已有构建、单测与真机证据见 `app/README.md` 的「会话录屏（2026-12-22）」。

构建通过不等于功能通过：已验证、未实现与未验证分开记录。逐项证据见[应用说明](app/README.md)的「验证边界」，VNC 内核实验的复现步骤见 [VNC 实验说明](experiments/vnc-core/README.md)，Sunshine/Moonlight 协议实验见 [实验说明](experiments/sunshine-core/README.md)。

## 边界

- 非华为官方项目，与华为没有隶属、背书或合作关系。
- 不是远程桌面服务端：目标主机需自行运行 VNC、RDP 或 Sunshine 服务（本项目不是 Sunshine 服务端）。
- 包内只有手机、平板与 PC（2in1），不含智慧屏；1.0.0 上架只勾 PC/2in1，1.1.0 起按手机 + 平板 + PC/2in1 勾选。设备类型只能增不能减：应用一旦发布，升级只能增加设备类型，不能删除已选设备。
- RDP 不支持 HEVC：GFX 协议只定义 AVC；Sunshine 会话支持 H.264 与 HEVC，AV1 未接入。

## 构建

仓库不提供预编译安装包，需要自行构建。

```bash
bash app/build.sh                  # 未签名 HAP
bash scripts/test.sh               # 原生 CTest + ArkTS 单测，不需要设备
bash scripts/build-release.sh      # 未签名 .app
```
原生库先由 `scripts/fetch-tigervnc.sh`、`scripts/build-vnc-deps.sh ohos`、`scripts/build-rdp-deps.sh ohos`、`scripts/fetch-moonlight.sh`、`scripts/build-sunshine-deps.sh ohos` 准备到 `.work/`；录屏的软件回声消除另需 `bash scripts/fetch-speexdsp.sh && bash scripts/build-speexdsp-deps.sh ohos`（放在其它依赖脚本之后，libspeexdsp 1.2.1 按固定 sha256 `8c777343e4a6399569c72abc38a95b24db56882c83dbdb6c6424a5f4aeb54d3d` 获取，与 Xiph 官方 SHA256SUMS 一致）准备到 `.work/`，上游源码不入库。脚本内固定了本机命令行工具路径，换机器时需要修改。签名与上架流程见[发布构建与签名方案](docs/release-pipeline.md)。

## 许可与贡献

天关自有代码采用 GPL-3.0-or-later：LICENSE 为 GPLv3 官方原文，「or later」由 README 与[许可说明](docs/licensing.md)明确。上游 TigerVNC、FreeRDP、FFmpeg、moonlight-common-c（GPL-3.0，含 MIT 的 enet、nanors）与 libopus（BSD-3）各按自己的许可分发，源码不 vendor 进仓库。参与不要求签署 CLA，方式见 [CONTRIBUTING.md](CONTRIBUTING.md)；源码在 https://github.com/alfadb/tianguan 。上架用的最终用户协议见 [docs/store/eula.md](docs/store/eula.md)：它与 GPL 兼容，不改变 GPL 授予的权利。
