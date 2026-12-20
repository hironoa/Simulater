import React, { useEffect, useMemo, useRef, useState } from "react";
import { useShallow } from "zustand/react/shallow";
import { Activity, ArrowDownToLine, ArrowUpFromLine, Code2, Eye, Pause, Play, StepForward, Trash2, X } from "lucide-react";
import { liveController } from "../../live/controller";
import { useLiveStore } from "../../live/liveStore";
import { watchedSeriesNames } from "../../live/seriesNames";
import { useTraceStore } from "../../live/traceStore";
import { useWaveformStore } from "../../store/useWaveformStore";
import { cn } from "../../utils/helpers";

const C_KEYWORDS = new Set([
  "auto", "break", "case", "char", "const", "continue", "default", "do", "double", "else",
  "enum", "extern", "float", "for", "goto", "if", "inline", "int", "long", "register",
  "restrict", "return", "short", "signed", "sizeof", "static", "struct", "switch", "typedef",
  "union", "unsigned", "void", "volatile", "while", "_Bool", "bool", "true", "false", "NULL",
  "include", "define", "ifdef", "ifndef", "endif", "elif", "pragma", "undef", "defined",
  "uint8_t", "uint16_t", "uint32_t", "uint64_t", "int8_t", "int16_t", "int32_t", "int64_t", "size_t",
]);

const IDENT_RE = /\b[A-Za-z_][A-Za-z0-9_]*\b/g;

/** 識別子の直前（空白を除く）が '.' または '->' なら構造体/共用体のメンバアクセスとみなす */
function isMemberAccess(code: string, matchIndex: number): boolean {
  let i = matchIndex - 1;
  while (i >= 0 && (code[i] === " " || code[i] === "\t")) i--;
  if (i < 0) return false;
  if (code[i] === ".") return true;
  if (code[i] === ">" && i > 0 && code[i - 1] === "-") return true;
  return false;
}

