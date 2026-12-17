import { displaySignalName } from "../../utils/displaySignalName";
import React, { useEffect, useMemo, useRef, useState } from "react";
import { useShallow } from "zustand/react/shallow";
import { X, Lock, Unlock, GripVertical, Settings } from "lucide-react";
import { useLiveStore } from "../../live/liveStore";
import { liveController } from "../../live/controller";
import { createMomentaryButton } from "../../live/momentaryButton";
import type { InputItem, InputWidget } from "../../live/persist";
import { SymbolSearch } from "./SymbolSearch";
import { formatValue, ROUNDED_MARK, ROUNDED_TITLE } from "../../live/format";
import {
  physicalInputText, buttonRestoreValue, cellNumber, convertSliderRange, holdInputValue, inputValue, mayBeRounded, numberInputValue,
  stepNumberText, type InputValue,
} from "../../live/inputValue";
import { cn, getConversion } from "../../utils/helpers";
import { mappingToRows } from "../../utils/stateNames";
import { useWaveformStore } from "../../store/useWaveformStore";
import { DndContext, closestCenter, PointerSensor, KeyboardSensor, useSensor, useSensors } from "@dnd-kit/core";
import { SortableContext, useSortable, verticalListSortingStrategy, sortableKeyboardCoordinates } from "@dnd-kit/sortable";
import { CSS } from "@dnd-kit/utilities";

const WIDGETS: { value: InputWidget; label: string }[] = [
  { value: "number", label: "数値" },
  { value: "slider", label: "スライダ" },
  { value: "toggle", label: "トグル" },
  { value: "button", label: "ボタン" },
];

const field = "px-1.5 py-0.5 text-xs rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-900";

// 元の値と刻みの小数桁をそろえて整数で計算し、十進小数の加減算で端数を残さない。
function sliderStepValue(base: number, step: number, count: number): number {
  const decimal = (value: number) => {
    const [mantissa, exponent = "0"] = String(value).split("e");
    const [whole, fraction = ""] = mantissa.split(".");
    return { digits: BigInt(whole + fraction), places: fraction.length - Number(exponent) };
  };
  const from = decimal(base), increment = decimal(step);
  const places = Math.max(from.places, increment.places);
  const baseDigits = from.digits * (10n ** BigInt(places - from.places));
  const stepDigits = increment.digits * (10n ** BigInt(places - increment.places));
  return Number(`${baseDigits + stepDigits * BigInt(count)}e${-places}`);
}

