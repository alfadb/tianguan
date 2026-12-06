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
  'minimize': 'minus',
  'main-list': 'list_bullet',
  'settings': 'gearshape',        // 设置 ▸ (opens the settings sub-fan)
  'info-panel': 'info_circle',    // the session stats / info panel toggle
  'rotate': 'rectangle_portrait_rotate', // the phone's 横竖屏 switch
  'local-cursor': 'arrow_up_left', // the client's own pointer
  'remote-cursor': 'mouse_fill',   // the cursor the host draws into the video
  'audio': 'speaker_wave_2',       // 音频: ON is speaker_wave_2, muted is speaker_slash
  'disconnect': 'xmark'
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
 * (Sunshine and RDP sessions only, VNC has no audio). There is no 返回 item:
 * tapping the bubble (always back to the main fan) or outside the menu closes
 * the menu. The page shows the on/off state by highlighting the button (the
 * menu renders icons only — no text labels, 2026-11-29 user request).
 */
export function settingsSubmenuEntries(sunshine: boolean,
  audio: boolean, phoneUi: boolean): BubbleMenuEntry[] {
  const entries: BubbleMenuEntry[] = [];
  if (sunshine) {
    entries.push({ id: 'local-cursor', label: '本地光标' });
    entries.push({ id: 'remote-cursor', label: '远端光标' });
  }
  if (audio) {
    entries.push({ id: 'audio', label: '音频' });
  }
  entries.push({ id: 'info-panel', label: '信息面板' });
  if (phoneUi) {
    entries.push({ id: 'rotate', label: '横竖屏' });
  }
  return entries;
}

/**
 * The main fan. VNC/RDP keep the historical set (phone: 主列表 + 关闭;
 * PC/tablet: 主列表/最小化 + 全屏 + 关闭). A Sunshine session's cursor switches
 * moved into the settings sub-fan, which every session gets, and a phone adds
 * 横竖屏 there too. 关闭 stays at the +end of the arc.
 */
export function mainBubbleMenuEntries(pcUi: boolean, phoneUi: boolean,
  sunshine: boolean, audio: boolean): BubbleMenuEntry[] {
  const entries: BubbleMenuEntry[] = [];
  if (pcUi) {
    entries.push({ id: 'minimize', label: '最小化' });
  } else {
    entries.push({ id: 'main-list', label: '主列表' });
  }
  if (!phoneUi) {
    entries.push({ id: 'fullscreen', label: '全屏' });
  }
  entries.push({ id: 'settings', label: '设置 ▸',
    children: settingsSubmenuEntries(sunshine, audio, phoneUi) });
  entries.push({ id: 'disconnect', label: '关闭' });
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
 * Preferred fan span. VNC/RDP keep the historical 110°; a four-item main fan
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
