// SPDX-License-Identifier: GPL-3.0-or-later
//
// Host-side unit test for the pure ArkTS logic that needs no device:
//   - app/entry/src/main/ets/model/ConnectionCodec.ets   (connections.json codec)
//   - app/entry/src/main/ets/model/SunshineResolutions.ets (Sunshine mode picker)
//   - app/entry/src/main/ets/model/PictureGeometry.ets   (contain fit / pointer rule)
//   - app/entry/src/main/ets/model/BubbleMenu.ets        (radial menu structure / fan)
//   - app/entry/src/main/ets/model/GamepadKeys.ets       (raw gamepad probe rules)
//   - app/entry/src/main/ets/model/TextTyping.ets        (typing packet splitter)
//   - app/entry/src/main/ets/model/RecordingControl.ets  (recording controls)
//
// Runs under plain Node (no device, no network, no oh_modules):
//   1. copies the .ets sources byte for byte into a temp dir as .ts,
//   2. compiles them with the TypeScript bundled in the HarmonyOS SDK,
//   3. imports the resulting .mjs and asserts the codec and mode-selection
//      behaviour.
//
// The source files are never modified; ArkTS-only syntax is not used there
// exactly so this compile step stays trivial. Run directly with:
//   node app/tests/arkts/connection_codec.test.mjs

import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(HERE, '../../..');
const SOURCE = path.join(REPO_ROOT, 'app/entry/src/main/ets/model/ConnectionCodec.ets');
const RESOLUTION_SOURCE =
  path.join(REPO_ROOT, 'app/entry/src/main/ets/model/SunshineResolutions.ets');
const PICTURE_SOURCE =
  path.join(REPO_ROOT, 'app/entry/src/main/ets/model/PictureGeometry.ets');
const BUBBLE_MENU_SOURCE =
  path.join(REPO_ROOT, 'app/entry/src/main/ets/model/BubbleMenu.ets');
const RECORDING_SOURCE =
  path.join(REPO_ROOT, 'app/entry/src/main/ets/model/RecordingControl.ets');
const GAMEPAD_SOURCE =
  path.join(REPO_ROOT, 'app/entry/src/main/ets/model/GamepadKeys.ets');
const GAMEPAD_STATE_SOURCE =
  path.join(REPO_ROOT, 'app/entry/src/main/ets/model/Gamepad.ets');
const TEXT_TYPING_SOURCE =
  path.join(REPO_ROOT, 'app/entry/src/main/ets/model/TextTyping.ets');
const SDK_ROOT = process.env.TIANGUAN_SDK_ROOT ||
  '/home/worker/harmonyos/command-line-tools/26.0.0.821';
const TSC = process.env.TIANGUAN_TSC ||
  path.join(SDK_ROOT, 'sdk/default/openharmony/ets/build-tools/ets-loader/node_modules/typescript/bin/tsc');

if (!fs.existsSync(TSC)) {
  console.error(`FAIL: TypeScript compiler not found: ${TSC}`);
  console.error('Set TIANGUAN_TSC=/path/to/tsc or TIANGUAN_SDK_ROOT=/path/to/sdk.');
  process.exit(1);
}
if (!fs.existsSync(SOURCE)) {
  console.error(`FAIL: source not found: ${SOURCE}`);
  process.exit(1);
}
if (!fs.existsSync(RESOLUTION_SOURCE)) {
  console.error(`FAIL: source not found: ${RESOLUTION_SOURCE}`);
  process.exit(1);
}
if (!fs.existsSync(PICTURE_SOURCE)) {
  console.error(`FAIL: source not found: ${PICTURE_SOURCE}`);
  process.exit(1);
}
if (!fs.existsSync(BUBBLE_MENU_SOURCE)) {
  console.error(`FAIL: source not found: ${BUBBLE_MENU_SOURCE}`);
  process.exit(1);
}
if (!fs.existsSync(RECORDING_SOURCE)) {
  console.error(`FAIL: source not found: ${RECORDING_SOURCE}`);
  process.exit(1);
}
if (!fs.existsSync(GAMEPAD_SOURCE)) {
  console.error(`FAIL: source not found: ${GAMEPAD_SOURCE}`);
  process.exit(1);
}
if (!fs.existsSync(GAMEPAD_STATE_SOURCE)) {
  console.error(`FAIL: source not found: ${GAMEPAD_STATE_SOURCE}`);
  process.exit(1);
}
if (!fs.existsSync(TEXT_TYPING_SOURCE)) {
  console.error(`FAIL: source not found: ${TEXT_TYPING_SOURCE}`);
  process.exit(1);
}

const tempDir = fs.mkdtempSync(path.join(os.tmpdir(), 'tianguan-codec-test-'));
let codec;
let resolutions;
let picture;
let bubbleMenu;
let recording;
let gamepad;
let gamepadState;
let textTyping;

try {
  // Stage the real production sources as .ts (tsc does not accept .ets) without
  // editing a single byte of them.
  const staged = path.join(tempDir, 'ConnectionCodec.ts');
  fs.copyFileSync(SOURCE, staged);
  const stagedResolutions = path.join(tempDir, 'SunshineResolutions.ts');
  fs.copyFileSync(RESOLUTION_SOURCE, stagedResolutions);
  const stagedPicture = path.join(tempDir, 'PictureGeometry.ts');
  fs.copyFileSync(PICTURE_SOURCE, stagedPicture);
  const stagedBubbleMenu = path.join(tempDir, 'BubbleMenu.ts');
  fs.copyFileSync(BUBBLE_MENU_SOURCE, stagedBubbleMenu);
  const stagedRecording = path.join(tempDir, 'RecordingControl.ts');
  fs.copyFileSync(RECORDING_SOURCE, stagedRecording);
  const stagedGamepad = path.join(tempDir, 'GamepadKeys.ts');
  fs.copyFileSync(GAMEPAD_SOURCE, stagedGamepad);
  const stagedGamepadState = path.join(tempDir, 'Gamepad.ts');
  fs.copyFileSync(GAMEPAD_STATE_SOURCE, stagedGamepadState);
  const stagedTextTyping = path.join(tempDir, 'TextTyping.ts');
  fs.copyFileSync(TEXT_TYPING_SOURCE, stagedTextTyping);
  const outDir = path.join(tempDir, 'out');
  fs.mkdirSync(outDir);

  execFileSync(process.execPath, [
    TSC,
    '--target', 'es2020',
    '--module', 'es2020',
    '--skipLibCheck',
    '--outDir', outDir,
    staged,
    stagedResolutions,
    stagedPicture,
    stagedBubbleMenu,
    stagedRecording,
    stagedGamepad,
    stagedGamepadState,
    stagedTextTyping
  ], { stdio: 'inherit' });

  // Give the emitted files an .mjs extension so Node loads them as ES modules
  // regardless of any package.json above the temp directory.
  const modulePath = path.join(outDir, 'ConnectionCodec.mjs');
  fs.renameSync(path.join(outDir, 'ConnectionCodec.js'), modulePath);
  const resolutionModulePath = path.join(outDir, 'SunshineResolutions.mjs');
  fs.renameSync(path.join(outDir, 'SunshineResolutions.js'), resolutionModulePath);
  const pictureModulePath = path.join(outDir, 'PictureGeometry.mjs');
  fs.renameSync(path.join(outDir, 'PictureGeometry.js'), pictureModulePath);
  const bubbleMenuModulePath = path.join(outDir, 'BubbleMenu.mjs');
  fs.renameSync(path.join(outDir, 'BubbleMenu.js'), bubbleMenuModulePath);
  const recordingModulePath = path.join(outDir, 'RecordingControl.mjs');
  fs.renameSync(path.join(outDir, 'RecordingControl.js'), recordingModulePath);
  const gamepadModulePath = path.join(outDir, 'GamepadKeys.mjs');
  fs.renameSync(path.join(outDir, 'GamepadKeys.js'), gamepadModulePath);
  const gamepadStateModulePath = path.join(outDir, 'Gamepad.mjs');
  fs.renameSync(path.join(outDir, 'Gamepad.js'), gamepadStateModulePath);
  const textTypingModulePath = path.join(outDir, 'TextTyping.mjs');
  fs.renameSync(path.join(outDir, 'TextTyping.js'), textTypingModulePath);
  codec = await import(pathToFileURL(modulePath).href);
  resolutions = await import(pathToFileURL(resolutionModulePath).href);
  picture = await import(pathToFileURL(pictureModulePath).href);
  bubbleMenu = await import(pathToFileURL(bubbleMenuModulePath).href);
  recording = await import(pathToFileURL(recordingModulePath).href);
  gamepad = await import(pathToFileURL(gamepadModulePath).href);
  gamepadState = await import(pathToFileURL(gamepadStateModulePath).href);
  textTyping = await import(pathToFileURL(textTypingModulePath).href);
} catch (error) {
  console.error(`FAIL: could not compile/load the pure ArkTS sources: ${error && error.message}`);
  fs.rmSync(tempDir, { recursive: true, force: true });
  process.exit(1);
}

const {
  DEFAULT_PORT, DEFAULT_RDP_PORT, DEFAULT_SUNSHINE_PORT, UNGROUPED,
  defaultPortFor, newConnectionId, connectionIdOf,
  parseConnectionRecords, serializeConnectionRecords,
  pinKeyFor, passwordAliasFor,
  SUNSHINE_PRESETS, SUNSHINE_PRESET_BALANCED, SUNSHINE_PRESET_CUSTOM,
  SUNSHINE_PRESET_SMOOTH, SUNSHINE_PRESET_HD, SUNSHINE_PRESET_UHD,
  SUNSHINE_CODEC_AUTO, SUNSHINE_CODEC_H264, SUNSHINE_CODEC_HEVC,
  sunshinePresetFor, sunshineFormatsFor, normalizeSunshineQuality,
  isSunshinePreset, isSunshineCodec, isValidSunshineSize,
  isValidSunshineFps, isValidSunshineBitrateMbps
} = codec;

let passed = 0;
let failed = 0;

function test(name, fn) {
  try {
    fn();
    passed += 1;
    console.log(`ok ${passed + failed} - ${name}`);
  } catch (error) {
    failed += 1;
    console.error(`NOT OK ${passed + failed} - ${name}`);
    console.error(String(error && error.stack ? error.stack : error).split('\n')
      .map((line) => `    ${line}`).join('\n'));
  }
}

/**
 * A fully populated entry; override only the fields a test cares about. The
 * Sunshine quality fields carry the 均衡 defaults because every loaded record
 * has them (old files without them are filled in by the parser).
 */