export function SliderRow({ item, slider, unit, writeSlider }: {
  item: InputItem; slider: number; unit?: string; writeSlider: (value: number) => void;
}) {
  const live = liveController();
  const [draft, setDraft] = useState<string | null>(null);
  // Escape で blur する前に編集を取り消す。変更せずにフォーカスを外した場合も書き込まない
  const edited = useRef(false);
  const [open, setOpen] = useState(false);
  const settingsRef = useRef<HTMLDivElement>(null);
  const buttonRef = useRef<HTMLButtonElement>(null);
  const popupRef = useRef<HTMLDivElement>(null);
  useEffect(() => {
    if (!open) return;
    popupRef.current?.scrollIntoView({ block: "nearest", inline: "nearest" });
    const outside = (e: PointerEvent) => {
      if (e.target instanceof Node && !settingsRef.current?.contains(e.target)) setOpen(false);
    };
    const escape = (e: KeyboardEvent) => {
      if (e.key !== "Escape") return;
      if (popupRef.current?.contains(document.activeElement)) buttonRef.current?.focus();
      setOpen(false);
    };
    document.addEventListener("pointerdown", outside);
    document.addEventListener("keydown", escape);
    return () => {
      document.removeEventListener("pointerdown", outside);
      document.removeEventListener("keydown", escape);
    };
  }, [open]);

  const clamp = (value: number) => Math.min(item.max, Math.max(item.min, value));
  const editedValue = () => {
    const text = edited.current ? draft?.trim() : undefined;
    const value = text ? Number(text) : NaN;
    return Number.isFinite(value) ? value : null;
  };
  const commit = (keepFocus: boolean) => {
    const input = editedValue();
    const value = input === null ? null : clamp(input);
    edited.current = false;
    setDraft(keepFocus ? String(value ?? slider) : null);
    if (value !== null && value !== slider) writeSlider(value);
  };
  const rangeLabel = "max-w-14 truncate text-[11px] font-mono text-gray-500 dark:text-gray-400";
  return (
    <div className="relative flex min-w-0 items-center gap-1">
      <input className={cn(field, "w-16 shrink-0 text-right font-mono")} inputMode="decimal"
        aria-label={`${item.name} の設定値`} value={draft ?? String(slider)}
        onFocus={() => setDraft(String(slider))}
        onChange={e => { edited.current = true; setDraft(e.target.value); }}
        onBlur={() => commit(false)}
        onKeyDown={e => {
          if (e.nativeEvent.isComposing) return;
          if (e.key === "ArrowUp" || e.key === "ArrowDown") {
            e.preventDefault();
            const base = editedValue() ?? slider;
            if (!Number.isFinite(base)) return;
            const count = (e.key === "ArrowUp" ? 1 : -1) * (e.shiftKey ? 10 : 1);
            const value = clamp(sliderStepValue(base, item.step, count));
            edited.current = false;
            setDraft(String(value));
            if (value !== slider) writeSlider(value);
            return;
          }
          if (e.key === "Enter") { e.preventDefault(); commit(true); }
          if (e.key === "Escape") {
            e.preventDefault();
            edited.current = false;
            e.currentTarget.blur();
          }
        }} />
      {unit && <span className="text-xs">{unit}</span>}
      <span className={rangeLabel} title="最小">{item.min}</span>
      <input type="range" className="min-w-0 flex-1" min={item.min} max={item.max} step={item.step} value={slider}
        onChange={e => writeSlider(Number(e.target.value))} />
      <span className={rangeLabel} title="最大">{item.max}</span>
      <div ref={settingsRef} className="shrink-0">
        <button type="button" ref={buttonRef} className="flex items-center text-gray-500 hover:text-blue-500 dark:text-gray-400"
          aria-label={`${item.name} の範囲と刻み`} title="最小・最大・刻みを変える" aria-expanded={open}
          onClick={() => setOpen(!open)}><Settings size={13} /></button>
        {open && (
          <div ref={popupRef} className="absolute right-0 top-full z-20 mt-1 flex max-w-full gap-1 rounded border border-gray-300 bg-white p-1.5 shadow dark:border-slate-600 dark:bg-slate-800">
            <label className="flex min-w-0 flex-col text-[11px]">最小
              <input type="number" className={cn(field, "w-16 max-w-full")} value={item.min} title="最小" aria-label={`${item.name} の最小`}
                onChange={e => live.updateInput(item.name, { min: Number(e.target.value) })} />
            </label>
            <label className="flex min-w-0 flex-col text-[11px]">最大
              <input type="number" className={cn(field, "w-16 max-w-full")} value={item.max} title="最大" aria-label={`${item.name} の最大`}
                onChange={e => live.updateInput(item.name, { max: Number(e.target.value) })} />
            </label>
            <label className="flex min-w-0 flex-col text-[11px]">刻み
              <input type="number" className={cn(field, "w-16 max-w-full")} value={item.step} title="刻み" min={0} aria-label={`${item.name} の刻み`}
                onChange={e => { const v = Number(e.target.value); if (v > 0) live.updateInput(item.name, { step: v }); }} />
            </label>
          </div>
        )}
      </div>
    </div>
  );
}

