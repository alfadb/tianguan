# 天关：HarmonyOS 远程桌面客户端（VNC / RDP / Sunshine）

这是独立 Stage ArkTS 应用，bundle `cn.alfadb.tianguan`，版本 `1.1.0` / code `110`，API 26，`phone`、`tablet` 与 `2in1` 三种设备。它通过正式 HAP 加载原生内核；当前界面提供连接管理与多会话远程桌面（VNC / RDP / Sunshine）。`module.json5` 当前声明普通权限 `ohos.permission.INTERNET`（网络）与 `ohos.permission.PREPARE_APP_TERMINATE`（托盘退出清理，system_grant），二者都不需要 ACL；受限权限 `ohos.permission.READ_PASTEBOARD` 已于 2026-10-26 随 ACL 审批恢复声明（见「自动剪贴板」）。另于 2026-12-22 增加 `ohos.permission.MICROPHONE`（会话录屏的本地麦克风，user_grant；勾选「本地麦克风」并点「开始录制」时检查权限，未授权则弹系统授权框，见「会话录屏（2026-12-22）」）。不申请后台或 VPN 权限。

当前调试设备为测试手机 PLA-AL10（HarmonyOS 7.0.0.107 / API 26 / arm64）；`entry/src/main/module.json5` 的 `deviceTypes` 与 `entry/build-profile.json5` 的 `config.deviceType` 均为 `['phone', 'tablet', '2in1']`（2026-10-27 调整，不含智慧屏）。当前 unsigned HAP 内 `module.json` 与 `pack.info` 均含 `phone`、`tablet`、`2in1`，`requestPermissions` 为 `INTERNET`、`PREPARE_APP_TERMINATE`、`READ_PASTEBOARD` 与 `MICROPHONE`。商店端（AGC）支持设备自 1.1.0 起为手机 + 平板 + PC/2in1（1.0.0 只勾 PC/2in1）；包内 `deviceTypes` 早已是三项，纳入手机 / 平板不需要改包。

## 真机验证结果（2026-10-20）

签名包 SHA-256 `02215cfacfcc703685afd795352e58bd0de0014029a707a26ec13fadcf1611f4`，由企业账号调试证书与含两台设备的调试 Profile 签名；`verify-app` 成功，包内 Profile 与外部 `.p7b` 逐字节一致。

- **MateBook Fold（SLM-W32，API 26）**：安装成功（`install bundle successfully`），`aa start` 成功，进程存在；从应用私有目录取回 `diag-result.txt`，三项全部 PASS（RA2_256 工厂、内存 RFB 3.8 Raw 2×1 像素、Thread 协作退出）。证据：`.work/device-runs/pc-diag/diag-result.txt`。
- **手机 PLA-AL10（API 26）**：安装成功；解锁后 `aa start` 成功，进程存在；取回的 `diag-result.txt` 三项同样全部 PASS。证据：`.work/device-runs/phone-diag/diag-result.txt`。

该轮启动页面曾自动运行一次 `import diag from 'libtianguan_diag.so'; diag.runDiagnostics(): Promise<string>`，按钮可以复跑且执行期间禁用。当前版本启动时不再自动运行诊断，诊断与连接均由用户触发。逐项 PASS/FAIL 文本完全来自真实 native 实现，壳不补造成功结果。native 应覆盖 RA2 对象工厂、内存 Raw 像素和 Thread 协作退出。异常显示为错误。版本、时间和结果/错误写入本应用 `filesDir/diag-result.txt`，同时使用 `TianguanDiag` 标签输出日志；保存失败也会在界面与日志显示。没有用户 Documents 或全局文件写入。

## 受控网络测试模式（显式测试用）

连接界面已有实时会话，画面渲染与键鼠转发见下文「输入与显示（2026-10-21）」；下面这一段描述的是显式测试用的一次性网络测试模式，它只验证 TCP 连接、认证、首帧解码与键鼠事件已发送，不渲染画面、不验证服务端收到输入。服务端身份采用显式信任：首次连接只展示指纹、不认证；用户确认后写入本机信任库，之后仅当指纹完全一致才继续，不一致直接拒绝。

- 启动时不会自动发起网络连接或运行诊断；「连接」按钮由用户在界面手动触发，连接期间禁用。
- 网络测试读取 `filesDir/vnc-test.json`，格式 `{"host":"<server-ip>","port":5901}`，可选 `"security":"RA2_256,RA2"` 指定协商列表（缺省即 `RA2_256,RA2`；显式支持 `RA2ne_256`、`RA2ne`、`VncAuth` 仅用于互通测试，明文类型会被结果如实标注），连接界面还会在已信任该 `host:port` 时自动加入 `"expectedFingerprint"`。文件不存在时返回一行 `SKIP network test: no vnc-test.json`，不算失败；内容无效则报告 FAIL。
- 读取 `filesDir/vnc-test.pass`：单行密码，允许末尾 LF 或 CRLF，内容 1..512 字节；缺失返回 `SKIP network test: no vnc-test.pass`。空文件、内部换行或 NUL 字节报告 FAIL。连接界面会把输入的密码写入这个应用沙箱内的临时文件供 native 读取，连接结束（成功或失败）后由 ArkTS 删除；密码不打印、不写日志、不写结果文件，也不进入信任库。native 只在内存中使用密码，认证成功或对象析构时擦除。
- native 使用真实 TigerVNC `TcpSocket` 与 `rfb::CConnection` 子类，安全类型由配置决定（缺省 `RA2_256,RA2`），`setShared(true)`，`setPreferredEncoding(0)`。`getUserPasswd` 在测试模式下接受服务端给出的回调形态（`user` 槽位可空、`secure` 可假，均如实记入结果），密码缺失或为空时抛异常；正式版本必须改为按策略拒绝明文与自动接受。
- `showMsgBox` 不再自动接受：请求未带 `expectedFingerprint` 时中止握手并返回 `NEEDS_CONFIRMATION: <指纹>`；指纹与期望值不一致时返回 `FAIL fingerprint mismatch: got <实际>, expected <期望>`；一致时才继续认证，并在结果中记 `fingerprint: <值> (trusted)`。
- `initDone` 按服务端 `pf()` 与宽高分配 `ManagedPixelBuffer`；宽高超过 4096×4096 或非正数则失败。`framebufferUpdateEnd` 先调用基类 flush 解码线程，仅当本帧确有非零解码区域且中心像素已被覆盖时，才用 `rgbFromBuffer` 读取中心像素并标记首帧。
- 首帧后发送 key `a` 按下/释放与 pointer `(1,1)` button1 按下/释放并 flush；结果只写 `input sent`，不声称服务端已收到。
- 结果每行带 PASS/FAIL：`PASS TCP connected host:port`、`PASS RA2_256 authentication complete`（仅在真实 `authSuccess` 回调后输出，不以 `isSecure()` 或安全类型代替认证证据）、`PASS first frame WxH`、`PASS center pixel RRGGBB`、`PASS input sent (...)`。失败时返回 `FAIL network test: <reason>` 而不是 reject；总预算 20 秒，覆盖连接、认证与首帧等待。
- native 返回文本由 ArkTS 写入 `filesDir/vnc-result.txt`，同时显示在界面；密码从不出现在界面或该文件。

### 实测结果（2026-10-20，指纹确认实现前的旧测试模式）

以下为指纹确认实现前的旧测试模式结果，仅作历史记录；该模式（`identity accepted in test mode`、自动接受任意服务端指纹）已不再存在于当前代码。

最终签名包 SHA-256 `3edd352c4aab732aa125ae525d4928613e748cfa642245fa230644f9f0ca6ce5`（含 `ohos.permission.INTERNET`，由当时代码构建），分别部署到 MateBook Fold 与手机 PLA-AL10，两台设备连接测试服务 `192.168.50.62:5901` 均返回全部 PASS：

```text
PASS TCP connected 192.168.50.62:5901
identity accepted in test mode: Fingerprint: 84-64-0d-21-6a-ab-fa-a6
PASS RA2_256 authentication complete
PASS first frame 1920x1200
PASS center pixel <PC 404040 / 手机 000000>
PASS input sent (key a press/release, pointer 1,1 button1 press/release)
```

证据：`.work/device-runs/pc-net3/vnc-result.txt`（PC）与 `.work/device-runs/phone-net2/vnc-result.txt`（手机）。两台设备均完成真实 TCP 连接、RA2_256 加密认证与首帧解码；尚未做服务端输入回执验证，测试模式接受任意服务端指纹，不代表生产安全策略。

### 安全类型协商与错误密码（2026-10-20）

签名包 SHA-256 `80cf2f1abdb6c639b372e8bad3eda97b73ba344a000d108b3fdd3f83ce15fd1c`。`vnc-test.json` 新增可选 `security` 字段：缺省为 `RA2_256,RA2`（仅加密类型），显式给出时按该列表协商，用于覆盖降级分支。

在 62 测试服务上实测（PC 四种，手机两种）：

| 请求类型 | 实际协商 | 保护 | 结果 |
|---|---|---|---|
| `RA2_256,RA2`（默认） | RA2_256 | AES-256 加密 | PASS（PC、手机） |
| `RA2` | RA2 | AES-128 加密 | PASS（PC） |
| `VncAuth` | VncAuth | 明文 | PASS（PC） |
| 默认 + 错误密码 | — | — | `FAIL network test: Authentication failed`（PC、手机，可读且快速返回，未卡死） |

结果行会打印 `requested security types` 与实际协商的 `authentication complete with <类型> (<保护>)`。注意：上游 `CSecurityRSAAES::isSecure()` 只对 RA2_256 返回真，因此本实现按协商到的类型显式标注加密与否，不采用该 helper。证据见 `.work/device-runs/pc-security/` 与 `.work/device-runs/phone-security/`。

### 画面快照显示（2026-10-20）

连接时 `vnc-test.json` 带 `"snapshot":"true"`：native 在收到首帧后把解码出的 framebuffer 编码为 JPEG（质量 85），写到 `filesDir/snapshot.jpg`，结果中增加 `PASS snapshot snapshot.jpg (<字节数>)`。界面随后读取该文件、用 `image.createImageSource` 创建 `PixelMap` 并在页面中显示。

这是**静态首帧**，不是实时桌面：连接在首帧后结束，鼠标和键盘还不能操作远端。实测（开发机对 62）：`1920x1200`、约 33 万字节的合法 JPEG，内容为真实 XFCE 桌面（顶栏、桌面图标、dock 均可见）。

实现注意：`PixelBuffer::getBuffer()` 返回的 stride 单位是**像素**而非字节，行偏移必须乘 `bpp/8`；用错会得到错位、条纹状的图像。

已知边界：只取首帧且只显示一次；不支持增量更新、不处理窗口缩放、不做输入回传。

### 输入是否真的到达远端（2026-10-20）

只打印“input sent”不能证明服务端收到。快照模式加入闭环验证：首帧后记录 framebuffer，双击桌面 Home 图标，等待 900 ms 并继续处理服务端更新，再取一帧逐像素比较，输出变化像素数与包围盒：

```text
PASS input observed: 261108 pixels changed, bbox (107,0)-(1847,864)
```

对应的 `snapshot-after.jpg` 里可以看到被真实打开的应用菜单、Thunar 文件管理器（`/home/worker`）和 Application Finder 窗口，说明点击确实由服务端执行，而不是客户端自报。证据：开发机 `/tmp/tg-inp/snapshot.jpg`、`snapshot-after.jpg`。

注意：变化像素数会因桌面状态而不同（若目标图标已被遮挡或菜单已展开，可能为 0）；判定“输入到达”应以服务端画面出现预期窗口为准，而不是只看计数。

### 实时会话与鼠标转发（2026-10-20，单会话历史版本）

本节记录 2026-10-20 的单会话实现，已被 2026-10-21 的多会话接口取代：当前所有运行期接口都带 `sessionId`，状态是 JSON，画面按「交付基线」取 `takeFrame`（见「多会话与窗口（2026-10-21）」与「输入与显示（2026-10-21）」）。以下保留原始记录。

界面改为长连接会话，不再是“连一次取一帧”：

- 当时 native 新增无 `sessionId` 的 `startSession(dir)` / `stopSession()` / `sessionStatus()` / `sendPointer(x, y, mask)`，`sessionStatus()` 返回 `key=value` 文本（错误写在 `error=`）。这套单会话接口只在过渡期作为兼容层保留，新界面不再依赖；当前契约见 [docs/napi-contract.md](../docs/napi-contract.md)。
- 当时界面点「连接」后每 30 ms 轮询该文本状态，用 `takeRegion` 原子取回「矩形 + 像素」，`writePixels` 只把变化区贴到整屏 `PixelMap` 镜像，再把整幅镜像 `drawImage` 到 Canvas 显示；点「断开」调用 `stopSession()`。
- `Image` 组件接收触摸事件，按显示区域与远端分辨率换算坐标，`Down`/`Move` 发 `mask=1`、其它发 `mask=0`，通过 `sendPointer` 写入 VNC 指针事件——这是用户真实操作，不再是写死的测试点击。
- 当时未信任服务器时，会话线程在认证前中止，`sessionStatus()` 返回 `error=server not trusted yet: <指纹>`，界面据此显示「确认并信任」；确认后写入信任库并自动重连。当前状态 JSON 用 `state=trust-required` 加 `fingerprint` 表达同一状态（见契约）。

开发机对 62 的自测（`--session-test`）：`start: STARTED` → 6 秒后 `running=1 version=1 size=1920x1200` → `pointer: OK` → 2 秒后 `version=6`（说明帧在持续更新）→ `stop: STOPPED`。

边界：界面拿到的是原始 `BGRA_8888` 变化区，未做带宽自适应；坐标按 `Contain` 等比缩放后的内容区换算，落在黑边的输入被忽略。

### 键盘转发（2026-10-20）

- native 新增 `sendKey(keysym, pressed)`：仅当会话处于 `NORMAL` 时调用 `CConnection::sendKeyPress/sendKeyRelease`，未连接返回 `NOT_CONNECTED`，握手未完成返回 `NOT_READY`。
- 键盘事件只在页面根组件上处理（当时是 `Remote.ets` 根 Column 的 `onKeyEvent`；2026-11-26 起改为输入法之前的 `onKeyPreIme`，见「键盘」）。按 `event.keyCode` 映射成 X11 keysym，**不能用 `keyText`**：HarmonyOS 的 `keyText` 对字母/数字返回 `"KEYCODE_A"` 这类常量名，当字符用会算出 0 并把按键丢掉。映射规则：字母 `KEYCODE_A..Z`（2017..2042）→ `0x61 + 偏移`、数字 `KEYCODE_0..9`（2000..2009）→ `0x30 + 偏移`、标点查表（空格/减号/等号/方括号/反斜杠/分号/引号/逗号/句点/斜杠/反引号）；特殊键显式映射（Enter `0xff0d`、Backspace `0xff08`、Delete `0xffff`、Tab `0xff09`、Esc `0xff1b`、方向键 `0xff51`–`0xff54`、Home/End/PageUp/PageDown、Shift/Ctrl/Alt `0xffe1`–`0xffea`）。Shift 组合由客户端本地换算上档 keysym（详见「输入与显示（2026-10-21）」）。按下发 `pressed=1`，抬起发 `pressed=0`。
- 键盘到达验证（开发机对 62）：打开应用菜单后发送 Down 键，逐像素比较选中项移动，输出 `PASS keyboard observed: 110 pixels changed after Down key`。

边界（2026-10-20 当时）：输入法（IME）组合输入尚未处理，按物理按键逐个转发；Unicode 直接输入、粘贴、快捷键组合的本地拦截尚未验证。当前行为见「键盘」：按键在输入法之前被拦截并转发，映射不到的键保持本机行为并记日志。

### 隐藏本机光标（2026-10-20）

鼠标进入画面区域时调用 `pointer.setPointerVisible(false)` 隐藏本机光标，离开画面时恢复。该 API 是公开接口（`@ohos.multimodalInput.pointer`，API 9 起，无权限要求），作用范围是当前窗口；导入方式为默认导入 `import pointer from '@ohos.multimodalInput.pointer'`。断开连接时也会恢复可见，避免光标一直消失。

注意：2026-10-21 起改为客户端本地绘制远端光标——声明支持 `supportsLocalCursor` / `supportsCursorPosition`，光标按物理指针位置绘制，移动鼠标不产生画面更新；服务端首次下发的 `0x0` 空光标表示「这次它自己把光标画进画面」，此时客户端隐藏自己的光标图层，发过指针事件后服务端改发真实形状。详见「输入与显示（2026-10-21）」。

### 连接管理与密码保存（2026-10-21）

- **多连接管理**：主界面列出保存的连接（名称、协议与 `host:port`），可「使用」「删除」；表单填写名称/地址/端口/密码后可「保存连接」。列表存在应用沙箱 `filesDir/connections.json`，只含名称、地址、端口、协议、RDP 用户名/域、`savePassword` 标志与按连接保存的开关状态（如 `audioMuted` / `infoPanelVisible`），**不含密码**。
- **密码保存**：勾选「保存密码」时，密码写入系统密钥库（`@ohos.security.asset`，`asset.add` / `asset.query` / `asset.remove`，别名 `tianguan:<host>:<port>`，可访问性 `DEVICE_FIRST_UNLOCKED`），不写入 `connections.json`、不写日志、不回显。若系统密钥库不可用，保存会失败并在状态栏提示，此时连接仍可用但密码不落盘。选择已保存的连接且勾选保存密码时，会自动从密钥库取回密码填入输入框。删除连接条目时，若没有其它已保存连接共用同一协议、地址与端口（即同一密钥库别名），才会删除已保存的密码；有共用条目时保留。
- **协议：VNC / RDP（2026-10-24）**：连接可保存为 VNC 或 RDP。RDP 条目额外记录用户名、域与密码：用户名必填、域可留空；密码与 VNC 一样只进系统密钥库，但使用独立别名 `tianguan:rdp:<host>:<port>`，与同地址的 VNC 连接互不覆盖（VNC 继续沿用旧别名 `tianguan:<host>:<port>`，已存密码不受影响）。VNC 默认端口 5901，RDP 默认端口 3389；切换协议时，端口只在为空或仍等于另一协议默认值时才跟随切换，用户手填的自定义端口不会被覆盖。**RDP 已接入原生 FreeRDP 后端**（画面 + 键鼠 + 双向剪贴板（本机→远端需 `READ_PASTEBOARD` 授权）+ 音频（PCM/可解码压缩格式）+ 服务端证书 TOFU 固定）：点「连接」或「重连」会像 VNC 一样创建会话，不再弹「尚未接入」提示；详见「RDP 接入（2026-10-24）」。
- **远程画面页**：连接启动后为该会话启动独立 `RemoteAbility` 实例（`multiton`），页面 `pages/Remote` 承载远程画面、鼠标键盘、光标与剪贴板；同一会话再次「打开」通常只激活已有窗口，手机上窗口已最小化时会用同一 `sessionId` 重开一个实例并保留会话（见「手机形态与旋转（2026-10-25）」的「最小化与打开」）。打开失败直接结束该会话并提示，不再降级到主窗口。详见「多会话与窗口（2026-10-21，2026-10-23 改为多实例）」。
- **连接失败提示（2026-10-24）**：连接失败时主窗口会提示中文原因（密码错误、服务端指纹与已信任值不一致、网络连接中断、协议不匹配或服务器拒绝等），失败行显示「失败：<原因>」。密码错误时关闭该失败会话及其空窗口，并弹出密码重输框；确认后若该连接勾选了「保存密码」，先把新密码写入系统密钥库，再用新密码重新连接（不复用旧会话）。指纹不一致、网络、协议等其它失败只给一条带原因的提示。

冒烟状态（早于多会话改造）：签名包已安装并启动到手机 PLA-AL10（进程存活、无应用错误日志），但连接管理与远程窗口的交互尚未人工点验；PC 当晚关机，尚未部署。

边界：`connections.json` 明文保存地址与名称（不含密码）；窗口尺寸不持久记忆；同一会话同时只有一个远程窗口（再次打开一般只是激活，手机上最小化过的是重开），多个会话各自独立实例。

### 指纹确认与连接界面（2026-10-20）

连接界面（`Index.ets`）提供服务器地址、端口、密码与「连接」按钮；地址默认 `192.168.50.62`，端口默认 `5901`。密码输入框使用 `InputType.Password`，不回显；点「连接」时密码只写入应用沙箱的临时文件 `filesDir/vnc-test.pass` 供 native 读取，连接结束（成功或失败）后由 ArkTS 删除，不写入信任库、结果文件或日志。启动时不会自动运行诊断或发起网络连接。

信任库为 `filesDir/vnc-pins.json`，简单 JSON 对象，键为 `host:port`，值为服务端指纹：

```json
{"192.168.50.62:5901":"84-64-0d-21-6a-ab-fa-a6"}
```

旧版本使用的 `vnc-pins.txt`（每行 `<host>:<port> <指纹>`）不再作为主信任库：当 `vnc-pins.json` 不存在或为空时，界面会把旧文件内容迁移成 JSON 后再使用，此后以 JSON 为准。

删除连接条目时，如果没有其它已保存连接共用同一协议、同一 host 与端口的信任键，会同时清除该地址在信任库里的指纹；还有条目共用时保留。

流程：

1. 点「连接」时读取信任库；有该 `host:port` 的指纹时，`vnc-test.json` 带上 `expectedFingerprint`，没有则不带。
2. 无期望指纹：native 在认证前中止，返回 `NEEDS_CONFIRMATION: <指纹>`；界面展示该指纹与「确认并信任」按钮，此时未认证，不显示为已连接。
3. 点「确认并信任」：把 `host:port → 指纹` 写入 `vnc-pins.json`，立即带该指纹重连；成功后界面提示「已信任该服务器，连接成功（首帧已解码）」。
4. 已信任地址再次连接：指纹一致才认证；不一致返回 `FAIL fingerprint mismatch: got <实际>, expected <期望>`，界面显示「服务端指纹与已信任值不一致，已拒绝连接」，不会自动把新指纹写入信任库，也不显示为已连接。
5. 指纹不一致时，会话窗口与连接卡片都会显示「已信任」与「当前看到」两个指纹，并提供「重新确认指纹」入口：点它只会让该会话忘掉已信任的指纹、以空期望指纹重连，随后回到上面的展示与确认流程；必须再点「确认并信任」才会写入信任库，入口本身从不自动信任（更换服务端或人工复核时使用）。
6. native 返回的完整文本写入 `filesDir/vnc-result.txt` 并显示在界面。

失败语义：

- `NEEDS_CONFIRMATION: <指纹>`：未认证，等待人工确认；不是连接成功。
- `FAIL fingerprint mismatch: got <实际>, expected <期望>`：与已信任值不一致，已拒绝连接，信任库不变。
- 其他 `FAIL network test: <reason>`：TCP、认证、首帧或输入阶段失败，同样不显示为已连接。

边界：上述 2026-10-20 的验收范围只到 TCP 连接、RA2_256/RA2 加密认证、首帧解码与键鼠事件已发送，当时不渲染远程画面、不转发真实桌面会话、不含中文输入法、不支持 RDP，也不做 X509 证书校验，不验证服务端是否收到输入；实时画面与输入见「输入与显示（2026-10-21）」。首次连接必须人工核对指纹；确认后只保证之后同一地址的指纹变化会被拒绝，不代表服务端可信或会话安全。

### 本轮构建与验收（指纹确认，2026-10-20）

- host 构建：`cmake --build .work/hap-native-host --target tianguan_diag_host -j 4` 退出 0。
- 对 62 服务 `192.168.50.62:5901` 三组实测（密码只放在本地 600 临时文件，不写入仓库、文档或本输出）：

```text
# a. 不带 expectedFingerprint
requested security types: RA2_256,RA2
PASS TCP connected 192.168.50.62:5901
NEEDS_CONFIRMATION: 84-64-0d-21-6a-ab-fa-a6
exit_code=0

# b. 带正确指纹
requested security types: RA2_256,RA2
PASS TCP connected 192.168.50.62:5901
fingerprint: 84-64-0d-21-6a-ab-fa-a6 (trusted)
credential callback: userSlot=no, secure=yes
PASS authentication complete with RA2_256 (AES-256 encrypted)
PASS first frame 1920x1200
PASS center pixel 000000
PASS input sent (key a press/release, pointer 1,1 button1 press/release)
exit_code=0

# c. 带错误指纹 00-...
requested security types: RA2_256,RA2
PASS TCP connected 192.168.50.62:5901
FAIL fingerprint mismatch: got 84-64-0d-21-6a-ab-fa-a6, expected 00-00-00-00-00-00-00-00
exit_code=1
```

a 组只有 TCP 连接与指纹提示，没有认证回调或认证成功行；b 组完成认证、首帧与键鼠发送；c 组在认证前拒绝，且不写信任库。

- OHOS：`cmake --build .work/hap-native-ohos --target tianguan_diag -j 4` 退出 0；产物为 AArch64 shared ELF，`DT_NEEDED` 为 `libdeviceinfo_ndk.z.so`、`libace_napi.z.so`、`libc++_shared.so`、`libc.so`。
- `bash app/build.sh` 退出 0；unsigned HAP SHA-256 `f342a26b373c2bff4282fb1a128dde59cb71176266906b5b0996201803827e0a`；包内 `requestPermissions` 仅 `[{"name":"ohos.permission.INTERNET"}]`，`deviceTypes` 为 `["2in1","phone"]`，`pack.info` 的 `apiVersion` 为 26。HAP 打包会写入文件时间，同一源码重新打包的 SHA-256 可能不同，签名包以实际签名产物为准。
- 设备端：PC 上已由人工完成过一次「确认并信任」流程（当时信任库还是旧 `vnc-pins.txt` 格式），取回的结果显示 `fingerprint: 84-64-0d-21-6a-ab-fa-a6 (trusted)`、RA2_256 认证、首帧与 input sent，证据 `.work/device-runs/pc-ui-confirm/vnc-result.txt`。JSON 信任库版本（含旧格式迁移）的签名包由主会话安装启动，其点击流程未由本轮执行者复测。

### 配置文件与 hdc 回取

界面的「连接」每次都会用输入覆盖 `filesDir/vnc-test.json` 与 `filesDir/vnc-test.pass`，因此不需要手工推送这两个文件；密码文件只在连接期间存在，连接结束后由 App 删除。以下命令仅用于从已安装可调试包的设备回取结果与信任库；将 `<实际设备标识>` 替换为真实值：

```sh
hdc -t <实际设备标识> file recv -b cn.alfadb.tianguan "./data/storage/el2/base/haps/entry/files/vnc-result.txt" "./vnc-result.txt"
hdc -t <实际设备标识> file recv -b cn.alfadb.tianguan "./data/storage/el2/base/haps/entry/files/vnc-pins.json" "./vnc-pins.json"
```

信任库示例（`host:port` → 指纹）：

```json
{"192.168.50.62:5901":"84-64-0d-21-6a-ab-fa-a6"}
```

不要手工写入未经核对的指纹；需要重新确认某个地址的指纹时，用界面上的「重新确认指纹」入口（会话窗口的指纹不一致面板或连接卡片）即可，不必删除应用数据或移除信任库文件。真实密码只放在本地，不要写入仓库、文档或聊天。

### 上一轮构建与自测（基础网络测试，2026-10-20，历史记录）

- host：`cmake --build .work/hap-native-host --target tianguan_diag_host -j 2` 退出 0；原三项内存诊断仍全部 PASS，程序退出 0。
- host 网络自测（不连接真实服务器）：无 `vnc-test.json` → `SKIP network test: no vnc-test.json`，退出 0；有 json 无 pass → `SKIP network test: no vnc-test.pass`，退出 0；配置指向 `127.0.0.1:63999`（无监听）→ `FAIL network test: TCP connect failed: Connection refused`，退出 1，5 ms 内返回；对只 accept 不发 RFB 的本地静默服务 → `PASS TCP connected 127.0.0.1:63998` 后 `FAIL network test: timed out after 20s before authentication completed`，退出 1，实测 20.008 s。空文件、内部换行、超过 512 字节与坏 json 均 FAIL；带末尾 CRLF 的密码被接受并进入连接阶段。自测输出不含密码。
- OHOS：`cmake --build .work/hap-native-ohos --target tianguan_diag -j 2` 退出 0；产物为 AArch64 ELF shared object，`DT_NEEDED` 仅 `libdeviceinfo_ndk.z.so`、`libace_napi.z.so`、`libc++_shared.so`、`libc.so`，无 host 库、无 RPATH/RUNPATH；`RawDecoder::decodeRect` 与 `CSecurityRSAAES::processMsg` 的真实实现符号保留，NAPI 同时导出 `runDiagnostics` 与 `runNetworkTest`。
- `bash app/build.sh` 退出 0；新 unsigned HAP SHA-256 `44070a1fc733075bfd5c57bd016b8fd840b655cbc2e89ed4bf50f7eb8adc9117`，包内 `requestPermissions` 仅 `[{"name":"ohos.permission.INTERNET"}]`，`deviceTypes` 为 `['2in1', 'phone']`。该 unsigned 包的 `modules.abc`、`libtianguan_diag.so`、`module.json`、`pack.info` 与上文设备实测所用签名包逐字节一致。

## 本机 unsigned 构建

从仓库根运行：

```sh
bash app/build.sh
# 或指定另一代理实际生成的原生库
bash app/build.sh /absolute/path/libtianguan_diag.so
```

默认输入为仓库 `.work/hap-native-ohos/libtianguan_diag.so`（原生依赖由仓库根的脚本准备，见根 README「构建」；录屏的软件回声消除还需先运行 `bash scripts/fetch-speexdsp.sh && bash scripts/build-speexdsp-deps.sh ohos`，放在其它依赖脚本之后，CMake 在 OHOS 分支缺 speex 前缀时会报错并提示先运行脚本）。缺少输入明确非零退出，不生成替身。脚本校验 AArch64 shared ELF，复制到模块 `entry/libs/arm64-v8a`；实查 `DT_NEEDED`，若需要 `libc++_shared.so` 则从固定 SDK 复制。SDK 固定 `/home/worker/harmonyos/command-line-tools/26.0.0.821`，使用其 bundled Node、ohpm 和 hvigor，执行 `assembleHap --mode module -p product=default -p buildMode=release`。本工程只有本地 native 类型包及官方 SDK plugin 依赖，不配置签名，不读取 profile、keystore 或凭据，不自动安装。

输出：`app/entry/build/default/outputs/default/entry-default-unsigned.hap`。构建缓存与复制库位于本工程忽略的生成目录。本地 `cpp/types` 只有 API 声明，不编译或替代 `app/native` 实现。构建时 ArkTS 编译告警：`RemoteAbility.ets` 的 `setWindowSystemBarEnable`「This API is unavailable to 2in1」、`Remote.ets` 的 `setPreferredOrientation` 与手柄轴事件 `event.stopPropagation()` 三条 syscap 检查都已用官方 `// @SuppressWarnings syscap` 抑制（前两条是手机门控、2in1 缺该 API；手柄那条是 SDK 26 SyscapChecker 的误报——`api-white-list.json` 按 `file + apiText` 作键，`stopPropagation: Callback<void>` 只有一条 CrownEvent（仅 wearable）记录，`FocusAxisEvent` 的同名同签名声明在同一个 `common.d.ts`、apiText 相同被当成同一个 API，而它本身是 ArkUI.Full 成员、三端可调）。本轮构建 ArkTS:WARN 52 → 50，消失的正是这两条，其余逐条一致；剩余 50 条分布：TianguanClipboard 7、EntryAbility 2、ConnectionStore 4、Remote.ets 2（`'key'` 仅测试目录提示）、PrivacyStore 6、TianguanTrayPlatform 27、RemoteWindows 2。细节见「手机形态与旋转」的「整屏与系统栏（2026-12-08）」。

## 自动化单测（`bash scripts/test.sh`）

纯逻辑回归的统一入口，不需要设备、网络、签名或凭据，不修改源码：

```sh
bash scripts/test.sh            # 原生几何 + ArkTS 连接逻辑
bash scripts/test.sh --native   # 只跑原生几何单测
bash scripts/test.sh --arkts    # 只跑 ArkTS 连接逻辑单测
```

当前覆盖两个套件：

- **原生几何与文本输入**（CTest，2 个用例）：`app/native/tests/view_geometry_test.cxx`（104 项断言）只依赖 C++ 标准库和 `app/native/view_geometry.h`。覆盖 zoom=1 时非 0 pan 仍居中、放大后内容超出时 pan 夹在 `[surface-content, 0]`（纵向同理）、内容小于表面时强制居中、zoom 夹取 `[1, 4]` 且 NaN/inf 回退 1、NaN pan 回退 0、旋转（surface 宽高互换）后重算，以及 `renderStats` 的 surface 点 → 远端像素映射公式。脚本在 `.work/test-native-host` 用 `-DTIANGUAN_GEOMETRY_TEST_ONLY=ON` 做 host 配置后构建 `tianguan_geometry_test` 并跑 `ctest`；该开关只跳过需要 TigerVNC 固定源码与预编译依赖前缀的 `experiments/vnc-core` 子目录，默认 OFF，正常 host/OHOS 构建不变。测试目标只在 `app/native/CMakeLists.txt` 的 host 分支注册，OHOS 分支不编译测试。`app/native/tests/text_input_test.cxx`（47 项断言）覆盖 `app/native/text_input.h` 的严格 UTF-8 解码：ASCII、中文、emoji（非 BMP → UTF-16 代理对）、截断 / 超长 / 代理区码点与非法 UTF-8 一律拒绝，且拒绝时不改动调用方输出；脚本同时构建 `tianguan_text_input_test`（`tianguan_geometry_test` 依赖它），由同一个 `ctest` 执行。
- **ArkTS 连接逻辑**（node，62 个用例）：`app/tests/arkts/connection_codec.test.mjs` 用 node 直接运行。它把 `app/entry/src/main/ets/model/ConnectionCodec.ets` 逐字节复制到临时目录（不改生产源码），用 HarmonyOS SDK 自带的 TypeScript（`.../ets-loader/node_modules/typescript`；可用 `TIANGUAN_TSC` 指向 tsc，或用 `TIANGUAN_SDK_ROOT` 指向 SDK）编译成 `.mjs` 后 import。覆盖连接记录解析与迁移（旧记录无 id 时 id=`host:port`、已有 id 不重写、缺/未知 protocol 归一为 `vnc`、username/domain 缺省 `''`、group/lastConnectedAt 缺省、数组中混入 null/数字/字符串等非法元素时只跳过坏记录而不丢弃整表）、序列化与往返（F8 字段丢失回归）、`pinKeyFor`（VNC `host:port` / RDP `rdp:host:port`）、`defaultPortFor`（VNC 5901 / RDP 3389）与密码 alias（VNC `tianguan:host:port` / RDP `tianguan:rdp:host:port`，同 host:port 不冲突）。

每个阶段打印 `[PASS]/[FAIL] <name>`，结束打印汇总；任一阶段失败脚本以非零状态退出。`ConnectionStore.ets` 只保留文件/密钥库 I/O，纯函数从 `ConnectionCodec.ets` 导入并按原签名再导出，`Index.ets` / `Remote.ets` 的 import 与连接数据格式不变。

真机冒烟（需要设备在线且已解锁、已装签名包、已保存目标连接凭据；脚本会连接并断开真实会话）：

```sh
bash scripts/smoke-device.sh <serial> --name <连接名>
```

可选 `--hap <签名包路径>` 先安装（只 `hdc install -r`，不卸载）、`--timeout <秒>` 调整首帧等待上限、`--keep` 保留设备 `/data/local/tmp` 临时文件；每步 dump、截图与日志写入 `.work/smoke/<timestamp>/`。脚本不修改 `connections.json`、不读取密钥库、不打印凭据。

未覆盖：真机上的手势与输入回传仍按本文其它章节在设备上人工执行；签名安装与真实连接/断开可用上面的 `scripts/smoke-device.sh` 冒烟；RDP 原生后端（FreeRDP、证书校验）没有 host 单测；`ConnectionStore.ets` 的文件读写与系统密钥库路径仍需真机验证。

## 历史验证记录（2026-10-16，纯诊断轮次）

该轮验证时间为 `2026-10-16T01:23:30Z`（UTC）。已运行 `cmake --build .work/hap-native-host --target tianguan_diag_host -j 2` 并执行 `.work/hap-native-host/tianguan_diag_host`，退出 0，同源真实三项全部 PASS：RA2_256 工厂、RFB 3.8 内存 Raw 2×1、Thread 协作退出。随后 `cmake --build .work/hap-native-ohos --target tianguan_diag -j 2` 与 `bash app/build.sh` 均退出 0，完成更新后的 OHOS shared 与 unsigned HAP。实查库依赖包含 `libc++_shared.so`，已随包携带 SDK runtime；包内诊断库与本轮输入经同一 SDK `llvm-strip` 后字节一致。包内 bundle、版本、API26、`2in1` 与 `phone` 双设备已核对（该历史纯诊断包无权限声明）。未重跑未触及的原 host 9 项或 RA2 socket 集成 3 项。此证据仅覆盖该轮 host 诊断、OHOS 编译链接与本机构建/包内核验；该轮未执行设备诊断。网络测试的设备结果见上文「实测结果（2026-10-20，指纹确认实现前的旧测试模式）」的历史记录。

此前纯诊断未签包 SHA-256：`4515858fe96fef2f85b231824ae815c5f02e56c4915dd64cd846213280f37c85`（`deviceTypes` 增加 `phone` 后重新运行 `bash app/build.sh`，退出 0；包内应用及入口 label 均为 `$string:app_name`，对应源资源值为“天关”，官方资源与 ArkTS 编译通过）。该轮输入共享库 SHA-256：`3032d2c0797d4017d0df7f26073bae693e7e5b6bd74f95840ed14433ae15f8bf`。**未签包不可直接作为可安装交付**；该历史包未签名、未装机。

后续如 native 更新，重新构建并核对包内库。签名前需要以下本机材料路径：

- debug profile `.p7b`：bundle 必须为 `cn.alfadb.tianguan`，并包含已登记的 MateBookFold 调试设备；不能默认使用 NetBird profile。
- 与该 profile 匹配的签名证书及私钥/keystore 的本机路径。密码不要写入聊天、源码或文档。

用户已确认当时本包 debug profile 尚未创建；该调试 Profile 后续已于 2026-10-20 创建并完成签名安装（见上文真机验证结果）。新环境发版时需在 AGC / DevEco 生成本包的 debug profile，并提供匹配证书与私钥的本机路径。可使用同一个开发者证书另发本包 profile，但既有证书是否可复用取决于 AGC 的设备与 profile 限制。字段要求见已核对的[官方 profile 格式文档](https://raw.githubusercontent.com/openharmony/docs/master/zh-cn/application-dev/security/app-provision-structure.md)（`bundle-info.bundle-name`、`debug-info.device-ids`）。

获授权并准备匹配的调试签名后，通过官方 HAP 安装/`aa start` 路径启动。以下命令仅在应用已调试签名、安装并启动，沙箱已挂载且诊断文件保存成功后有效；`<实际设备标识>` 必须替换为目标设备的真实标识：

```sh
/home/worker/harmonyos/command-line-tools/26.0.0.821/sdk/default/openharmony/toolchains/hdc -t <实际设备标识> file recv -b cn.alfadb.tianguan "./data/storage/el2/base/haps/entry/files/diag-result.txt" "./diag-result.txt"
```

当前使用的 `UIAbilityContext.filesDir` 属于 module-level context，模块名为 `entry`，因此沙箱路径包含 `haps/entry`，不能省略为短路径。参见[官方 Stage 应用上下文说明](https://raw.githubusercontent.com/openharmony/docs/master/zh-cn/application-dev/application-models/application-context-stage.md)和[官方应用文件访问说明](https://developer.huawei.com/consumer/cn/doc/harmonyos-guides/ide-device-file-explorer)。若 `libtianguan_diag.so` 静态 import 失败，应用尚未进入诊断，不会生成诊断文件；应查看启动及模块加载日志。文件不存在不能视为 PASS。该历史纯诊断轮次未连接设备；网络测试的签名、安装与设备结果见上文「实测结果（2026-10-20，指纹确认实现前的旧测试模式）」的历史记录，该结果只证明连接、RA2_256 认证、首帧与键鼠发送，不证明服务端收到输入，也不代表生产安全策略或完整远程桌面能力。

## 多会话与窗口（2026-10-21，2026-10-23 改为多实例）

本节描述当前多会话窗口模型，接口以 [docs/napi-contract.md](../docs/napi-contract.md) 为准（含 `sessionId`、`pendingCloses`、`takeClipboardOrNull`、`requestFullFrame`、`copyCursor(sessionId, …)`）。

### 原生侧：每个会话独立

- 每个运行期会话有独立 `sessionId`（`createSession` 返回），所有运行期接口都带 `sessionId`。socket、会话线程、输入队列、帧缓冲、光标、`generation` 与剪贴板状态均按会话隔离。
- `generation` 每次重连加一；迟到的帧、迟到的输入和针对旧连接的身份确认都会被拒绝。会话状态以 JSON 返回，界面不解析英文错误串。
- `closeSession(sessionId)` 非阻塞：立即摘除会话、停止读、清输入，线程回收交给后台；`pendingCloses()` 返回尚未回收完的会话数。

### 独立 UIAbility 实例：每会话一个窗口

- 每个远程会话是一个独立的 `RemoteAbility` 实例（`module.json5` 中 `launchType: "multiton"` 与 `removeMissionAfterTerminate: true`，页面 `pages/Remote`）。每次 `startAbility` 都新建实例、任务和顶层窗口，平台不会自动去重，去重由应用负责。
- 窗口名由系统分配（`tianguanN`，递增且不复用），不能从 `sessionId` 推导。进程内用 AppStorage 维护双向注册表：`remote.window.<sessionId>` = 窗口名，`remote.session.<窗口名>` = `sessionId`；ability 在 `loadContent` 之前写入两条键。
- 打开会话（列表「打开」、托盘点会话、新建会话）统一走 `openRemoteWindow(sessionId, 名称, context)`：先查注册表并 `window.findWindow(窗口名)`；窗口存在时，手机上若处于最小化则先按「重开」处理（结束旧实例、用同一 `sessionId` 启动新实例，失败再回到普通激活，见「手机形态与旋转（2026-10-25）」的「最小化与打开」），其余情况按需 `restore()`（仅 2in1）再 `show()`（主窗口在前台时再 `shiftAppWindowFocus`），返回 `activated`；没有窗口才 `startAbility` 启动新的 `RemoteAbility`，最多轮询约 2 秒等注册表出现并校验窗口可找到，返回 `opened`。同一会话的并发打开共享一次在飞请求，双击或「列表 + 托盘」同时触发不会开出两个实例。
- 失败语义：拿不到可用的 ability context 返回 `no-stage`；启动或等待窗口失败返回 `failed` 并结束该会话。**任何失败都不再降级到主窗口内显示**（没有标题、也无法用关窗表示断开）。
- 窗口标题为连接名（拿不到时用 `host:port`，再退到 `sessionId`）；手机形态的会话窗口没有标题栏，2026-12-08 起跳过 `setWindowTitle`（见「手机形态与旋转」的「整屏与系统栏（2026-12-08）」）。
- PC（2in1）与平板的新建会话窗口按屏幕摆放并居中（手机形态跳过，见「手机形态与旋转」的「整屏与系统栏（2026-12-08）」）：优先取窗口自身 `displayId` 对应屏幕（`display.getDisplayByIdSync`），失败回退默认屏；宽 = min(1620, 屏宽×0.92)，高 = min(1080, 屏高×0.88)，下限 640×400，四周留 12 px 余量；`left/top` 取屏幕内居中位置。窗口显示后先让系统完成首次布局（约 400 ms），再用 `resizeAsync` + `moveWindowToAsync` 应用矩形，约 200 ms 后按窗口自身 `windowRect`（并记录 WMS `getAllWindowLayoutInfo` 作交叉核对）确认，未命中最多重试 3 次；全部失败只记日志、保留系统默认摆放，不影响会话。位置与尺寸不持久化，用户之后手动移动/缩放不会被覆盖。

### Dock 与系统窗口选择器

- Dock/任务栏里始终只有一个「天关」应用图标（系统按应用合并，没有公开 API 让每个窗口单独占一个 Dock 条目）。
- 点击这个图标会弹出系统窗口选择器：主窗口和每个远程会话各一张带标题的卡片。点卡片直接激活对应窗口，不必先进主窗口再点「打开」；最小化的实例也仍可从这里激活。
- 选择器只列 ability 主窗口。旧的 `remote-<sessionId>` 子窗口不会出现在其中，这正是本次从子窗口改为独立实例的原因。

### 会话身份：不猜

- 页面只从两处取会话 id：本页所在窗口名经 AppStorage 键 `remote.session.<窗口名>` 解析（主通道，ability 在 `loadContent` 前写入），或显式路由参数 `sessionId`（兼容保留）。两处都没有时报错，显示「无法确定本页所属的会话」，**禁用全部输入**，只留关闭窗口的入口。
- 两处都存在但互相冲突时同样拒绝挂载。没有 FIFO、最近窗口或「取注册表第一个会话」之类的兜底。

### 关窗与退出

- 关闭远程会话窗口（系统标题栏 X）= 断开该会话：`windowStageClose` 放行，页面 `aboutToDisappear` 做清理，`onWindowStageDestroy`/`onDestroy` 删除注册表键，`onDestroy` 调用 `closeSessionById(sessionId)`（手机 / 平板上重开窗口时带着「重开」请求，`onDestroy` 识别后跳过断开、会话保留，见「手机形态与旋转（2026-10-25）」的「最小化与打开」）。只结束该实例，其它会话和主窗口不受影响。程序化关闭（删除连接、彻底退出）先用 AppStorage 标志排除，避免重复结束会话。
- **会话的任务卡片随窗口一起消失**：`RemoteAbility` 配置 `removeMissionAfterTerminate: true`。`terminateSelf()` 默认不会清除任务中心里的 mission（SDK 注释），不配置时关闭会话后多任务里会留下已终止实例的卡片，点回只会提示「会话不可用」。配置后，返回键、失败面板「返回连接列表」、列表菜单「断开」以及全局退出等所有以 `terminateSelf()` 收尾的关闭路径都会把该会话的任务卡片一并清掉；会话仍在（窗口最小化、应用退到后台）时实例没有被终止，卡片照常保留、可切回。主列表 `EntryAbility` 不配置该项：关闭主窗口是 `hideAbility()` 转后台而不是终止，主任务应继续留在多任务里。手机 / 平板最小化后的重开路径先终止旧实例、再按同一 `sessionId` 启动新实例，只依赖会话和窗口注册表，不依赖旧任务记录：旧卡片随旧实例清掉，新实例建立自己的新任务。
- 关闭主窗口 = 转入后台，不退出、不断开会话：拦截主窗口的关闭事件并调用 `hideAbility()`（失败退回 `minimize()`）；托盘未启动时直接 `minimize()`。窗口隐藏后进程、托盘与会话继续运行，托盘或热启动用 `showAbility()` 恢复。
- 托盘菜单的「打开 <会话>」同样走 `openRemoteWindow`，已有窗口就激活；主窗口隐藏时源窗口不在前台，只 `show()` 不再强转焦点。托盘右键菜单送达时系统菜单仍持有焦点，主窗口可能在其后又被抬到前台，因此激活已有窗口会在 250 ms 后再补一次 `show()` + 焦点转移（日志 `remote-window activate` 后又出现 `remote-window reactivate`），保证会话窗口最终在最前。
- **已知限制**：托盘菜单点击会让平台顺带启动一次 `EntryAbility`，其 `onNewWant` 会把主窗口显示出来。主窗口已隐藏时从托盘打开会话，会话窗口会正常出现在最前，但主窗口也会出现在它后面（不遮挡）。曾尝试抑制这次 `onNewWant` 并在 500 ms 后 `hideAbility()` 收回，但真机上会连远程会话窗口一起隐藏、后续 `show()` 也恢复不了（multiton4 回归），因此已回滚；会话可打开性优先。
- 只有「退出」才清理：非阻塞关闭所有会话 → 轮询 `pendingCloses()` 最多 3 秒 → 写 AppStorage `remote.quit = true` → 等待约 400 ms → 移除托盘 → `terminateSelf()`。远程实例每 200 ms 检查该标志并各自 `terminateSelf()`（主 ability 的 `terminateSelf()` 只结束自己），因此不会留下其它 ability 实例。托盘自带的「退出」行由 `onPrepareToTerminate` 接管：首次请求取消并异步清理，5 秒内再次请求直接放行，避免退不掉。

边界：Dock 无法为每个会话显示独立图标（平台按应用合并）；窗口选择器比「直接点 Dock 会话图标」多一次选卡片。注册表是进程内状态，进程重启后自然失效。窗口名由系统分配，重开同一会话会得到新窗口名。关窗即断会话是产品约定，已在真机验证（见文末「验证边界」）。

## 全屏与悬浮气泡径向菜单（2026-11-26）

PC 上的会话窗口可以进入 / 退出全屏，画面里还悬浮一个可拖动的气泡，点开后功能按钮沿弧线展开成径向菜单。两者都只作用于本页所在的那个会话窗口，不涉及其它窗口。

### 全屏（PC）

- 进入时对该窗口调用 `maximize(window.MaximizePresentation.ENTER_IMMERSIVE_DISABLE_TITLE_AND_DOCK_HOVER)`：窗口进入 `WindowStatusType.FULL_SCREEN`，标题栏、Dock 与状态栏隐藏，光标移到顶部热区也不会弹出它们。退出用 `recover()`，由系统还原到进入前的位置与大小（进入前会把当时的 `windowRect` 记进日志，便于比对还原结果）。
- 入口是气泡径向菜单里的「全屏 / 退出全屏」按钮。全屏状态按窗口独立；页面监听该窗口的 `windowStatusChange`，并以窗口上报的状态为准，所以按系统 Esc 或系统手势退出全屏后，按钮文字也会同步回「全屏」。退出前先读一次 `getWindowStatus()`：窗口已不在全屏时只同步页面状态，不调用 `recover()`（对已浮动的窗口调用它会报错 1300001）。
- 手机形态的会话窗口本来就是全屏、没有标题栏，径向菜单里不提供该按钮；平板（非 2in1）与 PC 提供。2026-12-08 起手机会话窗进一步进入沉浸式整屏：`RemoteAbility.applyImmersiveLayout` 在 `onWindowStageCreate` 的 `getMainWindowSync()` 之后、`loadContent` 之前对会话主窗口调用 `setWindowLayoutFullScreen(true)` 与 `setWindowSystemBarEnable([])`，两个调用都是 Promise，失败只 `hilog.warn`、不阻塞开窗；不做恢复（系统栏状态属于本窗口，窗口随会话销毁，窗口内不切页），也不用 `maximize()`（官方文档写明手机上「不生效也不报错」），详见「手机形态与旋转」的「整屏与系统栏（2026-12-08）」。PC 主环 2026-12-08 起为「全屏 / 设置 ▸」，全屏时标题栏与 Dock 隐藏，要先点「全屏」退回窗口态，才能用标题栏最小化或关闭；PC 的 **Sunshine** 会话自 2026-12-20 起主环多一项「粘贴到远端」（全屏 / 粘贴到远端 / 设置 ▸），VNC / RDP 的 PC 主环不变。

### 悬浮气泡与径向菜单

- **外观与位置**：气泡是直径约 44 vp 的圆形，深色半透明底 + 细描边，中央三条短横线暗示「更多」。平时整体透明度约 0.5，鼠标悬停 / 触摸按下时变实到约 0.9，径向菜单展开期间保持变实。新会话首次布局时，气泡完整可见地放在画面右下角，距右边缘和下边缘各约 24 vp（不是贴边半圆）。位置以相对画面区域的归一化坐标（`bubbleFx` / `bubbleFy` ∈ [0,1]）保存在页面状态里；用户拖动 / 吸附过后才连同贴边状态写进 AppStorage 的 `remote.bubble.<sessionId>`（内容 `fx,fy,edge`）。在用户第一次拖动之前，窗口尺寸变化会重新应用右下角默认位置，而不是按旧尺寸的归一化坐标换算——PC 会话窗口打开后约 400 ms 会先自动调整一次大小 / 位置，这样调整后气泡仍距右、下边约 24 vp。手机 / 平板「最小化 → 打开」重开窗口、页面重建后按保存值恢复（未拖动过则仍用默认右下角）；用户拖动过之后，窗口缩放、进入 / 退出全屏、旋转时按新尺寸换算并钳制在画面内，已贴边的保持贴边。会话真正结束（关窗 / 断开）时删除该键，重开窗口则保留；PC 页面不重建，行为不变。
- **点击与拖动**：轻点气泡（按下到抬起位移小于约 8 vp、未触发拖动）切换径向菜单的展开 / 收起；按住并移动超过阈值则拖动气泡跟随指针，拖动开始时先收起菜单。松手时若气泡中心到最近边缘小于约 24 vp，就吸附到该边缘；拖动与点击都由气泡消费，不会传给远端。PC 上鼠标左键拖动同样有效。手势用互斥的 `TapGesture` / `PanGesture` 组合实现，「轻点不拖动、拖动不触发点击」由互斥识别保证。
- **贴边**：吸附后气泡贴在该边缘上，中心向画面内侧缩进约 10 vp（外圈约 12 vp 被窗口裁掉，露出约 32/44，视觉上是大半个圆），透明度约 0.3。窗口最外侧若干像素是系统的窗口缩放边框，从气泡鼓出部分（距窗口边约 10 px 及更内侧）拖动会由气泡接管，可以再拖出来并重新吸附；不要从系统边框区起手。
- **展开方向与两档几何（2026-11-29）**：按钮沿圆弧分布在气泡四周，扇形中心优先朝向画面中心；主环与二级扇面同一套搜索规则（2026-12-06 起改为「不重叠优先」）：先找按钮互不重叠的布局——要求相邻圆心距 ≥ 按钮直径 + 1 vp 余量（1 vp 余量是为了避免刚好相切的布局在像素取整后出现亚像素重叠）；在每个半径上按张角收窄、在 0–360° 内旋转搜索，直到所有按钮完整落在画面内（四个边与四个角都覆盖）；首选半径放不下就把扇面半径每次加大 8 vp 再找，最大 160 vp；所有半径都无解才退回「只要求按钮全在画面内」的旧规则（不再要求不重叠），仍放不下时按钮位置逐点钳制在画面内（两级同规则，不再有「二级不收窄张角」的特判——该特判曾让贴边的二级按钮互相重叠）。尺寸分两档，主环与二级扇面共用同一档：任一层有 4 项或更多就用大号——半径 112 vp、按钮 50 vp、图标 18 vp，否则用小号——半径 76 vp、按钮 44 vp、图标 16 vp。2026-12-08 起主环最多 3 项，因此大号只在设置二级达到 4 项时出现，并且两级同用大号（2026-12-12 起所有 RDP 加「触控屏」，2026-12-22 起所有协议加「录屏」；当前 PC / 手机 + Sunshine 二级 5 项、平板 + Sunshine 二级 4 项、PC / 平板 / 手机 + RDP 二级 4 / 4 / 5 项，见下条）；其余组合两级都是小号（手机 + VNC 二级 3 项、PC / 平板 + VNC 二级 2 项）。张角按项数：2 项 90°（±45°）、3 项 110°、4–5 项 118°，主环与二级同规则（二级 ≤2 项固定 90°）；当前最宽的二级是 5 项，在首选半径 112 vp 下于这 118° 内均分，相邻角距约 29.5°、相邻按钮圆心距约 57 vp（贴角时半径按上面的规则加大、张角相应收窄）。
- **按钮与摆放（2026-12-08 起）**：主环不再有「最小化」「主列表」「关闭」。手机为「键盘」「设置 ▸」两个（键盘在扇形 −端、设置在 +端）；平板（非 2in1）为「键盘」「全屏 / 退出全屏」「设置 ▸」三个；PC（`2in1`）为「全屏 / 退出全屏」「设置 ▸」两个，不显示键盘入口；PC 的 **Sunshine** 会话主环多一项「粘贴到远端」（全屏 / 粘贴到远端 / 设置 ▸，共三个），VNC / RDP 的 PC 主环不变。手机 / 平板用系统返回键断开会话（`onBackPress` 对两者都生效；软键盘打开时第一次返回只收键盘，见「手机 / 平板软键盘与文本输入（2026-12-08）」），手机用系统多任务卡片切换窗口；PC 用标题栏最小化 / ×，全屏时先点「全屏」退回窗口态。菜单只在点击气泡后出现，所有按钮离气泡中心一档半径（76 / 112 vp），开启菜单的那一下不可能直接落到按钮上。动作实现：「键盘」切换系统软键盘，「全屏」复用 `toggleFullscreen()`，「设置 ▸」只换到二级扇面；PC Sunshine 的「粘贴到远端」读本机剪贴板纯文本经 `sendText` 发往远端（见「PC 端「粘贴到远端」（2026-12-20）」）。与被删除的「最小化 / 主列表 / 关闭」一起删除了 `minimizeThisWindow()`、`returnToMainList()` 与 `bubbleMenuDanger()`（「关闭」的红底危险态样式），`disconnectThisSession()` 保留，失败面板的「返回连接列表」仍在用。历史按钮集（2026-11-29 至 2026-12-06）：PC「最小化 / 全屏 / 设置 ▸ / 关闭」、平板「主列表 / 全屏 / 设置 ▸ / 关闭」、手机「主列表 / 设置 ▸ / 关闭」；更早的 p4–p6 记录见「验证边界」。
- **二级「设置」扇面（2026-11-29）**：点「设置 ▸」不执行动作，而是把主环换成它的子扇面（同一气泡锚点、主环隐藏，切换播与开合相同的约 200 ms 过渡）。子扇面内容按会话与形态（`model/BubbleMenu.ets` 的 `settingsSubmenuEntries`）：Sunshine 会话有「远端光标」开关，「本地光标」只在 PC（2in1）上出现（2026-12-09 起，原因见「光标」；VNC / RDP 不出现光标开关，与之前一致）；有音频的协议（Sunshine 与 RDP，VNC 没有）在「远端光标」之后、「信息面板」之前多一项「音频」；所有协议都有「信息面板」，手机再加「横竖屏」（2026-12-09 起仅当窗口允许旋转，见本节「横竖屏」）。项数按组合（2026-12-12 起所有 RDP 加「触控屏」，2026-12-22 起所有协议加「录屏」，见「RDP 触控屏模式」与「会话录屏（2026-12-22）」）：PC（2in1）+ Sunshine 5 项（本地光标 / 远端光标 / 音频 / 录屏 / 信息面板）、平板 + Sunshine 4 项（远端光标 / 音频 / 录屏 / 信息面板）、PC + RDP 4 项（音频 / 录屏 / 信息面板 / 触控屏）、平板 + RDP 4 项（音频 / 录屏 / 信息面板 / 触控屏）、PC / 平板 + VNC 2 项（录屏 / 信息面板）、手机 + Sunshine 5 项（远端光标 / 音频 / 录屏 / 信息面板 / 横竖屏）、手机 + RDP 5 项（音频 / 录屏 / 信息面板 / 触控屏 / 横竖屏）、手机 + VNC 3 项（录屏 / 信息面板 / 横竖屏）；分屏 / 悬浮窗下手机会少「横竖屏」这一项（入口按窗口状态隐藏，切回整屏后恢复）。没有「返回」项：点气泡或点画面收起整个菜单，重新展开总是从主环开始。开关的描边高亮随状态刷新（见下）。
- **「音频」开关（2026-12-06，Sunshine / RDP）**：「设置」二级里的「音频」是**本地静音**开关：远端照常发音频、本地照常解码（解码器状态连续），只把写回调补成静音并丢弃环内积压数据，不累计播放字节 / 欠载统计，恢复后也不会先播陈旧 PCM。默认开启（`audioMuted=false`）；原生只把静音存成会话级标记，断线重连 / 换代不重置。开关状态按连接持久化（2026-12-08）：点开关时立即把 `audioMuted` 写进该连接的 `connections.json` 记录；下次打开这条连接，建会话后立即调用 `setAudioMuted(sessionId, 记录值)`（该接口在会话未连接时也能记录标记，之后每次连接尝试都按它来），所以留在静音的连接重开仍是静音。旧记录 / 缺少该字段按 `false` 处理（音频开启）。开启时图标 `speaker_wave_2` 且按钮带品牌蓝描边（与其它开关「开启 = 描边」一致），禁止时 `speaker_slash`、无描边；点开关后菜单保持展开，页面以 `sessionStatus().audioMuted` 为准回写。NAPI 为 `setAudioMuted(sessionId, muted)`。**已在真机验证界面 / 状态 / 排布**（2026-12-06：手机 Sunshine 二级 5 项、PC Sunshine 二级 4 项；PC + VNC 不出现该项；2026-12-09 起手机为 4 项，见上条）。**静音功能已由用户手动验证正常（2026-12-06，设备与协议未记录；自动化验证当时因主机锁屏、`audio packets=0` 未能触发音频通路）**；RDP 会话的自动化验证只到静音生效（见下方 2026-12-06 验证记录）；平板无设备、未验证；**按连接持久化与重开回填已由用户手动验证正常（2026-12-08，设备与协议未记录；包 persist1）**。
- **二级开关切换后菜单不收起（2026-11-29）**：点「远端光标」「音频」「信息面板」与（仅 2in1 出现的）「本地光标」只切换状态，菜单保持展开、描边高亮随新状态刷新（此前任何按钮动作都会收起菜单）；收起仍走原路径（点画面、点气泡、PC 悬停离开约 1 秒、Esc、画面尺寸变化等）。「横竖屏」「键盘」「全屏」是动作不是开关，执行后收起。
- **图标（无文字标签，2026-11-29 用户要求）**：菜单图标是 HarmonyOS 系统 Symbol 字形（`SymbolGlyph($r('sys.symbol.<名>'))`，字号即图标尺寸，在按钮 Stack 内自动居中，无需手工偏移）：键盘 `keyboard`、全屏 `fullscreen` / 退出全屏 `exit_full_screen`、设置 `gearshape`、粘贴到远端 `text_clipboard`、信息面板 `info_circle`、横竖屏 `rectangle_portrait_rotate`、本地光标 `arrow_up_left`、远端光标 `mouse_fill`、音频开启 `speaker_wave_2` / 禁止 `speaker_slash`；动作 → 字形名的映射在 `model/BubbleMenu.ets` 的 `MENU_SYMBOL_NAMES`，单测逐名核对 SDK 符号表、编译期校验每个字面 `$r`。2026-12-08 起主环不再有「关闭」与红底危险态按钮。两层菜单均无文字标签、仅图标（2026-11-29 用户要求：设置二级的常驻小标签胶囊与 PC 悬停 / 触屏长按的文字提示已全部删除）：PC 鼠标悬停按钮仍让气泡保持变实并暂停约 1 秒收起计时；触屏长按仍不执行动作（防误触）、轻点才执行，两者都不再出现文字。历史形态（2026-11-26 至 2026-11-27）：图标全部自绘，按物理像素统一换算（ArkUI 的 Shape / Path 的 commands 坐标单位是 px，不会随 vp 容器缩放）：绘图区 = `vp2px(16)`（PC 密度约 1.525 时约 24.4 px，手机密度 3.5 时 56 px），Path 的 commands 坐标 = 16 单位设计坐标 × 像素尺寸 / 16，线宽 = 2 × 像素尺寸 / 16，墨迹外接约 14/16 个绘图区且关于按钮圆心对称；当时不用 `SymbolGlyph` 的原因是本机 SDK 里 `sys.symbol` 只出现在类型声明中、没有可核对的符号资源清单（2026-11-28 起图标改用系统 Symbol 字形、菜单改为两级，2026-11-29 起为上面的「设置 ▸」结构；上面这段自绘换算只描述当时的图标实现）。
- **信息面板（2026-11-29）**：「设置」二级里的「信息面板」开关控制，默认隐藏；开关状态按连接持久化（2026-12-08）：切换时立即把 `infoPanelVisible` 写进该连接的 `connections.json` 记录，打开这条连接时会话页按记录恢复可见性，旧记录 / 缺省字段按隐藏处理；该持久化行为已由用户手动验证正常（2026-12-08，设备与协议未记录）。打开后画面左上角（距上、左各 8 vp）显示一块深色半透明圆角小面板，容器与 Text 每个节点都设 `focusable(false)` + `HitTestMode.None`，指针穿透到画面、不影响本地 / 远端光标逻辑；正文是两列布局（每行一个 `Row`：固定宽度 `66fp` 的标签 `Text` + 数值 `Text`，各行数值左边缘一致），每个数值 `Text` 直接读各 `@State` 字段或读它们的方法，刷新走 ArkUI 属性级依赖跟踪。行：「本地 W×H」（画面区域的像素尺寸，vp 字段按窗口密度换算成 px）、「远程 W×H」（远端桌面分辨率）、「帧率」（`renderStats().fps`；拿不到渲染统计时显示「—」，画面静止时 fps 自报衰减到 0、显示 0），Sunshine 会话在状态带对应数据时再加「码率」（送进解码器的视频字节按 ≥1 s 差分 ×8）、「网速」（视频 + 音频字节差分 ×8）与「延迟」（ENet 估计 RTT，原生每 5 s 采样）、「画面延迟」（实际显示的那一帧从主机抓屏到上屏用了多久，见「延迟度量」；数值 = `captureToSwapMsAvg` + `displayBehindMsAvg ?? 0`，四舍五入为整数毫秒，只有最新 `perf` 带 `captureToSwapMsAvg` 时才出现）；VNC / RDP 没有累计字节与 RTT，只有前三行；有键但速率尚未算出（两次采样未凑齐）时显示「—」。数据来源是 `sessionStatus().perf`（2026-11-29 起原生追加 `videoBytes` / `videoFrames` / `audioBytes` / `audioPackets` / `audioLostPackets` 累计键，已有 `rttMsAvg` / `rttMsMin`，契约见 [docs/napi-contract.md](../docs/napi-contract.md) 的「状态 JSON 的 perf」）与 `renderStats().fps`。
- **横竖屏（2026-11-29，仅手机；2026-12-09 起分屏 / 悬浮窗下隐藏，且会话窗创建时即固定方向、不跟随系统旋转；按连接持久化）**：「设置」二级里的「横竖屏」按当前画面宽高判断方向，调窗口 `setPreferredOrientation(PORTRAIT | LANDSCAPE)` 切到另一方向并保持——没有「恢复自动旋转」的第三态，想切回要再点一次。**2026-12-09 起这是手机会话窗唯一的换方向方式**：窗口在创建时就把方向定死，系统「旋转锁定」开关与物理转动都不再改变它。`RemoteAbility` 新增 `applySessionOrientation(main)`，仅手机（`IS_PHONE_FORM`）在 `onWindowStageCreate` 里 `applyImmersiveLayout` 之后、`loadContent` 之前调用：方向优先取该会话所属连接记录里的 `orientation`（`portrait` / `landscape`，由 `toggleOrientation()` 经 `upsertConnection` 写回，重开窗口、应用被杀、重启后沿用），该连接未选择过时按 `display.getDefaultDisplaySync().rotation` 的当前屏幕方向（0 / 2 竖屏、1 / 3 横屏）；进程内记忆 `rememberSessionOrientation` / `rememberedSessionOrientation` 只在会话还没绑定连接记录时兜底（连接记录是唯一真相，一条连接的选择不会泄漏到另一条）；`setPreferredOrientation` 成功打 I 级「remote ability 手机会话窗口竖屏/横屏（按该连接记住的方向 | 按进程内记住的方向 | 按当前屏幕方向）」，失败只 `hilog.warn`，读 display 失败按竖屏，该调用按官方写法加 `// @SuppressWarnings syscap`；PC / 平板不走这个分支，`module.json5` 的 `auto_rotation_restricted` 退为无 JS 时的兜底。`toggleOrientation()` 在发起切换时把目标方向写回当前连接（`upsertConnection`，成功失败都记，其它字段保持不变）并同步进程内记忆，所以重开窗口、应用被杀、重启后该连接仍按用户最后按下的按钮开窗；从未选择过方向的连接按打开时屏幕方向。Sunshine 首连档位同样按会话窗方向选（见「手机 / 平板的分辨率跟随」）。旋转后沿用既有 `onAreaChange` 链（菜单收起、气泡钳制、分辨率跟随请求）；失败只记日志并 toast「横竖屏切换失败」。**分屏 / 悬浮窗下该调用不生效，入口隐藏（2026-12-09）**：`pages/Remote.ets` 新增 `@State rotationBlockedByWindow`，`attachWindowEvents()` 订阅 `'windowStatusChange'` 后用 `currentWindowStatus()` 读一次初值（覆盖「从任务卡片在分屏态重开会话」的情形），判定走显式名单 `rotationBlockedByStatus()`——`SPLIT_SCREEN` / `FLOATING` → 隐藏，`FULL_SCREEN` / `MAXIMIZE` → 显示，`MINIMIZE` / `UNDEFINED` 不改变（不按「是否 FULL_SCREEN」判：手机整屏可能上报 `FULL_SCREEN` 或 `UNDEFINED`）。入口在每次打开菜单时现算：`bubbleMenuEntries()` / `bubbleMenuLargeFan()` 传 `showRotateEntry()` = `phoneUi && !rotationBlockedByWindow`，`model/BubbleMenu.ets` 的 `settingsSubmenuEntries` 第 3 参改为 `showRotate`（2026-12-09 起第 2 参为 `showLocalCursor`、`showRotate` 移到第 4 参，见「光标」）、`mainBubbleMenuEntries` 新增可选第 5 参 `showRotate` 与第 6 参 `showLocalCursor`（不传时分别回退 `phoneUi` / `pcUi`，宿主单测 4 参调用语义不变）；状态变化沿用既有 `closeBubbleMenu('window-status')` 收起菜单，下次打开按新状态重建扇面与数量。`toggleOrientation()` 另加保险：`rotationBlockedByWindow` 为 true 时直接返回并记 I 级日志。日志：`attachWindowEvents()` 打「remote window status initial=<数值>(<枚举名>) rotationBlocked=…」，`onWindowStatusChange()` 打「remote window status change=<数值>(<枚举名>) rotationBlocked=…」，保险命中打「remote 横竖屏切换忽略：分屏/悬浮窗下 setPreferredOrientation 不生效」。**真机验证（2026-12-12，手机 PLA-AL10，包 `tianguan-1.1.0-debug-orientstore-signed.hap`，sha256 `f7e0ac1a…`）**：切横屏 → 系统返回结束会话 → `aa force-stop` 杀进程 → 重开同一连接直接横屏，日志「remote ability 手机会话窗口横屏（按该连接记住的方向）」，切回竖屏后重复同样步骤仍竖屏；连接互不影响——18 记录为 `landscape` 时打开从未选过方向的 62 仍竖屏、日志「remote ability 手机会话窗口竖屏（按当前屏幕方向）」，63 与 Win12 的记录不被补默认值；连接编辑表单不改直接保存，`connections.json` 规范化后的 diff 为空、方向保留；开窗方向优先级确认为连接记录 >（记录不可得时）进程内记忆 > 屏幕方向，记录存在但从未选择过方向时按屏幕方向且不落进程内记忆（避免其它连接被带动）。边界：「按进程内记住的方向」兜底分支未在真机构造；`RemoteAbility` 在连接存储未初始化时会先初始化（覆盖进程被杀后从多任务卡片恢复会话窗的场景）。附带观察：本轮 RDP 18 远端未响应 resize（verdict=failed，与方向无关）。
- **动画**：菜单展开时按钮从气泡中心沿自己的半径弹出（位移 + 缩放），耗时约 200 ms；收起时反向缩回气泡中心。
- **收起时机**：再次点击气泡；点击 / 触摸画面其它位置；PC 上鼠标离开气泡与菜单区域约 1 秒；执行「键盘」「全屏」或「横竖屏」后；「设置 ▸」只是换到二级扇面、二级开关（本地 / 远端光标、音频与信息面板）切换后菜单保持展开（见上），都不收起；菜单展开时按 Esc 收起菜单，这次 Esc（按下与抬起）都不转发给远端，菜单未展开时 Esc 仍按原规则转发远端。菜单展开时，画面上第一次按下只用于收起菜单：这一次按下及其后续移动、抬起都不发给远端（触屏与鼠标两条路径都如此），被吞掉的按下 / 移动也不会更新本地绘制的远端光标位置；菜单未展开时画面点击行为不变。若这次抬起事件丢失（窗口重排、远端弹窗等），约 2 秒没有该序列的后续事件后自动取消吞事件；窗口失焦、页面隐藏、窗口重新显示、菜单开合时也会清除吞状态。菜单开合时还会补发一次旧按键释放：新的鼠标按下若发现上一次抬起丢失（本地仍记着按键按下），先释放旧按键再处理本次按下，避免第一次点击被静默丢弃。进入 / 退出全屏后直接收起菜单（布局重排后系统可能不再派发悬停离开事件）。
- **事件隔离与焦点**：气泡和菜单按钮都是画面区（`remote_area`）的兄弟节点，落在它们上的鼠标 / 触摸事件不会进入远端输入；指针进入气泡 / 菜单时，客户端本地绘制的远端光标也会隐藏，不会留下幽灵光标。气泡与菜单按钮均 `.focusable(false)`：页面 / 窗口重新获焦时系统不会在它们上画焦点框，点击也不会把键盘焦点从画面（`remote_area`）或页面根（`page_root`）上抢走。
- **为什么去掉「固定」**：径向菜单点开即用、点别处收起，不需要一个常驻的按钮条；「固定 / 取消固定」以及自动延迟收起的状态随之删除。历史形态（2026-11-25 至 2026-11-26）：顶部中央把手 + 横向浮动操作栏（固定 / 最小化 / 全屏 / 断开），2026-11-26 起被悬浮气泡 + 径向菜单取代。
- **验证状态（2026-11-26 p4 + 2026-11-27 p5 手机主列表 + p6 PC 最小化）**：p4 的 PC 与手机结果如下；手机首按钮已于 2026-11-27 改为「主列表」并在 p5 验证通过（见「已真机验证」的「手机『主列表』按钮」）；PC 最小化回归已于同日 p6 在 PC 上通过（见「已真机验证」的「PC 悬浮气泡菜单冒烟」）。PC：四个图标的墨迹最大外接均为 21 px、中心与按钮圆心偏差 ≤1 px（「退出全屏」由上一版 18×18 扩到 21×21）；3 个循环 × 10 步混合压力序列中应到达远端的点击 27/27 次到达、应被吞掉的「点画面收起」3/3 次未发出远端指针（33 次鼠标按下：6 次 swallow=true 均无远端行，27 次 swallow=false 均恰有 report mask0 / mask1 / release 三行）；最小化 → 主列表「打开」第一次点击即恢复，专测 5/5 + 压力序列 3/3 = 8/8；悬停提示出现 / 消失、菜单收起时键盘输入、断开均正常。手机（p4 轮）：气泡距右 / 下边 84 px = 24 vp；p4 时首按钮为「最小化」（横线 48×6）、断开 50×50（绘图区均 56×56、中心偏差 0.5 px）；点画面收起、长按首按钮出现文字提示且松手不执行、轻点后退后台、主列表「打开」恢复后气泡位置保持、菜单展开时点远端 dock 图标只收起菜单、贴边吸附与拖出、断开均正常。**2026-11-27 起手机 / 平板首按钮由「最小化」改为「主列表」（`startAbility` 拉起主列表、不 minimize、会话保持，从列表「打开」恢复），手机 p5 已通过；PC 最小化回归已于同日 p6 通过；手机横竖屏 / 平板未测。** 证据目录：`.work/bubble-verify/`（p4 索引 `p4-INDEX.md`、p5 索引 `p5-INDEX.md`、p6 索引 `p6-INDEX.md`，不入库）。**按钮集注记（2026-11-29）**：以上记录对应的是当时的按钮集——p4 PC「最小化 / 全屏 / 断开」、手机「最小化 / 断开」，p5 手机「主列表 / 断开」，p6 PC「最小化 / 全屏 / 断开」（2026-11-28 至 2026-11-29 之间的 Sunshine 两级菜单为「最小化 / 全屏 / 光标 ▸ / 断开」）——不能作为 2026-11-29 结构（主环「设置 ▸ / 关闭」、设置二级、信息面板、横竖屏、两档几何、菜单无文字标签仅图标——2026-11-29 用户要求，常驻小标签与悬停 / 长按提示已删）的验证证据；该轮当时只有构建与模型单测通过，现已在 2026-11-29 同日三轮真机复验通过——手机 PLA-AL10 的 VNC 62（`settings3` 包）与 Sunshine Win12（`settings4`）两轮、PC SLM-W32 + VNC 62（`settings4`）一轮把本节行为全部走完（主环与二级按钮集、两档几何与张角、两层无文字标签、二级开关不收起、信息面板、手机横竖屏、贴边避让），设备、时间、包名与关键数字见「验证边界」的「悬浮球径向菜单改版真机复验（2026-11-29）」，证据索引 `s4ph-INDEX.md` / `s5ph-INDEX.md` / `s6pc-INDEX.md`，PC + Sunshine 的 `settings4` 轮见 `s7pc-INDEX.md`。**2026-12-08 主环改造后的验证**：手机 PLA-AL10 + VNC 62（`ime1` 的 k1ph 轮；`ime2`–`ime4` 的 k2ph 轮、`ime5`–`ime7` 的 k3ph 轮，最终代码为 `ime7`）——主环恰 2 个按钮（键盘在扇形 −端、设置在 +端）、直径 44 vp、半径 76 vp；设置二级 2 项（信息面板 / 横竖屏）；软键盘弹出高度 1099 px、按键区顶边屏幕 y=1733，键盘开 / 关时远端画面像素零差别、`remote_area` 无 `onAreaChange`、远端分辨率不变；候选上屏「你」经 `insertText` 1 字符到 `sendText` 返回 `QUEUED`，退格（`deleteLeft`）与完成（`sendFunctionKey`）回调到达；键盘打开时点画面键盘保持，返回键第一次只收键盘且会话保持、第二次断开回天关主列表；悬浮球与菜单钳制在键盘上方（键盘开时气泡 [1078,1572][1232,1726]，收起后回 [1078,2496][1232,2650]）；点下方（本地 y=2064）再开键盘画面整体上移 691 px（截图互相关实测一致，平移后点击落点偏差 (−1,+4) px），点上方（本地 y=564）不上移；横屏 2832×1316 键盘高 777 px、气泡与菜单在键盘上方、不上移。PC SLM-W32（`192.168.50.183:43833`）+ VNC 61（`ime1` 的 k1pc 轮）：主环恰「全屏 / 设置 ▸」2 个按钮、无键盘入口，直径 44 vp、半径 76 vp；设置二级 1 项（信息面板）；全屏往返后仍 2 个按钮；标题栏 × 断开、标题栏最小化后会话保持且列表「打开」恢复；物理按键仍经 `onKeyPreIme` 转发。**最终包在 PC 上的回归由另一任务进行**（PC 回归已于 2026-12-09 用 `rotatepin` 包在 SLM-W32 完成，见「PC 回归（2026-12-09，SLM-W32）」）。证据索引 `.work/bubble-verify/k1ph-INDEX.md` / `k1pc-INDEX.md` / `k2ph-INDEX.md` / `k3ph-INDEX.md`（不入库）。**按钮集注记（2026-12-08）**：上面 2026-11-29 至 2026-12-06 各轮记录对应旧按钮集（PC「最小化 / 全屏 / 设置 ▸ / 关闭」、平板「主列表 / 全屏 / 设置 ▸ / 关闭」、手机「主列表 / 设置 ▸ / 关闭」），不能作为 2026-12-08 起「全屏 / 设置 ▸」「键盘 / 设置 ▸」「键盘 / 全屏 / 设置 ▸」结构的证据。
- 窗口激活：主列表对已存在的会话窗口点「打开」时，PC 上若窗口最小化，先 `restore()` 再 `show()`，保留浮动窗口的位置与大小（`restoreIfMinimized` 仅 2in1 生效）；手机 / 平板上最小化的窗口在本进程内拉不起来，改为重开窗口并保留会话（见「手机形态与旋转」的「最小化与打开」）。读不到窗口状态时按「未最小化」处理，仍走原来的 `show()` 路径。

## 会话录屏（2026-12-22，未发版）

会话页把远程画面与可选声音录成 MP4。功能于 2026-12-22 实现，尚未发版；真机验证已完成（PC SLM-W32 四轮 `record1`–`record4`、手机 PLA-AL10 一轮 `record2`、`record7` 的用户手测，以及 `record9` / `record10` / `record11` 在手机上的分轨录音验证），范围与证据见本节「验证边界」。

### 入口与交互

- 会话页悬浮球「设置 ▸」二级菜单新增「录屏」，VNC / RDP / Sunshine 三协议都显示。
- 点开后可选「远程主机音频」与「本地麦克风」两个开关，默认都关；VNC 没有远程音频，只显示「本地麦克风」。
- 点「开始录制」开始；录制中画面左上角显示红点与已录时长，点该指示器或再点菜单项（条目变为「停止录制」）即停止。

### 画面管线

- 原生渲染线程在每一帧显示上屏（swap）之后，把同一帧纹理按远端原分辨率再画一次到 H.264 硬件编码器的 Surface（优先硬件编码器；30 fps 上限；关键帧间隔 2 s；码率按分辨率：≤720p 6 Mbps、≤1080p 8 Mbps、≤1440p 16 Mbps、其它 25 Mbps）。
- 覆盖两条呈现路径：VNC / RDP 的 BGRA 纹理与 Sunshine 的零拷贝外部纹理。BGRA 路径（VNC / RDP）的录制着色器做 BGR→RGB 通道交换，与显示路径一致（此前直接输出导致 R/B 互换，2026-12-22 第一轮真机暴露后修正）。
- 远端分辨率中途变化时，录制视口按每帧送来的当前远端尺寸重新计算并等比缩放居中（黑边），编码尺寸仍是开始录制时的远端尺寸（此前用启动尺寸，跨比例时被拉伸，2026-12-22 第四轮修正）。
- 视频帧时间戳：编码器透传的是纳秒，按微秒归一化并吸附到 1/30 s 网格（`snapToFrameGrid`），避免 90 kHz 时基下出现 `r_frame_rate=90000/1` 与解码 DTS 告警（此前把纳秒当微秒，40 s 录成 39900 s，2026-12-22 第一轮真机暴露后修正）。
- 静止画面每 1 s 重提上一帧（`newFrame=false`，上限 1 帧/秒），停止时在有上一帧的前提下补最后一帧，保证无新帧时时间线仍连续（此前静止画面只有 1 帧，2026-12-22 第一轮真机暴露后修正）。
- 只画远端画面，不录悬浮球、菜单与标题栏。

### 音频管线

- 远程音频在 RDP rdpsnd 与 Sunshine Opus 解码后的 S16LE PCM 两路「送系统播放器的填充回调」处分路，不受本地「音频」静音开关影响。
- 音频编码器回调补全 `onStreamChanged`（此前启动报 `Callback onStreamChanged is nullptr`、音频编码器启动失败，2026-12-22 第一轮真机暴露后修正）；麦克风采集器注册 `FastStatusChange` / `SensitiveRecordPermit` 回调（消除 `SetCapturerFastStatusChangeCallback ... is nullptr` 等 E 级日志，2026-12-22 第三轮修正）。
- 本地麦克风用原生 OH_AudioCapturer（48 kHz 单声道，采集源由回声消除模式决定，见下节；需 `ohos.permission.MICROPHONE`；勾选「本地麦克风」并点「开始录制」时检查权限，未授权则弹系统授权框）。
- 两路都重采样到 48 kHz 立体声后混成一条 AAC-LC 128 kbps 音轨（默认；两路都开且勾选「分轨录音」后另写分轨，见下节）；VNC 会话没有远程音频，只能录麦克风。
- 视频时间戳按上述 1/30 s 网格归一化，音频按累计采样数打微秒时间戳，音画对齐。

### 回声消除

- **现象（用户手测，2026-12-22）**：同时录「远程主机音频」+「本地麦克风」且本机外放时，扬声器放出的远程声音被麦克风再收一遍，录出的音轨有回音。
- **按设备形态选模式**：`pages/Remote.ets` 用 `deviceInfo.deviceType` 调 `model/RecordingControl.ets` 的 `recordingEchoCancelMode`；手机 / 平板 → 系统回声消除（麦克风采集源用 `AUDIOSTREAM_SOURCE_TYPE_VOICE_COMMUNICATION`，由系统处理）；PC（2in1）→ 应用内软件回声消除（speexdsp MDF，麦克风采集源仍是普通 `MIC`）。NAPI `startRecording` 新增第 7 个参数 `echoCancel`（`0` 不处理 / `1` 系统 / `2` 软件），契约见 [docs/napi-contract.md](../docs/napi-contract.md)。
- **过程**：先全量切到系统模式出 `record5`，用户手测「手机效果还行，PC 上消除过度直接变杂音」；因此 PC 改走软件回声消除出 `record6`，用户手测「手机和 PC 基本都正常了」。
- **软件回声消除实现**：`app/native/recorder_aec.h` / `.cxx`（`record::EchoCanceller`：帧长 480、滤波器 14400 样本 ≈300 ms；参考信号 = 渲染器实际写出的 PCM，两路音频的 fill 回调在填完渲染器缓冲后调用 `recordingPushPlaybackPcm`；静音时参考就是零；参考队列积压超过滤波器长度丢最旧）。
- **依赖与脚本**：新依赖 libspeexdsp 1.2.1（BSD-3，与 libopus 同类，不 vendor）——`scripts/fetch-speexdsp.sh`（固定 sha256 `8c777343e4a6399569c72abc38a95b24db56882c83dbdb6c6424a5f4aeb54d3d`，与 Xiph 官方 `SHA256SUMS` 一致）与 `scripts/build-speexdsp-deps.sh ohos|host`（上游无 CMake，用 autotools configure 交叉编译；OHOS 产物为 AArch64 静态库，`DT_NEEDED` 不新增 `.so`）。
- **宿主单测**：`tianguan_recorder_aec_test` 5 个用例——无参考透传 0 LSB 偏差、合成回声（延迟 100 ms ×0.8）ERLE 18.65 dB、参考不足透传、任意分块、积压裁剪。

### 分轨录音

- **开关**：录屏弹层新增 Checkbox「分轨录音（远程 / 麦克风 / 混轨）」，默认关（关 = 单轨混轨，与之前完全一致）；Checkbox 始终显示（VNC 只有麦克风时也显示）并绑定 `.enabled(recordingStemsAvailable())`；仅当「远程主机音频」与「本地麦克风」同时勾选时该 Checkbox 才可用，不满足时 `opacity 0.4` 置灰；可用性由 `RecordingControl.ets` 的纯函数 `recordingStemsAvailable(protocol, wantRemote, wantMic)` 决定；分轨已勾选时，取消「远程主机音频」或「本地麦克风」任一，分轨自动变为未勾选并置灰，重新勾回音频源不会自动勾回（`Remote.ets` 的 `syncRecordingStemsAvailability()`，两个音频源 Checkbox 的 `onChange` 调用）。
- **轨道顺序与码率**：只有「远程主机音频」与「本地麦克风」同时勾选且勾选分轨时才产生三条 AAC 48 kHz 音轨，顺序固定：混轨（128 kbps 立体声，必有）→ 远程分轨（96 kbps 立体声）→ 麦克风分轨（64 kbps 单声道）；其它任何情况都只有一条混轨（128 kbps 立体声），不会出现只选一路也产生两条重复轨（旧规则曾如此，已改）。混轨 = 远程 + 回声消除后的麦克风；远程分轨 = 远程原始音频；麦克风分轨 = 回声消除后的麦克风。绝大多数播放器默认播第一条，即混轨；ffmpeg 默认选轨也是混轨（按声道数→码率）。文件体积比单轨每分钟约多 1.2 MB。
- **实现**：`app/native/record_mixer.h` / `.cxx` 新增 `pullSource(source, out, frames)`（只消费指定源）与 `mixStereo(a, b, out, frames)`；`recorder_audio.cxx` 改为多编码器结构（AacEncoder 列表，各自输入队列 / 输出 / EOS；混轨 `AddTrack` 失败则启动失败，分轨失败只丢弃该轨继续）；`RecordingOptions` / NAPI `startRecording` 新增第 8 个参数 `stems: boolean`（`docs/napi-contract.md` 已更新），`sessionStatus` 的 `recording` 新增 `audioTracks` 字段；`RecordingControl.ets` 新增 `recordingStemsAvailable(protocol, wantRemote, wantMic)`，Checkbox 恒显示并绑定 `.enabled(recordingStemsAvailable())`，不满足时 `opacity 0.4` 置灰；原生侧 `stems = opts.stems && opts.remoteAudio && opts.microphone`，分轨请求但未满足时记 info 日志 `audio: stems requested but needs both remote and microphone; using single mixed track`；`pages/Remote.ets` 新增 `syncRecordingStemsAvailability()`，两个音频源 Checkbox 的 `onChange` 调用，音频源不满足时把分轨自动清为未勾选（置灰仍由 `recordingStemsAvailable()` 驱动），重新勾回不会自动勾回。
- **验证证据（2026-12-22/23，手机 PLA-AL10，`record9`（已被 `record10` 取代），证据 `.work/record-verify/stems/INDEX.md`，不入库）**：构建 `cmake --build .work/hap-native-ohos --target tianguan_diag -j 4` 退出 0、`bash scripts/test.sh` ALL PASS（ctest 4/4，`record_mixer` 104 checks；ArkTS 82/82）、`bash app/build.sh` BUILD SUCCESSFUL，未签名 HAP sha256 `2d41a95a3fb10b2bfc08af3f6ec55867f236bcefa18a76c3db0ad9fafb111002`；签名包 `.work/tianguan-signed/tianguan-1.1.0-debug-record9-signed.hap` sha256 `d4a9dee3f14629e38f28e9654837cb65ac8d46a5afa720711af6dcef96549d1a`，仅 `install -r` 到手机（PC SLM-W32 当时离线未装）；中间 `record8` 包因原生编译失败打成旧库，作废。S1 RDP 18 远程 + 麦克风 + 分轨 12.6 s → 1 视频（h264 892×1920 30/1）+ 3 音频（index1 aac 48000 stereo 127785 bps、index2 stereo 95839 bps、index3 mono 63959 bps，三轨均 12.608 s），`ffmpeg -v error -map 0 -f null -` 0 行，ffmpeg 默认选 index1 混轨，hilog `audio: 3 audio track(s)`、无 AddTrack 失败，远程轨数字静音（远端未发声）、麦克风轨与混轨非静音（max ≈ −52 dB）；S2 VNC 62 麦克风 + 分轨 10.6 s（旧规则）→ 1 视频 + 2 音频（混轨 / 麦克风 mono 63963 bps），0 告警，默认混轨，旧规则下曾出现混轨与麦克风轨重复、已改为仅一路时不出分轨，新规则下 VNC + 麦克风只有一条混轨（已由 `record10` 的 N2 复测通过）；S3 RDP 仅远程、分轨不勾 10.5 s → 1 视频 + 1 音频，与旧版一致；收尾回主列表、hilog 恢复、沙箱清空、三文件入相册。
- **验证证据（2026-12-23，手机 PLA-AL10，`record10`（已被 `record11` 取代），证据 `.work/record-verify/stems2/INDEX.md`，不入库）**：N1 VNC 62 仅勾本地麦克风 → 分轨 Checkbox `enabled=false`（置灰）；RDP 18 仅勾麦克风 → `enabled=false`，再勾远程主机音频 → `enabled=true`（dumpLayout 原文 + 截图 `N1-*.jpeg`）；N2 RDP 18 两路 + 分轨全勾后取消远程主机音频 → Checkbox 保持 checked 但置灰，录 10.56 s → 1 视频 + 1 音频（aac stereo 127744 bps），`audio: 1 audio track(s)`，解码 0 告警，默认混轨；N3 RDP 18 两路 + 分轨 → 1 视频 + 3 音频（混轨 stereo 127742 / 远程 stereo 95807 / 麦克风 mono 63955 bps），各 10.517 s，`audio: 3 audio track(s)`，解码 0 告警，ffmpeg 默认选混轨；收尾正常。
- **验证证据（2026-12-23，手机 PLA-AL10，`record11`（最终），证据 `.work/record-verify/stems3/INDEX.md`，不入库）**：分轨联动取消 L1–L4 全部通过——L1 依次勾选远程主机音频、本地麦克风、分轨后 dumpLayout 三项 `enabled=true`、`checked=true`；L2 取消「远程主机音频」→ 分轨 `enabled=false`、`checked=false`（截图 `L2-remote-off.jpeg`）；L3 重新勾回远程主机音频 → 分轨 `enabled=true`、`checked=false`（不自动勾回）；L4 两路 + 分轨勾上后取消「本地麦克风」→ 分轨 `enabled=false`、`checked=false`（截图 `L4b-mic-off.jpeg`）；L5 取消关闭弹层、回主列表、沙箱无新文件、pid 不变。
- **未验证**：PC 上的分轨（`record11` 未装到 PC）；相册播放器实际默认播哪一轨（只验证了轨道顺序与 ffmpeg 的选轨）；远端真实发声时的分轨内容；三条音轨对音画同步无影响未单独测（三轨时间戳同源）。

### 封装与保存

- OH_AVMuxer 把 MP4 写到应用沙箱 `filesDir/recordings/`，文件名 `TG-yyyymmdd-hhmmss.mp4`。
- 停止后原生收尾（等编码器 EOS、写文件尾）；页面调用 `PhotoAccessHelper.showAssetsCreationDialog`（系统弹窗确认）存入相册「视频」，成功后删除沙箱文件，取消则丢弃。
- 用户取消删文件并提示「已取消保存」；保存异常保留文件并提示「保存失败，录像文件已保留在应用内」。

### 权限

- `app/entry/src/main/module.json5` 新增 `ohos.permission.MICROPHONE`（user_grant），用于「本地麦克风」；勾选「本地麦克风」并点「开始录制」时先 `checkAccessToken`，未授权则通过 `requestPermissionsFromUser` 申请，拒绝则不启动并提示「需要麦克风权限」。
- `module.json5` 已用 json5 解析器真实加载，`requestPermissions` 含 `MICROPHONE`。

### NAPI 契约变化

- 新增 `startRecording(sessionId, outPath, width, height, remoteAudio, microphone, echoCancel, stems)` 与 `stopRecording(sessionId)`；第 8 参数 `stems: boolean` 选择是否分轨（缺省 / 非分轨为 `false`；仅当 `remoteAudio` 与 `microphone` 同时为 `true` 且 `stems` 为 `true` 时写三条轨，否则只写一条混轨，见「分轨录音」）；`sessionStatus` 新增 `recording` 字段（`state`: `idle` / `recording` / `finalizing` / `saved` / `error`；`audioTracks` 为实际写入的音频轨数量）；会话关闭前原生自动收尾。契约已写入 [docs/napi-contract.md](../docs/napi-contract.md)。

### 文件清单

- 原生：`app/native/recorder.h` / `recorder.cxx`（生命周期、混流器、状态）、`recorder_video.cxx`（H.264 Surface 编码 + EGL 绘制）、`recorder_audio.cxx`（AAC、麦克风、swresample 重采样）、`record_mixer.cxx`（混音 / 多源拉取，宿主可单测）、`recorder_aec.h` / `recorder_aec.cxx`（`record::EchoCanceller`，speexdsp MDF，宿主可单测）、`tests/record_mixer_test.cxx`、`tests/recorder_aec_test.cxx`；挂接在 `render.cxx`（两条呈现路径 swap 之后）、`sunshine_audio.cxx` 与 `rdp_backend.cxx`（音频填充回调；填完渲染器缓冲后调用 `recordingPushPlaybackPcm` 提供回声参考）。
- 链接库新增 `libnative_media_venc.so`、`libnative_media_avmuxer.so`、`libnative_media_acodec.so`；OHOS 产物静态链接 libspeexdsp（AArch64 静态库，`DT_NEEDED` 不新增 `.so`）。
- ArkTS：`model/RecordingControl.ets`（纯逻辑，含分轨开关可用性）、`model/BubbleMenu.ets` 菜单项、`pages/Remote.ets` 交互、`module.json5` 新增 MICROPHONE 权限。

### 验证边界

#### 已验证（真机）

最终代码构建 / 单测证据（2026-12-23）：

- `cmake --build .work/hap-native-ohos --target tianguan_diag -j 4` 退出 0；`bash scripts/test.sh` ALL PASS（ctest 4/4：`view_geometry`、`text_input`、`record_mixer`（104 checks）、`recorder_aec`；ArkTS `connection_codec` 82/82）；`bash app/build.sh` BUILD SUCCESSFUL；未签名 HAP `app/entry/build/default/outputs/default/entry-default-unsigned.hap`，sha256 `5a5d022812b14f4bd5aa043255029224881b3dd34a13250e11f33231af543608`；`module.json5` 已用 json5 解析器真实加载，`requestPermissions` 含 `MICROPHONE`。
- 调试签名包 `.work/tianguan-signed/tianguan-1.1.0-debug-record11-signed.hap`（ACL 调试 profile，sha256 `fd4d3678d321d25b641f605e2559eb946cbb42fdc159d8a30990b4b3731f9c98`）已 `install -r` 到手机 PLA-AL10（`192.168.50.199:37193`；PC SLM-W32 离线未装）；最终代码为 `record11`。上一版为 `record10`（`tianguan-1.1.0-debug-record10-signed.hap`，sha256 `744ca352ba414ee62e39115a17b46a61473584e01f7e4001c3761a54eb7c5766`，未签名 HAP sha256 `4a64609de7a53b63eb06dd922c71f1c835b67246991495f3bdcb1e4d393f5fbd`，已被 `record11` 取代）；更早的 `record9`（`tianguan-1.1.0-debug-record9-signed.hap`，sha256 `d4a9dee3f14629e38f28e9654837cb65ac8d46a5afa720711af6dcef96549d1a`，未签名 HAP sha256 `2d41a95a3fb10b2bfc08af3f6ec55867f236bcefa18a76c3db0ad9fafb111002`，已被 `record10` 取代），曾 `install -r` 到手机 PLA-AL10（PC 当时离线未装）；更早的 `record7` 包（`tianguan-1.1.0-debug-record7-signed.hap`，sha256 `5db4bae45d17d96e46b51935b8f2cd5517d0befe41fe4905a955c6bf6e20e301`，未签名 HAP sha256 `06badf3828490bdc0fff52a186e9680c952ce4add0b537b9add12a94d7343bdf`，已被 `record9` 取代）曾 `install -r` 到 PC SLM-W32（`192.168.50.183:43833`）与手机 PLA-AL10；更早 PC 验证用 `record4`（sha256 `e0d1ec0f4b928257de06fcbdf063225ed8233e185341f499e9cd0ddd2ad1a29d`）、手机验证用 `record2`（sha256 `4363484d…`）。中间 `record8` 包因原生编译失败打成旧库，作废。

真机证据（目录均不入库，各目录有 `INDEX.md`）：

- **PC SLM-W32，`record1`（sha256 `398773d2…`，证据 `.work/record-verify/pc/INDEX.md`）**：第一轮暴露 4 个缺陷——音频编码器回调缺 `onStreamChanged`（带音频录制无法启动）、BGRA 路径 R/B 通道互换、`pts` 把纳秒当微秒导致 40 s 录成 39900 s、静止画面仅 1 帧；均已修正。
- **PC SLM-W32，`record2`（sha256 `4363484d…`，证据 `.work/record-verify/pc2/INDEX.md`）**：VNC 静止 10 s → 10.033 s / 12 帧、颜色正确；RDP 仅远程音频 15 s → AAC 720 帧 / 15.34 s（远端数字静音）；Sunshine 双开关 15 s → AAC 15.36 s、mean −62.5 dB；跨流重启 40 s 录制不中断、pts 单调；录制开销：不录制 in 22.675 / out 22.600 fps vs 录制中 22.475 / 22.500 fps（−0.9% / −0.4%），`dropped=0`；60 s 长录 6,127,968 B、1249 视频帧 / 2830 音频帧、无崩溃。
- **PC SLM-W32，`record3`（sha256 `069b64e5…`，证据 `.work/record-verify/pc3/INDEX.md`）**：视频时间戳网格生效——Sunshine 双开关 20 s：H.264 1680×1050、`r_frame_rate=30/1`、420 帧、`duration=20.30 s`，`ffmpeg -v error -i … -f null -` 0 行，pts 全部落在 1/30 s 刻度；AAC 20.37 s；三条采集器 E 级日志 0；VNC 静止 10 s → 10.033 s、末帧比停止早 0.268 s。
- **PC SLM-W32，`record4`（sha256 `e0d1ec0f…`，证据 `.work/record-verify/pc4/INDEX.md`）**：录制中流 1680×1050 → 1280×960，hilog `video: frame 1280x960 -> viewport 1400x1050 in 1680x1050`，抽帧左右各 140 px 纯黑边、居中无拉伸（等比假设像素差 2.47 vs 拉伸 8.54）；ffprobe 仍 1680×1050、30/1、39.23 s、解码 0 告警；基础回归（双开关 15 s）AAC 48 kHz 立体声 15.55 s、0 告警。
- **手机 PLA-AL10，`record2`（sha256 `4363484d…`，证据 `.work/record-verify/phone/INDEX.md`）**：之后的 3 处修正未在手机上复测。VNC 纯视频竖屏静止 10 s：H.264 892×1920、12 帧、10.03 s、解码 0 告警；抽帧与实时截图颜色方向一致（direct 1.56 vs R-B 互换 1.88）；保存对话框允许后入相册（`file://media/Photo/8875/VID_1797940306_695/…`），沙箱文件删除。VNC + 本地麦克风：首次弹麦克风权限，允许后 AAC LC 48000 Hz 2 声道 127.9 kbps、11.39 s；volumedetect mean −50.9 dB / max −27.4 dB（环境底噪，非数字静音；人声未验证）。RDP + 远程主机音频：AAC 音轨存在、11.22 s；远端未发声（volumedetect −91 dB 数字静音），「有声音」未验证。录制中按返回键结束会话：原生自动收尾（`recorder: stop requested` → `finalize start`），沙箱留下 4.96 s 可播放 MP4（无保存框；比实际约短 1.3 s）。回归：画面、触摸、软键盘、音频开关、横竖屏切换正常，pid 不变、无崩溃。

- **手机 PLA-AL10，`record9`（已被 `record10` 取代，sha256 `d4a9dee3…`，证据 `.work/record-verify/stems/INDEX.md`）**：分轨录音 S1（RDP 18 两路 + 分轨三轨）/ S3（RDP 仅远程、分轨不勾单轨回归）通过；S2（VNC 62 麦克风 + 分轨两轨）为旧规则下的结果：旧规则下曾出现混轨与麦克风轨重复，已改为仅一路时不出分轨，新规则下 VNC + 麦克风只有一条混轨（已由 `record10` 的 N2 复测通过）。关键数字见「分轨录音」一节；收尾回主列表、hilog 恢复 W 级、沙箱清空、三文件入相册。
- **手机 PLA-AL10，`record10`（已被 `record11` 取代，sha256 `744ca352…`，证据 `.work/record-verify/stems2/INDEX.md`）**：分轨录音 N1（VNC 62 仅本地麦克风 → 分轨 Checkbox `enabled=false`，置灰；RDP 18 仅麦克风 → `enabled=false`，再勾远程主机音频 → `enabled=true`，dumpLayout 原文 + 截图 `N1-*.jpeg`）/ N2（RDP 18 两路 + 分轨全勾后取消远程主机音频 → Checkbox 保持 checked 但置灰，录 10.56 s → 1 视频 + 1 音频（aac stereo 127744 bps），`audio: 1 audio track(s)`，解码 0 告警，默认混轨）/ N3（RDP 18 两路 + 分轨 → 1 视频 + 3 音频（混轨 stereo 127742 / 远程 stereo 95807 / 麦克风 mono 63955 bps），各 10.517 s，`audio: 3 audio track(s)`，解码 0 告警，ffmpeg 默认选混轨）全部通过；收尾正常。
- **手机 PLA-AL10，`record11`（最终，sha256 `fd4d3678…`，证据 `.work/record-verify/stems3/INDEX.md`）**：分轨联动取消 L1–L4 全部通过——L1 依次勾选远程主机音频、本地麦克风、分轨后 dumpLayout 三项 `enabled=true`、`checked=true`；L2 取消「远程主机音频」→ 分轨 `enabled=false`、`checked=false`（截图 `L2-remote-off.jpeg`）；L3 重新勾回远程主机音频 → 分轨 `enabled=true`、`checked=false`（不自动勾回）；L4 两路 + 分轨勾上后取消「本地麦克风」→ 分轨 `enabled=false`、`checked=false`（截图 `L4b-mic-off.jpeg`）；L5 取消关闭弹层、回主列表、沙箱无新文件、pid 不变。
- **用户手测（2026-12-22，PLA-AL10 与 SLM-W32，协议未逐项记录）**：`record5` 全量切到系统回声消除后用户手测「手机效果还行，PC 上消除过度直接变杂音」；`record6` PC 改软件回声消除后用户手测「手机和 PC 基本都正常了」；`record7` 补齐音频被打断后自动恢复，用户手测「正常了」。手机 hilog 22:30–23:24：应用 pid 不变、崩溃关键字 0、天关无 E 级日志。结论：远程真实发声能被录入；回声消除后手机与 PC 都基本正常；打断恢复后切回有声音。

#### 仍未验证

- 远端真实发声的定量电平；PC 软件回声消除的定量 ERLE（只有合成信号宿主单测与用户听感）。
- 手机上 `record2` 之后的 3 处修正（视频时间戳网格、麦克风采集器回调、录制视口随流尺寸）已含在 `record7` 包中，本轮手测未逐项定量复测。
- 平板。
- 横屏下录制。
- 录制中会话页面重建导致 GL 上下文变化。
- 分轨录音的 PC 端：`record11` 未装到 PC，PC 上的分轨未验证。
- 分轨录音的相册播放器实际默认播哪一轨：只验证了轨道顺序与 ffmpeg 的选轨。
- 分轨录音的远端真实发声内容：真机 S1/S3 的远端轨为数字静音（远端当时未发声）。
- 三条音轨对音画同步无影响未单独测（三轨时间戳同源）。

#### 已知限制

- 停止时设备日志仍有 1 条 `AVCodecAudioCodecImpl ProduceInputBuffer isRunning_ false`（E 级框架日志，不影响文件）。
- 流重启 / 重连期间录到的是黑屏（与会话显示一致）。
- 进程被强杀或会话窗口被直接关闭时，正在写的 MP4 可能没有文件尾；关窗路径已验证原生自动收尾，但文件留在沙箱、没有入口再取出（静止画面下末尾最多短约 1 s）。
- 应用退后台时系统可能挂起进程，录制会出现时间跳跃。
- 默认只写一条混轨；分轨录音仅在远程与麦克风两路都开时可用，开启后最多三条音轨（见「分轨录音」）。
- 保存到相册必须经过系统弹窗，不能静默写入（普通应用不能申请 `WRITE_IMAGEVIDEO`）；保存失败保留在沙箱的录像没有入口再取出。

## 手机 / 平板软键盘与文本输入（2026-12-08）

手机与平板没有物理键盘，会话页可以从气泡径向菜单打开系统软键盘，把输入法上屏的整串文本发往远端；此前手机上只能靠剪贴板粘贴输入文字，现在可以直接打字。PC（2in1）不显示「键盘」入口，相关逻辑在 PC 上是空操作。

### 用法与行为

- 点气泡打开径向菜单，点「键盘」（只有手机 / 平板有这一项）→ 页面把一个透明的全幅锚点 `ime_anchor` 设为焦点，再 `inputMethod.getController().attach(true, …)` 显示系统输入法；**attach 成功后**才订阅输入法事件（平台在未 attach 时拒绝订阅，报 `input method client detached. need to be attached first!`）。再点一次「键盘」、键盘自带的收起键或系统返回手势都会解绑，并把焦点还给画面。
- 输入法上屏的内容按输入事件转发：整串文本调 `sendText(sessionId, text)`；退格 / 删除发 Backspace / Delete 按键；完成 / 回车发 Enter；文本里的换行不拼进字符串，而是在分段之间各发一次 Enter。页面不渲染、不回显、不记录任何上屏内容（可能是密码），日志里只有字符数和原生返回值。
- 键盘打开期间：点画面键盘保持，远端照常收到点击；系统返回键第一次只收键盘、会话保持，第二次才断开会话；外接物理键盘的按键交给输入法，不再直接转发远端（避免和输入法上屏重复）。
- 软键盘入口只在手机 / 平板上出现；PC 不显示该按钮，键盘高度在 PC 上恒为 0，下面的避让 / 上移 / 钳制逻辑全部是空操作。

### 键盘避让（页面自理）

- 平台自带的键盘避让不会移动画面内容：真机开 / 关键盘时远端画面像素零差别、`remote_area` 没有 `onAreaChange`、远端分辨率不变。页面自己做两件事：
  - 悬浮球与径向菜单钳制在键盘上方（键盘打开时气泡停在键盘顶边之上、菜单按钮全部在上方；归一化坐标仍相对全画面，收起键盘后回原位）。
  - 画面按**最近 60 秒内最后一次远端点击**上移：让该点位于键盘顶边上方 64 vp；没有最近点击则不上移。实现为外层 Stack 的 `translate`，是渲染变换，不触发布局重排，也不会引起远端分辨率跟随；键盘高度来自 `window.on('keyboardHeightChange')`。

### 整串文本发送（原生，三协议）

- NAPI `sendText(sessionId, text): string` 返回 `QUEUED` / `INVALID_SESSION` / `NOT_CONNECTED` / `FAIL text: …`。上限 64 KiB（UTF-8 字节），入队前过滤 NUL 字节，非法 UTF-8 与空文本拒绝；与按键一样在 `releaseSessionInput` 与重连时丢弃；日志不含文本内容。契约见 [docs/napi-contract.md](../docs/napi-contract.md) 的「输入」。
- VNC：逐码点发 Unicode keysym 按下并立即抬起；U+0000–U+00FF 用传统 Latin-1 keysym，其余用 `0x01000000 | 码点`（非 BMP 码点在 X11 VNC 服务端不保证能输入）。
- RDP：逐 UTF-16 码元发 Unicode 键盘事件（后端 `preConnect` 显式打开 `FreeRDP_UnicodeInput`）。
- Sunshine：整串一次 `LiSendUtf8TextEvent`，由库内部自行分包。
- 新增 `app/native/text_input.h`（UTF-8 → 码点 / UTF-16 码元，严格校验）与 host 单测 `app/native/tests/text_input_test.cxx`；`bash scripts/test.sh --native` 跑两个 ctest。

### 验证与已知限制

- **已验证（2026-12-08，手机 PLA-AL10 + VNC 62，`ime1` 的 k1ph 轮、`ime2`–`ime4` 的 k2ph 轮、`ime5`–`ime7` 的 k3ph 轮，最终代码 `ime7`）**：软键盘入口与主环排布；键盘弹出高度 1099 px、按键区顶边 y=1733，画面不重排、远端分辨率不变；九宫格候选上屏「你」→ `sendText` 返回 `QUEUED`，退格与完成回调到达；键盘打开时点画面键盘保持、返回键两级；悬浮球与菜单在键盘上方；点下方再开键盘画面整体上移 691 px、平移后点击落点偏差 (−1,+4) px，点上方不上移；横屏键盘 777 px、不上移。**2026-12-08 用户在手机上手动测试三协议（VNC / RDP / Sunshine）打字输入通过（手动测试，未记录主机、远端应用与输入内容）**。记录见「验证边界」的「悬浮球主环改造与手机软键盘（2026-12-08）」。
- **未验证**：横屏下的上移（只测了不上移的情况）；平板（无设备）；软键盘打开时外接物理键盘（只按代码行为描述，未取证）；不同输入法之间的差异（页面只订阅 `insertText` / `deleteLeft` / `deleteRight` / `sendFunctionKey` / `sendKeyboardStatus`，不订阅预览与光标类事件）；用系统多任务卡片切换窗口（依据系统行为，未专门取证）。

### PC 端「粘贴到远端」（2026-12-20）

- **入口与适用范围**：仅 HarmonyOS PC（2in1）上的 **Sunshine** 会话显示，位于气泡径向菜单主环「全屏」与「设置 ▸」之间（主环为「全屏 / 粘贴到远端 / 设置 ▸」三个按钮），图标 `text_clipboard`。VNC / RDP 协议（它们的剪贴板本来就有同步或另有入口）以及手机 / 平板都不显示该条目。
- **行为**：点击后调用 `clipboard/TianguanClipboard.ets` 的 `readLocalClipboardTextOnce()` 一次性读取本机系统剪贴板的纯文本（`\r\n` / `\r` 归一为 `\n`；未授权、失败、为空分别返回结果，不调用 `syncLocal` / `requestLocalScan` / `deliverLocalText` / `classifyLocalRead`，不向其它会话广播，也不需要 `markOwnWrite`），再由 `pages/Remote.ets` 的 `pasteLocalClipboardToRemote()` 复用软键盘的 `sendTextSequence()`：按 `\n` 分段、段间发远端 Enter（`sendSyntheticKey(0xff0d)`）、逐段经 `sendText` 发往远端，效果等同把文字敲进远端当前输入框（中文可用）。文本在 ArkTS 侧由 `model/TextTyping.ets` 切成文本段（每段不含相邻重复码点、每段 ≤32 字节、切分都在码点边界、单包一次注入），由 `planTextTyping()` 生成发送步骤：只有相邻重复的 **`-`（U+002D）** 走真实按键——第一个 `-` 留在 `sendText` 文本包里，第二个及之后改走 `sendKey`（keysym = `-` 的字符码）；其它所有相邻重复（ASCII 与非 ASCII 一致）都切成两个文本包，并在第二个包前等 150 ms（`TEXT_DUP_GAP_MS`）；其它文本不等待。这样做的原因是主机 Windows 对 U+002D（`-`）的 Unicode 抬起不投递（两个 `-` 之间没有抬起），conhost 把输入缓冲里相邻相同的按下记录合并成 `wRepeatCount=2`（设计行为），而 .NET `Console.ReadKey` 对 `rc=N` 返回 N+1 次（bug，`--`→`---`）；主机实测第二个 `-` 改发真实按键码结果正确。其它字符（`l`、`d`、`9` 等）的 Unicode 抬起正常投递，主机实测切成不同包并间隔 150 ms 即可（`Out-Null`、`add`、`47999` 全部正确），不必用真实按键。**使用前提**：真实按键（`-` 的重复、行间回车）会经过主机的输入法，主机 PowerShell 处于中文输入法模式时回车会变成选词、不会换行——往 PowerShell 粘命令时切到英文输入法；Unicode 文本本身不受输入法影响。手机软键盘走同一条路径，同样受益（叠字不再丢）。上限 64 KiB（UTF-8 字节，`utf8Length` 超过 65536 直接提示、不发，不分块；`sendText` 原生上限同为 64 KiB）。**Ctrl+V、Ctrl+Shift+V 等其它组合仍原样转发给主机；唯一例外是 PC + Sunshine 下的 Ctrl+Alt+Shift+V 粘贴快捷键（见下一条）。**
- **快捷键（2026-12-20）**：仅 HarmonyOS PC（2in1）上的 Sunshine 会话启用 **Ctrl+Alt+Shift+V**（与 Moonlight 官方客户端一致）。在 `handleKeyPreIme` 的 `keyForwardingActive()` 之后判断：Shift 按下（`shiftDown`）且 Ctrl（左 / 右）与 Alt（左 / 右）都在已转发的按下记录（`pressedKeysym`）里时，V 的按下被吞掉（`stopPropagation()` 并返回 `true`），并置 `pasteShortcutVPending` 吞掉该 V 的自动重复与抬起（抬起 / CANCEL 清标记）；触发时先由 `releaseForwardedKeys('paste-shortcut')` 把已转发的按键（含 Ctrl / Alt / Shift）在主机上抬起，再走同一个 `pasteLocalClipboardToRemote()` 入口（先抬修饰键再打字，与 Moonlight 的 `raiseAllKeys()` 一致）。触发时被合成抬起的按键 keyCode 记入 `pasteReleasedKeyCodes`：在它们的物理抬起到达前，期间到达的所有按下（鸿蒙对仍按住的物理键约每 45 ms 的自动重复）一律被吞掉（不转发、`stopPropagation()`、返回 `true`），避免重复按下在主机把刚抬起的修饰键重新按回、让粘贴的回车与真实按键变成被控制台忽略的组合键；物理抬起到达时清除该 keyCode 并照常转发（主机对未按下的键抬起忽略，无害），之后的真正重新按键恢复正常转发。VNC / RDP 会话与手机 / 平板不启用，Ctrl+Alt+Shift+V 照旧转发主机；`releaseAllInputs()` 会清掉吞键状态（失焦 / 隐藏时不会遗留）；该快捷键只释放键盘状态，不释放手柄与触摸；日志只含 `reason` 与会话 id，不含剪贴板内容。菜单项「粘贴到远端」保留不变。
- **提示与日志**：未连接「未连接，无法粘贴」；读取前 / 读取后各检查一次会话仍可输入，否则返回；未授权「未授权读取本机剪贴板」；读取失败「读取本机剪贴板失败」；没有文本「本机剪贴板没有文本」；文本过大「文本过大，最多 65536 字节」；`sendTextSequence()` 返回 false 时「粘贴失败：文本未入队」。成功不弹提示（远端画面里能看到文字），只记一条 info 日志（字符数，不记文本内容）；剪贴板读取只记结果与长度，任何日志都不写文本内容。
- **验证记录**：手机软键盘整串中文在 Sunshine 会话上用户手测通过（2026-12-20，手机 PLA-AL10，Win12 Sunshine）。

根因分析与取证过程见 [docs/sunshine-text-input-root-cause.md](../docs/sunshine-text-input-root-cause.md)。

## 手机形态与旋转（2026-10-25）

手机（PLA-AL10，`192.168.50.199:37193`）与 PC（SLM-W32）共用同一套界面：PC 的宽屏布局与「关闭窗口即断开」不变，手机按窗口宽度自适应，用系统返回键结束会话（软键盘打开时第一次返回只收键盘），会话页另有悬浮气泡与径向菜单（见上节）。

- **整屏与系统栏（2026-12-08）**：手机形态的会话窗口本来就铺满整个 display，但页面默认不伸到系统栏下面：修复前 PLA-AL10 竖屏 1316×2832 上画面为 [0,137]-[1316,2734]（顶部状态栏 137 px + 底部手势导航条 98 px），远端因此是 972×1920；横屏 2832×1316 下画面 [0,0]-[2832,1218]（底部导航条 98 px）、远端 1920×826。现在 `RemoteAbility` 新增私有方法 `applyImmersiveLayout(main)`，仅 `deviceInfo.deviceType === 'phone'` 时生效：在 `onWindowStageCreate` 里 `getMainWindowSync()` 之后、`loadContent` 之前对会话主窗口调 `setWindowLayoutFullScreen(true)` 与 `setWindowSystemBarEnable([])`，两个调用都是 Promise，失败只 `hilog.warn`（「remote ability 整屏布局失败」「remote ability 隐藏系统栏失败」），不阻塞开窗；成功时 `hilog.info`「remote ability 手机会话窗口按整屏布局并隐藏状态栏/导航条」。不做恢复——系统栏状态属于本窗口，窗口随会话销毁（`terminateSelf` / 关窗），窗口内不切页。同一个模块级常量 `IS_PHONE_FORM`（`deviceInfo.deviceType === 'phone'`）还门控另外两处手机跳过：开窗后的居中摆放与窗口标题。手机形态不再对整屏会话窗调 `resizeAsync` / `moveWindowToAsync`，只记 `hilog.info`「remote ability 手机会话窗口由系统整屏摆放，跳过居中」——手机会话窗是系统给的整屏窗口，resize / move 必被拒（`The operation in the current window status is invalid`），原目标矩形（约 1211×1080 放在 y=876）在手机上也无意义；PC（2in1）与平板仍在 `loadContent` 后约 400 ms 执行 `placeWindow`，逻辑未变。`applyWindowChrome` 里手机形态跳过 `setWindowTitle`，只记 `hilog.info`「remote ability 手机会话窗口无标题栏，跳过设置窗口标题」——手机窗口没有标题栏，该调用在手机上报 `This window state is abnormal.[window][setWindowTitle]`，每窗一条 W、无任何可见效果。不用 `maximize()`：官方文档写明手机上「不生效也不报错」。PC（2in1）与平板行为不变。页面侧 `pages/Remote.ets` 未改：根节点与 `remote_area` 是 100%×100%、尺寸由 `onAreaChange` 驱动，远端分辨率跟随按新面积自动重新请求（整屏后的实际数值见下一条）。用户口径（2026-12-08）：手机端会话窗状态栏 / 导航条一律隐藏；VNC / RDP 画面铺满整屏不留黑边；Sunshine 因固定分辨率列表有黑边属正常。`setWindowSystemBarEnable` 的「This API is unavailable to 2in1」编译告警按官方 `// @SuppressWarnings syscap` 单行注释抑制：注释紧贴在调用上一行，单行注释只对紧随其后的一行生效；ArkTS:WARN 53 → 52，消失的只有 `RemoteAbility.ets` 这一条，其余 `file:line` 逐条一致。该告警由 SDK 26.0.0.821 的 ArkTS 编译检查插件 SyscapChecker 按 SDK 内置 `api/device-define/api-white-list.json` 发出（`setWindowSystemBarEnable` 对 2in1 标 `diffCanIUse=syscap`），编译器不识别 `deviceInfo.deviceType` 运行时门控；不要改用 `canIUse` 包裹（2in1 支持该 syscap、返回 true，语义错误）。官方抑制方式见 [js-apis-annotation](https://developer.huawei.com/consumer/cn/doc/harmonyos-references/js-apis-annotation/)。`Remote.ets` 的另外两条同类（syscap）告警也已按同一方式抑制（注释各带 2 行中文说明，无代码语句增删）：`setPreferredOrientation`（原告警「unavailable to 2in1」，入口已有 `if (!this.phoneUi) return` 门控）与手柄轴事件 `event.stopPropagation()`（原告警「unavailable to phone, tablet, 2in1」，是 SDK 26 SyscapChecker 对 `FocusAxisEvent.stopPropagation` 的误报——`api-white-list.json` 按 `file + apiText` 作键，`stopPropagation: Callback<void>` 只有一条 CrownEvent（仅 wearable）记录，`FocusAxisEvent` 的同名同签名声明在同一个 `common.d.ts`、apiText 相同被当成同一个 API，而它本身是 ArkUI.Full 成员、三端可调）。抑制后本轮构建 ArkTS:WARN 52 → 50，消失的正是 `Remote.ets` 这两条，其余逐条一致；剩余 50 条分布见前文「本机 unsigned 构建」。
- **窄屏断点**：`Index.ets` 的 `NARROW_BREAKPOINT_VP` 为 600 vp，比较的是**本窗口**宽度而不是屏幕宽度（2in1 窗口可以比屏幕窄）：根 Column 的 `onAreaChange` 把实际宽度写进 `viewportWidth`，`isNarrow()` 据此切换。`aboutToAppear` 先按 `display.getDefaultDisplaySync()` 的屏宽/密度给初值，首帧就是正确的布局，之后由 `onAreaChange` 按真实宽度更新。
- **窄屏布局**：小于 600 vp 时，左侧 148 vp 分组栏隐藏，改为顶部一行可横向滚动的分组 chips（`Index.ets` 的 `groupChip`）；顶栏拆两行（「天关」+「新建连接」一行，搜索框独占一行）；连接卡片改两行（`Index.ets` 的 `@Prop narrow`）：第一行名称、`协议 地址`、时间各占满整行，第二行状态、主按钮、「⋯」（`⋯` 用 36 vp 固定宽度，不再被挤出屏幕）。宽屏仍是原来的左侧分组栏 + 卡片单行布局。
- **手机实测（376×809 vp）**：卡片名称 `62`、`VNC 192.168.50.62:5901`、时间、状态、主按钮与「⋯」全部可见且在屏内；此前被 `layoutWeight(1)` 压成 0 宽的名称/地址恢复显示，「⋯」也不再被裁切。
- **手机结束会话：系统返回键（2026-12-08 起气泡菜单不再有「关闭」）**：远程画面本身不叠加标题行、关闭按钮或边距，平时不遮挡画面；画面里悬浮一个可拖动的气泡，点开后是径向菜单（见「全屏与悬浮气泡径向菜单（2026-11-26）」）。PC 仍用窗口标题栏的 X 关闭（关窗即断开）。手机没有标题栏，因此 `Remote` 页在 `onBackPress` 里主动结束本窗口的会话并关窗：`teardown()` 后调用 `closeSessionById(sessionId)` + `closeRemoteWindow(sessionId)`（`endSessionAndWindow`），与列表「断开」走同一条程序化路径。返回 `true` 表示本页已处理；关闭请求在飞时第二次返回交回平台默认，不会把用户困在页面上；软键盘打开时第一次返回只收键盘、会话保持，第二次才断开。实测按系统返回键或右边缘返回手势后，到 62:5901 的连接从 ESTABLISHED 变 TIME_WAIT，卡片回到「未连接」，不是只退到后台，断开后停在天关主列表而不是桌面。
- **手机 / 平板上的「最小化」与「打开」**：手机 / 平板上的会话窗口一旦最小化（包括按 Home 退到后台，实测此时窗口状态同样是最小化），本进程内就拉不起来：在这台 PLA-AL10（OpenHarmony 7.0.0.111 / API 26）上，Window 的 `restore()` / `show()` / `showWindow()` / `maximize()` / `recover()` / `raiseToAppTop()` 与 `UIAbilityContext` 的 `showAbility()` / `startSelf()` 全部不可用（报 801、1300009，或调用成功但窗口仍停在最小化），系统多任务是唯一的原生恢复方式。因此主列表对最小化的会话点「打开」改为**重开窗口**：带着「重开」请求结束旧窗口实例（`onDestroy` 识别该请求、跳过断开，会话保留），随即用同一个 `sessionId` 启动新的会话窗口实例，新页面接入仍然活着的会话，画面与触摸恢复且不重连。实现见 `RemoteWindows.ets` 的 `reopenMinimizedWindow` 与 `openRemoteWindowOnce()` 里「已存在 + 最小化 + 非 2in1」的分流、`RemoteAbility.ets` 的 `onDestroy` 重开分支。重开会把双指缩放 / 平移重置回 contain，会话、剪贴板与信任状态仍保留在会话对象里；重开失败（旧实例未退出、新实例启动失败、新窗口未出现）时回退到普通激活流程，主列表仍显示该会话为已连接，可以再点一次「打开」。
- **列表「断开」**：卡片「⋯」菜单新增「断开」（`Index.ets` 的菜单项 `value: '断开'`），仅在该连接有活跃会话时出现；它在列表页、不遮挡画面，作为第二种入口，实测有效。
- **屏幕旋转（2026-10-25；2026-12-09 起手机会话窗不跟随系统旋转）**：`module.json5:35` / `module.json5:54` 给 `EntryAbility` 与 `RemoteAbility` 都配置 `orientation: 'auto_rotation_restricted'`（2026-11-26 起；此前为 `auto_rotation`）。主列表（`EntryAbility`）仍照此跟随传感器、受系统「旋转锁定」开关控制——锁定开启时旋转手机页面不转，关闭后随手机旋转；手机手动旋转后实测屏幕由 1316×2832 变为 2832×1316，主界面随窗口宽度自动切到宽屏（左侧分组栏回归、卡片单行）。**手机会话窗自 2026-12-09 起不跟随**：用户反馈系统旋转锁没开时会话窗跟着手机转，点一次「横竖屏」后就不再跟随、又没有回到「跟随」的路，因此方向改为创建时即固定（该连接记录的方向，未选择过则当前屏幕方向），此后只由「设置 ▸ → 横竖屏」按钮改（见「全屏与悬浮气泡径向菜单」的「横竖屏」）；`RemoteAbility` 的 `auto_rotation_restricted` 只作无 JS 时的兜底，系统旋转锁与物理转动都不再影响已开的会话窗（2026-12-09 用户手测确认：旋转锁关闭、物理转动手机时会话窗不随之旋转，按钮切换正常）。按钮切换后 contain 画面按新 surface 尺寸重铺、无拉伸。手机 / 平板启用分辨率跟随后，方向变化停稳约 500 ms 会按新的画面区域物理像素再请求一次（长边 ≤ 1920、保持屏幕比例），竖屏时远端桌面变成竖屏尺寸（这条是 VNC / RDP 的尺寸规则；Sunshine 按主机模式表选档，手机横屏实测 2560×1080，见「手机 / 平板的分辨率跟随」与「跟随窗口分辨率」）；方向切换过程中的连续尺寸变化由同一防抖合并，只发一次。2026-11-29 起会话页气泡径向菜单「设置 ▸ → 横竖屏」（仅手机）可手动锁定到另一方向（`setPreferredOrientation`），2026-12-09 起它是唯一的换方向方式，见「全屏与悬浮气泡径向菜单」的「横竖屏」；2026-12-09 起分屏 / 悬浮窗下该调用不生效——入口按窗口自身 `windowStatusChange` 上报的状态隐藏（`attachWindowEvents()` 另用 `currentWindowStatus()` 读一次初值），`SPLIT_SCREEN` / `FLOATING` 隐藏，`FULL_SCREEN` / `MAXIMIZE` 恢复，`MINIMIZE` / `UNDEFINED` 不改变判定（手机整屏可能上报 `FULL_SCREEN` 或 `UNDEFINED`），规则与日志原文见「横竖屏」。该机（PLA-AL10）实测三种形态的上报值：整屏 `FULL_SCREEN`(1)、悬浮窗 `FLOATING`(4)、分屏 `SPLIT_SCREEN`(5)。**按连接持久化的真机验证（2026-12-12，PLA-AL10，包 `tianguan-1.1.0-debug-orientstore-signed.hap`，sha256 `f7e0ac1a…`）**：切横屏 → 返回结束会话 → `aa force-stop` 杀进程 → 重开仍直接横屏，切回竖屏后同样持久；其它连接不受影响（18 为 `landscape` 时从未选过方向的 62 仍竖屏）；在连接编辑表单里不改直接保存不改写方向。细则与边界见「全屏与悬浮气泡径向菜单」的「横竖屏」条。
- **手机 / 平板的分辨率跟随（2026-11-26）**：与 PC 同一套触发、去重、结算与停用逻辑，只是尺寸规则不同（见「远端分辨率跟随窗口（2026-11-25）」）。竖屏画面区域为整屏 1316×2832 时请求 892×1920，横屏为 2832×1316 时请求 1920×892（2026-12-08 沉浸式整屏前为 972×1920 / 1920×826）；会话窗口重开后是新页面，首帧后照常请求一次。**Sunshine 首连按会话窗方向起流（2026-12-09；按连接持久化）**：手机会话窗沉浸式整屏、画面区域就是整块 display，会话窗方向又是创建时固定（见「手机形态与旋转」的「屏幕旋转」），所以点「连接」时按会话窗方向选档位起流——`Index.ets` 的 `phoneSunshineLaunchMode()` 先取该连接记录的 `orientation`，未选择过再用 `display.getDefaultDisplaySync()` 的 `width/height` 与 `rotation` 还原当前方向的屏幕尺寸，用短 / 长边调 `selectSunshineMode`，作为 `/launch` 的 mode，首连不重启；fps / 码率 / 编码仍按预设，码率不随档位缩放。日志 I 级「sunshine 手机首连按会话窗方向起流 WxH（按记住的方向 | 按当前屏幕方向，display WxH rotation N，预设 WxH）」。真机实测竖屏首连 `stream start: 1260x2720`（预设 2560×1440），横屏重启一次到 2560×1080；读取失败或档位无效时保持预设档位，连接途中转向 / 沉浸式失败 / 分屏悬浮窗由首连后求值兜底（见「跟随窗口分辨率」与「已真机验证」）。

## 双指缩放与平移（2026-10-26）

GL 模式下远程画面支持双指手势：两指捏合缩放、两指拖动平移。几何全部由原生渲染器决定，界面只转发请求、并按原生回报的矩形做输入映射。

- **范围与下限**：`zoom` 是相对 contain 适配的倍数，`1.0` 即旧 contain 布局，上限 `4.0`（`kMaxViewZoom`）。下限就是 contain（`1.0`），不能缩得比窗口小；缩放围绕捏合中心，捏合点下的远端像素保持不动。
- **平移**：`panX`/`panY` 是相对居中位置的 surface 像素偏移。某个轴上内容仍不大于 surface 时该轴强制居中、忽略 pan；内容大于 surface 时夹在 `[surface-content, 0]`，拖不出黑边空白。实际生效值每帧按 `eglQuerySurface` 的真实尺寸重算，旋转/改窗口后自动重新夹取。
- **仅 GL 模式**：Canvas 回退路径（`USE_GL_RENDER = false`）没有原生渲染器，手势处理器为空，不提供缩放/平移。
- **原生几何是唯一真源**：`app/native/view_geometry.h`（header-only，`ComputeViewGeometry`/`ClampViewZoom`）同时供渲染循环的 `glViewport` 与 `renderStats()` 使用，界面不再自己按 contain 复算。`renderStats` 新增 `contentLeft/contentTop/contentScale/contentScaleY/contentW/contentH/zoom/panX/panY/maxZoom`（surface 物理像素，左上原点）；`zoom=1, pan=0` 与原 contain 布局逐像素一致（host 几何单测 120 组 framebuffer×surface 组合逐项相同，边界夹取、旋转、NaN 均通过）。输入映射为 `remote=(px-contentLeft)/contentScale`，本地光标也用同一矩形，任何 zoom/pan 下都不漂移；手势坐标从 vp 转 surface 像素的因子取 `renderStats().width / viewWidth`（高度同理）。
- **NAPI**：`setViewTransform(sessionId, zoom, panX, panY)` 设置变换，返回 `OK` 或 `ERROR:NO_RENDERER` / `ERROR:INVALID_ARGUMENTS`；改视图后原生会重绘已上传的纹理一次，静态桌面也能立即看到缩放/平移。契约见 [docs/napi-contract.md](../docs/napi-contract.md)。
- **节流与收尾**：手势更新合并到最多每 33 ms 一次 `setViewTransform`（同步 NAPI），手势结束时立即 flush 一次并回读几何。连接/重连、surface 重新挂载、远端分辨率变化都重置到 contain；窗口尺寸变化重发变换，由原生按新 surface 再夹。
- **按下意图判定（2026-10-26，取代 70 ms 固定延迟）**：单指触摸 Down 不再立即按远端按钮，只发一次 mask-0 的移动，等意图明确后再决定按压方式：位移 ≤3 vp 且快速抬手 → 恰好一次左键点击（抬手时补发 press+release）；位移 >3 vp → 立即发左键 press 转为拖拽；按住 550 ms 仍不动 → 发右键（mask=4）单击，此后到抬手不再发任何指针事件，手机与 PC 上都能弹出远端右键菜单（含 Paste）。窗口内第二指落下则整个手势不发任何 press（此前单指立即 press、第二指到达只补 release，press+release 就是一次点击）。旧的 70 ms 固定延迟已删除：固定时间窗既无法区分「长按要右键」与「慢一点才抬起」，窗口之后才落的第二指仍可能漏出一次点击。
- **鼠标与触摸并存（PC）**：PC 上鼠标与触摸同时可用，不再「见过鼠标就整段禁用触摸」；改为逐事件去重——鼠标事件后 150 ms 内、距最后一次鼠标点 10 vp 以内的**单指**触摸被视为鼠标的合成事件丢弃（否则一次单击会变成两次），双指及以上永不去重。PC 上鼠标单击仍恰好一次（同一次物理动作的 7 条合成触摸全部被丢弃），触摸点击、长按与多指手势同时正常工作。
- **三指及以上屏蔽**：从第三指落下到全部抬起，本页不响应捏合/平移、不发任何远端指针事件，zoom/pan 冻结在进入时的值，抬起后不漂移（三/四指属于系统手势）。屏蔽由两条独立路径把关：`onTouch` 维护手指数，手势回调再用 `event.fingerList` 二次判断，任一条数到 ≥3 指都会触发，因此不依赖触摸事件是否被鼠标去重丢掉。
- **手机实测（PLA-AL10）**：74 段双指手势区间内远端 press/release 为 0；单指点击 press/release 各 26 次 1:1；12 次三指手势前后 zoom/pan 完全一致（如 1.896→1.896）；双击与单指拖动正常；缩放实测 1.0→4.0。

## RDP 触控屏模式（2026-12-12）

RDP 会话可以把**单指**当作真实触摸发给远端（Windows 10 及以上把触摸屏事件交给应用），双指仍是本机缩放 / 平移，不再用「手指模拟鼠标」。开关按连接保存在 `connections.json` 的 `rdpTouchMode` 字段，默认值按设备：手机 / 平板缺省 **开**，2in1（鸿蒙 PC，带触摸屏）缺省 **关**；记录里显式的 `true` / `false` 优先于设备默认值。

- **协议与补丁**：走 MS-RDPEI（`Microsoft::Windows::RDS::Input` 动态通道）。原生 `preConnect` 设 `FreeRDP_MultiTouchInput=TRUE`，client-common 据此加载 `rdpei` 通道；本客户端不经过 `freerdp_client_OnChannelConnectedEventHandler`，所以通道接口在 `rdpeiChannelConnected` 里保存、`rdpeiChannelDisconnected` 里清空，`sendTouch` 直接用 `RdpeiClientContext::TouchBegin/TouchUpdate/TouchEnd/TouchCancel`。依赖侧对 FreeRDP 3.9.0 应用上游补丁 `scripts/patches/freerdp-3.9.0-rdpei-11955.patch`（上游 PR #11955 + 0c87a5dd 回移）：原版 `rdpei_add_contact()` 会在 20 ms 合帧窗口里把 DOWN 或 UP 前的那次 UPDATE 覆盖掉，Windows 会因此取消触摸；补丁改成在触点状态变化时先把待发帧 flush 出去。`scripts/build-rdp-deps.sh` 在构建依赖时应用该补丁（已应用则跳过）。
- **手势归属**：单指 = 远端触摸；双指 = 本机缩放 / 平移（与鼠标模式一致）；三指及以上仍按原规则被本页屏蔽。单指 Down 有 **70 ms** 判定窗口：窗口内第二指落下则这一手势整体归本地，不发任何触摸事件；窗口内抬起按「快速轻点」连发 Down+Up；到期才发 Down。已经注入的手指被本地手势抢占（双指落下）或开关关闭时补发 `phase=3`（TouchCancel），远端不会把它读成一次完整单击；正常抬手发 `phase=2`。
- **入口与默认值**：所有 RDP 会话都提供该开关——连接编辑表单新增「触控屏模式」勾选，会话内悬浮球「设置」二级新增「触控屏」开关，高亮 = 开，点击切换并立即写回连接。默认值按设备：手机 / 平板缺省勾选（手指是唯一指针），2in1 缺省不勾选；编辑已有记录时按记录里的显式值显示（2in1 上记录显式写 `true` 也显示为勾选并原样保存）。VNC / Sunshine 不显示该开关，保存这些条目时沿用原值。
- **PC 鼠标与手指并存（2in1）**：鼠标永远走 `onMouse` → `sendPointer`，与开关无关；开关只决定触摸事件走远端 RDPEI 还是本机鼠标模拟。PC 上一次物理鼠标动作会同时产生 MouseEvent 与一条合成 TouchEvent：触控屏模式的分支在既有的 150 ms / 10 vp 去重之前运行，改为按事件自身的 `SourceType` / `SourceTool` 判定——`Mouse` / `MOUSE` / `TOUCHPAD` / `JOYSTICK` 来源的触摸在注入入口直接丢弃并打一条 D 级日志「触控屏模式忽略指针合成触摸」，所以鼠标单击不会被当成第二次触摸点击；真实手指 / 手写笔（`Finger` / `Pen` / 未知来源）不走这条时间 / 距离去重，不会因为刚用过鼠标而被误丢。
- **通道不可用降级**：RDPEI 是动态通道，可能还没建立。`sendTouch` 在通道未建立时返回 `NOT_READY`（非 RDP 会话返回 `UNSUPPORTED`），原生绝不退化成鼠标左键。页面第一次拿到 `NOT_READY` / `UNSUPPORTED` 就把本窗口切回鼠标式触摸并提示一次「触控屏模式不可用，已切换为鼠标」；这个降级不写回连接，下一次开窗会再试。
- **已知边界**：远端需要 Windows 10 及以上并支持 MS-RDPEI；锁屏 / UAC 安全桌面上触摸无效（那里没有输入通道）；远端分辨率重排或连接重建会让动态通道重建，重建期间触摸按上面的 `NOT_READY` 规则降级；触控屏模式只影响单指，双指手势与鼠标式路径下的双指行为不变。2in1 的触摸屏 + 鼠标交替操作已于 2026-12-12 由用户手测通过（见下「真机验证（2026-12-12）」）；平板无设备可测。

### 真机验证（2026-12-12）

验证包 `tianguan-1.1.0-debug-touchpc-signed.hap`，sha256 `26ffa61b…`。

- **手机（PLA-AL10，RDP 18）**：悬浮球「设置」二级出现「触控屏」（`hand_tap` 图标），手机默认开；切换写回连接（18 的 `rdpTouchMode` `true` / `false` 往返），非 RDP 记录不新增字段；VNC 会话无该项；通道不可用降级提示未触发（4 次建连通道均建立）。用户手测通过：单指触摸注入、双指本地缩放且远端无单击、关后为鼠标式。
- **PC（SLM-W32，2in1，RDP）**：编辑表单显示「触控屏模式」且默认未勾选；RDP 会话二级为 音频 / 信息面板 / 触控屏；关态鼠标走指针（含全屏 / 退出全屏还原 0 px）；开态真实鼠标仍走指针，鼠标产生的合成触摸被识别并忽略（D 级 `触控屏模式忽略指针合成触摸 source=1 sourceTool=7`），持久化正确；VNC 无该项、Sunshine 四项无回归。用户在 PC 上用真实手指手测通过（含手指与鼠标交替使用）。
- **帧级证据（原生确定性自测四用例）**：补丁前 case2 线上 DOWN 0/10（被同窗口 UPDATE 覆盖）、case3 UP 帧坐标与最后 UPDATE 不一致（10 次中 0 次一致）；打上游补丁后 DOWN 10/10、UP 前 UPDATE 坐标一致 10/10。证据目录 `.work/fullscreen-verify/run-20261212-phone-touchauto/`（不入库）。
- **未覆盖**：上一条「已知边界」仍成立（服务端 Windows 10 及以上、锁屏 / UAC 安全桌面无效、分辨率重排重建 Input 通道期间按 `NOT_READY` 降级并需重开窗口重试）；2in1 的「手指与鼠标同时使用」只做了手测；平板无设备。

## RDP 接入（2026-10-24）

- **ArkTS → 原生链路**：`connect()` 组装 `SessionOptions` 时按协议分流。RDP 条目带 `protocol: "rdp"`，并在非空时带 `username`/`domain`；密码仍从系统密钥库的 `tianguan:rdp:<host>:<port>` 别名读取（`loadPassword(entry)`）。VNC 条目不传 `protocol`（缺省即 VNC），`security`（None 语义）只在 VNC 分支设置；`expectedFingerprint`（`vnc-pins.json` 信任库）VNC 与 RDP 都会设（Sunshine 不读写 `vnc-pins.json`，见「Sunshine 接入（2026-11-27）」），键由 `pinKeyFor(entry)` 给出：RDP 用 `rdp:<host>:<port>`，VNC 保持旧键 `<host>:<port>`，因此同地址的 VNC 与 RDP 指纹互不覆盖、VNC 旧指纹继续有效。字段定义见 `app/entry/src/main/ets/diag/SessionApi.ets` 的 `SessionOptions`，契约见 [docs/napi-contract.md](../docs/napi-contract.md)。原来的「RDP 连接尚未接入」拦截（`connect()` 与 `reconnectEntry()` 各一处）已删除。
- **原生后端**：FreeRDP 3.9.0 静态链接（`libfreerdp3` / `libfreerdp-client3` / `libwinpr3`，加静态 OpenSSL 3.5.9 与 zlib），依赖由 `scripts/build-rdp-deps.sh ohos` 用 OHOS SDK 交叉编译并安装到 `.work/rdp-deps/ohos/prefix`（需要仓库内 `.work/freerdp-spike` 的固定 FreeRDP 3.9.0 源码检出）。`app/native/CMakeLists.txt` 的 OHOS 目标始终定义 `TIANGUAN_WITH_RDP=1` 并链接该前缀；前缀缺失时构建直接失败（编译期找不到 FreeRDP 头文件，链接期缺 `freerdp-client3` 等静态库），不会产出静默回退到 RFB 的包。host 目标不编译 RDP 后端，`app/native/diagnostics.cxx` 在未定义该宏时把 RDP 入口编译成 `failed` 阶段加 `protocol` 错误码的兜底。
- **体积**：静态链接把 `libtianguan_diag.so` 从约 1.8 MB（上一版 VNC-only 构建为 1,867,232 B）推到约 15.9 MB（当前 15,931,272 B，含 FFmpeg 7.1.5 的 H.264/AAC 解码），unsigned HAP 约 15.2 MB；这是为在设备上省掉额外共享库依赖付出的代价。
- **复用度**：RDP 画面走 FreeRDP 的 GDI 位图/绘制订单路径，`EndPaint` 后把脏区提交进与 VNC 相同的帧镜像与 `version`/`generation` 规则，因此 Remote 页、原生 EGL 渲染器、多窗口、托盘与会话注册表都不按协议分支。状态机与 `errorCode` 也复用（`none`/`auth-failed`/`fingerprint-mismatch`/`network`/`protocol`，RDP 另有 `session-taken-over`：会话被同账号的其它连接接管，桌面版 Windows 同账号只允许一个活动会话，会话停在 `failed` 且不自动重连，需用户手动重连），主界面的失败原因提示与「密码错误」重输弹层对 RDP 同样生效。
- **剪贴板（2026-10-25，2026-10-26 补齐本机 → 远端）**：RDP 走 `cliprdr` 静态通道（`CHANNEL_CLIPRDR=ON`，仅客户端），只支持 CF_UNICODETEXT 文本，两个方向都可用。远端复制 → 本机系统剪贴板已实测通过（Windows 复制、设备端粘贴成功）；本机复制 → 远端依赖受限权限 `ohos.permission.READ_PASTEBOARD`：ACL 已于 2026-10-26 审批通过，`module.json5` 恢复该声明（`usedScene.abilities` 含 `EntryAbility` 与 `RemoteAbility`、`when: 'inuse'`），签名改用 ACL 版 profile `TianGuanDebugDevicesACLDebug.p7b`（`allowed-acls` 含该权限，设备白名单含手机与 PC 两台）。首次打开远程会话会弹系统授权框，允许后 `TianguanClip perm=1` 并进入事件驱动模式（`on('update')` + 异步 `getData`）；未授权时读取路径完全停用（不注册监听、不启动兜底轮询、不调用 `getData`）。本机读取不要求剪贴板只有一条 `text/plain` 记录（2026-11-27）：华为浏览器复制网页正文放的是一条 `text/html` 记录、文字在其纯文本字段，旧逻辑只认 `text/plain` 而静默丢弃，导致「网页复制粘不到远端、纯文本来源正常」；现按记录顺序取第一份非空纯文本字段，PC 真机实测网页复制可粘到远端。文本上限 1 MiB，CRLF 归一化为 LF，UTF-16LE↔UTF-8 用 WinPR 转换，非法代理对丢弃；`cliprdr` 打开后连接无 addin 加载失败。
- **GFX 图形管线（2026-10-25）**：设置 `SupportGraphicsPipeline` 并订阅通道连接事件，在 `rdpgfx` 通道（DVC 名 `Microsoft::Windows::RDS::Graphics`）连上后调用 `gdi_graphics_pipeline_init`；GFX 激活时 `DeactivateClientDecoding` 改为 FALSE（否则 gdi 会把 `SurfaceCommand` 置空、通道连上也不画），关闭或断开时 detach 并恢复原回调。真机实测 .12：日志出现 `rdpgfx channel connected` 与 `first surface command`（codec=8），60 秒内 `endframes`/`commits` 各 +84、`bitmap` 与 `surfbits` 均为 0，说明画面完全由 GFX 绘制、GDI 快速路径未参与；画面正常、键鼠回归通过。此后依赖侧把 FFmpeg 7.1.5 静态编进同一前缀（`WITH_FFMPEG=ON`/`WITH_SWSCALE=ON`，`libfreerdp3.a` 含 `h264_ffmpeg.c.o`/`dsp_ffmpeg.c.o`），`preConnect` 把 `GfxH264`/`GfxAVC444`/`GfxAVC444v2` 置 TRUE，客户端因此声明 AVC420/AVC444/AVC444v2 能力。真机 .12 在远端 Edge 全屏播放视频时实测：播放前 `last codec=8`（ClearCodec），播放中变为 `last codec=11`（AVC420，`RDPGFX_CODECID_AVC420=0x0B`），`endframes`/`commits` 持续增长而 `bitmap`/`surfbits` 仍为 0，说明服务端按内容在 ClearCodec 与 AVC420 之间切换、客户端 H.264 解码真实生效。静态 ffmpeg 让 `libtianguan_diag.so` 从 12,804,192 B 涨到 15,931,272 B（约 15.9 MB），`NEEDED` 仍只有系统库。
- **音频（2026-10-25）**：rdpsnd 静态通道（客户端侧，运行期依赖 rdpdr 静态通道，drive/printer/smartcard 仍为 OFF）。preConnect 设 AudioPlayback=TRUE、AudioCapture=FALSE，并把 {"rdpsnd","sys:tianguan","channel:2"} 同时加入静态与动态通道集合——Windows 实际使用 AUDIO_PLAYBACK_DVC 动态实例，只配置静态实例会让动态实例回落到内置 fake sink 并静默丢弃音频。参数里不再带 `format:1`：它会把 rdpsnd 的 `fixed_format` 钉成 PCM，协商阶段就把所有压缩格式过滤掉。自定义 addin provider 只拦截 rdpsnd/tianguan，设备插件接受 PCM 16-bit 2ch（8k~192k），以及 `freerdp_dsp_supports_format` 认可、同样 2ch 的可解码压缩格式（本构建的 FFmpeg 有 AAC/AAC-LATM 等解码器；`dsp_ffmpeg.c` 未开 `WITH_DSP_EXPERIMENTAL`，ADPCM/A-law 等仍会被它过滤）。播放用 OHOS OHAudio（OH_AudioStreamBuilder → S16LE 渲染器 + 写回调 + 半秒环形缓冲，格式变化时重建）；压缩数据先经 `freerdp_dsp_context_new`/`freerdp_dsp_context_reset`/`freerdp_dsp_decode` 解成与所选格式同采样率、同声道的 S16LE PCM（码流真实参数不符时由 libswresample 转换），PCM 原样入缓冲，解码失败只计数并限频记日志。真机实测（PCM 轮）：Windows 播放声音、设备端可听见；日志 server offered 30 formats / 1 usable PCM、format selected 44100Hz 2ch 16bit、bytes played 速率 ≈176 KB/s（= 44100×2×2），与 PCM 参数一致。启用 DSP 解码后实测 Windows 在有 PCM 可选时仍选 PCM，AAC/ADPCM 未被协商到（属服务端偏好）。已知限制：缓冲满时丢弃最旧数据（实测累计约 0.6 秒）。2026-12-06 起可在悬浮球「设置」二级用「音频」开关做**本地静音**（远端照常发送、本地解码不中断，恢复后不播陈旧 PCM）；Sunshine 会话上的开关界面与状态已真机验证；RDP 会话（PC）上开关出现、远端出声后静音生效（`rdp audio: muted by user` 与系统渲染器补静音日志），恢复出声的自动化验证未做（静音功能已由用户手动验证正常），`bytes played` 统计行未验证。
- **服务端证书固定（TOFU，2026-10-25）**：RDP 不再无条件接受服务端证书。FreeRDP 证书回调送来的 SHA-256 指纹（`AB:CD:…`）在原生层统一转成天关现有格式（小写、字节间用 `-` 连接），状态 JSON 的 `fingerprint` 与界面看到的都是这个格式。首次连接（信任库里没有该键）时原生把指纹写入会话状态并置 `state=trust-required`，本次连接被拒绝且不自动重试；主界面卡片显示「需要确认身份」、指纹与「确认并信任」，确认后界面把指纹写入 `vnc-pins.json` 的 `rdp:<host>:<port>` 键并调用 `reconnectSession` 重连。之后的连接由 `connect()` 读回该 pin 并作为 `expectedFingerprint` 传给原生；回调里指纹一致（忽略大小写与分隔符差异）才接受本次会话（返回 2，只接受本次会话，不写 FreeRDP 自己的 known_hosts），不一致则拒绝连接，阶段变为 `failed`、`errorCode=fingerprint-mismatch`，提示「服务端指纹与已信任值不一致，已拒绝连接」。证书变化回调 `VerifyChangedCertificateEx` 走完全相同的判断，不存在「变化回调无条件接受」的漏洞。VNC 的流程与 `vnc-pins.json` 旧键 `<host>:<port>` 保持不变。
- **同一 Windows 账号只允许一个会话窗口（2026-11-26）**：RDP 按「协议 rdp + host + port + username」判定账号，跨连接条目（包括「复制」出的副本）在任意时刻最多只有一个会话窗口，不论该会话处于连接中、已连接、需要确认身份、失败还是重连中；VNC 的多会话行为保持不变。卡片「⋯」菜单对 RDP 连接不再提供「新建会话」；任何会新建会话的路径（「连接」、「保存并连接」、密码错误后的重试等）发现该账号已有会话时都不新建，改为激活已有窗口，处于失败/已断开/重连中时按现有逻辑对已有会话重连，并提示「同一个 Windows 账号只允许一个远程会话，已切换到现有会话」。同一账号的会话被其它连接顶掉时，原生返回 `state=failed`、`errorCode=session-taken-over` 且不再自动重连；主界面提示「该账号的会话已被别的连接接管。在远端注销被接管的会话，或直接点「重连」即可重新连接。」，远端窗口原样显示原生给出的中文原因，卡片主按钮为「重连」（只重连已有会话，不新建）。会话被接管或其它失败终态（指纹不一致除外，它有独立的重新确认面板）时，会话窗口内显示原因与「重新连接」入口，并可直接「返回连接列表」；窗口内的「返回连接列表」走与系统关闭窗口相同的路径（关闭窗口并结束所属会话）。原因是桌面版 Windows 同一账号只允许一个活动会话，第二个连接会把第一个顶掉，两个客户端互相重连会把远端会话折腾到最终不出画面。
- **同一 Sunshine 主机只允许一个会话窗口（2026-11-29）**：Sunshine 按「协议 sunshine + host（小写，端口不计）」判定主机，跨连接条目（「复制」出的副本、同 host 不同端口的条目）在任意时刻最多只有一个会话窗口或一个在途连接；已有会话时「连接」「保存并连接」等新建路径改为激活该窗口（失败/已断开/重连中则先重连），并提示「同一主机只允许一个串流会话，已切换到现有会话」；同一主机第一次连接尚未建立时再从另一条目连接则提示「该主机已有连接正在建立」；卡片「⋯」菜单对 Sunshine 不再提供「新建会话」；VNC/RDP 行为不变。原因是 Sunshine 主机一次只跑一个串流，第二个窗口会争抢同一主机会话。
- **已知限制**（首版验收范围定为「画面 + 键鼠」）：剪贴板仅支持 CF_UNICODETEXT 文本，两个方向都已可用（本机 → 远端需首次打开会话时授权 `READ_PASTEBOARD`，见上一条）；GFX 已启用（`rdpgfx` 动态通道，`CHANNEL_RDPGFX=ON` 客户端侧；服务端选 ClearCodec/Progressive/RemoteFX 时由 FreeRDP GDI surface 管线解码并复用现有帧镜像；H.264/AVC 已启用：依赖以 FFmpeg 7.1.5 静态解码（H.264/AAC/ADPCM + swscale/swresample），客户端声明 AVC420/AVC444/AVC444v2 能力，服务端按内容在 ClearCodec 与 AVC420 之间切换，真机全屏视频时实测到 `last codec=11`）；RDP GFX 协议只定义 AVC（AVC420/AVC444 系），没有 H.265/HEVC，因此 H.265 不支持也不可协商；`CHANNEL_VIDEO` 仍为 OFF（GFX 的 AVC 解码由 `WITH_VIDEO_FFMPEG` 提供，不需要 VIDEO 动态通道）；`app/native/rdp_backend.cxx` 里的 `kEnableGfx` 常量可回退到改动前的 GDI-only 行为；音频已实现（`rdpsnd`，客户端侧，见下一条）：PCM 与可解码的压缩格式（AAC 等，取决于 FFmpeg 解码器与 FreeRDP dsp 支持）都可接受；实测 Windows 在有 PCM 可选时仍偏好 PCM，AAC/ADPCM 未被协商到（属服务端偏好）；PC 上的中文输入由远端 Windows 输入法完成（客户端在输入法之前拦截并按物理按键逐个转发，映射覆盖主键区/功能键/小键盘/浏览器与应用启动键，候选窗与上屏在远程画面里；本机输入法不再截获物理键盘）；手机 / 平板的系统软键盘把输入法上屏的整串文本经 `sendText` 以 Unicode 键盘事件发往远端（RDP 文本通路已接入，2026-12-08 已由用户手动测试手机打字输入通过（手动测试），见「手机 / 平板软键盘与文本输入（2026-12-08）」）；映射不到的物理键保持本机行为并记日志；证书固定已实现 TOFU（见上一条），但仍不校验证书链与主机名；证书变化后需先在会话窗口或连接卡片点「重新确认指纹」，核对服务端给出的新指纹后再点「确认并信任」，不存在自动重新信任；驱动/打印机/智能卡/摄像头/多显示器等重定向通道均未启用。
- **验证状态（2026-10-24）**：已在真机（MateBook Fold SLM-W32，调试签名、`install -r` 覆盖安装）连接 192.168.50.12 与 192.168.50.18。两台均完成 TCP/TLS/NLA 登录、首帧真实桌面、鼠标点击（远端弹出 Windows 开始菜单、通知中心/日历面板）与键盘（Esc 关闭菜单）。设备侧 /proc/<pid>/net/tcp 可见到两台的 3389 连接为 ESTABLISHED。证据在 .work/device-runs/rdp-btnfix-20261024/（12）与 .work/device-runs/rdp18-final-20261024/（18）。延迟实测（2026-10-25）：稳态下「点击 → 画面出现」为亚秒级（.12 0.6–0.9 s，.18 0.9–1.6 s，两台均 < 2 s），此前「.18 持续滞后十几到几十秒」未复现；新连接会先显示 Windows 锁屏：实测首帧即锁屏，约 3 s 后自动解锁，桌面在 +5.2~6.2 s 就绪；桌面就绪后的首次远端点按约 3.5 s 才出通知中心（客户端 0.6 s 内已执行并画出光标，多出的时间在 Windows 侧），随后恢复到 0.11~0.97 s。此前一次 > 7.9 s 的慢首击未能复现。测量方法与逐帧数据见 .work/device-runs/rdp-latency-20261025/ 与 .work/device-runs/rdp-firstinput-20261025/。剪贴板「远端 → 本机」已由用户实测通过；「本机 → 远端」已在 PC 上端到端实测通过（PC 打开 RDP 12 会话、首次弹授权框并允许，在 PC 上复制文本后到远端 Windows 里 Ctrl+V，内容到达）。手机端也已验证：手机没有物理键盘，软键盘当前只发送文本与退格 / 删除 / 回车、不能发 Ctrl+V，改由长按画面弹出的远端右键菜单点「粘贴」完成，内容到达远端。中文输入已由用户实测：在 RDP 会话中使用远端 Windows 输入法可正常上屏。GFX 图形管线已启用并在 .12 上实测接管（bitmap/surfbits 计数为 0）。音频已由用户在真机上听验通过（PCM 44.1kHz 立体声，日志速率与 PCM 参数一致）。H.264/AVC 已由用户真机验证：远端 Edge 全屏播放视频后 hilog 出现 `last codec=11`（AVC420），`endframes`/`commits` 持续增长而 `bitmap`/`surfbits` 为 0（播放前为 codec=8 ClearCodec）。压缩音频的解码路径已就绪（去掉 `format:1`、`freerdp_dsp_decode` 解成 PCM），但实测 Windows 在有 PCM 可选时仍选 PCM，AAC/ADPCM 未被协商到。

## Sunshine 接入（2026-11-27）

第三种协议：连接可以保存为 `Sunshine`（`protocol: "sunshine"`），用 Moonlight 协议连 Sunshine 主机；默认端口 `47989`（Sunshine 的明文 HTTP / nvhttp 端口；HTTPS 端口优先用明文 `/serverinfo` 公布的 `HttpsPort`，缺省回退 `47984` = 端口 − 5）。远程窗口、帧镜像、EGL 渲染、状态轮询与输入链路都复用 VNC / RDP 那一套，界面不为 Sunshine 另起一套远程页。

### 定位与用户流程

- **卡片与端口**：卡片协议标签为 `Sunshine`，显示 `Sunshine  host:port`；表单协议选「Sunshine」时端口默认 `47989`，切换协议时端口只在为空或仍是另一协议默认值时才跟随切换，手填端口不被覆盖。Sunshine 不用密码：切到该协议会清掉已填密码与「保存密码」勾选，表单隐藏这些字段。
- **首次连接配对**：会话先进入 `state=pairing-required`（等用户动作，不是失败）。远程窗口显示「需要配对」面板与客户端自动生成的 4 位配对码：用户在主机的 Sunshine 网页管理页「PIN」页输入**这个**配对码（5 分钟内有效，网页端未在 300 秒内提交即超时）。配对走 `/pair` 五阶段（前四阶段明文 HTTP，`pairchallenge` 走 HTTPS 并带客户端证书），成功后把服务端证书与 SHA-256 指纹按主机固定到 `sunshineStateDir`（默认 `filesDir/sunshine`，`pins/` 下每主机一个单文件，记录与闸门规则见「信任与配对（2026-11-29）」），随后自动继续 `/applist` → `/launch` → `connected`，**不需要重连**。
- **配对失败**：配对码错误或网页端 5 分钟没提交，原生自动换新码并换一份新的客户端证书（最多 3 次），会话留在 `pairing-required` 并带 `errorCode=pair-failed`，面板刷新显示新码（「配对失败：PIN 不正确或已过期，已更换新的配对码，请重新输入」）；3 次之后停在当前码与失败文案、等用户手动重连；连续两次传输层失败才转成 `state=failed` + `errorCode=network`；主机在第五阶段以 401 拒绝本设备证书（重复记录或证书被禁用，见「信任与配对（2026-11-29）」）也走同一条自动换证书 + 换码路径，3 次仍失败才停下并原样显示主机指引。
- **应用名**：表单「应用名（留空为 Desktop）」。原生按 `/applist` 标题做不区分大小写的包含匹配，找不到就用第一个应用；实际启动的标题经状态 JSON 的 `app` 字段回传（可能与填写值不同）。
- **画质档位**：`SUNSHINE_PRESETS` 是唯一数字来源——流畅 1280×720@60 / 15 Mbps、均衡 1920×1080@60 / 20 Mbps（默认）、高清 2560×1440@60 / 40 Mbps、超清 3840×2160@60 / 80 Mbps；「自定义」可填宽高（1–4096）、帧率（1–480）、码率（1–200 Mbps）与编码（自动 / H.264 / HEVC）。分辨率、帧率、码率、编码都在**重新连接后**生效；码率低于 15 Mbps 时服务端降为普通音质（每声道 96 kbps；高音质为 256 kbps）。
- **断线与重连**：连接建立后断线进入 `state=reconnecting`（`errorCode=network`），按 1 s / 2 s / 4 s 退避重连，每次重连重新走 `/serverinfo` → `/launch`；手动「重连」换代也会立即拆流重连。

### 原生结构

- **`app/native/sunshine/`**：控制面公共层，`identity`（客户端自签证书、私钥、uniqueid 的生成与落盘）、`xml_util`（够用的极简 XML）、`nv_http`（六个 nvhttp 端点）、`pairing`（`/pair` 五阶段、TOFU 指纹固定与按主机建键的 pin 记录：旧记录迁移、撤销代次、归属核对），命名空间 `tg::sunshine`。由 `experiments/sunshine-core/src/common` 迁入，为 API 26 的 C++11 目标做了少量适配（去掉 `<filesystem>` / `std::make_unique`，状态目录改为必填）。
- **`app/native/sunshine_backend.cxx`**：一次连接尝试的主流程（identity → `/serverinfo` → 配对 → `/applist` → `/launch` → `LiStartConnection` → 等待终止/停止/换代 → `/cancel` → 退避），以及输入翻译（会话的 keysym / 指针队列 → Win32 VK、绝对坐标、按键与滚轮，10 ms 节拍）和启动阶段的看门狗（`stop` 时只调 `LiInterruptConnection()` 打断阻塞握手，`LiStopConnection()` 始终由持流线程调用）。
- **`app/native/sunshine_video.cxx`**：OHOS AVCodec 硬解（`video/avc` / `video/hevc`）。2026-11-28 起渲染器已 attach 时优先走零拷贝 Surface 模式：`OH_VideoDecoder_SetSurface` 把帧写进 `OH_NativeImage` 的外部纹理，渲染线程按 OES 纹理采样上屏，没有 NV12/NV21→BGRA 的 CPU 转换与镜像拷贝；渲染表面未就绪（最多等 10 秒）、`SetSurface` / `Configure` / `Prepare` 失败、或渲染线程无窗待命（`surfaceLost`）/停止/退役时回退原来的 Buffer 模式（Buffer 模式 → NV12/NV21 经 libswscale 转 BGRA → `resizeFrame` / `commitFrame`，复用既有帧镜像、EGL 渲染、缩放与坐标换算）；页面不可见（挂起）**不是**回退条件：挂起时仍可建零拷贝源，线程挂起不消费帧，恢复可见后直接显示。两种模式的细节与统计口径见 [docs/napi-contract.md](../docs/napi-contract.md) 的「零拷贝（Surface 模式）视频路径」。
- **`app/native/sunshine_audio.cxx`**：libopus 多流解码 → 交织 S16 PCM → 环形缓冲（约 0.5 秒，满时丢最旧）→ `OH_AudioRenderer` 拉模式写回调；约 80 ms 预缓冲，欠载后退回预缓冲，解码失败只计数限频记日志。
- **依赖与脚本**：`scripts/fetch-moonlight.sh` 按固定提交拉 moonlight-common-c 并校验 enet / nanors 子模块；`scripts/build-sunshine-deps.sh ohos` 用固定 OHOS SDK 交叉编译成 AArch64 静态 PIC 归档，装到 `.work/sunshine-deps/ohos/prefix`。`app/native/CMakeLists.txt` 的 OHOS 目标定义 `TIANGUAN_WITH_SUNSHINE=1` 并静态链接 `libmoonlight-common-c.a` / `libenet.a` / `libopus.a` 与 AVCodec 系统库（`native_media_vdec` / `native_media_core` / `native_media_codecbase` / `native_buffer`）；前缀缺失时编译或链接直接失败，不会静默回退到 VNC 循环。host 目标不编译 Sunshine，`protocol=sunshine` 在 host 上明确失败。

### 渲染器生命周期（跨窗口存活，2026-11-28）

- **问题（V-B1）**：零拷贝（Surface 模式）下解码器把帧写进 `OH_NativeImage` 的窗口，渲染线程持有这条外部纹理源。旧实现里页面重开（手机「气泡 → 主列表 → 卡片打开」）或 XComponent 表面重建会销毁渲染器，外部源随渲染器释放，解码器继续向已失效的窗口提交，画面永久黑屏，只能等重新建立串流（重连）才恢复。
- **现行为**：只要渲染线程还持有活着的零拷贝源，`detachRenderSurface` 就不再销毁线程——线程进入**无窗待命**（切 1x1 pbuffer 保住 EGL 上下文，`OH_NativeImage` 与解码器绑定的生产者窗口都不动，不取帧、不绘制、不 swap），下一次 `attachRenderSurface` 把新表面换绑到同一条线程。解码器的输出窗口自始至终不变，页面重开 / 表面重建后画面不等重连即可恢复。
- **挂起（页面不可见）不是回退条件**：渲染线程因页面隐藏而 park 时仍接受建源命令（控制命令会叫醒它，EGL 上下文保持 current），建好后重新 park、不取帧、不 swap；页面恢复可见后直接消费零拷贝帧。原生 `renderCreateExternalSource` 的拒绝条件是 `stopRequested` / `retiring` / `loopFinished` / `surfaceLost`（表面等待 attach 超过 10 秒或建源命令槽被占用同样失败）；只有无窗待命、线程停止/退役或解码器 `SetSurface` / `Configure` / `Prepare` 失败才回退 Buffer 模式。
- **无窗待命与自动重试**：换绑暂时失败（窗口尺寸或交换连续报错）时保留重试目标，无窗待命期间每 100 ms 自动重试一次，恢复不依赖宿主再 attach 一次。
- **窗口身份核对**：detach 带 `surfaceId`（ArkTS 传 attach 收到的十进制字符串），按「待绑 / 在途换绑 / 重试目标 / 已绑定」完整目标集合裁决；不命中任何目标、且线程还绑着别的活表面时，视为迟到的旧窗口通知——只记日志、返回 `OK:IGNORED`，不会把新窗口标成丢失，也不会摘表。
- **并发修正**：建源命令带身份（`taskId`；命令被放弃时渲染线程自行回滚，不发布生产者窗口），释放带源代次（迟到的释放请求只记日志，绝不销毁后来的源），EGL 上下文丢失（`EGL_CONTEXT_LOST`）直接按失败处理，不带着坏上下文继续呈现。
- **边界**：VNC / RDP（`externalOwned=false`）与 Sunshine 的 Buffer 回退路径行为不变：detach 仍置停止请求、摘表并异步回收。只有持活源的 Surface 模式线程跨窗口存活；源被释放或线程失败/停止后，attach/detach 回到原有的「替换 + 新建」逻辑。接口与返回值见 [docs/napi-contract.md](../docs/napi-contract.md) 的「原生渲染器 detach（表面身份核对）」。

### 协议与会话

- **自写控制面**：六个 nvhttp 端点（`/serverinfo`、`/applist`、`/launch`、`/resume`、`/cancel`、`/unpair`）与 `/pair` 五阶段、证书与指纹固定全部自己实现，moonlight-common-c 不发任何 HTTP。common-c 负责 RTSP 握手、RTP 收流与音视频解包、FEC / 纠错重组（nanors）、控制通道与输入通道；`/launch` 给出的 `sessionUrl0`、`rikey`、`rikeyid` 原样交给它还流。
- **残留会话接管**：服务端上一条会话没被取消时，`/launch` 会返回 400 `An app is already running on this host`。连接时先看 `/serverinfo`：`state=SUNSHINE_SERVER_BUSY` 且 `currentgame` 等于目标应用 → `/resume` 接管续播；BUSY 但在跑别的应用 → 先 `/cancel`，每 500 ms 轮询 `/serverinfo`、最多等 10 秒，再按服务端当时的状态用 `/resume` 或 `/launch`。`/launch` 仍报 `already running` 时只重试一次同样的「cancel → 等空闲 → 启动」；`/cancel` 自身失败只记日志，不让会话失败。
- **退出时尽力 cancel**：停止、关窗（含 `closeSession` 打断会话线程）、`reconnectSession` 换代、对端结束或网络断开，只要本次尝试走到过 `/launch`，都会尽力向服务端发 `/cancel`；进程被杀来不及发的情况由下次连接时的残留会话处理兜底。
- **进程级单例**：moonlight-common-c 的回调没有 context 指针、整库是进程级状态，因此内核同一时刻只允许一路 Sunshine 串流（进程内互斥槽）。第二条 Sunshine 会话最多等 10 秒串流槽，拿不到会报「已有另一个 Sunshine 串流在运行（moonlight-common-c 是进程级单例）」并按网络类错误退避重试。
- **加密与音频能力位**：默认声明 `ENCFLG_ALL`（音视频都加密），`sunshineEncryption="none"` 关成 `ENCFLG_NONE`；控制/输入通道由 common-c 自行加密（仅在服务端 appversion ≥ 7.1.431 时启用，当前 Sunshine 即满足），不受该开关影响。音频能力位声明 `CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION`，不声明 `CAPABILITY_SLOW_OPUS_DECODER`（避免服务端按「解码器很慢」降级音质）。2026-12-06 起可在悬浮球「设置」二级用「音频」开关本地静音（Sunshine 与 RDP 才有这一项）；手机与 PC 的 Sunshine 会话上已验证该项出现、图标两态与静音状态保持（静音功能已由用户手动验证正常），RDP 会话的自动化验证只到静音生效，平板未验证；开关状态按连接持久化（2026-12-08）已由用户手动验证正常（设备与协议未记录）。

### ArkTS 侧

- **协议类型与默认端口**：`ConnectionCodec.ets` 的协议类型加 `'sunshine'`，`DEFAULT_SUNSHINE_PORT = '47989'`，`defaultPortFor('sunshine')` 返回它；连接记录新增 `sunshineApp`、`sunshinePreset`、`sunshineWidth/Height/Fps/Bitrate`（Mbps，连接前 ×1000 转原生 kbps）与 `sunshineCodec`，旧记录加载后归一为均衡档。
- **表单**：应用名输入框、「画质」档位按钮（来自 `SUNSHINE_PRESETS`）、自定义宽高/帧率/码率、编码按钮（自动 / H.264 / HEVC），以及「分辨率、帧率与码率在重新连接后生效」「码率低于 15 Mbps 时音频会降为普通音质」两条提示。`connect()` 只在非空时传 `sunshineApp`；编码「自动」不传 `sunshineFormats`，H.264 传 `"h264"`，HEVC 传 `"h264,hevc"`（服务端优先 HEVC，不可用时回落 H.264）。
- **状态目录与信任**：`sunshineStateDir()` = `context.filesDir + '/sunshine'`；Sunshine 不读写 `vnc-pins.json`，也不传 `expectedFingerprint` / `security`，证书由原生在配对时固定。
- **配对码面板**：`state=pairing-required` 时窗口显示「需要配对：<host>」、原因行、大号 4 位配对码、「请在主机的 Sunshine 网页端「PIN」页输入此配对码（5 分钟内有效）」与通常地址 `https://<host>:47990/pin`；原因行来自状态 JSON `pairing.reason`（`not-paired`「尚未配对」/ `host-revoked`「主机已移除本设备，正在重新配对」/ `certificate-changed`「主机证书已变化，正在重新配对」/ `pair-failed`「上次配对失败，已更换新的配对码」），缺省不显示。配对码来自状态 JSON 的 `pairing.pin`，每次状态轮询刷新，第一拍可能先显示「正在生成配对码…」。配对期间底部状态为「等待网页端确认配对码…」而不是「等待首帧…」；`pair-failed` 时显示「已更换新的配对码」；主机拒绝本设备证书时原样显示主机指引与 Sunshine 2026.9xx 已知问题说明。没有输入框与提交按钮，离开该状态面板自动收起。
- **卡片与失败原因**：卡片协议标签 `Sunshine`；`pairing-required` 显示「需要配对」（warning 色，不算失败）；`pair-failed` 的短原因「配对失败」、长原因「配对失败：PIN 不正确或已过期，已更换新的配对码，请重新输入」（主机拒绝重复记录时改为原样显示主机指引 + 已知问题说明，不叠加「已更换新的配对码」）。
- **单测覆盖点**（`app/tests/arkts/connection_codec.test.mjs`）：只有精确的 `'sunshine'` 才归一为该协议（大小写变体仍为 VNC）、`sunshineApp` 只对 Sunshine 生效、Sunshine 记录序列化往返、四档数字与缺省档位回退、`sunshineFormatsFor` 映射、`defaultPortFor`（RDP 3389 / Sunshine 47989 / VNC 5901），以及 Sunshine 与 VNC/RDP 在同一 `host:port` 上不共用 pin / 密码别名。

### 跟随窗口分辨率（2026-11-28）

- 默认开启，连接表单可关；关闭后分辨率仍由画质档位决定、画面等比缩放。主机侧需 Sunshine 打开 `dd_configuration_option`，否则主机不切分辨率，客户端只能把画面缩放到窗口大小。
- 内置 74 条主机模式表（16:9 / 16:10 / 3:2 / 4:3 / 21:9 / 32:9 / 竖屏 / 手机 / 平板 / 折叠屏），按「黑边面积最小 + 缩放最接近 1:1」为目标窗口选档，目标尺寸不一定等于窗口像素；拖动、最大化、全屏后停稳 700 ms 触发一次，防抖期间只保留最后一个目标。
- 调整过程：会话进入 `state=reconnecting` 且状态 JSON 出现 `resize: {width, height}`，界面显示「正在按窗口调整分辨率…」；原生停流后直接 `/resume` 以新尺寸续播，`/resume` 失败才退回 `/cancel` → 等空闲 → `/launch`。本轮把 `/resume` 改用专用 15 秒超时的 client + 有限重试（12 秒预算、500 ms 退避、最多 8 次），消除「`/resume` 超时 → cancel → RTSP 握手连败」的连锁：PC 真机三次重启均首次 `/resume ok`（主机侧 8.9–10.0 秒），从 resize 请求到新流首帧 11.7–12.5 秒（此前约 20 秒），全屏 / 退出全屏从点击到画面恢复约 14 秒；其中约 9 秒是主机切换显示配置的固有耗时。整次调整计入本会话，不计入「主机结束且无画面」的自动重连次数。
- 码率随像素比缩放：`base × (像素比)^0.8 × (HEVC ? 0.7 : 1)`，四舍五入到 1000 kbps 后钳在 15–80 Mbps，帧率与编码不变。
- **续播 / 连接成功后的尺寸宽限期（2026-11-29，2026-12-09 改为延期重评）**：宽限期仍是 3 秒（`SUNSHINE_SKIP_GRACE_MS`），用于避开页面刚创建、窗口尺寸未稳定时的面积抖动多触发一次分辨率重启；区别是宽限期内的求值不再被丢弃——`maybeRequestSunshineSize()` 在发送前若仍在宽限内，按 `scheduleSunshineResizeFollow(graceLeftMs + 50)` 重排一次再评估，到期后照常跟随。`sendResizeRequest` 的 `'grace'` 分支保留为兜底（日志 `sunshine resize skipped (grace … left)`），不再写跳过目标。首连不再进入宽限（见下条），这个 3 秒只服务于「暂停后恢复」。`scheduleSunshineResizeFollow(delayMs)` 2026-12-09 起按传入值定时（默认仍 `SUNSHINE_RESIZE_SETTLE_MS` = 700 ms）：节流分支传「距 2 秒窗口的剩余」，宽限分支传「宽限剩余 + 50 ms」，不再每约 700 ms 轮询一次（修复前 `setTimeout` 写死 700 ms、传入值被忽略）。
- **首连后求值不再被吞，按真实流尺寸去重（2026-12-09）**：`applyStatus()` 的 Sunshine `connected` 分支统一三种连接边界——首连（`!sunshineFirstConnectionDone`）只置标志、**不**进入宽限、**不**设跳过目标；暂停后恢复（`wasStreamPaused`）保留 `armSunshineResizeGrace()`；三类边界都用状态里的真实流尺寸刷新 `sunshineStreamW/H` 并调用 `maybeRequestSunshineSize()`，只有目标档位与当前流尺寸相差超过 2 px 才重启（此前首连那次求值恒等于「跳过目标」被直接 return，首连一直停在连接配置的预设档位：手机真机 116 秒内 0 次 resize，见「已真机验证」的「手机 Sunshine 首连按屏幕档位起流」）。`sunshineSkipTargetW/H` 已删除，全仓无残留。连带影响：PC / 平板首连若画面档位 ≠ 预设档位，现在会在连上后自动重启一次到画面档位（之前停在预设档直到用户动窗口），PC 已于 2026-12-09 验证通过（首连 2400×1600@60/20000 kbps 起流 → 连上后 1 次 `sunshine resize request` target 1680×1050 → 1 次重启 `/resume` 8771 ms → 稳定在 1680×1050@60/15000 kbps，此后无 resize、未循环，见「已真机验证」的「PC 回归（2026-12-09，SLM-W32）」）；平板无设备未验，见「验证边界」。
- **手机首连按会话窗方向起流（2026-12-09；按连接持久化）**：点「连接」时（`Index.ets` 的 sunshine 分支）`!custom && entry.sunshineFollowWindow !== false && deviceInfo.deviceType === 'phone'` → `phoneSunshineLaunchMode()`：先取该连接记录的 `orientation`，未选择过则 `display.getDefaultDisplaySync()` 取 `width/height`（px）与 `rotation`（0..3，1 / 3 为横屏），用短 / 长边 + rotation 还原当前方向的屏幕尺寸；再 `selectSunshineMode` 选档位，作为 `options.sunshineWidth/Height`（即 `/launch` 的 mode），首连不重启；fps / 码率 / 编码仍按预设（码率不缩放：预设码率是按档位调的）。读取失败或档位无效时保持预设档位。日志 I 级「sunshine 手机首连按会话窗方向起流 WxH（按记住的方向 | 按当前屏幕方向，display WxH rotation N，预设 WxH）」。依据是手机会话窗沉浸式整屏、画面区域即整块 display，且会话窗方向创建时固定（见「手机形态与旋转」的「屏幕旋转」）；连接途中转向 / 沉浸式失败 / 分屏悬浮窗由首连后求值（上条）兜底。实测见「已真机验证」。

### 应用退后台暂停 / 回前台续播（仅非 2in1，2026-11-28）

- **原因**：手机等非 2in1 设备上，应用整体退到后台后系统会施加后台网络约束并冻结进程（应用没有长时任务），串流套接字被本机中止（`errno 103` = `ECONNABORTED`），串流以错误终止、回前台只能重连。2026-11-28 手机实测（PLA-AL10，同 `vb1fix7` 包）：退后台后系统日志出现 `ConstrainedNetwork AppStateChanged`，约 3 秒后 `Freeze pid … success` / `FROZEN_AFTER_ENTER_BG`，约 8 秒后主机 Sunshine 日志 `CLIENT DISCONNECTED`；客户端以错误码 103 结束（`phase connected -> reconnecting`），回前台自动重连；两次实测中第一次回前台还连带了一次 1260×2720 的分辨率重启。
- **行为**：由 **EntryAbility** 在 `onCreate` 注册 `ApplicationContext` 的 `applicationStateChange` 监听（`onDestroy` 注销），后台/前台事件对每个活会话调用 `pauseSunshineStream` / `resumeSunshineStream`（原生按 `protocol=sunshine` 过滤；调用条件为 `deviceType !== '2in1'`，PC 的后台行为不变）。监听放在 Ability 而不是页面：会话可以比页面活得久（重开 / 关窗的间隙 Session 仍在；「气泡 → 主列表」时页面只是被挂起、渲染线程 park）；页面可见性不能代替应用前后台（「气泡 → 主列表」也会让会话页隐藏，但应用仍在前台，不得暂停）。
- **暂停**：停流但**不发 `/cancel`**（主机上的应用继续运行），会话保持 `state=connected`、状态 JSON 出现 `streamPaused: true`、`error` 为「已暂停（应用在后台）」。后台期间不发起任何控制面请求（不新起流、不 `cancel + launch`）；会话线程领取续播请求时若应用仍在后台，就丢弃该续播、保持暂停（快速「后台 → 前台 → 后台」不会在后台完成 `/resume`）；之后的后台事件也能撤销尚未被领取的续播。
- **续播**：回前台走与分辨率调整相同的 `/resume` 路径（专用 15 秒超时 client + 有限重试），`/resume` 失败才回退 `cancel + launch`，且只在应用仍在前台时回退；成功后按原尺寸与码率起新流并清除 `streamPaused`。会话页仍存在时续播（2026-11-29 起改为须会话窗口真正可见，见下条），新流仍是零拷贝 Surface 模式；会话页已销毁（`windowOpen=false`，没有 surface）时只清后台意图、不排续播，等用户点「打开」、表面就绪后由页面续播，避免无 surface 时落入 Buffer 模式。`onPageShow` 只在平台漏发前台事件时，按进程级 `AppStorage` 前台标志补一次续播。
- **续播改为「会话窗口真正可见」才触发（2026-11-29）**：按 Home 回到应用若落在主列表（会话页被盖住、渲染线程挂起），会话保持暂停、卡片显示「已暂停」，点「打开」、页面可见后才续播（页面级兜底）；从多任务直接回会话窗则毫秒级到数秒内续播。原因：窗口被盖住时起流，硬解输出池无人消费，解码停滞不自愈（真机复现 `input queue full`、dec=0fps）。
- **实测（2026-11-29，PLA-AL10，`vb1fix14`）**：Home 后 1.0–1.6 秒暂停生效（1.43 / 1.44 / 1.50 秒；较早一轮页面已销毁时 1.06 秒）；回前台 `/resume` 60–100 毫秒（73 / 74 / 75 毫秒），新流为零拷贝 `surface mode (zero-copy)`；续播后 20–30 秒内 `resize request` 0 次（此前版本会在续播后误触发一次约 15 秒的分辨率重启，已修）。
- **边界**：只对 Sunshine 会话生效，状态字段与契约见 [docs/napi-contract.md](../docs/napi-contract.md) 的「应用前后台与串流暂停（Sunshine）」；VNC / RDP 不适用（原生按协议过滤）。

### 光标（2026-11-28）

- 两个独立开关（手机 / 平板只提供「远端光标」，见下条）：「远端光标」默认开，主机把光标画进视频（延迟等于视频链路）；「本地光标」默认关、实验性——显示本地箭头、更跟手，但形状固定。两个光标不会同时关闭：关闭最后一个会自动保留/打开另一个（2026-12-09 起这条互锁只在 2in1 生效）。
- **本地光标仅 2in1 显示（2026-12-09）**：「本地光标」开关只做一件事——系统鼠标指针落在画面内时要不要隐藏（`model/PictureGeometry.ets` 的 `hidesSystemPointer`），它不画箭头、也不参与输入。纯触屏手机 / 平板没有系统指针；Sunshine 协议不传光标形状（客户端自绘光标图层在 Sunshine 会话里永不挂载），所以这个开关在这些设备上开 / 关像素完全一样。它又和「远端光标」互锁（关远端光标强制开本地光标；远端光标关着时本地光标不许关，并提示「远端光标已关闭，本地光标必须保留」），在触屏上会造成「画面没有任何指针 + 本地光标被锁开且关不掉」的死状态，因此改为只在 2in1 出现：`model/BubbleMenu.ets` 的 `settingsSubmenuEntries` 新增第 2 参 `showLocalCursor`，只有 `sunshine && showLocalCursor` 才出「本地光标」；`mainBubbleMenuEntries` 新增可选 `showLocalCursor`（缺省 = `pcUi`，与「全屏」同口径，只有 2in1 显示）。`pages/Remote.ets` 的四处互锁守卫（建页回填、`applySunshineHostCursorHidden`、`toggleSunshineLocalCursor`、`applyStatus` 的 `remoteCursorHidden` 变化分支）都加了 `pcUi` 门控——手机 / 平板不再强制打开本地光标、不再拦截关闭、不弹「必须保留」；`sunshineLocalCursor` 仍按连接记录回填（惰性偏好，不参与可见性），`refreshCursorVisibility` 的 `localCursorMode` 表达式不变。`pages/Index.ets` 新增 `pcUi`，连接编辑表单的「本地光标」勾选行与两条守卫仅 2in1 显示 / 生效，手机 / 平板保存时沿用原记录值（新记录 `false`）；两条提示文案按设备分叉：PC 原文不变，手机 / 平板改为「开关主机画进画面的光标；手机/平板没有系统鼠标指针，不提供本地光标」与「关闭后画面里将没有指针，触摸仍可正常点击」。手机 / 平板 + Sunshine 的设置二级因此少一项：手机 4 项（远端光标 / 音频 / 信息面板 / 横竖屏）、平板 3 项（远端光标 / 音频 / 信息面板），只有 2in1 仍是 4 项（含本地光标）。
- 切换远端光标立即生效、不需要重连：向主机发一次 Sunshine 快捷键 Ctrl+Alt+Shift+N（真实按下 / 抬起修饰键）：界面点开关时调 `setRemoteCursorHidden(sessionId, hidden, force=true)`，总是发送一次；连接时用 `force=false` 按记录自动对齐。记录与主机实际状态错位（远端光标仍在、或完全看不到光标）时，点一次开关即可校正。
- 该状态是主机进程级、跨会话、客户端无法查询：原生只记录（状态 JSON `remoteCursorHidden`），ArkTS 持久化到连接条目并通过 `sunshineHostCursorHidden` 传回；Sunshine 重启后主机回到「显示」，记录需重置为 `false`。指针只在画面矩形内隐藏，落在黑边上保持可见。
- 径向菜单入口（2026-11-29 起）：两个光标开关收进「设置 ▸」的二级扇面（Sunshine 会话才出现光标开关；「本地光标」仅 2in1，见上条），2026-12-08 的主环改造不影响这个入口；主环改为手机「键盘 / 设置 ▸」、平板「键盘 / 全屏 / 设置 ▸」、PC「全屏 / 设置 ▸」（PC 的 Sunshine 会话为「全屏 / 粘贴到远端 / 设置 ▸」），不再有最小化 / 主列表 / 关闭（见「全屏与悬浮气泡径向菜单（2026-11-26）」的「按钮与摆放」）。开关切换后菜单保持展开、描边随状态刷新。2026-11-28 的两级光标菜单（主环「光标 ▸」+ 二级两开关、Symbol 图标像素级居中复测 ≤1 px）是当时的形态记录。

### 手柄（2026-11-28）

- 有线与蓝牙 Xbox Series 手柄在鸿蒙 PC 上透传到主机，主机侧表现为虚拟 Xbox 360 手柄（ViGEm）：按键、双摇杆（12% 径向死区）、模拟扳机、十字键与 View / Menu / Xbox 键。
- ArkTS 把鸿蒙键码（实测 2301/2302/2304/2305/2307/2308/2311/2312/2313/2314/2315 与 2012–2015）与轴值（ABS_X/Y、ABS_Z/RZ、ABS_BRAKE/GAS）映射成 Moonlight 按钮位与轴，经 `sendGamepadState` 交给原生；首次收到先发 arrival，与上次完全相同的状态不重发。
- 会话窗失焦、页面隐藏或按键取消（KeyType.CANCEL）时串流仍在运行：调原生 `releaseGamepadButtons` 只向主机发一次「全部按键抬起」的中性状态并保留虚拟手柄（手柄尚未 arrival 时原生什么都不发，绝不触发到达包），**不**调 `releaseGamepad`；断开 / 离开 connected / 换代 / 页面销毁才调 `releaseGamepad` 声明移除。会话停止 / 断开 / 换代时若已到达也会自动补发一次移除。
- **已知限制（主机侧）**：Sunshine 2026.914 每次收到手柄到达包都会在唯一的输入线程上做约 5 秒的许可查询（上游 Sunshine#5759，修复在 libvirtualhid#149，预发布 v2026.1216.54335 起包含），期间所有键鼠输入积压。因此每个串流会话首次使用手柄仍会卡一次；本次改动把重复触发降到每会话一次（失焦 / 隐藏 / 按键取消不再声明移除、不再重新到达）。升级主机即可消除。
- 未实现震动：主机下发的 `rumble` 回调只打 W 级限频日志，能力位仍声明 `LI_CCAP_RUMBLE` 以免游戏禁用相关特性。手机 / 平板未接入。

### 黑屏提示与重连（2026-11-28）

- 画面持续全黑 3 秒（或本次尝试 3 秒没有帧达到非黑）时状态 JSON 的 `pictureBlack=true`，窗口提示「主机控制台可能没有登录会话」；出现任一非黑帧立即变 `false`。
- 主机结束串流（`connectionTerminated(0/-1)`）按「终止前正常画面的持续时长」分流：不足 3 秒（含从未有画面）视为瞬时黑屏，进 `reconnecting`，按 2/4/8 秒退避自动重连最多 3 次，仍失败则 `failed/network` 并提示确认主机控制台已登录；≥3 秒视为用户已正常观看，停在 `disconnected` 并显示「连接已断开：主机结束了串流」，由用户手动重连。
- 重连快路径：在任何 HTTP 之前先置 `reconnecting`，不再发 `/cancel`；复用已学到的 HTTPS 端口与已固定证书，只走 HTTPS `/serverinfo`（单次 5 秒超时、1 秒退避、总预算 60 秒），并缓存 `/applist` 的应用 ID，不再重新拉列表。

### 延迟度量（2026-11-28）

- `perf` 在同一个对象里追加 5 秒窗口的延迟字段：`rttMsAvg` / `rttMsMin`（ENet 估计 RTT）、输入入队延迟（`inputLag`：入队 → `LiSend*` 返回，并入 5 秒 `sunshine perf:` W 级行）与抓屏到上屏延迟（`captureToSwapMsAvg` / `captureToSwapMsP95`，PTS 不可用时退化为 `receiveToSwapMsAvg`，`latencySource` 标明时间源）。
- 实测结论：输入侧约 1 ms；网络 RTT 受 Wi-Fi 抖动影响；画面段的瓶颈在主机抓屏编码与 GPU 余量。
- 「低延迟呈现」开关（`sunshineVsync=false`，不等垂直同步）实测无收益，默认关。
- **显示端指标（2026-12-10）**：`perf` 追加只属于 Surface 零拷贝的 5 秒窗口字段（契约见 [docs/napi-contract.md](../docs/napi-contract.md) 的「状态 JSON 的 perf」）：`displayBehindMsAvg` / `displayBehindMsP95`（实际显示帧比最新解码帧旧多少）与 `submitToShowMsAvg` / `submitToShowMsP95`（该显示帧送进解码器到上屏），各带 `displayBehindMsSamples` / `submitToShowMsSamples` 样本数；`displayDrainedFrames`（本窗口为追到最新帧而消费、但没有上屏的旧帧数，Buffer 模式恒为 0）；时间戳不是输入 PTS 时的回退口径是 `bufferAgeMsAvg` / `bufferAgeMsP95`（显示缓冲的年龄，带 `bufferAgeMsSamples`），另计数 `tsUninterpreted` / `tsDiscarded`；`hostClockOffsetMs`（窗口结算时「收包时刻 − 主机时间戳」的滑动最小值）与 `rxMinusPtsMsAvg`（本窗口新增 `(receiveTimeUs − presentationTimeUs)` 样本均值）没有样本时整段省略。`sunshine perf:` W 级行相应多出 `offset=` / `rxPts=` / `behind=…/…` / `submitToShow=…/…`（时间戳走单调时钟回退时这两项换成 `bufAge=…/…`，都没有样本写 `n/a`）与 `drained=`。
- **界面线程输入延迟（2026-12-10）**：会话页每 5 秒打一条 WARN `sunshine ui: uiLag=<均值>/<p95> (min=<最小> max=<最大>) ms samples=<N>`，量的是系统鼠标事件产生（`MouseEvent.timestamp`，系统启动起的 ns）到 ArkTS 处理器取到它的时间；页面隐藏、会话未连接时不采样，跨断连的窗口作废。它补齐原生输入统计之前的一段——原生只从「入队」开始计时。
- **诊断日志（2026-12-10）**：每条流最前面 3 帧各打一条 WARN `session=… displayed frame #N: getTimestamp=<µs> getTimestampOk=… submitLookup=… latestDecodedPts=<µs> (offsetValid=…)`，带缓冲时间戳原始值（真机核实 `OH_NativeImage_GetTimestamp` 返回的就是输入 PTS、单位微秒，不是纳秒）；common-c 的「Control message took over 10 ms」与「Input queue reached maximum size limit」两条由 debug 升为 WARN（每秒最多一条，其余消息仍为 debug）。

- **信息面板「画面延迟」（2026-12-10）**：Sunshine 会话在「延迟」（网络往返 `rttMsAvg`，一直只有几毫秒，看不出画面累积）之后多一行，数值 = `captureToSwapMsAvg` + `displayBehindMsAvg ?? 0`，四舍五入为整数毫秒；只有最新 `perf` 带 `captureToSwapMsAvg` 时该行才出现（仅 Sunshine 且 connected，VNC / RDP 不受影响）。含义：实际显示的那一帧从主机抓屏到上屏用了多久，以最近 240 帧里最快的一帧为基准，所以不含网络单程的固定部分；画面静止、主机出帧少时数值会变大，这是最新一帧本来就旧（显示端落后量变大），不是卡顿。

### 显示滞后与排空（2026-12-10）

- **现象**：Sunshine 会话连得越久画面延迟越高——两端光标同时显示时，远端光标落后本地光标越来越多；调整窗口大小触发 `/resume` 重连后恢复。信息面板的「延迟」只有网络往返（`rttMsAvg`，一直只有几毫秒），看不出这类累积。
- **根因**：零拷贝（Surface 模式）显示路径。渲染线程每次被「帧可用」回调唤醒只调用一次 `OH_NativeImage_UpdateSurfaceImage`；平台把已到达的缓冲按先进先出交付，每调用一次只前进一帧，而回调用布尔标志合并，两次回调只消费一帧，旧帧一直留在平台队列里。此后每来一帧只消费一帧，显示画面落后最新解码帧的帧数遇卡顿、帧突发、帧率切换只增不减，只有重建解码器（重连）才清零。
- **修复**：`ExternalFrameSignal` 的布尔标志改成计数 `pendingFrames`（回调加一、封顶 64）；渲染线程一次醒来把排队的帧全部取到最新、只绘制最后一帧（单轮上限 8 帧，超出部分放回计数、下一轮立即继续排空）；只有一帧时 `UpdateSurfaceImage` 的调用次数与改前相同（排空只在计数大于 1 时多取），常见的单帧路径没有额外开销。流重建时清零显示帧年龄统计（上一代 `NativeImage` 的时间戳是上一代流的输入 PTS，与新一代混算会得出假值）。
- **为什么原有指标看不出来**：`captureToSwap` 用「最近 240 帧里最快的一帧」估计主机 / 客户端时钟偏移（`receiveTimeUs − presentationTimeUs` 的滑动最小值），整条链路均匀变大的滞后会被这个最小值抵消，所以滞后持续累积时它仍稳定在十几到几十毫秒。新的 `displayBehindMs*` / `submitToShowMs*` 只看显示端与解码端的相对量，不受这种抵消影响。
- **边界**：只有零拷贝 Surface 模式受影响；Buffer 回退路径按代码读是「最新帧覆盖」，不存在该问题（未专门实测）。VNC / RDP 不走这条路径。

### 信任与配对（2026-11-29）

- **pin 记录**：按主机建键，一台主机一个文件，放在 `sunshineStateDir` 的 `pins/` 下（默认 `filesDir/sunshine/pins`）：`h-<host 字节长度>-<host 的百分号编码>.pin`，编码后过长时用 `x-<长度>-<sha256(host)>.pin`；内容是 `host=` / `port=` / `sha256=` 三行元数据加服务端证书 PEM，文件内 `host=` 是权威归属，读取、迁移与自动清理都逐字节核对，文件名不含 host 原文（避免 `/`→`_` 之类的折叠撞名）。旧的 `server-<host>-<port>.pem` + 同名 `.sha256` 只在成对、可读、host 只含字母数字与 `.` / `-`（旧文件名不会产生折叠歧义）且该主机只对应一份指纹时兼容读取，校验通过后迁移成新记录（旧文件保留，不删）；残缺或归属有歧义时不迁移、不使用，下一次连接按没有 pin 处理。
- **TLS 闸门 fail-closed**：该主机存在任何可用 pin 时，握手证书必须与记录匹配，与端口无关；没有 pin 时只有 `/pair` 第五阶段允许无 pin 的 TLS（TOFU），其它连接不把「没有 pin」当成已认证。记录损坏、文件内 `host=` 与文件名不一致（归属冲突）、出现多个 `host=` 行时，该记录不使用、不覆盖；自动恢复清理 pin 时只删除归属能确认的记录，归属冲突保留并把清理失败当作 `errorCode=protocol` 停下（需人工处理）。
- **不采信主机自述**：明文 `/serverinfo` 的 `PairStatus` 只用于展示；本地没有 pin 时，即使主机自报 `PairStatus=1` 也进入配对流程。首次连接的 HTTPS 端口优先用明文应答里公布的 `HttpsPort`（只作发现，不能当信任依据），再用它发第一条 TLS；学到的端口只在一次已通过 pin 校验的请求之后缓存，缓存端口连续失败时给一次有界重新发现（重新走明文探测拿 `HttpsPort`）。
- **有副作用的决定只认已认证的 `/serverinfo`**：`/resume`、`/cancel`、`/launch` 的目标应用与忙碌状态只取通过 pin 校验的 HTTPS 应答，明文只用于发现；配对成功后重读一次已认证的 `/serverinfo`，再决定续播还是启动。HTTP 与 XML 状态严格解析：空值、非数字、重复 `status_code` 属性、超出 int 范围一律不算成功；两者矛盾时以更拒绝的一方为准（HTTP 500 + XML 403 按服务端错误处理，不据此转配对）。
- **认证错误类别全程保留**：缺 pin 是 `state=pairing-required`（不是网络错误）；证书指纹不符不再是终态，自动删该主机旧记录、换新客户端证书并进入配对（`certificate-changed`）；已通过 pin 校验的 HTTPS 请求返回 401/403 视为服务端撤销本客户端授权，进入配对（`host-revoked`）。这三类都不按网络错误退避重试，界面按 `pairing.reason` 显示原因行。
- **配对码流程（用户视角）**：连接进入 `pairing-required` 后，客户端自动生成 4 位配对码并在会话窗以大号字显示（状态 JSON `pairing.pin`，字符串以保留前导零），同时提示主机网页端「PIN」页的通常地址 `https://<host>:47990/pin`；用户在那里输入这个码，主机确认后会话自动继续 `/applist` → `/launch` → `connected`。配对码 5 分钟有效；输错或超时，原生自动换新码、换一份新的客户端证书后重试，最多 3 次，之后停在当前码与失败文案、等用户手动重连。配对请求在飞期间相位保持 `pairing-required`。旧版「网页显示 PIN、应用里输入」的交互与 `submitPin` 接口已删除，配对码不进日志。
- **自动重新配对（无需手动「忘记配对」）**：三种情况走同一条路径——本机没有该主机的可信记录（`not-paired`）、通过 pin 校验的 HTTPS 请求返回 401/403（主机移除了本设备，`host-revoked`）、服务端证书与本地记录不符（主机重装或换证书，`certificate-changed`）。客户端自动删掉本机为该主机保存的旧 pin、为该主机生成一份新的客户端身份证书（`pins/` 与 `identity-<host 编码>.crt/.key` 都按主机单独保存，不影响其它主机），显示新的配对码并进入配对，用户只需在主机 Sunshine 网页「PIN」页输入配对码。配对面板按 `pairing.reason` 显示原因行：尚未配对 / 主机已移除本设备，正在重新配对 / 主机证书已变化，正在重新配对 / 上次配对失败，已更换新的配对码。没有手动入口：卡片菜单项、指纹不匹配面板按钮与 `forgetSunshinePairing` API 均已删除。指纹不匹配不再是终态，连续 4 次自动恢复仍对不上主机证书才以 `errorCode=protocol` 停下。每次自动换码重试都会再换一份新客户端证书，所以 Sunshine 2026.906+ 的「重复记录」缺陷（上游 issue #5696）不再锁死本设备。升级兼容：升级前已配对的主机没有专用身份文件，继续用全局客户端身份与既有 pin 连接，不触发配对。
- **主机重复配对记录的已知问题（上游 #5696）**：Sunshine 2026.906 起（实测主机为 2026.914），对同一张客户端证书再次配对会追加一条重复记录，随后在第五阶段以 401「Client certificate identity is not enabled」拒绝本次配对。客户端识别后按同一条自动恢复路径换证书 + 换码重试，因此重复记录不会锁死本设备；连续 3 次仍被拒才停在 `pairing-required` + `pair-failed`，并原样显示主机指引：到主机 Sunshine 网页端「PIN」页把本设备的记录**全部**删除（不要只删多余的），然后只重试一次——每重试一次主机都可能再加一条记录。状态 JSON 同时给出本机证书的完整 SHA-256 指纹 `pairing.clientCertSha256`（`error` 文案里只显示前 16 位）。

### 取消权限与会话归属（2026-11-29）

- **不再自动取消不是本会话建立的会话**：原生按主机记录「这个主机会话是哪次 `/launch` / `/resume` 建立、属于哪个会话 id」（归属记录带 owner 与 appId）。主机 BUSY 时只有「运行的是目标应用 + 归属记录的持有者就是本会话」才允许 `/resume` 接管；其它情况（主机在跑别的应用，或同应用但无法确认归属）进入 `state=confirm-required`（等用户动作，不是失败），**绝不**自动 `/cancel`。界面弹中央确认卡片：「主机正在运行：<runningAppName>」/「启动「<targetAppName>」需要先结束主机上正在运行的应用。是否继续？」，按钮「结束并启动」/「取消」；卡片吞掉卡片外的点击，答完后两个按钮一起禁用直到相位变化（防止二次应答）。`confirm.timeoutMs` 为 30000，30 秒无应答视同拒绝。只有「结束并启动」才发一次 `/cancel`，再用已认证 `/serverinfo` 等主机空闲（500 ms 轮询、最多 10 秒）后 `/launch`（主机仍指向同一应用则改为 `/resume`）。取消或超时以 `state=disconnected` + `errorCode=cancelled`、`error`「已取消：主机正在运行 <名>」结束，**不发** `/cancel`；界面按用户取消关窗回列表、卡片回到「未连接」，不显示为失败；`confirm-required` 期间主列表卡片显示「等待确认」（warning 色，不算失败），点「打开」回到这张卡片。应答接口 `resolveSunshineConfirm(sessionId, allow)`（同步；`true` = 回答已交给会话线程、由它只消费一次，相位随即离开 `confirm-required`；重复调用或相位已结束时返回 `false`）。状态 JSON 的 `confirm` 对象只在相位内出现，字段见 [docs/napi-contract.md](../docs/napi-contract.md) 的「主机忙确认（Sunshine）」。
- **归属登记与失效**：`/launch` / `/resume` 发包**前**先登记归属——主机拉起 Desktop 实测 9–10 秒，请求读超时很可能已经到达主机、应用正在启动，所以超时不撤销登记，重连看到 BUSY + 同一 appId + 本会话记录就走 `/resume`，不再弹确认；只有明确失败（服务端 HTTP/XML 错误、认证失败、其它非超时错误）才撤销这次登记。以下情况作废本会话的记录：主机变 FREE、主机在跑别的应用（归属不再成立）、主机结束了本机串流、会话进入人工重连（`parkAwaitingReconnect`）、停止/断开收尾。记录带 owner，只清本会话自己的，别的窗口的记录动不了。
- **停止路径的取消复核**：停止/断开清理时，发 `/cancel` 前先用已认证 HTTPS `/serverinfo` 复核主机上跑的还是不是本会话启动的应用。只在三种情况下跳过 `/cancel`：主机明确 FREE（`currentgame==0`，`reason=host-free`）、`currentgame` 明确是别的应用（`reason=other-app`）、归属记录不属本会话或不是该 appId（`reason=record-not-ours`）；跳过时打一条带 `current_game`/`appId`/`owned`/`reason` 的 W 级日志。`/serverinfo` 读不到（超时 / 网络 / TLS）**不跳过**，照常尽力 `/cancel`（失败只记日志，`reason=serverinfo-unavailable`）：一次抖动不能把「本会话刚 launch 成功、用户正在断开」误判成别人的会话。长时间暂停或后台期间别的设备可能已经接管该主机会话，这一步就是为避免按旧 `launched` 误停别人的串流。
- **单会话守卫**：同一 Sunshine 主机（小写 host，端口不计）在任意时刻最多一个会话窗口或一个在途连接，判定键、切换与重连行为、提示文案见上文「同一 Sunshine 主机只允许一个会话窗口（2026-11-29）」，VNC / RDP 不受影响。它也是归属规则的前提：本机同一主机只有一个窗口，归属记录只需按会话 id 区分。原生侧不再做本机串流互斥或排队等待（中间版本的排队等待相位已删除，不存在等待态）；moonlight-common-c 的**进程级**串流槽仍保留（见「协议与会话」），那是库全局状态的限制，与主机归属无关。
- **首连超时与 RTSP 预算**：`/launch` 与 `/resume` 的 HTTP 读写超时单独放宽到 30 秒（`kLaunchIoTimeoutMs`，其它请求仍用客户端默认值：首连 10 秒、之后 5 秒）；旧值 10 秒正好卡在主机拉起 Desktop 的 9–10 秒上，超时重连后会看到自己的会话 BUSY 而弹出确认卡。RTSP 握手里的「TCP 被拒 / 超时」（`ECONNREFUSED` / `ETIMEDOUT`，即主机还没把 RTSP 端口拉起来）视为主机未就绪，单独计时：从第一次失败起 90 秒预算、退避 1→2→3 秒（封顶 3 秒），**不计入**配对「连续 2 次传输失败转 `failed`」的计数，也不走通用网络退避；期间不 `/cancel`（那会杀掉主机上正在启动的应用）并保留归属记录。90 秒仍未就绪才以 `state=failed` + `errorCode=network` 停下，提示「主机 90 秒内仍未就绪（RTSP 握手持续被拒/超时）：请确认主机上的应用已启动后重试」；连接成功后重置计数与退避。

### 自动重连预算与握手期重连（2026-11-29）

- **自动重连预算统一**：所有「不是用户主动、也不是认证类」的失败——控制面请求失败、`/launch` 失败、解码器启动失败、首帧超时、主机结束串流且不足 3 秒画面（握手成功但黑屏即断）——计入**同一份预算**：从首次失败起 60 秒内最多自动重连 3 次，不再按失败类型各算各的（上文「黑屏提示与重连」里的 3 次与退避重连共用这份额度）。耗尽后停在 `state=failed` + `errorCode=network`，提示「已自动重连 3 次仍未恢复，请检查主机后重试」，等用户手动重连。只有画面**稳定 3 秒**后才清零预算（日志 `auto-reconnect budget cleared`），握手成功但黑屏即断不再无限重连。RTSP「主机未就绪」仍走自己的 90 秒预算（见上一节），不消耗这份额度、也不占 60 秒窗口，只有 90 秒耗尽才计 1 次。
- **握手期间点「重新连接」**：`/launch`、`/resume`、`LiStartConnection` 返回后都复核会话代次，已换代的旧结果直接丢弃（日志 `launch result discarded (generation changed)`），不取消主机上刚被新 attempt 接手的会话，也不发布 `connected`；看门狗发现换代即中断握手，新的 attempt 立即开始。
- **响应上限**：单个 HTTP 响应体 ≤1 MiB、XML 深度 ≤32、节点与属性各 ≤65536；超限按主机异常响应处理（计入预算、不崩溃）。

### 音视频健壮性（2026-11-29）

- **音频丢包隐藏（Opus PLC）**：moonlight-common-c 用空包（`data=NULL` / 长度 0）表示这一帧没收到，旧实现直接跳过，丢包就听成静音或波形断裂；现在对空包调用 libopus 的丢包隐藏（`opus_multistream_decode` 传 `NULL` / 0）生成一段衔接音频继续播放，首个正常包解码成功前不呼叫 PLC（解码器还没有可延续的状态）。丢包数（PLC 次数）随既有统计节拍每 5 秒与 stop 时打印 W 级 `sunshine audio: lost packets=N`。
- **渲染器不可用降级为静音**：`OH_AudioRenderer` 初始化失败时旧实现让 `init` 返回非 0、整条串流失败；现在保留解码器与环形缓冲，音频降级为静音、视频与输入照常，并打一条 W 级 `sunshine audio: renderer unavailable (<原因>); streaming video only`。注册 `OH_AudioRenderer` 错误回调（API 20+ 的独立入口）后，串流中渲染器报错同样只降级为静音（写回调补静音帧），不断流、不重连；此时收到的包只计入丢弃。
- **播放被打断后恢复（2026-12-22，RDP 与 Sunshine 共用）**：现象（用户手测，手机 PLA-AL10）——远程声音播放中切到别的应用播放声音，再切回天关就没声音。原因：两路 `OH_AudioRenderer` 都没有注册打断回调，系统在焦点被抢时暂停了渲染器，回来没人重新启动。修法：`app/native/sunshine_audio.cxx` 与 `app/native/rdp_backend.cxx` 的 `startRenderer` 注册 `OH_AudioStreamBuilder_SetRendererInterruptCallback`（API 20，独立于写数据回调），收到 `AUDIOSTREAM_INTERRUPT_HINT_RESUME` 时对当前渲染器 `OH_AudioRenderer_Start`，其它 hint 只记日志。验证：`record7` 包用户手测「正常了」；手机 hilog 22:30–23:24 应用 pid 不变、崩溃关键字 0、天关无 E 级日志。
- **输入 buffer 恰好归还一次**：所有取得 input buffer 的路径（容量 / 属性预检失败、`PushInputBuffer` 失败、stop 中断）都由 RAII 守卫（`InputBufferGuard`）在没被显式处理时走同一个归还函数，保证每个槽位恰好归还一次。`PushInputBuffer` 失败时错误码不足以判断槽位归属，因此该索引不再复用并记 E 级 `sunshine video: input buffer index=N lost: PushInputBuffer failed`，同时按丢帧请求同步帧恢复——否则输入槽位越丢越少，丢几次后画面永久冻结。
- **退役窗口内的释放等待**：`renderReleaseExternalSource` 遇到渲染线程正在退出（`retiring`）时仍不投递新的释放请求（teardown 会销毁这一代源），但不再立即返回，而是沿用同一条 ≤2 秒的有界等待，等完成代次覆盖这一代或线程 `loopFinished` 才放行；退出路径在销毁 `NativeImage` 之后推进完成代次并唤醒。

### 验证边界（2026-11-27 / 11-28 / 11-29，鸿蒙 PC SLM-W32 + Windows 主机 Sunshine）

- **已验证**：配对一次成功；默认均衡档协商到 HEVC 1920×1080@60，首帧约 2 秒；H.264 与 HEVC 均出画；键盘可解锁 Windows 锁屏、鼠标可用（用户实测）；音频可听，20 Mbps 时为高音质档（约 200 包/秒、每声道 256 kbps）；强杀应用后重连自动接管残留会话（约 4 秒出画）；档位切换生效；VNC 卡片回归正常。2026-11-28 追加（同机同主机）：零拷贝 3000×2000 全屏 CPU 转换 25.6 ms→0、送解码到出帧 P95 82–94 ms→4–5 ms；跟随窗口分辨率拖动 / 最大化 / 全屏三步，远端与目标一致、无黑边，从 resize 请求到新流首帧 11.7–12.5 秒（此前约 20 秒）；有线与蓝牙 Xbox Series 手柄，《暗黑破坏神 2》内按键、双摇杆、扳机与十字键可用；全黑 3 秒提示与最多 3 次自动重连；两级菜单 Symbol 图标居中 ≤1 px；延迟度量（输入侧约 1 ms）。2026-11-29 追加（配对信任第一批）：手机 PLA-AL10（`b1auto2` 包）四个场景全过——首次配对（配对码 9014）、重连 11.4 秒、**主机真实更换证书后**点连接自动重新配对（原因行「主机证书已变化，正在重新配对」，新码 9580，pin 记录更新为新指纹）、主机删除本设备后点连接自动恢复（原因行「主机已移除本设备，正在重新配对」，码 5675）；配对码在日志中出现 0 次，无崩溃。PC SLM-W32（`b1final2` / `b1final3` 包）升级迁移后直接连出流（`frames=704`、`autoReconnects=0`，会话未重连）；PC `b1auto2` 包（MateBook Fold SLM-W32，2026-11-29 13:06–13:10）已配对直连免配对（`certificate pinned` 0.32 秒命中旧 pin、无出码）、连接 11.3 秒（其中约 9.9 秒是主机拉起 Desktop）、断开后重连 11.2 秒仍免配对、最小化→打开 279 毫秒原地恢复（同窗口同会话）、60 秒稳定 45.3 fps 且 `autoReconnects=0`；断开后 4.4 秒主机 `SUNSHINE_SERVER_FREE`，pid 不变、崩溃关键字 0。2026-11-29 追加（取消权限第二批，`b2final2` / `b2final3`）：PC `b2final2` 主机 FREE 首连直连 10.9 秒且不弹确认卡；`b2final3` 主机 BUSY（残留会话不是本会话建立的）时确认卡片原文取证，点「结束并启动」1.26 秒 `connected`（`/cancel` + `/launch`），断开 0.93 秒取消主机会话，全日志 `host session no longer ours` 与 `cancelling the host session anyway` 均 0 次；卡片菜单无「新建会话」，复制副本后点「连接」不新开窗口、焦点切到现有串流窗口；FREE 重连直连 10.6–11.9 秒。手机侧 PC 串流在线时点「取消」0.71 秒以 `disconnected` + `errorCode=cancelled` 结束、手机未发 `/cancel`，PC 帧数继续增长（1854→2335、`autoReconnects=0`）；点「结束并启动」12.16 秒接管、PC 被主机结束（预期）；「30 秒无应答视同拒绝」分支实测命中 1 次（`confirm-required timed out; not cancelling` → `cancelled`）。两台 pid 均未变、崩溃关键字 0。
- **音视频健壮性第三批（2026-11-29，包 `b3`，手机 PLA-AL10 + PC SLM-W32）**：Opus 丢包隐藏（PLC）、音频渲染器不可用降级为静音、解码输入 buffer 恰好归还、渲染线程退役窗口内的释放等待四项（见上文「音视频健壮性（2026-11-29）」）经 Astra 单轮静态核对结论「可上真机」，本轮真机回归通过。手机：连接 11.8 秒，音频以 48 kHz 双声道启动渲染器，media 行 `audio packets` 持续增长，首个统计行 `sunshine audio: lost packets=0`；连接期间真实丢包 1 个（`lost packets=1`），无卡顿、无重连（PLC 路径被真实触发）；按 Home 暂停约 46 秒后续播，音频渲染器重新启动、统计恢复增长；断开 1.08 秒取消主机会话。PC：直连出流；全屏重启 14.7 秒、退出全屏 11.3 秒后音频渲染器均重新启动并恢复增长；最小化期间画面冻结、音频继续，打开后原地恢复；断开 1.2 秒取消主机会话。两台 pid 未变，`renderer unavailable` / `input buffer index=` / `release not acknowledged` / 错误码 103 / 崩溃关键字全部 0。证据 `.work/b3-accept/INDEX.md`（同目录日志与截图，不入库）。
- **会话层 + 光标守卫第四批（2026-11-29）**：自动重连预算统一（含黑屏短流）、握手期手动重连的代次复核、HTTP/XML 响应上限、两个光标不能同时关闭四项（见上文「自动重连预算与握手期重连（2026-11-29）」与「光标」）经 Astra 单轮静态核对后修正三处；另含回前台续播改为会话窗口可见才触发、续播 / 连接后 3 秒尺寸宽限期（该轮宽限内的求值被丢弃；2026-12-09 起改为延期重评，见「跟随窗口分辨率」）。真机回归（2026-11-29，包 `b4final6`，手机 PLA-AL10 + PC SLM-W32）通过。手机：直连首帧 11.4 秒，首帧后约 3 秒出现预算清零日志；Home → 回前台落主列表，10 秒内不续播、卡片「已暂停·1个」，点「打开」3.73 秒出画、分辨率重启 0 次（两遍 3.73 / 3.47 秒，第二遍日志可见 `resize skipped (grace 1745 ms left)`）；多任务直接回会话窗 3.23 秒；断开后 2 秒主机空闲。PC：直连、最小化→打开原地恢复、全屏续播正常。两台 pid 不变、崩溃关键字 0、`budget exhausted` 0。光标守卫：关闭远端光标时本地光标自动打开；试图关闭最后一个光标被拒绝并提示「远端光标已关闭，本地光标必须保留」（手机与 PC 均有截图）。证据 `.work/b4-accept/`、`.work/b4-accept2/`、`.work/b4-accept6/`（不入库）。
- **未实现**：剪贴板双向同步（Moonlight 协议没有剪贴板通道，common-c 也没有对应收发接口；PC 端提供单向「粘贴到远端」，见上文）、手柄震动（鸿蒙没有震动输出通道，`rumble` 回调只记日志）、手机 / 平板上的手柄、相对鼠标、AV1、HDR / 10-bit（P010 被显式跳过）、应用列表选择（只能按标题匹配，表单不列出 `/applist`）。
- **未验证**：平板（手机已于 2026-11-28 验证，见「验证边界」）、平板 Sunshine 首连（2026-12-09 修复后「连上后自动重启一次」的情形：手机首连已按屏幕档位起流、PC 首连已按画面档位自动重启一次后稳定，均已在「已真机验证」验证；平板无设备）、长稳、多会话（进程级单例本身限制同时只有一路）、网络中断类的退避重连（主机结束类已验，纯网络中断未单测；应用退后台的 103 已由暂停/续播规避，见「应用退后台暂停 / 回前台续播」）、5.1 / 7.1 声道、蓝牙手柄在其它系统版本上的映射完整性、有线手柄的震动。Sunshine 的文本通路已由用户手动测试覆盖（2026-12-08 手机三协议打字输入通过，手动测试，不再列为未验证）。2026-11-29 追加：配对信任第一批手机四场景（首次配对、重连、主机换证书自动重配、主机移除本设备自动恢复）与 PC 已配对直连 / 重连 / 最小化恢复 / 60 秒稳定均已过。2026-11-29 第二批追加：同一主机首连仍在途时从另一条目再点连接（预期提示「该主机已有连接正在建立」）未单独取证；PC 与手机同时在线时的接管场景已按预期取证（PC 被主机结束，不是缺陷）；确认卡片只在 PC 与手机两台上取过证，平板未测。

### 已知限制与排查提示

- **主机重装 / 更换证书后**：服务端证书与本地记录不符时点连接即自动恢复——客户端删掉本机该主机的旧 pin、为该主机换一份新的客户端证书并显示新的配对码（原因行「主机证书已变化，正在重新配对」），在主机网页「PIN」页输入配对码即可，不需要手动清 pin，也没有「忘记配对」入口。连续 4 次自动恢复仍对不上（例如主机反复换证书）会停在 `state=failed` + `errorCode=protocol`，检查主机后再点重连。手工处理时删应用沙箱 `files/sunshine/pins/` 下该主机的 `h-*.pin`（以及残留的旧格式 `server-<host>-<httpsPort>.pem` 与 `.sha256`）后重新连接；`identity.crt` / `identity.key` / `identity-h-*.crt` / `.key` / `uniqueid` 是客户端身份，不要删。
- **「控制通道通、视频/音频不通」**：先看服务端日志与端口占用。若主机是 Windows 虚拟机，先排除 VirtIO 网卡与 USO 的老问题（批量 UDP 被合并成 0 长度头的大帧后丢弃，控制通道的小包不受影响），详见 [`experiments/sunshine-core/README.md`](../experiments/sunshine-core/README.md) 的「已知环境陷阱」。
- **手柄不工作先换有线**：本镜像不含 GameControllerKit 库，手柄按键与轴只能从 `onKeyEvent` / `onAxisEvent` 取到，不经 GameControllerKit。蓝牙模式在不同系统版本上可能映射不全，若出现「有线正常、蓝牙异常」，先换有线连接再判断是否为客户端问题。Xbox 手柄实测映射：按键 2301/2302/2304/2305/2307/2308/2311/2312/2313/2314/2315 与 2012–2015，轴 ABS_X/Y、ABS_Z/RZ、ABS_BRAKE/GAS；Moonlight 的摇杆 Y 轴向上为正，接入时需取反。探针只在设备发出 2301–2315 / 10167 这类键盘不会产生的键码，或发出会改变手柄状态的轴事件（ABS_X/Y、ABS_Z/RZ、ABS_BRAKE/GAS）时把它识别为手柄；物理键盘方向键与手柄十字键共用 2012–2015，来自未被识别设备的方向键仍走普通键盘转发，也不会把该设备标记成手柄；已标记为手柄的设备若发出键盘映射表里的非手柄键码，探针会取消该设备的标记，其后续按键恢复键盘转发，手柄拔掉后 deviceId 被别的设备复用也不会一直吞键。
- **界面日志与诊断**：非调试版应用上 ArkTS 的 `hilog` 输出不可见，而原生 `OH_LOG_Print` 正常，因此界面的诊断日志统一经 `logLine(tag, message)` 以 W 级输出（`tag` ≤ 256、`message` ≤ 1024 字节）。抓不到日志时，用 `hdc shell uitest dumpLayout` 取界面树核对按钮、状态文字与开关位置，再决定看哪一路日志。
- **抓悬浮球菜单日志**：菜单日志（`remote bubble menu action=…` / `settings sub-fan opened buttons=…` / `closed reason=…`）是 info 级，而本机 ROM 的全局日志级别默认是 **W**，所以要先 `hdc shell hilog -b I` 才能看到；`release` 包不含 debug 级日志。抓取用流式 `hdc shell hilog | grep --line-buffered 'bubble menu\|closed reason'`，**不要用 `hilog -x`**——环形缓冲区会被其它应用（浏览器 / office 的 chromium 错误行一次可刷进近 3000 行）冲满，看上去像「本应用 0 条日志」。用完后 `hilog -b W` 恢复。
- **`aa start` 与多屏**：`aa start` 没有 `displayId` 选项，应用可能落到 display 1；需要它落在 display 0 时先把焦点切到 display 0（如在 display 0 的 HiShell 标题栏点一下）再启动。PC 当前的 hdc 地址是 `192.168.50.183:43833`（旧 `192.168.50.180` 已失效，本文较早的记录里仍是 .180）。
- **「关闭」不是整圆纯红底**：按钮底色是半透明 `#CC7F1D1D`（叠在画面之上），所以实测像素随底图变化——暗色背景上取到 (103,28,31)，较亮的底图上取到 (151,73,73)，两者都属正常，不要按单一 RGB 值判定按钮颜色；判据用「R 明显大于 G≈B」与红色描边。
- **其他**：只有一路 Sunshine 串流；配对码出现在状态 JSON 的 `pairing.pin` 供界面显示，但不进日志；没有手动「忘记配对」接口与入口，配对失败由客户端自动换码换证书恢复（`forgetTrustedFingerprint` 只作用于 VNC/RDP）；`/pair` 只支持 Gen 7+ 的 SHA-256 流程。

## 系统托盘（2026-10-21）

- 仅 `2in1`（PC）启用：先按 `deviceInfo.deviceType === '2in1'`、`canIUse('SystemCapability.PCService.StatusBarManager')` 和平台 capability 探测三重判断，再动态加载 `@kit.DeskTopExtensionKit` 的 `statusBarManager`（`@hms.pcService.statusBarManager`，无权限要求）。手机/平板或缺少该能力的系统静默降级，只记一条日志，不加载该 kit。
- 左键点击托盘图标打开/激活主窗口（`showAbility()` 加自身 `startAbility` 热启动，覆盖「已隐藏」和「仅后台」两种情况）。
- 右键菜单：第一组「打开主窗口」，第二组为每个活跃会话一行「打开 <名称>」，最多 18 行；活跃会话超过 18 个时追加「更多会话…」，该行只打开主窗口。已断开或失败的会话不出现在菜单里。
- 系统自带的「退出」行保留，由 `onPrepareToTerminate` 执行完整清理（见上一节）。
- 平台/运行期失败只降级、不影响会话：模块缺失或 capability 不支持时永久关闭托盘功能；图标/能力探测的瞬时失败不会锁死功能；菜单与悬停提示更新失败保留旧值，下次刷新重试；点击处理失败只记日志。菜单更新做 500 ms 合并，避免平台限流。
- 悬停提示为「天关 · N 个会话」，无活跃会话时为「天关 · 未连接」。

## 自动剪贴板（2026-10-21，2026-10-23 改为事件驱动）

- 双向自动同步，仅纯文本；`\r\n` 与 `\r` 统一归一化为 `\n`。每个会话有独立剪贴板版本，来自状态 JSON 的 `clipboard.version`。
- 远端 → 本机：状态里的版本变化时按会话取一次（`takeClipboardOrNull(sessionId)`），把文本写入本机系统剪贴板；同一版本只取一次。这条方向由状态轮询驱动，不需要读取权限。
- 本机 → 远端（事件驱动，不再定时读剪贴板）：用 `systemPasteboard.on('update', onLocalUpdate)` 监听本机剪贴板变化，回调里只计数并发起一次**异步** `await getData()`；比较、广播与防回环都在 Promise 落地后执行。同一时刻只允许一个读取在途（`LocalReadGate`），在途期间到达的 `update` 合并成「还要再读一次」，不会堆叠。监听只在至少一个会话页可见时注册，最后一个可见页隐藏/销毁时用同一回调引用注销。模块启动/授权后的第一次成功读取只建立基线，不把剪贴板里的历史内容推给远端。
- 兜底与重试：`on('update')` 注册抛错（API/ROM 不支持）时退回 500 ms **异步**兜底轮询（仍只用 `getData()` Promise，无 `getDataSync`）；正常路径为 `mode=event`。另有 1 s 的按需重试定时器，只在「本机文本还有会话没接受」或「远端文本还没写进本机」时存在，且**从不读剪贴板**，替代原来「下一轮轮询再试」的语义。
- 投递语义：本机文本按会话调用 `setClipboard(sessionId, text)`，并记录每个会话已投递的本地版本；只有返回 `QUEUED`/`COALESCED` 才算投递成功，断连或当时未接受的会话由上述按需重试补投，不要求重新复制。
- 防回环：每次写本机剪贴板**之前**先在 `ClipboardLoopGuard` 记账，`update` 事件（或兜底轮询）读到这段文本时按「自己写的」跳过，不再回发；本机到远端与远端到本机两个方向共用一个 Promise 串行队列，避免交错。
- 读取失败：`takeClipboardOrNull` 返回 `null` 表示读取失败，**不消费版本**，保留待处理项，按需重试；返回空串才表示「确实没有新内容」，可以消费版本。写本机剪贴板失败同样保留内容重试。
- 超过 1 MiB 的文本按 UTF-8 码点边界截断到 1 MiB 以内，并记录截断计数；原生侧对服务端文本同样限长，超出时在状态 JSON 标 `clipboardTruncated: true`。
- 读取权限：本机 → 远端读取系统剪贴板需要 `ohos.permission.READ_PASTEBOARD`（system_basic / user_grant）。该权限已由 ACL 放行（2026-10-26 审批通过；签名 Profile `TianGuanDebugDevicesACLDebug.p7b` 的 `allowed-acls` 含该权限，设备白名单含手机与 PC 两台——这是调试包的 ACL 版 profile，正式包用仓外 profile（`scripts/build-release.sh`），两者都必须带该权限的 ACL），`module.json5` 已声明并启用（`usedScene.abilities` 含 `EntryAbility` 与 `RemoteAbility`、`when: 'inuse'`）；声明了该受限权限、而签名 Profile 的 ACL（`acls.allowed-acls`）未允许的 HAP 会在**安装阶段**被系统拒绝（`install failed ... grant request permissions failed`，错误码 9568289），两者必须一起更新。代码侧：`clipboardRequestReadPermission()` 在打开远程会话时调用，先 `checkAccessToken` 判断，未授权则 `requestPermissionsFromUser` 申请一次（每进程最多一次）；首次打开会话会弹系统授权框，允许后 `TianguanClip perm=1` 进入事件驱动读取；未授权时读取路径完全停用（不注册 `update`、不启动兜底轮询、不调用 `getData`）。日志按状态区分（2026-12-08 修正，见本节末「授权门槛日志（2026-12-08 修正）」）：授权检查是异步的，`startWatch()` 在检查返回前看到的是 `unknown` / `requesting`，此时只打一条一次性 info「TianguanClip gate=…：READ_PASTEBOARD 授权检查尚未完成，暂不启动本机剪贴板监听（检查完成后自动启动）」，检查返回 GRANTED 后由 `onReadPermissionGranted()` 自动注册监听；只有明确被拒（`request-failed` / `denied`）才打 W「TianguanClip perm=0 … gate=…：未授权 READ_PASTEBOARD，本机剪贴板读取已停用…」。**权限状态重查（2026-12-09）**：弹框仍每进程至多一次，但已申请过之后每次调用 `clipboardRequestReadPermission()` 都会做一次「只查不弹框」的 `resyncReadPermission()`（调用点是 `Remote` 页初始化，即每打开一次会话窗一次），因此进程存活期间在系统设置里撤销 / 补授 `READ_PASTEBOARD` 会在下次打开会话时生效、不需要重启应用。只有两个真实的状态边沿会改状态并打日志：GRANTED 且当前非 `granted` → 置 `granted`、I 级「TianguanClip READ_PASTEBOARD 系统设置变更：→已授权」、`onReadPermissionGranted()` 重新注册监听；DENIED 且当前为 `granted` → 置 `denied`、I 级「TianguanClip READ_PASTEBOARD 系统设置变更：→已撤销」、`updateWatchState()` 停用读取。其它情况无变化、不打日志；`checkAccessToken` 抛错只 warn 一条「TianguanClip READ_PASTEBOARD 系统设置重查失败：…」且不改状态。`clipboardReset()`（仅 `EntryAbility.onDestroy` 与 `performFullQuit` 调用）不变。「远端 → 本机」写本机剪贴板不需要该权限，不受影响。
- 后台限制：应用在后台时读取系统剪贴板受系统权限限制，「本机 → 远端」会暂停；回到前台、会话页重新可见后重新注册事件监听并按需补读，不再依赖固定轮询。「远端 → 本机」的写入不受此限制。
- 远端复制的内容只写入本机剪贴板，不会自动转发给其它会话；只有用户在本机真实复制的新文本才会广播给各会话。
- 设备实测（SLM-W32 / API 26 / 调试签名）：事件驱动版（加权限门控之前）日志为 `mode=event` 且 `updateEvents` 递增，确认 `on('update')` 在该 ROM 正常投递；异步读取仍被 ACL 拒绝（`bytes=0`、约 100 ms 的 IPC），但它已离开 UI 线程、且没有事件就不读，用户确认此前的周期性卡顿消失。加入权限门控后的当前版本在未授权时直接 `mode=off`、不注册监听也不读取（本轮最终包实测）；2026-10-26 换 ACL 版 profile 重签后，首次打开会话弹系统授权框，允许后 `TianguanClip perm=1`、回到 `mode=event`。

- **授权门槛日志（2026-12-08 修正）**：旧版把「授权检查还没返回」误报成「未授权」，用户以为授权丢了。现象：会话窗一打开 hilog 就有一条 W「TianguanClip perm=0 mode=off reads=0 bytes=0 read=0.00/0.00 gate=watch：未授权 READ_PASTEBOARD，本机剪贴板读取已停用…」，而系统侧权限其实一直是已授权。根因在日志本身，三处叠加：① `Remote` 页启动顺序是 `clipboardRegisterSession()` → `updateWatchState()` → `startWatch()`，此时异步 `checkAccessToken()` 还没返回（`readPermissionState` 仍是 `unknown`），`startWatch()` 只要状态不是 `granted` 就打那条 W；约 8 ms 后 `onReadPermissionGranted()` 把状态改为 `granted`、监听正常启动，但 W 不会被更正；② 文案里的 `perm=0` / `mode=off` / `reads=0` 是写死的字符串，不是测量值；③ 该 W 用一次性开关 `readGateLogged`，被「未知」状态占用后，真正被拒时的门槛行反而打不出来。修复（只改 `TianguanClipboard.ets`，+33/−1）：新增模块级一次性标志 `readPendingLogged` 与 `logClipReadGatePendingOnce(reason)`，`startWatch()` 在状态不是 `granted` 时——`denied` 仍走原来的 W（`logClipReadGateOnce`），`unknown` / `requesting` 走新的 I「TianguanClip gate=…：READ_PASTEBOARD 授权检查尚未完成，暂不启动本机剪贴板监听（检查完成后自动启动）」；`request-failed` 与 `denied` 两处真实拒绝的 W 不变。授权检查 / 申请逻辑、`Remote.ets`、`module.json5` 与原生代码均未改：权限状态仍只在进程内的 `Remote` 会话页检查 / 申请一次（2026-12-09 起，已申请过之后每次打开会话再做一次「只查不弹框」的重查，见上文「读取权限」），`clipboardReset()` 不清该状态。系统侧核查与真机验证见「已真机验证」的「手机剪贴板授权门槛日志修正（2026-12-08）」。

## 输入与显示（2026-10-21，2026-10-22/23 呈现改为 XComponent + GL）

本节是远程画面与输入链路的当前实现说明，面向使用者与后续接手者。更早的 JPEG 整帧快照、在主窗口内打开远程页与按 `keyText` 映射的写法已不代表现状，上文对应小节已就地订正。

### 画面

- 默认呈现路径：`XComponent(SURFACE)` + 原生 EGL/GLES 渲染线程（`USE_GL_RENDER = true`，每会话一条，`app/native/render.cxx`）。`attachRenderSurface(sessionId, surfaceId, startSuspended)` 把 surface 绑定到该会话的原生渲染器，surface 重建/销毁或页面释放时 `detachRenderSurface(sessionId, surfaceId, reason?)`：`surfaceId` 优先传 `attachRenderSurface` 收到的那个十进制字符串（surface id 是 uint64，JS number 在 > 2^53 时会把相邻 id 取成同一个值），`0` 表示不核对；持源的渲染线程在 detach 时无窗待命、attach 时换绑（见「Sunshine 接入（2026-11-27）」的「渲染器生命周期（跨窗口存活）」）；窗口隐藏时 `suspendRenderSurface(sessionId, true)` 挂起渲染线程的取帧与绘制（控制命令仍会执行），恢复可见时置 false 并请求一次全帧。GL 模式下 ArkTS **不调用** `takeFrame`，原生渲染线程是唯一帧消费者，避免两条路径同时分配纹理。
- 原生取帧与上传：渲染线程经 `takeFrameStruct` 读该会话的 BGRA 镜像（与 `takeFrame` 同一把 pix 锁、同一交付基线与 `takenVersion`/`pixEpoch` 语义，但不序列化 JSON），只把自上次成功交付以来的变化矩形拷入 staging。首帧、整帧或分辨率变化时用 `glTexImage2D` 重建整幅纹理，否则 `glTexSubImage2D` 只上传变化矩形；全程一张纹理。BGRA 字节按 `GL_RGBA` 上传，fragment shader 用 `vec4(texel.bgr, 1.0)` 还原颜色。contain 缩放与黑边每帧按 `eglQuerySurface` 的实际尺寸重算；`eglSwapInterval(1)` 跟随 vsync，没有新版本时 4 ms 轮询且不 swap。
- 状态轮询：GL 模式前台每 250 ms 轮询 `sessionStatus(sessionId)`（JSON），驱动状态文本、指纹确认面板、光标形状/版本与剪贴板版本；Canvas 模式保持 30 ms。输入映射与本地光标位置改用 `renderStats()` 的 `texWidth/texHeight`（实际呈现的纹理尺寸），远端分辨率变化时立即对齐，不等状态轮询。页面/窗口不可见时降为 1 s 只读状态，释放按键/按钮并 park 原生渲染器。

- 交付基线（原生取帧共用）：`afterVersion` 必须等于上一次成功交付的版本（原生记录的 `takenVersion`，且 `pixEpoch` 一致），否则返回整帧而不是局部块。基线只在像素 `memcpy` 成功后推进；`NONE` 与 `ERROR:BUFFER_TOO_SMALL` 都不推进。
- 整帧请求：空闲桌面不会主动推全帧；首帧、窗口由隐藏转可见、远端画面尺寸变化或 `generation` 变化后请求一次非增量整屏更新。**本机窗口缩放不请求服务端全帧**：GL 模式下由原生按新 surface 尺寸重算 contain 缩放与黑边；Canvas 模式下 `onAreaChange` 只更新视图尺寸并重绘当前镜像。窗口 / 屏幕尺寸变化会另行请求远端改分辨率（见「远端分辨率跟随窗口（2026-11-25）」）：PC 上按 1920×1200 规则，手机 / 平板上按保持屏幕比例、长边 ≤ 1920 的规则；请求前后的画面都按当时的 surface 尺寸等比缩放。
- 动态分辨率：服务端可中途改变分辨率，客户端也可以主动请求（PC、手机 / 平板在窗口或屏幕尺寸变化后的自动跟随，见「远端分辨率跟随窗口（2026-11-25）」）。GL 模式下原生发现镜像尺寸变化即重建整幅纹理并强制全帧；ArkTS 从 `renderStats()` 同步新的 `texWidth/texHeight`。Canvas 模式下界面丢弃旧 `PixelMap` 与在途渲染，按新尺寸重建帧缓冲并强制全帧。`generation` 变化（重连）同理。
- Canvas 路径（保留开关，默认关闭）：`USE_GL_RENDER = false` 恢复旧的 Canvas + 整屏 `PixelMap` 镜像 + 每帧 `drawImage` 管线。**已知 GPU 缓存问题**：该路径每帧让 RenderService 缓存一份纹理和一份 Vulkan buffer（1920×1200 时各约 8.79 MB），达到约 4 GB 应用 GPU 配额后进程被 SIGKILL，严重时会触发内核 OOM；这正是迁移到 GL 的原因。该路径只用于对比/回退，两条路径不得同时挂载。Canvas 细节：原生按会话把累计变化合并成包围盒，经 `takeFrame(sessionId, buffer, afterVersion, forceFull)` 在同一把锁里原子返回「矩形 + 像素」，像素格式 `BGRA_8888`、`stride = w * 4`；界面 `writePixels` 贴变化区到整屏镜像后再整幅 `drawImage`（分块重绘实测更差，已回退），同一时刻只允许一个渲染在途，旧代次帧丢弃且不推进版本。
- 像素字节序是 BGRA 而不是 RGBA，按 RGBA 解释会红蓝互换。

### 光标

- 光标形状按会话取：`copyCursor(sessionId, buffer)` 把该会话当前光标图像以 `RGBA_8888` 拷入 `buffer`；状态 JSON 的 `cursor.version` 不变就不重复取，版本递增时再取一次。
- 客户端声明支持本地光标（`supportsLocalCursor` / `supportsCursorPosition`），光标由客户端按物理指针位置绘制，移动鼠标不产生画面更新，也不需要网络往返。
- 位置输入驱动：`onMouse` / `onTouch` 更新 `viewPointerX/Y` 后立即按当前缩放与黑边偏移重算本地光标位置，不再等状态轮询；轮询只在光标形状或视图尺寸变化后作为兜底重算。重算先四舍五入再比较，位置没变不写 `@State`；指针落在黑边内或光标隐藏时不动。
- 服务端首次会下发 `0x0` 空光标（TigerVNC 的 `emptyCursor`），语义是「这次服务端自己把光标画进了画面」：客户端此时隐藏自己的光标图层；客户端发过指针事件后，服务端改发真实形状，客户端再按热点与视图缩放比绘制。

### 鼠标

- 指针事件按队列发送：界面只入队，由会话线程写 socket（会话线程可能正卡在阻塞读上，直接写会丢掉抬起事件）。
- 合并规则：只有「队尾也是指针移动、且掩码相同」时才用最新坐标覆盖队尾。掩码不带滚轮位（8/16）的移动都算移动，所以按住左键拖拽（掩码 `1`）时也合并；按下、抬起、滚轮和按键永远入队，掩码变化就是边界，边界事件的坐标与顺序不会被后续移动覆盖。队列超过 4096 时 `trimInputQueue` 只丢最旧的「非边界移动」，保留最新位置与所有按下/抬起/滚轮事件。
- 输入插队：每个 framebuffer update 的每个矩形解码后都会调用一次 `drainSessionInput`，大更新期间指针/键盘事件按矩形边界发出，不必等整段更新结束；发送只走输入方向、每条 RFB 消息整条写出，不打断协议解析。空闲时 socket `poll` 超时由 5 ms 降为 1 ms。
- 按键掩码：左键 `1`、中键 `2`、右键 `4`；滚轮用按钮 4/5，掩码 `8`/`16`，经 `onAxisEvent` + `getVerticalAxisValue()` 取值后按「按下 + 抬起」成对发送。

### 性能打点（perf）

- 原生每秒聚合一次，在 `sessionStatus` JSON 末尾新增 `perf` 对象（只追加、不改既有字段）：`windowMs`、`frames`（该秒提交的 framebuffer update 数）、`delivered`（该秒成功交付的帧数），以及 `decode` / `convert` / `pixWait` / `commit` / `takeFrame` 五组 `{n, mean, p50, max}`。耗时单位是微秒；`decode` 是解码 flush 到转换/拷贝前，`convert` 是把接收矩形转成 BGRA 镜像像素（格式可直接复用时是逐像素 4 字节拷贝并置 alpha=255，否则是 RGB→BGRA 转换），`pixWait` 是提交前等像素锁的时间，`commit` 是持锁写入整屏镜像并推进版本的时间，`takeFrame` 是每次取帧调用（含返回 `NONE` 的调用）。每组最多保留 512 个样本，不逐帧刷日志。
- 像素格式：`perf` 之后另有只追加的 `pf` 对象，报告 framebuffer 实际协商到的格式 `{bpp, depth, redMax, greenMax, blueMax, bigEndian, redShift, greenShift, blueShift}`（来自 `framebuffer->getPF()`；首个 framebuffer 建立前全为 0）。当其为 32bpp、小端、`redMax/greenMax/blueMax=255`、`redShift/greenShift/blueShift=16/8/0`（即内存里的 BGRX）时，原生直接把每行拷进 BGRA 镜像并跳过 `rgbFromBuffer` 与逐像素通道重排；**alpha 写 255，不依赖渲染端忽略 alpha**：服务端的 X 填充字节不是 alpha 值（Xvnc 实测为 0），即使 PixelMap 声明 `BGRA_8888` + `OPAQUE`，也不把「ArkUI/Canvas 会忽略 alpha」当作前提，拷贝时逐个像素 `| 0xFF000000`。其它格式仍走原转换路径，只把每帧新建的 `row`/`converted` 改为复用缓冲。
- ArkTS 侧用单调时钟测 `takeFrame` 同步段、`writePixels` await、`drawImage` 调用段与轮询间隔，并计数 `applying` 跳过次数和实际绘制帧数；每 2 秒用 `hilog.debug` 打一行 `TianguanPerf ...`，格式为 `poll/take/write/draw=均值/最大值`（毫秒），并附带 `cursor={blank,w,h,visible,left,top}`（服务端光标语义与本地光标图层是否可见）、`ptr={x,y}`（最近一次物理指针的窗口坐标）、`lastMeta={x,y,w,h,full}`（最近一次应用的更新矩形）与 `full=N/M`（本窗口整帧次数/应用帧数），用于区分「远端没发帧」「本地光标没画」这类问题。计时与这些字段不改变渲染行为（没有为测量新增 `await` 或同步点），也不新增 UI 元素。
- 日志级别（2026-10-25，2026-12-09 订正原生诊断行）：周期性汇总全部为 **debug**。`TianguanPoll`（ArkTS 轮询分段）、`TianguanRender`（原生每秒 fps/上传耗时及每 5 s 的 `session=...` 行）与 `TianguanClip` 的 2 s 汇总此前已降为 debug；本轮把 `TianguanPerf`（ArkTS 2 s 渲染分段）从 info、原生 `gfx` 的 5 s surface 统计与 `audio` 的 5 s 播放统计从 WARN 也降为 debug。稳态下按默认级别（`hilog -L I,W,E,F`）抓 12 秒为 0 行，正常使用不再周期性刷 info/warn。一次性诊断（如首帧 `TianguanDiag first-frame pf ...`、通道 attached、`gfx: first surface command`）仍是 info 级。原生 `TianguanDiag` 的三类信息行——first-frame 格式 / 首帧探测行、`sunshine: set host cursor hidden=…`、`session: audio muted=…`——2026-12-09 起由 W 降为 **info**（`emitDiagWarn` 改名 `emitDiagInfo`，host 分支打印 `I TianguanDiag`），默认全局级别 **W** 下不可见，需先 `hdc shell hilog -b I`（并按需调高 tag 级别）才能看到；取证脚本本就按 I 级采集。真正的错误 / 警告（其它原生文件的 `logWarn` / `diagWarn`）仍保持原级别可见，开窗日志的 W 级不再有 first-frame 诊断行。

### 键盘（2026-11-26：前台窗口拦截全部按键，转发发生在输入法之前）

- 键盘只有一条路径：页面根 Column 的 `onKeyPreIme`（`Remote.ets` 的 `handleKeyPreIme`）。`onKeyPreIme` 在输入法之前触发；会话处于**已连接**状态时，系统导航/电源键、设备控制键、以及映射不到 keysym 的键返回 `false`（交给系统，不 `stopPropagation`、不转发），其余每一个到达本页的按键都返回 `true`（并调用 `stopPropagation()`），声明本页已处理，因此本机不再执行任何默认动作（包括输入法组合，以及能到达应用层的系统快捷键），也不会再触发同组件的 `onKeyEvent`（唯一例外是页面根上的原始手柄探针 `onKeyEvent`：它只记录并消费手柄键——已识别手柄的任意键，或 2301–2315 / 10167 这类手柄专属键码——不转发键盘按键，不构成第二条键盘路径）。另有一个不转发到主机的按键：PC + Sunshine 下的 Ctrl+Alt+Shift+V 粘贴快捷键（V 的按下与其抬起被吞掉，先抬起已转发的修饰键再执行粘贴，见「PC 端「粘贴到远端」」；其它组合照旧转发）。**不要**再挂 `onKeyEvent` 或第二处键盘处理器：key 事件会冒泡，两条路径会把同一个键发两次、按下抬起顺序错乱（历史上出现过 Shift 组合错乱）。
- 未连接时（会话未解析、连接中、需要确认身份、失败、已断开等）`onKeyPreIme` 返回 `false`，保持原行为，本机输入法与系统按键照常工作。连接与否以状态轮询拿到的 `state=connected` 为准。
- 系统导航 / 电源键不拦截：`KEYCODE_BACK`、`KEYCODE_HOME`、`KEYCODE_POWER`、`KEYCODE_VIRTUAL_MULTITASK` 在 `handleKeyPreIme` 最前面直接返回 `false`，既不 `stopPropagation` 也不转发，也不在 keysym 表里。返回键仍走本页 `onBackPress` 结束会话，主页键、电源键、最近任务键仍由系统处理。
- 设备控制键不映射、不拦截：音量上/下/静音/麦克风静音、亮度加/减/循环/最小/最大/归零/切换、媒体播放/暂停/停止/上一曲/下一曲/快进/快退/弹出/关闭/录制/重复/播放/上一首/随机、音频与低音增强、键盘背光开关/加减、睡眠/唤醒/挂起/屏保/电源、相机等，与系统导航键一样在 `handleKeyPreIme` 最前面返回 `false`，让本机系统照常响应。理由：远端音频是在本机播放的（调本机音量才符合预期）、鸿蒙上这类系统默认响应实测无法可靠抑制、VNC 本身没有音频。浏览器 / 应用启动 / 编辑类按键不属于设备控制，仍照常转发。
- `keyCode` → X11 keysym 是一张模块级查表（`KEYCODE_KEYSYM`），不再用范围 `if`。覆盖：主键区字母/数字/标点（US 布局；`keyText` 对字母/数字返回的是 `"KEYCODE_A"` 这类常量名，不能当字符用）、Enter/退格/Delete/Tab/Esc、方向键/Home/End/PageUp/PageDown/Insert、Shift/Ctrl/Alt/Win（`Super_L`/`Super_R`）、CapsLock/NumLock/ScrollLock、Menu、PrintScreen（`KEYCODE_SYSRQ` → `XK_Print`）、Break、F1–F24、小键盘全部（KP_0–KP_9、KP_Divide/Multiply/Subtract/Add/Decimal/Separator/Enter/Equal 和左右括号；X11 没有单独的 KP_Comma，`KEYCODE_NUMPAD_COMMA` 用 `XK_KP_Separator`）、日/韩文输入模式键，以及浏览器 / 应用启动 / 编辑类按键（WWW/搜索/邮件/计算器、浏览器 Forward/Stop/Refresh/Favorites、Copy/Cut/Paste/Undo/Redo/Find/Help、Open/New/Save/Send/Reply、CD/Video 等）。设备控制键不在表里，见上一条。
- 映射不到的键保持本机行为：`handleKeyPreIme` 返回 `false`，不 `stopPropagation`、不转发，本机系统照常响应；同时记一条限频 `hilog.info`（含 keyCode）。这类键包括 `KEYCODE_FN`、`KEYCODE_FUNCTION` 等纯修饰/硬件键、TV/厂商键，以及只有新版 evdev keysym 的键。
- Shift 上档换算只作用于主键区可打印 ASCII：客户端维护 `shiftDown`，按下时把字符换成上档 keysym（`A`、`!`、`@` 等），并保证同一物理键的按下与抬起使用同一个 keysym；小键盘、导航键和功能键不参与 Shift 换算。
- CapsLock / NumLock 也在本机换算：VNC 把 keysym 当作最终字符，不会再用远端锁定状态变换。字母大小写按「Shift 按下 XOR CapsLock 开启」决定；非字母可打印字符仍只看 Shift。NumLock 关闭时小键盘 `KP_0`–`KP_9` 与 `KP_Decimal` 换算成导航含义（Insert / End / Down / PageDown / Left / Begin / Right / Home / Up / PageUp / Delete），NumLock 开启时保持数字；小键盘的加减乘除与回车不换算。锁定状态以本机镜像为准：CapsLock / NumLock 在一次物理按下的首个 Down 时翻转镜像（初值 false），换算只读镜像。镜像在页面首次使用前、以及每次窗口失焦（`WINDOW_INACTIVE`）或页面隐藏之后标记为待同步；下一个按键事件到达时，若 `KeyEvent.isCapsLockOn` / `isNumLockOn` 有定义，只用它把镜像初始化一次并清除待同步标记，之后仍靠本机翻转——这是因为这两个字段在运行时有定义但不一定随按键变化，不能逐事件采信。`releaseAllInputs()` 只清「仍按住」的边沿，不清镜像；CapsLock / NumLock 按键在 VNC 上照常转发；在 RDP 上两键都被原生静默忽略，远端锁定状态由页面绝对值同步（见下一条）。
- RDP 侧的锁定状态与小键盘：RDP 的 CapsLock / NumLock 状态由远端自己维护，连上时可能与本机相反。页面在本机镜像变化时调用 `syncRemoteLockState(sessionId, capsLock, numLock)`，把本机锁定状态作为**绝对值**推给远端（不依赖连上时远端的状态），并且 CapsLock / NumLock 键本身在 RDP 上不再转发（原生静默忽略）；这样「连上之前本机已开着 CapsLock」时远端也一致，之后每次本机翻转都会重新同步，不会出现两边各翻一次、一直相反。远端锁定指示跟随本机镜像。VNC 上 CapsLock / NumLock 键照常转发（keysym 即最终字符）。小键盘数字 `KP_0`–`KP_9` 与小数点改走主键盘数字/句点扫描码，因此页面判断 NumLock 开时一定出数字（不依赖远端 Windows 的 NumLock 状态），关时页面已换算成导航键。NumLock 关闭时的小键盘 5（Begin/Clear）在 RDP 上不发任何键（见「已知限制」），VNC 上照常发 Begin。
- `KeyType.CANCEL`（API 26）到达时按「所有已按下的键被取消」处理，走 `releaseAllInputs()`：本地状态清零，原生补发所有已记录按键的抬起。
- 可诊断性：`sendKey` 的返回值不是 `QUEUED` 时限频记一条 `hilog.warn`（含 keysym 与返回值）。
- **按键抬起修复（systemKeyCode 配对）**：原生输入队列原先用 `sendKeyPress(0, 0, keysym)` 登记按下，而 `CConnection::sendKeyRelease()` 按 **systemKeyCode** 查 `downKeys[]`，按下记在 `0`、抬起查 keysym 必然 miss，所有抬起被静默丢弃——字母按下即出字符看似正常，但 Ctrl/Shift/Alt 会永远停在按下状态。现在 `drainSessionInput()` 统一用 keysym 作 systemKeyCode 登记（`sendKeyPress(keysym, 0, keysym)`），`sendKeyRelease(keysym)` 与 `releaseSessionInput()` 都能命中同一键；`keyCode` 仍为 0，线上仍是标准 RFB KeyEvent 格式。host key-wire 断言（Shift+a 共 4 条事件、重复 release 无写入）与本地 Xvnc + xev 实测（按下后 300 ms 的 release 送达，修复前要等断连兜底才松键）均已通过；真机会话窗口内键盘输入也已验证。

### 已知限制

- 独立实例窗口中的键盘/鼠标已真机验证（见下节「验证边界」）；滚轮已在 PC 真机实测可用（见「验证边界」）。
- 中文输入：PC 上仍交给远端输入法（按键在输入法之前被本页拦截并转发，系统导航/电源键、设备控制键与映射不到的键除外，本机输入法不截获物理键盘）；手机 / 平板上可打开系统软键盘，把输入法上屏的整串文本经 `sendText` 发往远端（见「手机 / 平板软键盘与文本输入（2026-12-08）」）。RDP / Sunshine 的文本通路已由用户手动测试手机打字输入通过（2026-12-08，手动测试）；粘贴与部分快捷键组合仍未逐项验证。
- 音量 / 亮度 / 媒体播放 / 摄像头等设备控制键按设计保持本机行为、不转发到远端：远端音频在本机播放（VNC 没有音频），鸿蒙上这类系统默认响应无法可靠抑制；详见「键盘」。
- 系统级快捷键无法全部拦截：被系统在应用之前消费的键（例如部分 Win/Meta 组合、三指手势、电源/指纹等硬件键）到不了应用的 `onKeyPreIme`，本应用无法转发；能拦到哪些系统组合键以真机实测为准（未逐项验证）。系统返回/主页/电源/最近任务键与设备控制键按设计不拦截，保持本机行为（见「键盘」）。
- RDP 后端没有对应扫描码、会被原生丢弃并记日志的键（VNC 上仍可用）：小键盘左右括号、其余未在原生表里的 XF86 键（具体以原生表为准）。NumLock 关闭时的小键盘 5（`XK_Begin` / Clear）在 RDP 上**不发任何键**：没有扫描码能让 Windows 不依赖自身 NumLock 状态读成 Clear；VNC 上照常发 Begin，其余小键盘导航键在 RDP 上均有映射。CapsLock / NumLock 键本身在 RDP 上都被原生忽略，远端锁定状态由页面通过 `syncRemoteLockState` 以绝对值同步（不依赖连上时远端的状态）；VNC 上两键照常转发。RDP 可转发的系统类键为 Print、Pause/Break、KP_Equal、WWW、Search、Mail、Calculator、浏览器 Forward/Stop/Refresh/Favorites；音量/亮度/媒体播放等设备控制键已改为不转发，不在 RDP 讨论范围。
- RDP 锁定状态同步只包含 CapsLock 与 NumLock：ScrollLock 位固定为关闭，因此每次同步（进入会话后的首个按键、按 CapsLock / NumLock 时）都会把远端的 ScrollLock 置为关闭；ScrollLock 键本身仍照常转发，按一下可在下一次同步之前重新打开。VNC 不受影响。
- 本机 → 远端自动剪贴板需要 `READ_PASTEBOARD` 授权（ACL 已放行、声明已恢复，首次打开会话允许后可用；PC 端已端到端实测）。
- 窗口位置/尺寸不持久记忆：新建时按屏幕比例计算并居中（手机形态由系统整屏摆放、跳过这一步），之后用户手动移动或缩放不会被应用覆盖。
- PC 端缩放需触屏双指；鼠标不缩放（未实现 Ctrl+滚轮）。`onMouse` 路径仍即时响应、不做触摸的按下意图判定；触摸路径先判定意图（快速点击=左键、移动=拖拽、按住 550 ms=右键）再发按压。
- 悬浮气泡与径向菜单的 p4（2026-11-26）/ p5（2026-11-27 主列表）/ p6（2026-11-27 PC 最小化）真机验证对应的是**当时的按钮集**（p4 PC「最小化 / 全屏 / 断开」与手机「最小化 / 断开」、p5 手机「主列表 / 断开」、p6 PC「最小化 / 全屏 / 断开」；设备与数字见「验证边界」的「悬浮气泡与径向菜单（2026-11-26，p4 最终轮）」等条目），不能作为现行结构的证据。2026-11-29 起主环曾改为「最小化 / 全屏 / 设置 ▸ / 关闭」、「断开」改名「关闭」、光标开关收进「设置」二级并新增信息面板与手机横竖屏——该轮已在同日三轮真机复验中通过（见「验证边界」的「悬浮球径向菜单改版真机复验（2026-11-29）」）。2026-12-08 起主环再改为手机「键盘 / 设置 ▸」、平板「键盘 / 全屏 / 设置 ▸」、PC「全屏 / 设置 ▸」，删除「最小化 / 主列表 / 关闭」；2026-11-29 的验证数字对应旧按钮集与旧的 4 项大号主环，不能作为本轮结构的证据（见「验证边界」的「悬浮球主环改造与手机软键盘（2026-12-08）」）。已知边界：窗口最外侧若干像素是系统的窗口缩放边框，贴边气泡请从鼓出部分抓取（实测距窗口边 10 px 及以内侧可靠，7 px 处会被系统接管）；「鼠标按下发现上次抬起丢失」的兜底在本轮验证中 0 次触发、尚未实测；手机进程只输出 W 级日志，D / INFO 级「吞事件 / 远端指针」行未落盘，手机「点画面只收起菜单」以 dumpLayout、截图差分与窗口状态为证。旧横向操作栏的验证记录只适用于「当时的操作栏形态」（2026-11-26 版本：点击顶部中央把手展开，见「已真机验证」的「操作栏点击把手展开（2026-11-26）」），不能作为气泡形态的证据。历史记录中的行为（悬停把手变亮、移开约 1 秒收起、固定常驻、手机按钮为固定 / 最小化 / 断开等）均属于当时的操作栏形态，现已被气泡 + 径向菜单取代。
- RDP 服务端不支持动态分辨率时的自动回退分支未实测（本轮的 Windows 服务端支持动态分辨率，没有可复现「请求被忽略」的服务端）。
- 个别 ROM 若不投递 `windowStatusChange`，按系统方式退出全屏（Esc / 系统手势）后，径向菜单的「全屏 / 退出全屏」按钮文字可能滞后到下一次窗口事件。
- 手机上打开会话窗口时「调整位置 / 尺寸失败后放弃居中」的告警已处理（2026-12-08 起手机形态跳过居中，不再调 `resizeAsync` / `moveWindowToAsync`，日志只有 `remote ability 手机会话窗口由系统整屏摆放，跳过居中`；PC / 平板仍按屏幕比例居中）。同轮每窗一条的 `setWindowTitle` W（`This window state is abnormal.[window][setWindowTitle]`）也随手机跳过设置标题消失。
- 分辨率跟随会让远端分辨率随窗口变大，带宽与远端编码开销随之增加，因此 PC 上限为 1920×1200；手机 / 平板上限为长边 1920（短边不小于 480、保持屏幕比例）。
- 只给近似尺寸的服务端会得到近似值：页面按远端实际尺寸等比显示，只为与「上一次已请求的目标」及「远端当前尺寸（2 px 容差）」都不同的目标再次请求，不会为凑齐目标值反复发。
- 平板没有真机：手机 / 平板的重开路径走同一条非 2in1 代码，但只在手机（PLA-AL10）上验证过。
- 重开的失败分支（旧实例未退出、新实例启动失败、新窗口未出现）只有代码兜底与日志，未人为构造验证。
- 重开会重置双指缩放与平移（回到 contain fit），会话本身与剪贴板、信任状态不受影响。

## 远端分辨率跟随窗口（2026-11-25）

PC、手机与平板都可以让远端桌面跟随会话窗口大小改变分辨率，避免「大窗口看小桌面」靠放大补偿（手机 / 平板自 2026-11-26 起启用；此前只对 PC 启用）。

- **启用条件**：`deviceInfo.deviceType` 为 `2in1`（PC）、`phone` 或 `tablet`；其它类型不请求，保持远端原分辨率等比缩放。
- **目标尺寸**：画面区域（`XComponent` surface）的物理像素，四舍五入后向下取偶，按形态分两种规则：
  - PC（`2in1`）：按比例缩放到宽 ≤ 1920、高 ≤ 1200；目标低于 640×400 时不请求（窗口太小，改分辨率得不偿失）。
  - 手机 / 平板（`phone` / `tablet`）：按比例缩放到长边 ≤ 1920，保持屏幕比例，因此竖屏窗口得到竖屏远端分辨率；短边低于 480 时不请求。取偶后长边不会超过 1920。
- **触发时机**：窗口 / 画面区域尺寸真实变化（拖动窗口、最大化、全屏、手机 / 平板旋转屏幕都走这条路径）、稳定约 500 ms 后；连上（含重连后的新连接，见「重连（generation 变化）后重新评估」一条）并拿到首帧后一次。拖动或旋转过程中不请求，只在停稳后计时。
- **请求去重（实际规则，2026-11-27 订正）**：以下情况不会重复请求——① 目标与**上一次已发出的目标**相同（`resizeRequestedW/H`）；② 目标与**远端当前宽高**相差都不超过 2 px（远端已经是对的，不必再改）；③ 该目标尺寸在**本代次内已经失败过**（见「停用」一条）。除此之外会照常请求：例如把窗口拖回**此前成功过的另一个尺寸**时会再发一次（此时远端已是别的尺寸，且它不等于「上一次已请求的目标」）。服务端以最接近的、它支持的尺寸响应也算本次成功（不要求恰好等于目标值）；若请求在途时窗口又变了，结束后按最新目标再看一次。
- **重连（generation 变化）后重新评估，允许对同一目标再次请求（2026-11-27 修改并真机验证）**：一次重连是**新的一台远端桌面**。页面收到新的 `generation` 时清掉旧连接留下的「已请求目标」记录（`resizeRequestedW/H`、失败计数、在途状态与基线；在途请求属于已断开的连接，永远等不到结算，继续等只会记一次失败），并解除因超时 / 接口返回 `false` 造成的代次停用（服务端明确 `rejected` 的永久停用保留），然后在新代次的**首个呈现帧**后重新评估一次（页面生命周期里的「首帧后一次」只有一次，所以重连另起一次）。原因：重连后远端可能回到别的尺寸——实测 RDP 12 动态改分辨率（1620×1024）成功后约 0.25 s 服务端图形子系统报错并自动重连，重连后远端回到 1920×1200，旧记录里的 1620×1024 让窗口再也不敢请求，画面一直留边。同一次连接内的请求去重规则不变（目标等于上一次已发出的目标、或与远端当前宽高相差 2 px 内时不重复发；本代次内失败过的目标不重试）；多会话暂停规则不受影响。验证记录见「验证边界」（2026-11-27，p2、p3、p4）：p3 确认超时 5 秒与 generation 级停用生效，p4 确认按目标计数的失败规则生效（一次超时只记 `failures=1/3`、未停用）；未实测项见「验证边界」。
- **停用**：服务端明确拒绝（状态里的 `resizeSupport` 为 `rejected`）是**永久**停用——能力判定，重连也不会变。超时（约 5 秒内远端宽高仍无变化）或接口返回 `false` 只算**该目标尺寸**失败一次：该尺寸记入「失败目标」集合、本代次内不再重试，但把窗口拖到别的尺寸可以再试；**按不同目标累计 3 次**失败才停用**当前连接代次**（日志 `failures=N/3`，停用 `lifetime=generation`），重连（generation 变化）时解除并清零，新代次可重新按目标尝试；新代次再次累计 3 次才再停用（不无限重试）。停用期间画面继续按等比缩放显示；已有会话照常可用，不会因此断开。超时由 3 秒放宽到 5 秒：实测 RDP 服务端在动态改分辨率 / 重连后应用新尺寸可接近 3 秒（一次 request→settled 2.94 s，另一次恰在 3.000 s 被判「无响应」）。改成「按目标累计」的原因：p3 实测慢服务端上超时一次后，窗口再拖动也不再请求、画面一直留边，而重连不是随时会发生。日志：`remote resize attempt failed target=WxH reason=… failures=N/3` 与 `remote resize follow disabled … lifetime=permanent|generation`。2026-11-27 p4 部分实测：一次超时只记 `failures=1/3`、**未停用**；`failures=3/3` 后的代次停用与 `rejected` 的永久停用尚未实测，见「验证边界」。
- **同一 VNC 端点开两个及以上会话时暂停跟随（2026-11-27）**：VNC 桌面的分辨率是**全局唯一**的——尺寸属于 `host:port` 上的那台服务器，RFB 没有多客户端仲裁：后一个成功的请求直接覆盖前一个，服务器再把新尺寸广播给所有客户端。两个窗口各自按自己的大小请求，就会互相覆盖（谁最后动谁清晰，另一个变成缩放显示）。业界做法（AnyDesk / TeamViewer / noVNC / TurboVNC）是「多会话时远端分辨率固定、各窗口本地缩放」，TigerVNC 维护者也认为应由服务端仲裁；用户决定按客户端规则处理：**同一 VNC 端点在本机的会话数 ≥ 2 时，这些会话都不再发新的 `requestDesktopSize`**（首帧后那次、拖动 / 全屏 / 旋转后的那次都不发），画面按当前远端分辨率等比缩放；会话数降回 1 时，剩下的窗口按它**当前**画面区域立即评估一次并恢复跟随（目标与远端当前宽高差不超过 2 px 时不请求）。判定键是「协议为 VNC 且 host、port 相同」，与用户名无关，**跨连接条目也算**（「复制」出来的两条配置指向同一台服务器）；RDP 完全不受影响（同一账号的第二个会话已被禁止）。2026-11-27 已真机验证通过（PC SLM-W32 display 0，VNC 62 与 RDP 12，记录见「验证边界」）。
- **暂停 / 恢复的边界**：会话数取自会话注册表（连接列表、托盘共用的那一份，2 秒轮询；页面另加了注册表变化监听，没有新增高频轮询），`failed` / `disconnected` 的会话不计入（它们不占着远端桌面）。已经在途的请求**不撤回**（RFB 也无法撤回），只是不再发新的；首次请求与第二个窗口建立几乎同时发生时，以发请求那一刻读到的会话数为准，允许那一次请求已经发出。因被拒 / 超时 / 接口返回 `false` 而停用的窗口，会话数降回 1 时**不会**重新启用（停用与多会话规则无关：`rejected` 永久；超时 / 接口失败按不同目标累计 3 次才停用本代次，重连清零并解除）。这条规则管不了「别的设备或别的客户端同时在连同一台 VNC 服务器」：那种情况本机不会主动回抢——窗口尺寸不变就不会重发请求，只有用户再拖动 / 全屏这个窗口时才会抢回（覆盖对方的尺寸）。
- **原生接口**：`requestDesktopSize(sessionId, width, height)`，同步返回 `true`（已受理并交给会话线程发送）或 `false`（会话不存在、未连接或尺寸非法）。VNC 走 ExtendedDesktopSize（`writeSetDesktopSize`），RDP 走 DISPLAY_CONTROL（MS-RDPEDISP，disp 动态通道）；两者共用状态 JSON 的 `resizeSupport` 字段，取值 `unknown` / `ok` / `rejected`。只有 VNC 会给出 `rejected`；RDP 没有拒绝应答，请求被忽略时保持 `unknown`，由页面超时判定。契约见 [docs/napi-contract.md](../docs/napi-contract.md)。
- **构建要求**：RDP 的动态分辨率需要 FreeRDP 依赖编入 disp 通道。`scripts/build-rdp-deps.sh` 已改为打开该通道（`-DCHANNEL_DISP=ON`、client 侧 ON、server 侧 OFF），并在校验段断言 `libfreerdp-client3.a` 含 `disp_main.c.o` / `disp_common.c.o`、`config.h` 定义 `CHANNEL_DISP` 与 `CHANNEL_DISP_CLIENT` 且未打开 `CHANNEL_DISP_SERVER`，防止依赖重建时静默丢掉它。打包必须使用含该接口的原生库，即 `bash app/build.sh <libtianguan_diag.so 路径>`。
- **诊断**：hilog 关键字 `remote resize request`（形态 `form=pc|mobile`、本次画面区域物理像素 `area`、上一次请求时的画面区域物理像素 `prevArea`、发出的目标与请求前远端尺寸，旋转前后可直接对照）、`remote resize settled`（成功与前后尺寸）、`remote resize attempt failed`（超时 / 接口失败时的 `target=WxH`、`reason=` 与不同目标累计 `failures=N/3`）、`remote resize follow disabled`（停用原因与 `lifetime=permanent|generation`）、`remote resize follow paused`（`reason=multi-session count=N`，同一 VNC 端点会话数升到 ≥2）、`remote resize follow resumed`（降回 1 个会话）、`remote resize follow reset for reconnect`（generation 变化后清掉旧连接的已请求目标与失败计数）与 `remote resize follow re-enabled for reconnect`（重连解除代次停用）；另有 `remote fullscreen`、`remote bubble menu` 与 FreeRDP 的 `disp:` 通道日志。

## 验证边界（2026-11-27；p2–p6：分辨率跟随的重连 / 超时 / 多会话，手机主列表与 PC 最小化冒烟；2026-11-28 追加 Sunshine 零拷贝重开与后台暂停实测；2026-11-29 追加暂停/续播、挂起建源与 PC 拖窗重启最终验收，配对信任第一批（手机四场景与 PC 已配对直连 / 重连 / 最小化 / 60 秒稳定均已过），以及取消权限第二批（PC 首连直连 / 确认路径 / 重连，手机取消与接管，单会话守卫均已过）；2026-11-29 末追加悬浮球径向菜单改版（主环「设置 ▸ / 关闭」、设置二级、信息面板、手机横竖屏）——手机 PLA-AL10 的 VNC 62 与 Sunshine Win12 两轮、PC SLM-W32 的 VNC 62 与 Sunshine Win12 两轮均已通过，平板无设备；2026-12-08 追加悬浮球主环改造（删除最小化 / 主列表 / 关闭，手机「键盘 / 设置 ▸」、平板「键盘 / 全屏 / 设置 ▸」、PC「全屏 / 设置 ▸」）与手机软键盘 / 整串文本发送——手机 k1ph / k2ph / k3ph 轮已通过，PC k1pc 轮对应 `ime1` 包、最终包在 PC 上的回归由另一任务进行，平板无设备；同日追加手机沉浸式整屏（状态栏 / 导航条隐藏、VNC / RDP 画面铺满整屏）及随后的手机跳过开窗居中与跳过设置窗口标题，place2 / place3 包已过、PC 回归未做（已于 2026-12-09 验证通过，见本条末 PC 回归）；同日追加剪贴板授权门槛日志修正（cliplog 包：检查未完成改打 I、仅确认被拒才打 W，旧「未授权」W 与事实相反），PLA-AL10 已复验；2026-12-09 追加分屏 / 悬浮窗隐藏横竖屏（rotateblock 包）——整屏基线 VNC 62 与分屏 / 悬浮窗状态日志已取证，界面表现经用户手测确认正常，平板无设备；同日追加手机 Sunshine 首连按屏幕档位起流（`sunshine-launch` 包）——首连竖屏、横竖屏往返与 VNC 62 回归已取证，PC / 平板 Sunshine 首连（含修复后的自动重启一次）未验，平板无设备；同日追加提交前收尾包（`20261209`：Sunshine 跟随延迟参数生效、剪贴板权限重查、原生诊断行 W→I）——装机后用户于 2026-12-09 07:10–07:29 手测通过（10 次开窗：沉浸式整屏 / 开窗日志正常、first-frame 为 I 级、Sunshine 4 次首连都直接按会话窗方向起流、悬浮窗与分屏跟随、剪贴板无未授权告警；证据 `.work/fullscreen-verify/run-20261209-phone-final/user-test-hilog.txt`，不入库）；同日再追加手机会话窗固定方向（`rotatepin` 包：创建时固定方向、横竖屏按钮、进程内记住、重开沿用、Sunshine 首连按会话窗方向）——PLA-AL10 自动取证 7 项全过，物理转动手机不跟随已由用户手测确认正常（2026-12-09），平板无设备、PC 不受影响；同日 07:57–08:06 追加 PC 回归（`rotatepin` 包装机 1.1.0 / 110，VNC 62 / RDP 18 / Sunshine Win12 三窗都居中 1620×1080、全屏与退出全屏往返、Sunshine 首连自动重启一次后稳定、手机专用日志 0 条，见「已真机验证」的「PC 回归（2026-12-09，SLM-W32）」）；同日 08:46–09:08 追加本地光标仅 2in1 显示（`cursor2` 包）——手机 Sunshine 设置二级 4 项且无本地光标、PC 四条互锁保持，平板无设备；2026-12-10 追加 Sunshine 零拷贝显示滞后累积修复（PC 扩展屏 display 1：旧包 78 分钟长会话对照、修复前 14 分钟落后量 0→4 帧从不回落、修复后约 7 分钟与 30 分钟压测 307 个窗口平均落后 ≤0.17 ms，详见「已真机验证」的「Sunshine 零拷贝显示滞后累积修复（2026-12-10）」；实体鼠标全屏体感与 Buffer 回退路径未验）

设备为 SLM-W32（HarmonyOS 7.0.0.111 / API 26，调试签名，`192.168.50.180:43833`——该 PC 的 hdc 地址现为 `192.168.50.183:43833`，旧 .180 已失效，见「已知限制与排查提示」）与手机 PLA-AL10（`192.168.50.199:37193`，屏幕 1316×2832、density 3.5，即 376×809 vp）。以下按“真机验证过”和“未做/受限”分开，避免把构建通过当成功能通过。

2026-11-27 追加：手机 / 平板首按钮由「最小化」改为「主列表」（`startAbility` 拉起主列表、不 minimize、会话保持），手机 p5 已验证通过；PC 最小化回归已于同日 p6 通过（见「已真机验证」的「PC 悬浮气泡菜单冒烟」）；手机横竖屏 / 平板未测；其余 p4 结果不变。同日「远端分辨率跟随」另做了 p2–p4 复验：重连后重新评估（p2）、超时 5 秒与代次级停用（p3）、按目标计数的失败规则（p4），结果见「已真机验证」与「未做 / 受限」。

### 已真机验证

- **多实例窗口**：每会话独立 `RemoteAbility`（multiton）；同一会话再次「打开」一般只激活已有窗口，手机上窗口最小化过时改为重开实例并保留会话（见 2026-11-25 的「最小化与打开」记录）；关掉一个会话窗口只断该会话并 `terminateSelf()`，其它会话继续出帧。
- **新会话窗口居中/不超屏（2026-10-24）**：在 3000×2000 屏（窗口 `displayId=1`）上依次新建两个会话窗口，`getWindowProperties().windowRect` 与 WMS `getAllWindowLayoutInfo` 均记录为 `[690,460,1620,1080]`，水平/垂直严格居中（误差 0），尺寸在屏幕内、四周余量 690/690 与 460/460 px；第二窗口与第一窗口完全重叠（按需求先严格居中，不做层叠偏移）。
- **Dock 与系统窗口选择器**：Dock 始终只有一个「天关」图标；点击后弹出选择器，主窗口和每个会话各一张卡片，点卡片直接激活对应窗口（含最小化实例）。
- **托盘**：左键打开/激活主窗口；「打开 <会话>」能把会话窗口带到最前（含主窗口在前台的情况）；系统托盘的「退出」能完成会话回收并清理所有实例与窗口。
- **键鼠**：会话窗口内键盘输入可在远端 XFCE 终端执行（`echo` 等）；鼠标点击能获得焦点并把输入送到远端；按键抬起经 systemKeyCode 配对修复后不再卡住修饰键。
- **远端 → 本机剪贴板**：远端终端复制后本机剪贴板被写入（日志 `clipboard 远端->本地 同步 N 字节`，本机输入法出现 `local_data_notify`）。
- **GL 呈现与显存**：真实 62 会话连续 24 分钟以上、3 分钟采样内应用 GPU 24.4–33.5 MB 波动（增长恒为 3 MB，无随帧数线性增长），1 个 GPU context；`RENDER_MEMORY_OVER_ERROR`/`KillProcessByPid` 计数为 0，进程存活；受控 60 fps 内容下 fps 62.4–69.4、swapFail=0；颜色与 Canvas 对照最大差 0.7/255，contain 布局/黑边与 Canvas 对齐；两会话同时渲染正常。
- **无周期卡顿**：事件驱动改造完成后实测 `TianguanClip` 为 `mode=event`、`updateEvents` 递增，用户确认此前的周期性卡顿消失；当前版本在未授权时直接停用读取（`mode=off`，不注册监听），授权后的 `mode=event` 路径已在手机上走通（`TianguanClip perm=1`）。
- **手机形态（2026-10-25，PLA-AL10）**：VNC 连接、返回断开、窄屏/横屏布局与旋转均已在手机上验证：窄屏为 376×809 vp，旋转后屏幕 1316×2832 → 2832×1316；系统返回键与右边缘返回手势都能结束当前会话（到 62:5901 的连接由 ESTABLISHED 变 TIME_WAIT、卡片回「未连接」）；旋转后主界面自动切宽屏、远程画面按 contain 重铺无拉伸。该轮版本远程画面不叠加任何控件（2026-11-26 起画面里另有可拖动的悬浮气泡与径向菜单，见「全屏与悬浮气泡径向菜单（2026-11-26）」；当时的操作栏形态见该节的历史说明）；PC 仍用窗口标题栏关闭，无回归。
- **双指缩放与平移（2026-10-26，PLA-AL10 手机）**：捏合缩放实测 1.0→4.0 连续可用，围绕捏合中心、平移夹边界不出黑边；74 段双指手势区间内远端 press/release 为 0（捏合不再误点击），单指点击 press/release 各 26 次 1:1，三指手势 12 次前后 zoom/pan 完全一致（屏蔽生效、无漂移），双击与单指拖动正常。PC 端已装同版本包，鼠标单击回归见下一条。
- **PC 端鼠标单击回归（2026-10-26，SLM-W32）**：PC 已装与当前 HEAD 同版本的签名包（`.work/tianguan-signed/tianguan-0.0.1-debug-smoke-signed.hap`，sha256 `95e52459…`）；实测鼠标单击仍只生效一次（点任务栏时钟只弹出一次通知中心），窗口标题栏关闭仍断开会话。
- **输入模型（2026-10-26，PLA-AL10 手机 + SLM-W32 PC）**：单指点击每次恰好一次；长按 550 ms 弹出远端右键菜单（含 Paste）；PC 上鼠标单击不重复（同一次物理动作的合成触摸被全部丢弃），触摸点击/长按/多指手势与鼠标同时可用；3/4/5 指实测 zoom 恒定 1.000、零 press/release。PC 触摸单击/长按修复后的自动验证为每次恰好 1×move(0)+press(1)+release，longClick 551 ms → mask=4 且无左键。PC 双指外扩放大已由用户手动确认可用（此前一次日志里 zoom 一直是 1.000，是因为当时手指没有真正张开，不是功能缺陷），捏合缩放/平移与手机一致正常。
- **滚轮（2026-10-21，SLM-W32）**：会话窗口内滚轮可用，经 `onAxisEvent` 取垂直轴值、按 RFB 按钮 4 / 5 发送按下与释放；用户实测滚动正常。
- **手机端剪贴板「本机 → 远端」（PLA-AL10）**：手机没有物理键盘，软键盘也只发送文本与退格 / 删除 / 回车、不能发 Ctrl+V；长按画面弹出远端右键菜单后点「粘贴」，内容到达远端，端到端验证通过。
- **全屏、操作栏（当时的操作栏形态）与分辨率跟随（2026-11-25，PC 双屏）**：华为 MateBook Fold（机身折叠屏，半折状态可见 2472×1608）外接 3000×2000 显示器，双屏。全屏：两块屏进入 / 退出，窗口矩形等于所在屏矩形、逐边误差 0，标题栏 / Dock / 状态栏隐藏。操作栏（当时的操作栏形态：2026-11-25 版本，悬停热区唤出方式）：唤出、收起、固定、最小化、全屏 / 退出全屏、断开、光标隐藏均通过。分辨率跟随：VNC（TigerVNC / Xvnc 类服务端，XFCE 桌面）与 RDP（Windows）在两块屏上首帧、拖动后停住、最大化、全屏、退出全屏全部通过，请求值与按屏幕尺寸手算的预期逐项一致，分辨率变化后指针落点与键盘正常。
- **手机操作栏（2026-11-25，当时的操作栏形态，PLA-AL10）**：顶部把手、操作栏弹出 / 收起、固定、断开后回到主列表且卡片为「未连接」、触摸事件不穿透到远端、全程不发起分辨率请求、双指缩放正常，横竖屏均覆盖。证据目录：`.work/fullscreen-verify/`（不入库）。「全程不发起分辨率请求」是 2026-11-25 及之前版本的行为（当时手机 / 平板不跟随分辨率）；此后手机 / 平板也启用，见「远端分辨率跟随窗口（2026-11-25）」。
- **最小化与「打开」重开（2026-11-25，PLA-AL10）**：最小化 → 主列表「打开」重开成功，恢复后画面与触摸正常；按 Home 退到后台 → 「打开」同样恢复；最小化 → 系统多任务恢复 → 断开 → 回到主列表且卡片为「未连接」；当时手机操作栏按钮为固定 / 最小化 / 断开。证据目录：`.work/fix-minrestore/`（不入库）。
- **最小化回归（2026-11-25，PC）**：最小化 → 「打开」仍走 `restore()`、未触发重开，窗口保持原来的位置与大小；当时的操作栏四个按钮齐全，全屏 / 退出全屏正常。
- **操作栏点击把手展开（2026-11-26，当时的操作栏形态，PC SLM-W32 display 0 + 手机 PLA-AL10）**：进入会话不再自动展示操作栏；PC 顶边非中央位置点击到达远端（远端应用菜单正常打开）、鼠标沿顶边扫过不弹出；悬停把手只变亮变长、不展开；点击把手展开；移开约 1 秒收起、固定常驻；全屏进入 / 退出后不动鼠标，操作栏约 1 秒自动收起、把手重新出现（固定态保持常驻）；断开正常；当时手机上按钮为固定 / 最小化 / 断开，返回键断开正常。该形态已于同日被悬浮气泡 + 径向菜单取代；气泡形态已在 p4 最终轮通过（见下一条）。
- **悬浮气泡与径向菜单（2026-11-26，p4 最终轮，PC SLM-W32 display 0 + 手机 PLA-AL10）**：包 `.work/tianguan-signed/tianguan-1.0.0-debug-bubble4-signed.hap`（sha256 `042df380…`，原生库未变）。PC：四个图标的墨迹最大外接全部 21 px、中心与按钮圆心偏差 ≤1 px（「退出全屏」由上一版 18×18 扩到 21×21）；3 个循环 × 10 步混合压力序列中应到达远端的点击 27/27 次到达、应被吞掉的「点画面收起」3/3 次未发出远端指针（hilog 33 次鼠标按下：6 次 swallow=true 均无远端行，27 次 swallow=false 均恰有 report mask0 / mask1 / release 三行）；最小化 → 主列表「打开」第一次点击即恢复，专测 5/5 + 压力序列 3/3 = 8/8；悬停提示出现 / 消失（像素差分只改提示区）、菜单收起时键盘输入、断开均正常。手机：气泡距右 / 下边 84 px = 24 vp；p4 时首按钮为「最小化」（横线 48×6）、断开 50×50（绘图区均 56×56、中心偏差 0.5 px）；点画面收起、长按首按钮出现文字提示且松手不执行、轻点后退后台、主列表「打开」恢复后气泡位置保持、菜单展开时点远端 dock 图标只收起菜单、贴边吸附与拖出、断开均正常。**p4 时手机首按钮仍为「最小化」；2026-11-27 起改为「主列表」（`startAbility` 拉起主列表、不 minimize、会话保持），已由同日 p5 手机验证通过（见下一条）。** 证据目录：`.work/bubble-verify/`（索引 `p4-INDEX.md`，不入库）。**本条验证的是当时的按钮集（PC「最小化 / 全屏 / 断开」、手机「最小化 / 断开」），不是 2026-11-29 起的「最小化 / 全屏 / 设置 ▸ / 关闭」结构。**
- **手机「主列表」按钮（2026-11-27，p5，PLA-AL10 + VNC 62）**：包 `.work/tianguan-signed/tianguan-1.0.0-debug-mainlist-signed.hap`（sha256 `bf60d9b5…aec28`，原生库未变）。轻点气泡展开「主列表」「断开」两个按钮；主列表图标为三条不等长横线（墨迹 48×34 px、三横条 48/34/20 px，中心偏差 0.5 px），断开为红色。长按首按钮约 1 s 出现文字提示「主列表」，松手后窗口仍在、菜单仍开、无动作。轻点「主列表」：主列表窗口回前台并获得焦点，会话窗口留在后面（ZOrd=-1），**未经过桌面**（约 0.3 s 焦点已是主列表；系统生命周期日志约 110 ms 内 EntryAbility 进前台、RemoteAbility 转后台）；会话保持连接（卡片「已连接·1个」+「打开」）。主列表点「打开」走既有 reopen 路径（`tianguan1`→`tianguan2`），画面与触摸恢复；再次回主列表后从卡片「⋯ → 断开」正常、无残留。手机当前进程只输出 W 级日志，成功 info 行不可得；无「回到主列表失败」W 行；全部手机布局中「最小化」出现 0 次。证据目录 `.work/bubble-verify/`（索引 `p5-INDEX.md`，不入库）。PC 最小化回归已于同日 p6 通过（见下一条）；手机横竖屏 / 平板未测。**本条验证的是当时手机的两按钮「主列表 / 断开」，不是 2026-11-29 起的「主列表 / 设置 ▸ / 关闭」结构。**
- **PC 悬浮气泡菜单冒烟（2026-11-27，p6，SLM-W32 `192.168.50.180:43833` display 0 + VNC 62）**：包 `.work/tianguan-signed/tianguan-1.0.0-debug-mainlist-signed.hap`（sha256 `bf60d9b5…aec28`，对应 145a430，与手机 p5 同包）。轻点气泡展开三个按钮；真实鼠标（`uinput`）悬停逐一取到提示「最小化」「全屏」「断开」——首按钮确为最小化，图标墨迹 22×3 px（单条横线），质心与按钮中心偏差 <0.4 px。点击首按钮：会话窗 `tianguan1` ZOrd=-1、焦点落到主列表 `tianguan0`（不是其它应用），卡片仍「已连接·1个」+「打开」；主列表「打开」后同一 WinId、同矩形 `[426,264][1620,1080]` 原地恢复（未重开实例），画面与最小化前一致（画布差 1.03%，主要为远端时钟）。全屏 `[0,0,2472,1608]`、退出全屏回 `[426,264][1620,1080]`；断开后仅剩主窗口，卡片全部「未连接」。未测：RDP 会话上的气泡菜单、多会话并发、真实人手悬停 / 点击（全程 `uinput` / `uitest uiInput` 注入）；全屏态下第二个按钮的悬停提示未抓到（点击生效）。取证限制：本轮 PC hilog 抓不到任何天关进程日志行，结论依赖 WMS / dumpLayout / 像素测量。证据目录 `.work/bubble-verify/`（索引 `p6-INDEX.md`，不入库）。**本条验证的是当时 PC 的三按钮「最小化 / 全屏 / 断开」，不是 2026-11-29 起的「最小化 / 全屏 / 设置 ▸ / 关闭」结构。**
- **同一 VNC 端点多会话暂停分辨率跟随（2026-11-27，PC SLM-W32 display 0，VNC 62 与 RDP 12）**：单窗口照常跟随；对同一 VNC 连接开第二个会话后，两个窗口各一条 `remote resize follow paused reason=multi-session count=2`，第二个会话没有请求，远端尺寸不变，两窗口都按当前远端分辨率等比缩放显示；暂停期间拖动 / 还原窗口都没有 `remote resize request`；关闭第二个会话后剩下的窗口出现 `remote resize follow resumed count=1`，并按当时窗口请求一次（1424×1024）且 settled；用「复制」得到的副本（同 host:port、不同 connectionId）开第二个会话同样暂停；RDP 12 不受影响（不进入该规则）。证据目录 `.work/multisession-verify/`（不入库）。
- **重连后重新评估并允许同一目标再次请求（2026-11-27，p2，PC SLM-W32 display 0，RDP 12）**：RDP 12 动态改分辨率后约 0.25 s 出现服务端 `ERRINFO_GRAPHICS_SUBSYSTEM_FAILED` 并自动重连；重连后 hilog 出现 `remote resize follow reset for reconnect`，随后对同一目标（1620×1024）重新 `remote resize request` 并 settled，画面不再留边，主路径通过。4 次新建连接中 3 次自然触发了这种报错重连。同一轮还测到服务端应用新尺寸偏慢：一次 request→settled 2.94 s，另一次恰在 3.000 s 被判 `no-size-change-within-timeout` 并永久停用（本版据此把超时放宽到 5 秒、并把这类停用改为按连接代次）。证据目录 `.work/multisession-verify/`（p2-*，不入库）。
- **超时 5 秒与代次级停用的真机结果（2026-11-27，p3，PC SLM-W32 display 0，RDP 12 + VNC 62）**：RDP 12 五轮中 3 轮正常；1 轮重连后重新请求 5 秒无响应、1 轮连续快速改 8 次尺寸后最后一次 5.001 秒未结算，两次都正确记为 `lifetime=generation`、**0 次 permanent**；VNC 62 回归通过。p3 也暴露了新的问题：慢服务端上超时一次后，本代次内再拖窗口也不再请求、画面持续留边（重连不是随时会发生），本版据此把超时 / 接口失败改为「按不同目标累计 3 次才停用本代次」（此前是首次失败即停用）；该新规则已在 p4 部分实测（见下一条 p4 记录）。证据目录 `.work/multisession-verify/`（p3-*，不入库）。
- **按目标计数的失败规则（2026-11-27，p4，PC SLM-W32 display 0，RDP 12 + VNC 62）**：包 `.work/tianguan-signed/tianguan-1.0.0-debug-multisession-p4-signed.hap`。RDP 12 五轮 **5/5 正常**，最终远端 = 目标 1620×1024、无留边；其中 2 次服务端图形错误自然重连，重连后都重新请求并 settled（2.69 s、2.94 s）；`attempt failed` 0、`follow disabled` 0。新规则的实证：另一会话构造出一次超时 → `remote resize attempt failed target=1620x1024 reason=no-size-change-within-timeout failures=1/3`，**没有** follow disabled，窗口继续可用；但 1.75 秒后服务端自然重连，失败集合按设计清零，所以「同一连接内超时后拖到新尺寸再试」「失败尺寸不再重试」未能在同一代次内实测（之后 78 次改窗口未能再构造出超时）。全轮 request=128 / settled=127（唯一未结算即上述失败请求）。`failures=3/3` 后的代次停用与 `rejected` 的永久停用本轮未出现，未实测。VNC 62 回归通过（单窗口照常跟随；第二会话暂停；关闭后 resumed 并请求一次 settled）。证据目录 `.work/multisession-verify/`（p4-*，不入库）。
- **Sunshine 零拷贝页面重开（V-B1）修复（2026-11-28，手机 PLA-AL10）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-vb1fix7-signed.hap`（sha256 `821106c1…`）。「气泡 → 主列表 → 卡片打开」4 遍（含 10 秒 / 30 秒等待与快速打开）：均在 0.5–1.6 秒恢复画面、无需重连、会话保持 `connected`；重开期间没有第二次建源、也没有解码器重启（重开窗口内 `surface source created` 0 条）、没有错误码 103；3 次带 INFO 日志的重开都走 `detach surface: renderer stays alive headless` → `surface rebound`（0.15 / 0.62 / 0.52 秒），解码器未重启、输入照常转发。证据 `.work/vb1-accept/phone-INDEX.md`（同目录日志与截图，不入库）。
- **分辨率跟随 `/resume` 修复（2026-11-28，PC SLM-W32，Sunshine 主机）**：同包。全屏 / 退出全屏 / 拖窗三次分辨率重启均**首次** `/resume ok`（主机侧 9.9 / 10.0 / 8.9 秒），从 resize 请求到新流首帧 12.5 / 12.3 / 11.7 秒（此前约 20 秒），`falling back to cancel + launch` 与 `stage failed: RTSP handshake` 均为 0；最小化 →「打开」原地恢复（同 WinId、帧数接着涨，无 `surface lost` / `rebind`）；最小化状态下断开释放干净（`surface source released`、无 `release not acknowledged within 2s`、进程存活）；VNC 62 连断回归通过。证据 `.work/vb1-accept/pc-INDEX.md`（同目录日志与截图，不入库）。
- **手机后台限制实测（2026-11-28，PLA-AL10，同包）**：Home 退后台后系统日志 `ConstrainedNetwork AppStateChanged`（21:12:47）、约 3 秒后 `Freeze pid: 57350 success` / `FROZEN_AFTER_ENTER_BG`，约 8 秒后主机 Sunshine 日志 `CLIENT DISCONNECTED`（21:12:56）；客户端以错误码 103 结束（`phase connected -> reconnecting`）并自动重连；两次实测中第一次返回前台还连带一次 1260×2720 的分辨率重启（随后再次重连）。回前台系统日志有 `Thaw pid: 57350`。这就是新增暂停/续播的直接原因。证据 `.work/vb1-accept/phone-INDEX.md`（同目录日志，不入库）。
- **Sunshine 暂停/续播与挂起建源最终验收（2026-11-29，手机 PLA-AL10）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-vb1fix14-signed.hap`（sha256 `a391fa63…`）。重开回归（气泡→主列表→打开）：点击→`render resumed` 0.63 秒、画面 ≤1.9 秒恢复（`surface rebound`），无第二次建源、无错误码 103。Home→暂停：1.43 秒生效；回窗口→`/resume ok` 74 毫秒→新流 `surface mode (zero-copy)`；续播后 20–30 秒内 `resize request` 0 次（此前版本会在续播后误触发一次约 15 秒的分辨率重启，已修）。主列表→Home→回前台（停在主列表，会话页挂起）：自动续播、新流仍为零拷贝（两遍），`using buffer mode` / `surface source unavailable` 均 0；点「打开」≤1.9 秒出画面（`render resumed` 0.56 / 0.62 秒）。本次 3 次暂停/续播（P3 一次、P4 两遍）：错误码 103、`falling back to cancel + launch`、续播流程内 `stage failed: RTSP handshake`、`surface source unavailable`、崩溃关键字均为 0。较早一轮（`vb1fix12`，`.work/vb1-accept2/`）已验证页面销毁后按 Home 仍能暂停（1.06 秒），并做过两轮快速前后台切换（均正常、最终为活流）。证据 `.work/vb1-accept4/phone-INDEX.md`（同目录日志与截图，不入库）。
- **Sunshine PC 最终验收（2026-11-29，PC SLM-W32）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-vb1fix14-signed.hap`（sha256 `a391fa63…`）。拖窗触发分辨率跟随重启：`resize via /resume ok (attempt 1, 11122 ms)`，每次重启建源恰好 1 次，新流 `surface mode (zero-copy) 768×1024`，从 resize 请求到新流首帧 12.5 秒；重启流程内 `falling back to cancel + launch`、`stage failed: RTSP handshake`、`surface source create refused`、`window errors while holding a live source`、`EGL context lost` 均为 0。全屏 / 退出全屏本轮窗口在内屏（2472×1608），目标模式与当前同为 2400×1600，按设计未触发重启（重启代码路径与拖窗相同）。最小化 →「打开」同 WinId 原地恢复、帧数接着涨；最小化状态下断开 `surface source released`、无 `release not acknowledged`；VNC 62 连→最小化→打开→断开正常，无 surface lost / rebind。2in1 上 `pause requested` / `stream paused` / `resume requested` 全程 0 条（暂停/续播仅非 2in1，符合设计）；进程号不变、崩溃关键字 0。证据 `.work/vb1-accept2/pc-INDEX.md`（同目录日志与截图，不入库）。
- **Sunshine 配对信任第一批（2026-11-29，PLA-AL10 + PC SLM-W32，`b1auto2`）**：手机包 `.work/tianguan-signed/tianguan-1.1.0-debug-b1auto2-signed.hap`（sha256 `300e1b32…`）四个场景全过——① 首次配对：面板原因行「尚未配对」、配对码 9014，主机 PIN 页输入后五阶段通过并 `connected`；② 断开重连：11.4 秒直连，窗口内 `pairing code generated` 0 次；③ 主机侧真实更换服务端证书后点连接：`server certificate changed … automatic re-pairing`，自动删本地旧 pin、为该主机换新客户端身份，原因行「主机证书已变化，正在重新配对」、新码 9580，配对后 pin 更新为新指纹；④ 主机删除本设备后点连接：`server revoked … automatic recovery`、`dropped 1 local pin file(s)`，原因行「主机已移除本设备，正在重新配对」、码 5675，自动恢复并 `connected`。全程单会话、pid 未变、崩溃关键字 0；9014 / 9580 / 5675 在应用日志中均 0 次。PC 同包（MateBook Fold SLM-W32，13:06–13:10）已配对直连免配对（`certificate pinned` 0.32 秒命中旧 pin、无出码）、连接 11.3 秒（其中约 9.9 秒是主机拉起 Desktop）、断开后重连 11.2 秒仍免配对；最小化→打开 279 毫秒原地恢复（同窗口、同会话）；60 秒稳定 45.3 fps、`autoReconnects=0`；断开后 4.4 秒主机 `SUNSHINE_SERVER_FREE`；pid 未变、崩溃关键字 0。PC `b1final2` / `b1final3` 包升级后同样自动迁移、无需重新配对直接出流（`frames=704`、`autoReconnects=0`、pid 未变）。证据 `.work/b1-accept4/phone-INDEX.md` 与 `.work/b1-accept4/pc/pc-INDEX.md`（同目录日志与截图，不入库）。
- **Sunshine 取消权限与会话归属第二批（2026-11-29，PC SLM-W32 + 手机 PLA-AL10，`b2final2` / `b2final3`）**：PC `b2final2`（pid 26860）：主机 FREE 首连直连 10.9 秒、不弹确认卡；卡片「⋯」菜单无「新建会话」，复制副本后点「连接」不新开窗口、焦点切到现有串流窗口。`b2final3` 包 `.work/tianguan-signed/tianguan-1.1.0-debug-b2final3-signed.hap`（14:18 构建，两台 14:19 `install -r`；PC pid 34940、手机 pid 59003）：PC 主机 BUSY（残留会话不是本会话建立的）时确认卡片（「主机正在运行：Desktop」/「启动「Desktop」需要先结束主机上正在运行的应用。是否继续？」/「结束并启动」/「取消」）原文取证，点「结束并启动」1.26 秒 `connected`（`user confirmed` → `host session cancelled` → `launch`），断开 0.93 秒取消主机会话；全日志 `host session no longer ours` / `cancelling the host session anyway` / `request timed out` 均 0 次；FREE 重连直连 10.6–11.9 秒。手机：PC 串流在线时点「取消」0.71 秒 `confirm-required -> disconnected` + `errorCode=cancelled`、手机侧未发 `/cancel`，PC 帧持续增长（1854→2335、`autoReconnects=0`）；点「结束并启动」12.16 秒接管，PC 侧收到「主机结束了串流」（预期）；另有一次 30 秒无人操作，按「拒绝」收尾（`confirm-required timed out; not cancelling` → `cancelled`，未发 `/cancel`）。两台 pid 未变，`Fatal` / `SIGSEGV` / `cppcrash` / `jscrash` / `APP_FREEZE` / `Abort message` 均 0、faultlogger 无本应用条目；收尾主机为 `SUNSHINE_SERVER_FREE`。证据 `.work/b2-accept/pc2/pc-INDEX.md`、`.work/b2-accept/confirm/INDEX.md`（同目录日志与截图，不入库）。
- **悬浮球径向菜单改版真机复验（2026-11-29，手机 PLA-AL10 + PC SLM-W32；对应旧按钮集：PC「最小化 / 全屏 / 设置 ▸ / 关闭」、平板「主列表 / 全屏 / 设置 ▸ / 关闭」、手机「主列表 / 设置 ▸ / 关闭」，2026-12-08 起已改为「全屏 / 设置 ▸」等）**：手机 VNC 轮用 `settings3` 包（`.work/tianguan-signed/tianguan-1.1.0-debug-settings3-signed.hap`，sha256 `712d130c…`），其余三轮用 `settings4` 包（`.work/tianguan-signed/tianguan-1.1.0-debug-settings4-signed.hap`，1.1.0 / versionCode 110）。四轮合计把改版行为全部走完（末条为更早的 `settings3` 历史轮，作对照）：
  - **手机 PLA-AL10 + VNC 62**（21:02–21:25，6/6 通过，证据 `s4ph-INDEX.md`）：主环与二级都查不到任何天关自己的 Text 节点、长按也没有文字；主环 3 按钮 154 px = 44 vp、半径 266 px；二级 2 按钮夹角 90°；「横竖屏」**首次点击即旋转**（竖→横 ≤1.5 s、横→竖 ≤2 s）；信息面板 3 行（本地 1316×2598 像素、远程 972×1920，均为沉浸式整屏前的值；帧率 0，无码率 / 网速 / 延迟）；四角四边共 8 位置与横屏两角，两级按钮全部落在屏内（竖屏 8 位置最小圆心距 244.7 px，横屏两角 181.8 / 202.7 px）；主列表与关闭正常。
  - **手机 PLA-AL10 + Sunshine Win12**（21:58–22:19，7/7 通过，证据 `s5ph-INDEX.md`）：主环为大号 175 px = 50 vp、半径 392 px = 112 vp；二级 4 按钮、图标正确，无遮挡时（气泡移到屏幕正中）相邻角距 39.3°，贴边位自适应收窄到约 108° 属避让；开关切换后菜单不收、描边随状态刷新、远端关时本地自动亮；**信息面板 6 行会刷新**（帧率 19→22→23、延迟 11→7、码率 5.8→6.2 Mbps）；竖屏 8 位置 + 横屏 4 角两级按钮均无出屏、全局最小圆心距 175.86 px ≥ 175；横竖屏首次点击即转（0.87 s / 回 1.14 s）；关闭正常。
  - **PC SLM-W32 + VNC 62**（22:03–22:33，B1–B4 与 R1–R3 全部通过，证据 `s6pc-INDEX.md`）：主环 4 按钮 76 px = 50 vp、半径 170–171 px = 112 vp，无任何天关 Text 节点，真实鼠标悬停不出提示也不收起，「关闭」红底；设置二级 1 按钮（信息面板）；信息面板是单个 Text、3 行（本地 1620×1024 像素、远程 1620×1024、帧率 0，无码率 / 网速 / 延迟）；关闭后 WMS 仅剩主列表、62 卡「未连接」；**真实鼠标点「设置」3/3 次保持 ≥5 s 不收起**（hilog `action=settings` 与 `settings sub-fan opened buttons=1`，期间无 `closed reason=`）；悬停按钮 / 气泡 / 二级按钮后移开约 1.1 s 收起（`closed reason=pointer-left`）；面板区域内移动 / 点击 / 拖拽均穿透到远端（光标跟随、远端出现选择框）。
  - **PC SLM-W32 + Sunshine Win12**（22:48–23:09，S1–S5 全部通过，证据 `s7pc-INDEX.md`）：真实鼠标点「设置」打开 3 按钮二级（`arrow_up_left` / `mouse_fill` / `info_circle`，76×76 px ≈ 50 vp，无文字），指针静止后 +3.1～+7.4 s 五次 dump 始终 3 按钮、单轮保持 6.7–6.9 s 不收起，3/3 次（hilog `action=settings` 与 `settings sub-fan opened buttons=3`，期间无 `closed reason=`）；同一次二级内连点「本地光标」「远端光标」「信息面板」菜单每次保持 3 按钮、描边随状态刷新（亮 ≈ (89,146,223)、暗 ≈ (30,34,44)），「远端关时本地自动亮」复现且此时点本地不会关掉，恢复须先开远端再关本地、终态本地关 / 远端开且重连后仍持久；信息面板单个 Text 6 行（本地 1620×1024 像素、远程 2400×1600，加帧率 / 码率 / 网速 / 延迟），间隔 3 s 的 dump 里帧率 21↔22 变 3 次、码率与网速 1.5→1.6 Mbps、延迟 5→4 ms，另 24 次间隔约 1.1 s 的专项里延迟 1.2 s 内即变化，再点按钮面板消失；气泡拖到四角吸附后开二级，3 按钮全在画布内、两两圆心距最小 101.5 px（≥ 76），4/4 通；点「关闭」5 次会话均 `action=disconnect` → WMS 仅剩主列表、Win12 卡「未连接」。
  - **PC SLM-W32 + Sunshine Win12（更早一轮）**：`s3pc-INDEX.md` 的旧包 `settings3` 已通过主环 4 项与悬停、二级 3 按钮、开关保持展开与描边、四角四边两级不重叠 8/8（主环最小圆心距 76.4–76.6 px、二级 102.2–157.6 px）与关闭；当时失败的「真实鼠标点设置收起 / 面板不刷新 / 面板吞输入 / 移开不收起」已在 `settings4` 修复并在 PC + VNC 与上面这一轮 PC + Sunshine 复查通过。
- **悬浮球「音频」开关与扇面不重叠排布（2026-12-06，包 `audio2`，手机 PLA-AL10 + PC SLM-W32）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-audio2-signed.hap`（1.1.0 / 110，12:25 装两台；`audio2` 之前的 `audio1` 轮为修复前对照；证据 `.work/audio-toggle/verify/` 的 `a2ph-` / `a2pcs-` / `a2pcvnc-` 前缀与各自 INDEX，不入库）。手机 + Sunshine（二级 5 项）：5 个按钮全部渲染（新增的第 5 槽生效），图标依次 ↖ / 鼠标 / 声波扬声器 / ⓘ / 旋转矩形，音频键初始带品牌蓝描边；点一下变斜杠扬声器、描边消失、菜单保持展开，再点恢复；W 级日志 `session: audio muted=1 (protocol sunshine)` / `muted=0`；`audio1` 轮另验过竖屏静音后等 55 秒、收起再重开仍为静音，横屏下静音 / 恢复的状态也保持。排布：气泡在屏幕正中 199.3 px、默认右下贴边 182.6 px、竖屏四角 179.7 px（半径由 392 px 加到 510–533 px、张角收到 78–80°）、横屏贴边 180.9 px、横屏左上角 181.2 px（按钮直径 175 px），全部在画面内、无重叠；修复前（`audio1`）四角圆心距只有 131.8–132.4 px、重叠约 43 px，横屏贴边 148.9 px。PC（display 1，密度≈1.30，按钮 65 px）+ Sunshine（二级 4 项）：4 键依次 ↖ / 鼠标 / 声波扬声器 / ⓘ，音频键蓝描边；中央圆心距 96.9 px、四角 69.4–70.0 px（半径由 145 加到约 156 px、张角约 78°）；静音切换（蓝像素 560→0→560）、21 秒后重开仍为静音、光标 / 信息面板 / 全屏回归均通过。PC + VNC 62：设置二级仍恰 1 项（信息面板），不出现音频键；主环四角圆心距 69.4–70.0 px（修复前右下角 64.6 px < 65 px 临界相切）。**未实测**：①静音后本机是否真的不出声 / 恢复后出声没有自动化实测——验证时 Win12 停在锁屏、全程 `audio packets=0`，音频通路未被触发（`sunshine audio: muted by user` 那行也因此没有出现），留给用户自测——**2026-12-06 用户手动验证：静音功能正常**（设备与协议未记录）；②RDP（PC + 卡片 12）只验到一半即按要求停止：二级 2 项（声波扬声器带蓝描边 + ⓘ，无叉），远端出声后 `rdpsnd format selected: 44100Hz 2ch 16bit … DSP decode`、`audio: renderer started 44100Hz 2ch S16LE`；点静音后 `session: audio muted=1 (protocol rdp)` 与 22 ms 后的 `rdp audio: muted by user`，系统渲染器日志 `ReportWriteMuteEvent … MutePlaying for 30000 ms`（写回调在补静音）；恢复出声与 `bytes played` 统计行（本轮未出现）未验证，证据 `a2pcrdp-` 前缀；③平板无设备、未验证；④手机上旋转会触发「跟随窗口分辨率」的 resize 重连（约 9–10 秒），属既有行为、非本次引入；⑤按连接持久化（2026-12-08 起，包 persist1）：两个开关写入连接记录、重开该连接后静音与信息面板回填，已由用户手动验证正常（设备与协议未记录）。

- **悬浮球主环改造与手机软键盘（2026-12-08，手机 PLA-AL10 + PC SLM-W32）**：手机轮包 `tianguan-1.1.0-debug-ime1`（k1ph）与 `ime2`–`ime4`（k2ph）、`ime5`–`ime7`（k3ph，最终代码 `ime7`）；PC 轮包 `ime1`（k1pc）。手机 PLA-AL10（`192.168.50.199:37193`，API 26，竖屏 1316×2832 px / 密度 3.5）+ VNC 62（远程 972×1920；该轮为沉浸式整屏改造前，整屏后同机为 892×1920）：主环恰 2 个按钮（键盘在扇形 −端、设置在 +端），直径 44 vp、半径 76 vp；设置二级 2 项（信息面板 / 横竖屏）；k1ph 还验证了返回键两级（第一次收键盘且会话保持，第二次断开并回到天关主列表）与键盘打开时点画面键盘保持。k2ph：键盘弹出高度 1099 px、按键区顶边屏幕 y=1733，键盘开 / 关时远端画面像素零差别、`remote_area` 无 `onAreaChange`、远端分辨率不变；九宫格候选上屏「你」经 `insertText` 1 字符到 `sendText` 返回 `QUEUED`；退格（`deleteLeft`）与完成（`sendFunctionKey`）回调到达。k3ph：键盘打开、无点击时 shift=0，气泡 [1078,1572][1232,1726]（底边在键盘顶边之上），菜单两按钮均在键盘上方，「键盘」按钮品牌蓝描边 3464 px、设置 0；收起后气泡回 [1078,2496][1232,2650]；点下方（屏幕 (600,2200)，本地 y=2064）再开键盘整体上移 691 px（截图互相关实测一致），平移后点击落点偏差 (−1,+4) px；点上方（本地 y=564）不上移；横屏 2832×1316 键盘高 777 px、顶边本地 539 px、shift=0，气泡与菜单在键盘上方；最终包 `ime7` 复测 V1 / V2 通过。PC SLM-W32（`192.168.50.183:43833`，2in1，显示 0）+ VNC 61（包 `ime1`）：主环恰「全屏 / 设置 ▸」2 个按钮、无键盘入口，直径 67 px ≈ 44 vp、半径 75.8 / 76.2 vp；设置二级 1 项（信息面板）；全屏往返后仍 2 个按钮；标题栏 × 断开、标题栏最小化后会话保持且主列表「打开」恢复；物理按键仍经 `onKeyPreIme` 转发。**最终包在 PC 上的回归由另一任务进行**（PC 回归已于 2026-12-09 用 `rotatepin` 包在 SLM-W32 完成，见「PC 回归（2026-12-09，SLM-W32）」）。2026-12-08 用户在手机上手动测试三协议（VNC / RDP / Sunshine）打字输入通过（手动测试，未记录主机、远端应用与输入内容）。未验证：横屏下的上移、平板、软键盘打开时外接物理键盘、各输入法差异、多任务卡片切换窗口；PC 轮 RDP / Sunshine 的二级项数未在运行态核对（RDP 目标有活动会话、未授权顶掉，Sunshine 主机拒绝）。证据索引 `.work/bubble-verify/k1ph-INDEX.md` / `k1pc-INDEX.md` / `k2ph-INDEX.md` / `k3ph-INDEX.md`（不入库）。

- **手机沉浸式整屏（2026-12-08，手机 PLA-AL10）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-immersive-signed.hap`（1.1.0 / versionCode 110，sha256 `853a7e74…`，已 `install -r` 覆盖装机）；设备 PLA-AL10（`192.168.50.199:37193`，OpenHarmony 7.0.0.111 / API 26）。修复前（证据目录 `.work/fullscreen-verify/run-20261208-phone-immersive/`）：竖屏 1316×2832 画面 [0,137]-[1316,2734]（顶部状态栏 137 px + 底部手势导航条 98 px）、远端 972×1920；横屏 2832×1316 画面 [0,0]-[2832,1218]（底部导航条 98 px）、远端 1920×826。修复后竖屏：display 1316×2832，会话窗 rect [0,0,1316,2832]，`remote_area` / XComponent [0,0]-[1316,2832]，状态栏窗口 ZOrd -1，避让区 type4 [0 0 0 0]，远端 892×1920（信息面板 本地 1316×2832 / 远程 892×1920），理论黑边 0 px；横屏（设置 ▸ 横竖屏切换）：2832×1316，XComponent [0,0]-[2832,1316]，远端 1920×892，黑边 0 px，画面布局覆盖整屏（含左侧挖孔区域 [37,512,83,292] 之下，截图无法体现物理挖孔）。RDP（卡片「18 RDP 192.168.50.18:3389」）：竖屏 892×1920（remoteBefore 1920×1200）、横屏 1920×892，XComponent 整屏。回归通过：切回竖屏后仍整屏并 settled after=892x1920；悬浮球可展开径向菜单（球 154×154，距右 / 下边各 84 px）；软键盘弹出时画面区按既有逻辑处理、收起后复原；Home 后从主列表「打开」重开的会话窗仍整屏；返回键结束会话后主列表状态栏恢复可见（ZOrd 2202）、无残留会话窗；hilog 无「整屏布局失败 / 隐藏系统栏失败」；当时每窗仍有 1 条 W「设置窗口标题失败」、开窗时 3 次「remote window 调整位置/尺寸失败 … resizeWindowAsync」+「放弃居中，保留系统默认摆放」，这两处已由同轮后续的 place2 / place3 包处理（见下）。证据目录 `.work/fullscreen-verify/run-20261208-phone-immersive-after/`（不入库）。同轮后续补上手机跳过居中摆放与编译告警抑制，包 `.work/tianguan-signed/tianguan-1.1.0-debug-immersive-place2-signed.hap`（1.1.0 / versionCode 110，sha256 `76d34492…`，16,541,906 B，签名模板同前、`verify-app` 通过）：8 步全过（竖屏首开 VNC 62、会话内横竖屏往返、Home 后从主列表「打开」重开、RDP 18，共三次开窗）；hilog「跳过居中」3 条、「按整屏布局并隐藏」3 条，「调整位置/尺寸失败」「放弃居中」「placement target」「rect before placement」「整屏布局失败」「隐藏系统栏失败」均 0；竖屏窗 [0,0,1316,2832]、XComponent [0,0][1316,2832]、状态栏 ZOrd -1、远端 892×1920，横屏 1920×892，重开窗与 RDP（1920×1200 → 892×1920）同样整屏；返回键后主列表状态栏 ZOrd 2202 可见、无残留会话窗。当时每窗仍有 1 条 W「设置窗口标题失败」。证据目录 `.work/fullscreen-verify/run-20261208-phone-immersive-place2/`（不入库）。再加手机跳过设置窗口标题，包 `.work/tianguan-signed/tianguan-1.1.0-debug-immersive-place3-signed.hap`（sha256 `1678ecee…`，16,541,750 B；该轮装机包）安装后快验全过：VNC 62 竖屏开窗，TianguanDiag 共 23 条 = 21 I / 2 W / 0 E；「跳过设置窗口标题」1、「设置窗口标题失败」0、「跳过居中」1、「按整屏布局并隐藏」1、居中失败类全 0；剩余 2 条 W 与开窗无关（1 条剪贴板 `READ_PASTEBOARD` 未授权提示、1 条 first-frame 诊断信息（该轮诊断行为 W 级；2026-12-09 起改 I 级、默认级别下不可见，见「日志级别」）；该剪贴板 W 是日志缺陷、并非真的未授权，已由同轮后续的 cliplog 包修正，见「手机剪贴板授权门槛日志修正（2026-12-08）」）；会话窗 [0,0,1316,2832]、`remote_area` / XComponent 整屏、状态栏 ZOrd -1、远端 892×1920；返回键后只剩 `tianguan0`、状态栏 ZOrd 2202 可见。证据目录 `.work/fullscreen-verify/run-20261208-phone-immersive-place3/`（不入库）。未验证 / 边界：平板无真机（代码按 phone 门控，平板行为未变）；Sunshine 协议在手机上未单独测（分辨率为固定列表，画面按 contain 等比缩放可能留黑边，属预期；该边界已于 2026-12-09 由「手机 Sunshine 首连按屏幕档位起流」验证，见本节该条）；从屏幕底边上滑是系统 home 手势（预期）；PC 回归未做——PC 设备已关机，PC 路径代码未变（`if` / `else` 的 `else` 分支与原代码相同），但 place2 / place3 包未在 PC 上装机，PC 上仍是之前的包（已于 2026-12-09 验证通过：PC SLM-W32 用 `rotatepin` 包回归，三窗居中 1620×1080 / 全屏往返 / Sunshine 首连自动重启一次后稳定，见本节「PC 回归（2026-12-09，SLM-W32）」）。

- **手机剪贴板授权门槛日志修正（2026-12-08，手机 PLA-AL10）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-cliplog-signed.hap`（1.1.0 / versionCode 110，sha256 `5a97eae8…`，16,541,311 B，`verify-app` 通过、profile 与 p7b 一致；该轮装机包）；设备 PLA-AL10（`192.168.50.199:37193`，OpenHarmony 7.0.0.111 / API 26）。真机验证（2026-12-08 23:27，VNC 62 竖屏开窗；证据目录 `.work/fullscreen-verify/run-20261208-phone-cliplog/`，不入库）：TianguanDiag 23 条 = 22 I / 1 W / 0 E；「gate=watch：READ_PASTEBOARD 授权检查尚未完成，暂不启动本机剪贴板监听（检查完成后自动启动）」1 条 I（23:28:16.532）→「TianguanClip perm=1 READ_PASTEBOARD 已授权（checkAccessToken=GRANTED，不弹窗）」1 条 I（23:28:16.540）→「clipboard 事件驱动模式：on(update) 已注册」1 条 I（23:28:16.542）；「未授权 READ_PASTEBOARD」W 0 条（全日志任意 tag 亦 0）；该轮唯一 1 条 W 是 first-frame 首帧诊断（rect=0,0,892,1920；该轮诊断行为 W 级，2026-12-09 起改 I 级、默认级别下不可见，见「日志级别」）。同轮回归：「跳过居中」「跳过设置窗口标题」「按整屏布局并隐藏」各 1、含「失败」的 TianguanDiag 行 0；沉浸式照旧（会话窗 [0,0,1316,2832]、`remote_area` / XComponent 整屏、状态栏 ZOrd -1、远端 892×1920）；返回键后只剩 `tianguan0`、状态栏 ZOrd 2202 可见。系统侧授权核查（同晚，`atm dump -t --token-info -b cn.alfadb.tianguan`）：token 537500405 的 `ohos.permission.READ_PASTEBOARD` `grantStatus 0`（PERMISSION_GRANTED）、`grantFlag 2`、`isPermDialogForbidden false`；多轮覆盖安装前后 `accessTokenId`（537500405）与 `appIdentifier`（6917619580356590192）都没变，从未弹过授权框；`hidumper -s PrivacyManagerService -a '-t 537500405'` 显示 READ_PASTEBOARD 成功使用 46 次、最近一次 23:15:41；签名 profile 的 `acls.allowed-acls` 为 `["ohos.permission.READ_PASTEBOARD"]`、`module.json5` 的声明在。这组核查说明旧包那条 W 与事实相反；本轮只改日志，授权检查与申请行为未变。

- **手机分屏 / 悬浮窗隐藏横竖屏（2026-12-09，手机 PLA-AL10）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-rotateblock-signed.hap`（1.1.0 / versionCode 110，sha256 `bd69aec7…`，16,547,478 B，`verify-app` 通过；2026-12-08 23:56 已覆盖安装，该轮装机包）；设备 PLA-AL10（`192.168.50.199:37193`，OpenHarmony 7.0.0.111 / API 26）。整屏竖屏 VNC 62（`192.168.50.62:5901`）基线（证据目录 `.work/fullscreen-verify/run-20261208-phone-rotateblock/`，不入库）：`remote window status initial=1(FULL_SCREEN) rotationBlocked=false`，会话窗 [0,0,1316,2832]，悬浮球 → 设置 ▸ 二级 2 项（信息面板、横竖屏）；点「横竖屏」rotation 0→270，再点回 0。用户手测（2026-12-09 00:06–00:09，日志留痕）：`change=4(FLOATING) rotationBlocked=true`；`initial=5(SPLIT_SCREEN) rotationBlocked=true` ×3（分屏态下新建的会话窗首读即为 `SPLIT_SCREEN`，验证了初值读取路径）——该机整屏 `FULL_SCREEN`(1)、悬浮窗 `FLOATING`(4)、分屏 `SPLIT_SCREEN`(5)。界面表现已由用户手测确认正常（2026-12-09）：分屏与悬浮窗下悬浮球 → 设置二级只剩信息面板（「横竖屏」消失），切回整屏后「横竖屏」恢复、功能正常；`dumpLayout` 里二级按钮节点 text/key/id 全空，自动化只能按「二级可点节点数」或截图判定。构建：ArkTS:WARN 仍 50 条（`Remote.ets` 两条 `'key'` 提示仅行号平移 +93），宿主单测 `node app/tests/arkts/connection_codec.test.mjs` 62/62。未验证 / 边界：平板无真机；PC 不受影响（`phoneUi` 门控）；`MINIMIZE` / `UNDEFINED` 不改变判定。

- **手机 Sunshine 首连按屏幕档位起流（2026-12-09，手机 PLA-AL10）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-sunshine-launch-signed.hap`（1.1.0 / versionCode 110，sha256 `5a1e7bc4…`，16,546,685 B，`verify-app` 通过；2026-12-09 00:44 已覆盖安装，该轮装机包）；设备 PLA-AL10（`192.168.50.199:37193`，OpenHarmony 7.0.0.111 / API 26）。修复前对照（证据目录 `.work/fullscreen-verify/run-20261209-phone-sunshine-res/`，不入库）：首连 `sunshine stream start: 2560x1440`（连接配置的「高清」预设档），116 秒内 `resize request` 0 次；竖屏 1316×2832 上等比 contain 后上下各 1046 px 黑边，点「横竖屏」后才请求 2560×1080（重启约 8.5 s）、切回竖屏 1260×2720。本轮（证据目录 `.work/fullscreen-verify/run-20261209-phone-sunshine-launch/`，不入库）：竖屏首连日志「sunshine 手机首连按屏幕档位起流 1260x2720（display 1316x2832 rotation 0，预设 2560x1440）」→ `sunshine stream start: 1260x2720 @ 60 fps, 40000 kbps, resume=0`（预设码率）→ `connecting -> connected`；连接后 90 秒内 `resize request` 0 次、「正在按窗口调整分辨率…」0 次，画面 [0,0][1316,2832]、黑边左 2 / 右 2 px。旋转横屏：`resize request` target=2560x1080 恰 1 次（scaled bitrate 24000 kbps），`/resume` 8746 ms、首帧约 13.2 s，黑边上 60 / 下 61 px；切回竖屏：1260×2720 恰 1 次（28000 kbps）、8567 ms、首帧约 12.6 s。VNC 62 回归：`first-frame rect=0,0,892,1920`，`resize request` / `resize settled` 各 0 次。构建：ArkTS:WARN 仍 50 条（`file:line` 集合一致），宿主单测 62/62。同轮前一个包 `.work/tianguan-signed/tianguan-1.1.0-debug-sunshine-res-signed.hap`（sha256 `c8d605c1…`，16,539,558 B；修复首连后求值被吞，所有设备生效）未单独装机验证，已被本包取代。未验证 / 边界：PC 首连已于 2026-12-09 验证通过（连上后 1 次 `sunshine resize request` + 1 次重启到 1680×1050 后稳定，见「已真机验证」的「PC 回归（2026-12-09，SLM-W32）」）；平板 Sunshine 首连未验证，平板无真机；横屏下设置二级的按钮位置不是竖屏的简单转置（横屏「横竖屏」在 (2732,767)，(2283,1216) 是键盘 / 远端光标），自动化点击前须按截图核对。该轮日志为当时的「按屏幕档位起流」文案；2026-12-09 同日改为优先用记住的会话窗方向，见「已真机验证」的「手机会话窗固定方向（2026-12-09）」。

- **提交前收尾包 20261209（2026-12-09，用户手测通过，手机 PLA-AL10）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-20261209-signed.hap`（1.1.0 / versionCode 110，sha256 `a657e9f9…`，16,545,794 B，`verify-app` 通过、profile 与 p7b 一致；包内 `libs/arm64-v8a/libtianguan_diag.so` 为新编库 strip 后 `c3e1b447…`）。本包相对上一个已验证包 `sunshine-launch`（sha256 `5a1e7bc4…`）只多三处修正：① `scheduleSunshineResizeFollow(delayMs)` 的 `setTimeout` 改用传入值（默认仍 700 ms；节流分支传「距 2 s 窗口剩余」、宽限分支传「宽限剩余 + 50 ms」，调用方未改，旋转触发的跟随仍是默认 700 ms）；② 剪贴板读取权限在每次打开会话时做一次「只查不弹框」的重查（撤销 / 补授无需重启，日志原文见「自动剪贴板」）；③ 原生 `emitDiagWarn` 改名 `emitDiagInfo`，first-frame / 光标 / 静音三类诊断行由 W 降为 I（默认级别下不可见，见「日志级别」）。构建：原生库已重编（`cmake --build .work/hap-native-ohos --target tianguan_diag` exit 0，仅既有 1 条 `--gcc-toolchain` 告警），`bash scripts/test.sh` ALL PASS（ctest view_geometry + ArkTS connection_codec 62/62）；ArkTS:WARN 仍 50 条（仅行号平移），无 error。2026-12-09 01:10:45 已 `install -r` 到手机 PLA-AL10（该轮装机包，已被同日 `rotatepin` 包取代，见下一条）。装机后设备锁屏（6 位密码），01:10 的冒烟未做；**用户手测通过（2026-12-09 07:10–07:29，PLA-AL10，10 次开窗）**：沉浸式整屏与开窗日志正常、first-frame 等诊断行为 I 级（默认级别下不可见）、Sunshine 4 次首连都直接按屏幕当前方向起流（3 次竖屏 1260×2720、1 次横屏 2560×1080，首连均无 resize）、悬浮窗（`FLOATING`）与分屏（`SPLIT_SCREEN`）状态下窗口行为跟随、剪贴板无未授权告警；全日志崩溃关键字 0。附带观察：10 次开窗里 `tianguan7` 那次（07:18:59）报 E「remote ability 无法登记窗口身份」与「remote 页面无法确定会话归属，已禁用输入」，约 1 秒后由用户关闭，其余 9 次正常；该现象本轮未查：原因未查，待复现。证据目录 `.work/fullscreen-verify/run-20261209-phone-final/`（安装与锁屏记录 + 用户手测 `user-test-hilog.txt`，不入库）。

- **手机会话窗固定方向（2026-12-09，手机 PLA-AL10）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-rotatepin-signed.hap`（1.1.0 / versionCode 110，sha256 `e304542e…`，16,544,010 B，`verify-app` 通过、包内 profile 与 p7b 一致；`bash app/build.sh .work/hap-native-ohos/libtianguan_diag.so`，ArkTS:WARN 仍 50 条（仅行号平移）、宿主单测 62/62；包内原生库与上一包逐字节相同）。2026-12-09 07:38 已 `install -r` 到手机 PLA-AL10（updateTime `1796749845785`→`1796773355579`），**这是该轮装机包（已被同日 `cursor2` 包取代，见下两条）**；证据目录 `.work/fullscreen-verify/run-20261209-phone-rotatepin/`（不入库），07:38–07:49 自动取证 7 项全过：① 安装后无残留会话窗；② 竖屏首开 VNC 62 日志「remote ability 手机会话窗口竖屏（按当前屏幕方向）」、rotation 0、会话窗 [0,0,1316,2832]、远端 892×1920；③ 点「横竖屏」rotation 0→270，会话窗 [0,0,2832,1316]、远端 1920×892；④ Home 后从卡片「打开」重开，新窗仍横屏 [0,0,2832,1316]、rotation 270、远端 1920×892，日志「手机会话窗口横屏（按记住的方向）」；⑤ 返回键结束后再开 62 仍横屏（按记住的方向），再点「横竖屏」切回竖屏 rotation 270→0、[0,0,1316,2832]、892×1920；⑥ Win12（Sunshine）日志「sunshine 手机首连按会话窗方向起流 1260x2720（按记住的方向，display 1316x2832 rotation 0，预设 2560x1440）」，首连直接 1260×2720、`resize request` 0 次；⑦ 收尾只剩 `tianguan0`、竖屏、hilog 恢复 W 级。**物理转动手机不跟随已由用户手测确认正常（2026-12-09：系统旋转锁关闭、物理转动手机时会话窗不随之旋转，按钮切换正常）**。未验证 / 边界：平板无真机；PC 不受影响（`IS_PHONE_FORM` 门控，`module.json5` 未改）；现场注意——横屏下菜单坐标不是竖屏的简单转置（横屏「设置」约 (2690,890)、「横竖屏」约 (2598,899) / (2732,767)），自动化点击前须按截图核对。

- **PC 回归（2026-12-09，SLM-W32）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-rotatepin-signed.hap`（1.1.0 / versionCode 110，sha256 `e304542ef481…`）；设备 SLM-W32（`192.168.50.183:43833`，`const.product.devicetype=2in1`），display 0 内置折叠屏 2472×1608、display 1 外接屏 3000×2000。`install -r` 后 `bm dump` 版本 1.1.0 / 110、updateTime `1796737114101`→`1796774102433`，装后无残留会话窗（启动后只有 `tianguan0`）。PC 窗口路径（VNC 62 / RDP 18 / Sunshine Win12 三窗）：都居中，`remote window placement target` / `remote window rect before placement` / `remote window placement confirmed` 各 3 条；before placement `[295,197,2002,1335]` → target 与 after `[426,264,1620,1080]`（1620×1080 在 2472×1608 上精确居中；本次三窗都开在 display 0，外接屏 display 1 未用）；`remote_area` `[426,320][2046,1344]` = 1620×1024（顶差 56 px 为系统标题栏）。全屏：`[0,0,2472,1608]`，无标题栏 / Dock / 状态栏，`remote resize request` target 1844×1200 后 `settled`；退出全屏回到 `[426,264,1620,1080]`，与开窗值 0 px 误差，resize 回 1620×1024。VNC 62 `first-frame` 1920×892 → resize 后 1620×1024。Sunshine 首连自动跟随：预设 2400×1600@60/20000 kbps 起流 → 连上后 1 次 `sunshine resize request`（target 1680×1050）→ 1 次重启（`/resume ok (attempt 1, 8771 ms)`）→ 稳定在 1680×1050@60/15000 kbps，此后无 resize、未循环；关闭后主机 `host session cancelled`。手机专用日志 0 条（「按整屏布局」「跳过居中」「跳过设置窗口标题」「手机首连按会话窗方向」及竖屏 / 横屏两行），「放弃居中」「调整位置 / 尺寸失败」「设置窗口标题失败」0 条；PC 径向菜单主环只有「全屏 / 设置 ▸」（无键盘、无横竖屏）。据此把本文件此前「PC 回归未做」「PC / 平板 Sunshine 首连未验证」的现行表述改为已验证（PC 已验，平板仍无设备），历史记录只加「已于 2026-12-09 验证通过」标注、不删改原记录。证据目录 `.work/fullscreen-verify/run-20261209-pc-regress/`（不入库）。

- **手机 / 平板不显示本地光标（2026-12-09，手机 PLA-AL10）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-cursor2-signed.hap`（1.1.0 / versionCode 110，sha256 `409c20cd70bb8bad61e8f5a30018899971c365d029420509938a7132b90c6698`，16,551,281 B，`verify-app` 通过、包内 profile 与 p7b 一致；已 `install -r` 到手机，updateTime `1796777331911`，手机当前装机包）；设备 PLA-AL10（`192.168.50.199:37193`，OpenHarmony 7.0.0.111 / API 26）。2026-12-09 08:46–09:01 自动取证（证据目录 `.work/fullscreen-verify/run-20261209-phone-cursor/` 与 `.work/fullscreen-verify/run-20261209-phone-cursor2/`，不入库）：① Win12 连接编辑表单没有「本地光标」勾选行，两条提示为手机版原文（「开关主机画进画面的光标；手机/平板没有系统鼠标指针，不提供本地光标」/「关闭后画面里将没有指针，触摸仍可正常点击」）；② VNC 62 设置二级 = 信息面板 + 横竖屏（2 项），首帧 892×1920；③ Sunshine 会话（会话窗按记住的方向开横屏）设置二级 4 按钮 = 远端光标 / 横竖屏 / 音频 / 信息面板，无本地光标（`dumpLayout` 含「光标」节点 0 个）；④ 关远端光标：描边亮→暗、不冒出本地光标按钮、无「必须保留」文案（全缓冲 0 次），日志 host cursor hidden；重开：host cursor shown；⑤ 连接记录 `sunshineHostCursorHidden` false→false、`sunshineLocalCursor` false→false 未被改写。过程：Sunshine 主机同一时间只允许一个会话，两台设备同时连 Win12 时后者弹「主机正在运行…结束并启动」，验证期间两路曾互相占用，均未点「结束并启动」。构建：ArkTS:WARN 仍 50 条（`file:line` 集合一致）、宿主单测 62/62。未验证 / 边界：平板无真机（代码按设备类型门控）；手机外接鼠标 / 触控板的情形未验证（当前没有指针设备探测，手机 / 平板不提供本地光标入口）。

- **PC 光标互锁保持（2026-12-09，PC SLM-W32）**：同包（sha256 `409c20cd…`；已 `install -r` 到 PC，updateTime `1796777838211`，PC 当前装机包）；设备 SLM-W32（`192.168.50.183:43833`，`const.product.devicetype=2in1`）。2026-12-09 09:03–09:08 自动取证（证据目录 `.work/fullscreen-verify/run-20261209-pc-cursor2/`，不入库；本次应用落在外接屏 display 1，`uitest dumpLayout` 需 `-d 1`）：编辑表单仍有本地光标勾选与原两条提示；Sunshine 设置二级 4 项含本地光标（本地暗 / 远端亮）；四条互锁全部保持——关远端 → 本地自动亮；远端关时点本地想关 → Toast「远端光标已关闭，本地光标必须保留」且本地仍亮；开远端 → 两者并存；关本地 → 本地暗、远端亮；记录恢复原状（`sunshineLocalCursor` false、`sunshineHostCursorHidden` false）。

- **Sunshine 零拷贝显示滞后累积修复（2026-12-10，鸿蒙 PC 扩展屏 display 1）**：设备鸿蒙 PC `192.168.50.183:43833` 的扩展屏 display 1，会话窗 1620×1080，流 1680×1050@60 HEVC 15 Mbps，主机 Win12 `192.168.50.12`，包名 `cn.alfadb.tianguan`；鼠标用系统级注入 `uinput -D <display> -M -m <x> <y>` 逐点组成来回扫动，数据取自 hilog。① 旧包 78 分钟长会话：鼠标发送延迟 1.1–1.95 ms、无丢帧；抓屏到上屏分两档（主机约 35 帧/秒时 18 ms、约 22 帧/秒时 49 ms），跟随主机出帧率而变，不是累积。② 修复前（带探针的包）：显示帧落后最新解码帧 0 → 1 帧（20:39:20）→ 2 帧（20:40:43）→ 4 帧（20:47:19；扫动时约 100 ms、静置时约 180 ms），14 分钟内从不回落；同期 `captureToSwap` 不变（扫动 13 ms / 静置 49 ms）。③ 修复后短序列（约 7 分钟，静置时截图 3 次、导出布局 2 次，两轮扫动中各插一次截图）：落后量全程 ≤0.8 ms，排空 1 次。④ 修复后 30 分钟压测（鼠标来回扫动 60 秒 / 静置 60 秒共 15 周期，另每 30 秒截图一次制造卡顿）：307 个统计窗口，落后量平均 0.17 ms（扫动）/ 0.10 ms（静置）、最大 1.2 ms；排空共 6 帧（分布在 5 个窗口）；无丢帧、无发送失败、无重连、无告警。未验证：用户真实使用（实体鼠标、全屏 2400×1600）下的体感；Buffer 回退路径按代码读是「最新帧覆盖」、不存在该问题，但未专门实测。

- **Sunshine 键盘 / 粘贴 / 手柄（2026-12-20，用户手测通过，鸿蒙 PC SLM-W32 + 手机 PLA-AL10，主机 Win12 Sunshine）**：包 `.work/tianguan-signed/tianguan-1.1.0-debug-20261220b-signed.hap`（1.1.0 / 110，对应提交 `804c236`；此前各轮为 `sunshinekeys` / `sunshinekeys2` / `pasteremote` / `pasteshortcut` 包）。方向键后键盘失效的修复：真机 Sunshine 会话里逐键注入方向键与字母，探针日志均为「只转发、未被消费」，主机侧键盘钩子收到带扩展标志的方向键扫描码（E0 48/50/4B/4D）与 Home/End/PgUp/PgDn；注入手柄 A 键后出现 `unmark` 日志、随后的字母恢复转发。手柄（用户手测）：只推摇杆、不按任何键，再按十字键，十字键仍作为手柄键生效（轴事件识别设备）。粘贴：手机软键盘整串中文在 Sunshine 会话上输入成功（用户手测）；PC 端悬浮球「粘贴到远端」用户手测通过，主机侧键盘钩子记录到 24 个 Unicode 字符（22 个汉字 + 2 个「。」）；Ctrl+Alt+Shift+V 快捷键实体键盘用户手测通过；Ctrl+V、Ctrl+Shift+V 与改动前的 Ctrl+Alt+Shift+V 均原样到达主机（钩子记录到完整按下/抬起序列）。一个观察（未定位）：注入手柄 A 键后约 3–5 秒内，随后注入的两次字母按键在主机侧延迟到达，之后恢复；见手柄相关记录。

### 未做 / 受限

- **手机 / 平板不显示本地光标（2026-12-09）的边界**：手机与 PC 已在「已真机验证」取证（`cursor2` 包，两端当前装机包）；平板无真机，行为按设备类型（`deviceInfo.deviceType`）门控，未在平板上看过 Sunshine 的 3 项二级；手机 / 平板外接鼠标或触控板的情形未验证——当前没有指针设备探测，手机 / 平板一律不提供本地光标入口，即使接了鼠标也不会出现本地箭头。

- **悬浮球主环改造与手机软键盘（2026-12-08，部分验证）**：主环改为手机「键盘 / 设置 ▸」、平板「键盘 / 全屏 / 设置 ▸」、PC「全屏 / 设置 ▸」，删除「最小化 / 主列表 / 关闭」。手机 PLA-AL10 + VNC 62 已验到主环 / 设置二级 / 返回键两级 / 点画面键盘保持 / 键盘避让 / 跟随上移 / 横屏 / 上屏到 `sendText` 返回 `QUEUED`；PC SLM-W32 + VNC 61（`ime1`）已验主环 / 无键盘入口 / 全屏往返 / 标题栏最小化与 × / 物理按键转发（最终包在 PC 上的回归由另一任务进行）。三协议打字输入已由用户手动测试通过（2026-12-08 手机端手动测试，未记录主机、远端应用与输入内容）。未验证：横屏下的上移（只测了不上移的情况）；平板（无设备）；软键盘打开时外接物理键盘（只按代码行为描述）；不同输入法之间的差异（页面未订阅预览 / 光标类事件）；用系统多任务卡片切换窗口（依据系统行为，未专门取证）；PC 轮 RDP / Sunshine 的二级项数未在运行态核对。旧的 2026-11-29 改版验证（见上一条）对应「最小化 / 全屏 / 设置 ▸ / 关闭」按钮集，不能作为本轮主环结构的证据。
- **暂停/续播与 detach 身份核对的真机回归（2026-11-29，已完成）**：暂停/续播、`detachRenderSurface` 的身份核对与后续并发修正（建源命令身份、释放源代次、挂起中建源、EGL 上下文丢失即失败）已通过独立静态复审（Astra，结论「可提交」）。`vb1fix14` 最终包**手机与 PC 两轮均已完成**：手机见上「Sunshine 暂停/续播与挂起建源最终验收」，PC 见上「Sunshine PC 最终验收（2026-11-29，PC SLM-W32）」。PC 轮覆盖拖窗 `/resume` 重启、最小化 → 打开原地恢复、最小化中断开释放、VNC 连断回归与 2in1 上暂停/续播 0 次；全屏 / 退出全屏在内屏（2472×1608）与当前流同为 2400×1600，按设计未触发重启，该入口的 `/resume` 未单独取证（与拖窗共用同一代码路径）。
- **首连阶段主机未就绪时 RTSP 握手连续失败（2026-11-29，PC 观察到，既有行为）**：主机刚拉起应用、端口未就绪时，首连的 RTSP 握手可连续失败 16 次（07:18:14–07:19:16，约 60 秒），由既有 1 秒退避重试兜住，用户回主列表重连后成功；失败全部在首连阶段，不在分辨率 / 暂停重启流程内。后续项：评估起流前先等主机就绪，或缩短这段重试预算，避免一次连接长时间卡住。本批（2026-11-29 第二批）已把这类失败改成独立预算：从第一次失败起 90 秒、退避 1→2→3 秒、不计入其它失败计数，期间不发 `/cancel` 并保留归属记录，见「取消权限与会话归属（2026-11-29）」；等待上限本身没有缩短，90 秒后以 `failed` + `network` 停下并提示主机未就绪。
- **配对信任第一批的覆盖边界（2026-11-29）**：PC 轮（已配对直连、重连、最小化恢复、60 秒稳定）已补测通过，见上「Sunshine 配对信任第一批」的 PC 段；PC 轮未覆盖主机换证书与主机移除本设备两个自动重新配对场景（只在手机验证）。Astra 独立静态评审 12 轮，结论为可上真机。
- **悬浮气泡与径向菜单（p4 / p5 / p6 已通过；2026-11-29 改版已在同日四轮真机复验中通过）**：p4 的 PC + 手机常规项、p5 的手机「主列表」、p6 的 PC 最小化冒烟均已通过（见「已真机验证」，均对应当时的按钮集）。**2026-11-29 改版（主环「最小化 / 全屏 / 设置 ▸ / 关闭」、「断开」改名「关闭」、光标开关收进「设置」二级、二级开关切换后菜单不收起、信息面板、手机横竖屏、两档几何、菜单无文字标签仅图标（2026-11-29 用户要求：常驻小标签与悬停 / 长按提示已删））已在 2026-11-29 的四轮真机复验中通过（手机 VNC 轮用 `settings3` 包，其余三轮用 `settings4` 包，`.work/tianguan-signed/tianguan-1.1.0-debug-settings4-signed.hap`，1.1.0 / 110）**：手机 PLA-AL10 的 VNC 62 轮 6/6（两层无任何天关 Text 节点、主环 154 px = 44 vp / 半径 266 px、二级 2 按钮 90°、横竖屏首次点击即转、信息面板 3 行、八位置与横屏两角按钮全在屏内，竖屏 8 位置最小圆心距 244.7 px）、手机 PLA-AL10 的 Sunshine Win12 轮 7/7（主环大号 175 px = 50 vp / 半径 392 px = 112 vp、二级 4 按钮无遮挡相邻角距 39.3°、开关不收起与描边刷新、信息面板 6 行会刷新、竖屏 8 位置与横屏 4 角全局最小圆心距 175.86 px、横竖屏 0.87 s / 1.14 s）、PC SLM-W32 的 VNC 62 轮 B1–B4 与 R1–R3 全部通过（主环 76 px = 50 vp / 半径 170–171 px、无 Text、设置二级 1 按钮、面板单个 Text 3 行、真实鼠标点「设置」3/3 保持 ≥5 s、移开约 1.1 s 收起、面板区域穿透）、PC SLM-W32 的 Sunshine Win12 轮 S1–S5 全部通过（设置二级 3 按钮、真实鼠标点「设置」3/3 单轮保持 6.7–6.9 s、三个开关不收起且描边随状态刷新、面板 6 行会刷新且延迟 1.2 s 内变化、四角吸附二级最小圆心距 101.5 px、关闭 5 次均正常）。设备、时间与包名见「已真机验证」的「悬浮球径向菜单改版真机复验（2026-11-29）」，证据索引 `s4ph-INDEX.md` / `s5ph-INDEX.md` / `s6pc-INDEX.md` / `s7pc-INDEX.md`（`s3pc-INDEX.md` 的 `settings3` 轮只作历史：该包上「真实鼠标点设置收起 / 面板不刷新 / 面板吞输入 / 移开不收起」四项失败，均已在 `settings4` 修复并复查通过，其中「点设置收起 / 面板刷新」在 PC + Sunshine 的 `s7pc` 轮又以真实鼠标复测通过）。本轮已知限制：横竖屏切到一边后没有第三态，要再点一次才切回（当时的初始行为仍由 `auto_rotation_restricted` 决定；2026-12-09 起手机会话窗改为创建时固定方向、不跟随系统旋转，见「横竖屏」）；信息面板在该轮验证时还不持久化（页面生命周期内有效；2026-12-08 起改为按连接记录恢复，见上文「信息面板」，该行为已由用户手动验证正常（2026-12-08，设备与协议未记录））；码率 / 网速是送进解码器的字节差分近似（不是主机侧编码输出码率）；RTT 为 ENet 估计、原生每 5 s 采样；VNC / RDP 无累计字节与 RTT，面板只有前三行；贴边位张角会按 10° 步长自适应收窄（手机 + Sunshine 贴边二级实测约 108°，屏中央无遮挡时才是 118° 下的相邻 39.3°）。未覆盖：平板无设备、未验证；手机上两层菜单改为仅图标后的可发现性没有做用户侧评估。原 p4–p6 剩余未测项沿用：RDP 会话上的气泡菜单、多会话并发、真实人手悬停 / 点击（全程 `uinput` / `uitest uiInput` 注入）；窗口最外侧若干像素是系统的窗口缩放边框，距窗口边 7 px 处仍会被系统接管（10 px 及以内侧可靠），贴边请从气泡鼓出部分抓取；「鼠标按下发现上次抬起丢失」的兜底本轮 0 次触发、尚未实测；真实物理鼠标手感未测（仅注入）；手机两轮取证仍以 `uitest dumpLayout`、截图差分与 WMS 为主，没有在手机侧抓菜单 hilog（本轮菜单 hilog 只在 PC 上取到）。取证前提已变：本轮菜单 info 日志（`action=…` / `sub-fan opened buttons=…` / `closed reason=…`）可以抓到，但必须先 `hilog -b I`（见「已知限制与排查提示」的「抓悬浮球菜单日志」），`settings3` 时代「PC 抓不到任何天关进程日志行」的结论不再成立。
- **PC 冷启动后第一次点「连接」只取到焦点（既有现象，未处理）**：两次观察到冷启动后第一次点主列表「连接」只让主窗口取焦、第二次才真正连接（`p4b-20/21`）；与本轮气泡 / 菜单无关，属已有的主窗口焦点 / 时序现象，未在本轮处理。
- **主窗口隐藏态从托盘打开会话**：会话窗口正常出现且在最先，但平台会顺带拉起主窗口并显示在会话窗口后面（不遮挡，属外观限制）。曾尝试抑制/收回，真机上会导致会话窗口不可见，已回滚（详见「多会话与窗口」）。
- **RDP 真机连接**：已在 192.168.50.12 与 192.168.50.18 上验证连接、首帧、鼠标点击与键盘（详见「RDP 接入（2026-10-24）」的验证状态）；延迟实测（2026-10-25）显示稳态下两台均为亚秒级，未复现持续滞后；新连接会先停在 Windows 锁屏约 3 s、桌面在 +5.2~6.2 s 就绪，桌面就绪后的首次远端交互约 3.5 s 才出画面（客户端 0.6 s 内已发出，延迟在 Windows 侧），一次 > 7.9 s 的慢首击未复现。RDP 的剪贴板两个方向都已可用（本机 → 远端在 PC 与手机端均已端到端实测通过，手机端经长按右键菜单粘贴）；中文输入通过远端 Windows 输入法已可用；RDP 服务端证书已做 TOFU 指纹固定（首次确认写入 `rdp:<host>:<port>`，之后指纹变化拒绝）；GFX 已启用并实测接管；H.264/AVC 已启用并在真机全屏视频时实测协商到 AVC420（`last codec=11`）；H.265/HEVC 在 RDP GFX 协议里没有对应编码，不支持也不可协商；音频（PCM 回放）已完成并听验通过；压缩音频的解码路径已就绪（AAC 等可解码格式），但实测 Windows 仍偏好 PCM，AAC/ADPCM 未被协商到。
- **Unicode 直接输入 / X509**：X509 未实现（VNC 没有 VeNCrypt/TLS 通道）。IME 组合输入在 PC 上不在客户端处理：按键在输入法之前被拦截并转发，中文由远端输入法完成（见「键盘」）；手机 / 平板的系统软键盘把上屏文本经 `sendText` 发往远端，三协议（VNC / RDP / Sunshine）打字输入已由用户手动测试通过（2026-12-08，手动测试）。被系统在应用之前消费的快捷键与硬件键无法拦截。
- **附带观察 / 已知限制：RDP 12 动态改分辨率后服务端图形子系统报错并自动重连（2026-11-27，未在本轮处理）**：RDP 12 成功动态改分辨率（1620×1024）约 0.25 s 后，服务端报 `ERRINFO_GRAPHICS_SUBSYSTEM_FAILED`，客户端自动重连（generation 变化），重连后远端回到 1920×1200。该机器上此现象**频繁**出现（p2 的 4 次新建连接中 3 次自然触发），属服务端现象；本轮只借它修了客户端的「重连后不再请求同一目标」，未在客户端做任何规避，是否与 DISPLAY_CONTROL / GFX 有关需在服务端侧另查。
- **按不同目标累计 3 次失败才停用（2026-11-27，p4 部分实测）**：p3 已确认超时 5 秒与「代次级停用（`lifetime=generation`，0 次 permanent）」在真机生效；但 p3 也暴露「首次失败即停用」会让窗口在本代次内失去跟随、只能等重连。因此改为：超时 / 接口 `false` 只记该目标失败一次（该目标不重试，换个窗口尺寸可再试），**不同目标累计 3 次**才停用本代次，重连清零并解除；`rejected` 仍 permanent。**p4 已实测规则生效**：构造出一次超时后日志为 `remote resize attempt failed target=1620x1024 reason=no-size-change-within-timeout failures=1/3`，**没有** `follow disabled`，窗口继续可用；p4 五轮 RDP 正常、`attempt failed` 0、`follow disabled` 0。**未实测**及原因：① 同一连接内「超时后拖到新尺寸再试」「失败尺寸不再重试」——p4 的超时发生后 1.75 秒服务端自然重连，失败集合按设计清零，之后 78 次改窗口也没能再构造出超时；② `failures=3/3` 后的代次停用；③ `rejected` 的永久停用（本轮没有服务端拒绝）。复验方式：需要一台/一条能稳定复现「超时且不重连」的服务端或网络，在同一代次内连续用 3 个不同窗口尺寸各制造一次超时。
- **附带观察：「复制」得到的连接不带已保存密码（既有行为，未在本轮处理）**：`duplicateEntry()` 生成的副本 `savePassword: false`，直接点「连接」会先打开编辑表单让用户补密码，而不是直接连接（原连接保存在共享 `host:port` 别名下的密码不会自动用于副本）。与本轮多会话暂停规则无关。