function stripLineComment(line: string): string {
  const idx = line.indexOf("//");
  const s = idx >= 0 ? line.slice(0, idx) : line;
  return s.replace(/\/\*.*?\*\//g, " ").replace(/"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'/g, " ");
}

function formatNum(v: number): string {
  if (!Number.isFinite(v)) return String(v);
  if (Number.isInteger(v)) return String(v);
  return Number(v.toPrecision(6)).toString();
}

function baseFileName(path: string): string {
  const norm = path.replace(/\\/g, "/");
  const idx = norm.lastIndexOf("/");
  return idx >= 0 ? norm.slice(idx + 1) : norm;
}

/**
 * 監視信号名（例: "g_output", "a.c/g_count", "f_static1@cnt", "a.c/f_static1@cnt"）を解析し、
 * 表示中ソースファイルに一致する場合に { ident, func? } を返す。
 * 別ファイルの static 変数には一致させない。
 */
function parseSignalScope(sig: string, currentFilePath?: string): { ident: string; func?: string } | null {
  const slash = sig.lastIndexOf("/");
  let rest = sig;
  if (slash >= 0) {
    const filePart = sig.slice(0, slash);
    rest = sig.slice(slash + 1);
    if (!currentFilePath) return null;
    const curNorm = currentFilePath.replace(/\\/g, "/");
    const fileNorm = filePart.replace(/\\/g, "/");
    const curHasDir = curNorm.includes("/");
    const fileHasDir = fileNorm.includes("/");
    const matched =
      curNorm === fileNorm ||
      curNorm.endsWith("/" + fileNorm) ||
      fileNorm.endsWith("/" + curNorm) ||
      (!(curHasDir && fileHasDir) && baseFileName(curNorm) === baseFileName(fileNorm));
    if (!matched) {
      return null;
    }
  }
  const at = rest.indexOf("@");
  if (at > 0) {
    const func = rest.slice(0, at);
    const ident = rest.slice(at + 1);
    if (!/^[A-Za-z_][A-Za-z0-9_]*$/.test(func) || !/^[A-Za-z_][A-Za-z0-9_]*$/.test(ident)) return null;
    return { ident, func };
  }
  if (!/^[A-Za-z_][A-Za-z0-9_]*$/.test(rest)) return null;
  return { ident: rest };
}

/**
 * ソース内の関数名に対応するトップレベル関数本体の行範囲 [startLine, endLine] を推定する。
 */
function findFunctionRangeByName(lines: readonly string[], funcName: string): [number, number] | null {
  if (!funcName) return null;
  const nameRe = new RegExp(`\\b${funcName.replace(/[.*+?^${}()|[\]\\]/g, "\\$&")}\\s*\\(`);
  let depth = 0;
  let funcStart = -1;
  let matched = false;
  for (let i = 0; i < lines.length; i++) {
    const lineNo = i + 1;
    const code = stripLineComment(lines[i]);
    if (depth === 0 && nameRe.test(code)) {
      matched = true;
      funcStart = lineNo;
    }
    for (let k = 0; k < code.length; k++) {
      const ch = code[k];
      if (ch === "{") {
        if (depth === 0) {
          if (!matched) {
            const prev = i > 0 ? stripLineComment(lines[i - 1]) : "";
            if (nameRe.test(prev)) {
              matched = true;
              funcStart = lineNo - 1;
            }
          }
        }
        depth++;
      } else if (ch === "}") {
        if (depth > 0) depth--;
        if (depth === 0) {
          if (matched && funcStart > 0) return [funcStart, lineNo];
          matched = false;
          funcStart = -1;
        }
      } else if (ch === ";" && depth === 0 && matched) {
        // プロトタイプ宣言だった
        matched = false;
        funcStart = -1;
      }
    }
  }
  return null;
}

/**
 * 停止中の行番号（1始まり）を含むトップレベル関数本体の行範囲 [startLine, endLine] を推定する。
 * 関数シグネチャ行（引数宣言）も含めるため、開始 '{' の直前 1 行（空でなければ）も含める。
 */
function findEnclosingFunctionRange(lines: readonly string[], targetLine: number): [number, number] | null {
  if (targetLine < 1 || targetLine > lines.length) return null;
  let depth = 0;
  let funcStart = -1;
  for (let i = 0; i < lines.length; i++) {
    const lineNo = i + 1;
    const code = stripLineComment(lines[i]);
    for (let k = 0; k < code.length; k++) {
      const ch = code[k];
      if (ch === "{") {
        if (depth === 0) {
          funcStart = lineNo > 1 && lines[i - 1].trim() && !lines[i - 1].trim().endsWith(";") && !lines[i - 1].trim().endsWith("}")
            ? lineNo - 1
            : lineNo;
        }
        depth++;
      } else if (ch === "}") {
        if (depth > 0) depth--;
        if (depth === 0 && funcStart > 0) {
          if (targetLine >= funcStart && targetLine <= lineNo) {
            return [funcStart, lineNo];
          }
          funcStart = -1;
        }
      }
    }
  }
  return [targetLine, targetLine];
}

interface VarBadge {
  name: string;
  text: string;
  detail: string;
  kind: "local" | "wave" | "now";
}

/** ソースコードのリアルタイム通過ハイライト＋変数値インライン表示＋時系列トレースログパネル。 */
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
    locals,
    localsFunc,
    peekValues,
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
      locals: s.locals,
      localsFunc: s.localsFunc,
      peekValues: s.peekValues,
      writePathHighlight: s.writePathHighlight,
      jumpTarget: s.jumpTarget,
      error: s.error,
    })),
  );

  const simRunning = useLiveStore((s) => s.sim.running);
  const simStep = useLiveStore((s) => s.sim.step);
  const liveValues = useLiveStore((s) => s.values);
  const liveWatch = useLiveStore((s) => s.watch);
  const liveInputs = useLiveStore((s) => s.inputs);
  const chartData = useWaveformStore((s) => s.chartData);

  const [filterInput, setFilterInput] = useState(funcFilter);
  const [autoScrollLog, setAutoScrollLog] = useState(true);
  const [showValues, setShowValues] = useState(true);
  const [hoverTip, setHoverTip] = useState<{ badge: VarBadge; x: number; y: number } | null>(null);
  const hoverTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);

  const scheduleHoverTip = (badge: VarBadge, el: HTMLElement) => {
    if (hoverTimerRef.current) clearTimeout(hoverTimerRef.current);
    const rect = el.getBoundingClientRect();
    const x = Math.min(window.innerWidth - 260, Math.max(8, rect.left));
    const y = Math.max(8, rect.top - 6);
    hoverTimerRef.current = setTimeout(() => {
      hoverTimerRef.current = null;
      setHoverTip({ badge, x, y });
    }, 400);
  };

  const clearHoverTip = () => {
    if (hoverTimerRef.current) {
      clearTimeout(hoverTimerRef.current);
      hoverTimerRef.current = null;
    }
    setHoverTip(null);
  };

  useEffect(() => () => {
    if (hoverTimerRef.current) clearTimeout(hoverTimerRef.current);
  }, []);
  const [logWidth, setLogWidth] = useState<number>(() => {
    try {
      const saved = Number(localStorage.getItem("sim_gui_trace_log_width"));
      if (Number.isFinite(saved) && saved >= 160 && saved <= 640) return saved;
    } catch { /* ignore */ }
    return 280;
  });

  const lineRefs = useRef<Record<number, HTMLDivElement | null>>({});
  const logEndRef = useRef<HTMLDivElement | null>(null);
  const bodyRef = useRef<HTMLDivElement>(null);
  const logPanelRef = useRef<HTMLDivElement>(null);
  const logResizerRef = useRef<HTMLDivElement>(null);
  const isResizingLog = useRef(false);
  const logWidthRef = useRef(logWidth);
  logWidthRef.current = logWidth;

  useEffect(() => setFilterInput(funcFilter), [funcFilter]);

  useEffect(() => {
    const onMove = (e: MouseEvent) => {
      if (!isResizingLog.current || !bodyRef.current || !logPanelRef.current) return;
      const rect = bodyRef.current.getBoundingClientRect();
      let next = Math.round(rect.right - e.clientX);
      if (next < 160) next = 160;
      const maxW = Math.min(640, Math.max(200, Math.round(rect.width - 220)));
      if (next > maxW) next = maxW;
      logWidthRef.current = next;
      logPanelRef.current.style.width = `${next}px`;
    };
    const onUp = () => {
      if (!isResizingLog.current) return;
      isResizingLog.current = false;
      document.body.style.cursor = "default";
      logResizerRef.current?.classList.remove("bg-blue-500");
      setLogWidth(logWidthRef.current);
      try { localStorage.setItem("sim_gui_trace_log_width", String(logWidthRef.current)); } catch { /* ignore */ }
    };
    document.addEventListener("mousemove", onMove);
    document.addEventListener("mouseup", onUp);
    return () => {
      document.removeEventListener("mousemove", onMove);
      document.removeEventListener("mouseup", onUp);
    };
  }, []);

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

  // 表示中ソースに含まれる一意な C 識別子（最大 512 件、チャンク分割して /api/peek 照会）
  const fileIdentifiers = useMemo(() => {
    if (!currentSource || currentSource.error) return [];
    const seen = new Set<string>();
    for (const line of currentSource.lines) {
      const code = stripLineComment(line);
      const re = new RegExp(IDENT_RE.source, "g");
      let m: RegExpExecArray | null;
      while ((m = re.exec(code)) !== null) {
        const id = m[0];
        if (C_KEYWORDS.has(id) || isMemberAccess(code, m.index)) continue;
        seen.add(id);
        if (seen.size >= 512) break;
      }
      if (seen.size >= 512) break;
    }
    return Array.from(seen);
  }, [currentSource]);

  // 停止中関数本体の行範囲 [startLine, endLine]（停止中ファイルを表示しているときのみ）
  const pausedFuncRange = useMemo<[number, number] | null>(() => {
    if (!debug.paused || selectedFileId !== debug.fileId || !currentSource || currentSource.error) return null;
    return findEnclosingFunctionRange(currentSource.lines, debug.line);
  }, [debug.paused, debug.fileId, debug.line, selectedFileId, currentSource]);

  // 一時停止・ブレーク停止・ステップ変化時に /api/peek を取得
  // - 連続実行再開時は古い停止時 peek キャッシュを無効化し、最新の監視値 (liveValues) を隠さない
  // - 停止中関数内の識別子 (file/func@name) を先頭に優先配置し、128 件超でもチャンク分割して照会
  useEffect(() => {
    if (!showValues || (simRunning && !debug.paused)) {
      useTraceStore.getState().clearPeek();
      return;
    }
    if (fileIdentifiers.length === 0) return;
    const scopeFile = currentSource?.path
      ? currentSource.path.replace(/\\/g, "/")
      : currentSource?.name
        ? baseFileName(currentSource.name)
        : undefined;
    const funcNames: string[] = [];
    if (pausedFuncRange && debug.func && currentSource && !currentSource.error) {
      const funcSeen = new Set<string>();
      for (let ln = pausedFuncRange[0]; ln <= pausedFuncRange[1]; ln++) {
        const line = currentSource.lines[ln - 1];
        if (!line) continue;
        const code = stripLineComment(line);
        const re = new RegExp(IDENT_RE.source, "g");
        let m: RegExpExecArray | null;
        while ((m = re.exec(code)) !== null) {
          const id = m[0];
          if (C_KEYWORDS.has(id) || funcSeen.has(id) || isMemberAccess(code, m.index)) continue;
          funcSeen.add(id);
          funcNames.push(scopeFile ? `${scopeFile}/${debug.func}@${id}` : `${debug.func}@${id}`);
        }
      }
    }
    const names = [...funcNames, ...fileIdentifiers];
    const scope = { file: scopeFile };
    void useTraceStore.getState().refreshPeek(live.api, names, scope);
  }, [showValues, fileIdentifiers, simRunning, simStep, debug.paused, debug.fileId, debug.line, debug.func, selectedFileId, pausedFuncRange, currentSource, live.api]);

  // ブレーク停止時にローカル変数も確実に取得
  useEffect(() => {
    if (!debug.paused) return;
    void useTraceStore.getState().refreshLocals(live.api);
  }, [debug.paused, debug.fileId, debug.line, live.api]);

  // 変数名 -> 表示情報（ファイル全体の varMap と、関数行範囲ごとの scopedMaps を分離）
  const { varMap, scopedMaps } = useMemo(() => {
    const map = new Map<string, VarBadge>();
    const byFunc = new Map<string, { range: [number, number]; map: Map<string, VarBadge> }>();
    const curFile = currentSource?.path || currentSource?.name;
    const curLines = currentSource && !currentSource.error ? currentSource.lines : null;

    const getFuncMap = (funcName: string): Map<string, VarBadge> | null => {
      const existing = byFunc.get(funcName);
      if (existing) return existing.map;
      let range: [number, number] | null = null;
      if (pausedFuncRange && debug.func === funcName) range = pausedFuncRange;
      else if (curLines) range = findFunctionRangeByName(curLines, funcName);
      if (!range) return null;
      const entry = { range, map: new Map<string, VarBadge>() };
      byFunc.set(funcName, entry);
      return entry.map;
    };

    // 波形上の短縮系列名 -> 元の監視名（例: "g_count" -> "a.c/g_count"）への逆マップ
    const seriesToRaw = new Map<string, string>();
    for (const [raw, short] of watchedSeriesNames({ watch: liveWatch, inputs: liveInputs })) {
      seriesToRaw.set(short, raw);
    }

    // 1. 現在値 (/api/peek) — "file/func@name" / "func@name" 形式の関数内 static は該当関数の範囲専用マップへ入れる
    for (const [name, pv] of Object.entries(peekValues)) {
      const txt = formatNum(pv.value);
      if (name.includes("@")) {
        const parsed = parseSignalScope(name, curFile);
        if (parsed?.func && debug.paused && selectedFileId === debug.fileId && debug.func === parsed.func) {
          const fm = getFuncMap(parsed.func);
          if (fm) {
            fm.set(parsed.ident, {
              name: parsed.ident,
              text: txt,
              detail: `${name} = ${txt}${pv.type ? ` (${pv.type})` : ""} [関数内 static]`,
              kind: "now",
            });
          }
        }
        continue;
      }
      map.set(name, {
        name,
        text: txt,
        detail: `${name} = ${txt}${pv.type ? ` (${pv.type})` : ""} [現在値]`,
        kind: "now",
      });
    }
    // 監視変数の最新値で補完（関数内 static を含む）
    for (const [name, v] of Object.entries(liveValues)) {
      if (v === null || v === undefined) continue;
      const parsed = parseSignalScope(name, curFile);
      if (!parsed) continue;
      const txt = typeof v === "number" ? formatNum(v) : String(v);
      const badge: VarBadge = {
        name: parsed.ident,
        text: txt,
        detail: `${name} = ${txt} [現在値]`,
        kind: "now",
      };
      if (parsed.func) {
        const fm = getFuncMap(parsed.func);
        if (fm && !fm.has(parsed.ident)) fm.set(parsed.ident, badge);
      } else if (!map.has(parsed.ident)) {
        map.set(parsed.ident, badge);
      }
    }
    // 2. 逆引き履歴選択中なら、波形記録の該当ステップ値を上書き（関数内 static も該当関数範囲へ上書き）
    // LiveRecord.toChartData() はシミュレータのステップ番号 s を s + 1 として格納する
    if (writePathHighlight && chartData && chartData.steps.length > 0) {
      const targetCycle = writePathHighlight.cycle;
      const idx = chartData.steps.indexOf(targetCycle + 1);
      if (idx >= 0) {
        for (const [sig, arr] of Object.entries(chartData.seriesMap)) {
          const val = arr[idx];
          if (val === null || val === undefined) continue;
          const rawName = seriesToRaw.get(sig) ?? sig;
          const parsed = parseSignalScope(rawName, curFile);
          if (!parsed) continue;
          const txt = formatNum(val);
          const badge: VarBadge = {
            name: parsed.ident,
            text: txt,
            detail: `${rawName} = ${txt} [波形 #${targetCycle}]`,
            kind: "wave",
          };
          if (parsed.func) {
            const fm = getFuncMap(parsed.func);
            if (fm) fm.set(parsed.ident, badge);
          } else {
            map.set(parsed.ident, badge);
          }
        }
      }
    }
    // 3. ブレーク停止中の自動ローカル変数・引数（停止中関数と localsFunc が一致するときのみ最優先）
    if (pausedFuncRange && locals.length > 0 && (!localsFunc || !debug.func || localsFunc === debug.func)) {
      const fm = getFuncMap(debug.func || localsFunc || "__paused__");
      if (fm) {
        for (const loc of locals) {
          const role = loc.isParam ? "引数" : "ローカル";
          const hexPart = loc.hex ? ` (${loc.hex})` : "";
          const typePart = loc.type ? ` / ${loc.type}` : "";
          fm.set(loc.name, {
            name: loc.name,
            text: loc.text,
            detail: `${loc.name} = ${loc.text}${hexPart} [${role}${typePart}]`,
            kind: "local",
          });
        }
      }
    }
    return { varMap: map, scopedMaps: Array.from(byFunc.values()) };
  }, [peekValues, liveValues, liveWatch, liveInputs, writePathHighlight, chartData, debug.paused, debug.fileId, debug.func, selectedFileId, pausedFuncRange, locals, localsFunc, currentSource]);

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

  const renderCodeWithHover = (text: string, lineNo: number): { node: React.ReactNode; badges: VarBadge[] } => {
    if (!showValues || (varMap.size === 0 && scopedMaps.length === 0) || !text) {
      return { node: text || " ", badges: [] };
    }
    const lineScoped = scopedMaps.find((s) => lineNo >= s.range[0] && lineNo <= s.range[1])?.map;
    const commentIdx = text.indexOf("//");
    const codePart = commentIdx >= 0 ? text.slice(0, commentIdx) : text;
    const commentPart = commentIdx >= 0 ? text.slice(commentIdx) : "";
    const parts: React.ReactNode[] = [];
    const seen = new Set<string>();
    const badges: VarBadge[] = [];
    let last = 0;
    const re = new RegExp(IDENT_RE.source, "g");
    let m: RegExpExecArray | null;
    while ((m = re.exec(codePart)) !== null) {
      const tok = m[0];
      if (isMemberAccess(codePart, m.index)) continue;
      const badge = lineScoped?.get(tok) ?? varMap.get(tok);
      if (!badge) continue;
      if (m.index > last) parts.push(codePart.slice(last, m.index));
      parts.push(
        <span
          key={m.index}
          className={cn(
            "underline decoration-dotted underline-offset-2 rounded-sm transition-colors",
            badge.kind === "local"
              ? "decoration-purple-500/80 dark:decoration-purple-400/80 hover:bg-purple-200/70 dark:hover:bg-purple-800/60"
              : badge.kind === "wave"
                ? "decoration-cyan-500/80 dark:decoration-cyan-400/80 hover:bg-cyan-200/70 dark:hover:bg-cyan-800/60"
                : "decoration-sky-500/70 dark:decoration-sky-400/70 hover:bg-sky-200/60 dark:hover:bg-sky-800/60",
          )}
          onMouseEnter={(e) => scheduleHoverTip(badge, e.currentTarget)}
          onMouseLeave={clearHoverTip}
        >
          {tok}
        </span>,
      );
      if (!seen.has(tok)) {
        seen.add(tok);
        badges.push(badge);
      }
      last = m.index + tok.length;
    }
    if (parts.length === 0) return { node: text, badges: [] };
    if (last < codePart.length) parts.push(codePart.slice(last));
    if (commentPart) parts.push(commentPart);
    return { node: parts, badges };
  };

  return (
    <div className="flex flex-col h-full bg-white dark:bg-slate-900 border-t border-gray-300 dark:border-slate-700 text-xs">
      <div className="flex flex-wrap items-center gap-1.5 px-2 py-1 bg-slate-100 dark:bg-slate-800 border-b border-gray-300 dark:border-slate-700">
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
          className="px-1.5 py-0.5 rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-800 max-w-[200px]"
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

        <button
          type="button"
          className={cn(
            "flex items-center gap-1 px-1.5 py-0.5 rounded border transition-colors",
            showValues
              ? "bg-sky-100 dark:bg-sky-900/50 text-sky-800 dark:text-sky-200 border-sky-300 dark:border-sky-700 font-bold"
              : "bg-white dark:bg-slate-800 text-gray-600 dark:text-gray-300 border-gray-300 dark:border-slate-600 hover:bg-gray-100",
          )}
          onClick={() => setShowValues((v) => !v)}
          title="コード行末への変数値インライン表示とホバー詳細の ON/OFF"
        >
          <Eye size={12} /> 値表示
        </button>

        <label className="flex items-center gap-1 cursor-pointer select-none">
          <input
            type="checkbox"
            checked={onlyLastCycle}
            onChange={(e) => useTraceStore.getState().setOnlyLastCycle(e.target.checked)}
          />
          直近周期のみ
        </label>

        <label className="flex items-center gap-1">
          関数
          <input
            type="text"
            value={filterInput}
            placeholder="例: main"
            onChange={(e) => setFilterInput(e.target.value)}
            onBlur={commitFilter}
            onKeyDown={(e) => { if (e.key === "Enter") commitFilter(); }}
            className="px-1.5 py-0.5 w-24 rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-800"
          />
        </label>

        <button
          className="flex items-center gap-1 px-1.5 py-0.5 rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-800 hover:bg-gray-100 dark:hover:bg-slate-700"
          onClick={() => void useTraceStore.getState().clearTrace(live.api)}
          title="通過履歴とログをクリア"
        >
          <Trash2 size={12} /> クリア
        </button>

        <div className="flex items-center gap-1 pl-1.5 border-l border-gray-300 dark:border-slate-600">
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
            書換パス: {writePathHighlight.varName} #{writePathHighlight.cycle} ({writePathHighlight.cycleLines.length}行)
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

        {error && <span className="text-red-600 dark:text-red-400 truncate max-w-[260px]" title={error}>{error}</span>}

        <button
          className="ml-auto p-0.5 rounded text-gray-500 hover:text-gray-800 dark:hover:text-gray-200 hover:bg-gray-200 dark:hover:bg-slate-700"
          onClick={() => useTraceStore.getState().setPanelOpen(false)}
          title="ソーストレースパネルを閉じる"
          aria-label="ソーストレースパネルを閉じる"
        >
          <X size={14} />
        </button>
      </div>

      {/* ブレーク停止中の自動ローカル変数バー */}
      {showValues && debug.paused && locals.length > 0 && (
        <div className="flex flex-wrap items-center gap-1.5 px-2 py-1 bg-purple-50/80 dark:bg-purple-950/40 border-b border-purple-200 dark:border-purple-800 text-[11px] font-mono">
          <span className="font-sans font-bold text-purple-800 dark:text-purple-200">
            ローカル ({localsFunc || debug.func}):
          </span>
          {locals.map((loc) => (
            <span
              key={loc.name}
              className="inline-flex items-center gap-1 px-1.5 py-0.2 rounded bg-purple-100 dark:bg-purple-900/60 text-purple-900 dark:text-purple-100 border border-purple-200 dark:border-purple-700"
              title={`${loc.isParam ? "引数" : "ローカル変数"}${loc.type ? ` (${loc.type})` : ""}${loc.hex ? ` / ${loc.hex}` : ""}`}
            >
              <span className="font-semibold">{loc.name}</span>
              <span className="text-purple-600 dark:text-purple-300">=</span>
              <span>{loc.text}</span>
            </span>
          ))}
        </div>
      )}

      <div ref={bodyRef} className="flex flex-1 min-h-0 overflow-hidden">
        {/* 左: ソースコードビューア */}
        <div className="flex-1 min-w-0 overflow-auto font-mono text-[12px] leading-5">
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
                const { node: codeNode, badges } = renderCodeWithHover(text, lineNo);
                return (
                  <div
                    key={lineNo}
                    ref={(el) => { lineRefs.current[lineNo] = el; }}
                    className={cn(
                      "flex items-baseline pl-1 pr-2 whitespace-pre",
                      isPausedHere
                        ? "bg-amber-200 dark:bg-amber-700/70 font-semibold"
                        : isWriteHere
                          ? "bg-rose-200 dark:bg-rose-800/80 border-l-2 border-rose-600 font-semibold"
                          : isWritePath
                            ? "bg-cyan-100 dark:bg-cyan-900/60 border-l-2 border-cyan-500"
                            : writePathHighlight
                              ? ""
                              : lineBgClass(lineNo),
                      isJump && "ring-1 ring-inset ring-blue-500",
                    )}
                  >
                    <button
                      type="button"
                      className="w-3.5 text-center text-[10px] select-none shrink-0 hover:bg-red-100 dark:hover:bg-red-900/40 rounded"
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
                    <span className="w-7 pr-1 text-right text-[11px] select-none text-gray-400 dark:text-gray-500 shrink-0">
                      {lineNo}
                    </span>
                    <span
                      className="w-8 pr-1.5 mr-1.5 text-right select-none text-[10px] text-emerald-700 dark:text-emerald-300 border-r border-gray-200/80 dark:border-slate-700/80 shrink-0"
                      title={info ? `直近周期: ${info.hits}回 / 累積: ${info.totalHits}回 (最終周期 #${info.lastCycle})` : undefined}
                    >
                      {info ? (info.hits > 0 ? `+${info.hits}` : `${info.totalHits}`) : ""}
                    </span>
                    <span className="text-gray-800 dark:text-gray-100">{codeNode}</span>
                    {badges.length > 0 && (
                      <span className="ml-3 inline-flex items-center gap-1 select-none">
                        {badges.slice(0, 4).map((b) => (
                          <span
                            key={b.name}
                            onMouseEnter={(e) => scheduleHoverTip(b, e.currentTarget)}
                            onMouseLeave={clearHoverTip}
                            className={cn(
                              "px-1 rounded text-[10px] leading-4",
                              b.kind === "local"
                                ? "bg-purple-100/90 dark:bg-purple-900/60 text-purple-800 dark:text-purple-200"
                                : b.kind === "wave"
                                  ? "bg-cyan-100/90 dark:bg-cyan-900/60 text-cyan-800 dark:text-cyan-200"
                                  : "bg-sky-100/80 dark:bg-sky-900/40 text-sky-800 dark:text-sky-200",
                            )}
                          >
                            {b.name}={b.text}
                          </span>
                        ))}
                        {badges.length > 4 && (
                          <span className="text-[10px] text-gray-400">+{badges.length - 4}</span>
                        )}
                      </span>
                    )}
                  </div>
                );
              })}
            </div>
          )}
        </div>

        {/* 左右リサイズハンドル */}
        <div
          ref={logResizerRef}
          onMouseDown={(e) => {
            isResizingLog.current = true;
            document.body.style.cursor = "col-resize";
            logResizerRef.current?.classList.add("bg-blue-500");
            e.preventDefault();
          }}
          className="w-1 bg-[#e0e0e0] dark:bg-gray-700 hover:bg-blue-500 cursor-col-resize z-40 transition-colors shrink-0"
          title="ドラッグしてソースコードと時系列トレースログの幅を変更"
        />

        {/* 右: 時系列トレースログ */}
        <div
          ref={logPanelRef}
          style={{ width: `${logWidth}px` }}
          className="flex flex-col shrink-0 bg-slate-50/60 dark:bg-slate-800/40"
        >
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
                  <span className="text-gray-400 w-9 shrink-0">#{ev.cycle}</span>
                  <span className="text-blue-700 dark:text-blue-300 truncate max-w-[95px]">{ev.func || "-"}</span>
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

      {hoverTip && (
        <div
          style={{ left: hoverTip.x, top: hoverTip.y, transform: "translateY(-100%)" }}
          className="fixed z-[9999] pointer-events-none px-2 py-1 rounded shadow-lg border text-[11px] font-mono whitespace-nowrap bg-slate-900/95 text-slate-100 border-slate-700 dark:bg-slate-800 dark:border-slate-600"
        >
          {hoverTip.badge.detail}
        </div>
      )}
    </div>
  );
}
