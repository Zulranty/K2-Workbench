import { createHash, randomUUID } from "node:crypto";
import { readFile, stat } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { z } from "zod/v4";
import { playVirtualInput, virtualInputPlan } from "./editorWorkflows.js";
import { profileTraceReport } from "./profileInsights.js";

const duration = z.number().int().min(250).max(30_000);
const budget = z.number().min(1).max(1000);
const id = z.string().regex(/^[\da-f]{32}$/i).transform((value) => value.toLowerCase());
const channels = z.enum(["cpu", "gpu", "frame", "bookmark", "task", "loadtime", "file", "counters", "log"]);
const recording = {
  durationMs: duration.optional().describe("Recording duration. Default 5000."),
  scenario: z.string().min(1).max(80).optional().describe("Label used to compare the same workload."),
  input: z.union([z.string().min(1), z.array(z.unknown()).min(1), z.looseObject({})]).optional()
    .describe("Actions, a plan using the input operation schema, or a local JSON plan path."),
};
const comparison = { before: id, after: id, budgetMs: budget.optional() };
const report = {
  id: id.optional().describe("A capture ID in the bound project."),
  file: z.string().min(1).optional().describe("Absolute .utrace path, in place of id."),
  threads: z.array(z.string().min(1).max(60)).min(1).max(8).optional().describe("Thread names or wildcards."),
  startSec: z.number().min(0).optional(),
  endSec: z.number().positive().optional(),
  match: z.string().min(1).max(120).optional().describe("Case-insensitive timer name substring."),
  limit: z.number().int().min(1).max(12).optional().describe("Timers per thread. Default 5."),
};

/** The documented and executable shape for each profiling action. */
export const profileRequest = z.discriminatedUnion("action", [
  z.strictObject({ action: z.literal("sample"), ...recording, budgetMs: budget.optional(),
    limit: z.number().int().min(0).max(12).optional().describe("Slow frames to return. Default 5.") }),
  z.strictObject({ action: z.literal("compare"), ...comparison }),
  z.strictObject({ action: z.literal("capture"), ...recording, channels: z.array(channels).min(1).max(9).optional() }),
  z.strictObject({ action: z.literal("report"), ...report }),
]);

// The SDK registers raw object shapes. The compact alias advertises the precise per-action schema.
export const profileArgs = {
  ...recording,
  before: comparison.before.optional(),
  after: comparison.after.optional(),
  budgetMs: comparison.budgetMs,
  ...report,
  limit: z.number().int().min(0).max(12).optional(),
  channels: z.array(channels).min(1).max(9).optional(),
  action: z.enum(["sample", "compare", "capture", "report"]),
};

type Bridge = { send<T = unknown>(command: string, args: Record<string, unknown>): Promise<T> };
type ProfileStatus = { state: "running" | "complete" | "failed"; error?: string };
const ms = (value: number) => Number(value.toFixed(3));
const field = z.number().nonnegative();
const frame = z.tuple([field, field, field.nullable(), field.nullable(), field.nullable()]);
const context = z.object({
  map: z.string(), engine: z.string(), rhi: z.string(), pieWorlds: z.number().int().positive(),
  durationMs: duration, scenario: z.string().optional(), viewport: z.string().optional(),
  "r.VSync": z.string().optional(), "t.MaxFPS": z.string().optional(),
  "r.ScreenPercentage": z.string().optional(), "r.DynamicRes.OperationMode": z.string().optional(),
});
const record = z.discriminatedUnion("kind", [
  z.object({ kind: z.literal("sample"), context, elapsedMs: field, budgetMs: budget.optional(),
    frames: z.array(frame).min(1).max(32768) }),
  z.object({ kind: z.literal("capture"), context, elapsedMs: field, engineDir: z.string(), channels: z.string() }),
]);
type Sample = Extract<z.infer<typeof record>, { kind: "sample" }>;

