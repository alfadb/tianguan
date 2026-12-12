/**
 * Saved-connection persistence: the connection list (filesDir/connections.json),
 * the fingerprint trust store (filesDir/vnc-pins.json) and passwords (asset
 * key store). VNC passwords keep the historical alias "tianguan:<host>:<port>"
 * so already-saved passwords keep working; RDP passwords use the separate
 * alias "tianguan:rdp:<host>:<port>" so the same host:port cannot clash.
 *
 * Migrated from pages/Index.ets for the connection-manager UI. The old
 * connections.json entries ({name,host,port,savePassword}) are migrated in
 * place on load: id/group/lastConnectedAt get defaults; records without a
 * protocol are VNC, username/domain default to "".
 *
 * id is OPAQUE: new connections get 'c' + time + random (newConnectionId()).
 * "host:port" is only a display value and the fingerprint/password alias key,
 * never the primary key. Legacy records (no id, or id written as host:port by
 * an older build) keep the id they already have verbatim on load, because the
 * runtime session registry and the UI refer to connections by this id.
 */
import { common } from '@kit.AbilityKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { fileIo as fs } from '@kit.CoreFileKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import asset from '@ohos.security.asset';
import { util } from '@kit.ArkTS';
// Saved-connection records, ids and the fingerprint/password key namespaces
// are pure logic and live in ConnectionCodec.ets, which imports no @kit/@ohos
// SDK module so the host unit test can run it under Node. Everything is
// re-exported here so existing imports from ConnectionStore keep working.
import {
  defaultPortFor, newConnectionId, normalizeSunshineQuality, parseConnectionRecords,
  passwordAliasFor, serializeConnectionRecords, sunshineFormatsFor, sunshinePresetFor,
  ORIENTATION_LANDSCAPE, ORIENTATION_PORTRAIT
} from './ConnectionCodec';
import type { ConnectionEntry, SessionOrientation } from './ConnectionCodec';

export {
  defaultPortFor, newConnectionId, normalizeSunshineQuality, parseConnectionRecords,
  passwordAliasFor, serializeConnectionRecords, sunshineFormatsFor, sunshinePresetFor,
  ORIENTATION_LANDSCAPE, ORIENTATION_PORTRAIT
};
export { DEFAULT_PORT, DEFAULT_RDP_PORT, DEFAULT_SUNSHINE_PORT, UNGROUPED, connectionIdOf,
  pinKeyFor } from './ConnectionCodec';
export { SUNSHINE_CODEC_AUTO, SUNSHINE_CODEC_H264, SUNSHINE_CODEC_HEVC,
  SUNSHINE_PRESET_BALANCED, SUNSHINE_PRESET_CUSTOM, SUNSHINE_PRESET_HD,
  SUNSHINE_PRESET_SMOOTH, SUNSHINE_PRESET_UHD, SUNSHINE_PRESETS,
  isSunshineCodec, isSunshinePreset, isValidSunshineBitrateMbps, isValidSunshineFps,
  isValidSunshineSize } from './ConnectionCodec';
export type { ConnectionEntry, SessionOrientation, SunshinePreset, SunshineQuality } from './ConnectionCodec';

const DOMAIN: number = 0x0000;
const TAG: string = 'TianguanDiag';

let context: common.UIAbilityContext | undefined = undefined;
let connections: ConnectionEntry[] = [];

export function initConnectionStore(abilityContext: common.UIAbilityContext): void {
  context = abilityContext;
  connections = loadConnections();
}

/**
 * True once initConnectionStore() has loaded the list. Normally EntryAbility
 * does that; a session window restored from the task switcher in a fresh
 * process can be the only ability the system creates, so RemoteAbility checks
 * this before reading a connection's saved orientation.
 */
export function connectionStoreReady(): boolean {
  return context !== undefined;
}

export function savedConnections(): ConnectionEntry[] {
  return connections;
}

export function findConnection(id: string): ConnectionEntry | undefined {
  for (let i = 0; i < connections.length; i++) {
    if (connections[i].id === id) {
      return connections[i];
    }
  }
  return undefined;
}

function filesDir(): string {
  const ctx = context;
  if (ctx === undefined) {
    throw new Error('ConnectionStore 未初始化');
  }
  return ctx.filesDir;
}

function readText(name: string): string {
  try {
    const path = filesDir() + '/' + name;
    if (!fs.accessSync(path)) {
      return '';
    }
    return fs.readTextSync(path);
  } catch (error) {
    return '';
  }
}