function entry(overrides) {
  return Object.assign({
    id: 'cbase', name: 'base', host: 'example.test', port: '5901',
    group: '', savePassword: false, noPassword: false, lastConnectedAt: 0,
    protocol: 'vnc', username: '', domain: '', sunshineApp: '',
    sunshinePreset: 'balanced', sunshineWidth: 1920, sunshineHeight: 1080,
    sunshineFps: 60, sunshineBitrate: 20, sunshineCodec: 'auto',
    sunshineLocalCursor: false, sunshineHostCursorHidden: false,
    sunshineFollowWindow: true, sunshineVsync: true, rdpTouchMode: true,
    audioMuted: false, infoPanelVisible: false, orientation: undefined
  }, overrides || {});
}

// ---------------------------------------------------------------------------
// Parsing and migration of connections.json
// ---------------------------------------------------------------------------

test('legacy record (no id, no protocol) migrates to id=host:port, protocol=vnc', () => {
  const records = parseConnectionRecords(JSON.stringify([
    { name: '旧连接', host: '192.168.1.5', port: '5901', savePassword: true }
  ]));
  assert.equal(records.length, 1);
  const record = records[0];
  assert.equal(record.id, '192.168.1.5:5901');
  assert.equal(record.protocol, 'vnc');
  assert.equal(record.name, '旧连接');
  assert.equal(record.host, '192.168.1.5');
  assert.equal(record.port, '5901');
  assert.equal(record.group, '');
  assert.equal(record.lastConnectedAt, 0);
  assert.equal(record.username, '');
  assert.equal(record.domain, '');
  assert.equal(record.savePassword, true);
  assert.equal(record.noPassword, false);
});

test('legacy record with missing or empty port defaults to 5901 in both port and id', () => {
  const missing = parseConnectionRecords(JSON.stringify([{ host: '10.0.0.1' }]));
  assert.equal(missing[0].port, '5901');
  assert.equal(missing[0].id, '10.0.0.1:5901');
  const empty = parseConnectionRecords(JSON.stringify([{ host: '10.0.0.2', port: '' }]));
  assert.equal(empty[0].port, '5901');
  assert.equal(empty[0].id, '10.0.0.2:5901');
});

test('an existing id is never rewritten (opaque ids and legacy host:port ids)', () => {
  const records = parseConnectionRecords(JSON.stringify([
    { id: 'cmyopaqueid', host: '192.168.1.5', port: '5901', name: 'renamed' },
    { id: '192.168.1.6:5901', host: '192.168.1.7', port: '5902' }
  ]));
  assert.equal(records[0].id, 'cmyopaqueid');
  assert.equal(records[1].id, '192.168.1.6:5901');
  // Even though host:port changed, the stored id stays verbatim.
  assert.equal(records[1].host, '192.168.1.7');
  assert.equal(records[1].port, '5902');
});

test('new-format fields (group/lastConnectedAt/protocol/username/domain) survive parsing', () => {
  const records = parseConnectionRecords(JSON.stringify([{
    id: 'crdp1', name: 'RDP box', host: '10.0.0.9', port: '3389', group: '工作',
    savePassword: true, noPassword: true, lastConnectedAt: 1729000000000,
    protocol: 'rdp', username: 'Administrator', domain: 'CORP'
  }]));
  assert.deepEqual(records[0], entry({
    id: 'crdp1', name: 'RDP box', host: '10.0.0.9', port: '3389', group: '工作',
    savePassword: true, noPassword: true, lastConnectedAt: 1729000000000,
    protocol: 'rdp', username: 'Administrator', domain: 'CORP',
    // Not on disk, so parsing keeps it absent (the ON default is read-time).
    rdpTouchMode: undefined
  }));
});

test('missing or unknown protocol normalises to vnc; only exact "rdp" is rdp', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'c1', host: 'a' },
    { id: 'c2', host: 'b', protocol: 'ssh' },
    { id: 'c3', host: 'c', protocol: 'RDP' },
    { id: 'c4', host: 'd', protocol: 'rdp' },
    { id: 'c5', host: 'e', protocol: '' }
  ]));
  assert.deepEqual(parsed.map((record) => record.protocol), ['vnc', 'vnc', 'vnc', 'rdp', 'vnc']);
});

test('Sunshine normalisation: only exact "sunshine" selects it, case variants are vnc', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'c1', host: 'a', protocol: 'sunshine' },
    { id: 'c2', host: 'b', protocol: 'Sunshine' },
    { id: 'c3', host: 'c', protocol: 'SUNSHINE' },
    { id: 'c4', host: 'd', protocol: 'moonlight' },
    { id: 'c5', host: 'e', protocol: 'rdp' }
  ]));
  assert.deepEqual(parsed.map((record) => record.protocol),
    ['sunshine', 'vnc', 'vnc', 'vnc', 'rdp']);
});

test('sunshineApp is a Sunshine-only string field: defaults to "", rejects non-strings', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'c1', host: 'a', protocol: 'sunshine' },
    { id: 'c2', host: 'b', protocol: 'sunshine', sunshineApp: 'Steam Big Picture' },
    { id: 'c3', host: 'c', protocol: 'sunshine', sunshineApp: 42 },
    { id: 'c4', host: 'd', protocol: 'vnc', sunshineApp: 'Desktop' }
  ]));
  assert.equal(parsed[0].sunshineApp, '');
  assert.equal(parsed[1].sunshineApp, 'Steam Big Picture');
  assert.equal(parsed[2].sunshineApp, '');
  // The field survives parsing for any protocol (it is only read/sent for
  // Sunshine); a legacy record simply has the default.
  assert.equal(parsed[3].sunshineApp, 'Desktop');
  assert.equal(parsed[0].protocol, 'sunshine');
  assert.equal(parsed[0].username, '');
  assert.equal(parsed[0].domain, '');
});

test('Sunshine ConnectionEntry round-trips through serialize -> parse', () => {
  const expected = [entry({
    id: 'csun1', name: 'Sunshine', host: '192.168.50.62', port: '47989',
    group: '游戏', savePassword: false, noPassword: false,
    lastConnectedAt: 1729000000002, protocol: 'sunshine',
    sunshineApp: 'Desktop'
  })];
  const text = serializeConnectionRecords(expected);
  assert.deepEqual(parseConnectionRecords(text), expected);
  // Stable on a second round trip and never carries a password.
  assert.deepEqual(parseConnectionRecords(serializeConnectionRecords(parseConnectionRecords(text))),
    expected);
  assert.equal(Object.prototype.hasOwnProperty.call(JSON.parse(text)[0], 'password'), false);
  assert.equal(JSON.parse(text)[0].protocol, 'sunshine');
  assert.equal(JSON.parse(text)[0].sunshineApp, 'Desktop');
});

// ---------------------------------------------------------------------------
// Sunshine quality: the single tier table, option mapping and persistence
// ---------------------------------------------------------------------------

test('Sunshine quality tiers match the agreed numbers (流畅/均衡/高清/超清)', () => {
  assert.deepEqual(SUNSHINE_PRESETS.map((tier) => [tier.id, tier.label]),
    [['smooth', '流畅'], ['balanced', '均衡'], ['hd', '高清'], ['uhd', '超清']]);
  assert.deepEqual(SUNSHINE_PRESETS.map((tier) => [tier.width, tier.height, tier.fps,
    tier.bitrateMbps]),
  [[1280, 720, 60, 15], [1920, 1080, 60, 20], [2560, 1440, 60, 40], [3840, 2160, 60, 80]]);
});

test('sunshinePresetFor: known id wins, missing/unknown falls back to 均衡', () => {
  assert.equal(sunshinePresetFor('uhd').width, 3840);
  assert.equal(sunshinePresetFor(SUNSHINE_PRESET_SMOOTH).bitrateMbps, 15);
  assert.equal(sunshinePresetFor(undefined).id, SUNSHINE_PRESET_BALANCED);
  assert.equal(sunshinePresetFor('').id, SUNSHINE_PRESET_BALANCED);
  assert.equal(sunshinePresetFor('4k').id, SUNSHINE_PRESET_BALANCED);
  assert.equal(sunshinePresetFor('custom').id, SUNSHINE_PRESET_BALANCED);
  assert.equal(isSunshinePreset(SUNSHINE_PRESET_CUSTOM), true);
  assert.equal(isSunshinePreset('4k'), false);
  assert.equal(isSunshinePreset(undefined), false);
});

test('sunshineFormatsFor: 自动 omits, H.264 sends h264, HEVC sends h264,hevc', () => {
  assert.equal(sunshineFormatsFor(SUNSHINE_CODEC_AUTO), '');
  assert.equal(sunshineFormatsFor(undefined), '');
  assert.equal(sunshineFormatsFor('unknown'), '');
  assert.equal(sunshineFormatsFor(SUNSHINE_CODEC_H264), 'h264');
  assert.equal(sunshineFormatsFor(SUNSHINE_CODEC_HEVC), 'h264,hevc');
  assert.equal(isSunshineCodec(SUNSHINE_CODEC_HEVC), true);
  assert.equal(isSunshineCodec('vp9'), false);
});

test('normalizeSunshineQuality: tier numbers for presets, stored values for custom', () => {
  const preset = normalizeSunshineQuality('hd', undefined, undefined, undefined, undefined,
    undefined);
  assert.deepEqual(preset, {
    preset: 'hd', width: 2560, height: 1440, fps: 60, bitrateMbps: 40, codec: 'auto'
  });
  const custom = normalizeSunshineQuality('custom', 1600, 900, 30, 12, 'hevc');
  assert.deepEqual(custom, {
    preset: 'custom', width: 1600, height: 900, fps: 30, bitrateMbps: 12, codec: 'hevc'
  });
  // Invalid/out-of-range values fall back to the record's own tier (or 均衡),
  // never to something createSession would reject.
  const broken = normalizeSunshineQuality('4k', 0, 99999, -1, 500, 'vp9');
  assert.deepEqual(broken, {
    preset: 'balanced', width: 1920, height: 1080, fps: 60, bitrateMbps: 20, codec: 'auto'
  });
});

test('native quality limits are exposed as validators (form rejects, never clamps)', () => {
  assert.equal(isValidSunshineSize(1), true);
  assert.equal(isValidSunshineSize(4096), true);
  assert.equal(isValidSunshineSize(0), false);
  assert.equal(isValidSunshineSize(4097), false);
  assert.equal(isValidSunshineSize(1920.5), false);
  assert.equal(isValidSunshineFps(60), true);
  assert.equal(isValidSunshineFps(481), false);
  assert.equal(isValidSunshineBitrateMbps(1), true);
  assert.equal(isValidSunshineBitrateMbps(200), true);
  assert.equal(isValidSunshineBitrateMbps(201), false);
});

