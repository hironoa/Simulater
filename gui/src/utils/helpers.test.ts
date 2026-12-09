import { describe, expect, it } from "vitest";
import { detectUndefinedValue, formatPhysical } from "./helpers";

describe("detectUndefinedValue", () => {
  it("十万点を超える記録でもスタックを溢れさせない（ライブ記録の一時停止で使う）", () => {
    const data = Array.from({ length: 300_000 }, (_, i) => i % 100);
    data[5] = 65535;
    expect(detectUndefinedValue(data)).toEqual([65535]);
    expect(detectUndefinedValue(data.map((v) => (v === 65535 ? 1 : v)))).toBeNull();
  });
});

describe("formatPhysical", () => {
  it.each([
    [-96.02936553955078, -96.02937],
    [0.000123456789, 0.0001234568],
    [1.23456789e-12, 1.234568e-12],
  ])("換算なしの小数 %s を有効7桁に丸める", (value, expected) => {
    expect(formatPhysical(value, { lsb: 1, offset: 0 })).toBe(expected);
  });
  it.each([0, -123456789, 4294967295, Number.MAX_SAFE_INTEGER])("換算なしの整数 %s は丸めない", value => {
    expect(formatPhysical(value, { lsb: 1, offset: 0 })).toBe(value);
  });
  it.each([{ lsb: 0.1, offset: 0 }, { lsb: 1, offset: 1 }])("換算あり %s は整数も従来どおり丸める", conv => {
    expect(formatPhysical(123456789, conv)).toBe(123456800);
    expect(formatPhysical(-96.02936553955078, conv)).toBe(-96.02937);
  });
});
