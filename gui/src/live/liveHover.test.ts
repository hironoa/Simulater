import { describe, expect, it } from "vitest";
import { selectLiveRunning, type LiveMode } from "./liveStore";
import { LiveRecord } from "./liveRecord";
import { readLiveHover, getLiveHoverWriteAction } from "./liveHover";

describe("getLiveHoverWriteAction", () => {
  it("初回はすぐ書き込む", () => {
    expect(getLiveHoverWriteAction(null, 10, null, 0)).toBe("write");
  });
  it("時刻が変わっても100ms未満は再試行に回す", () => {
    expect(getLiveHoverWriteAction(10, 109, 0, 5)).toBe("retry");
    expect(getLiveHoverWriteAction(10, 110, 0, 5)).toBe("write");
  });
  it("同じ標本時刻は間隔にかかわらず再試行もしない", () => {
    expect(getLiveHoverWriteAction(10, 50, 5, 5)).toBe("none");
    expect(getLiveHoverWriteAction(10, 1000, 5, 5)).toBe("none");
  });
  it("ホバーを消した直後の再進入も書き込み間隔を守る", () => {
    expect(getLiveHoverWriteAction(10, 50, null, 0)).toBe("retry");
    expect(getLiveHoverWriteAction(10, 110, null, 0)).toBe("write");
  });
});

describe("selectLiveRunning", () => {
  it.each<[LiveMode, boolean, boolean]>([
    ["live", true, true],
    ["live", false, false],
    ["offline", true, false],
    ["offline", false, false],
    ["detecting", true, false],
    ["detecting", false, false],
  ])("mode=%s、running=%s の判定は %s", (mode, running, expected) => {
    expect(selectLiveRunning({ mode, sim: { running } })).toBe(expected);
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
