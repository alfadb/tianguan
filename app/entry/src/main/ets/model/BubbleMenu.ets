/**
 * Bubble radial-menu structure and fan layout (pure logic, no SDK imports).
 *
 * The session page's floating bubble opens a fan of actions. An entry may own a
 * secondary fan (children): tapping it swaps the visible fan for the children at
 * the same anchor instead of running an action. The settings entry owns that
 * sub-fan (cursor switches, the info panel, the phone's rotate switch), which
 * keeps the main fan's layout independent of session features.
 *
 * Plain TypeScript so the host-side unit test can compile this file with the SDK
 * tsc and run it under Node.
 */

export interface BubbleMenuEntry {
  /** Action id the page dispatches on. */
  id: string;
  /** Chinese display name (entry data for tests; the menu renders icons only). */
  label: string;
  /** Optional secondary fan opened by tapping this entry. */
  children?: BubbleMenuEntry[];
}

// ---------------------------------------------------------------------------
// Icons
//
// The menu uses the HarmonyOS system symbol font instead of hand-drawn paths:
// the page renders SymbolGlyph($r('sys.symbol.<name>')). The names below come
// from the SDK's symbol table (ets/build-tools/ets-loader/sysResource.js); the
// unit test re-checks every mapped name against that table and the ArkTS build
// validates each literal $r at compile time.
// ---------------------------------------------------------------------------

/** Action -> system symbol name (without the sys.symbol. prefix). */
export const MENU_SYMBOL_NAMES: Record<string, string> = {
  'keyboard': 'keyboard',         // 键盘 (phone / tablet; the PC 2in1 has a physical keyboard)
  'settings': 'gearshape',        // 设置 ▸ (opens the settings sub-fan)
  'info-panel': 'info_circle',    // the session stats / info panel toggle
  'rotate': 'rectangle_portrait_rotate', // the phone's 横竖屏 switch
  'touch-mode': 'hand_tap',        // RDP 触控屏模式: one finger as a real touch
  'local-cursor': 'arrow_up_left', // the client's own pointer
  'remote-cursor': 'mouse_fill',   // the cursor the host draws into the video
  'audio': 'speaker_wave_2',       // 音频: ON is speaker_wave_2, muted is speaker_slash
  'record': 'record_circle',       // 录屏 (recording source rules live in RecordingControl.ets)
  'paste-remote': 'text_clipboard' // 粘贴到远端 (PC Sunshine: send local clipboard text)
};

/**
 * Symbol name of a menu action; 全屏 toggles between the two fullscreen symbols,
 * 音频 switches between the playing / muted speaker when audioMuted is set.
 */
export function menuSymbolName(action: string, fullscreen: boolean,
  audioMuted: boolean = false): string {
  if (action === 'fullscreen') {
    return fullscreen ? 'exit_full_screen' : 'fullscreen';
  }
  if (action === 'audio') {
    return audioMuted ? 'speaker_slash' : 'speaker_wave_2';
  }
  const name = MENU_SYMBOL_NAMES[action];
  return name === undefined ? 'xmark' : name;
}


/**
 * The settings sub-fan, opened by tapping the 设置 ▸ entry on the main fan.
 * 本地光标 is the client's own pointer; 远端光标 is the cursor the HOST draws
 * into the video (Sunshine sessions only); 音频 is the host audio switch
 * (Sunshine and RDP sessions only, VNC has no audio); 录屏 is shown for every
 * protocol. There is no 返回 item:
 * tapping the bubble (always back to the main fan) or outside the menu closes
 * the menu. The page shows the on/off state by highlighting the button (the
 * menu renders icons only — no text labels, 2026-11-29 user request).
 *
 * showLocalCursor gates 本地光标 to the 2in1 form. That switch only hides /
 * keeps visible the SYSTEM mouse pointer over the picture: a phone / tablet has
 * no system pointer, and Sunshine never sends a cursor shape (the client-drawn
 * cursor layer never mounts in a Sunshine session), so the switch changes no
 * pixel there. It does take part in the cursor interlock though — turning
 * 远端光标 off forces 本地光标 on, and 本地光标 then cannot be turned off — so on
 * a touch form it would leave the picture with no pointer at all plus a switch
 * that cannot be turned off. The page passes pcUi (the same rule as 全屏).
 *
 * showRotate is the page's answer to "may this window rotate": it is true only
 * on a phone whose window is in a form where setPreferredOrientation() works
 * (full screen / maximized). A split-screen or floating window ignores that
 * call, so the page hides 横竖屏 there and shows it again after the window
 * returns to full screen (the window's status is the authority, not the page).
 *
 * showTouchMode adds 触控屏 for every RDP session — on a phone / tablet as well
 * as on the 2in1, whose touch screen can carry a real finger through the native
 * RDPEI channel next to its mouse. The page passes it explicitly (the protocol
 * is the page's knowledge, not the device form's).
 */
