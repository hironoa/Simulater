import { describe, expect, it } from "vitest";
import {
  physicalInputValue, physicalInputText, buttonRestoreValue, cellNumber, dropPending, holdInputValue, inputValue, mayBeRounded, numberInputValue, restoreHoldText,
  upsertPending, convertSliderRange, stepNumberText, type InputValue,
} from "./inputValue";

describe("cellNumber", () => {
  it("10 進・16 進・小数・文字をセルの文字列から数値にする", () => {
    expect(cellNumber("7")).toBe(7);
    expect(cellNumber(" -3 ")).toBe(-3);
    expect(cellNumber("0x78")).toBe(0x78);
    expect(cellNumber("-0X10")).toBe(-16);
    expect(cellNumber("1.5")).toBe(1.5);
    expect(cellNumber("1e3")).toBe(1000);
    expect(cellNumber("'A'")).toBe(65);
    expect(cellNumber(4)).toBe(4);
  });

  it("数値にできないものは null", () => {
    expect(cellNumber("'XYZ'")).toBeNull();
    expect(cellNumber("1|2|3")).toBeNull();
    expect(cellNumber("")).toBeNull();
    expect(cellNumber("$4")).toBeNull();
    expect(cellNumber(undefined)).toBeNull();
    expect(cellNumber(Number.NaN)).toBeNull();
  });
});

describe("inputValue", () => {
  it("反映待ち → 固定の値 → メモリの現在値 の順に採る", () => {
    const holds = [{ name: "a", value: 5 }];
    expect(inputValue("a", { pending: [{ name: "a", value: "1" }], holds }, 0)).toEqual({ value: 1, source: "pending", send: "1", inexact: false });
    expect(inputValue("a", { pending: [{ name: "b", value: "1" }], holds }, 0)).toEqual({ value: 5, source: "hold", send: 5, inexact: false });
    expect(inputValue("a", { pending: [], holds: [] }, 9)).toEqual({ value: 9, source: "current", send: 9, inexact: false });
    expect(inputValue("a", { pending: [], holds: [] }, undefined)).toEqual({ value: null, source: "current", send: null, inexact: false });
  });

  it("数値にできない反映待ち・固定は飛ばす", () => {
    const sim = { pending: [{ name: "s", value: "'XYZ'" }], holds: [{ name: "s", value: "1|2" }] };
    expect(inputValue("s", sim, 3)).toEqual({ value: 3, source: "current", send: 3, inexact: false });
  });

  it("送り返す値は届いた表記のまま。丸められている可能性のある数値は送らない", () => {
    const big = "9007199254740993";
    expect(inputValue("a", { pending: [{ name: "a", value: big }], holds: [] }, 0))
      .toEqual({ value: 9007199254740992, source: "pending", send: big, inexact: false });
    expect(inputValue("a", { pending: [], holds: [{ name: "a", value: "0x20000000000001" }] }, 0))
      .toMatchObject({ source: "hold", send: "0x20000000000001", inexact: false });
    expect(inputValue("a", { pending: [], holds: [{ name: "a", value: 2 ** 53 }] }, 0))
      .toMatchObject({ source: "hold", send: null, inexact: true });
    expect(inputValue("a", { pending: [], holds: [] }, 2 ** 53)).toEqual({ value: 2 ** 53, source: "current", send: null, inexact: true });
    expect(inputValue("a", { pending: [], holds: [] }, 1.5)).toMatchObject({ send: 1.5, inexact: false });
    expect(inputValue("a", { pending: [], holds: [] }, Number.MAX_SAFE_INTEGER)).toMatchObject({ send: Number.MAX_SAFE_INTEGER });
  });
});

describe("入力パネルが送る値", () => {
  const base = (b: Partial<InputValue>): InputValue => ({ value: null, source: "current", send: null, inexact: false, ...b });

  it("数値入力は前後の空白だけを除いた文字列のまま。空欄は送らない", () => {
    expect(numberInputValue(" 9007199254740993 ")).toBe("9007199254740993");
    expect(numberInputValue("0x20000000000001")).toBe("0x20000000000001");
    expect(numberInputValue("'XYZ'")).toBe("'XYZ'");
    expect(numberInputValue("1|2|3")).toBe("1|2|3");
    expect(numberInputValue("12abc")).toBe("12abc"); // 書式の検証はサーバに任せる
    expect(numberInputValue("")).toBeNull();
    expect(numberInputValue("   ")).toBeNull();
  });

  it("固定: 数値入力は欄の文字列、空欄なら元にする値の表記。丸まった現在値しか無ければ null", () => {
    expect(holdInputValue("number", " 0x20000000000001 ", 0, base({}))).toBe("0x20000000000001");
    expect(holdInputValue("number", "", 0, base({ value: 2 ** 53, source: "pending", send: "9007199254740993" }))).toBe("9007199254740993");
    expect(holdInputValue("number", "  ", 0, base({ value: 7, send: 7 }))).toBe(7);
    expect(holdInputValue("number", "", 0, base({}))).toBeUndefined();
    expect(holdInputValue("number", "", 0, base({ value: 2 ** 53, inexact: true }))).toBeNull();
  });

  it("固定: スライダは元にする値に合わせただけなら元の表記、動かしたらスライダの値", () => {
    const b = base({ value: 16, source: "hold", send: "0x10" });
    expect(holdInputValue("slider", "", 16, b)).toBe("0x10");
    expect(holdInputValue("slider", "", 20, b)).toBe(20);
  });

  it("固定・ボタンの復帰: トグルとボタンは元にする値（無ければ 0、丸まった現在値なら null）", () => {
    expect(holdInputValue("toggle", "", 0, base({ value: 1, source: "pending", send: "1" }))).toBe("1");
    expect(holdInputValue("button", "", 0, base({}))).toBe(0);
    expect(holdInputValue("toggle", "", 0, base({ value: 2 ** 53, inexact: true }))).toBeNull();
    expect(buttonRestoreValue(base({ value: 2 ** 53, source: "pending", send: "9007199254740993" }))).toBe("9007199254740993");
    expect(buttonRestoreValue(base({}))).toBe(0);
    expect(buttonRestoreValue(base({ value: 2 ** 53, inexact: true }))).toBeNull();
  });
});

