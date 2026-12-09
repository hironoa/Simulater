import type { LiveRecord } from "./liveRecord";
import type { LiveHover } from "./liveStore";

/** 表の更新は100msに1回まで。同じ標本時刻なら書き込まない。 */
export function shouldWriteLiveHover(lastWrite: number | null, now: number, previousTimeMs: number | null, timeMs: number): boolean {
  return previousTimeMs !== timeMs && (lastWrite === null || now - lastWrite >= 100);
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
