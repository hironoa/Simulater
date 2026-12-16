// 入力パネルが「いまの値」として使う値を決める。
// 書き込みは停止中も次のステップの開始時まで反映されないので、メモリの現在値だけを見ると、
// 書いた直後のトグルの反転やスライダの表示が古い値に戻って見える。
//
// サーバへ送り返す値は丸めない。`/api/write` は文字列の値をテスト CSV のセルと同じ書式として書いた表記のまま読むので、
// 利用者が書いた文字列（`"9007199254740993"`、`"0x20000000000001"`）は Number に通さずにそのまま送る。
// SSE の samples / values は JSON の数値なので、2^53 を超える整数は届いた時点で丸まっている。そうした現在値は送り返さない。

import type { PendingWrite, SimState, SymbolKind } from "./api";

/** セルの文字列（`"7"`、`"-3"`、`"0x78"`、`"1.5"`、`"'A'"`）を数値にする。数値にできなければ null。表示・判定用で、送る値には使わない。 */
export function cellNumber(v: number | string | undefined | null): number | null {
  if (typeof v === "number") return Number.isFinite(v) ? v : null;
  if (typeof v !== "string") return null;
  const t = v.trim();
  if (/^[-+]?0x[0-9a-f]+$/i.test(t)) {
    const n = parseInt(t.replace(/^[-+]/, ""), 16);
    return t.startsWith("-") ? -n : n;
  }
  if (/^[-+]?(\d+\.?\d*|\.\d+)(e[-+]?\d+)?$/i.test(t)) return Number(t);
  const ch = /^'(.)'$/u.exec(t);
  if (ch) return ch[1].codePointAt(0) ?? null;
  return null;
}

/**
 * 数値が JSON の数値として届いたままで正確か。2^53 を超える整数は丸められている可能性がある
 * （`9007199254740993` は `9007199254740992` として届く）。
 */
export function isExactNumber(v: number): boolean {
  return Number.isFinite(v) && (!Number.isInteger(v) || Number.isSafeInteger(v));
}

/** 表示する数値が丸められている可能性があるか（安全整数の範囲を超えた整数）。 */
export function mayBeRounded(v: number | null | undefined): boolean {
  return typeof v === "number" && Number.isFinite(v) && Number.isInteger(v) && !Number.isSafeInteger(v);
}

export type InputValueSource = "pending" | "hold" | "current";

export interface InputValue {
  /** 数値にした値（表示・トグルの反転用）。2^53 を超える整数は丸まっていることがある */
  value: number | null;
  source: InputValueSource;
  /**
   * サーバへ送り返してよい値。反映待ち・固定は届いた値そのもの（文字列なら書いた表記のまま）、
   * 現在値は正確な数値のときだけ。送れる値が無ければ null。
   */
  send: number | string | null;
  /** 送れる値が無いのは、現在値が丸められている可能性があるため（2^53 を超える整数） */
  inexact: boolean;
}

/**
 * 入力の元にする値: その名前の反映待ち → 固定の値 → メモリの現在値 の順に、数値にできる最初のもの。
 * トグルの反転、押している間だけ 1 のボタンの復帰、スライダの表示に使う。
 */
export function inputValue(
  name: string,
  sim: Pick<SimState, "pending" | "holds">,
  current: number | null | undefined,
): InputValue {
  const p = sim.pending?.find((x) => x.name === name);
  const pv = p ? cellNumber(p.value) : null;
  if (p && pv !== null) return { value: pv, source: "pending", send: p.value, inexact: false };
  const h = sim.holds?.find((x) => x.name === name);
  const hv = h ? cellNumber(h.value) : null;
  if (h && hv !== null) {
    const exact = typeof h.value === "string" || isExactNumber(h.value);
    return { value: hv, source: "hold", send: exact ? h.value : null, inexact: !exact };
  }
  const c = current ?? null;
  const exact = c !== null && isExactNumber(c);
  return { value: c, source: "current", send: exact ? c : null, inexact: c !== null && !exact };
}

/**
 * 数値入力欄の文字列から送る値を作る。前後の空白だけを除き、そのほかは書いたまま（16 進は 16 進のまま）。
 * 書式の検証はサーバに任せる（`'文字列'` や `1|2|3` も送る）。空欄は送らないので null。
 */
