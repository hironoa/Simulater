import { createElement, isValidElement, type ReactElement, type ReactNode } from "react";
import { renderToStaticMarkup } from "react-dom/server";
import { afterEach, describe, expect, it, vi } from "vitest";
import { liveController } from "../../live/controller";
import { initialLiveState, useLiveStore } from "../../live/liveStore";
import { useWaveformStore } from "../../store/useWaveformStore";
import type { InputItem } from "../../live/persist";
import { InputPanel, SliderRow } from "./InputPanel";

// DOM を使わない表示テストに加え、操作テストでは再描画をまたぐフックの値を保持する。
let hooks: { values: unknown[]; index: number } | undefined;
vi.mock("react", async importOriginal => {
  const react = await importOriginal<typeof import("react")>();
  return {
    ...react,
    useState: (initial: unknown) => {
      if (!hooks) return react.useState(initial);
      const { values, index } = hooks;
      hooks.index++;
      if (index === values.length) values.push(initial);
      return [values[index], (value: unknown) => { values[index] = value; }];
    },
    useRef: (initial: unknown) => {
      if (!hooks) return react.useRef(initial);
      const { values, index } = hooks;
      hooks.index++;
      if (index === values.length) values.push({ current: initial });
      return values[index];
    },
    useEffect: (...args: Parameters<typeof react.useEffect>) => { if (!hooks) react.useEffect(...args); },
  };
});

