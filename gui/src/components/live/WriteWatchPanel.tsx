import { useEffect, useRef, useState } from "react";
import { GitBranch, Layers, Search, Trash2, X } from "lucide-react";
import type { WriteWatchDetailResult, WriteWatchEvent, WriteWatchItem } from "../../live/api";
import { liveController } from "../../live/controller";
import { useLiveStore } from "../../live/liveStore";
import { useTraceStore } from "../../live/traceStore";
import { useWaveformStore } from "../../store/useWaveformStore";
import { SymbolSearch } from "./SymbolSearch";
import { cn } from "../../utils/helpers";

export function WriteWatchPanel() {
  const live = liveController();
  const step = useLiveStore((s) => s.sim.step);
  const files = useTraceStore((s) => s.files);
  const dbgPaused = useTraceStore((s) => s.debug.paused);
  const dbgFileId = useTraceStore((s) => s.debug.fileId);
  const dbgLine = useTraceStore((s) => s.debug.line);
  const waveformClickedCycle = useTraceStore((s) => s.waveformClickedCycle);
  const [supported, setSupported] = useState(true);
  const [watched, setWatched] = useState<WriteWatchItem[]>([]);
  const [events, setEvents] = useState<WriteWatchEvent[]>([]);
  const [selectedSeq, setSelectedSeq] = useState<number | null>(null);
  const [detail, setDetail] = useState<WriteWatchDetailResult | null>(null);
  const [detailTab, setDetailTab] = useState<"stack" | "path">("stack");
  const [syncNote, setSyncNote] = useState<string | null>(null);
  const [error, setError] = useState<string | null>(null);
  const lastCursorTimeRef = useRef<number | null>(null);
  const eventRefs = useRef<Record<number, HTMLButtonElement | null>>({});

  const focusWaveformCycle = (cycle: number) => {
    const wf = useWaveformStore.getState();
    const steps = wf.chartData?.steps;
    if (!steps || steps.length === 0) return;
    // LiveRecord.toChartData() はシミュレータのステップ番号 s を s + 1 として格納する
    const targetStep = cycle + 1;
    let idx = steps.indexOf(targetStep);
    if (idx < 0) {
      let bestDist = Infinity;
      for (let i = 0; i < steps.length; i++) {
        const d = Math.abs(steps[i] - targetStep);
        if (d < bestDist) {
          bestDist = d;
          idx = i;
        }
      }
    }
    if (idx < 0) return;
    const stepVal = steps[idx];
    const time = parseFloat(((stepVal !== undefined ? stepVal - 1 : idx) * wf.taskPeriod).toPrecision(10));
    const prevTime = lastCursorTimeRef.current;
    const nextCursors = wf.cursors.filter((c) => c.time !== prevTime && c.time !== time);
    nextCursors.push({ time, index: idx });
    nextCursors.sort((a, b) => a.time - b.time);
    lastCursorTimeRef.current = time;
    useWaveformStore.setState({ cursors: nextCursors });

    // ズーム範囲外なら対象ステップが中央付近に見えるよう自動パン
    if (wf.zoomRange && steps.length > 1) {
      const pct = (idx / (steps.length - 1)) * 100;
      const { start, end } = wf.zoomRange;
      if (pct < start || pct > end) {
        const span = Math.max(5, end - start);
        const newStart = Math.max(0, Math.min(100 - span, pct - span / 2));
        wf.setZoomRange({ start: newStart, end: newStart + span });
      }
    }
  };

  const clearWaveformCursor = () => {
    const prevTime = lastCursorTimeRef.current;
    if (prevTime === null) return;
    lastCursorTimeRef.current = null;
    const wf = useWaveformStore.getState();
    useWaveformStore.setState({ cursors: wf.cursors.filter((c) => c.time !== prevTime) });
  };

  const refresh = async () => {
    try {
      const res = await live.api.getWriteWatch(0);
      setSupported(res.supported);
      setWatched(res.watched);
      setEvents(res.events);
    } catch { /* ignore */ }
  };

  useEffect(() => {
    void refresh();
  }, [step, dbgPaused, dbgFileId, dbgLine]);

  const addWatch = async (name: string) => {
    const nm = name.trim();
    if (!nm) return;
    setError(null);
    try {
      const res = await live.api.postWriteWatch({ action: "add", name: nm });
      setWatched(res.watched);
      setEvents(res.events);
    } catch (e) {
      setError(e instanceof Error ? e.message : String(e));
    }
  };

  const removeWatch = async (name: string) => {
    try {
      const res = await live.api.postWriteWatch({ action: "remove", name });
      setWatched(res.watched);
      setEvents(res.events);
    } catch (e) {
      setError(e instanceof Error ? e.message : String(e));
    }
  };

  const clearEvents = async () => {
    try {
      const res = await live.api.postWriteWatch({ action: "clear" });
      setEvents(res.events);
      setSelectedSeq(null);
      setDetail(null);
      setSyncNote(null);
      useTraceStore.getState().setWritePathHighlight(null);
      clearWaveformCursor();
    } catch { /* ignore */ }
  };

  const jumpToLine = (fileId: number, line: number) => {
    if (fileId < 0 || line <= 0) return;
    const st = useTraceStore.getState();
    if (!st.panelOpen) st.setPanelOpen(true, live.api);
    st.jumpTo(live.api, fileId, line);
  };

  const selectEvent = async (ev: WriteWatchEvent, opts?: { moveWaveform?: boolean; scrollIntoList?: boolean; note?: string | null }) => {
    setSelectedSeq(ev.seq);
    setSyncNote(opts?.note ?? null);
    setError(null);
    jumpToLine(ev.fileId, ev.line);
    if (opts?.moveWaveform !== false) focusWaveformCycle(ev.cycle);
    if (opts?.scrollIntoList) {
      const row = eventRefs.current[ev.seq];
      if (row) row.scrollIntoView({ block: "nearest", behavior: "smooth" });
    }
    try {
      const dt = await live.api.getWriteWatchDetail(ev.seq);
      setDetail(dt);
      useTraceStore.getState().setWritePathHighlight({
        seq: ev.seq,
        cycle: ev.cycle,
        varName: ev.varName,
        writeFileId: ev.fileId,
        writeLine: ev.line,
        cycleLines: dt.cycleLines,
      });
    } catch (e) {
      setDetail(null);
      setError(e instanceof Error ? e.message : String(e));
    }
  };

  // 波形クリック時に該当周期（または直前に値を変えた周期）の逆引き履歴を自動選択する
  useEffect(() => {
    if (!waveformClickedCycle || events.length === 0) return;
    const targetCycle = waveformClickedCycle.cycle;
    // 一致する周期の最新イベントを優先、無ければ targetCycle 以前の最新イベント（その値になった原因）
    let exact: WriteWatchEvent | null = null;
    let prev: WriteWatchEvent | null = null;
    for (let i = events.length - 1; i >= 0; i--) {
      const ev = events[i];
      if (ev.cycle === targetCycle) {
        exact = ev;
        break;
      }
      if (!prev && ev.cycle < targetCycle) {
        prev = ev;
      }
    }
    const picked = exact ?? prev;
    if (!picked) {
      setSyncNote(`波形 #${targetCycle} 以前の書き換え履歴はありません`);
      return;
    }
    const note = exact
      ? `波形 #${targetCycle} と連動`
      : `波形 #${targetCycle} の直前書換 (#${picked.cycle}) を表示`;
    void selectEvent(picked, { moveWaveform: true, scrollIntoList: true, note });
  }, [waveformClickedCycle]);

  const fileName = (fid: number) => files.find((f) => f.id === fid)?.name ?? (fid >= 0 ? `#${fid}` : "");

  if (!supported) {
    return <div className="text-xs text-gray-500">このバックエンドは書き換え元逆引きに対応していません。</div>;
  }

  return (
    <div className="flex flex-col gap-2 text-xs">
      <SymbolSearch
        placeholder="追跡する変数を検索"
        actions={[{
          label: "追跡",
          title: "書き換え元の追跡対象に追加（構造体・配列全体にも対応）",
          allowAggregate: true,
          enabled: (s) => !watched.some((w) => w.name === s.name),
          onPick: (s) => void addWatch(s.name),
        }]}
      />

      {watched.length > 0 && (
        <div className="flex flex-wrap gap-1">
          {watched.map((w) => (
            <span
              key={w.name}
              className="inline-flex items-center gap-1 px-1.5 py-0.5 rounded bg-blue-100 dark:bg-blue-900/50 text-blue-800 dark:text-blue-200 font-mono text-[11px]"
              title={`0x${w.addr.toString(16).toUpperCase()} (${w.size}B)`}
            >
              <Search size={10} /> {w.name}
              <button
                type="button"
                className="hover:text-red-600"
                onClick={() => void removeWatch(w.name)}
                aria-label={`${w.name} の追跡を解除`}
              >
                <X size={11} />
              </button>
            </span>
          ))}
        </div>
      )}

      <div className="flex items-center justify-between text-[11px] text-gray-500 dark:text-gray-400">
        <span>書き換え履歴 ({events.length} 件)</span>
        {events.length > 0 && (
          <button
            type="button"
            className="flex items-center gap-0.5 hover:text-gray-800 dark:hover:text-gray-200"
            onClick={() => void clearEvents()}
          >
            <Trash2 size={11} /> クリア
          </button>
        )}
      </div>

      {syncNote && (
        <div className="text-[10px] px-1.5 py-0.5 rounded bg-cyan-50 dark:bg-cyan-950/60 text-cyan-800 dark:text-cyan-200 border border-cyan-200 dark:border-cyan-800">
          {syncNote}
        </div>
      )}

      <div className="max-h-40 overflow-auto border border-gray-200 dark:border-slate-700 rounded bg-slate-50/50 dark:bg-slate-900/40 font-mono text-[11px]">
        {events.length === 0 ? (
          <div className="p-2 text-gray-400">監視中の変数が書き換わるとここに記録されます。</div>
        ) : (
          events.slice().reverse().map((ev) => (
            <button
              key={ev.seq}
              ref={(el) => { eventRefs.current[ev.seq] = el; }}
              type="button"
              onClick={() => void selectEvent(ev)}
              className={cn(
                "w-full text-left px-1.5 py-1 border-b border-gray-100 dark:border-slate-800 hover:bg-blue-50 dark:hover:bg-blue-900/30",
                selectedSeq === ev.seq && "bg-cyan-100/80 dark:bg-cyan-900/40",
              )}
              title="クリックで波形カーソル移動・コールスタック・直前パス表示＆ソース行を強調"
            >
              <div className="flex items-center justify-between gap-1">
                <span className="text-gray-400">#{ev.cycle}</span>
                <span className="font-bold text-gray-800 dark:text-gray-100 truncate">{ev.varName}</span>
                <span className="ml-auto text-emerald-700 dark:text-emerald-300">
                  {ev.oldVal} → {ev.newVal}
                </span>
              </div>
              <div className="text-[10px] text-blue-700 dark:text-blue-300 truncate">
                {ev.func || `0x${ev.pc.toString(16).toUpperCase()}`}
                {ev.line > 0 ? ` (${fileName(ev.fileId)}:${ev.line})` : ""}
              </div>
            </button>
          ))
        )}
      </div>

      {detail && (
        <div className="border border-cyan-300 dark:border-cyan-700 rounded overflow-hidden">
          <div className="flex bg-cyan-50 dark:bg-cyan-950/60 border-b border-cyan-200 dark:border-cyan-800 text-[11px]">
            <button
              type="button"
              className={cn(
                "flex-1 flex items-center justify-center gap-1 py-1 font-bold",
                detailTab === "stack" ? "bg-white dark:bg-slate-800 text-cyan-700 dark:text-cyan-300" : "text-gray-500",
              )}
              onClick={() => setDetailTab("stack")}
            >
              <Layers size={11} /> コールスタック ({detail.frames.length})
            </button>
            <button
              type="button"
              className={cn(
                "flex-1 flex items-center justify-center gap-1 py-1 font-bold",
                detailTab === "path" ? "bg-white dark:bg-slate-800 text-cyan-700 dark:text-cyan-300" : "text-gray-500",
              )}
              onClick={() => setDetailTab("path")}
            >
              <GitBranch size={11} /> 直前パス ({detail.steps.length})
            </button>
          </div>
          <div className="max-h-36 overflow-auto font-mono text-[11px] bg-white dark:bg-slate-900">
            {detailTab === "stack" ? (
              detail.frames.map((fr, idx) => (
                <button
                  key={idx}
                  type="button"
                  onClick={() => jumpToLine(fr.fileId, fr.line)}
                  className="w-full text-left flex items-center gap-1.5 px-1.5 py-0.5 hover:bg-blue-50 dark:hover:bg-blue-900/30 border-b border-gray-100 dark:border-slate-800"
                >
                  <span className="text-gray-400 w-5 shrink-0">#{idx}</span>
                  <span className={cn("truncate", idx === 0 ? "font-bold text-rose-700 dark:text-rose-300" : "text-gray-700 dark:text-gray-200")}>
                    {fr.func || `0x${fr.pc.toString(16).toUpperCase()}`}
                  </span>
                  <span className="ml-auto text-blue-600 dark:text-blue-300 shrink-0">
                    {fr.line > 0 ? `${fileName(fr.fileId)}:${fr.line}` : ""}
                  </span>
                </button>
              ))
            ) : detail.steps.length === 0 ? (
              <div className="p-2 text-gray-400">直前パス情報はありません。</div>
            ) : (
              detail.steps.map((st, idx) => (
                <button
                  key={idx}
                  type="button"
                  onClick={() => jumpToLine(st.fileId, st.line)}
                  className="w-full text-left flex items-center gap-1.5 px-1.5 py-0.5 hover:bg-blue-50 dark:hover:bg-blue-900/30 border-b border-gray-100 dark:border-slate-800"
                >
                  <span className="text-gray-400 w-6 shrink-0">{idx + 1}.</span>
                  <span className="text-blue-700 dark:text-blue-300 truncate">{st.func || "-"}</span>
                  <span className="ml-auto text-gray-600 dark:text-gray-300 shrink-0">
                    {fileName(st.fileId)}:{st.line}
                  </span>
                </button>
              ))
            )}
          </div>
        </div>
      )}

      {error && <div className="text-[11px] text-red-600 dark:text-red-400">{error}</div>}
    </div>
  );
}