describe("restoreHoldText", () => {
  it("丸まって届いた固定値を、同じ数値になる書いた表記に戻す", () => {
    const known = new Map([["a", "9007199254740993"], ["b", "0x20000000000001"], ["c", "1|2|3"], ["d", "'AB'"], ["e", "5"]]);
    const holds = [
      { name: "a", value: 9007199254740992 },
      { name: "b", value: 9007199254740992 },
      { name: "c", value: 1 },
      { name: "d", value: 65 },
      { name: "e", value: 6 }, // ほかから変わった
      { name: "f", value: 3 },
      { name: "a2", value: "x" },
    ];
    expect(restoreHoldText(holds, known)).toEqual([
      { name: "a", value: "9007199254740993" },
      { name: "b", value: "0x20000000000001" },
      { name: "c", value: "1|2|3" },
      { name: "d", value: "'AB'" },
      { name: "e", value: 6 },
      { name: "f", value: 3 },
      { name: "a2", value: "x" },
    ]);
  });
});

describe("mayBeRounded", () => {
  it("安全整数の範囲を超えた整数だけ", () => {
    expect(mayBeRounded(2 ** 53)).toBe(true);
    expect(mayBeRounded(-(2 ** 53))).toBe(true);
    expect(mayBeRounded(Number.MAX_SAFE_INTEGER)).toBe(false);
    expect(mayBeRounded(1.5)).toBe(false);
    expect(mayBeRounded(null)).toBe(false);
    expect(mayBeRounded(undefined)).toBe(false);
  });
});

describe("upsertPending / dropPending", () => {
  it("同じ名前は 1 個に置き換え、除く", () => {
    const l = upsertPending(upsertPending([], "a", "1"), "b", "2");
    expect(upsertPending(l, "a", "0")).toEqual([{ name: "b", value: "2" }, { name: "a", value: "0" }]);
    expect(dropPending(l, "a")).toEqual([{ name: "b", value: "2" }]);
    expect(dropPending(l, "zz")).toBe(l);
  });
});

describe("物理値入力と表示", () => {
  const conversion = { lsb: 0.1, offset: -40 };
  it("整数は四捨五入し、実際のrawを表示すると25.1に戻る", () => {
    const raw = physicalInputValue("25.06", conversion, "int");
    expect(raw).toBe(651);
    expect(physicalInputText(raw, conversion)).toBe("25.1");
    expect(physicalInputValue("25.04", conversion, "uint")).toBe(650);
    // 割り算の誤差（650.4999999999999）で丸めの境界がずれない。負の値は 0 から遠い側へ
    expect(physicalInputValue("25.05", conversion, "int")).toBe(651);
    expect(physicalInputValue("-105.05", conversion, "int")).toBe(-651);
    // 誤差の範囲を超える小数部分は変えない（.49 は切り捨てる）
    expect(physicalInputValue("10000000000001.49", { lsb: 1, offset: 1 }, "int")).toBe(10000000000000);
    expect(physicalInputValue("10000000000001.5", { lsb: 1, offset: 1 }, "int")).toBe(10000000000001);
    expect(physicalInputValue("25.06", conversion, "float")).toBeCloseTo(650.6);
  });
  it("現在値・反映待ち・固定・古い保存値もrawから換算する", () => {
    for (const raw of [651, "651", "0x28b"]) expect(physicalInputText(raw, conversion)).toBe("25.1");
    expect(physicalInputText(651, { lsb: 1, offset: 0 })).toBe("651");
    // 安全整数は丸めない（欄の値を書き戻しても同じ生の値になる）
    const big = { lsb: 1, offset: 1 };
    expect(physicalInputText(1234567890123456, big)).toBe("1234567890123457");
    expect(physicalInputValue(physicalInputText(1234567890123456, big), big, "int")).toBe(1234567890123456);
  });
  it("空欄、非数値、ゼロのlsb、安全に送れない整数や集約型を拒否する", () => {
    expect(physicalInputValue("", conversion, "int")).toBeNull();
    expect(physicalInputValue("abc", conversion, "int")).toBeNull();
    expect(physicalInputValue("1", { lsb: 0, offset: 0 }, "int")).toBeNull();
    expect(physicalInputValue("90071992547409930", conversion, "int")).toBeNull();
    expect(physicalInputValue("1", conversion, "struct")).toBeNull();
  });
});

