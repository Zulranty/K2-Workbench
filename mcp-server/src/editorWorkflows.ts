import { setTimeout as delay } from "node:timers/promises";
import { z } from "zod/v4";
import { placeNewNodes, type PlaceNode } from "./placeNewNodes.js";

type Bridge = { send<T = unknown>(command: string, args: Record<string, unknown>): Promise<T> };

export const runtimeArgs = {
  role: z.string().regex(/^(Authority|Client\d+)$/i).optional(),
  actor: z.object({
    name: z.string().optional(), class: z.string().optional(), component: z.string().optional(), components: z.boolean().optional(),
    fields: z.array(z.string().min(1).max(128)).max(16).optional(),
  }).strict().optional().describe("Actor label/name or class, optional component, and scalar property paths."),
  widget: z.object({
    name: z.string().optional(), class: z.string().optional(),
    fields: z.array(z.string().min(1).max(128)).max(16).optional(),
  }).strict().optional().describe("Viewport widget by name or class. Shows visibility and opacity."),
  pawn: z.boolean().optional(),
  limit: z.number().int().min(1).max(100).optional(),
  waitMs: z.number().int().min(0).max(30_000).optional(),
};

export const runtimeSampleArgs = {
  ...runtimeArgs,
  samples: z.number().int().min(1).max(100).optional(),
  intervalMs: z.number().int().min(50).max(10_000).optional(),
};

/** Issue the request at least once; timeouts return the last observation. */
async function observe<T>(sample: () => Promise<T>, done: (value: T) => boolean, waitMs: number, signal?: AbortSignal): Promise<T> {
  const until = performance.now() + waitMs;
  for (;;) {
    signal?.throwIfAborted();
    const value = await sample();
    const remaining = until - performance.now();
    if (remaining <= 0 || done(value)) return value;
    await delay(Math.min(100, remaining), undefined, { signal });
  }
}

export async function probeRuntime(
  bridge: Bridge, { waitMs = 0, ...args }: z.infer<z.ZodObject<typeof runtimeArgs>>, signal?: AbortSignal,
) {
  const probe = () => bridge.send<{ running: boolean; ready: boolean }>("k2_runtime_probe", args);
  return observe(probe, (value) => value.ready, waitMs, signal);
}

export async function sampleRuntime(
  bridge: Bridge, { samples = 1, intervalMs = 100, ...args }: z.infer<z.ZodObject<typeof runtimeSampleArgs>>,
  signal?: AbortSignal,
) {
  if ((samples - 1) * intervalMs > 30_000) throw new Error("Keep the series within 30 seconds.");
  const first = await probeRuntime(bridge, args, signal);
  if (samples === 1 || !first.running) return first;
  const series = [first];
  for (let index = 1; index < samples && series.at(-1)?.running; ++index) {
    await delay(intervalMs, undefined, { signal });
    series.push(await probeRuntime(bridge, { ...args, waitMs: 0 }, signal));
  }
  return { samples: series };
}

export const automationArgs = {
  action: z.enum(["status", "stop", "keep"]).optional(),
  enabled: z.boolean().optional(),
  waitMs: z.number().int().min(0).max(30_000).optional(),
};

type AutomationStatus = {
  controllerState: string; controllerRunning: boolean; workerRunning: boolean;
  keepPIEOpen: boolean; pieWorldCount: number; stopped: boolean; previousKeepPIEOpen?: boolean;
};

export async function manageAutomation(
  bridge: Bridge, { action = "status", enabled, waitMs }: z.infer<z.ZodObject<typeof automationArgs>>,
  signal?: AbortSignal,
) {
  const status = () => bridge.send<AutomationStatus>("k2_automation_status", {});
  const compact = (value: AutomationStatus) => ({
    state: value.controllerState,
    worker: value.workerRunning,
    pie: value.pieWorldCount,
    keep: value.keepPIEOpen,
  });
  if (action === "keep") {
    if (enabled === undefined || waitMs !== undefined) throw new Error("Provide enabled for keep.");
    const value = await bridge.send<AutomationStatus>("k2_automation_keep", { enabled });
    return { keep: value.keepPIEOpen, previous: value.previousKeepPIEOpen };
  }
  if (enabled !== undefined || (action === "status" && waitMs !== undefined)) {
    throw new Error("Use enabled with keep and waitMs with stop.");
  }
  if (action === "status") return compact(await status());
  const initial = await bridge.send<AutomationStatus>("k2_automation_stop", {});
  const final = initial.stopped ? initial : await observe(status, (value) => value.stopped, waitMs ?? 5_000, signal);
  return final.stopped ? { stopped: true } : { stopped: false, ...compact(final) };
}

export const functionalArgs = {
  action: z.enum(["start", "status"]).optional(),
  waitMs: z.number().int().min(0).max(30_000).optional(),
  details: z.boolean().optional(),
};

export async function functionalTests(
  bridge: Bridge, { action = "status", waitMs = 0, details }: z.infer<z.ZodObject<typeof functionalArgs>>, signal?: AbortSignal,
) {
  type State = { started?: boolean; running: boolean; finished: boolean };
  const initial = await bridge.send<State>(action === "start" ? "k2_functional_tests" : "k2_functional_status", { action, details });
  if (waitMs === 0 || initial.finished && !initial.running) return initial;
  const final = await observe(
    () => bridge.send<State>("k2_functional_status", { details }),
    (value) => value.finished && !value.running, waitMs, signal,
  );
  return initial.started ? { started: true, ...final } : final;
}

