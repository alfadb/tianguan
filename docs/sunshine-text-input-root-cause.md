# Sunshine 会话「粘贴到远端」丢字 / 多字 / 回车丢失的根因分析

- 日期：2026-12-20
- 修复提交：`da6230f`（`fix(input): 粘贴到远端按相邻重复字符切包并修正修饰键自动重复，解决主机丢字/多字与回车丢失`）
- 相关：[`app/README.md`](../app/README.md) 的「PC 端「粘贴到远端」（2026-12-20）」记述当前规则与使用前提；本文记录现象、根因链条与取证过程。

## 现象

往主机 PowerShell（Windows Terminal）粘贴多行文本时：

- 相邻重复字符丢失：`add` 变成 `ad`、`Out-Null` 变成 `Out-Nul`、`47999` 变成 `479`。
- 两个连字符 `--` 变成 `---`。
- 按住 Ctrl+Alt+Shift 触发 Ctrl+Alt+Shift+V 粘贴（修饰键尚未松手）时，行间回车与部分文本丢失，时好时坏。

## 环境

鸿蒙 PC（天关客户端）→ Sunshine 2026.914.233613（libvirtualhid 53e1a94，Windows 11 24H2 10.0.26100）→ Windows Terminal 1.25.3521.0 → PowerShell 7.6.11 / 7.7.1（PSReadLine）。

## 结论

不是单一缺陷，而是五层各自独立、叠加起来互相放大的机制，外加一个使用前提。

以下记录沿用原始取证时的记号：`d(x)` / `u(x)` 表示注入（或物理）按下 / 抬起 `x`，`KD` / `KU` / `CH` 分别是 `WM_KEYDOWN` / `WM_KEYUP` / `WM_CHAR`，`rc` 是 `wRepeatCount`，`prev` 是前一次按键状态。

### L1 Windows：同一批注入里相邻相同的按下被合并成一条

**机制**：一次 `SendInput` 里的多条 `KEYEVENTF_UNICODE` 按下记录排在同一批中；Windows 把相邻相同（中间没有其它键事件）的按下合并成一条 `WM_KEYDOWN`，`wRepeatCount` 为重复次数，因此只产生一条 `WM_CHAR`。

**证据**：独立 Win32 窗口（自己的 `WndProc`，消息循环里 `TranslateMessage`）记录消息。同一批注入 `d(-) d(-) u(-) u(-)` 只收到一条 `KD`（`rc=2`）和一条 `CH`；`d(a) d(d) d(d) u(a) u(d) u(d)` 里的 `d` 同样只剩一条 `KD`（`rc=2`、`prev=1`）和一条 `CH`。改成每个字符各自按下 / 抬起（`d(a) u(a) d(d) u(d) d(d) u(d)`）则消息正确。

**源码或文档位置**：Microsoft Learn「About Keyboard Input」的 §Repeat Count（`WM_KEYDOWN` 的 `wRepeatCount`）；上游 LizardByte/libvirtualhid#258 记录了 libvirtualhid 的 `WindowsKeyboard::type_text` 先发完所有按下再发抬起、导致同一现象。

### L2 Windows：U+002D 的 Unicode 抬起不投递 `WM_KEYUP`

**机制**：注入 U+002D（`-`）的 Unicode 抬起时，Windows 不投递 `WM_KEYUP`；`a`、`d`、`9`、`.` 等都会投递。因此同一次或分次注入的两个 `-` 按下之间永远没有抬起记录。

**证据**：同一 Win32 窗口追踪里，两次各自配对的注入 `[d(-) u(-)]` 相隔 150 ms 再 `[d(-) u(-)]`，窗口收到两条 `KD`、两条 `CH`、零条 `KU`。

**源码或文档位置**：低级键盘钩子与 Win32 消息追踪；上游 microsoft/terminal#21088（win32-input-mode 下 `-` 没有抬起记录）。