const metrics = ["frame", "game", "render", "gpu"] as const;
function summary(frames: Sample["frames"], budgetMs: number) {
  const statistics = Object.fromEntries(metrics.flatMap((metric, index) => {
    const values = frames.map((row) => row[index + 1]).filter((value): value is number => value !== null)
      .sort((a, b) => a - b);
    if (values.length === 0) return [];
    const mid = Math.floor(values.length / 2);
    const median = values.length % 2 ? values[mid] : (values[mid - 1] + values[mid]) / 2;
    return [[metric, { p50: ms(median), p95: ms(values[Math.ceil(values.length * 0.95) - 1]), max: ms(values.at(-1)!) }]];
  }));
  return { metrics: statistics, overBudget: frames.filter((row) => row[1] > budgetMs).length };
}

function directory(project: string, runId: string): string {
  return join(dirname(project), "Saved", "K2Workbench", "Profiles", runId);
}

async function loadProfile(project: string, runId: string) {
  const folder = directory(project, runId);
  const file = join(folder, "run.json");
  const info = await stat(file).catch(() => undefined);
  if (!info?.isFile() || info.size > 8 * 1024 * 1024) throw new Error(`Profile ${runId} is missing or oversized.`);
  const decoded = record.safeParse(JSON.parse(await readFile(file, "utf8")));
  if (!decoded.success) throw new Error(`Profile ${runId} has an invalid artifact.`);
  return { data: decoded.data, file, folder };
}

async function compareProfiles(project: string, before: string, after: string, suppliedBudget?: number) {
  const [left, right] = await Promise.all([loadProfile(project, before), loadProfile(project, after)]);
  if (left.data.kind !== "sample" || right.data.kind !== "sample") throw new Error("compare requires two sample IDs.");
  const a = left.data;
  const b = right.data;
  const budgetMs = suppliedBudget ?? a.budgetMs ?? 16.67;
  const first = summary(a.frames, budgetMs);
  const second = summary(b.frames, budgetMs);
  const mismatches = [...new Set([...Object.keys(a.context), ...Object.keys(b.context)])]
    .filter((key) => a.context[key as keyof typeof a.context] !== b.context[key as keyof typeof b.context]);
  const delta = Object.fromEntries(metrics.flatMap((key) => {
    const start = first.metrics[key];
    const end = second.metrics[key];
    return start && end ? [[key, { p50: ms(end.p50 - start.p50), p95: ms(end.p95 - start.p95),
      max: ms(end.max - start.max) }]] : [];
  }));
  return { budgetMs, before: { id: before, frames: a.frames.length, context: a.context, metrics: first.metrics },
    after: { id: after, frames: b.frames.length, context: b.context, metrics: second.metrics },
    delta, overBudget: { before: first.overBudget, after: second.overBudget, delta: second.overBudget - first.overBudget },
    ...(mismatches.length ? { mismatches } : {}) };
}

async function readPlan(input: z.output<typeof recording.input>) {
  if (typeof input !== "string") return input ? virtualInputPlan.parse(input) : undefined;
  const file = resolve(input);
  const info = await stat(file);
  if (!info.isFile() || info.size > 1024 * 1024) throw new Error("Provide a virtual input JSON file under 1 MiB.");
  return virtualInputPlan.parse(JSON.parse((await readFile(file, "utf8")).replace(/^\uFEFF/, "")));
}