test('custom quality fields round-trip; presets keep their stored numbers', () => {
  const expected = [entry({
    id: 'csun2', name: 'Sunshine', host: '192.168.50.62', port: '47989',
    protocol: 'sunshine', sunshineApp: 'Desktop',
    sunshinePreset: 'custom', sunshineWidth: 1600, sunshineHeight: 900,
    sunshineFps: 30, sunshineBitrate: 12, sunshineCodec: 'hevc'
  })];
  const text = serializeConnectionRecords(expected);
  assert.deepEqual(parseConnectionRecords(text), expected);
  const uhd = [entry({
    id: 'csun3', host: '10.0.0.3', port: '47989', protocol: 'sunshine',
    sunshinePreset: 'uhd', sunshineWidth: 3840, sunshineHeight: 2160,
    sunshineFps: 60, sunshineBitrate: 80, sunshineCodec: 'h264'
  })];
  assert.deepEqual(parseConnectionRecords(serializeConnectionRecords(uhd)), uhd);
});

test('legacy record without quality fields loads as 均衡 and keeps its id', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'cold', host: '10.0.0.4', port: '47989', protocol: 'sunshine',
      sunshineApp: 'Desktop' }
  ]));
  assert.equal(parsed.length, 1);
  const record = parsed[0];
  assert.equal(record.id, 'cold');
  assert.equal(record.sunshinePreset, SUNSHINE_PRESET_BALANCED);
  assert.equal(record.sunshineWidth, 1920);
  assert.equal(record.sunshineHeight, 1080);
  assert.equal(record.sunshineFps, 60);
  assert.equal(record.sunshineBitrate, 20);
  assert.equal(record.sunshineCodec, SUNSHINE_CODEC_AUTO);
  // Local cursor defaults OFF for every record (the remote cursor stays
  // visible); the recorded host state is "shown" until a session reports
  // otherwise.
  assert.equal(record.sunshineLocalCursor, false);
  assert.equal(record.sunshineHostCursorHidden, false);
});

test('local cursor is enabled only by an explicit true; host state only literal true', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'c1', host: 'a', protocol: 'sunshine', sunshineLocalCursor: 'true' },
    { id: 'c2', host: 'b', protocol: 'sunshine', sunshineLocalCursor: 1 },
    { id: 'c3', host: 'c', protocol: 'sunshine', sunshineLocalCursor: true },
    { id: 'c4', host: 'd', protocol: 'sunshine', sunshineLocalCursor: false },
    { id: 'c5', host: 'e', protocol: 'sunshine', sunshineHostCursorHidden: 'true' },
    { id: 'c6', host: 'f', protocol: 'sunshine', sunshineHostCursorHidden: 1 },
    { id: 'c7', host: 'g', protocol: 'sunshine', sunshineHostCursorHidden: true }
  ]));
  assert.deepEqual(parsed.map((record) => record.sunshineLocalCursor),
    [false, false, true, false, false, false, false]);
  assert.deepEqual(parsed.map((record) => record.sunshineHostCursorHidden),
    [false, false, false, false, false, false, true]);
});

test('local cursor preference and recorded host state round-trip', () => {
  const expected = [entry({
    id: 'csun-cursor', host: '10.0.0.5', port: '47989', protocol: 'sunshine',
    sunshineLocalCursor: true, sunshineHostCursorHidden: true
  })];
  const text = serializeConnectionRecords(expected);
  assert.deepEqual(parseConnectionRecords(text), expected);
  // A second round trip is stable, and both fields are really on disk.
  assert.deepEqual(parseConnectionRecords(serializeConnectionRecords(parseConnectionRecords(text))),
    expected);
  const raw = JSON.parse(text)[0];
  assert.equal(raw.sunshineLocalCursor, true);
  assert.equal(raw.sunshineHostCursorHidden, true);
});

test('audio mute / info panel default OFF: only an explicit true enables them', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'c1', host: 'a', protocol: 'sunshine' },
    { id: 'c2', host: 'b', protocol: 'rdp', audioMuted: 'true', infoPanelVisible: 1 },
    { id: 'c3', host: 'c', protocol: 'vnc', audioMuted: false, infoPanelVisible: true },
    { id: 'c4', host: 'd', protocol: 'sunshine', audioMuted: true, infoPanelVisible: true }
  ]));
  assert.deepEqual(parsed.map((record) => record.audioMuted),
    [false, false, false, true]);
  assert.deepEqual(parsed.map((record) => record.infoPanelVisible),
    [false, false, true, true]);
});

test('audio mute / info panel preference round-trips (explicit true survives)', () => {
  const expected = [
    entry({ id: 'cprefs-on', host: '10.0.0.7', port: '47989', protocol: 'sunshine',
      audioMuted: true, infoPanelVisible: true }),
    entry({ id: 'cprefs-off', host: '10.0.0.8', port: '47989', protocol: 'sunshine' })
  ];
  const text = serializeConnectionRecords(expected);
  assert.deepEqual(parseConnectionRecords(text), expected);
  // A second round trip is stable, and both fields are really on disk.
  assert.deepEqual(parseConnectionRecords(serializeConnectionRecords(parseConnectionRecords(text))),
    expected);
  const raw = JSON.parse(text)[0];
  assert.equal(raw.audioMuted, true);
  assert.equal(raw.infoPanelVisible, true);
});

test('follow-window defaults ON for old records; only a literal false disables it', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'c1', host: 'a', protocol: 'sunshine' },
    { id: 'c2', host: 'b', protocol: 'sunshine', sunshineFollowWindow: 'false' },
    { id: 'c3', host: 'c', protocol: 'sunshine', sunshineFollowWindow: false },
    { id: 'c4', host: 'd', protocol: 'sunshine', sunshineFollowWindow: true }
  ]));
  assert.deepEqual(parsed.map((record) => record.sunshineFollowWindow),
    [true, true, false, true]);
  // Round trip keeps the explicit false and the default true.
  const expected = [
    entry({ id: 'csun-follow-off', host: '10.0.0.6', port: '47989',
      protocol: 'sunshine', sunshineFollowWindow: false }),
    entry({ id: 'csun-follow-on', host: '10.0.0.7', port: '47989',
      protocol: 'sunshine' })
  ];
  const text = serializeConnectionRecords(expected);
  assert.deepEqual(parseConnectionRecords(text), expected);
  assert.deepEqual(parseConnectionRecords(serializeConnectionRecords(parseConnectionRecords(text))),
    expected);
});

test('vsync defaults ON for old records; only a literal false disables it', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'c1', host: 'a', protocol: 'sunshine' },
    { id: 'c2', host: 'b', protocol: 'sunshine', sunshineVsync: 'false' },
    { id: 'c3', host: 'c', protocol: 'sunshine', sunshineVsync: false },
    { id: 'c4', host: 'd', protocol: 'sunshine', sunshineVsync: true }
  ]));
  assert.deepEqual(parsed.map((record) => record.sunshineVsync),
    [true, true, false, true]);
  const expected = [entry({
    id: 'csun-vsync-off', host: '10.0.0.8', port: '47989',
    protocol: 'sunshine', sunshineVsync: false
  })];
  const text = serializeConnectionRecords(expected);
  assert.deepEqual(parseConnectionRecords(text), expected);
  assert.deepEqual(parseConnectionRecords(serializeConnectionRecords(parseConnectionRecords(text))),
    expected);
  assert.equal(JSON.parse(text)[0].sunshineVsync, false);
});

test('RDP touch mode is stored as given; the ON default is applied at read time', () => {
  // The codec is device-form agnostic on purpose: a phone/tablet session reads
  // absent as ON (`!== false`) and a 2in1 reads absent as OFF (`=== true`), so
  // those two rules live in the pages and no record ever gains the field just
  // by being parsed.
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'c1', host: 'a', protocol: 'rdp' },
    { id: 'c2', host: 'b', protocol: 'rdp', rdpTouchMode: 'false' },
    { id: 'c3', host: 'c', protocol: 'rdp', rdpTouchMode: false },
    { id: 'c4', host: 'd', protocol: 'rdp', rdpTouchMode: true },
    { id: 'c5', host: 'e', protocol: 'vnc' }
  ]));
  // No record gains the field just by being read: absent (or malformed) stays
  // absent, and the session's `!== false` read rule supplies the ON default.
  assert.deepEqual(parsed.map((record) => record.rdpTouchMode),
    [undefined, undefined, false, true, undefined]);
  // Round trip keeps every explicit value; only the values actually on disk
  // are written back.
  const expected = [
    entry({ id: 'ctouch-off', host: '10.0.0.6', port: '3389',
      protocol: 'rdp', rdpTouchMode: false }),
    entry({ id: 'ctouch-on', host: '10.0.0.7', port: '3389',
      protocol: 'rdp', rdpTouchMode: true })
  ];
  const text = serializeConnectionRecords(expected);
  assert.deepEqual(parseConnectionRecords(text), expected);
  assert.deepEqual(parseConnectionRecords(serializeConnectionRecords(parseConnectionRecords(text))),
    expected);
  assert.equal(JSON.parse(text)[0].rdpTouchMode, false);
});

test('non-RDP records never gain rdpTouchMode on save', () => {
  // The field is RDP-only: saving any unrelated connection must not add it to
  // the VNC / Sunshine records. A legacy record that already carried a value
  // keeps that value (it is not stripped, just never introduced).
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'cvnc', host: 'a', protocol: 'vnc' },
    { id: 'csun', host: 'b', protocol: 'sunshine' },
    { id: 'clegacy', host: 'c', protocol: 'vnc', rdpTouchMode: false }
  ]));
  assert.equal(parsed[0].rdpTouchMode, undefined);
  assert.equal(parsed[1].rdpTouchMode, undefined);
  assert.equal(parsed[2].rdpTouchMode, false);
  const written = JSON.parse(serializeConnectionRecords(parsed));
  assert.equal(Object.prototype.hasOwnProperty.call(written[0], 'rdpTouchMode'), false);
  assert.equal(Object.prototype.hasOwnProperty.call(written[1], 'rdpTouchMode'), false);
  assert.equal(written[2].rdpTouchMode, false);
  // Idempotent: a second write is byte-identical.
  const once = serializeConnectionRecords(parsed);
  const twice = serializeConnectionRecords(parseConnectionRecords(once));
  assert.equal(twice, once);
});

test('orientation: only portrait/landscape survive; illegal values are dropped', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'c1', host: 'a', orientation: 'portrait' },
    { id: 'c2', host: 'b', orientation: 'landscape' },
    { id: 'c3', host: 'c', orientation: 'horizontal' },
    { id: 'c4', host: 'd', orientation: 'PORTRAIT' },
    { id: 'c5', host: 'e', orientation: 1 },
    { id: 'c6', host: 'f', orientation: null },
    { id: 'c7', host: 'g' }
  ]));
  assert.deepEqual(parsed.map((record) => record.orientation),
    ['portrait', 'landscape', undefined, undefined, undefined, undefined, undefined]);
  // Illegal / absent values are not echoed back: the written record must not
  // grow an orientation field just because it was parsed.
  const written = JSON.parse(serializeConnectionRecords(parsed));
  assert.equal(written[0].orientation, 'portrait');
  assert.equal(written[1].orientation, 'landscape');
  for (let i = 2; i < written.length; i++) {
    assert.equal(Object.prototype.hasOwnProperty.call(written[i], 'orientation'), false);
  }
});