function writeText(name: string, text: string): void {
  const file = fs.openSync(filesDir() + '/' + name,
    fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
  try {
    fs.writeSync(file.fd, text);
  } finally {
    fs.closeSync(file);
  }
}

function loadConnections(): ConnectionEntry[] {
  const text = readText('connections.json');
  if (text.trim().length === 0) {
    return [];
  }
  try {
    // Accept both the new shape and the legacy one so the upgrade is silent.
    return parseConnectionRecords(text);
  } catch (error) {
    hilog.error(DOMAIN, TAG, '连接列表解析失败：%{public}s', String(error));
    return [];
  }
}

function sameConnection(a: ConnectionEntry, b: ConnectionEntry): boolean {
  return a.id === b.id && a.name === b.name && a.host === b.host && a.port === b.port &&
    a.group === b.group && a.savePassword === b.savePassword &&
    a.noPassword === b.noPassword && a.lastConnectedAt === b.lastConnectedAt &&
    a.protocol === b.protocol && a.username === b.username && a.domain === b.domain &&
    a.sunshineApp === b.sunshineApp && a.sunshinePreset === b.sunshinePreset &&
    a.sunshineWidth === b.sunshineWidth && a.sunshineHeight === b.sunshineHeight &&
    a.sunshineFps === b.sunshineFps && a.sunshineBitrate === b.sunshineBitrate &&
    a.sunshineCodec === b.sunshineCodec &&
    a.sunshineLocalCursor === b.sunshineLocalCursor &&
    a.sunshineHostCursorHidden === b.sunshineHostCursorHidden &&
    a.sunshineFollowWindow === b.sunshineFollowWindow &&
    a.sunshineVsync === b.sunshineVsync &&
    // Only RDP records carry this field: for other protocols its absence is
    // the expected shape, so comparing it would report a spurious mismatch.
    (a.protocol !== 'rdp' || a.rdpTouchMode === b.rdpTouchMode) &&
    a.audioMuted === b.audioMuted &&
    a.infoPanelVisible === b.infoPanelVisible &&
    a.orientation === b.orientation;
}

function connectionsRoundTripEqual(expected: ConnectionEntry[],
  actual: ConnectionEntry[]): boolean {
  if (expected.length !== actual.length) {
    return false;
  }
  for (let i = 0; i < expected.length; i++) {
    if (!sameConnection(expected[i], actual[i])) {
      return false;
    }
  }
  return true;
}

function persistConnections(): void {
  try {
    writeText('connections.json', serializeConnectionRecords(connections));
    // Self-check: read the file back so a field lost by save/parse is reported
    // instead of silently disappearing on the next restart.
    const reloaded = loadConnections();
    if (!connectionsRoundTripEqual(connections, reloaded)) {
      hilog.error(DOMAIN, TAG,
        '连接列表保存后回读自检失败：内存 %{public}d 条，读回 %{public}d 条，group/lastConnectedAt/protocol 等字段可能丢失',
        connections.length, reloaded.length);
    }
  } catch (error) {
    hilog.error(DOMAIN, TAG, '连接列表保存失败：%{public}s', String(error));
  }
}

function normalizePort(port: string, protocol: string): string {
  const trimmed = port.trim();
  return trimmed.length > 0 ? trimmed : defaultPortFor(protocol);
}

/**
 * Creates or updates a connection. Matching is by the incoming opaque id: the
 * same id replaces that record (even if host/port/name changed), a different
 * id is appended as a new record. The id is never derived from host:port.
 * Returns the stored entry.
 */
export function upsertConnection(entry: ConnectionEntry): ConnectionEntry {
  const host = entry.host.trim();
  const protocol = entry.protocol === 'rdp' ? 'rdp' :
    (entry.protocol === 'sunshine' ? 'sunshine' : 'vnc');
  const port = normalizePort(entry.port, protocol);
  const id = typeof entry.id === 'string' && entry.id.length > 0 ? entry.id : newConnectionId();
  const noPassword = entry.noPassword === true;
  // username/domain only mean something for RDP; a VNC/Sunshine record keeps
  // them empty.
  const username = protocol === 'rdp' && typeof entry.username === 'string' ?
    entry.username.trim() : '';
  const domain = protocol === 'rdp' && typeof entry.domain === 'string' ?
    entry.domain.trim() : '';
  // Only Sunshine launches a named app; every other protocol stores ''.
  const sunshineApp = protocol === 'sunshine' && typeof entry.sunshineApp === 'string' ?
    entry.sunshineApp.trim() : '';
  // Quality resolves once here (tier numbers for presets, stored values for
  // 'custom'); an invalid/missing field falls back to the tier, so a bad value
  // can never reach createSession as "invalid sunshine width".
  const quality = normalizeSunshineQuality(entry.sunshinePreset, entry.sunshineWidth,
    entry.sunshineHeight, entry.sunshineFps, entry.sunshineBitrate, entry.sunshineCodec);
  // Local cursor is OFF by default (old records too): only an explicit true
  // enables it. The recorded host cursor state is true only when known hidden.
  const sunshineLocalCursor = entry.sunshineLocalCursor === true;
  const sunshineHostCursorHidden = entry.sunshineHostCursorHidden === true;
  // Follow-window and vsync both default ON; only a literal false disables them.
  const sunshineFollowWindow = entry.sunshineFollowWindow !== false;
  const sunshineVsync = entry.sunshineVsync !== false;
  // RDP touch screen: the default is applied at read time only (ON on a phone /
  // tablet, OFF on the 2in1 — the session page passes the device form).
  // Persisting must keep the field's presence: a record that never carried it
  // (any non-RDP record, or an RDP record the user never switched) stays
  // without it, so saving one connection cannot add it to all the others. The
  // touch switch and the RDP form supply an explicit boolean, which lands here
  // verbatim; an absent value stays absent.
  const rdpTouchMode = typeof entry.rdpTouchMode === 'boolean' ?
    entry.rdpTouchMode : undefined;
  // Audio and the info panel are per-connection preferences that default OFF;
  // only an explicit true enables them.
  const audioMuted = entry.audioMuted === true;
  const infoPanelVisible = entry.infoPanelVisible === true;
  // Session direction is kept only when it is one of the two known literals.
  // An absent value stays absent, so saving an unrelated connection never adds
  // a direction choice to the record.
  const orientation: SessionOrientation | undefined =
    entry.orientation === ORIENTATION_PORTRAIT || entry.orientation === ORIENTATION_LANDSCAPE ?
      entry.orientation : undefined;
  const normalized: ConnectionEntry = {
    id: id,
    name: entry.name.trim().length > 0 ? entry.name.trim() : host,
    host: host,
    port: port,
    group: entry.group.trim(),
    savePassword: noPassword ? false : entry.savePassword,
    noPassword: noPassword,
    lastConnectedAt: entry.lastConnectedAt,
    protocol: protocol,
    username: username,
    domain: domain,
    sunshineApp: sunshineApp,
    sunshinePreset: quality.preset,
    sunshineWidth: quality.width,
    sunshineHeight: quality.height,
    sunshineFps: quality.fps,
    sunshineBitrate: quality.bitrateMbps,
    sunshineCodec: quality.codec,
    sunshineLocalCursor: sunshineLocalCursor,
    sunshineHostCursorHidden: sunshineHostCursorHidden,
    sunshineFollowWindow: sunshineFollowWindow,
    sunshineVsync: sunshineVsync,
    rdpTouchMode: rdpTouchMode,
    audioMuted: audioMuted,
    infoPanelVisible: infoPanelVisible,
    orientation: orientation
  };
  const kept: ConnectionEntry[] = [];
  let replaced = false;
  for (let i = 0; i < connections.length; i++) {
    if (connections[i].id === id) {
      kept.push(normalized);
      replaced = true;
    } else {
      kept.push(connections[i]);
    }
  }
  if (!replaced) {
    kept.push(normalized);
  }
  connections = kept;
  persistConnections();
  return normalized;
}

export function removeConnection(id: string): void {
  connections = connections.filter((item: ConnectionEntry) => item.id !== id);
  persistConnections();
}

export function markConnected(id: string): void {
  const entry = findConnection(id);
  if (entry === undefined) {
    return;
  }
  const now = Date.now();
  // Coalesce: only rewrite storage when the minute changes.
  if (now - entry.lastConnectedAt > 60000) {
    entry.lastConnectedAt = now;
    persistConnections();
  } else {
    entry.lastConnectedAt = now;
  }
}

/** Distinct groups (non-empty), plus '' meaning ungrouped. */
export function distinctGroups(): string[] {
  const seen = new Set<string>();
  for (let i = 0; i < connections.length; i++) {
    const group = connections[i].group;
    if (group.length > 0) {
      seen.add(group);
    }
  }
  return Array.from(seen);
}

// ---------------------------------------------------------------------------
// Fingerprint trust store.
// ---------------------------------------------------------------------------

export function readTrustedFingerprint(endpoint: string): string {
  try {
    const text = readText('vnc-pins.json');
    if (text.trim().length === 0) {
      return '';
    }
    const pins = JSON.parse(text) as Record<string, string>;
    const pin = pins[endpoint];
    return pin === undefined ? '' : pin;
  } catch (error) {
    return '';
  }
}

export function trustFingerprint(endpoint: string, fingerprint: string): void {
  try {
    let pins: Record<string, string> = {};
    const text = readText('vnc-pins.json');
    if (text.trim().length > 0) {
      pins = JSON.parse(text) as Record<string, string>;
    }
    pins[endpoint] = fingerprint;
    writeText('vnc-pins.json', JSON.stringify(pins));
  } catch (error) {
    hilog.error(DOMAIN, TAG, '保存指纹失败：%{public}s', String(error));
  }
}

/**
 * Forgets one endpoint's pin, so the next connection to it shows the server
 * fingerprint for confirmation again. Missing file or key is a no-op; other
 * keys are kept verbatim.
 */
export function forgetFingerprint(endpoint: string): void {
  try {
    const text = readText('vnc-pins.json');
    if (text.trim().length === 0) {
      return;
    }
    const pins = JSON.parse(text) as Record<string, string>;
    if (pins[endpoint] === undefined) {
      return;
    }
    const kept: Record<string, string> = {};
    const keys = Object.keys(pins);
    for (let i = 0; i < keys.length; i++) {
      if (keys[i] !== endpoint) {
        kept[keys[i]] = pins[keys[i]];
      }
    }
    writeText('vnc-pins.json', JSON.stringify(kept));
  } catch (error) {
    hilog.error(DOMAIN, TAG, '删除指纹失败：%{public}s', String(error));
  }
}

// ---------------------------------------------------------------------------
// Passwords in the asset key store.
// ---------------------------------------------------------------------------

function toBytes(text: string): Uint8Array {
  return new util.TextEncoder().encodeInto(text);
}

function fromBytes(bytes: Uint8Array | undefined): string {
  if (bytes === undefined) {
    return '';
  }
  return util.TextDecoder.create('utf-8').decodeWithStream(bytes);
}

function passwordAlias(entry: ConnectionEntry): string {
  return passwordAliasFor(entry);
}

function aliasQuery(entry: ConnectionEntry): asset.AssetMap {
  const query: asset.AssetMap = new Map();
  query.set(asset.Tag.ALIAS, toBytes(passwordAlias(entry)));
  return query;
}

function loadQuery(entry: ConnectionEntry): asset.AssetMap {
  const query = aliasQuery(entry);
  // Without RETURN_TYPE=ALL a query returns only the queried attributes, so
  // the secret would come back missing.
  query.set(asset.Tag.RETURN_TYPE, asset.ReturnType.ALL);
  return query;
}

export async function savePassword(entry: ConnectionEntry, secret: string): Promise<boolean> {
  try {
    try {
      await asset.remove(aliasQuery(entry));
    } catch (error) {
      // No previous entry is the normal first-save case.
    }
    const map: asset.AssetMap = new Map();
    map.set(asset.Tag.ALIAS, toBytes(passwordAlias(entry)));
    map.set(asset.Tag.SECRET, toBytes(secret));
    map.set(asset.Tag.ACCESSIBILITY, asset.Accessibility.DEVICE_FIRST_UNLOCKED);
    await asset.add(map);
    return true;
  } catch (error) {
    hilog.error(DOMAIN, TAG, '保存密码失败：%{public}s', String(error));
    return false;
  }
}

export async function loadPassword(entry: ConnectionEntry): Promise<string> {
  try {
    const rows: asset.AssetMap[] = await asset.query(loadQuery(entry));
    if (rows.length === 0) {
      return '';
    }
    return fromBytes(rows[0].get(asset.Tag.SECRET) as Uint8Array | undefined);
  } catch (error) {
    hilog.error(DOMAIN, TAG, '读取密码失败：%{public}s', String(error));
    return '';
  }
}

export async function removePassword(entry: ConnectionEntry): Promise<void> {
  try {
    await asset.remove(aliasQuery(entry));
  } catch (error) {
    // No saved entry (asset NOT_FOUND, 24000002) is normal: nothing to delete.
    if ((error as BusinessError).code === asset.ErrorCode.NOT_FOUND) {
      return;
    }
    hilog.error(DOMAIN, TAG, '删除密码失败：%{public}s', String(error));
  }
}