export function numberInputValue(text: string): string | null {
  const t = text.trim();
  return t ? t : null;
}

/**
 * 「固定」を押したときに送る値。undefined は「呼び出し側（controller）の既定に任せる」、
 * null は「正確な値が分からないので送らない」。
 * - 数値入力: 欄の文字列 → 元にする値。
 * - スライダ: スライダの値。ただし元にする値から合わせただけ（同じ数値）なら、元にする値の表記のまま送る。
 * - トグル・ボタン: 元にする値（無ければ 0）。
 */
export function holdInputValue(
  widget: "number" | "slider" | "toggle" | "button" | "state",
  text: string,
  slider: number,
  base: InputValue,
): number | string | null | undefined {
  if (widget === "number") return numberInputValue(text) ?? base.send ?? (base.inexact ? null : undefined);
  if (widget === "slider") return slider === base.value && base.send !== null ? base.send : slider;
  return base.send ?? (base.inexact ? null : 0);
}

/** 押している間だけ 1 のボタンを離したときに戻す値（押す前の元にする値。正確な値が分からなければ null、何も無ければ 0）。 */
export function buttonRestoreValue(base: InputValue): number | string | null {
  return base.send ?? (base.inexact ? null : 0);
}

/**
 * サーバの state.holds は数値にできる固定値を JSON の数値で返すので、2^53 を超える整数は丸まって届く。
 * 手元で固定に書いた文字列（`known`）があり、その数値と届いた数値が同じなら、書いた表記に戻す。
 */
export function restoreHoldText(
  holds: { name: string; value: number | string }[],
  known: ReadonlyMap<string, string>,
): { name: string; value: number | string }[] {
  return holds.map((h) => {
    const text = known.get(h.name);
    if (typeof h.value !== "number" || text === undefined) return h;
    return firstCellNumber(text) === h.value ? { ...h, value: text } : h;
  });
}

/** セルの先頭の要素の数値（`1|2|3` は 1、`'AB'` は 'A'）。サーバが固定値として返す数値と比べるのに使う。 */
function firstCellNumber(text: string): number | null {
  const t = text.trim();
  if (t.startsWith("''")) return 0;
  const str = /^'(.)/u.exec(t);
  if (str) return str[1].codePointAt(0) ?? null;
  return cellNumber(t.split("|")[0]);
}

/** 反映待ちの一覧のその名前を value に置き換える（無ければ足す）。 */
export function upsertPending(list: PendingWrite[], name: string, value: string): PendingWrite[] {
  return [...list.filter((p) => p.name !== name), { name, value }];
}

/** 反映待ちの一覧からその名前を除く。 */
export function dropPending(list: PendingWrite[], name: string): PendingWrite[] {
  return list.some((p) => p.name === name) ? list.filter((p) => p.name !== name) : list;
}

/** 物理値から書き込み用の生の値を作る。整数型だけを四捨五入する。 */
export function physicalInputValue(text: string, conversion: { lsb: number; offset: number }, kind: SymbolKind): number | null {
  if (!text.trim() || !["int", "uint", "ptr", "float"].includes(kind)) return null;
  const physical = Number(text);
  if (!Number.isFinite(physical) || !Number.isFinite(conversion.lsb) || conversion.lsb === 0 || !Number.isFinite(conversion.offset)) return null;
  const raw = (physical - conversion.offset) / conversion.lsb;
  const value = kind === "float" ? raw : roundHalfAway(raw);
  return Number.isFinite(value) && (kind === "float" || Number.isSafeInteger(value)) ? value : null;
}

/** 表示だけを換算する。十進小数の乗算誤差を欄に残さない。 */
export function physicalInputText(raw: number | string | null | undefined, conversion: { lsb: number; offset: number }): string {
  const value = cellNumber(raw);
  if (value === null) return raw == null ? "—" : String(raw);
  const physical = value * conversion.lsb + conversion.offset;
  // 安全整数はそのまま出す（15 桁に丸めると、欄の値を書き戻したときに別の値になる）
  if (Number.isSafeInteger(physical)) return String(physical);
  return String(Number(physical.toPrecision(15)));
}

/**
 * 0 から遠い側へ四捨五入する（-650.5 → -651）。十進小数の割り算の誤差（25.05 → 650.4999999999999）で
 * ちょうど .5 の境界がずれたときだけ .5 とみなす。誤差の範囲（値の大きさの 2 ulp 程度）を超える小数部分は変えない。
 */
