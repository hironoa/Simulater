import { describe, it, expect } from "vitest";
import { niceTicks, formatTick, formatTicks, laneRange, fitText, traceStepLine, drawLive, liveHoverData, type LiveCanvasContext, type LiveCanvasLane } from "./liveCanvas";
import { rightAxisWidth, rightMargin, visibleRightAxes, leftMargin, maxTitleWidth, truncateTitle } from "../utils/laneLabels";
import { fitLabel } from "../utils/fitLabel";
import { getStateColor } from "../utils/stateNames";
import { getDarkerColor } from "../utils/helpers";
import { fitLiveLabels } from "./liveLayout";
import { LiveRecord } from "./liveRecord";

const id = { lsb: 1, offset: 0 };

describe("niceTicks", () => {
  it("1・2・5 刻みで範囲の中の目盛りを返す", () => {
    expect(niceTicks(0, 10000, 3)).toEqual([0, 5000, 10000]);
    expect(niceTicks(0, 2000, 2)).toEqual([0, 1000, 2000]);
    expect(niceTicks(-1.5, -0.5, 2)).toEqual([-1.5, -1, -0.5]);
  });
  it("小数の誤差を値に残さない", () => {
    expect(niceTicks(0, 0.3, 3)).toEqual([0, 0.1, 0.2, 0.3]);
  });
  it("大きな基準値の近くの小さな間隔もつぶさない", () => {
    const t = niceTicks(1e12 + 1, 1e12 + 2, 3);
    expect(t).toEqual([1e12 + 1, 1e12 + 1.5, 1e12 + 2]);
    expect(new Set(formatTicks(t)).size).toBe(3);
    expect(niceTicks(1e12 + 1, 1e12 + 5, 4)).toEqual([1e12 + 1, 1e12 + 2, 1e12 + 3, 1e12 + 4, 1e12 + 5]);
  });
  it("1e-20 より細かい間隔でも目盛りを失わない", () => {
    const t = niceTicks(1e-24, 2e-24, 3);
    expect(t.length).toBeGreaterThan(1);
    expect(t.every((v) => v >= 1e-24 * 0.999 && v <= 2e-24 * 1.001)).toBe(true);
    expect(new Set(formatTicks(t)).size).toBe(t.length);
  });
  it("幅のない範囲は 1 本、数でない範囲は空", () => {
    expect(niceTicks(5, 5, 3)).toEqual([5]);
    expect(niceTicks(NaN, 1, 3)).toEqual([]);
  });
});

describe("formatTick", () => {
  it("桁区切りを付ける", () => {
    expect(formatTick(10000)).toBe("10,000");
    expect(formatTick(-0.5)).toBe("-0.5");
  });
  it("間隔の小さい目盛りも区別できる桁数で書く", () => {
    const labels = formatTicks(niceTicks(0.000001, 0.0000014, 3));
    expect(new Set(labels).size).toBe(labels.length);
    expect(labels.length).toBeGreaterThan(1);
    expect(formatTicks([0.1, 0.2, 0.3])).toEqual(["0.1", "0.2", "0.3"]);
    expect(formatTicks([1.00001, 1.00002])).toEqual(["1.00001", "1.00002"]);
    expect(formatTicks([0, 5000, 10000])).toEqual(["0", "5,000", "10,000"]);
    const tiny = formatTicks([1e-9, 2e-9, 3e-9]);
    expect(new Set(tiny).size).toBe(3);
  });
});

describe("laneRange", () => {
  it("窓の中の値に余白を付ける", () => {
    const r = laneRange(Float64Array.from([0, 100, 50]), 0, 3, id, null, null)!;
    expect(r.lo).toBeCloseTo(-8);
    expect(r.hi).toBeCloseTo(108);
  });
  it("窓の外の値と NaN は見ない", () => {
    const r = laneRange(Float64Array.from([999, 1, NaN, 3, -999]), 1, 4, id, null, null)!;
    expect(r.lo).toBeLessThan(1);
    expect(r.hi).toBeGreaterThan(3);
    expect(r.hi).toBeLessThan(4);
  });
  it("平らな信号は上下に広げて真ん中に描く", () => {
    const r = laneRange(Float64Array.from([3000, 3000]), 0, 2, id, null, null)!;
    expect((r.lo + r.hi) / 2).toBeCloseTo(3000);
    expect(r.hi).toBeGreaterThan(r.lo);
  });
  it("固定の範囲はそのまま使う", () => {
    expect(laneRange(Float64Array.from([1, 2]), 0, 2, id, 0, 10)).toEqual({ lo: 0, hi: 10 });
  });
  it("物理値に変換した範囲を返す（lsb が負でも lo < hi）", () => {
    const r = laneRange(Float64Array.from([0, 10]), 0, 2, { lsb: -2, offset: 5 }, null, null)!;
    expect(r.lo).toBeLessThan(-15);
    expect(r.hi).toBeGreaterThan(5);
  });
  it("値がひとつもなければ null", () => {
    expect(laneRange(Float64Array.from([NaN]), 0, 1, id, null, null)).toBeNull();
    expect(laneRange(undefined, 0, 0, id, null, null)).toBeNull();
  });
});