describe("convertSliderRange", () => {
  it("lsb 0.1・offset -40 の物理値の範囲を生の値にし、戻すと元に戻る", () => {
    const conv = { lsb: 0.1, offset: -40 };
    const raw = convertSliderRange({ min: -40, max: 60, step: 0.5 }, conv, true);
    expect(raw).toEqual({ min: 0, max: 1000, step: 5 });
    expect(convertSliderRange(raw, conv, false)).toEqual({ min: -40, max: 60, step: 0.5 });
    // 十進小数の誤差を残さない（0.1 * 3 = 0.30000000000000004 にしない）
    expect(convertSliderRange({ min: 3, max: 7, step: 1 }, { lsb: 0.1, offset: 0 }, false)).toEqual({ min: 0.3, max: 0.7, step: 0.1 });
  });
  it("lsb が負なら最小と最大を入れ替え、刻みは |lsb| で換算する", () => {
    const conv = { lsb: -2, offset: 10 };
    const raw = convertSliderRange({ min: 0, max: 100, step: 4 }, conv, true);
    expect(raw).toEqual({ min: -45, max: 5, step: 2 });
    expect(convertSliderRange(raw, conv, false)).toEqual({ min: 0, max: 100, step: 4 });
  });
  it("16 桁の安全整数の最小・最大は、切り替えても変わらない", () => {
    const range = { min: -1000000000000001, max: 1000000000000001, step: 1 };
    expect(convertSliderRange(range, { lsb: 1, offset: 2 }, true)).toEqual({ min: -1000000000000003, max: 999999999999999, step: 1 });
    expect(convertSliderRange(range, { lsb: 1, offset: 0 }, false)).toEqual(range);
  });
  it("刻みが 0 以下や非有限になるときは元の刻みのまま", () => {
    expect(convertSliderRange({ min: 0, max: 1, step: 1e-200 }, { lsb: 1e-200, offset: 0 }, false).step).toBe(1e-200);
    expect(convertSliderRange({ min: 0, max: 1, step: 1 }, { lsb: 1e-320, offset: 0 }, true).step).toBe(1);
  });
});

describe("stepNumberText", () => {
  it("生の値の 10 進の整数は 1 ずつ増減し、2^53 を超えても丸めない", () => {
    expect(stepNumberText("7", 1)).toBe("8");
    expect(stepNumberText(" -1 ", 1)).toBe("0");
    expect(stepNumberText("+5", -10)).toBe("-5");
    expect(stepNumberText("9007199254740993", 1)).toBe("9007199254740994");
  });
  it("16 進は書き方・桁数・大文字小文字を保つ", () => {
    expect(stepNumberText("0x1F4", 1)).toBe("0x1F5");
    expect(stepNumberText("0x00ff", 1)).toBe("0x0100");
    expect(stepNumberText("0X0a", -1)).toBe("0X09");
    expect(stepNumberText("0x0", -1)).toBe("-0x1");
    expect(stepNumberText("-0x10", 10)).toBe("-0x06");
    expect(stepNumberText("0x20000000000001", 1)).toBe("0x20000000000002");
  });
  it("小数は 1 ずつ増減して誤差を残さず、空欄は 0 から始める", () => {
    expect(stepNumberText("1.5", 1)).toBe("2.5");
    expect(stepNumberText("0.1", 10)).toBe("10.1");
    expect(stepNumberText("", 1)).toBe("1");
    expect(stepNumberText("  ", -10)).toBe("-10");
  });
  it("文字や複数の値など、増減できないものは null", () => {
    expect(stepNumberText("'A'", 1)).toBeNull();
    expect(stepNumberText("1|2|3", 1)).toBeNull();
    expect(stepNumberText("abc", 1)).toBeNull();
  });
  it("物理値は |lsb| ずつ増減し、↑ は必ず表示の値が増える", () => {
    expect(stepNumberText("25.1", 1, 0.1)).toBe("25.2");
    expect(stepNumberText("25.1", -10, 0.1)).toBe("24.1");
    expect(stepNumberText("0.3", 1, -0.1)).toBe("0.4");
    expect(stepNumberText("", 1, 0.5)).toBe("0.5");
    expect(stepNumberText("abc", 1, 0.1)).toBeNull();
    // 16 桁の安全整数を 15 桁に丸めない（↑ で値が減らない）
    expect(stepNumberText("1000000000000001", 1, 2)).toBe("1000000000000003");
  });
});