interface InputCardProps {
  item: InputItem;
  names: readonly string[];
  /** メモリの現在値 */
  current: number | null | undefined;
  /** 反映待ちの値（書いたセルの文字列）。無ければ undefined */
  pending: string | undefined;
  /** 固定の値（届いたまま文字列にしたもの）。固定していなければ undefined */
  held: string | undefined;
  /** 入力の元にする値（反映待ち → 固定の値 → 現在値） */
  base: InputValue;
  key?: React.Key;
}

function InputCard({ item, names, current, pending, held, base }: InputCardProps) {
  const live = liveController();
  const { revision, series } = useLiveStore(useShallow(s => ({
    revision: s.layoutRevision, series: live.seriesName(item.name, s),
  })));
  const { attributes, listeners, setNodeRef, setActivatorNodeRef, transform, transition } = useSortable({ id: item.name });
  const { lsb, offset, unit, mapping } = useWaveformStore(useShallow(s => ({
    ...getConversion(series, s.lsbMapping, s.offsetMapping), unit: s.unitMapping[series], mapping: s.modeMapping[series],
  })));
  // 換算のある信号（数値・スライダで lsb・offset が既定でない）。現在値はいつも「物理値 (生の値)」で出し、物理 | 生 の切り替えを出す
  const converted = (item.widget === "number" || item.widget === "slider") && (lsb !== 1 || offset !== 0);
  // 物理値で入力中（換算があり、生の値での入力に切り替えていない）。欄・スライダの値と書き込みの経路はこれに従う
  const physical = converted && !item.raw;
  const display = (value: number | string | null | undefined) => physical ? physicalInputText(value, { lsb, offset }) : value == null ? "—" : String(value);
  const states = useMemo(() => mappingToRows(mapping), [mapping]);
  // 数値入力は書いた文字列のまま持つ（Number に通すと 2^53 を超える整数が丸まる）
  // 初めの表示も、サーバの反映待ち・固定の値があれば保存した値より優先する
  const [text, setText] = useState(() => { const v = pending ?? held ?? item.value; return v !== undefined ? display(v) : ""; });
  // スライダの最小・最大は表示の単位（物理値なら物理値）なので、item.min は換算しない
  const [slider, setSlider] = useState(() => {
    const raw = item.value ?? base.value;
    return (raw == null ? null : cellNumber(display(raw))) ?? item.min;
  });
  const [pressed, setPressed] = useState(false);
  // 書き込みの応答が返ったときに、送ったあとで欄が編集されたかを見るため、最新の値を持っておく
  const latest = useRef({ text, slider });
  latest.current = { text, slider };
  const textRef = useRef<HTMLInputElement>(null);
  // スライダは、利用者が最後に設定した値（反映待ち・固定）に合わせる。まだ操作していなければ現在値にも合わせる。
  // 書き込みはステップまでメモリに反映されないので、現在値だけを見ると書いた直後に古い値へ戻って見える
  const touched = useRef(item.value !== undefined);
  const lastSlide = useRef(0);
  useEffect(() => {
    if (base.value === null) return;
    if (base.source === "current" && touched.current) return;
    if (performance.now() - lastSlide.current < 500) return; // ドラッグ中は届いた値で戻さない
    setSlider(physical ? Number(physicalInputText(base.value, { lsb, offset })) : base.value);
  }, [base.value, base.source, physical, lsb, offset]);
  // 数値入力も、ほかから設定された反映待ち・固定の値に合わせる（入力中は触らない）。数値に直さず書いた表記のまま出す
  const shown = pending ?? held;
  useEffect(() => {
    if (shown === undefined) return;
    if (textRef.current && document.activeElement === textRef.current) return;
    setText(physical ? physicalInputText(shown, { lsb, offset }) : shown);
  }, [shown, physical, lsb, offset]);
  // 換算やウィジェット、入力の向き（物理値 / 生の値）が変わったら生の値から表示し直す。サーバの反映待ち・固定の値があれば、保存した値より優先する
  // （別のタブで固定値を変えたあとに開き直したとき、古い保存値で欄を戻さないため）。
  // 元にする値が無ければ欄を空にする（単位が変わった欄に、前の単位で書いた数字を残さない）
  useEffect(() => {
    const source = shown ?? item.value;
    if (source === undefined) { setText(""); return; }
    const shownValue = physical ? physicalInputText(source, { lsb, offset }) : String(source);
    setText(shownValue);
    const n = cellNumber(shownValue);
    if (n !== null) setSlider(n);
  }, [physical, lsb, offset]);
  const lastSent = useRef(0);
  const trailing = useRef<ReturnType<typeof setTimeout> | null>(null);
  useEffect(() => () => { if (trailing.current) clearTimeout(trailing.current); }, []);

  // 書式の検証はサーバに任せ、400 ならそのメッセージを出す（'文字列' や 1|2|3 も書ける）。空欄は送らない
  const writeDisplay = async (value: string | number, hold?: boolean) => {
    if (revision !== useLiveStore.getState().layoutRevision) return;
    if (!physical) { await live.write(item.name, value, hold); return; }
    // 応答を待つ間に利用者が欄やスライダを動かしていたら、その値を古い書き込みで上書きしない
    // スライダから送ったときは今回の値そのものと比べる（setSlider がまだ描画に反映されていないことがある）
    const sentText = latest.current.text, sentSlider = typeof value === "number" ? value : latest.current.slider;
    const raw = await live.writePhysical(item.name, value, hold);
    if (raw !== null) {
      const shownValue = physicalInputText(raw, { lsb, offset });
      if (latest.current.text === sentText) setText(shownValue);
      if (latest.current.slider === sentSlider) setSlider(Number(shownValue));
    }
  };
  const writeNumber = () => {
    const v = numberInputValue(text);
    if (v === null) return;
    void writeDisplay(v);
  };

  // スライダはドラッグ中に書き込みが詰まらないよう 50ms に 1 回まで送り、最後の値は必ず送る
  const writeSlider = (v: number) => {
    touched.current = true;
    lastSlide.current = performance.now();
    setSlider(v);
    latest.current.slider = v; // 描画を待たずに、今回送るスライダの値を応答の比較に使う
    const now = performance.now();
    if (trailing.current) clearTimeout(trailing.current);
    if (now - lastSent.current >= 50) {
      lastSent.current = now;
      void writeDisplay(v);
    } else {
      trailing.current = setTimeout(() => { lastSent.current = performance.now(); void writeDisplay(v); }, 50);
    }
  };

  // 物理値と生の値の入力を切り替える。スライダの最小・最大・刻みは表示の単位で持つので、換算し直して一緒に保存する。
  // 欄とスライダの値は、上の「換算やウィジェットが変わったら」の effect が生の値から表示し直す
  const switchRaw = (raw: boolean) => {
    if (raw === !!item.raw) return;
    live.updateInput(item.name, { raw: raw || undefined, ...convertSliderRange(item, { lsb, offset }, raw) });
  };
  // ↑↓ で欄の値を増減する（Shift で 10 倍）。押し間違いで値が入らないよう、書き込みは Enter か「書込」のまま
  const stepText = (e: React.KeyboardEvent<HTMLInputElement>) => {
    if (e.key !== "ArrowUp" && e.key !== "ArrowDown") return;
    e.preventDefault();
    const next = stepNumberText(text, (e.key === "ArrowUp" ? 1 : -1) * (e.shiftKey ? 10 : 1), physical ? Math.abs(lsb) : undefined);
    if (next !== null) setText(next);
  };

  const button = useMemo(() => createMomentaryButton({
    restoreValue: () => buttonRestoreValue(live.inputBaseValue(item.name)),
    write: () => {
      const { needReset, func } = useLiveStore.getState().sim;
      return needReset || !func || revision !== useLiveStore.getState().layoutRevision ? Promise.resolve(false) : live.write(item.name, 1, true, true);
    },
    release: (restore) => live.releaseButton(item.name, restore, revision),
    minimumMs: () => {
      const { periodMs, speed } = useLiveStore.getState().sim;
      return Math.max(100, speed > 0 ? (3 * periodMs) / speed : 0);
    },
    changed: setPressed,
  }), [live, item.name, revision]);
  useEffect(() => {
    const cancel = () => { void button.cancel(); };
    const unsubscribe = useLiveStore.subscribe((s, previous) => {
      if (s.sim.needReset || !s.sim.func || s.sim.func !== previous.sim.func) cancel();
    });
    window.addEventListener("blur", cancel);
    window.addEventListener("pagehide", cancel);
    return () => {
      unsubscribe();
      window.removeEventListener("blur", cancel);
      window.removeEventListener("pagehide", cancel);
      cancel();
    };
  }, [button, item.widget]);

  // トグルは反映待ち → 固定 → 現在値 を元に反転する（停止中に続けて押しても、書いた値を元に反転する）
  const on = (base.value ?? 0) !== 0;
  const unmonitored = item.monitor === false;
  const unmonitoredTitle = unmonitored ? "今の対象関数では解決できないため監視から外れています。書き込めると監視に戻ります" : undefined;
  // 現在値。換算のある信号は、入力の切り替えによらず「物理値 単位 (生の値)」で出す。丸めの印は生の値に付ける
  const known = !unmonitored && current != null;
  const rounded = known && mayBeRounded(current) && <span title={ROUNDED_TITLE}>{ROUNDED_MARK}</span>;
  const currentShown = !known ? "現在 —"
    : converted ? <>{`現在 ${physicalInputText(current, { lsb, offset })}${unit ? ` ${unit}` : ""} (${formatValue(current, "dec")}`}{rounded})</>
      : <>{`現在 ${formatValue(current, "dec")}`}{rounded}</>;
  // スライダは設定値の欄に値を出す。ほかのバッジの値は入力欄と同じ単位で表示する
  const pendingBadge = pending !== undefined && (
    <span className="font-mono text-[11px] px-1 rounded bg-sky-100 text-sky-800 dark:bg-sky-900/50 dark:text-sky-200 truncate max-w-[9rem] shrink-0"
      title={`次のステップの開始時にメモリへ書き込みます。生の値: ${pending}`}>
      {item.widget === "slider" ? "反映待ち" : `反映待ち ${display(pending)}${physical && unit ? ` ${unit}` : ""}`}
    </span>
  );

  return (
    <div ref={setNodeRef} style={{ transform: CSS.Transform.toString(transform), transition }} className="rounded border border-gray-200 dark:border-slate-700 p-1.5 flex flex-col gap-1 bg-white dark:bg-slate-800">
      <div className="flex items-center gap-1">
        <button ref={setActivatorNodeRef} {...attributes} {...listeners} className="cursor-grab touch-none text-gray-400" title="ドラッグで並べ替え" aria-label={`${item.name} を並べ替え`}><GripVertical size={14} /></button>
        <span className="font-mono text-xs font-bold truncate flex-1" title={item.name}>{displaySignalName(item.name, names)}</span>
        <select className={cn(field, "text-[11px]")} value={item.widget} onChange={(e) => live.updateInput(item.name, { widget: e.target.value as InputWidget })}>
          {[...WIDGETS, ...(states.length || item.widget === "state" ? [{ value: "state" as const, label: "状態" }] : [])].map((w) => <option key={w.value} value={w.value}>{w.label}</option>)}
        </select>
        <button
          className={cn("flex items-center gap-0.5 text-[11px] px-1 py-0.5 rounded border",
            item.hold ? "bg-amber-100 border-amber-400 text-amber-800 dark:bg-amber-900/50 dark:text-amber-200 dark:border-amber-600"
              : "border-gray-300 dark:border-slate-600 text-gray-500 dark:text-gray-400")}
          title={item.hold ? "固定中（毎周期書き込み続けます）。押すと解除" : "固定する（毎周期この値を書き込み続けます）"}
          onClick={() => {
            // 送る値は丸めない（数値入力は欄の文字列のまま、元にする値は届いた表記のまま）
            if (!item.hold && physical && (item.widget === "slider" || text.trim())) {
              void writeDisplay(item.widget === "slider" ? slider : text, true);
            } else {
              void live.setHold(item.name, !item.hold, item.hold ? undefined : holdInputValue(item.widget, text, slider, base));
            }
          }}>
          {item.hold ? <Lock size={11} /> : <Unlock size={11} />}{item.hold ? "固定中" : "固定"}
        </button>
        <button className="text-gray-400 hover:text-red-500" title="入力から外す" onClick={() => live.removeInput(item.name)}><X size={13} /></button>
      </div>

      {item.holdPending && item.hold && held === undefined && <span className="text-[11px] text-amber-700 dark:text-amber-300">値を入れると固定します</span>}
      {(item.widget === "number" || item.widget === "slider") && (
        <div className="flex items-center gap-1 min-w-0">
          <span className="font-mono text-xs text-gray-500 dark:text-gray-400 truncate" title={unmonitoredTitle ?? "現在値"}>
            {currentShown}
          </span>
          {pendingBadge}
          {converted && (
            <div role="group" aria-label="入力の単位" className="ml-auto flex shrink-0 rounded border border-gray-300 dark:border-slate-600 overflow-hidden text-[10px]">
              <button aria-pressed={physical} title="物理値で入力します"
                className={cn("px-1.5", physical ? "bg-blue-500 text-white" : "text-gray-500 dark:text-gray-400")}
                onClick={() => switchRaw(false)}>物理</button>
              <button aria-pressed={!physical} title="生の値で入力します"
                className={cn("px-1.5 border-l border-gray-300 dark:border-slate-600", !physical ? "bg-orange-500 text-white" : "text-gray-500 dark:text-gray-400")}
                onClick={() => switchRaw(true)}>生</button>
            </div>
          )}
        </div>
      )}
      {item.widget === "state" && (() => {
        const cur = base.value ?? cellNumber(item.value);
        // まだ値を書いていない固定のカードは「選んでください」を選んだ状態にする。
        // 今の値と同じ状態を選んでも onChange が起き、その値で固定できるようにするため
        const unwritten = item.holdPending === true && held === undefined;
        const curName = states.find(s => Number(s.value) === cur)?.name;
        return (
          <select className={field} aria-label={`${item.name} の状態`} value={unwritten ? "" : String(cur ?? "")}
            onChange={e => { if (e.target.value !== "") void live.write(item.name, e.target.value); }}>
            {unwritten && <option value="">（選んでください。今は {cur ?? "—"}{curName ? `: ${curName}` : ""}）</option>}
            {!unwritten && !states.some(s => Number(s.value) === cur) && <option value={String(cur ?? "")}>（値 {base.value ?? item.value ?? "—"}）</option>}
            {states.map(s => <option key={s.value} value={s.value}>{s.value}: {s.name}</option>)}
          </select>
        );
      })()}
      {item.widget === "number" && (
        <div className="flex items-center gap-1">
          <input ref={textRef} className={cn(field, "flex-1 font-mono")} value={text} placeholder={physical ? "物理値" : "値（テスト CSV のセルと同じ書式）"}
            title={physical ? "物理値で入力します。整数型は生の値を四捨五入します" : "テスト CSV のセルと同じ書式（10 進、0x 16 進、負数、浮動小数、文字列、1|2|3）。書いた表記のまま送ります"}
            onChange={(e) => setText(e.target.value)} onKeyDown={(e) => { if (e.key === "Enter") writeNumber(); else stepText(e); }} />
          {unit && !(converted && item.raw) && <span className="text-xs">{unit}</span>}
          <button className="text-xs px-2 py-0.5 rounded bg-blue-500 text-white hover:bg-blue-600" onClick={writeNumber}>書込</button>
        </div>
      )}

      {item.widget === "slider" && (
        <SliderRow item={item} slider={slider} unit={converted && item.raw ? undefined : unit} writeSlider={writeSlider} />
      )}

      {item.widget === "toggle" && (
        <div className="flex items-center gap-2">
          <button role="switch" aria-checked={on}
            className={cn("relative w-10 h-5 rounded-full transition-colors", on ? "bg-emerald-500" : "bg-gray-300 dark:bg-slate-600")}
            onClick={() => void live.write(item.name, on ? 0 : 1)}>
            <span className={cn("absolute top-0.5 w-4 h-4 rounded-full bg-white shadow transition-all", on ? "left-5" : "left-0.5")} />
          </button>
          <span className="font-mono text-xs text-gray-500 dark:text-gray-400" title={unmonitoredTitle ?? "現在値"}>
            {!known ? "現在 —" : <>{`現在 ${formatValue(current, "dec")}`}{rounded}{current !== 0 ? "（ON）" : "（OFF）"}</>}
          </span>
          {pendingBadge}
        </div>
      )}

      {item.widget === "button" && (
        <button
          className={cn("text-xs py-1.5 rounded border select-none touch-none",
            pressed ? "bg-blue-600 text-white border-blue-700" : "bg-gray-100 dark:bg-slate-700 border-gray-300 dark:border-slate-600")}
          onPointerDown={(e) => { if (e.button === 0) void button.press(); }}
          onPointerUp={() => void button.up()}
          onPointerLeave={() => void button.up()}
          onPointerCancel={() => void button.cancel()}
          onLostPointerCapture={() => void button.cancel()}>
          押している間だけ 1
        </button>
      )}
    </div>
  );
}