describe("fitText", () => {
  const ctx = { measureText: (s: string) => ({ width: s.length * 10 }) as TextMetrics };
  it("収まればそのまま、収まらなければ末尾を … にする", () => {
    expect(fitText(ctx, "abc", 30)).toBe("abc");
    expect(fitText(ctx, "abcdef", 40)).toBe("abc…");
  });
});

describe("traceStepLine", () => {
  const rec = () => {
    const ops: string[] = [];
    return { ops, moveTo: (x: number, y: number) => { ops.push(`M${x},${y}`); }, lineTo: (x: number, y: number) => { ops.push(`L${x},${y}`); } };
  };
  it("階段状に描く（次の点まで前の値を保つ）", () => {
    const c = rec();
    traceStepLine(c, Float64Array.from([0, 1, 2]), Float64Array.from([5, 7, 7]), 0, 3, (s) => s * 10, (v) => v);
    expect(c.ops).toEqual(["M0,5", "L0,5", "L10,5", "L10,7", "L20,7", "L20,7"]);
  });
  it("同じ列に入る点は 最小・最大・最後 にまとめる", () => {
    const c = rec();
    // 10 点が 1px に入る: 列 0 に 0..9、列 1 に 10
    const steps = Float64Array.from({ length: 11 }, (_, i) => i);
    const col = Float64Array.from([5, 9, 1, 4, 4, 4, 4, 4, 4, 3, 8]);
    traceStepLine(c, steps, col, 0, 11, (s) => (s < 10 ? 0 : 1), (v) => v);
    expect(c.ops).toEqual(["M0,5", "L0,1", "L0,9", "L0,3", "L1,3", "L1,8"]);
  });
  it("NaN で線を切る", () => {
    const c = rec();
    traceStepLine(c, Float64Array.from([0, 1, 2, 3]), Float64Array.from([1, NaN, 2, 2]), 0, 4, (s) => s * 10, (v) => v);
    expect(c.ops).toEqual(["M0,1", "L0,1", "M20,2", "L20,2", "L30,2", "L30,2"]);
  });
  it("窓の外の点は描かない", () => {
    const c = rec();
    traceStepLine(c, Float64Array.from([0, 1, 2]), Float64Array.from([1, 2, 3]), 1, 2, (s) => s * 10, (v) => v);
    expect(c.ops).toEqual(["M10,2", "L10,2"]);
  });
});

describe("liveHoverData", () => {
  const lanes: LiveCanvasLane[] = [{ top: 10, height: 100, series: [
    { sig: "a", label: "a", color: "#f00", conv: { lsb: 0.1, offset: 1 }, unit: "V",
      yMin: null, yMax: null, lineWidth: 1, modeMapping: { 2: "運転" } },
    { sig: "missing", label: "missing", color: "#00f", conv: id, yMin: null, yMax: null, lineWidth: 1 },
  ] }];
  const record = () => {
    const r = new LiveRecord();
    r.append(10, ["a", "missing"], [[1, NaN], [2, NaN], [3, NaN], [4, NaN]]);
    return r;
  };
  it.each([[55, 1], [57, 1], [60, 2]])("時刻%sでは、それ以前の最も近い標本%sを選ぶ", (time, index) => {
    expect(liveHoverData(record(), lanes, 1, 4, time, 5, "full")).toMatchObject({ index, timeMs: (10 + index) * 5 });
  });
  it("窓より前と空の窓では標本を選ばない", () => {
    expect(liveHoverData(record(), lanes, 1, 4, 54, 5, "full")).toBeNull();
    expect(liveHoverData(record(), lanes, 2, 2, 60, 5, "full")).toBeNull();
  });
  it.each([["off", []], ["value-only", ["1.2 V"]], ["full", ["1.2 V : 運転"]]] as const)(
    "%s: 物理値・単位・状態名を既存書式で表示し、NaNは除く", (mode, texts) => {
      const result = liveHoverData(record(), lanes, 0, 4, 55, 5, mode)!;
      expect(result.labels[0].map(label => label.text)).toEqual(texts);
      if (mode !== "off") expect(result.labels[0][0]).toMatchObject({ physical: 1.2, seriesIndex: 0 });
    });
  it("変換による浮動小数の誤差はformatPhysicalで丸める", () => {
    const r = new LiveRecord(); r.append(0, ["a"], [[3]]);
    const lane = { ...lanes[0], series: [{ ...lanes[0].series[0], conv: { lsb: 0.1, offset: 0 } }] };
    expect(liveHoverData(r, [lane], 0, 1, 0, 1, "full")!.labels[0][0].text).toBe("0.3 V");
  });
  it("未定義の状態名は付けず、単位がなければ空白も付けない", () => {
    const lane = { ...lanes[0], series: [{ ...lanes[0].series[0], conv: id, unit: undefined }] };
    expect(liveHoverData(record(), [lane], 0, 4, 50, 5, "full")!.labels[0][0].text).toBe("1");
  });
});

