import { create } from "zustand";
import type { SimInfo, SimState } from "./api";
import { DEFAULT_LAYOUT, type InputItem, type WatchItem } from "./persist";

export type LiveMode = "detecting" | "live" | "offline";

export interface LiveSimState extends SimState {
  periodMs: number;
  func: string;
}

export interface LiveHover { timeMs: number; values: Record<string, number> }

export interface LiveStoreState {
  mode: LiveMode;
  info: SimInfo | null;
  /** SSE がつながっているか */
  connected: boolean;
  sim: LiveSimState;
  /** サーバが今監視している名前（hello で届く） */
  serverWatch: string[];
  watchErrors: Record<string, string>;
  inputs: InputItem[];
  layoutRevision: number;
  watch: WatchItem[];
  windowSize: number;
  maxSamples: number;
  /** 監視変数の最新値（数百 ms ごとにまとめて更新する） */
  values: Record<string, number | null>;
  /** 古い標本の破棄で index がずれるため、時刻と生の値を保持する。 */
  hover: LiveHover | null;
  lastError: string | null;
}

export const initialLiveState: LiveStoreState = {
  mode: "detecting",
  info: null,
  connected: false,
  sim: { initStale: false, needReset: false, running: false, step: 0, speed: 1, holds: [], overrun: false, pending: [], error: "", periodMs: 5, func: "" },
  serverWatch: [],
  watchErrors: {},
  inputs: DEFAULT_LAYOUT.inputs,
  layoutRevision: 0,
  watch: DEFAULT_LAYOUT.watch,
  windowSize: DEFAULT_LAYOUT.windowSize,
  maxSamples: DEFAULT_LAYOUT.maxSamples,
  values: {},
  hover: null,
  lastError: null,
};

export const useLiveStore = create<LiveStoreState>(() => ({ ...initialLiveState }));

export const isLive = () => useLiveStore.getState().mode === "live";

/** App のライブ描画と計測表で共有する実行中の判定。 */
export const selectLiveRunning = (s: { mode: LiveMode; sim: { running: boolean } }): boolean =>
  s.mode === "live" && s.sim.running;