test('orientation round-trips on the connection; never chosen stays absent', () => {
  const expected = [
    entry({ id: 'corient-p', host: '10.0.0.9', orientation: 'portrait' }),
    entry({ id: 'corient-l', host: '10.0.0.10', orientation: 'landscape' }),
    entry({ id: 'corient-none', host: '10.0.0.11' })
  ];
  const text = serializeConnectionRecords(expected);
  assert.deepEqual(parseConnectionRecords(text), expected);
  assert.deepEqual(parseConnectionRecords(serializeConnectionRecords(parseConnectionRecords(text))),
    expected);
  // The never-chosen record keeps the field off disk; the chosen ones keep it.
  const raw = JSON.parse(text);
  assert.equal(raw[0].orientation, 'portrait');
  assert.equal(raw[1].orientation, 'landscape');
  assert.equal(Object.prototype.hasOwnProperty.call(raw[2], 'orientation'), false);
  // Idempotent: a second write is byte-identical.
  const once = serializeConnectionRecords(parseConnectionRecords(text));
  const twice = serializeConnectionRecords(parseConnectionRecords(once));
  assert.equal(twice, once);
});

test('username/domain default to empty string and reject non-strings', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'c1', host: 'a', protocol: 'rdp' },
    { id: 'c2', host: 'b', protocol: 'rdp', username: 42, domain: null },
    { id: 'c3', host: 'c', protocol: 'rdp', username: '', domain: '' }
  ]));
  assert.equal(parsed[0].username, '');
  assert.equal(parsed[0].domain, '');
  assert.equal(parsed[1].username, '');
  assert.equal(parsed[1].domain, '');
  assert.equal(parsed[2].username, '');
});

test('group/lastConnectedAt are new-format only (legacy records drop them)', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { host: 'legacy', port: '5901', group: 'old-group', lastConnectedAt: 12345 },
    { id: 'cnew', host: 'new', port: '5901', group: 7, lastConnectedAt: -1 },
    { id: 'cnew2', host: 'new2', port: '5901', group: 'kept', lastConnectedAt: 0 }
  ]));
  assert.equal(parsed[0].group, '');
  assert.equal(parsed[0].lastConnectedAt, 0);
  assert.equal(parsed[1].group, '');
  assert.equal(parsed[1].lastConnectedAt, 0);
  assert.equal(parsed[2].group, 'kept');
  assert.equal(parsed[2].lastConnectedAt, 0);
});

test('missing name falls back to the host', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'c1', host: 'name-fallback', port: '5901' },
    { id: 'c2', host: 'kept-host', port: '5901', name: '' }
  ]));
  assert.equal(parsed[0].name, 'name-fallback');
  assert.equal(parsed[1].name, 'kept-host');
});

test('records without a usable host are skipped; invalid/empty input yields []', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { host: '', port: '5901' },
    { name: 'no host' },
    { host: 42, port: '5901' },
    { host: 'valid.test', port: '5901' }
  ]));
  assert.equal(parsed.length, 1);
  assert.equal(parsed[0].host, 'valid.test');

  assert.deepEqual(parseConnectionRecords(''), []);
  assert.deepEqual(parseConnectionRecords('   \n\t '), []);
  assert.deepEqual(parseConnectionRecords('{"host":"single-object"}'), []);
});

test('non-object entries (null/number/string) are skipped, not fatal (whole list survives)', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    null,
    42,
    'not-a-record',
    true,
    [],
    {},
    { name: 'no host' },
    { id: 'cok', name: 'kept', host: 'ok.test', port: '5901' }
  ]));
  assert.equal(parsed.length, 1);
  assert.equal(parsed[0].id, 'cok');
  assert.equal(parsed[0].name, 'kept');
  assert.equal(parsed[0].host, 'ok.test');

  // All-bad input returns [] instead of throwing: a single bad entry used to
  // make parseConnectionRecords throw and loadConnections wipe the whole list.
  assert.deepEqual(parseConnectionRecords(JSON.stringify([null, 1, 'x', false, {}, []])), []);
});

test('savePassword/noPassword are booleans, only literal true is true', () => {
  const parsed = parseConnectionRecords(JSON.stringify([
    { id: 'c1', host: 'a', savePassword: 'yes', noPassword: 1 },
    { id: 'c2', host: 'b', savePassword: true, noPassword: false }
  ]));
  assert.equal(parsed[0].savePassword, false);
  assert.equal(parsed[0].noPassword, false);
  assert.equal(parsed[1].savePassword, true);
  assert.equal(parsed[1].noPassword, false);
});

// ---------------------------------------------------------------------------
// Serialization (the exact connections.json write path)
// ---------------------------------------------------------------------------

test('serialize -> parse round-trips every persisted field (F8 regression)', () => {
  const expected = [
    entry({ id: 'c1', name: 'VNC', host: '10.0.0.1', port: '5901', group: '组A',
      savePassword: true, lastConnectedAt: 1729000000000, protocol: 'vnc' }),
    entry({ id: 'c2', name: 'RDP', host: '10.0.0.2', port: '3389', group: '组B',
      noPassword: true, lastConnectedAt: 1729000000001, protocol: 'rdp',
      username: 'user', domain: 'DOMAIN' })
  ];
  const text = serializeConnectionRecords(expected);
  assert.ok(text.startsWith('['));
  assert.deepEqual(parseConnectionRecords(text), expected);
  // A second round trip is stable (no field is dropped on save).
  assert.deepEqual(parseConnectionRecords(serializeConnectionRecords(parseConnectionRecords(text))), expected);
});

test('serialized connection data never contains a password field', () => {
  const text = serializeConnectionRecords([entry({ id: 'c1', savePassword: true })]);
  const raw = JSON.parse(text)[0];
  assert.equal(Object.prototype.hasOwnProperty.call(raw, 'password'), false);
  assert.equal(raw.savePassword, true);
});

// ---------------------------------------------------------------------------
// Protocol key namespaces: fingerprint pin and password alias
// ---------------------------------------------------------------------------

test('pinKeyFor: VNC keeps host:port, RDP is namespaced rdp:host:port', () => {
  assert.equal(pinKeyFor(entry({ protocol: 'vnc', host: '192.168.50.62', port: '5901' })),
    '192.168.50.62:5901');
  assert.equal(pinKeyFor(entry({ protocol: 'rdp', host: '192.168.50.62', port: '5901' })),
    'rdp:192.168.50.62:5901');
});

test('VNC and RDP on the same host:port get different pin keys (no trust clash)', () => {
  const vnc = entry({ protocol: 'vnc', host: 'host.test', port: '5901' });
  const rdp = entry({ protocol: 'rdp', host: 'host.test', port: '5901' });
  assert.notEqual(pinKeyFor(vnc), pinKeyFor(rdp));
});

test('passwordAliasFor: VNC keeps legacy tianguan:host:port, RDP is tianguan:rdp:host:port', () => {
  const vnc = entry({ protocol: 'vnc', host: '192.168.50.62', port: '5901' });
  const rdp = entry({ protocol: 'rdp', host: '192.168.50.62', port: '5901' });
  assert.equal(passwordAliasFor(vnc), 'tianguan:192.168.50.62:5901');
  assert.equal(passwordAliasFor(rdp), 'tianguan:rdp:192.168.50.62:5901');
  assert.notEqual(passwordAliasFor(vnc), passwordAliasFor(rdp));
});

test('password alias and pin key are namespaced independently per protocol', () => {
  const rdp = entry({ protocol: 'rdp', host: 'h', port: '3389' });
  assert.equal(pinKeyFor(rdp), 'rdp:h:3389');
  assert.equal(passwordAliasFor(rdp), 'tianguan:rdp:h:3389');
  const vnc = entry({ protocol: 'vnc', host: 'h', port: '5901' });
  assert.equal(pinKeyFor(vnc), 'h:5901');
  assert.equal(passwordAliasFor(vnc), 'tianguan:h:5901');
});

test('Sunshine pins/passwords never share a VNC/RDP key on the same host:port', () => {
  const host = '192.168.50.62';
  const port = '47989';
  const sunshine = entry({ protocol: 'sunshine', host: host, port: port });
  // Sunshine is pinned natively inside sunshineStateDir: its keys are a guard
  // namespace, never a VNC/RDP trust anchor or password alias.
  assert.equal(pinKeyFor(sunshine), 'sunshine:' + host + ':' + port);
  assert.equal(passwordAliasFor(sunshine), 'tianguan:sunshine:' + host + ':' + port);
  const vnc = entry({ protocol: 'vnc', host: host, port: port });
  const rdp = entry({ protocol: 'rdp', host: host, port: port });
  assert.notEqual(pinKeyFor(sunshine), pinKeyFor(vnc));
  assert.notEqual(pinKeyFor(sunshine), pinKeyFor(rdp));
  assert.notEqual(passwordAliasFor(sunshine), passwordAliasFor(vnc));
  assert.notEqual(passwordAliasFor(sunshine), passwordAliasFor(rdp));
});

// ---------------------------------------------------------------------------
// Constants and id helpers
// ---------------------------------------------------------------------------

test('defaultPortFor: RDP 3389, Sunshine 47989, VNC/unknown 5901', () => {
  assert.equal(defaultPortFor('rdp'), '3389');
  assert.equal(defaultPortFor('sunshine'), '47989');
  assert.equal(defaultPortFor('vnc'), '5901');
  assert.equal(defaultPortFor(''), '5901');
  assert.equal(defaultPortFor('ssh'), '5901');
  assert.equal(DEFAULT_PORT, '5901');
  assert.equal(DEFAULT_RDP_PORT, '3389');
  assert.equal(DEFAULT_SUNSHINE_PORT, '47989');
  assert.equal(UNGROUPED, '未分组');
});

test('connectionIdOf builds the legacy host:port identity', () => {
  assert.equal(connectionIdOf('10.0.0.1', '5901'), '10.0.0.1:5901');
  assert.equal(connectionIdOf('h', ''), 'h:');
});

test('newConnectionId returns opaque unique ids, not host:port', () => {
  const ids = new Set();
  for (let i = 0; i < 100; i++) {
    const id = newConnectionId();
    assert.ok(id.length > 0);
    assert.equal(id.charAt(0), 'c');
    assert.equal(id.includes(':'), false);
    ids.add(id);
  }
  assert.equal(ids.size, 100);
});

