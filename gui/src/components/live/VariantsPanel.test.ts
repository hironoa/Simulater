import type { StateCreator } from "zustand";
import { beforeEach, describe, expect, it, vi } from "vitest";
import { isValidElement, type ReactElement, type ReactNode } from "react";
import { VariantsPanel } from "./VariantsPanel";
import { useWaveformStore } from "../../store/useWaveformStore";
import { useVariantsStore } from "../../live/variantsStore";
import { useLiveStore } from "../../live/liveStore";

const { setInit, selectVariant, saveVariants } = vi.hoisted(() => ({
  setInit: vi.fn(), selectVariant: vi.fn(), saveVariants: vi.fn(),
}));
vi.mock("../../live/controller", () => ({ liveController: () => ({
  api: { setInit, saveVariants }, selectVariant,
}) }));
vi.mock("zustand", async importOriginal => {
  const actual = await importOriginal<typeof import("zustand")>();
  return { ...actual, create: (initializer: StateCreator<unknown>) => {
    const store = actual.create(initializer);
    return Object.assign((selector?: (state: unknown) => unknown) => selector ? selector(store.getState()) : store.getState(), store);
  } };
});
vi.mock("react", async importOriginal => ({
  ...await importOriginal<typeof import("react")>(),
  useState: (value: unknown) => [value, vi.fn()],
  useRef: () => ({ current: null }),
}));
function findElement<Props>(node: ReactNode, match: (element: ReactElement<Props>) => boolean): ReactElement<Props> | undefined {
  if (!isValidElement<Props & { children?: ReactNode }>(node)) return;
  if (match(node)) return node;
  for (const child of [node.props.children].flat(Infinity)) {
    const found = findElement(child, match);
    if (found) return found;
  }
}
beforeEach(() => {
  vi.clearAllMocks();
  vi.stubGlobal("window", { prompt: vi.fn(() => "EU2"), confirm: vi.fn(() => true) });
  useLiveStore.setState({ mode: "live" });
  useWaveformStore.setState(useWaveformStore.getInitialState());
  useWaveformStore.getState().parseMappingData("version: 2\nvariants: [EU]\nsignals:\n  X: {lsb: 1, variants: {EU: {lsb: 0.1}}}\n", "yaml", false);
  useWaveformStore.getState().setSelectedVariant("EU");
  useVariantsStore.setState({ ...useVariantsStore.getInitialState(), loaded: true,
    doc: { version: 1, selected: "EU", variants: [{ name: "EU", values: [] }] } });
  setInit.mockResolvedValue({ ok: true });
  selectVariant.mockImplementation(async doc => useVariantsStore.setState({ doc }));
  saveVariants.mockResolvedValue({ ok: true });
});
async function click(label: string) {
  const target = findElement<{ children: ReactNode; onClick: () => void | Promise<void> }>(
    VariantsPanel(), node => node.type === "button" && node.props.children === label,
  );
  expect(target).toBeDefined();
  await target!.props.onClick();
}
describe("仕向パネルの名前変更", () => {
  it("反映成功時に仕向と信号情報の名前・選択を同時に移す", async () => {
    const inputs = [{ name: "X", widget: "slider", min: 0, max: 10, step: 1, hold: false }] as const;
    const watch = [{ name: "Y", plot: false, radix: "hex" }] as const;
    const values = [{ name: "Z", value: "7", mode: "once" }] as const;
    useVariantsStore.setState({ doc: { version: 1, selected: "EU", variants: [
      { name: "EU", inputs: [...inputs], watch: [...watch], values: [...values] },
    ] } });
    await click("名前変更");
    expect(setInit).toHaveBeenCalledExactlyOnceWith(values);
    expect(useVariantsStore.getState().doc).toEqual({ version: 1, selected: "EU2", variants: [
      { name: "EU2", inputs, watch, values },
    ] });
    expect(useWaveformStore.getState().selectedVariant).toBe("EU2");
    expect(useWaveformStore.getState().lsbMapping.X).toBe("0.1");
    expect(useWaveformStore.getState().signalDefs.variants).toEqual({ EU2: { X: { lsb: 0.1 } } });
  });
  it("反映失敗時は両方の旧名を保つ", async () => {
    setInit.mockRejectedValue(new Error("failed"));
    await click("名前変更");
    expect(useVariantsStore.getState().doc.selected).toBe("EU");
    expect(useWaveformStore.getState().selectedVariant).toBe("EU");
    expect(useWaveformStore.getState().signalDefs.variants.EU.X).toEqual({ lsb: 0.1 });
    expect(useVariantsStore.getState().errors[""]).toBe("failed");
  });
  it("信号情報にだけある仕向名への変更では両方の上書きを保つ", async () => {
    useWaveformStore.getState().parseMappingData("version: 2\nvariants: [EU, US]\nsignals:\n  X: {lsb: 1, variants: {EU: {lsb: 0.1}, US: {lsb: 0.2}}}\n", "yaml", false);
    vi.mocked(window.prompt).mockReturnValue("US");
    const beforeDoc = useVariantsStore.getState().doc;
    const beforeDefs = useWaveformStore.getState().signalDefs;
    await click("名前変更");
    expect(setInit).not.toHaveBeenCalled();
    expect(useVariantsStore.getState().doc).toBe(beforeDoc);
    expect(useWaveformStore.getState().selectedVariant).toBe("EU");
    expect(useWaveformStore.getState().signalDefs).toBe(beforeDefs);
    expect(useWaveformStore.getState().signalDefs.variants).toEqual({ EU: { X: { lsb: 0.1 } }, US: { X: { lsb: 0.2 } } });
    expect(useVariantsStore.getState().errors[""]).toBe("「US」という仕向がすでにあるので、その名前にはできません");
  });
  it.each([null, "", "EU"])("取り消し・空名・既存名 %s では変更しない", async name => {
    vi.mocked(window.prompt).mockReturnValue(name);
    const before = useWaveformStore.getState().signalDefs;
    await click("名前変更");
    expect(setInit).not.toHaveBeenCalled();
    expect(useWaveformStore.getState().signalDefs).toBe(before);
    expect(useVariantsStore.getState().errors).toEqual({});
  });
  it("同名の仕向の追加ではエラーを表示する", async () => {
    vi.mocked(window.prompt).mockReturnValue("EU");
    await click("追加");
    expect(setInit).not.toHaveBeenCalled();
    expect(useVariantsStore.getState().errors[""]).toBe("「EU」という仕向がすでにあるので、その名前にはできません");
  });
});