### L3 conhost：输入缓冲把相邻两条相同的按下合并成一条

**机制**：conhost 的输入缓冲把相邻两条相同的按下记录合并成一条，`wRepeatCount=2`。这是设计行为。其它字符因为中间夹着抬起记录，不满足「相邻相同按下」，不会合并；`-` 在 L2 中没有抬起，正好满足。

**证据**：同一轮追踪用 `ReadConsoleInputW` 转储主机控制台原始记录，两个 `-` 在输入缓冲里只有一条 `D:vkBD/sc00/uc002D/rc2`（按下、`wVirtualKeyCode=0xBD`、`wVirtualScanCode=0`、`UnicodeChar=0x002D`、`wRepeatCount=2`），没有抬起记录。

**源码或文档位置**：Windows Terminal / conhost 源码 `src/host/inputBuffer.cpp` 的 `_CoalesceEvent`，对应单测 `TestCoalesceSameKeyPress`；上游 microsoft/terminal#21088。

### L4 .NET：`Console.ReadKey` 对 `wRepeatCount=N` 的记录返回 N+1 次

**机制**：.NET 的 `Console.ReadKey` 走 `_cachedInputRecord` 路径时，把 `wRepeatCount=N` 的一条记录返回 N+1 次：前 N 次递减计数，计数归零后缓存记录仍被再返回一次。.NET 10 与 .NET 11 相同。PSReadLine 基于 `Console.ReadKey`，所以两个 `-` 变成三个。

**证据**：用 `WriteConsoleInputW` 直接构造记录验证：`rc=2` 的 `b` 读到三个 `b`，`rc=3` 的 `c` 读到四个 `c`（即 N+1）。

**源码或文档位置**：dotnet/runtime 的 `src/libraries/System.Console/src/System/ConsolePal.Windows.cs` 中 `ReadKey` 的 `_cachedInputRecord` 逻辑（.NET 10 / 11 一致）；上游 dotnet/runtime#139643。

### L5 鸿蒙：修饰键自动重复把刚合成的抬起重新按下

**机制**：鸿蒙在修饰键按住时会自动重复（实测约 45 ms 一次）。粘贴快捷键先用 `releaseForwardedKeys('paste-shortcut')` 把已转发的 Ctrl / Alt / Shift 在主机上合成抬起，但手指仍按着，系统继续送来的重复「按下」被转发后，会把刚抬起的修饰键在主机上重新按下；窗口期内到达的行间回车与真实按键因此变成组合键，被 PSReadLine 丢弃。时好时坏取决于重复按下与粘贴内容的到达时机。

**证据**：主机侧原始控制台记录里能看到修饰键的重复按下被转发——按住约 750 ms 期间 Shift↓ 出现 6 次、Alt↓ 2 次，其中一次 Alt↓ 发生在合成抬起之后，该记录的控制键状态为 Ctrl+Shift+Alt 同时按下。修复后的低级键盘钩子日志（每条键消息带修饰键状态）显示：合成抬起之后修饰键状态全程干净，行间回车与全部按键完整到达。

**源码或文档位置**：`app/entry/src/main/ets/pages/Remote.ets` 的 `releaseForwardedKeys` 与 `pasteReleasedKeyCodes`（修复前合成抬起后没有拦下这些重复按下）。

### 使用前提：真实按键会经过主机输入法

真实按键（`-` 的重复、行间回车）经过主机的输入法。主机 PowerShell 处于中文输入法模式时，回车变成选词、字母数字键被输入法截走（用户手动测试确认）；Unicode 文本包不受影响。往 PowerShell 粘命令需切到英文输入法。

## 修法（天关侧，提交 da6230f）

