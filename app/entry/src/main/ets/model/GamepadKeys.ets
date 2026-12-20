/**
 * Raw gamepad-event probe: which keys belong to a controller (pure logic, no SDK
 * imports, unit-tested on the host).
 *
 * The probe logs every key event that reaches the session page and intercepts
 * the controller keys so the D-pad never moves the UI focus. Key codes come from
 * @ohos.multimodalInput.keyCode:
 *   - KEYCODE_DPAD_UP/DOWN/LEFT/RIGHT = 2012..2015; a physical keyboard's arrow
 *     keys use the same codes, so D-pad codes alone never identify a controller
 *     (they are still consumed once the device is known).
 *   - KEYCODE_BUTTON_A..THUMBR        = 2301..2315, not produced by a keyboard.
 *   - 10167 (KEYCODE_INVALID): the trigger artefact the pad also reports; it is
 *     intercepted like a pad key but maps to no button (see model/Gamepad.ets).
 * A device is identified as a gamepad only when one of its keys is a
 * controller-only code (2301..2315 or 10167), or when one of its axis events
 * changes the controller state (ABS_X/Y/Z/RZ, ABS_BRAKE/GAS; see the session
 * page). Every later key from the same deviceId is intercepted too, so buttons
 * with codes outside the ranges still behave like controller keys.
 * Self-healing rule: a marked device that emits a keyboard-producible key code
 * (mapped in KEYCODE_KEYSYM) which is not a controller key code is unmarked, so
 * a reused deviceId (e.g. a keyboard on the port of an unplugged controller) is
 * not swallowed for the rest of the session.
 */

/** True for the D-pad / controller button key codes of the multimodal KeyCode. */
export function isGamepadKeyCode(keyCode: number): boolean {
  if (keyCode === 10167) {
    return true;
  }
  if (keyCode >= 2012 && keyCode <= 2015) {
    return true;
  }
  return keyCode >= 2301 && keyCode <= 2315;
}

/**
 * True for key codes that only a controller produces, so one of these keys
 * identifies its device as a gamepad. The D-pad codes 2012..2015 are excluded:
 * physical keyboard arrow keys share them.
 */
export function isGamepadIdentifyKey(keyCode: number): boolean {
  if (keyCode === 10167) {
    return true;
  }
  return keyCode >= 2301 && keyCode <= 2315;
}

/** True when this key comes from a device already identified as a gamepad. */
export function isGamepadDeviceKey(deviceId: number, knownGamepadIds: number[]): boolean {
  return knownGamepadIds.indexOf(deviceId) >= 0;
}

/**
 * One-line decision for the probe: a controller-only key code or any key from a
 * device already identified as a gamepad is logged and consumed; everything
 * else keeps the existing keyboard path. D-pad codes from an unknown device
 * (a keyboard's arrow keys) do not detour to the probe.
 */
export function isGamepadProbeKey(keyCode: number, deviceId: number,
  knownGamepadIds: number[]): boolean {
  return isGamepadIdentifyKey(keyCode) || isGamepadDeviceKey(deviceId, knownGamepadIds);
}

/**
 * Self-healing rule for the probe: a device already marked as a gamepad that
 * emits a key a keyboard produces (mapped in KEYCODE_KEYSYM) and that is not a
 * controller key code is unmarked, so a reused deviceId (for example a keyboard
 * plugged where an unplugged controller was) stops being swallowed.
 */
export function shouldUnmarkGamepadDevice(keyCode: number, fromKnownGamepad: boolean,
  keyboardMapped: boolean): boolean {
  return fromKnownGamepad && !isGamepadKeyCode(keyCode) && keyboardMapped;
}
