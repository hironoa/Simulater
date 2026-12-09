import { describe, expect, it } from "vitest";
import { LiveRecord } from "./liveRecord";
import { readLiveHover, shouldWriteLiveHover } from "./liveHover";

describe("shouldWriteLiveHover", () => {
  it("初回はすぐ書き込む", () => {
    expect(shouldWriteLiveHover(null, 10, null, 0)).toBe(true);
  });
  it("時刻が変わっても100ms未満は書き込まない", () => {
    expect(shouldWriteLiveHover(10, 109, 0, 5)).toBe(false);
    expect(shouldWriteLiveHover(10, 110, 0, 5)).toBe(true);
  });
  it("同じ標本時刻は間隔にかかわらず書き込まない", () => {
    expect(shouldWriteLiveHover(10, 1000, 5, 5)).toBe(false);
  });
  it("ホバーを消した直後の再進入も書き込み間隔を守る", () => {
    expect(shouldWriteLiveHover(10, 50, null, 0)).toBe(false);
    expect(shouldWriteLiveHover(10, 110, null, 0)).toBe(true);
  });
});

describe("readLiveHover", () => {
  it("選択した標本の生値をコピーし、NaNと存在しない値を含めない", () => {
    const record = new LiveRecord();
    record.append(0, ["a", "b"], [[1, NaN], [-96.02936553955078, 2]]);
    const hover = readLiveHover(record, { index: 0, timeMs: 0 });
    expect(hover).toEqual({ timeMs: 0, values: { a: 1 } });
    expect(readLiveHover(record, { index: 1, timeMs: 5 })).toEqual({
      timeMs: 5, values: { a: -96.02936553955078, b: 2 },
    });
    expect(readLiveHover(record, { index: 2, timeMs: 10 }).values).toEqual({});
    record.clear();
    expect(hover).toEqual({ timeMs: 0, values: { a: 1 } });
  });
});
