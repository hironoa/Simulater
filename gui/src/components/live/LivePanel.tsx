import React, { useState } from "react";
import { AlertTriangle, ChevronDown, ChevronRight, PanelRightClose, PanelRightOpen } from "lucide-react";
import { VariantsPanel } from "./VariantsPanel";
import { InputPanel } from "./InputPanel";
import { VariableMonitor } from "./VariableMonitor";
import { TriggerPanel } from "./TriggerPanel";
import { WriteWatchPanel } from "./WriteWatchPanel";
import { cn } from "../../utils/helpers";
import { useLiveStore } from "../../live/liveStore";
import { useVariantsStore, variantWarning } from "../../live/variantsStore";

function Section({ title, children, keepMounted = false, defaultOpen = true }: {
  title: React.ReactNode; children: React.ReactNode; keepMounted?: boolean; defaultOpen?: boolean;
}) {
  const [open, setOpen] = useState(defaultOpen);
  return (
    <div className="border-b border-gray-200 dark:border-slate-700">
      <button className="w-full flex items-center gap-1 px-2 py-1.5 text-xs font-bold text-gray-700 dark:text-gray-200 bg-gray-100 dark:bg-slate-700/60 hover:bg-gray-200 dark:hover:bg-slate-700"
        onClick={() => setOpen(!open)}>
        {open ? <ChevronDown size={13} /> : <ChevronRight size={13} />}{title}
      </button>
      {(open || keepMounted) && <div className="p-2" hidden={!open}>{children}</div>}
    </div>
  );
}

/**
 * 仕向の節の見出し。節は既定でたたむので、選んでいる仕向と警告（仕向を選んでいない・仕向ファイルを読めない）を見出しに出す。
 */
function VariantsTitle() {
  const selected = useVariantsStore(s => s.doc.selected);
  const error = useVariantsStore(s => s.error);
  const warning = useVariantsStore(variantWarning);
  const errors = useVariantsStore(s => s.errors);
  // 反映・自動保存のエラー（errors）は、たたんだ VariantsPanel の中にしか出ないので見出しにも出す。
  // 全体のエラー（キーが空）はそのまま、行ごとのエラーは VariantsPanel が行の名前の下に出すのに合わせて名前を添える
  const applyErrors = Object.entries(errors).filter(([, message]) => message).map(([name, message]) => name ? `${name}: ${message}` : message);
  const alert = [warning, error && `${error}（自動保存しません）`, ...applyErrors].filter(Boolean).join("\n");
  return (
    <>
      仕向: {selected || "選択なし"}
      {alert && <span role="img" className="flex text-amber-600 dark:text-amber-400" title={alert} aria-label={alert}><AlertTriangle size={13} /></span>}
    </>
  );
}

function TriggerTitle() {
  const trig = useLiveStore((s) => s.sim.trigger);
  return (
    <>
      条件トリガ
      {trig?.fired && <span className="ml-1 px-1 rounded bg-amber-200 dark:bg-amber-800 text-amber-950 dark:text-amber-100 text-[10px]">成立 #{trig.firedStep}</span>}
      {!trig?.fired && trig?.enabled && <span className="ml-1 px-1 rounded bg-emerald-200 dark:bg-emerald-800 text-emerald-950 dark:text-emerald-100 text-[10px]">ON</span>}
    </>
  );
}

/** ライブモードの右パネル（入力パネルと変数モニタ）。 */
export function LivePanel() {
  const [open, setOpen] = useState(true);
  return (
    <div className={cn("flex flex-col flex-shrink-0 bg-white dark:bg-slate-800 border-l border-gray-300 dark:border-gray-700 overflow-hidden transition-[width]",
      open ? "w-[360px]" : "w-7")}>
      <button className="flex items-center justify-center h-7 text-gray-500 hover:text-blue-500 border-b border-gray-200 dark:border-slate-700"
        title={open ? "パネルを閉じる" : "入力・監視パネルを開く"}
        onClick={() => { setOpen(!open); setTimeout(() => window.dispatchEvent(new Event("resize")), 0); }}>
        {open ? <span className="flex items-center gap-1 text-xs"><PanelRightClose size={14} /> 入力・監視</span> : <PanelRightOpen size={14} />}
      </button>
      {(
        <div className="flex-1 overflow-auto" hidden={!open}>
          <Section title={<VariantsTitle />} keepMounted defaultOpen={false}><VariantsPanel /></Section>
          <Section title={<TriggerTitle />} defaultOpen={false}><TriggerPanel /></Section>
          <Section title="書換元逆引き" defaultOpen={false}><WriteWatchPanel /></Section>
          <Section title="入力パネル"><InputPanel /></Section>
          <Section title="変数モニタ"><VariableMonitor /></Section>
        </div>
      )}
    </div>
  );
}