export function settingsSubmenuEntries(sunshine: boolean,
  showLocalCursor: boolean, audio: boolean,
  showRotate: boolean, showTouchMode: boolean = false): BubbleMenuEntry[] {
  const entries: BubbleMenuEntry[] = [];
  if (sunshine) {
    if (showLocalCursor) {
      entries.push({ id: 'local-cursor', label: '本地光标' });
    }
    entries.push({ id: 'remote-cursor', label: '远端光标' });
  }
  if (audio) {
    entries.push({ id: 'audio', label: '音频' });
  }
  entries.push({ id: 'record', label: '录屏' });
  entries.push({ id: 'info-panel', label: '信息面板' });
  if (showTouchMode) {
    entries.push({ id: 'touch-mode', label: '触控屏' });
  }
  if (showRotate) {
    entries.push({ id: 'rotate', label: '横竖屏' });
  }
  return entries;
}

/**
 * The main fan. There is no 最小化 / 主列表 / 关闭 item: a phone disconnects with
 * the system back key and switches windows with the system task cards, the PC
 * uses its title bar and the 全屏 toggle. Phone and tablet get 键盘 (the
 * on-screen keyboard switch); the PC (2in1) has a physical keyboard and shows
 * 全屏, plus 粘贴到远端 on a Sunshine session. 设置 ▸ owns the settings sub-fan
 * every session gets, and a phone adds 横竖屏 there too.
 *
 * showRotate is optional so callers that only describe the device form (the
 * host-side unit test) keep the plain rule: a phone shows 横竖屏. The page
 * passes its window-derived flag explicitly; a split-screen / floating window
 * hides the entry there.
 *
 * showLocalCursor is optional the same way: it defaults to pcUi, so a caller
 * that only describes the device form keeps the plain rule — only the 2in1 has
 * a system pointer for 本地光标 to act on (see settingsSubmenuEntries).
 *
 * showTouchMode is optional too and defaults to false: it gates 触控屏 for all
 * RDP sessions regardless of the device form, and only the page knows the
 * session protocol.
 */
export function mainBubbleMenuEntries(pcUi: boolean, phoneUi: boolean,
  sunshine: boolean, audio: boolean, showRotate?: boolean,
  showLocalCursor?: boolean, showTouchMode?: boolean): BubbleMenuEntry[] {
  const entries: BubbleMenuEntry[] = [];
  if (!pcUi) {
    entries.push({ id: 'keyboard', label: '键盘' });
  }
  if (!phoneUi) {
    entries.push({ id: 'fullscreen', label: '全屏' });
  }
  if (pcUi && sunshine) {
    // PC + Sunshine: paste the local clipboard text through sendText. VNC / RDP
    // already sync the clipboard, and phone / tablet do not show the 2in1-only
    // entry.
    entries.push({ id: 'paste-remote', label: '粘贴到远端' });
  }
  // No explicit flag -> the device form alone decides (phone shows 横竖屏).
  const rotate = showRotate === undefined ? phoneUi : showRotate;
  // Same rule as 全屏: only the 2in1 has the system pointer 本地光标 acts on.
  const localCursor = showLocalCursor === undefined ? pcUi : showLocalCursor;
  entries.push({ id: 'settings', label: '设置 ▸',
    children: settingsSubmenuEntries(sunshine, localCursor, audio, rotate,
      showTouchMode === undefined ? false : showTouchMode) });
  return entries;
}

/**
 * Evenly spaced fan angles from -span/2 to +span/2. For 2 and 3 buttons this is
 * the historical layout ([±span/2] and [-span/2, 0, +span/2]).
 */
export function bubbleMenuAnglesFor(count: number, centerDeg: number,
  spanDeg: number): number[] {
  const angles: number[] = [];
  if (count <= 0) {
    return angles;
  }
  if (count === 1) {
    angles.push(centerDeg);
    return angles;
  }
  const step = spanDeg / (count - 1);
  for (let i = 0; i < count; i++) {
    angles.push(centerDeg - spanDeg / 2 + step * i);
  }
  return angles;
}

/**
 * Preferred fan span. VNC/RDP keep the historical 110°; a four-item fan
 * widens to 118° so the larger buttons keep their spacing, and a sub-fan with
 * at most two items uses 90° so its two switches sit 90° apart (±45°). Larger
 * sub-fans take the main-fan spans.
 */
export function bubbleMenuSpanFor(count: number, submenu: boolean): number {
  if (submenu && count <= 2) {
    return 90;
  }
  return count >= 4 ? 118 : 110;
}

function clampValue(value: number, low: number, high: number): number {
  if (high < low) {
    return low;
  }
  return value < low ? low : (value > high ? high : value);
}

/** X of a fan button, clamped inside the picture exactly like the page does. */
export function fanButtonX(anchorX: number, radius: number, angleDeg: number,
  safe: number, areaW: number): number {
  return clampValue(anchorX + radius * Math.cos(angleDeg * Math.PI / 180),
    safe, areaW - safe);
}

/** Y of a fan button, clamped inside the picture exactly like the page does. */
export function fanButtonY(anchorY: number, radius: number, angleDeg: number,
  safe: number, areaH: number): number {
  return clampValue(anchorY + radius * Math.sin(angleDeg * Math.PI / 180),
    safe, areaH - safe);
}