describe("仕向パネルの削除", () => {
  it("仕向ファイルに保存し、信号情報と選択欄からも消す", async () => {
    await click("削除");
    const doc = { version: 1, selected: "", variants: [] };
    expect(useVariantsStore.getState().doc).toEqual(doc);
    expect(saveVariants).toHaveBeenCalledExactlyOnceWith(doc);
    expect(useWaveformStore.getState().signalDefs.variantNames).toEqual([]);
    expect(useWaveformStore.getState().signalDefs.variants).toEqual({});
    expect(findElement<{ children: ReactNode }>(VariantsPanel(), node => node.type === "option" && node.props.children === "EU")).toBeUndefined();
  });
  it.each(["setInit", "selectVariant"])("%s の失敗時は信号情報を消さず、保存しない", async step => {
    const before = useWaveformStore.getState().signalDefs;
    (step === "setInit" ? setInit : selectVariant).mockRejectedValueOnce(new Error("failed"));
    await click("削除");
    expect(useWaveformStore.getState().signalDefs).toBe(before);
    expect(saveVariants).not.toHaveBeenCalled();
    expect(useVariantsStore.getState().errors[""]).toBe("failed");
  });
  it("仕向ファイルの読み込みに失敗していたら保存しない", async () => {
    useVariantsStore.setState({ error: "read failed" });
    await click("削除");
    expect(useVariantsStore.getState().doc.variants).toEqual([]);
    expect(saveVariants).not.toHaveBeenCalled();
  });
});

async function importCsv(name: string, csv: string) {
  const input = findElement<{ type: string; onChange: (event: { target: { files: File[]; value: string } }) => Promise<void> }>(
    VariantsPanel(), node => node.type === "input" && node.props.type === "file",
  );
  await input!.props.onChange({ target: { files: [new File([csv], name)], value: name } });
}

describe("仕向パネルの CSV 取り込み", () => {
  const csv = "#Init,Z,X\n,7,2\n";
  const values = [{ name: "Z", value: "7", mode: "once" }, { name: "X", value: "2", mode: "once" }];
  it("更新を選ぶと、名前と入力・監視の構成を保って値を CSV 順に置き換える", async () => {
    const original = { name: "EU", values: [{ name: "Y", value: "1", mode: "once" }],
      inputs: [{ name: "X", widget: "slider", min: 0, max: 10, step: 1, hold: false }],
      watch: [{ name: "Y", plot: false, radix: "hex" }] } as const;
    useVariantsStore.setState({ doc: { version: 1, selected: "EU", variants: [
      { ...original, values: [...original.values], inputs: [...original.inputs], watch: [...original.watch] },
    ] } });
    await importCsv("new.csv", csv);
    expect(window.confirm).toHaveBeenCalledExactlyOnceWith("選択中の仕向「EU」を、この CSV の内容で更新しますか？\n「キャンセル」を押すと、「new」という仕向として取り込みます。");
    expect(setInit).toHaveBeenCalledExactlyOnceWith(values);
    expect(selectVariant).not.toHaveBeenCalled();
    expect(useVariantsStore.getState().doc).toEqual({ version: 1, selected: "EU", variants: [{ ...original, values }] });
  });
  it("更新をキャンセルすると CSV ファイル名の仕向を追加する", async () => {
    vi.mocked(window.confirm).mockReturnValueOnce(false);
    await importCsv("new.csv", csv);
    expect(useVariantsStore.getState().doc).toEqual({ version: 1, selected: "new", variants: [
      { name: "EU", values: [] }, { name: "new", values },
    ] });
  });
  it("更新をキャンセルした先に同名の仕向があれば上書きを確認する", async () => {
    const doc = { version: 1 as const, selected: "EU", variants: [{ name: "EU", values: [] }, { name: "US", values: [] }] };
    useVariantsStore.setState({ doc });
    vi.mocked(window.confirm).mockReturnValueOnce(false).mockReturnValueOnce(false);
    await importCsv("US.csv", csv);
    expect(window.confirm).toHaveBeenNthCalledWith(2, "US を上書きしますか？");
    expect(useVariantsStore.getState().doc).toBe(doc);
    expect(setInit).not.toHaveBeenCalled();
  });
  it("選択中と同名の CSV では従来の上書き確認だけを出す", async () => {
    await importCsv("EU.csv", csv);
    expect(window.confirm).toHaveBeenCalledExactlyOnceWith("EU を上書きしますか？");
    expect(setInit).toHaveBeenCalledExactlyOnceWith(values);
  });
  it("初期値がない CSV では取り込み先を確認する前にエラーを表示する", async () => {
    await importCsv("new.csv", "X,Z\n1,2\n");
    expect(window.confirm).not.toHaveBeenCalled();
    expect(useVariantsStore.getState().errors[""]).toBe("#Init の初期値が見つかりません");
  });
});