- **`planTextTyping`（`app/entry/src/main/ets/model/TextTyping.ets`）**：按相邻重复码点把一行文本切包，切分都在码点边界，每段不超过 32 字节（`TEXT_PIECE_MAX_BYTES`）；单包一次注入。非 `-` 的相邻重复在第二个文本包前等 150 ms（`TEXT_DUP_GAP_MS`）；`-`（`REALKEY_DUP_CODE = 0x2d`）的重复是唯一例外：第一个留在文本包里，第二个及之后改发真实按键（以 `-` 的字符码作为 keysym 走 `sendSyntheticKey`，主机侧对应 `VK_OEM_MINUS`），不再等间隔。这样文本包里不再含相邻相同的码点。软键盘与「粘贴到远端」共用 `sendTextSequence`，一并受益。
- **`pasteReleasedKeyCodes`（`app/entry/src/main/ets/pages/Remote.ets`）**：`releaseForwardedKeys` 在 `paste-shortcut` 分支把合成抬起的按键 keyCode 记入该集合；在它们的物理抬起到达前，这些 keyCode 的所有重复按下在 `handleKeyPreIme` 里一律被吞掉（不转发、`stopPropagation()`），物理抬起到达时清除记录并照常转发。`releaseAllInputs()` 会清空该集合。

## 验证

- 单测 75/75 通过。
- 真机（鸿蒙 PC）粘贴三行 `pktmon` 命令与含中文叠字的行 `哈哈 久久久 测试测试`，多次粘贴全部正确。
- 主机侧原始控制台记录与键盘钩子日志对账：全部字符与回车完整到达，修饰键状态干净。

## 取证方法

- **进程内自注入**：按 libvirtualhid 的记录布局用 `SendInput` 注入，再用 `ReadConsoleInputW` 转储主机控制台的原始输入记录。
- **直接构造记录**：用 `WriteConsoleInputW` 写入指定 `wRepeatCount` 的记录，验证 .NET `Console.ReadKey` 的返回次数。
- **独立 Win32 窗口**：自建 `WndProc` 与 `TranslateMessage` 循环，记录 `WM_KEYDOWN` / `WM_KEYUP` / `WM_CHAR`。
- **低级键盘钩子**：记录真实按键路径上的每条键消息与修饰键状态。
- **源码核对**：多模型并行阅读 Windows Terminal / conhost、.NET、PSReadLine 与 libvirtualhid 的源码，交叉核对上述现象。

## 被否定的假设

- **`-` 被当成 `VK_INSERT` 特殊处理**：实际控制台记录里 `-` 的 `wVirtualKeyCode` 是 `VK_OEM_MINUS`（`0xBD`），不是 `VK_INSERT`。
- **「≥12 字符的包才触发」的阈值**：不存在这样的阈值；短串同样复现，所谓阈值只是测试串碰巧落在那段长度上。
- **加时间间隔能解决 `--`**：conhost 的合并看的是输入缓冲里两条按下记录是否相邻，`-` 又没有抬起记录，即使两次注入间隔 150 ms 仍合并成 `wRepeatCount=2`。
- **逐字符配对（每个字符按下 / 抬起）就能解决 `-`**：配对后 `-` 仍不产生 `WM_KEYUP`，两条按下在缓冲里依旧相邻并被合并。
- **`\r\n` 与 `\n` 的区别**：换行走的是真实回车键（`sendSyntheticKey(0xff0d)`），不在文本包内，与 `\r\n` / `\n` 归一无关。

## 上游

- [dotnet/runtime#139643 — Console.ReadKey returns N+1 keys for one INPUT_RECORD with wRepeatCount = N (N > 1)](https://github.com/dotnet/runtime/issues/139643)
- [LizardByte/libvirtualhid#258 — WindowsKeyboard::type_text sends all KEYEVENTF_UNICODE key-downs before the key-ups: adjacent identical characters are lost](https://github.com/LizardByte/libvirtualhid/issues/258)
- [microsoft/terminal#21088 — win32-input-mode: Unicode key-up records carry the wrong key, no key-up for '-', repeated '-' coalesced into wRepeatCount=2](https://github.com/microsoft/terminal/issues/21088)
