import { useEffect, useMemo, useRef, useState } from "react";
import { useShallow } from "zustand/react/shallow";
import { Activity, ArrowDownToLine, ArrowUpFromLine, Code2, Pause, Play, StepForward, Trash2, X } from "lucide-react";
import { liveController } from "../../live/controller";
import { useTraceStore } from "../../live/traceStore";
import { cn } from "../../utils/helpers";

/** ソースコードのリアルタイム通過ハイライト＋時系列トレースログパネル。 */
export function SourceTracePanel() {
  const live = liveController();
  const {
    files,
    selectedFileId,
    sources,
    enabled,
    funcFilter,
    onlyLastCycle,
    hits,
    events,
    debug,
    breakpoints,
    writePathHighlight,
    jumpTarget,
    error,
  } = useTraceStore(
    useShallow((s) => ({
      files: s.files,
      selectedFileId: s.selectedFileId,
      sources: s.sources,
      enabled: s.enabled,
      funcFilter: s.funcFilter,
      onlyLastCycle: s.onlyLastCycle,
      hits: s.hits,
      events: s.events,
      debug: s.debug,
      breakpoints: s.breakpoints,
      writePathHighlight: s.writePathHighlight,
      jumpTarget: s.jumpTarget,
      error: s.error,
    })),
  );

  const [filterInput, setFilterInput] = useState(funcFilter);
  const [autoScrollLog, setAutoScrollLog] = useState(true);
  const lineRefs = useRef<Record<number, HTMLDivElement | null>>({});
  const logEndRef = useRef<HTMLDivElement | null>(null);

  useEffect(() => setFilterInput(funcFilter), [funcFilter]);

  useEffect(() => {
    if (!jumpTarget || jumpTarget.fileId !== selectedFileId) return;
    const el = lineRefs.current[jumpTarget.line];
    if (el) el.scrollIntoView({ block: "center", behavior: "smooth" });
  }, [jumpTarget, selectedFileId, sources]);

  useEffect(() => {
    if (autoScrollLog && logEndRef.current) {
      logEndRef.current.scrollIntoView({ block: "nearest" });
    }
  }, [events.length, autoScrollLog]);

  const currentSource = selectedFileId !== null ? sources[selectedFileId] : undefined;

  const { hitMap, maxTotalHits } = useMemo(() => {
    const map = new Map<number, { hits: number; totalHits: number; lastCycle: number }>();
    let maxT = 1;
    for (const h of hits) {
      if (h.fileId !== selectedFileId) continue;
      map.set(h.line, { hits: h.hits, totalHits: h.totalHits, lastCycle: h.lastCycle });
      if (h.totalHits > maxT) maxT = h.totalHits;
    }
    return { hitMap: map, maxTotalHits: maxT };
  }, [hits, selectedFileId]);

  const bpSet = useMemo(() => {
    const set = new Set<number>();
    for (const bp of breakpoints) {
      if (bp.fileId === selectedFileId) set.add(bp.line);
    }
    return set;
  }, [breakpoints, selectedFileId]);

  const writePathLineSet = useMemo(() => {
    const set = new Set<number>();
    if (!writePathHighlight) return set;
    for (const st of writePathHighlight.cycleLines) {
      if (st.fileId === selectedFileId) set.add(st.line);
    }
    return set;
  }, [writePathHighlight, selectedFileId]);

  const fileNameById = useMemo(() => {
    const m = new Map<number, string>();
    for (const f of files) m.set(f.id, f.name);
    return m;
  }, [files]);

  const commitFilter = () => {
    if (filterInput !== funcFilter) {
      void useTraceStore.getState().setFuncFilter(live.api, filterInput);
    }
  };

  const lineBgClass = (lineNo: number): string => {
    const info = hitMap.get(lineNo);
    if (!info) return "";
    if (info.hits > 0) {
      return "bg-emerald-200/80 dark:bg-emerald-800/60";
    }
    if (onlyLastCycle || info.totalHits === 0) return "";
    const ratio = info.totalHits / maxTotalHits;
    if (ratio > 0.5) return "bg-amber-100/80 dark:bg-amber-900/40";
    return "bg-sky-100/70 dark:bg-sky-900/35";
  };

  return (
    <div className="flex flex-col h-full bg-white dark:bg-slate-900 border-t border-gray-300 dark:border-slate-700 text-xs">
      <div className="flex flex-wrap items-center gap-2 px-2.5 py-1.5 bg-slate-100 dark:bg-slate-800 border-b border-gray-300 dark:border-slate-700">
        <span className="flex items-center gap-1 font-bold text-gray-700 dark:text-gray-200">
          <Code2 size={14} /> ソーストレース
        </span>

        <button
          className={cn(
            "flex items-center gap-1 px-2 py-0.5 rounded border font-bold transition-colors",
            enabled
              ? "bg-emerald-600 text-white border-emerald-700 hover:bg-emerald-700"
              : "bg-white dark:bg-slate-700 text-gray-700 dark:text-gray-200 border-gray-300 dark:border-slate-600 hover:bg-gray-100 dark:hover:bg-slate-600",
          )}
          onClick={() => void useTraceStore.getState().setEnabled(live.api, !enabled)}
          title="トレース記録の ON/OFF（OFF の間は実行速度に影響しません）"
        >
          <Activity size={13} /> {enabled ? "トレース ON" : "トレース OFF"}
        </button>

        <select
          className="px-1.5 py-0.5 rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-800 max-w-[220px]"
          value={selectedFileId ?? ""}
          onChange={(e) => {
            const id = Number(e.target.value);
            if (Number.isInteger(id)) void useTraceStore.getState().selectFile(live.api, id);
          }}
        >
          {files.length === 0 && <option value="">（ソース情報なし）</option>}
          {files.map((f) => (
            <option key={f.id} value={f.id}>
              {f.name}{f.available ? "" : "（ファイル未検出）"}
            </option>
          ))}
        </select>

        {currentSource?.encoding && (
          <span
            className="px-1.5 py-0.5 rounded bg-slate-200 dark:bg-slate-700 text-[10px] font-mono text-gray-600 dark:text-gray-300"
            title="自動判別したソースファイルの文字コード"
          >
            {currentSource.encoding}
          </span>
        )}

        <label className="flex items-center gap-1 cursor-pointer select-none">
          <input
            type="checkbox"
            checked={onlyLastCycle}
            onChange={(e) => useTraceStore.getState().setOnlyLastCycle(e.target.checked)}
          />
          直近周期のみ強調
        </label>

        <label className="flex items-center gap-1">
          関数フィルタ
          <input
            type="text"
            value={filterInput}
            placeholder="例: main"
            onChange={(e) => setFilterInput(e.target.value)}
            onBlur={commitFilter}
            onKeyDown={(e) => { if (e.key === "Enter") commitFilter(); }}
            className="px-1.5 py-0.5 w-28 rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-800"
          />
        </label>

        <button
          className="flex items-center gap-1 px-1.5 py-0.5 rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-800 hover:bg-gray-100 dark:hover:bg-slate-700"
          onClick={() => void useTraceStore.getState().clearTrace(live.api)}
          title="通過履歴とログをクリア"
        >
          <Trash2 size={12} /> クリア
        </button>

        <div className="flex items-center gap-1 pl-2 border-l border-gray-300 dark:border-slate-600">
          {debug.paused ? (
            <>
              <button
                className="flex items-center gap-1 px-1.5 py-0.5 rounded border border-emerald-500 bg-emerald-50 dark:bg-emerald-900/40 text-emerald-800 dark:text-emerald-200 font-bold hover:bg-emerald-100"
                onClick={() => void useTraceStore.getState().sendDebugAction(live.api, "continue")}
                title="次のブレークポイントまで続行"
              >
                <Play size={12} /> 続行
              </button>
              <button
                className="flex items-center gap-1 px-1.5 py-0.5 rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-800 hover:bg-gray-100 dark:hover:bg-slate-700"
                onClick={() => void useTraceStore.getState().sendDebugAction(live.api, "step_over")}
                title="次の行へ（Step Over）"
              >
                <StepForward size={12} /> 次行
              </button>
              <button
                className="flex items-center gap-1 px-1.5 py-0.5 rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-800 hover:bg-gray-100 dark:hover:bg-slate-700"
                onClick={() => void useTraceStore.getState().sendDebugAction(live.api, "step_into")}
                title="関数の中へ入る（Step Into）"
              >
                <ArrowDownToLine size={12} /> 中へ
              </button>
              <button
                className="flex items-center gap-1 px-1.5 py-0.5 rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-800 hover:bg-gray-100 dark:hover:bg-slate-700"
                onClick={() => void useTraceStore.getState().sendDebugAction(live.api, "step_out")}
                title="呼び出し元へ戻る（Step Out）"
              >
                <ArrowUpFromLine size={12} /> 戻る
              </button>
              <span className="px-1.5 py-0.5 rounded bg-amber-200/80 dark:bg-amber-800/70 text-amber-950 dark:text-amber-100 font-bold">
                停止中: {debug.func || "?"}:{debug.line}
              </span>
            </>
          ) : (
            <button
              className="flex items-center gap-1 px-1.5 py-0.5 rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-800 hover:bg-gray-100 dark:hover:bg-slate-700"
              onClick={() => void useTraceStore.getState().sendDebugAction(live.api, "pause")}
              title="次に実行されるソース行で一時停止"
            >
              <Pause size={12} /> 行で停止
            </button>
          )}
        </div>

        {writePathHighlight && (
          <span className="inline-flex items-center gap-1 px-1.5 py-0.5 rounded bg-cyan-100 dark:bg-cyan-900/60 text-cyan-900 dark:text-cyan-100 font-bold">
            書換パス強調: {writePathHighlight.varName} ({writePathHighlight.cycleLines.length}行)
            <button
              type="button"
              className="hover:text-red-600"
              onClick={() => useTraceStore.getState().setWritePathHighlight(null)}
              title="書き換えパスの強調を解除"
              aria-label="書き換えパスの強調を解除"
            >
              <X size={11} />
            </button>
          </span>
        )}

        {error && <span className="text-red-600 dark:text-red-400 truncate max-w-[300px]" title={error}>{error}</span>}

        <button
          className="ml-auto p-0.5 rounded text-gray-500 hover:text-gray-800 dark:hover:text-gray-200 hover:bg-gray-200 dark:hover:bg-slate-700"
          onClick={() => useTraceStore.getState().setPanelOpen(false)}
          title="ソーストレースパネルを閉じる"
          aria-label="ソーストレースパネルを閉じる"
        >
          <X size={14} />
        </button>
      </div>

      <div className="flex flex-1 min-h-0 overflow-hidden">
        {/* 左: ソースコードビューア */}
        <div className="flex-1 overflow-auto font-mono text-[12px] leading-5 border-r border-gray-200 dark:border-slate-700">
          {!currentSource ? (
            <div className="p-4 text-gray-500">ソースファイルを選択してください。</div>
          ) : currentSource.error ? (
            <div className="p-4 text-amber-700 dark:text-amber-300">{currentSource.error}</div>
          ) : (
            <div className="min-w-max">
              {currentSource.lines.map((text, idx) => {
                const lineNo = idx + 1;
                const info = hitMap.get(lineNo);
                const hasBp = bpSet.has(lineNo);
                const isPausedHere = debug.paused && debug.fileId === selectedFileId && debug.line === lineNo;
                const isWriteHere = writePathHighlight !== null && writePathHighlight.writeFileId === selectedFileId && writePathHighlight.writeLine === lineNo;
                const isWritePath = writePathLineSet.has(lineNo);
                const isJump = jumpTarget?.fileId === selectedFileId && jumpTarget?.line === lineNo;
                return (
                  <div
                    key={lineNo}
                    ref={(el) => { lineRefs.current[lineNo] = el; }}
                    className={cn(
                      "flex items-baseline px-2 whitespace-pre",
                      isPausedHere
                        ? "bg-amber-200 dark:bg-amber-700/70 font-semibold"
                        : isWriteHere
                          ? "bg-rose-200 dark:bg-rose-800/70 font-semibold"
                          : isWritePath
                            ? "bg-cyan-100/90 dark:bg-cyan-900/50"
                            : lineBgClass(lineNo),
                      isJump && "ring-1 ring-inset ring-blue-500",
                    )}
                  >
                    <button
                      type="button"
                      className="w-5 text-center select-none shrink-0 hover:bg-red-100 dark:hover:bg-red-900/40 rounded"
                      onClick={() => selectedFileId !== null && void useTraceStore.getState().toggleBreakpoint(live.api, selectedFileId, lineNo)}
                      title={hasBp ? "ブレークポイントを解除" : "この行にブレークポイントを設定"}
                      aria-label={`行 ${lineNo} のブレークポイントを切り替え`}
                    >
                      {hasBp ? (
                        <span className="text-red-600 dark:text-red-400">●</span>
                      ) : isPausedHere ? (
                        <span className="text-amber-800 dark:text-amber-200">▶</span>
                      ) : (
                        <span className="text-transparent hover:text-red-400">○</span>
                      )}
                    </button>
                    <span className="w-10 pr-2 text-right select-none text-gray-400 dark:text-gray-500 shrink-0">
                      {lineNo}
                    </span>
                    <span
                      className="w-14 pr-2 text-right select-none text-[10px] text-emerald-700 dark:text-emerald-300 shrink-0"
                      title={info ? `直近周期: ${info.hits}回 / 累積: ${info.totalHits}回 (最終周期 #${info.lastCycle})` : undefined}
                    >
                      {info ? (info.hits > 0 ? `+${info.hits}` : `${info.totalHits}`) : ""}
                    </span>
                    <span className="text-gray-800 dark:text-gray-100">{text || " "}</span>
                  </div>
                );
              })}
            </div>
          )}
        </div>

        {/* 右: 時系列トレースログ */}
        <div className="w-[340px] flex flex-col shrink-0 bg-slate-50/60 dark:bg-slate-800/40">
          <div className="flex items-center justify-between px-2 py-1 border-b border-gray-200 dark:border-slate-700 text-[11px] font-bold text-gray-600 dark:text-gray-300">
            <span>時系列トレース ({events.length} 件)</span>
            <label className="flex items-center gap-1 font-normal cursor-pointer select-none">
              <input type="checkbox" checked={autoScrollLog} onChange={(e) => setAutoScrollLog(e.target.checked)} />
              追従
            </label>
          </div>
          <div className="flex-1 overflow-auto font-mono text-[11px]">
            {events.length === 0 ? (
              <div className="p-3 text-gray-400">
                {enabled ? "実行すると通過した行がここに記録されます。" : "「トレース ON」にすると記録が始まります。"}
              </div>
            ) : (
              events.map((ev) => (
                <button
                  key={ev.seq}
                  className="w-full text-left flex items-center gap-1.5 px-2 py-0.5 hover:bg-blue-100/70 dark:hover:bg-blue-900/40 border-b border-gray-100 dark:border-slate-800"
                  onClick={() => useTraceStore.getState().jumpTo(live.api, ev.fileId, ev.line)}
                  title="クリックで該当行へジャンプ"
                >
                  <span className="text-gray-400 w-10 shrink-0">#{ev.cycle}</span>
                  <span className="text-blue-700 dark:text-blue-300 truncate max-w-[110px]">{ev.func || "-"}</span>
                  <span className="ml-auto text-gray-600 dark:text-gray-300 shrink-0">
                    {fileNameById.get(ev.fileId) ?? `#${ev.fileId}`}:{ev.line}
                  </span>
                </button>
              ))
            )}
            <div ref={logEndRef} />
          </div>
        </div>
      </div>
    </div>
  );
}
