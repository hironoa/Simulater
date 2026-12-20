import { create } from "zustand";
import type { BreakpointLoc, DebugAction, DebugState, LocalVarValue, PathStep, PeekValue, SimApi, SourceFileInfo, TraceEvent, TraceHit } from "./api";
import type { TraceMessage } from "./stream";

export const EMPTY_DEBUG: DebugState = { paused: false, fileId: -1, line: 0, func: "", reason: "" };

export interface LoadedSource {
  name: string;
  path?: string;
  encoding?: string;
  lines: string[];
  error?: string;
}

export interface TraceStoreState {
  panelOpen: boolean;
  supported: boolean;
  files: SourceFileInfo[];
  selectedFileId: number | null;
  sources: Record<number, LoadedSource>;
  enabled: boolean;
  funcFilter: string;
  onlyLastCycle: boolean;
  hits: TraceHit[];
  events: TraceEvent[];
  latestSeq: number;
  debug: DebugState;
  breakpoints: BreakpointLoc[];
  locals: LocalVarValue[];
  localsFunc: string;
  peekValues: Record<string, PeekValue>;
  writePathHighlight: { seq: number; cycle: number; varName: string; writeFileId: number; writeLine: number; cycleLines: PathStep[] } | null;
  waveformClickedCycle: { cycle: number; token: number } | null;
  jumpTarget: { fileId: number; line: number; token: number } | null;
  error: string | null;

  setPanelOpen: (open: boolean, api?: SimApi) => void;
  setOnlyLastCycle: (onlyLast: boolean) => void;
  setWritePathHighlight: (hl: TraceStoreState["writePathHighlight"]) => void;
  setWaveformClickedCycle: (cycle: number) => void;
  loadFiles: (api: SimApi) => Promise<void>;
  selectFile: (api: SimApi, fileId: number) => Promise<void>;
  setEnabled: (api: SimApi, enabled: boolean) => Promise<void>;
  setFuncFilter: (api: SimApi, funcFilter: string) => Promise<void>;
  clearTrace: (api: SimApi) => Promise<void>;
  toggleBreakpoint: (api: SimApi, fileId: number, line: number) => Promise<void>;
  sendDebugAction: (api: SimApi, action: DebugAction) => Promise<void>;
  refreshState: (api: SimApi, resetSeq?: boolean) => Promise<void>;
  refreshLocals: (api: SimApi) => Promise<void>;
  refreshPeek: (api: SimApi, names: string[], scope?: { file?: string; func?: string }) => Promise<void>;
  clearPeek: () => void;
  onTraceSignal: (api: SimApi, msg: TraceMessage) => void;
  jumpTo: (api: SimApi, fileId: number, line: number) => void;
}

const MAX_CLIENT_EVENTS = 2000;
let pollTimer: ReturnType<typeof setTimeout> | null = null;
let pollBusy = false;
let pollAgain = false;
let peekReqSeq = 0;
let localsReqSeq = 0;

