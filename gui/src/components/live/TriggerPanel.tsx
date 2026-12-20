import { useEffect, useState } from "react";
import { Plus, Trash2, Zap } from "lucide-react";
import type { TriggerCond, TriggerOp } from "../../live/api";
import { liveController } from "../../live/controller";
import { useLiveStore } from "../../live/liveStore";
import { cn } from "../../utils/helpers";

const OPS: { value: TriggerOp; label: string }[] = [
  { value: "==", label: "==" },
  { value: "!=", label: "!=" },
  { value: ">", label: ">" },
  { value: ">=", label: ">=" },
  { value: "<", label: "<" },
  { value: "<=", label: "<=" },
  { value: "changed", label: "変化" },
];

const field = "px-1.5 py-0.5 text-xs rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-800";

export function TriggerPanel() {
  const live = liveController();
  const triggerStatus = useLiveStore((s) => s.sim.trigger);
  const [enabled, setEnabled] = useState(false);
  const [mode, setMode] = useState<"and" | "or">("and");
  const [postSteps, setPostSteps] = useState(0);
  const [conditions, setConditions] = useState<TriggerCond[]>([]);
  const [error, setError] = useState<string | null>(null);
  const [saving, setSaving] = useState(false);

  useEffect(() => {
    void live.api.getTriggers().then((cfg) => {
      setEnabled(cfg.enabled);
      setMode(cfg.mode);
      setPostSteps(cfg.postSteps);
      setConditions(cfg.conditions);
    }).catch(() => {});
  }, [live.api]);

  const apply = async (next?: { enabled?: boolean; mode?: "and" | "or"; postSteps?: number; conditions?: TriggerCond[] }) => {
    setSaving(true);
    setError(null);
    try {
      const payload = {
        enabled: next?.enabled ?? enabled,
        mode: next?.mode ?? mode,
        postSteps: next?.postSteps ?? postSteps,
        conditions: (next?.conditions ?? conditions).filter((c) => c.name.trim() !== ""),
      };
      const res = await live.api.setTriggers(payload);
      setEnabled(res.enabled);
      setMode(res.mode);
      setPostSteps(res.postSteps);
      setConditions(res.conditions);
    } catch (e) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setSaving(false);
    }
  };

  return (
    <div className="flex flex-col gap-2 text-xs">
      <div className="flex flex-wrap items-center gap-2">
        <label className="flex items-center gap-1 font-bold cursor-pointer select-none">
          <input
            type="checkbox"
            checked={enabled}
            onChange={(e) => {
              const v = e.target.checked;
              setEnabled(v);
              void apply({ enabled: v });
            }}
          />
          <Zap size={12} className={enabled ? "text-amber-500" : "text-gray-400"} /> トリガ有効
        </label>
        <select
          className={field}
          value={mode}
          onChange={(e) => {
            const v = e.target.value === "or" ? "or" : "and";
            setMode(v);
            void apply({ mode: v });
          }}
          title="複数条件の組み合わせ"
        >
          <option value="and">すべて成立 (AND)</option>
          <option value="or">いずれか成立 (OR)</option>
        </select>
      </div>

      <label className="flex items-center gap-1.5 text-gray-600 dark:text-gray-300">
        成立後の追加実行
        <input
          type="number"
          min={0}
          max={100000}
          className={cn(field, "w-16")}
          value={postSteps}
          onChange={(e) => setPostSteps(Math.max(0, Math.floor(Number(e.target.value) || 0)))}
        />
        周期（0 = 即停止）
      </label>

      {triggerStatus?.fired && (
        <div className="px-2 py-1 rounded bg-amber-100 dark:bg-amber-900/50 text-amber-900 dark:text-amber-200 font-bold">
          {triggerStatus.summary || `ステップ ${triggerStatus.firedStep} でトリガ成立`}
        </div>
      )}

      <div className="flex flex-col gap-1">
        {conditions.map((c, idx) => (
          <div key={idx} className="flex items-center gap-1">
            <input
              type="text"
              placeholder="変数名"
              className={cn(field, "flex-1 min-w-0")}
              value={c.name}
              onChange={(e) => {
                const next = conditions.slice();
                next[idx] = { ...c, name: e.target.value };
                setConditions(next);
              }}
            />
            <select
              className={field}
              value={c.op}
              onChange={(e) => {
                const next = conditions.slice();
                next[idx] = { ...c, op: e.target.value as TriggerOp };
                setConditions(next);
              }}
            >
              {OPS.map((o) => <option key={o.value} value={o.value}>{o.label}</option>)}
            </select>
            {c.op !== "changed" && (
              <input
                type="number"
                className={cn(field, "w-16")}
                value={c.value}
                onChange={(e) => {
                  const next = conditions.slice();
                  next[idx] = { ...c, value: Number(e.target.value) || 0 };
                  setConditions(next);
                }}
              />
            )}
            <button
              type="button"
              className="p-0.5 text-gray-400 hover:text-red-500"
              onClick={() => setConditions(conditions.filter((_, i) => i !== idx))}
              aria-label="条件を削除"
            >
              <Trash2 size={13} />
            </button>
          </div>
        ))}
      </div>

      <div className="flex items-center gap-1.5">
        <button
          type="button"
          className="flex items-center gap-1 px-2 py-0.5 rounded border border-gray-300 dark:border-slate-600 bg-white dark:bg-slate-800 hover:bg-gray-100 dark:hover:bg-slate-700"
          onClick={() => setConditions([...conditions, { name: "", op: "==", value: 0 }])}
        >
          <Plus size={12} /> 条件追加
        </button>
        <button
          type="button"
          disabled={saving}
          className="ml-auto px-2.5 py-0.5 rounded bg-blue-600 text-white font-bold hover:bg-blue-700 disabled:opacity-40"
          onClick={() => void apply()}
        >
          適用
        </button>
      </div>

      {error && <div className="text-red-600 dark:text-red-400">{error}</div>}
    </div>
  );
}