export function roundHalfAway(x: number): number {
  const a = Math.abs(x);
  const f = Math.floor(a);
  // 2^40 を超える大きさでは補正しない（誤差の幅が小数部分の差より広くなり、整数や .49 まで .5 とみなしてしまう）
  const nearHalf = a < 2 ** 40 && Math.abs(a - f - 0.5) <= Math.max(a, 1) * Number.EPSILON * 2;
  return Math.sign(x) * (nearHalf ? f + 1 : Math.round(a));
}

/**
 * 十進小数の計算誤差（0.1 + 0.2 → 0.30000000000000004）を残さないよう 15 桁に整える。
 * 安全整数はそのまま返す（16 桁の整数を 15 桁に丸めると、↑ で値が減ったり、切り替えだけで範囲が変わったりする）。
 */
const tidy = (x: number) => Number.isSafeInteger(x) ? x : Number(x.toPrecision(15));

/**
 * スライダの最小・最大・刻み（表示の単位で持つ）を、物理値と生の値の入力を切り替えたときに換算し直す。
 * toRaw が true なら物理値 → 生の値、false なら生の値 → 物理値。
 * lsb が負で大小が入れ替わったら最小と最大を入れ替える。刻みが 0 以下や非有限になるときは元の刻みのまま。
 */
export function convertSliderRange(
  range: { min: number; max: number; step: number },
  conversion: { lsb: number; offset: number },
  toRaw: boolean,
): { min: number; max: number; step: number } {
  const { lsb, offset } = conversion;
  const convert = (v: number) => tidy(toRaw ? (v - offset) / lsb : v * lsb + offset);
  const a = convert(range.min), b = convert(range.max);
  const step = tidy(toRaw ? range.step / Math.abs(lsb) : range.step * Math.abs(lsb));
  // 換算できない（lsb が非有限など）ときは最小・最大を変えない
  const ok = Number.isFinite(a) && Number.isFinite(b);
  return {
    min: ok ? Math.min(a, b) : range.min, max: ok ? Math.max(a, b) : range.max,
    step: Number.isFinite(step) && step > 0 ? step : range.step,
  };
}

/**
 * 数値入力欄で ↑↓ を押したときに、欄の値を count（↑ は +1、↓ は -1。Shift は 10 倍）だけ増減した文字列を返す。
 * 増減できなければ null（欄はそのまま）。前後の空白は除き、空欄は 0 から始める。
 * - 生の値（physicalStep なし）: 刻みは 1。10 進・16 進の整数は BigInt で計算する（2^53 を超えても丸めない）。
 *   16 進は 0x / 0X の書き方、桁数（足りなければ 0 で埋める）、英字の大文字・小文字を保つ。
 *   小数は 1 ずつ増減する。'A' や 1|2|3 などは null。
 * - 物理値（physicalStep あり）: 刻みは physicalStep（生の値 1 つ分 = |lsb|）。数でなければ null。
 */
export function stepNumberText(text: string, count: number, physicalStep?: number): string | null {
  const t = text.trim();
  if (physicalStep !== undefined) {
    const v = t ? Number(t) : 0;
    if (!Number.isFinite(v)) return null;
    const next = tidy(v + count * Math.abs(physicalStep));
    return Number.isFinite(next) ? String(next) : null;
  }
  if (!t) return String(count);
  if (/^[-+]?\d+$/.test(t)) return String(BigInt(t) + BigInt(count));
  const hex = /^([-+]?)(0x)([0-9a-f]+)$/i.exec(t);
  if (hex) {
    const [, sign, prefix, digits] = hex;
    const value = (sign === "-" ? -BigInt("0x" + digits) : BigInt("0x" + digits)) + BigInt(count);
    const negative = value < BigInt(0);
    let body = (negative ? -value : value).toString(16).padStart(digits.length, "0");
    if (/[A-F]/.test(digits)) body = body.toUpperCase();
    return `${negative ? "-" : ""}${prefix}${body}`;
  }
  if (/^[-+]?(\d+\.?\d*|\.\d+)(e[-+]?\d+)?$/i.test(t)) {
    const next = tidy(Number(t) + count);
    return Number.isFinite(next) ? String(next) : null;
  }
  return null;
}