/** 固定の値を表示用の文字列にする。届いたまま文字列にし、丸められている可能性のある数値は出さない（欄に入れると送り返してしまう）。 */
function heldValue(holds: { name: string; value: number | string }[], name: string): string | undefined {
  const h = holds.find((x) => x.name === name);
  if (!h || (typeof h.value === "number" && mayBeRounded(h.value))) return undefined;
  return String(h.value);
}

export function InputPanel() {
  const revision = useLiveStore(s => s.layoutRevision);
  const live = liveController();
  const { inputs, values, pending, holds, needReset } = useLiveStore(useShallow((s) => ({
    inputs: s.inputs, values: s.values, pending: s.sim.pending, holds: s.sim.holds, needReset: s.sim.needReset,
  })));
  const names = inputs.map(item => item.name);
  const sensors = useSensors(useSensor(PointerSensor, { activationConstraint: { distance: 5 } }), useSensor(KeyboardSensor, { coordinateGetter: sortableKeyboardCoordinates }));
  return (
    <fieldset disabled={needReset} className="flex flex-col gap-1.5 min-w-0" title={needReset ? "リセットが必要です" : undefined}>
      <SymbolSearch placeholder="入力にする変数を検索"
        actions={[{ label: "入力に追加", title: "入力パネルに追加", enabled: (s) => s.writable, onPick: (s) => live.addInput(s.name) }]} />
      {inputs.length === 0 && <div className="text-[11px] text-gray-400 px-1">変数を検索して入力に追加してください。</div>}
      <DndContext sensors={sensors} collisionDetection={closestCenter} onDragEnd={({ active, over }) => {
        if (over && active.id !== over.id) live.moveInput(names.indexOf(String(active.id)), names.indexOf(String(over.id)));
      }}>
      <SortableContext items={names} strategy={verticalListSortingStrategy}>
      {inputs.map((item) => (
        <InputCard key={`${revision}:${item.name}`} item={item} names={names} current={values[item.name]}
          pending={pending.find((p) => p.name === item.name)?.value}
          held={heldValue(holds, item.name)}
          base={inputValue(item.name, { pending, holds }, values[item.name])} />
      ))}
      </SortableContext>
      </DndContext>
    </fieldset>
  );
}