const initial = useLiveStore.getInitialState();
const original = { ...initial };
const wave = useWaveformStore.getInitialState();
const originalWave = { ...wave };
afterEach(() => { Object.assign(initial, original); Object.assign(wave, originalWave); vi.restoreAllMocks(); });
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
  it("スライダの設定値・単位・両端を表示し、範囲と刻みの入力欄は閉じている", () => {
    Object.assign(wave, { unitMapping: { temperature: "℃" } });
    const html = render(item({ widget: "slider", value: 12.5 }), 7);
    expect(html).toMatch(/aria-label="temperature の設定値" value="12\.5"/);
    expect(html).toContain(">℃</span>");
    expect(html).toContain('title="最小">0</span>');
    expect(html).toContain('title="最大">100</span>');
    expect(html).toContain('title="最小・最大・刻みを変える" aria-expanded="false"');
    expect(html).not.toContain('type="number"');
  });
  it("反映待ちの生の値は title に残し、スライダだけバッジ本文の値を省く", () => {
    const input = item({ widget: "slider" });
    expect(render(input, 7, "12")).toContain('生の値: 12">反映待ち</span>');
    expect(render(item(), 7, "12")).toContain('生の値: 12">反映待ち 12</span>');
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

function findElement<Props>(node: ReactNode, label: string): ReactElement<Props> | undefined {
  if (!isValidElement<Props & { "aria-label"?: string; children?: ReactNode }>(node)) return;
  if (node.props["aria-label"] === `temperature の${label}`) return node;
  for (const child of [node.props.children].flat(Infinity)) {
    const found = findElement<Props>(child, label);
    if (found) return found;
  }
}

function sliderRow(range: Partial<Pick<InputItem, "min" | "max" | "step">> = {}, initialValue = 7) {
  const values: unknown[] = [];
  const writeSlider = vi.fn();
  let slider = initialValue;
  return {
    writeSlider,
    received: (value: number) => { slider = value; },
    field<Props>(label: string) {
      hooks = { values, index: 0 };
      try {
        const node = SliderRow({ item: item({ widget: "slider", step: 5, ...range }), slider, writeSlider });
        return findElement<Props>(node, label)?.props;
      } finally {
        hooks = undefined;
      }
    },
  };
}

type Change = { onChange: (e: { target: { value: string } }) => void };
type ValueField = Change & {
  value: string;
  onFocus: () => void;
  onBlur: () => void;
  onKeyDown: (e: { key: string; shiftKey?: boolean; nativeEvent: { isComposing: boolean }; preventDefault: () => void; currentTarget: { blur: () => void } }) => void;
};

function keyEvent(key: string, shiftKey = false, isComposing = false) {
  return { key, shiftKey, nativeEvent: { isComposing }, preventDefault: vi.fn(), currentTarget: { blur: vi.fn() } };
}

describe("スライダの操作", () => {
  it("↑↓ はフォーカスを保って続けて書き込み、Shift で刻みを 10 倍にする", () => {
    const row = sliderRow();
    const field = () => row.field<ValueField>("設定値")!;
    field().onFocus();
    const up = keyEvent("ArrowUp");
    field().onKeyDown(up);
    expect(up.preventDefault).toHaveBeenCalledOnce();
    expect(up.currentTarget.blur).not.toHaveBeenCalled();
    expect(field().value).toBe("12");
    row.received(12);
    field().onKeyDown(up);
    expect(field().value).toBe("17");
    row.received(17);
    field().onKeyDown(keyEvent("ArrowDown"));
    expect(field().value).toBe("12");
    row.received(12);
    field().onKeyDown(keyEvent("ArrowUp", true));
    expect(field().value).toBe("62");
    row.received(62);
    field().onKeyDown(keyEvent("Enter"));
    field().onBlur();
    expect(row.writeSlider.mock.calls).toEqual([[12], [17], [12], [62]]);
  });
  it.each([["ArrowUp", 98, 100], ["ArrowDown", 2, 0]])(
    "%s は範囲の端の %i から %i に丸め、端では再送しない", (key, start, limit) => {
      const row = sliderRow({}, start);
      const field = () => row.field<ValueField>("設定値")!;
      field().onFocus();
      field().onKeyDown(keyEvent(key));
      expect(field().value).toBe(String(limit));
      row.received(limit);
      field().onKeyDown(keyEvent(key));
      expect(row.writeSlider).toHaveBeenCalledExactlyOnceWith(limit);
    },
  );
  it.each([["0.2", 0.3], ["0.25", 0.35], ["", 0.8], ["abc", 0.8]])(
    "刻み 0.1 で編集中の %j から %s を書き込む", (draft, value) => {
      const row = sliderRow({ step: 0.1 }, 0.7);
      const field = () => row.field<ValueField>("設定値")!;
      field().onFocus();
      field().onChange({ target: { value: draft } });
      field().onKeyDown(keyEvent("ArrowUp"));
      expect(field().value).toBe(String(value));
      expect(row.writeSlider).toHaveBeenCalledExactlyOnceWith(value);
      field().onBlur();
      expect(row.writeSlider).toHaveBeenCalledTimes(1);
    },
  );
  it("IME の変換中は ↑↓ を処理しない", () => {
    const row = sliderRow();
    const field = () => row.field<ValueField>("設定値")!;
    field().onFocus();
    const up = keyEvent("ArrowUp", false, true);
    field().onKeyDown(up);
    expect(up.preventDefault).not.toHaveBeenCalled();
    expect(field().value).toBe("7");
    expect(row.writeSlider).not.toHaveBeenCalled();
  });
  it.each([["12.3", 12.3], ["-2", 0], ["200", 100], ["abc", undefined], [" ", undefined], ["7", undefined]])(
    "設定値 %j を Enter で確定する", (text, written) => {
      const row = sliderRow();
      const field = () => row.field<ValueField>("設定値")!;
      field().onFocus();
      field().onChange({ target: { value: text } });
      field().onKeyDown({ key: "Enter", nativeEvent: { isComposing: false }, preventDefault: vi.fn(), currentTarget: { blur: vi.fn() } });
      expect(row.writeSlider.mock.calls).toEqual(written === undefined ? [] : [[written]]);
      expect(field().value).toBe(String(written ?? 7));
      field().onBlur();
      expect(row.writeSlider).toHaveBeenCalledTimes(written === undefined ? 0 : 1);
    },
  );
  it("設定値はフォーカス中だけ追従を止め、欄を離れたときの編集を送る", () => {
    const row = sliderRow();
    const field = () => row.field<ValueField>("設定値")!;
    row.received(8);
    expect(field().value).toBe("8");
    field().onFocus();
    row.received(9);
    expect(field().value).toBe("8");
    field().onBlur();
    expect(row.writeSlider).not.toHaveBeenCalled();
    expect(field().value).toBe("9");
    field().onFocus();
    field().onChange({ target: { value: "10" } });
    row.received(11);
    expect(field().value).toBe("10");
    field().onBlur();
    expect(row.writeSlider).toHaveBeenCalledExactlyOnceWith(10);
  });
  it("Escape で入力を捨て、現在の設定値に戻す", () => {
    const row = sliderRow();
    const field = () => row.field<ValueField>("設定値")!;
    field().onFocus();
    field().onChange({ target: { value: "10" } });
    const blur = vi.fn(() => field().onBlur());
    field().onKeyDown({ key: "Escape", nativeEvent: { isComposing: false }, preventDefault: vi.fn(), currentTarget: { blur } });
    expect(blur).toHaveBeenCalledOnce();
    expect(field().value).toBe("7");
    expect(row.writeSlider).not.toHaveBeenCalled();
  });
  it("⚙ で範囲と刻みを表示し、正の刻みだけを更新する", () => {
    const updateInput = vi.spyOn(liveController(), "updateInput").mockImplementation(() => {});
    const row = sliderRow();
    const settings = () => row.field<{ "aria-expanded": boolean; onClick: () => void }>("範囲と刻み")!;
    settings().onClick();
    expect(settings()["aria-expanded"]).toBe(true);
    row.field<Change>("最小")!.onChange({ target: { value: "-5" } });
    row.field<Change>("最大")!.onChange({ target: { value: "120" } });
    row.field<Change>("刻み")!.onChange({ target: { value: "0" } });
    row.field<Change>("刻み")!.onChange({ target: { value: "2" } });
    expect(updateInput.mock.calls).toEqual([
      ["temperature", { min: -5 }], ["temperature", { max: 120 }], ["temperature", { step: 2 }],
    ]);
    settings().onClick();
    expect(settings()["aria-expanded"]).toBe(false);
    expect(row.field("刻み")).toBeUndefined();
  });
});