async function recordProfile(
  bridge: Bridge,
  request: Extract<z.output<typeof profileRequest>, { action: "sample" | "capture" }>, signal: AbortSignal,
) {
  const { action, durationMs = 5_000 } = request;
  const runId = randomUUID().replaceAll("-", "");
  const plan = await readPlan(request.input);
  const scenario = plan ? `${request.scenario ?? "input"}@${createHash("sha256").update(JSON.stringify(plan)).digest("hex").slice(0, 12)}`
    : request.scenario;
  let inputId: string | undefined;
  let complete = false;
  signal.throwIfAborted();
  try {
    const response = await bridge.send<ProfileStatus>("k2_profile_begin", { id: runId, action, durationMs, scenario,
      ...(action === "sample" ? { budgetMs: request.budgetMs } : { channels: request.channels?.join(",") }) });
    if (response.state !== "running") throw new Error(response.error ?? "The editor did not start profiling.");
    const expectedEnd = performance.now() + durationMs;
    const deadline = expectedEnd + 4_000;
    if (plan) {
      const input = await playVirtualInput(bridge, { ...plan, waitMs: 0 }, signal);
      inputId = input.id;
      if (input.state !== "running" && input.state !== "done") {
        throw new Error(input.reason ?? `Virtual input ${input.state} during profiling.`);
      }
    }

    await delay(Math.max(0, expectedEnd - 50 - performance.now()), undefined, { signal });
    let status: ProfileStatus;
    for (;;) {
      signal.throwIfAborted();
      status = await bridge.send<ProfileStatus>("k2_profile_status", { id: runId });
      if (status.state !== "running") break;
      if (performance.now() >= deadline) throw new Error("The editor did not finish profiling.");
      await delay(150, undefined, { signal });
    }
    if (status.state !== "complete") throw new Error(status.error ?? "Profiling did not complete.");
    if (inputId) {
      const input = await playVirtualInput(bridge, { action: "status", id: inputId }, signal);
      if (input.state === "running") throw new Error("Virtual input is still running. Increase durationMs or shorten the plan.");
      if (input.state !== "done") throw new Error(input.reason ?? `Virtual input ${input.state} during profiling.`);
      inputId = undefined;
    }
    complete = true;
    return runId;
  } finally {
    if (!complete) {
      await Promise.all([
        bridge.send("k2_profile_cancel", { id: runId }).catch(() => undefined),
        inputId ? playVirtualInput(bridge, { action: "stop", id: inputId }).catch(() => undefined) : undefined,
      ]);
    }
  }
}

export async function profileOperation(
  args: unknown, bridge: Bridge, project: () => Promise<string>, engine: () => Promise<string | undefined>, signal: AbortSignal,
) {
  const request = profileRequest.parse(args);
  if (request.action === "compare") return compareProfiles(await project(), request.before, request.after, request.budgetMs);
  if (request.action === "report") {
    const { id: runId, file, action, ...options } = request;
    if (Boolean(runId) === Boolean(file)) throw new Error("Provide one capture id or trace file.");
    if (runId) {
      const stored = await loadProfile(await project(), runId);
      if (stored.data.kind !== "capture") throw new Error("Report needs a capture ID.");
      return { id: runId, ...await profileTraceReport(join(stored.folder, "capture.utrace"), stored.data.engineDir,
        { ...options, limit: options.limit ?? 5 }, signal) };
    }
    return profileTraceReport(file!, process.env.K2_INSIGHTS_EXE ? undefined : await engine(),
      { ...options, limit: options.limit ?? 5 }, signal);
  }
  const runId = await recordProfile(bridge, request, signal);
  const { data, file, folder } = await loadProfile(await project(), runId);
  if (request.action === "capture" && data.kind === "capture") {
    const trace = join(folder, "capture.utrace");
    const info = await stat(trace).catch(() => undefined);
    if (!info?.isFile() || info.size === 0) throw new Error(`Capture ${runId} did not write trace data.`);
    return { id: runId, file: trace, bytes: info.size, elapsedMs: ms(data.elapsedMs), channels: data.channels.split(","), context: data.context };
  }
  if (request.action !== "sample" || data.kind !== "sample") throw new Error("The profile artifact has the wrong type.");
  const budgetMs = request.budgetMs ?? data.budgetMs ?? 16.67;
  const slowFrames = data.frames.slice().sort((a, b) => b[1] - a[1]).slice(0, request.limit ?? 5)
    .map(([at, frame, game, render, gpu]) => ({ atMs: ms(at), frameMs: ms(frame), gameMs: game === null ? null : ms(game),
      renderMs: render === null ? null : ms(render), gpuMs: gpu === null ? null : ms(gpu) }));
  return { id: runId, file, elapsedMs: ms(data.elapsedMs), frames: data.frames.length, budgetMs,
    context: data.context, ...summary(data.frames, budgetMs), ...(slowFrames.length ? { slowFrames } : {}) };
}
