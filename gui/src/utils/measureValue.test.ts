import { describe, expect, it } from "vitest";
import { getDisplayConversion } from "./helpers";
import { formatMeasureValue } from "./measureValue";

describe("formatMeasureValue", () => {
  it("表示用のLSBとオフセットで換算し、状態名を添える", () => {
    const conv = getDisplayConversion("a", { a: "0.1" }, { a: "-1" }, "physical");
    expect(formatMeasureValue(12, conv, "運転")).toBe("0.2 (運転)");
  });
  it("生値表示では換算せず、小数を有効7桁に丸める", () => {
    const conv = getDisplayConversion("a", { a: "0.1" }, { a: "-1" }, "raw");
    expect(formatMeasureValue(-96.02936553955078, conv)).toBe("-96.02937");
    expect(formatMeasureValue(4294967295, conv)).toBe("4294967295");
  });
  it("空の状態名も停止時と同じ書式を保つ", () => {
    expect(formatMeasureValue(0, { lsb: 1, offset: 0 }, "")).toBe("0 ()");
  });
});