const inputTarget = z.enum(["game", "ui"]);
const inputRole = z.string().regex(/^(Authority|Client\d+)$/i);
const inputMs = z.number().int().min(0).max(600_000);
const pixel = z.number().finite().min(-1_000_000).max(1_000_000);
const inputKey = z.string().min(1).max(80);
const inputSteps = z.array(z.discriminatedUnion("op", [
  z.object({ op: z.literal("set"), x: pixel, y: pixel, target: inputTarget.optional() }).strict(),
  z.object({ op: z.literal("move"), x: pixel, y: pixel, ms: inputMs.optional(), target: inputTarget.optional() }).strict(),
  z.object({ op: z.literal("moveBy"), dx: pixel, dy: pixel, ms: inputMs.optional(), target: inputTarget.optional() }).strict(),
  z.object({ op: z.literal("click"), x: pixel.optional(), y: pixel.optional(), key: inputKey.optional(),
    ms: inputMs.optional(), target: inputTarget.optional() }).strict(),
  z.object({ op: z.literal("press"), key: inputKey, ms: inputMs.optional(), target: inputTarget.optional() }).strict(),
  z.object({ op: z.literal("down"), key: inputKey, target: inputTarget.optional() }).strict(),
  z.object({ op: z.literal("up"), key: inputKey, target: inputTarget.optional() }).strict(),
  z.object({ op: z.literal("wait"), ms: inputMs }).strict(),
])).min(1).max(4096);

export const virtualInputPlan = z.union([
  inputSteps.transform((actions) => ({ actions, role: undefined, target: undefined })),
  z.object({ actions: inputSteps, role: inputRole.optional(), target: inputTarget.optional() }).strict(),
]);

export const virtualInputArgs = {
  action: z.enum(["run", "status", "stop"]).optional(),
  actions: inputSteps.optional().describe("Ordered steps. Coordinates are PIE viewport pixels and ms is milliseconds."),
  file: z.string().min(1).optional().describe("Local JSON file containing an actions array or a plan with actions, role and target."),
  role: inputRole.optional(),
  target: inputTarget.optional().describe("Defaults to game. Use ui for widget clicks and keyboard events."),
  id: z.string().regex(/^[\da-f]{32}$/i).optional(),
  waitMs: z.number().int().min(0).max(60_000).optional().describe("Wait for completion. Defaults to 5000. Use 0 for immediate dispatch."),
};

type InputRun = {
  id?: string;
  state: "idle" | "running" | "done" | "failed" | "cancelled";
  reason?: string;
};

export async function playVirtualInput(
  bridge: Bridge, { action = "run", actions, role, target, id, waitMs = 5_000 }:
    Omit<z.infer<z.ZodObject<typeof virtualInputArgs>>, "file">,
  signal?: AbortSignal,
) {
  const status = (runId?: string) => bridge.send<InputRun>("k2_virtual_input_status", { id: runId });
  if (action !== "run") {
    if (actions || role || target) throw new Error("Specify a plan only with run.");
    return action === "status" ? status(id) : bridge.send<InputRun>("k2_virtual_input", { action, id });
  }
  if (!actions || id) throw new Error("Provide an input plan when starting a run.");
  signal?.throwIfAborted();
  const started = await bridge.send<InputRun>("k2_virtual_input", { actions, role, target });
  if (waitMs === 0 || started.state !== "running") return started;
  try {
    return await observe(() => status(started.id), (value) => value.state !== "running", waitMs, signal);
  } catch (error) {
    if (signal?.aborted && started.id) {
      await bridge.send("k2_virtual_input", { action: "stop", id: started.id }).catch(() => undefined);
    }
    throw error;
  }
}

const guid = z.string().regex(/^(?:[\da-f]{32}|[\da-f]{8}(?:-[\da-f]{4}){3}-[\da-f]{12})$/i);
const normalized = (id: string) => id.replaceAll("-", "").toLowerCase();
export const layoutSelectionArgs = {
  asset: z.string().min(1),
  graph: z.string().min(1).optional(),
  nodes: z.array(guid).min(1).max(1000),
  preview: z.boolean().optional(),
};

export async function arrangeSelection(
  bridge: Bridge, { asset, graph = "EventGraph", nodes, preview }: z.infer<z.ZodObject<typeof layoutSelectionArgs>>,
) {
  type Position = PlaceNode & { id: string; x: number; y: number; neighbors?: string[] };
  const selection = nodes.map(normalized);
  if (new Set(selection).size !== selection.length) throw new Error("Select each node once.");
  const read = await bridge.send<{ graphs: { positions: Position[] }[] }>(
    "k2_blueprint_snapshot", { asset, graphs: [graph], mode: "layout" },
  );
  const positions = read.graphs[0].positions.map((row) => ({ ...row, id: normalized(row.id) }));
  const byId = new Map(positions.map((node) => [node.id, node]));
  for (const id of selection) if (!byId.has(id)) throw new Error(`Node ${id} is absent from ${graph}.`);
  const planned = placeNewNodes(positions.map(({ neighbors, ...row }) => ({
    ...row, pins: neighbors?.map((id) => `->${normalized(id)}`),
  })), selection);
  const moves = planned.flatMap(({ nodeId: id, x, y }) => {
    const before = byId.get(id)!;
    return x === before.x && y === before.y ? [] : [{ id, x, y, beforeX: before.x, beforeY: before.y }];
  });
  if (preview) return { moves: moves.map(({ id, x, y }) => [id, x, y]) };
  if (!moves.length) return { moved: 0, changed: false };
  return bridge.send("k2_layout_selection", { path: asset, graph, moves });
}

export const snapshotArgs = {
  asset: z.string().min(1),
  graphs: z.array(z.string().min(1)).min(1).optional(),
  nodes: z.array(guid).min(1).optional(),
  mode: z.enum(["inventory", "links", "export", "transfer"]).optional(),
  target: z.string().min(1).optional().describe("Destination graph for transfer."),
  targetAsset: z.string().min(1).optional(),
};