// ---------------------------------------------------------------------------
// Sunshine virtual-display mode selection (model/SunshineResolutions.ets)
// ---------------------------------------------------------------------------

const {
  SUNSHINE_MODE_GROUPS, SUNSHINE_MODE_PIXEL_CAP, selectSunshineMode
} = resolutions;

/** '1920x1080' for readable assertions. */
function modeText(mode) {
  return `${mode.width}x${mode.height}`;
}

test('Sunshine mode table covers every host mode (74 entries, 14 ratio families)', () => {
  assert.equal(SUNSHINE_MODE_GROUPS.length, 14);
  let count = 0;
  for (const group of SUNSHINE_MODE_GROUPS) {
    count += group.modes.length;
  }
  assert.equal(count, 74);
  // The pixel budget is 3840x2160.
  assert.equal(SUNSHINE_MODE_PIXEL_CAP, 3840 * 2160);
});

test('PC window 1620x1024 snaps to the 16:10 mode closest in height', () => {
  assert.equal(modeText(selectSunshineMode(1620, 1024)), '1680x1050');
});

test('2-in-1 fullscreen 3000x2000 maps to the 3:2 mode of the same size', () => {
  assert.equal(modeText(selectSunshineMode(3000, 2000)), '3000x2000');
});

test('1920x1080 stays on the 16:9 mode of the same size', () => {
  assert.equal(modeText(selectSunshineMode(1920, 1080)), '1920x1080');
});

test('ultrawide window 3840x1640 snaps to the 21:9 mode 3440x1440', () => {
  assert.equal(modeText(selectSunshineMode(3840, 1640)), '3440x1440');
});

test('portrait 1600x2560 keeps the portrait 10:16 mode 1600x2560', () => {
  assert.equal(modeText(selectSunshineMode(1600, 2560)), '1600x2560');
});

test('phone fullscreen 1316x2832 snaps to the closest portrait phone mode', () => {
  // 1260x2720 leaves only 0.3% black bars and is scaled 1.04x; 1080x2340 would
  // leave 0.7% bars but be blown up 1.21x, so the score picks 1260x2720.
  assert.equal(modeText(selectSunshineMode(1316, 2832)), '1260x2720');
  // Same orientation is enforced: a phone window never gets a landscape mode.
  const portrait = selectSunshineMode(1316, 2832);
  assert.ok(portrait.height > portrait.width);
});

test('over-budget modes are excluded before scoring (cap 3840x2160 px)', () => {
  // 16:9 window above the budget: 5120x2880 is excluded up front, so the best
  // remaining candidate is the 3840x2160 16:9 mode (zero bars, scale 1.56).
  assert.equal(modeText(selectSunshineMode(6000, 3375)), '3840x2160');
  assert.ok(3840 * 2160 <= SUNSHINE_MODE_PIXEL_CAP);
  // A huge 4:3 window: the 4:3 4096x3072 is over budget, and among the modes
  // that remain the 2732x2048 tablet mode fits 4:3 almost exactly with the
  // lowest scale penalty, so it beats 2048x1536 (which would be a 2.4x blow-up).
  assert.equal(modeText(selectSunshineMode(5000, 3750)), '2732x2048');
  // Whatever the window, the pick never exceeds the pixel budget.
  for (const [w, h] of [[8000, 4500], [7000, 7000], [9000, 4000]]) {
    const mode = selectSunshineMode(w, h);
    assert.ok(mode.width * mode.height <= SUNSHINE_MODE_PIXEL_CAP,
      `${modeText(mode)} is over the pixel cap`);
  }
});

test('invalid window sizes fall back to 1920x1080', () => {
  assert.equal(modeText(selectSunshineMode(0, 0)), '1920x1080');
  assert.equal(modeText(selectSunshineMode(-10, 100)), '1920x1080');
  assert.equal(modeText(selectSunshineMode(Number.NaN, 1080)), '1920x1080');
});

// ---------------------------------------------------------------------------
// Presented-picture geometry (model/PictureGeometry.ets): the system pointer is
// hidden exactly when the point is on the picture, so the black bars keep it.
// ---------------------------------------------------------------------------

const { containGeometry, pointInPicture, remotePointInPicture, hidesSystemPointer } = picture;

test('contain geometry: 1920x1080 frame in a 2000x1000 area is pillarboxed', () => {
  const geometry = containGeometry(1920, 1080, 2000, 1000);
  assert.ok(geometry !== undefined);
  assert.equal(geometry.height, 1000);
  assert.ok(Math.abs(geometry.width - 1777.7778) < 0.001);
  assert.ok(Math.abs(geometry.left - 111.1111) < 0.001);
  assert.equal(geometry.top, 0);
});

test('pointer on a black bar does NOT hide the cursor; on the picture it does', () => {
  const geometry = containGeometry(1920, 1080, 2000, 1000);
  // Left / right pillarbox: the system pointer must stay visible.
  assert.equal(pointInPicture(0, 500, geometry), false);
  assert.equal(pointInPicture(111, 500, geometry), false);
  assert.equal(pointInPicture(1999, 500, geometry), false);
  // Just inside the picture: the remote cursor takes over.
  assert.equal(pointInPicture(112, 500, geometry), true);
  assert.equal(pointInPicture(1000, 500, geometry), true);
  // 16:9 frame in a 3:2 window is letterboxed instead (top / bottom bars).
  const letterbox = containGeometry(1920, 1080, 3000, 2000);
  assert.equal(pointInPicture(1500, 10, letterbox), false);
  assert.equal(pointInPicture(1500, 1000, letterbox), true);
  assert.equal(pointInPicture(1500, 1999, letterbox), false);
});

test('remotePointInPicture maps only inside the picture (sendPointer geometry)', () => {
  const geometry = containGeometry(1920, 1080, 2000, 1000);
  assert.deepEqual(remotePointInPicture(1000, 500, geometry), [960, 540]);
  assert.deepEqual(remotePointInPicture(0, 500, geometry), [-1, -1]);
  assert.deepEqual(remotePointInPicture(1999, 500, geometry), [-1, -1]);
});

test('degenerate geometry (not connected / no frame) never reports on-picture', () => {
  assert.equal(containGeometry(0, 1080, 2000, 1000), undefined);
  assert.equal(containGeometry(1920, 1080, 0, 0), undefined);
  assert.equal(containGeometry(Number.NaN, 1080, 2000, 1000), undefined);
  // No picture => the caller keeps the system pointer visible.
  assert.equal(pointInPicture(10, 10, undefined), false);
  const geometry = containGeometry(1920, 1080, 2000, 1000);
  assert.equal(pointInPicture(Number.NaN, 500, geometry), false);
  assert.equal(pointInPicture(1000, Number.NaN, geometry), false);
});

test('local-cursor mode keeps the system pointer visible even on the picture', () => {
  // Normal mode: hidden on the picture, visible on the black bars.
  assert.equal(hidesSystemPointer(true, false), true);
  assert.equal(hidesSystemPointer(false, false), false);
  // Local-cursor mode (Sunshine 本地光标): this client shows its own pointer as
  // the cursor, so it must stay visible everywhere. The host cursor is a
  // separate (远端光标) switch and does not change this rule.
  assert.equal(hidesSystemPointer(true, true), false);
  assert.equal(hidesSystemPointer(false, true), false);
});

// ---------------------------------------------------------------------------

test('4-item fan: 118 deg, evenly spaced, narrow 2-item sub-fan', () => {
  const { bubbleMenuAnglesFor, bubbleMenuSpanFor } = bubbleMenu;
  assert.equal(bubbleMenuSpanFor(4, false), 118);
  const angles = bubbleMenuAnglesFor(4, 0, 118)
    .map((angle) => Math.round(angle * 1000) / 1000);
  assert.deepEqual(angles, [-59, -19.667, 19.667, 59]);
  // The 2-item sub-fan keeps the narrow 90° span (+-45°); bigger sub-fans
  // (3 items: 信息面板 + 横竖屏 on VNC, 4/5 items: Sunshine with 音频) fall back
  // to the main-fan spans so the extra buttons keep their spacing.
  assert.equal(bubbleMenuSpanFor(2, true), 90);
  assert.equal(bubbleMenuSpanFor(3, true), 110);
  assert.equal(bubbleMenuSpanFor(4, true), 118);
  // The historical 2-item layout is unchanged (+-span/2).
  assert.deepEqual(bubbleMenuAnglesFor(2, 90, 110), [35, 145]);
});

