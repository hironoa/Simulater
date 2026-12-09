import { formatPhysical, toPhysical } from "./helpers";

/** 停止中と実行中の計測表で同じ換算・状態名の書式を使う。 */
export function formatMeasureValue(raw: number, conv: { lsb: number; offset: number }, stateName?: string): string {
  const text = String(formatPhysical(toPhysical(raw, conv), conv));
  return stateName === undefined ? text : `${text} (${stateName})`;
}
