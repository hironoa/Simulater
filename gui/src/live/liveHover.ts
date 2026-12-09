import type { LiveRecord } from "./liveRecord";
import type { LiveHover } from "./liveStore";

/** 表の更新は100msに1回まで。時刻が変わった更新は間引いても後で再試行する。 */
export function getLiveHoverWriteAction(lastWrite: number | null, now: number, previousTimeMs: number | null, timeMs: number): "write" | "retry" | "none" {
  if (previousTimeMs === timeMs) return "none";
  return lastWrite === null || now - lastWrite >= 100 ? "write" : "retry";
}

/** 描画が選んだ index はここだけで使い、標本が捨てられても変わらない値を渡す。 */
export function readLiveHover(record: LiveRecord, cursor: { index: number; timeMs: number }): LiveHover {
  const values: Record<string, number> = {};
  for (const name of record.getNames()) {
    const raw = record.column(name)?.[cursor.index];
    if (raw !== undefined && !Number.isNaN(raw)) values[name] = raw;
  }
  return { timeMs: cursor.timeMs, values };
}