describe("drawLive", () => {
  const fake = () => {
    const calls: string[] = [];
    const f = (name: string) => (...a: unknown[]) => { calls.push(`${name}(${a.join(",")})`); };
    const paints: { text: string; x: number; y: number; color: unknown; font: string; align: string; baseline: string }[] = [];
    const ctx = {
      fillRect: f("fillRect"), globalAlpha: 1,
      beginPath: f("beginPath"), moveTo: f("moveTo"), lineTo: f("lineTo"), stroke: f("stroke"), strokeText: f("strokeText"), setLineDash: f("setLineDash"),
      fillText: (text: string, x: number, y: number) => {
        f("fillText")(text, x, y);
        paints.push({ text, x, y, color: ctx.fillStyle, font: ctx.font, align: ctx.textAlign, baseline: ctx.textBaseline });
      },
      measureText: (s: string) => ({ width: s.length * 6 }) as TextMetrics, clearRect: f("clearRect"), save: f("save"), restore: f("restore"),
      rect: f("rect"), clip: f("clip"), setTransform: f("setTransform"),
      strokeStyle: "", fillStyle: "", lineWidth: 1, font: "", textAlign: "left", textBaseline: "top", lineJoin: "round",
    } as unknown as LiveCanvasContext;
    return { ctx, calls, paints };
  };
  const style = { axisColor: "#000", splitColor: "#ccc", left: 150, right: 20 };
  const lane = (sig: string) => ({ top: 10, height: 100, series: [{ sig, color: "#f00", label: sig, conv: id, yMin: null, yMax: null, lineWidth: 1.5 }] });

  const stateLane = (): LiveCanvasLane => ({ ...lane("a"), series: [{ ...lane("a").series[0],
    conv: { lsb: 10, offset: 100 }, modeMapping: { 0: "停止", 1: "運転" } }] });
  const states = (values = [0, 0, 1, 1, 1]) => {
    const r = new LiveRecord();
    r.append(0, ["a"], values.map(v => [v]));
    return r;
  };
  const bands = (calls: string[]) => calls.filter(c => c.startsWith("fillRect("));
  const stateText = (calls: string[]) => calls.filter(c => /^fillText\((停止|運転),/.test(c));

  it.each(["bg-only", "full"] as const)("%s: 生の値の連続区間に帯を2つ描き、fullだけ状態名を描く", mode => {
    const { ctx, calls } = fake();
    drawLive(ctx, 600, 200, 1, states(), [stateLane()], 5, 1, style, mode);
    expect(bands(calls)).toEqual(["fillRect(150,10,215,100)", "fillRect(365,10,215,100)"]);
    expect(stateText(calls)).toHaveLength(mode === "full" ? 2 : 0);
    expect(calls.indexOf(bands(calls)[1])).toBeLessThan(calls.indexOf("clip()"));
  });
  it("off は帯も状態名も描かない", () => {
    const { ctx, calls } = fake();
    drawLive(ctx, 600, 200, 1, states(), [stateLane()], 5, 1, style, "off");
    expect(bands(calls)).toHaveLength(0);
    expect(stateText(calls)).toHaveLength(0);
  });
  it("状態名にない値やNaNの区間は描かない", () => {
    const { ctx, calls } = fake();
    drawLive(ctx, 600, 200, 1, states([0, 0, 9, NaN, 1]), [stateLane()], 5, 1, style, "full");
    expect(bands(calls)).toEqual(["fillRect(150,10,215,100)"]);
    expect(stateText(calls)).toHaveLength(1);
  });
  it("重ね表示は状態名のある最初の系列だけに帯を描く", () => {
    const { ctx, calls } = fake();
    const l = { ...stateLane(), series: [...lane("missing").series, ...stateLane().series, ...stateLane().series] };
    drawLive(ctx, 600, 200, 1, states(), [l], 5, 1, style, "full");
    expect(bands(calls)).toHaveLength(2);
    expect(stateText(calls)).toHaveLength(2);
  });
  it("窓の外の値は見ず、文字が入らない帯では名前を省略する", () => {
    const { ctx, calls } = fake();
    drawLive(ctx, 180, 200, 1, states([9, 9, 0, 0, 1, 1, 1]), [stateLane()], 5, 1, style, "full");
    expect(bands(calls)).toEqual(["fillRect(150,10,5,100)", "fillRect(155,10,5,100)"]);
    expect(stateText(calls)).toHaveLength(0);
  });
  it("区間数が横幅を超えるときは1px未満の帯を描かない", () => {
    const { ctx, calls } = fake();
    drawLive(ctx, 174, 200, 1, states([0, 1, 0, 1, 0, 0, 0]), [stateLane()], 7, 1, style, "bg-only");
    expect(bands(calls)).toHaveLength(1);
    expect(Number(bands(calls)[0].split(",")[2])).toBeGreaterThanOrEqual(1);
  });

  it("直近 n 点を描き、横軸は窓の幅で固定する", () => {
    const r = new LiveRecord();
    r.append(0, ["a"], Array.from({ length: 10 }, (_, i) => [i]));
    const { ctx, calls } = fake();
    const d = drawLive(ctx, 600, 200, 2, r, [lane("a")], 4, 5, style);
    expect(d).toMatchObject({ points: 4, xMin: 30, xMax: 45 });
    expect(calls[0]).toBe("setTransform(2,0,0,2,0,0)");
    // レーン名は枠の左、縦の中央に書く
    expect(calls.some((c) => /^fillText\(a,5,53\)$/.test(c))).toBe(true);
  });

  it("点数が窓に満たないときも横軸の幅は窓の分を取り、記録にない信号は描かない", () => {
    const r = new LiveRecord();
    r.append(0, ["a"], [[1], [null]]);
    const { ctx } = fake();
    const d = drawLive(ctx, 600, 200, 1, r, [lane("a"), lane("zz")], 100, 1, style);
    expect(d.xMax).toBe(99);
    expect(d.points).toBe(2);
  });

  it("重ね表示では同じレーンに全系列の線と色付きラベルを描く", () => {
    const r = new LiveRecord();
    r.append(0, ["a", "b"], [[1, 10], [2, 20]]);
    const { ctx, calls } = fake();
    const overlap = { ...lane("a"), series: [...lane("a").series, ...lane("b").series] };
    expect(drawLive(ctx, 600, 200, 1, r, [overlap], 2, 1, style).points).toBe(4);
    expect(calls.filter(c => c === "clip()")).toHaveLength(2);
    expect(calls.some(c => c.startsWith("fillText(a,"))).toBe(true);
    expect(calls.some(c => c.startsWith("fillText(b,"))).toBe(true);
  });

  // 系列ごとの線の y の範囲（clip の後の moveTo / lineTo から stroke まで）
  const lineSpans = (calls: string[]) => {
    const spans: { min: number; max: number }[] = [];
    let cur: number[] | null = null;
    for (const c of calls) {
      if (c === "clip()") cur = [];
      else if (cur && /^(moveTo|lineTo)\(/.test(c)) cur.push(Number(c.slice(c.indexOf(",") + 1, -1)));
      else if (cur && c === "stroke()") { spans.push({ min: Math.min(...cur), max: Math.max(...cur) }); cur = null; }
    }
    return spans;
  };
  const twoScales = () => {
    const r = new LiveRecord();
    r.append(0, ["a", "b"], [[0, 0], [1, 1000]]);
    return r;
  };
  const overlapAB = (syncRange: boolean) => ({ ...lane("a"), series: [...lane("a").series, ...lane("b").series], syncRange });

  it("同期しない重ね表示は、系列ごとの範囲でレーンの高さいっぱいに描く", () => {
    const { ctx, calls } = fake();
    drawLive(ctx, 600, 200, 1, twoScales(), [overlapAB(false)], 2, 1, style);
    const [a, b] = lineSpans(calls);
    expect(a.max - a.min).toBeGreaterThan(80);
    expect(b.max - b.min).toBeGreaterThan(80);
  });

  it("同期しない重ね表示で、片方の固定範囲がもう片方を切らない", () => {
    const { ctx, calls } = fake();
    const l = overlapAB(false);
    l.series[0] = { ...l.series[0], yMin: 0, yMax: 1 };
    drawLive(ctx, 600, 200, 1, twoScales(), [l], 2, 1, style);
    const b = lineSpans(calls)[1];
    expect(b.min).toBeGreaterThanOrEqual(10);
    expect(b.max).toBeLessThanOrEqual(110);
    expect(b.max - b.min).toBeGreaterThan(80);
  });

  it("同期する重ね表示は、全系列に共通の範囲で描く", () => {
    const { ctx, calls } = fake();
    drawLive(ctx, 600, 200, 1, twoScales(), [overlapAB(true)], 2, 1, style);
    const [a, b] = lineSpans(calls);
    expect(a.max - a.min).toBeLessThan(1);
    expect(b.max - b.min).toBeGreaterThan(80);
  });

  it("同じ syncGroup の並べたレーンは同じ範囲、syncGroup のないレーンは自分の範囲", () => {
    const group = [lane("a").series[0], lane("b").series[0]];
    const synced = (sig: string) => ({ ...lane(sig), syncKey: "a,b", rangeSeries: group });
    const { ctx, calls } = fake();
    drawLive(ctx, 600, 200, 1, twoScales(), [synced("a"), synced("b")], 2, 1, style);
    const [a, b] = lineSpans(calls);
    expect(a.max - a.min).toBeLessThan(1);
    expect(b.max - b.min).toBeGreaterThan(80);
    const own = fake();
    drawLive(own.ctx, 600, 200, 1, twoScales(), [lane("a"), lane("b")], 2, 1, style);
    expect(lineSpans(own.calls)[0].max - lineSpans(own.calls)[0].min).toBeGreaterThan(80);
  });

  it("名前を左5pxに14pxの高さ・4px間隔で中央配置し、目盛りを信号色で描く", () => {
    const { ctx, calls, paints } = fake();
    drawLive(ctx, 600, 200, 1, twoScales(), [overlapAB(true)], 2, 1, style);
    expect(paints.find(p => p.text === "a")).toMatchObject({ x: 5, y: 44, align: "left", baseline: "top", font: "bold 10px sans-serif" });
    expect(paints.find(p => p.text === "b")).toMatchObject({ x: 5, y: 62 });
    expect(paints.find(p => p.x === 146)).toMatchObject({ color: "#f00", align: "right", font: '10px "BIZ UDGothic", "JetBrains Mono", monospace' });
    expect(calls.indexOf("strokeText(a,5,44)")).toBeLessThan(calls.indexOf("fillText(a,5,44)"));
    // clip より前の線は下端の枠と縦軸だけ。
    expect(calls.slice(0, calls.indexOf("clip()")).filter(c => /^(moveTo|lineTo)/.test(c)))
      .toEqual(["moveTo(150,110.5)", "lineTo(580,110.5)", "moveTo(150,10)", "lineTo(150,110)"]);
  });
  it("同期しない右軸は自身の範囲・色で35pxずつ外へ並べる", () => {
    const { ctx, calls, paints } = fake();
    const l = overlapAB(false);
    l.series[1] = { ...l.series[1], color: "#00f" };
    l.series.push({ ...l.series[1], sig: "c", color: "#0f0" });
    const r = twoScales();
    r.append(2, ["a", "b", "c"], [[1, 1000, 10000], [1, 1000, 20000]]);
    drawLive(ctx, 600, 200, 1, r, [l], 4, 1, style);
    expect(calls).toContain("moveTo(580,10)");
    expect(calls).toContain("moveTo(615,10)");
    expect(paints.find(p => p.x === 584 && p.text === "1000")).toMatchObject({ color: "#00f", align: "left" });
    expect(paints.find(p => p.x === 619 && p.text === "20000")).toMatchObject({ color: "#0f0" });
  });
  it.each([
    ["a", "solid", "setLineDash()"], ["a", "dashed", "setLineDash(7.5,7.5)"],
    ["a", "dotted", "setLineDash(1.5,4.5)"], ["EXP", undefined, "setLineDash(7.5,7.5)"],
    ["期待値", undefined, "setLineDash(7.5,7.5)"],
  ] as const)("%s / %s の線種を反映する", (sig, lineType, expected) => {
    const { ctx, calls } = fake();
    const r = new LiveRecord(); r.append(0, [sig], [[0], [1]]);
    const l: LiveCanvasLane = lane(sig); l.series[0].lineType = lineType;
    drawLive(ctx, 600, 200, 1, r, [l], 2, 1, style);
    expect(calls.slice(calls.indexOf("clip()")).find(c => c.startsWith("setLineDash"))).toBe(expected);
  });
  it.each([false, true])("状態名をfitLabelで折り返して中央に描く（dark=%s）", dark => {
    const { ctx, calls, paints } = fake();
    const l = stateLane(); l.series[0].modeMapping = { 0: "長い状態名を折り返す" };
    const fitted = fitLabel("長い状態名を折り返す", 42, 96)!;
    drawLive(ctx, 220, 200, 1, states([0, 0]), [l], 2, 1, { ...style, dark }, "full");
    const lines = fitted.text.split("\n");
    const texts = paints.filter(p => lines.includes(p.text));
    expect(texts).toHaveLength(lines.length);
    texts.forEach((p, i) => {
      expect(p).toMatchObject({ x: 175, y: 60 - lines.length * fitted.lineHeight / 2 + i * fitted.lineHeight,
        font: `600 ${fitted.fontSize}px "BIZ UDGothic", "JetBrains Mono", monospace`,
        color: dark ? getStateColor(0) : getDarkerColor(getStateColor(0), 0.6) });
    });
    expect(calls.some(c => c.startsWith("strokeText("))).toBe(!dark);
  });
  it("高さに入らない状態名と非表示の信号名は描かない", () => {
    const { ctx, paints } = fake();
    const l = stateLane(); l.height = 10; l.series[0].label = "";
    drawLive(ctx, 600, 200, 1, states(), [l], 5, 1, style, "full");
    expect(paints.some(p => ["a", "停止", "運転"].includes(p.text))).toBe(false);
  });
  it("描いた目盛りの最大文字数を符号・小数も含めて返す", () => {
    const { ctx, paints } = fake();
    const l = lane("a"); l.series[0].yMin = -10000; l.series[0].yMax = 20000;
    const result = drawLive(ctx, 600, 200, 1, states(), [l], 5, 1, style);
    expect(result.maxTickCharacters).toBe(6); // -10000
    expect(result.maxTickCharacters).toBe(Math.max(...paints.filter(p => p.x === 146).map(p => p.text.length)));
    l.series[0].yMin = 0.000001; l.series[0].yMax = 0.0000014;
    expect(drawLive(ctx, 600, 200, 1, states(), [l], 5, 1, style).maxTickCharacters).toBe(9);
  });

  it("縦軸の値だけ桁区切りを付けず、横軸は桁区切りを保つ", () => {
    const { ctx, paints } = fake();
    const l = lane("a"); l.series[0].yMin = 0; l.series[0].yMax = 12000;
    drawLive(ctx, 600, 200, 1, states(), [l], 5, 3000, style);
    const yLabels = paints.filter(p => p.x === 146);
    expect(yLabels.some(p => p.text === "10000")).toBe(true);
    expect(yLabels.every(p => !p.text.includes(","))).toBe(true);
    expect(paints.some(p => p.y === 114 && p.text.includes(","))).toBe(true);
  });
  it.each([[9990, 9999.6, 5], [-9999.6, -9990, 6]])(
    "目盛りより長い範囲端の丸めた文字数も含める（%s〜%s）", (lo, hi, expected) => {
      const { ctx, paints } = fake();
      const l = lane("a"); l.series[0].yMin = lo; l.series[0].yMax = hi;
      const result = drawLive(ctx, 600, 200, 1, states(), [l], 5, 1, style);
      const longestTick = Math.max(...paints.filter(p => p.x === 146).map(p => p.text.length));
      expect(longestTick).toBeLessThan(expected);
      expect(result.maxTickCharacters).toBe(expected);
    });

  it("10桁の右軸2本をキャンバス内に収め、軸間隔を広げる", () => {
    const r = new LiveRecord();
    r.append(0, ["a", "b", "c"], [[0, 1e9, 1e9], [2, 2e9, 2e9]]);
    const l: LiveCanvasLane = { ...lane("a"), syncRange: false,
      series: ["a", "b", "c"].map((sig, i) => ({ ...lane(sig).series[0], yMin: i ? 1e9 : 0, yMax: i ? 2e9 : 2 })) };
    const first = fake();
    const measured = drawLive(first.ctx, 600, 200, 1, r, [l], 2, 1, style);
    expect(measured.maxTickCharacters).toBe(3); // 0.5 などの小数目盛り
    expect(measured.maxRightTickCharacters).toBe(10);
    const width = rightAxisWidth(measured.maxRightTickCharacters);
    const expanded = { ...style, right: rightMargin(2, measured.maxRightTickCharacters), rightAxisWidth: width };
    const { ctx, calls, paints } = fake();
    drawLive(ctx, 600, 200, 1, r, [l], 2, 1, expanded);
    const plotR = 600 - expanded.right;
    expect(calls).toContain(`moveTo(${plotR},10)`);
    expect(calls).toContain(`moveTo(${plotR + width},10)`);
    const rightLabels = paints.filter(p => p.baseline === "middle" && p.align === "left");
    expect(new Set(rightLabels.map(p => p.x))).toEqual(new Set([plotR + 4, plotR + width + 4]));
    expect(rightLabels.length).toBeGreaterThan(0);
    expect(rightLabels.every(p => p.x + p.text.length * 6 <= 600)).toBe(true);
    expect(rightLabels.filter(p => p.x === plotR + 4).every(p => p.x + p.text.length * 6 < plotR + width)).toBe(true);
  });
  it("右軸の範囲端の丸めた文字数も左軸と別に返す", () => {
    const { ctx } = fake();
    const l: LiveCanvasLane = { ...lane("a"), syncRange: false,
      series: [{ ...lane("a").series[0], yMin: 0, yMax: 2 },
        { ...lane("b").series[0], yMin: 9990, yMax: 9999.6 }] };
    const result = drawLive(ctx, 600, 200, 1, twoScales(), [l], 2, 1, style);
    expect(result.maxTickCharacters).toBe(3); // 0.5 などの小数目盛り
    expect(result.maxRightTickCharacters).toBe(5);
  });

  it("幅600px・100文字の別名でも波形に半分以上の幅を残す", () => {
    const alias = "a".repeat(100);
    const original = lane("a"); original.series[0].label = alias;
    const { layout, titleWidth } = fitLiveLabels([original], 600);
    expect(titleWidth).toBe(maxTitleWidth(600));
    expect(layout[0].series[0].label).toBe(truncateTitle(alias, 180));
    expect(original.series[0].label).toBe(alias);
    const r = states();
    const first = fake();
    const measured = drawLive(first.ctx, 600, 200, 1, r, layout, 5, 1, style);
    const bounded = { ...style, left: leftMargin(true, titleWidth, measured.maxTickCharacters), right: rightMargin(0) };
    expect(600 - bounded.right - bounded.left).toBeGreaterThanOrEqual(300);
    const { ctx, paints, calls } = fake();
    drawLive(ctx, 600, 200, 1, r, layout, 5, 1, bounded);
    expect(paints.some(p => p.x === 5 && p.text === truncateTitle(alias, 180))).toBe(true);
    expect(calls).toContain(`rect(${bounded.left},10,${600 - bounded.right - bounded.left},100)`);
    expect(fitLiveLabels([original], 0).layout[0].series[0].label).toBe(alias);
  });

  it("幅600px・10系列・10桁では右軸を2本に制限して全波形を維持する", () => {
    const names = Array.from({ length: 10 }, (_, i) => `s${i}`);
    const r = new LiveRecord();
    r.append(0, names, [names.map(() => 1e9), names.map(() => 2e9)]);
    const l: LiveCanvasLane = { ...lane(names[0]), syncRange: false,
      series: names.map(sig => ({ ...lane(sig).series[0], yMin: 1e9, yMax: 2e9 })) };
    const { layout, titleWidth } = fitLiveLabels([l], 600);
    const axisWidth = rightAxisWidth(10);
    const rightAxes = visibleRightAxes(9, axisWidth, 600);
    const bounded = { ...style, left: leftMargin(true, titleWidth, 10), right: rightMargin(rightAxes, 10), rightAxes, rightAxisWidth: axisWidth };
    expect(rightAxes).toBe(2);
    expect(600 - bounded.left - bounded.right).toBeGreaterThanOrEqual(180);
    const { ctx, paints, calls } = fake();
    const result = drawLive(ctx, 600, 200, 1, r, layout, 2, 1, bounded);
    const plotR = 600 - bounded.right;
    const labels = paints.filter(p => p.baseline === "middle" && p.align === "left");
    expect(new Set(labels.map(p => p.x))).toEqual(new Set([plotR + 4, plotR + axisWidth + 4]));
    expect(calls.filter(c => c === "clip()")).toHaveLength(10);
    expect(result.points).toBe(20);
  });
  it("非表示の右軸の文字数は数えず、その系列も自身の範囲で描く", () => {
    const { ctx, calls } = fake();
    const l: LiveCanvasLane = { ...lane("a"), syncRange: false, series: [
      { ...lane("a").series[0], yMin: 0, yMax: 1 },
      { ...lane("b").series[0], yMin: 0, yMax: 1000 },
      { ...lane("c").series[0], yMin: 1e9, yMax: 2e9 },
    ] };
    const r = new LiveRecord(); r.append(0, ["a", "b", "c"], [[0, 0, 1e9], [1, 1000, 2e9]]);
    const result = drawLive(ctx, 600, 200, 1, r, [l], 2, 1, { ...style, rightAxes: 1 });
    expect(result.maxRightTickCharacters).toBe(4);
    expect(lineSpans(calls)[2]).toEqual({ min: 10, max: 110 });
    expect(drawLive(ctx, 600, 200, 1, r, [l], 2, 1, { ...style, rightAxes: 0 }).maxRightTickCharacters).toBe(0);
  });

  it.each([false, true])("マウスのxに全レーンを貫く縦線と時刻・値を描く（dark=%s）", dark => {
    const { ctx, calls, paints } = fake();
    const lower = { ...lane("a"), top: 140 };
    // レーン間の隙間に置き、標本のx（150）と異なる位置で確認する。
    drawLive(ctx, 600, 280, 2, states(), [lane("a"), lower], 5, 5, { ...style, dark }, "off", { x: 200, y: 125 });
    expect(calls).toContain("moveTo(200,10)");
    expect(calls).toContain("lineTo(200,240)");
    expect(paints.filter(p => p.text === "0" && p.font.startsWith("11px"))).toHaveLength(2);
    expect(paints.find(p => p.text === "0 ms")).toMatchObject({ y: 251.5, color: style.axisColor });
    const label = paints.find(p => p.text === "0" && p.font.startsWith("11px"))!;
    expect(label).toMatchObject({ x: 208, color: dark ? "#f00" : getDarkerColor("#f00") });
    expect(calls.some(c => c.startsWith("fillRect(204,"))).toBe(true);
  });
  it("offでは縦線と時刻だけを描く", () => {
    const { ctx, paints } = fake();
    const result = drawLive(ctx, 600, 200, 1, states(), [lane("a")], 5, 5, style, "off", { x: 200, y: 50 }, "off");
    expect(result.cursor).toEqual({ index: 0, timeMs: 0 });
    expect(paints.filter(p => p.font.startsWith("11px")).map(p => p.text)).toEqual(["0 ms"]);
  });
  it.each([{ x: 149, y: 50 }, { x: 581, y: 50 }, { x: 200, y: 9 }, { x: 200, y: 111 }])(
    "波形領域外%sではホバーの線も文字も描かない", hover => {
      const baseline = fake(), actual = fake();
      expect(drawLive(baseline.ctx, 600, 200, 1, states(), [lane("a")], 5, 5, style).cursor).toBeNull();
      expect(drawLive(actual.ctx, 600, 200, 1, states(), [lane("a")], 5, 5, style, "off", hover).cursor).toBeNull();
      expect(actual.calls).toEqual(baseline.calls);
    });
  it("窓が空ならホバーを描かず、標本のない右側でも最後の値を保つ", () => {
    const empty = fake();
    drawLive(empty.ctx, 600, 200, 1, new LiveRecord(), [lane("a")], 5, 5, style, "off", { x: 400, y: 50 });
    expect(empty.paints.some(p => p.font.startsWith("11px"))).toBe(false);
    const { ctx, paints } = fake();
    expect(drawLive(ctx, 600, 200, 1, states([0, 1]), [lane("a")], 5, 5, style, "off", { x: 580, y: 50 }).cursor)
      .toEqual({ index: 1, timeMs: 5 });
    expect(paints.filter(p => p.font.startsWith("11px")).map(p => p.text)).toEqual(["1", "5 ms"]);
  });
  it("重なるラベルをレーン内でずらし、右端では縦線の左に置く", () => {
    const { ctx, paints } = fake();
    const l: LiveCanvasLane = { ...lane("a"), series: [lane("a").series[0], { ...lane("a").series[0], sig: "b" }] };
    const r = new LiveRecord(); r.append(0, ["a", "b"], [[1, 1], [1, 1]]);
    drawLive(ctx, 600, 200, 1, r, [l], 2, 5, style, "off", { x: 579, y: 50 });
    const labels = paints.filter(p => p.font.startsWith("11px") && p.text === "1");
    expect(labels).toHaveLength(2);
    expect(Math.abs(labels[0].y - labels[1].y)).toBeGreaterThanOrEqual(15);
    expect(labels.every(p => p.y >= 17.5 && p.y <= 102.5 && p.x + 6 <= 575)).toBe(true);
  });
  it("非同期の各系列の縦軸でホバーのyを変換する", () => {
    const { ctx, paints } = fake();
    const l: LiveCanvasLane = { ...lane("a"), syncRange: false, series: [
      { ...lane("a").series[0], yMin: 0, yMax: 10 },
      { ...lane("b").series[0], yMin: 100, yMax: 200 },
    ] };
    const r = new LiveRecord(); r.append(0, ["a", "b"], [[2, 180], [2, 180]]);
    drawLive(ctx, 600, 200, 1, r, [l], 2, 1, style, "off", { x: 200, y: 50 });
    const labels = paints.filter(p => p.font.startsWith("11px") && !p.text.endsWith("ms"));
    expect(labels.find(p => p.text === "2")?.y).toBeCloseTo(90);
    expect(labels.find(p => p.text === "180")?.y).toBeCloseTo(30);
  });

  it("記録が空でも落ちない", () => {
    const { ctx } = fake();
    expect(drawLive(ctx, 600, 200, 1, new LiveRecord(), [lane("a")], 100, 5, style)).toEqual({ points: 0, xMin: 0, xMax: 495, maxTickCharacters: 0, maxRightTickCharacters: 0, cursor: null });
  });
});
