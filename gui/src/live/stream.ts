// `/api/stream`（Server-Sent Events）の取り込み。

import { parseState, type DebugState, type StateMessage } from "./api";

export type { StateMessage } from "./api";

export interface HelloMessage { periodMs?: number; func?: string; names: string[] }
export interface SamplesMessage { step0: number; names: string[]; rows: (number | null)[][] }
export interface ValuesMessage { step: number; names: string[]; values: (number | null)[] }
export interface TraceMessage { ver: number; step: number; enabled: boolean; debug?: DebugState }

export interface StreamHandlers {
  hello: (msg: HelloMessage) => void;
  samples: (msg: SamplesMessage) => void;
  state: (msg: StateMessage) => void;
  /** 監視変数の現在値（ステップは進まない。記録や波形には足さない） */
  values?: (msg: ValuesMessage) => void;
  trace?: (msg: TraceMessage) => void;
  error?: (message: string) => void;
}

const isObject = (v: unknown): v is Record<string, unknown> => !!v && typeof v === "object" && !Array.isArray(v);

/** SSE の 1 イベントを検証して該当するハンドラに渡す。壊れたメッセージは捨てて false を返す。 */
export function dispatchStreamEvent(event: string, data: string, handlers: StreamHandlers): boolean {
  let msg: unknown;
  try {
    msg = JSON.parse(data);
  } catch {
    handlers.error?.(`${event}: JSON を読めません`);
    return false;
  }
  if (!isObject(msg)) return false;
  switch (event) {
    case "hello": {
      const names = Array.isArray(msg.names) ? msg.names.map(String) : [];
      handlers.hello({
        names,
        periodMs: typeof msg.periodMs === "number" ? msg.periodMs : undefined,
        func: typeof msg.func === "string" ? msg.func : undefined,
      });
      return true;
    }
    case "samples": {
      if (typeof msg.step0 !== "number" || !Array.isArray(msg.names) || !Array.isArray(msg.rows)) {
        handlers.error?.("samples: 形式が違います");
        return false;
      }
      const rows = (msg.rows as unknown[]).filter(Array.isArray).map((row) =>
        (row as unknown[]).map((v) => (typeof v === "number" && Number.isFinite(v) ? v : null)));
      handlers.samples({ step0: msg.step0, names: msg.names.map(String), rows });
      return true;
    }
    case "values": {
      if (typeof msg.step !== "number" || !Array.isArray(msg.names) || !Array.isArray(msg.values)
        || msg.names.length !== msg.values.length) {
        handlers.error?.("values: 形式が違います");
        return false;
      }
      const values = (msg.values as unknown[]).map((v) => (typeof v === "number" && Number.isFinite(v) ? v : null));
      handlers.values?.({ step: msg.step, names: msg.names.map(String), values });
      return true;
    }
    case "state": {
      // needReset を含め、HTTP 応答と共通の規則で読む（旧サーバは false）。
      handlers.state(parseState(msg) ?? {});
      return true;
    }
    case "trace": {
      if (typeof msg.ver !== "number" || typeof msg.step !== "number") return false;
      const d = isObject(msg.debug) ? {
        paused: Boolean(msg.debug.paused),
        fileId: typeof msg.debug.fileId === "number" ? msg.debug.fileId : -1,
        line: typeof msg.debug.line === "number" ? msg.debug.line : 0,
        func: typeof msg.debug.func === "string" ? msg.debug.func : "",
        reason: typeof msg.debug.reason === "string" ? msg.debug.reason : "",
      } : undefined;
      handlers.trace?.({ ver: msg.ver, step: msg.step, enabled: Boolean(msg.enabled), debug: d });
      return true;
    }
    default:
      return false;
  }
}

export interface EventSourceLike {
  addEventListener(type: string, listener: (ev: MessageEvent) => void): void;
  close(): void;
  onopen: ((ev: Event) => void) | null;
  onerror: ((ev: Event) => void) | null;
}

/** EventSource を張る。切れたら EventSource 自身が再接続する。 */
export function openStream(
  url: string,
  handlers: StreamHandlers & { open?: () => void; lost?: () => void },
  create: (url: string) => EventSourceLike = (u) => new EventSource(u) as unknown as EventSourceLike,
) {
  const es = create(url);
  for (const type of ["hello", "samples", "state", "values", "trace"]) {
    es.addEventListener(type, (ev) => dispatchStreamEvent(type, String(ev.data), handlers));
  }
  es.onopen = () => handlers.open?.();
  es.onerror = () => handlers.lost?.();
  return () => es.close();
}
