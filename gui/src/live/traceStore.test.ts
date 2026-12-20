import { beforeEach, describe, expect, it, vi } from "vitest";
import type { SimApi } from "./api";
import { dispatchStreamEvent } from "./stream";
import { useTraceStore } from "./traceStore";

function makeMockApi(): SimApi {
  return {
    sourceFiles: vi.fn().mockResolvedValue({
      supported: true,
      files: [{ id: 0, name: "probe.c", available: true }],
    }),
    sourceContent: vi.fn().mockResolvedValue({
      id: 0,
      name: "probe.c",
      content: "int main(void) {\n  return 0;\n}\n",
    }),
    traceConfig: vi.fn().mockImplementation(async (cfg) => ({
      enabled: cfg.enabled ?? true,
      funcFilter: cfg.funcFilter ?? "",
      maxEvents: cfg.maxEvents ?? 2000,
    })),
    traceState: vi.fn().mockResolvedValue({
      enabled: true,
      step: 5,
      funcFilter: "",
      hits: [{ fileId: 0, line: 2, hits: 1, totalHits: 5, lastCycle: 5 }],
      events: [{ seq: 1, cycle: 5, fileId: 0, line: 2, func: "main" }],
      latestSeq: 1,
      debug: { paused: false, fileId: -1, line: 0, func: "", reason: "" },
      breakpoints: [],
    }),
    setBreakpoint: vi.fn().mockImplementation(async (fileId: number, line: number, enabled: boolean) => ({
      breakpoints: enabled ? [{ fileId, line }] : [],
      debug: { paused: false, fileId: -1, line: 0, func: "", reason: "" },
    })),
    debugAction: vi.fn().mockResolvedValue({
      ok: true,
      debug: { paused: false, fileId: -1, line: 0, func: "", reason: "" },
    }),
  } as unknown as SimApi;
}

describe("traceStore & trace SSE", () => {
  beforeEach(() => {
    useTraceStore.setState({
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
      jumpTarget: null,
      error: null,
    });
  });

  it("dispatchStreamEvent dispatches trace event", () => {
    const onTrace = vi.fn();
    const ok = dispatchStreamEvent("trace", JSON.stringify({ ver: 3, step: 12, enabled: true }), {
      hello: vi.fn(),
      samples: vi.fn(),
      state: vi.fn(),
      trace: onTrace,
    });
    expect(ok).toBe(true);
    expect(onTrace).toHaveBeenCalledWith({ ver: 3, step: 12, enabled: true });
  });

  it("loads files, reads source content, toggles trace, and records hits/events", async () => {
    const api = makeMockApi();
    await useTraceStore.getState().loadFiles(api);
    expect(useTraceStore.getState().supported).toBe(true);
    expect(useTraceStore.getState().selectedFileId).toBe(0);
    expect(useTraceStore.getState().sources[0]?.lines).toEqual(["int main(void) {", "  return 0;", "}", ""]);

    await useTraceStore.getState().setEnabled(api, true);
    expect(useTraceStore.getState().enabled).toBe(true);
    expect(useTraceStore.getState().hits).toHaveLength(1);
    expect(useTraceStore.getState().events).toHaveLength(1);

    useTraceStore.getState().jumpTo(api, 0, 2);
    expect(useTraceStore.getState().jumpTarget?.line).toBe(2);

    await useTraceStore.getState().clearTrace(api);
    expect(useTraceStore.getState().hits).toHaveLength(0);
    expect(useTraceStore.getState().events).toHaveLength(0);

    await useTraceStore.getState().toggleBreakpoint(api, 0, 2);
    expect(useTraceStore.getState().breakpoints).toEqual([{ fileId: 0, line: 2 }]);
    await useTraceStore.getState().toggleBreakpoint(api, 0, 2);
    expect(useTraceStore.getState().breakpoints).toEqual([]);

    await useTraceStore.getState().sendDebugAction(api, "step_over");
    expect(api.debugAction).toHaveBeenCalledWith("step_over");
  });
});