test('settings submenu list and the main entry that owns it', () => {
  const { settingsSubmenuEntries, mainBubbleMenuEntries } = bubbleMenu;
  // 音频 sits between the cursor switches and 信息面板; only Sunshine and RDP
  // sessions have audio, VNC never shows it. 本地光标 is a 2in1-only entry (the
  // switch only hides the SYSTEM pointer, which a phone/tablet does not have), so
  // the second argument is the page's pcUi flag. The six protocol x form layouts.
  const subPcSun = settingsSubmenuEntries(true, true, true, false);
  assert.deepEqual(subPcSun.map((entry) => entry.id),
    ['local-cursor', 'remote-cursor', 'audio', 'record', 'info-panel']);
  assert.deepEqual(subPcSun.map((entry) => entry.label),
    ['本地光标', '远端光标', '音频', '录屏', '信息面板']);
  assert.equal(subPcSun.length, 5);
  const subPcRdp = settingsSubmenuEntries(false, true, true, false);
  assert.deepEqual(subPcRdp.map((entry) => entry.id),
    ['audio', 'record', 'info-panel']);
  assert.deepEqual(subPcRdp.map((entry) => entry.label),
    ['音频', '录屏', '信息面板']);
  assert.equal(subPcRdp.length, 3);
  const subPcVnc = settingsSubmenuEntries(false, true, false, false);
  assert.deepEqual(subPcVnc.map((entry) => entry.id), ['record', 'info-panel']);
  assert.deepEqual(subPcVnc.map((entry) => entry.label), ['录屏', '信息面板']);
  assert.equal(subPcVnc.length, 2);
  // A phone appends 横竖屏 after 信息面板 and never gets 本地光标.
  const subPhoneSun = settingsSubmenuEntries(true, false, true, true);
  assert.deepEqual(subPhoneSun.map((entry) => entry.id),
    ['remote-cursor', 'audio', 'record', 'info-panel', 'rotate']);
  assert.deepEqual(subPhoneSun.map((entry) => entry.label),
    ['远端光标', '音频', '录屏', '信息面板', '横竖屏']);
  assert.equal(subPhoneSun.length, 5);
  const subPhoneRdp = settingsSubmenuEntries(false, false, true, true);
  assert.deepEqual(subPhoneRdp.map((entry) => entry.id),
    ['audio', 'record', 'info-panel', 'rotate']);
  assert.deepEqual(subPhoneRdp.map((entry) => entry.label),
    ['音频', '录屏', '信息面板', '横竖屏']);
  assert.equal(subPhoneRdp.length, 4);
  // RDP on a phone/tablet adds 触控屏 between 信息面板 and 横竖屏.
  const subPhoneRdpTouch = settingsSubmenuEntries(false, false, true, true, true);
  assert.deepEqual(subPhoneRdpTouch.map((entry) => entry.id),
    ['audio', 'record', 'info-panel', 'touch-mode', 'rotate']);
  assert.deepEqual(subPhoneRdpTouch.map((entry) => entry.label),
    ['音频', '录屏', '信息面板', '触控屏', '横竖屏']);
  assert.equal(subPhoneRdpTouch.length, 5);
  const phoneRdpTouch = mainBubbleMenuEntries(false, true, false, true, true,
    false, true);
  assert.deepEqual(phoneRdpTouch[1].children.map((entry) => entry.id),
    ['audio', 'record', 'info-panel', 'touch-mode', 'rotate']);
  // A 2in1 RDP session gets it too: the page passes the session protocol, so
  // the entry appears on every device form (after 信息面板, no 横竖屏 there).
  const subPcRdpTouch = settingsSubmenuEntries(false, true, true, false, true);
  assert.deepEqual(subPcRdpTouch.map((entry) => entry.id),
    ['audio', 'record', 'info-panel', 'touch-mode']);
  assert.deepEqual(subPcRdpTouch.map((entry) => entry.label),
    ['音频', '录屏', '信息面板', '触控屏']);
  const pcRdpTouch = mainBubbleMenuEntries(true, false, false, true, false, true,
    true);
  assert.deepEqual(pcRdpTouch.map((entry) => entry.id),
    ['fullscreen', 'settings']);
  assert.deepEqual(pcRdpTouch[1].children.map((entry) => entry.id),
    ['audio', 'record', 'info-panel', 'touch-mode']);
  // A non-RDP session never gets it (the page passes showTouchMode=false).
  assert.equal(settingsSubmenuEntries(false, true, true, false, false)
    .some((entry) => entry.id === 'touch-mode'), false);
  const subPhoneVnc = settingsSubmenuEntries(false, false, false, true);
  assert.deepEqual(subPhoneVnc.map((entry) => entry.id),
    ['record', 'info-panel', 'rotate']);
  assert.deepEqual(subPhoneVnc.map((entry) => entry.label),
    ['录屏', '信息面板', '横竖屏']);
  assert.equal(subPhoneVnc.length, 3);

  // Sunshine PC main fan: [全屏, 粘贴到远端, 设置 ▸] (no 键盘 on the 2in1,
  // no 关闭). The 粘贴到远端 entry types the local clipboard text into the
  // remote, so it appears only on the 2in1 and only on Sunshine.
  const pcSun = mainBubbleMenuEntries(true, false, true, true);
  assert.deepEqual(pcSun.map((entry) => entry.id),
    ['fullscreen', 'paste-remote', 'settings']);
  assert.deepEqual(pcSun.map((entry) => entry.label),
    ['全屏', '粘贴到远端', '设置 ▸']);
  assert.deepEqual(pcSun[2].children.map((entry) => entry.id),
    ['local-cursor', 'remote-cursor', 'audio', 'record', 'info-panel']);
  // VNC PC: same main fan, but the sub-fan holds only 录屏 + the info panel.
  const pcVnc = mainBubbleMenuEntries(true, false, false, false);
  assert.deepEqual(pcVnc.map((entry) => entry.id), ['fullscreen', 'settings']);
  assert.deepEqual(pcVnc[1].children.map((entry) => entry.id),
    ['record', 'info-panel']);
  // Phone (Sunshine): 键盘 + 设置, no 全屏, and 横竖屏 joins the sub-fan.
  const phoneSun = mainBubbleMenuEntries(false, true, true, true);
  assert.deepEqual(phoneSun.map((entry) => entry.id), ['keyboard', 'settings']);
  assert.deepEqual(phoneSun.map((entry) => entry.label), ['键盘', '设置 ▸']);
  assert.deepEqual(phoneSun[1].children.map((entry) => entry.id),
    ['remote-cursor', 'audio', 'record', 'info-panel', 'rotate']);
  assert.deepEqual(phoneSun[1].children.map((entry) => entry.label),
    ['远端光标', '音频', '录屏', '信息面板', '横竖屏']);
  // Phone VNC: sub-fan is the info panel + 横竖屏.
  assert.deepEqual(mainBubbleMenuEntries(false, true, false, false)[1].children
    .map((entry) => entry.id), ['record', 'info-panel', 'rotate']);
  // Tablet (neither PC nor phone UI): 键盘 + 全屏 + 设置.
  const tabletSun = mainBubbleMenuEntries(false, false, true, true);
  assert.deepEqual(tabletSun.map((entry) => entry.id),
    ['keyboard', 'fullscreen', 'settings']);
  assert.deepEqual(tabletSun.map((entry) => entry.label),
    ['键盘', '全屏', '设置 ▸']);
  assert.deepEqual(tabletSun[2].children.map((entry) => entry.id),
    ['remote-cursor', 'audio', 'record', 'info-panel']);
  // 最小化 / 主列表 / 关闭 are gone from every main fan: the phone disconnects
  // with the system back key, the PC uses its title bar and 全屏.
  for (const mainFan of [pcSun, pcVnc, phoneSun, tabletSun]) {
    for (const removed of ['minimize', 'main-list', 'disconnect']) {
      assert.equal(mainFan.some((entry) => entry.id === removed), false, removed);
    }
  }
});

test('4-item Sunshine sub-fan (2in1: with 本地光标, phone: with 横竖屏): no overlap', () => {
  const { bubbleMenuAnglesFor, bubbleMenuSpanFor } = bubbleMenu;
  // Page geometry: Remote.ets BUBBLE_MENU_RADIUS_LARGE_VP /
  // BUBBLE_MENU_BUTTON_LARGE_VP. The widest settings sub-fan is now four items
  // (2in1 Sunshine: 本地光标 + 远端光标 + 音频 + 信息面板; phone Sunshine:
  // 远端光标 + 音频 + 信息面板 + 横竖屏), which still takes the large fan.
  const BUBBLE_MENU_RADIUS_LARGE_VP = 112;
  const BUBBLE_MENU_BUTTON_LARGE_VP = 50;
  assert.equal(bubbleMenuSpanFor(4, true), 118);
  const angles = bubbleMenuAnglesFor(4, 0, 118)
    .map((angle) => Math.round(angle * 1000) / 1000);
  assert.deepEqual(angles, [-59, -19.667, 19.667, 59]);
  // Adjacent button centres sit on a circle of radius 112 vp: chord =
  // 2 * R * sin(step / 2), step = 118 / 3 >= the 50 vp button diameter, so
  // neighbouring buttons never overlap.
  const stepRadians = (118 / (angles.length - 1)) * Math.PI / 180;
  const distance = 2 * BUBBLE_MENU_RADIUS_LARGE_VP * Math.sin(stepRadians / 2);
  assert.ok(distance >= BUBBLE_MENU_BUTTON_LARGE_VP,
    `adjacent buttons overlap: ${distance} < ${BUBBLE_MENU_BUTTON_LARGE_VP}`);
});

test('menu symbols map to existing sys.symbol names', () => {
  const { MENU_SYMBOL_NAMES, menuSymbolName } = bubbleMenu;
  // The SDK's symbol table is the source of truth the resource compiler uses.
  const resourcePath = path.join(SDK_ROOT,
    'sdk/default/openharmony/ets/build-tools/ets-loader/sysResource.js');
  const text = fs.readFileSync(resourcePath, 'utf8');
  const start = text.indexOf('symbol: {');
  assert.ok(start >= 0, 'symbol table not found in sysResource.js');
  let depth = 0;
  let end = -1;
  for (let i = start + 'symbol: '.length; i < text.length; i++) {
    if (text[i] === '{') {
      depth += 1;
    } else if (text[i] === '}') {
      depth -= 1;
      if (depth === 0) {
        end = i;
        break;
      }
    }
  }
  assert.ok(end > start, 'unterminated symbol table');
  const names = new Set([...text.slice(start, end + 1)
    .matchAll(/([A-Za-z0-9_]+)\s*:\s*\d+/g)].map((m) => m[1]));
  assert.ok(names.size > 1000, `unexpected symbol table size ${names.size}`);

  // The chosen mapping (semantic substitutions where the ideal name is absent).
  const expected = {
    'keyboard': 'keyboard',
    'settings': 'gearshape',
    'info-panel': 'info_circle',
    'rotate': 'rectangle_portrait_rotate',
    'touch-mode': 'hand_tap',
    'local-cursor': 'arrow_up_left',
    'remote-cursor': 'mouse_fill',
    'audio': 'speaker_wave_2',
    'record': 'record_circle',
    'paste-remote': 'text_clipboard'
  };
  for (const [action, name] of Object.entries(expected)) {
    assert.equal(menuSymbolName(action, false), name, action);
    assert.equal(MENU_SYMBOL_NAMES[action], name, action);
    assert.ok(names.has(name), `sys.symbol.${name} missing from sysResource.js`);
  }
  // The removed main-fan actions no longer carry an icon of their own.
  for (const removed of ['minimize', 'main-list', 'disconnect']) {
    assert.equal(MENU_SYMBOL_NAMES[removed], undefined, removed);
  }
  // 全屏 toggles between the two fullscreen symbols.
  assert.equal(menuSymbolName('fullscreen', false), 'fullscreen');
  assert.equal(menuSymbolName('fullscreen', true), 'exit_full_screen');
  assert.ok(names.has('fullscreen'), 'sys.symbol.fullscreen missing');
  assert.ok(names.has('exit_full_screen'), 'sys.symbol.exit_full_screen missing');
  // 音频: ON uses the playing speaker, muted the crossed-out one; the third
  // parameter defaults to OFF so the fullscreen calls above stay unchanged.
  assert.equal(MENU_SYMBOL_NAMES.audio, 'speaker_wave_2');
  assert.equal(menuSymbolName('audio', false, false), 'speaker_wave_2');
  assert.equal(menuSymbolName('audio', false, true), 'speaker_slash');
  assert.ok(names.has('speaker_wave_2'), 'sys.symbol.speaker_wave_2 missing');
  assert.ok(names.has('speaker_slash'), 'sys.symbol.speaker_slash missing');
  // The two cursor switches must stay visually distinguishable.
  assert.notEqual(menuSymbolName('local-cursor', false),
    menuSymbolName('remote-cursor', false));
  // An unknown action still returns a valid symbol (the page's fallback).
  assert.ok(names.has(menuSymbolName('unknown-action', false)));
});