export const useTraceStore = create<TraceStoreState>((set, get) => ({
  panelOpen: false,
  supported: false,
  files: [],
  selectedFileId: null,
  sources: {},
  enabled: false,
  funcFilter: "",
  onlyLastCycle: false,
  hits: [],
  events: [],
  latestSeq: 0,
  debug: EMPTY_DEBUG,
  breakpoints: [],
  locals: [],
  localsFunc: "",
  peekValues: {},
  writePathHighlight: null,
  waveformClickedCycle: null,
  jumpTarget: null,
  error: null,

  setPanelOpen: (open, api) => {
    set({ panelOpen: open });
    if (open && api) {
      void get().loadFiles(api);
      void get().refreshState(api, true);
    }
  },

  setOnlyLastCycle: (onlyLast) => set({ onlyLastCycle: onlyLast }),

  setWritePathHighlight: (hl) => set({ writePathHighlight: hl }),

  setWaveformClickedCycle: (cycle) =>
    set((s) => ({ waveformClickedCycle: { cycle, token: (s.waveformClickedCycle?.token ?? 0) + 1 } })),

  loadFiles: async (api) => {
    try {
      const res = await api.sourceFiles();
      const prevId = get().selectedFileId;
      const firstAvail = res.files.find((f) => f.available)?.id ?? res.files[0]?.id ?? null;
      const nextId = prevId !== null && res.files.some((f) => f.id === prevId) ? prevId : firstAvail;
      set({ supported: res.supported, files: res.files, selectedFileId: nextId, error: null });
      if (nextId !== null) void get().selectFile(api, nextId);
    } catch (e) {
      set({ error: e instanceof Error ? e.message : String(e) });
    }
  },

  selectFile: async (api, fileId) => {
    const prevId = get().selectedFileId;
    if (prevId !== fileId) {
      peekReqSeq++;
      set({ selectedFileId: fileId, peekValues: {} });
    } else {
      set({ selectedFileId: fileId });
    }
    if (get().sources[fileId]) return;
    const info = get().files.find((f) => f.id === fileId);
    try {
      const res = await api.sourceContent(fileId);
      const lines = res.content.replace(/\r\n/g, "\n").replace(/\r/g, "\n").split("\n");
      set((s) => ({ sources: { ...s.sources, [fileId]: { name: res.name, path: res.path, encoding: res.encoding, lines } } }));
    } catch (e) {
      set((s) => ({
        sources: {
          ...s.sources,
          [fileId]: {
            name: info?.name ?? `#${fileId}`,
            lines: [],
            error: e instanceof Error ? e.message : String(e),
          },
        },
      }));
    }
  },

  setEnabled: async (api, enabled) => {
    try {
      const res = await api.traceConfig({ enabled });
      set({ enabled: res.enabled, funcFilter: res.funcFilter, error: null });
      void get().refreshState(api, true);
    } catch (e) {
      set({ error: e instanceof Error ? e.message : String(e) });
    }
  },

  setFuncFilter: async (api, funcFilter) => {
    try {
      const res = await api.traceConfig({ funcFilter, clear: true });
      set({ enabled: res.enabled, funcFilter: res.funcFilter, events: [], latestSeq: 0, error: null });
      void get().refreshState(api, true);
    } catch (e) {
      set({ error: e instanceof Error ? e.message : String(e) });
    }
  },

  clearTrace: async (api) => {
    try {
      await api.traceConfig({ clear: true });
      set({ hits: [], events: [], latestSeq: 0, error: null });
    } catch (e) {
      set({ error: e instanceof Error ? e.message : String(e) });
    }
  },

  toggleBreakpoint: async (api, fileId, line) => {
    const exists = get().breakpoints.some((b) => b.fileId === fileId && b.line === line);
    try {
      const res = await api.setBreakpoint(fileId, line, !exists);
      set({ breakpoints: res.breakpoints, debug: res.debug, error: null });
    } catch (e) {
      set({ error: e instanceof Error ? e.message : String(e) });
    }
  },

  sendDebugAction: async (api, action) => {
    localsReqSeq++;
    try {
      const res = await api.debugAction(action);
      set({ debug: res.debug, ...(res.debug.paused ? {} : { locals: [], localsFunc: "" }), error: null });
      void get().refreshState(api, false);
    } catch (e) {
      set({ error: e instanceof Error ? e.message : String(e) });
    }
  },

  refreshState: async (api, resetSeq = false) => {
    if (pollBusy) {
      pollAgain = true;
      return;
    }
    pollBusy = true;
    try {
      let afterSeq = resetSeq ? 0 : get().latestSeq;
      let res = await api.traceState(afterSeq, false);
      const collected = [...res.events];
      for (let page = 0; page < 20 && res.events.length >= 500 && res.latestSeq > afterSeq; page++) {
        afterSeq = res.latestSeq;
        res = await api.traceState(afterSeq, false);
        if (res.events.length > 0) collected.push(...res.events);
      }
      set((s) => {
        const merged = resetSeq ? collected : [...s.events, ...collected];
        const trimmed = merged.length > MAX_CLIENT_EVENTS ? merged.slice(merged.length - MAX_CLIENT_EVENTS) : merged;
        return {
          enabled: res.enabled,
          funcFilter: res.funcFilter,
          hits: res.hits,
          events: trimmed,
          latestSeq: res.latestSeq,
          debug: res.debug ?? s.debug,
          breakpoints: res.breakpoints ?? s.breakpoints,
          error: null,
        };
      });
      if (res.debug?.paused) {
        void get().refreshLocals(api);
      } else if (res.debug && !res.debug.paused && get().locals.length > 0) {
        localsReqSeq++;
        set({ locals: [], localsFunc: "" });
      }
    } catch (e) {
      set({ error: e instanceof Error ? e.message : String(e) });
    } finally {
      pollBusy = false;
      if (pollAgain) {
        pollAgain = false;
        void get().refreshState(api, false);
      }
    }
  },

  refreshLocals: async (api) => {
    const seq = ++localsReqSeq;
    try {
      const res = await api.locals();
      if (seq !== localsReqSeq) return;
      const curDbg = get().debug;
      if (!curDbg.paused) {
        set({ locals: [], localsFunc: "" });
        return;
      }
      set({ locals: res.paused ? res.locals : [], localsFunc: res.paused ? res.func : "" });
    } catch { /* ignore */ }
  },

  refreshPeek: async (api, names, scope) => {
    const seq = ++peekReqSeq;
    if (names.length === 0) {
      set({ peekValues: {} });
      return;
    }
    try {
      const merged: Record<string, PeekValue> = {};
      for (let i = 0; i < names.length; i += 128) {
        const chunk = names.slice(i, i + 128);
        const res = await api.peek(chunk, scope);
        if (seq !== peekReqSeq) return;
        Object.assign(merged, res.values);
      }
      if (seq !== peekReqSeq) return;
      set({ peekValues: merged });
    } catch { /* ignore */ }
  },

  clearPeek: () => {
    peekReqSeq++;
    set({ peekValues: {} });
  },

  onTraceSignal: (api, msg) => {
    const st = get();
    if (st.enabled !== msg.enabled) set({ enabled: msg.enabled });
    if (msg.debug) {
      const prevPaused = st.debug.paused;
      const prevLine = st.debug.line;
      const prevFile = st.debug.fileId;
      set({ debug: msg.debug });
      if (msg.debug.paused && (!prevPaused || msg.debug.line !== prevLine || msg.debug.fileId !== prevFile)) {
        localsReqSeq++;
        set({ locals: [], localsFunc: "" });
        if (!st.panelOpen) get().setPanelOpen(true, api);
        if (msg.debug.fileId >= 0 && msg.debug.line > 0) {
          get().jumpTo(api, msg.debug.fileId, msg.debug.line);
        }
        void get().refreshState(api, false);
        void get().refreshLocals(api);
        return;
      }
      if (!msg.debug.paused && prevPaused) {
        localsReqSeq++;
        set({ locals: [], localsFunc: "" });
      }
    }
    if (!st.panelOpen) return;
    if (msg.step === 0) {
      set({ hits: [], events: [], latestSeq: 0 });
      return;
    }
    if (pollTimer) return;
    pollTimer = setTimeout(() => {
      pollTimer = null;
      void get().refreshState(api, false);
    }, 150);
  },

  jumpTo: (api, fileId, line) => {
    void get().selectFile(api, fileId);
    set((s) => ({
      selectedFileId: fileId,
      jumpTarget: { fileId, line, token: (s.jumpTarget?.token ?? 0) + 1 },
    }));
  },
}));
