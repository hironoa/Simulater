import { createElement } from "react";
import { renderToStaticMarkup } from "react-dom/server";
import { afterEach, describe, expect, it } from "vitest";
import { initialLiveState, useLiveStore } from "../../live/liveStore";
import { useWaveformStore } from "../../store/useWaveformStore";
import type { InputItem } from "../../live/persist";
import { InputPanel } from "./InputPanel";

const initial = useLiveStore.getInitialState();
const original = { ...initial };
const wave = useWaveformStore.getInitialState();
const originalWave = { ...wave };
afterEach(() => { Object.assign(initial, original); Object.assign(wave, originalWave); });
const item = (patch: Partial<InputItem> = {}): InputItem => ({ name: "temperature", widget: "number", min: 0, max: 100, step: 0.1, hold: true, ...patch });
function render(input: InputItem, current = 651, pending: string | undefined = undefined, held: string | undefined = undefined) {
  Object.assign(initial, { inputs: [input], values: { [input.name]: current }, sim: {
    ...initialLiveState.sim, pending: pending === undefined ? [] : [{ name: input.name, value: pending }],
    holds: held === undefined ? [] : [{ name: input.name, value: held }],
  } });
  return renderToStaticMarkup(createElement(InputPanel));
}

describe("入力カードの表示", () => {
  it("完全名の入力カードに系列名で設定した単位を表示する", () => {
    Object.assign(wave, { unitMapping: { s_cnt: "rpm" } });
    expect(render(item({ name: "engine.c/s_cnt" }))).toContain(">rpm</span>");
  });

  it("保存したraw651を物理値25.1で表示し、現在値は物理値と生の値、反映待ちは物理値で出す", () => {
    Object.assign(wave, { lsbMapping: { temperature: "0.1" }, offsetMapping: { temperature: "-40" }, unitMapping: { temperature: "℃" } });
    const html = render(item({ value: 651 }), 651, "652", "651");
    expect(html).toContain('value="25.2"'); // 欄は保存値より反映待ちの値を優先する
    expect(html).toContain("現在 25.1 ℃ (651)");
    expect(html).toContain("反映待ち 25.2 ℃"); expect(html).toContain("生の値: 652");
    expect(html).not.toContain("固定値"); expect(html).not.toContain(">物理値<");
    expect(html).toContain("固定中");
    expect(html).toContain('aria-pressed="true" title="物理値で入力します"');
    expect(html).toContain("ドラッグで並べ替え");
  });
  it("生の値で入力するカードは、欄と反映待ちを生の値で出し、現在値は物理値 (生の値) のまま", () => {
    Object.assign(wave, { lsbMapping: { temperature: "0.1" }, offsetMapping: { temperature: "-40" }, unitMapping: { temperature: "℃" } });
    const html = render(item({ value: 651, raw: true, hold: false }), 651, "652");
    expect(html).toContain('value="652"');
    expect(html).toContain("現在 25.1 ℃ (651)");
    expect(html).toContain("反映待ち 652<");
    expect(html).toContain('aria-pressed="true" title="生の値で入力します"');
    expect(html).not.toContain(">℃</span>"); // 欄の横の単位は出さない
    expect(html).toContain("<svg"); expect(html).not.toContain("固定中");
  });
  it("換算のない信号は現在値に括弧を付けず、切り替えを出さない。監視から外れていれば —", () => {
    const html = render(item({ widget: "slider" }), 7);
    expect(html).toContain("現在 7<"); expect(html).not.toContain("入力の単位");
    expect(render(item({ monitor: false }), 7)).toContain("現在 —");
  });
  it("ボタンと状態には現在値の行を出さない", () => {
    expect(render(item({ widget: "button" }), 1)).not.toContain("現在");
    Object.assign(wave, { modeMapping: { temperature: { 0: "停止", 1: "運転" } } });
    expect(render(item({ widget: "state" }), 1)).not.toContain("現在 ");
  });
  it("保存値よりサーバの固定値を欄に出す（別のタブで固定値を変えたあと）", () => {
    Object.assign(wave, { lsbMapping: { temperature: "0.1" }, offsetMapping: { temperature: "-40" } });
    expect(render(item({ value: 651 }), 650, undefined, "652")).toContain('value="25.2"');
  });
  it("まだ書いていない状態のカードは『選んでください』を選び、今の値と同じ状態も選べる", () => {
    Object.assign(wave, { modeMapping: { temperature: { 0: "停止", 1: "運転" } } });
    const html = render(item({ widget: "state", holdPending: true }), 0);
    expect(html).toContain('<option value="" selected="">（選んでください。今は 0: 停止）</option>');
    expect(html).toContain('<option value="0">0: 停止</option>');
  });
  it("まだ書いていない固定には案内を表示する", () => {
    expect(render(item({ holdPending: true }))).toContain("値を入れると固定します");
  });
  it("状態を数値順に並べ、現在の値が一覧になければ値を表示する", () => {
    Object.assign(wave, { modeMapping: { temperature: { 2: "運転", 0: "停止" } } });
    const html = render(item({ widget: "state" }), 7);
    expect(html).toContain("（値 7）");
    expect(html.indexOf("0: 停止")).toBeLessThan(html.indexOf("2: 運転"));
    expect(html).toContain('<option value="state" selected="">状態</option>');
  });
  it("換算のない数値欄は文字列表記を保ち、トグルは換算しない", () => {
    expect(render(item({ value: "0x20000000000001" }))).toContain('value="0x20000000000001"');
    Object.assign(wave, { lsbMapping: { temperature: "0.1" }, offsetMapping: { temperature: "-40" } });
    const html = render(item({ widget: "toggle" }), 1);
    expect(html).not.toContain('>物理値<');
    expect(html).toContain("現在 1（ON）");
    // スイッチの位置は反映待ちに従い、文字はメモリの現在値と反映待ちを出す
    const waiting = render(item({ widget: "toggle" }), 0, "1");
    expect(waiting).toContain('aria-checked="true"');
    expect(waiting).toContain("現在 0（OFF）"); expect(waiting).toContain("反映待ち 1<");
  });
});