test('gamepad key codes are the D-pad and controller button ranges', () => {
  const { isGamepadKeyCode } = gamepad;
  // D-pad 2012..2015, controller buttons 2301..2315 and the trigger artefact
  // 10167 (KEYCODE_INVALID) are all intercepted.
  for (const code of [2012, 2013, 2014, 2015, 2301, 2307, 2312, 2315, 10167]) {
    assert.equal(isGamepadKeyCode(code), true, `code ${code}`);
  }
  // Neighbouring, keyboard and unrelated codes are not gamepad keys.
  for (const code of [0, 2000, 2011, 2016, 2017, 2300, 2316, 2320, 2400]) {
    assert.equal(isGamepadKeyCode(code), false, `code ${code}`);
  }
});

test('a key from an already-known gamepad device is probed as a gamepad key', () => {
  const { isGamepadDeviceKey, isGamepadProbeKey } = gamepad;
  const known = [42, 77];
  assert.equal(isGamepadDeviceKey(42, known), true);
  assert.equal(isGamepadDeviceKey(99, known), false);
  // Any key from the known device is intercepted, even outside the ranges.
  assert.equal(isGamepadProbeKey(2017, 42, known), true);
  // A range key is intercepted on the first sighting of its device.
  assert.equal(isGamepadProbeKey(2301, 7, known), true);
  // A keyboard key from an unknown device keeps its normal path.
  assert.equal(isGamepadProbeKey(2017, 7, known), false);
});

test('D-pad codes alone do not identify an unknown device as a gamepad', () => {
  const { isGamepadProbeKey } = gamepad;
  const known = [42];
  // Physical keyboard arrow keys share 2012..2015 with the controller D-pad: an
  // unknown device's arrow keys must keep the normal forwarding path.
  for (const code of [2012, 2013, 2014, 2015]) {
    assert.equal(isGamepadProbeKey(code, 7, known), false, `unknown code ${code}`);
    assert.equal(isGamepadProbeKey(code, 42, known), true, `known code ${code}`);
  }
  // Controller-only codes identify their unknown device immediately.
  assert.equal(isGamepadProbeKey(2301, 7, known), true);
  assert.equal(isGamepadProbeKey(10167, 7, known), true);
});

test('only controller-only key codes identify a gamepad device', () => {
  const { isGamepadIdentifyKey } = gamepad;
  for (const code of [2301, 2307, 2312, 2315, 10167]) {
    assert.equal(isGamepadIdentifyKey(code), true, `code ${code}`);
  }
  // D-pad codes, neighbouring ranges and the trigger artefact's neighbours are
  // not identification keys.
  for (const code of [0, 2000, 2011, 2012, 2013, 2014, 2015, 2016, 2017, 2300, 2316,
    2320, 10166, 10168]) {
    assert.equal(isGamepadIdentifyKey(code), false, `code ${code}`);
  }
});

test('a keyboard key from a marked gamepad device unmarks that device', () => {
  const { shouldUnmarkGamepadDevice } = gamepad;
  // A marked device emitting a mapped keyboard key (e.g. KEYCODE_A) is unmarked.
  assert.equal(shouldUnmarkGamepadDevice(2017, true, true), true);
  // D-pad codes stay gamepad keys even when the device is marked.
  assert.equal(shouldUnmarkGamepadDevice(2012, true, true), false);
  // A non-gamepad key that a keyboard cannot produce (not in KEYCODE_KEYSYM)
  // does not unmark the device either.
  assert.equal(shouldUnmarkGamepadDevice(2500, true, false), false);
  // An unmarked device is never "unmarked".
  assert.equal(shouldUnmarkGamepadDevice(2017, false, true), false);
});

test('gamepad key codes map to Moonlight button bits', () => {
  const { gamepadButtonMask } = gamepadState;
  assert.equal(gamepadButtonMask(2301), 0x1000); // A
  assert.equal(gamepadButtonMask(2302), 0x2000); // B
  assert.equal(gamepadButtonMask(2304), 0x4000); // X
  assert.equal(gamepadButtonMask(2305), 0x8000); // Y
  assert.equal(gamepadButtonMask(2307), 0x0100); // LB
  assert.equal(gamepadButtonMask(2308), 0x0200); // RB
  assert.equal(gamepadButtonMask(2311), 0x0020); // BACK
  assert.equal(gamepadButtonMask(2312), 0x0010); // PLAY
  assert.equal(gamepadButtonMask(2313), 0x0400); // SPECIAL
  assert.equal(gamepadButtonMask(2314), 0x0040); // LS
  assert.equal(gamepadButtonMask(2315), 0x0080); // RS
  assert.equal(gamepadButtonMask(2012), 0x0001); // UP
  assert.equal(gamepadButtonMask(2013), 0x0002); // DOWN
  assert.equal(gamepadButtonMask(2014), 0x0004); // LEFT
  assert.equal(gamepadButtonMask(2015), 0x0008); // RIGHT
  // The trigger artefact is intercepted but maps to no button.
  assert.equal(gamepadButtonMask(10167), 0);
  assert.equal(gamepadButtonMask(2016), 0);
});

test('gamepad stick deadzone is radial 12% and rescales to full scale', () => {
  const { stickToInt16 } = gamepadState;
  assert.deepEqual(stickToInt16(0, 0), { x: 0, y: 0 });
  // magnitude ~0.0707 is inside the deadzone; exactly 0.12 is still zero.
  assert.deepEqual(stickToInt16(0.05, 0.05), { x: 0, y: 0 });
  assert.deepEqual(stickToInt16(0.12, 0), { x: 0, y: 0 });
  // (0.5, 0) -> (0.5 - 0.12) / 0.88 = 0.4318 of full scale.
  const half = stickToInt16(0.5, 0);
  assert.equal(half.y, 0);
  assert.ok(half.x > 14100 && half.x < 14200, `x=${half.x}`);
  assert.deepEqual(stickToInt16(1, 0), { x: 32767, y: 0 });
  assert.deepEqual(stickToInt16(0, 1), { x: 0, y: 32767 });
  assert.deepEqual(stickToInt16(0.6, 0.8), { x: 19660, y: 26214 });
});

test('gamepad triggers map 0..1 to 0..255 and clamp', () => {
  const { triggerTo255 } = gamepadState;
  assert.equal(triggerTo255(0), 0);
  assert.equal(triggerTo255(0.5), 128);
  assert.equal(triggerTo255(1), 255);
  assert.equal(triggerTo255(1.7), 255);
  assert.equal(triggerTo255(-0.3), 0);
});

test('gamepad snapshot dedupe: identical states are not resent', () => {
  const { emptyGamepadRaw, applyGamepadKey, applyGamepadAxis, gamepadOutOf,
    sameGamepadOut } = gamepadState;
  const raw = applyGamepadKey(emptyGamepadRaw(), 2301, true);
  const out = gamepadOutOf(raw);
  assert.equal(out.buttons, 0x1000);
  assert.equal(sameGamepadOut(out, gamepadOutOf(raw)), true);
  // Another button or a moved stick changes the snapshot.
  assert.equal(sameGamepadOut(out, gamepadOutOf(applyGamepadKey(raw, 2302, true))), false);
  const moved = applyGamepadAxis(raw, 0, 0.9);
  assert.equal(sameGamepadOut(out, gamepadOutOf(moved)), false);
  // Releasing the key returns to the original snapshot.
  const released = applyGamepadKey(raw, 2301, false);
  assert.equal(sameGamepadOut(gamepadOutOf(released), gamepadOutOf(emptyGamepadRaw())), true);
});

test('gamepad Y inversion: upper-left stick gives lx<0 and ly>0', () => {
  const { emptyGamepadRaw, applyGamepadAxis, gamepadOutOf, stickToInt16 } = gamepadState;
  // HarmonyOS reports "up" as negative Y (measured: upper-left = -0.78).
  let raw = applyGamepadAxis(emptyGamepadRaw(), 0, -0.6);  // ABS_X
  raw = applyGamepadAxis(raw, 1, -0.6);                    // ABS_Y
  const out = gamepadOutOf(raw);
  assert.ok(out.lx < 0, `lx=${out.lx}`);
  assert.ok(out.ly > 0, `ly=${out.ly}`);
  // Right stick: ABS_Z/ABS_RZ, same inversion.
  let raw2 = applyGamepadAxis(emptyGamepadRaw(), 2, -0.6); // ABS_Z
  raw2 = applyGamepadAxis(raw2, 3, -0.6);                  // ABS_RZ
  const out2 = gamepadOutOf(raw2);
  assert.ok(out2.rx < 0, `rx=${out2.rx}`);
  assert.ok(out2.ry > 0, `ry=${out2.ry}`);
  // The raw converter itself stays sign-preserving (only the gamepad path flips).
  assert.ok(stickToInt16(-0.6, -0.6).y < 0);
  assert.ok(stickToInt16(-0.6, -0.6, 0.12, true).y > 0);
});

test('gamepad releases keep the virtual pad only while the stream runs', () => {
  const { keepsGamepadOnRelease } = gamepadState;
  for (const reason of ['window-inactive', 'page-hidden', 'key-cancel']) {
    assert.equal(keepsGamepadOnRelease(reason), true, reason);
  }
  for (const reason of ['teardown', 'state-left-connected', 'generation',
    'not-active', '']) {
    assert.equal(keepsGamepadOnRelease(reason), false, reason);
  }
});

// ---------------------------------------------------------------------------
// Text typing packet splitter (model/TextTyping.ets)
// ---------------------------------------------------------------------------

const { TEXT_PIECE_MAX_BYTES, TEXT_DUP_GAP_MS, REALKEY_DUP_CODE, splitTextForTyping,
  piecesShareBoundaryChar, planTextTyping } =
  textTyping;

function utf8BytesOf(text) {
  let bytes = 0;
  for (const ch of text) {
    const cp = ch.codePointAt(0);
    bytes += cp <= 0x7f ? 1 : cp <= 0x7ff ? 2 : cp <= 0xffff ? 3 : 4;
  }
  return bytes;
}

function checkSplitInvariants(text) {
  const pieces = splitTextForTyping(text);
  assert.equal(pieces.join(''), text);
  for (const piece of pieces) {
    assert.ok(utf8BytesOf(piece) <= TEXT_PIECE_MAX_BYTES,
      `piece ${JSON.stringify(piece)} is ${utf8BytesOf(piece)} bytes`);
    const cps = Array.from(piece);
    for (let i = 1; i < cps.length; i++) {
      assert.notEqual(cps[i], cps[i - 1],
        `piece ${JSON.stringify(piece)} repeats ${cps[i]} at ${i}`);
    }
  }
  // The boundaries whose end/start code points repeat are exactly the positions
  // in the original text where two adjacent code points are equal.
  const textCps = Array.from(text);
  const repeatPositions = [];
  for (let i = 1; i < textCps.length; i++) {
    if (textCps[i] === textCps[i - 1]) {
      repeatPositions.push(i);
    }
  }
  const sharePositions = [];
  let offset = 0;
  for (let k = 1; k < pieces.length; k++) {
    offset += Array.from(pieces[k - 1]).length;
    if (piecesShareBoundaryChar(pieces[k - 1], pieces[k])) {
      sharePositions.push(offset);
    }
  }
  assert.deepEqual(sharePositions, repeatPositions,
    `share boundaries for ${JSON.stringify(text)}`);
}

