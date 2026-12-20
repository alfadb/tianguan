/**
 * Text typing packet splitter (pure logic, no SDK imports, unit-tested on the
 * host).
 *
 * Sunshine's text input reaches the host as one protocol packet per sendText
 * call. The host injects a packet in one burst and Windows collapses the second
 * of two identical adjacent characters into an auto-repeat, so adjacent equal
 * code points must never share a piece. Each piece also stays within the 32
 * byte packet limit: a longer piece would be split by the library itself,
 * without leaving the repeat boundary under our control. Splits are always on
 * code point boundaries (a surrogate pair is never cut). One repeated
 * character does not stay two text packets: U+002D ('-') repeats leave the
 * first in the text packet and send each later one as a real key press, because
 * Windows does not deliver the Unicode release of U+002D, conhost merges the
 * adjacent key-down records, and .NET Console.ReadKey returns N+1 keys for
 * rc=N (`--` becomes `---`). Real key presses pass through the host's input
 * method (an active Chinese IME can swallow them), so only this mandatory
 * character uses them. Every other repeat (ASCII and non-ASCII alike) stays
 * split across pieces with TEXT_DUP_GAP_MS before the second packet; only those
 * boundaries need a timing gap, all other boundaries go out back to back.
 */

/** Max bytes of one protocol text packet (the library would split beyond this). */
export const TEXT_PIECE_MAX_BYTES = 32;

/** Gap before a repeated text packet (any repeat except REALKEY_DUP_CODE). */
export const TEXT_DUP_GAP_MS = 150;

/**
 * The only repeated character that must use a real key press: U+002D ('-').
 * Windows does not deliver its Unicode release, so conhost coalesces adjacent
 * presses and .NET Console.ReadKey returns N+1 keys for rc=N. Real key presses
 * go through the host's input method, so do not add other characters here.
 */
export const REALKEY_DUP_CODE = 0x2d;

/** One step of the paced typing plan. */
export interface TypingStep {
  /** 'text' sends `text` as one protocol text packet; 'key' presses one key. */
  kind: string;
  /** The text packet, or the single ASCII character whose key is pressed. */
  text: string;
  /** True when a 'key' step needs Shift held around it on a US layout. */
  shift: boolean;
  /** Delay to await before this step, in milliseconds. */
  gapMs: number;
}

/** UTF-8 encoded length of one code point. */
function utf8BytesFor(codePoint: number): number {
  if (codePoint <= 0x7f) {
    return 1;
  }
  if (codePoint <= 0x7ff) {
    return 2;
  }
  if (codePoint <= 0xffff) {
    return 3;
  }
  return 4;
}

/**
 * Splits text into pieces for one protocol packet each. A piece never contains
 * adjacent equal code points (the host injects a packet in one burst and Windows
 * collapses the second of two identical adjacent characters into an auto-repeat),
 * and never exceeds TEXT_PIECE_MAX_BYTES of UTF-8. Splits are on code point
 * boundaries (a surrogate pair is never cut).
 */
export function splitTextForTyping(text: string): string[] {
  const pieces: string[] = [];
  let pieceStart = 0;
  let pieceBytes = 0;
  let hasPiece = false;
  let prevCodePoint = -1;
  for (let i = 0; i < text.length;) {
    const codePoint = text.codePointAt(i);
    if (codePoint === undefined) {
      break;
    }
    const units = codePoint > 0xffff ? 2 : 1;
    const bytes = utf8BytesFor(codePoint);
    if (hasPiece && (codePoint === prevCodePoint ||
      pieceBytes + bytes > TEXT_PIECE_MAX_BYTES)) {
      pieces.push(text.slice(pieceStart, i));
      pieceStart = i;
      pieceBytes = 0;
    }
    hasPiece = true;
    pieceBytes += bytes;
    prevCodePoint = codePoint;
    i += units;
  }
  if (pieceStart < text.length) {
    pieces.push(text.slice(pieceStart));
  }
  return pieces;
}

/** Start index of the last code point in `text` (the high surrogate for a pair). */
function lastCodePointIndex(text: string): number {
  const last = text.length - 1;
  if (last > 0) {
    const low = text.charCodeAt(last);
    if (low >= 0xdc00 && low <= 0xdfff) {
      const high = text.charCodeAt(last - 1);
      if (high >= 0xd800 && high <= 0xdbff) {
        return last - 1;
      }
    }
  }
  return last;
}

/** True when the last code point of `prev` equals the first of `next`. */
export function piecesShareBoundaryChar(prev: string, next: string): boolean {
  if (prev.length === 0 || next.length === 0) {
    return false;
  }
  const lastCodePoint = prev.codePointAt(lastCodePointIndex(prev));
  const firstCodePoint = next.codePointAt(0);
  return lastCodePoint !== undefined && firstCodePoint !== undefined &&
    lastCodePoint === firstCodePoint;
}

/** Last code point of a non-empty string, or -1 for an empty one. */
function lastCodePointOf(text: string): number {
  if (text.length === 0) {
    return -1;
  }
  const codePoint = text.codePointAt(lastCodePointIndex(text));
  return codePoint === undefined ? -1 : codePoint;
}

/**
 * Plans the paced typing of one line (no newlines). Pieces come from
 * splitTextForTyping. When a piece starts with the character the previous text
 * piece ended with: a repeat of REALKEY_DUP_CODE ('-') sends that first
 * character as a 'key' step (removing it from the piece, which may leave
 * nothing or the rest as a text step); any other repeat (ASCII or non-ASCII)
 * sends the whole piece as a text step gated by TEXT_DUP_GAP_MS. Any other
 * piece is a plain text step. Text steps never hold adjacent equal code points,
 * and key steps are single '-' characters.
 */
export function planTextTyping(line: string): TypingStep[] {
  const steps: TypingStep[] = [];
  const pieces = splitTextForTyping(line);
  let prevCodePoint = -1;
  for (let i = 0; i < pieces.length; i++) {
    const piece = pieces[i];
    const firstCodePoint = piece.codePointAt(0);
    if (firstCodePoint === undefined) {
      continue;
    }
    if (prevCodePoint === firstCodePoint) {
      if (firstCodePoint === REALKEY_DUP_CODE) {
        const firstUnits = firstCodePoint > 0xffff ? 2 : 1;
        const rest = piece.slice(firstUnits);
        steps.push({
          kind: 'key',
          text: piece.slice(0, firstUnits),
          shift: false,
          gapMs: 0
        });
        if (rest.length > 0) {
          steps.push({ kind: 'text', text: rest, shift: false, gapMs: 0 });
          prevCodePoint = lastCodePointOf(rest);
        }
      } else {
        steps.push({ kind: 'text', text: piece, shift: false, gapMs: TEXT_DUP_GAP_MS });
        prevCodePoint = lastCodePointOf(piece);
      }
    } else {
      steps.push({ kind: 'text', text: piece, shift: false, gapMs: 0 });
      prevCodePoint = lastCodePointOf(piece);
    }
  }
  return steps;
}
