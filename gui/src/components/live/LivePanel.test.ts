import { createElement } from "react";
import { renderToStaticMarkup } from "react-dom/server";
import { afterEach, describe, expect, it } from "vitest";
import { useVariantsStore } from "../../live/variantsStore";
import { LivePanel } from "./LivePanel";

// サーバ描画は初期状態を読むので、初期状態を書き換えて試し、終わったら戻す
const initial = useVariantsStore.getInitialState();
const original = { ...initial };
afterEach(() => { Object.assign(initial, original); });
const doc = (selected: string) => ({ version: 1 as const, selected, variants: [{ name: "EU", values: [] }] });

describe("右パネルの仕向の節", () => {
  it("既定でたたみ、見出しに選んでいる仕向を出す（たたんでも中身はマウントしたまま）", () => {
    Object.assign(initial, { doc: doc("EU"), loaded: true });
    const html = renderToStaticMarkup(createElement(LivePanel));
    expect(html).toContain("仕向: EU");
    expect(html).toContain('aria-label="仕向"'); // VariantsPanel の選択
    expect(html).toMatch(/<div class="p-2" hidden="">/);
    expect(html).not.toContain('role="img"');
  });
  it("仕向を選んでいないとき・仕向ファイルを読めないときは見出しに警告の印を出す", () => {
    Object.assign(initial, { doc: doc(""), loaded: true });
    let html = renderToStaticMarkup(createElement(LivePanel));
    expect(html).toContain("仕向: 選択なし");
    expect(html).toContain('title="仕向が選ばれていません（初期化の値を書きません）"');
    Object.assign(initial, { doc: doc(""), loaded: true, error: "読めません" });
    html = renderToStaticMarkup(createElement(LivePanel));
    expect(html).toContain('title="読めません（自動保存しません）"');
  });
  it("初期化の値の反映や自動保存に失敗したとき（errors）も見出しに警告の印を出す", () => {
    Object.assign(initial, { doc: doc("EU"), loaded: true, errors: { "": "反映できませんでした", g_mode: "書けない値です", empty: "" } });
    const html = renderToStaticMarkup(createElement(LivePanel));
    expect(html).toContain('title="反映できませんでした\ng_mode: 書けない値です"');
  });
});