test('text typing: adjacent repeated code points are split into packets', () => {
  const cases = [
    ['', []],
    ['abc', ['abc']],
    ['add', ['ad', 'd']],
    ['47999', ['479', '9', '9']],
    ['pktmon start --capture', ['pktmon start -', '-capture']],
    ['哈哈', ['哈', '哈']]
  ];
  for (const [text, expected] of cases) {
    assert.deepEqual(splitTextForTyping(text), expected, JSON.stringify(text));
    checkSplitInvariants(text);
  }
});

test('text typing: packets stay within 32 UTF-8 bytes', () => {
  const distinct33 = Array.from({ length: 33 },
    (_, i) => String.fromCharCode(0x21 + i)).join('');
  const pieces33 = splitTextForTyping(distinct33);
  assert.equal(pieces33.length, 2);
  assert.equal(pieces33[0], distinct33.slice(0, 32));
  assert.equal(pieces33[1], distinct33.slice(32));
  for (const piece of pieces33) {
    assert.ok(utf8BytesOf(piece) <= TEXT_PIECE_MAX_BYTES);
  }
  checkSplitInvariants(distinct33);

  // 31 adjacent 'a': every pair repeats, so each character is its own packet.
  const thirtyOneA = 'a'.repeat(31);
  const piecesA = splitTextForTyping(thirtyOneA);
  assert.equal(piecesA.length, 31);
  assert.ok(piecesA.every((piece) => piece === 'a'));
  checkSplitInvariants(thirtyOneA);

  // 'a' + 31 distinct ASCII + one distinct 'x': the first packet is exactly
  // 32 bytes ('a' plus the 31 distinct chars), the 'x' starts the next one.
  const prefix = Array.from({ length: 31 },
    (_, i) => String.fromCharCode(0x21 + i)).join('');
  const mixed = 'a' + prefix + 'x';
  const piecesMixed = splitTextForTyping(mixed);
  assert.deepEqual(piecesMixed, ['a' + prefix, 'x']);
  assert.equal(utf8BytesOf(piecesMixed[0]), 32);
  checkSplitInvariants(mixed);
});

test('text typing: boundary repeat predicate compares end and start code points', () => {
  assert.equal(piecesShareBoundaryChar('ab-', '-cd'), true);
  assert.equal(piecesShareBoundaryChar('ab', 'cd'), false);
  assert.equal(piecesShareBoundaryChar('', 'a'), false);
  assert.equal(piecesShareBoundaryChar('a', ''), false);
  assert.equal(piecesShareBoundaryChar('--', '-'), true);
  // Surrogate pairs compare as one code point, never as UTF-16 units.
  assert.equal(piecesShareBoundaryChar('a😀', '😀b'), true);
  assert.equal(piecesShareBoundaryChar('a😀', 'b😀'), false);
});

const textStep = (text, gapMs = 0) => ({ kind: 'text', text, shift: false, gapMs });
const keyStep = (text, shift = false) => ({ kind: 'key', text, shift, gapMs: 0 });

function checkPlanInvariants(line) {
  const steps = planTextTyping(line);
  let rebuilt = '';
  for (const step of steps) {
    rebuilt += step.text;
    assert.ok(step.text.length > 0, `empty step in ${JSON.stringify(line)}`);
    if (step.kind === 'text') {
      assert.equal(step.shift, false);
      assert.ok(utf8BytesOf(step.text) <= TEXT_PIECE_MAX_BYTES,
        `text step ${JSON.stringify(step.text)} is ${utf8BytesOf(step.text)} bytes`);
      const cps = Array.from(step.text);
      for (let i = 1; i < cps.length; i++) {
        assert.notEqual(cps[i], cps[i - 1],
          `text step ${JSON.stringify(step.text)} repeats ${cps[i]} at ${i}`);
      }
      assert.ok(step.gapMs === 0 || step.gapMs === TEXT_DUP_GAP_MS,
        `unexpected text gap ${step.gapMs}`);
    } else {
      assert.equal(step.kind, 'key');
      assert.equal(Array.from(step.text).length, 1);
      assert.equal(step.text.codePointAt(0), REALKEY_DUP_CODE);
      assert.equal(step.shift, false);
      assert.equal(step.gapMs, 0);
    }
  }
  assert.equal(rebuilt, line);
}

test('text typing: plan sends repeated dashes as keys and every other repeat across a gap', () => {
  assert.deepEqual(planTextTyping('add'), [textStep('ad'), textStep('d', 150)]);
  assert.deepEqual(planTextTyping('47999'),
    [textStep('479'), textStep('9', 150), textStep('9', 150)]);
  assert.deepEqual(planTextTyping('Out-Null'),
    [textStep('Out-Nul'), textStep('l', 150)]);
  const command =
    String.raw`pktmon start --capture --pkt-size 64 -f $env:TEMP\tianguan-ctl.etl`;
  assert.deepEqual(planTextTyping(command), [
    textStep('pktmon start -'),
    keyStep('-'),
    textStep('capture -'),
    keyStep('-'),
    textStep(String.raw`pkt-size 64 -f $env:TEMP\tiangu`),
    textStep('an-ctl.etl')
  ]);
  assert.deepEqual(planTextTyping('哈哈'), [
    textStep('哈', 0),
    textStep('哈', 150)
  ]);
  assert.deepEqual(planTextTyping('AA'), [textStep('A'), textStep('A', 150)]);
  assert.deepEqual(planTextTyping('!!'), [textStep('!'), textStep('!', 150)]);
  assert.deepEqual(planTextTyping('abc'), [textStep('abc')]);
  assert.deepEqual(planTextTyping(''), []);
  const lines = ['add', '47999', 'Out-Null', command, '哈哈', 'AA', '!!', 'abc',
    '', '--x', 'x😀😀y', 'a😀😀a', '  ', '~~', '\\\\'];
  for (const line of lines) {
    checkPlanInvariants(line);
  }
});

test('text typing: only dash repeats are real keys; duplicate gap is 150 ms', () => {
  assert.equal(REALKEY_DUP_CODE, 0x2d);
  assert.equal(TEXT_DUP_GAP_MS, 150);
});

// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Recording controls (model/RecordingControl.ets)
// ---------------------------------------------------------------------------

const {
  recordingSourceAvailability, recordingMenuLabel, formatRecordingElapsed,
  recordingFileName, normalizeRecordingToggles, recordingEchoCancelMode,
  recordingStemsAvailable
} = recording;

test('recording source availability follows the protocol audio support', () => {
  assert.deepEqual(recordingSourceAvailability('vnc'),
    { remoteAudio: false, microphone: true });
  assert.deepEqual(recordingSourceAvailability('rdp'),
    { remoteAudio: true, microphone: true });
  assert.deepEqual(recordingSourceAvailability('sunshine'),
    { remoteAudio: true, microphone: true });
  // Unknown protocols are treated like VNC.
  assert.deepEqual(recordingSourceAvailability('ssh'),
    { remoteAudio: false, microphone: true });
  assert.deepEqual(recordingSourceAvailability(''),
    { remoteAudio: false, microphone: true });
});

test('recording stems is available only when remote audio and microphone are both wanted', () => {
  // Stems takes effect only when both sources are selected; every other
  // combination falls back to the single mixed track.
  for (const protocol of ['rdp', 'sunshine']) {
    assert.equal(recordingStemsAvailable(protocol, true, true), true);
    assert.equal(recordingStemsAvailable(protocol, true, false), false);
    assert.equal(recordingStemsAvailable(protocol, false, true), false);
    assert.equal(recordingStemsAvailable(protocol, false, false), false);
  }
});

test('recording elapsed formats mm:ss below an hour and h:mm:ss at one hour', () => {
  assert.equal(formatRecordingElapsed(59000), '00:59');
  assert.equal(formatRecordingElapsed(60000), '01:00');
  assert.equal(formatRecordingElapsed(3600000), '1:00:00');
  // Sub-second remainders are floored; just under an hour stays mm:ss.
  assert.equal(formatRecordingElapsed(3599500), '59:59');
  assert.equal(formatRecordingElapsed(3661000), '1:01:01');
});

test('recording file name uses local time with zero padding', () => {
  const date = new Date(2026, 11, 22, 18, 15, 30);
  assert.equal(recordingFileName(date), 'TG-20261222-181530.mp4');
  assert.equal(recordingFileName(new Date(2026, 0, 5, 8, 3, 4)),
    'TG-20260105-080304.mp4');
});

test('normalizeRecordingToggles trims remote audio and microphone by availability', () => {
  // VNC has no remote audio: wanting it still yields false.
  assert.deepEqual(normalizeRecordingToggles(true, true, 'vnc', true),
    { remoteAudio: false, microphone: true });
  // RDP and Sunshine keep remote audio when requested.
  assert.deepEqual(normalizeRecordingToggles(true, true, 'rdp', true),
    { remoteAudio: true, microphone: true });
  assert.deepEqual(normalizeRecordingToggles(true, true, 'sunshine', true),
    { remoteAudio: true, microphone: true });
  // Without microphone permission the microphone is dropped.
  assert.deepEqual(normalizeRecordingToggles(true, true, 'sunshine', false),
    { remoteAudio: true, microphone: false });
  // Opting out keeps both off even when both would be available.
  assert.deepEqual(normalizeRecordingToggles(false, false, 'rdp', true),
    { remoteAudio: false, microphone: false });
});

test('recording menu label switches between 录屏 and 停止录制', () => {
  assert.equal(recordingMenuLabel(false), '录屏');
  assert.equal(recordingMenuLabel(true), '停止录制');
});

test('recording echo cancel mode follows the device form', () => {
  // PC (2in1) uses in-app software echo cancellation.
  assert.equal(recordingEchoCancelMode('2in1'), 2);
  // Phone and tablet use system echo cancellation.
  assert.equal(recordingEchoCancelMode('phone'), 1);
  assert.equal(recordingEchoCancelMode('tablet'), 1);
  // Other device forms leave echo cancellation untouched.
  assert.equal(recordingEchoCancelMode('other'), 0);
});

// ---------------------------------------------------------------------------

fs.rmSync(tempDir, { recursive: true, force: true });

console.log(`# connection codec + sunshine modes: ${passed} passed, ${failed} failed`);
process.exit(failed === 0 ? 0 : 1);
