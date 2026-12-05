import { execFile } from "node:child_process";
import { createReadStream } from "node:fs";
import { mkdtemp, rm, stat, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { basename, isAbsolute, join } from "node:path";
import { createInterface } from "node:readline";
import { promisify } from "node:util";

const execute = promisify(execFile);
const columns = ["ThreadId", "ThreadName", "TimerId", "TimerName", "StartTime", "EndTime", "Depth"];
const threadPattern = /^[a-z\d_.*? ()/-]{1,60}$/i;

interface ReportOptions {
  startSec?: number;
  endSec?: number;
  match?: string;
  limit: number;
}

interface TimingEvent {
  timer: string;
  name: string;
  start: number;
  end: number;
  depth: number;
  childTime: number;
}

interface TimerSummary {
  name: string;
  count: number;
  selfMs: number;
  totalMs: number;
  maxMs: number;
}

interface ThreadSummary {
  name: string;
  stack: TimingEvent[];
  timers: Map<string, TimerSummary>;
}

const precision = (value: number) => Number(value.toFixed(3));

function finishEvent(thread: ThreadSummary, event: TimingEvent, match: string): void {
  const total = (event.end - event.start) * 1000;
  const parent = thread.stack.at(-1);
  if (parent) {
    parent.childTime += Math.max(0, Math.min(event.end, parent.end) - Math.max(event.start, parent.start)) * 1000;
  }
  if (!event.name.toLowerCase().includes(match)) return;
  let summary = thread.timers.get(event.timer);
  if (!summary) {
    summary = { name: event.name, count: 0, selfMs: 0, totalMs: 0, maxMs: 0 };
    thread.timers.set(event.timer, summary);
  }
  summary.count++;
  summary.totalMs += total;
  summary.selfMs += Math.max(0, total - event.childTime);
  summary.maxMs = Math.max(summary.maxMs, total);
}

/** Accumulate exclusive and inclusive time by timer and track from Insights' ordered TSV export. */
export async function summarizeTimingEvents(
  lines: AsyncIterable<string> | Iterable<string>,
  { startSec = 0, endSec = Infinity, match = "", limit }: ReportOptions,
  signal?: AbortSignal,
) {
  const threads = new Map<string, ThreadSummary>();
  const needle = match.toLowerCase();
  let indices: number[] | undefined;
  for await (const line of lines) {
    signal?.throwIfAborted();
    if (!line) continue;
    const fields = line.replace(/^\uFEFF/, "").split("\t");
    if (!indices) {
      indices = columns.map((column) => fields.indexOf(column));
      if (indices.some((index) => index < 0)) throw new Error("Unreal Insights exported an unexpected timing events header.");
      continue;
    }
    const [threadId, threadName, timer, name, begin, finish, nesting] = indices.map((index) => fields[index]);
    const start = Math.max(Number(begin), startSec);
    const end = Math.min(Number(finish), endSec);
    const depth = Number(nesting);
    if (!threadId || !timer || !name || !Number.isFinite(start) || !Number.isFinite(end) ||
      !Number.isInteger(depth) || depth < 0 || !begin || !finish || !nesting) continue;
    if (start >= end) continue;
    let thread = threads.get(threadId);
    if (!thread) {
      thread = { name: threadName || threadId, stack: [], timers: new Map() };
      threads.set(threadId, thread);
    }
    while (thread.stack.length && thread.stack.at(-1)!.depth >= depth) {
      finishEvent(thread, thread.stack.pop()!, needle);
    }
    thread.stack.push({ timer, name, start, end, depth, childTime: 0 });
  }
  if (!indices) throw new Error("Unreal Insights did not export a timing events header.");
  for (const thread of threads.values()) {
    while (thread.stack.length) finishEvent(thread, thread.stack.pop()!, needle);
  }
  return [...threads.values()].filter(({ timers }) => timers.size > 0).slice(0, 12).map(({ name, timers }) => ({
    thread: name,
    timers: [...timers.values()].sort((a, b) => b.selfMs - a.selfMs || b.totalMs - a.totalMs)
      .slice(0, limit).map((timer) => ({ ...timer, selfMs: precision(timer.selfMs),
        totalMs: precision(timer.totalMs), maxMs: precision(timer.maxMs) })),
  }));
}

/** Run the installed Insights exporter in a separate process and return bounded timing data. */
export async function profileTraceReport(
  file: string,
  engineDir: string | undefined,
  { threads = ["GameThread", "Render*", "RHIThread", "GPU*"], ...options }: ReportOptions & { threads?: string[] },
  signal: AbortSignal,
) {
  if (!isAbsolute(file) || !file.toLowerCase().endsWith(".utrace") ||
    !(await stat(file).catch(() => undefined))?.isFile()) {
    throw new Error("Provide an absolute path to an existing .utrace file.");
  }
  if (threads.some((name) => !threadPattern.test(name))) throw new Error("Invalid Insights thread name or wildcard.");
  if (options.endSec !== undefined && options.endSec <= (options.startSec ?? 0)) {
    throw new Error("endSec must be greater than startSec.");
  }
  const platformDir = process.platform === "win32" ? "Win64" : process.platform === "darwin" ? "Mac" : "Linux";
  const insights = process.env.K2_INSIGHTS_EXE || (engineDir &&
    join(engineDir, "Binaries", platformDir, process.platform === "win32" ? "UnrealInsights.exe" : "UnrealInsights"));
  if (!insights || !isAbsolute(insights) || !(await stat(insights).catch(() => undefined))?.isFile()) {
    throw new Error("Unreal Insights was not found. Set K2_INSIGHTS_EXE to the installed executable.");
  }

  const directory = await mkdtemp(join(tmpdir(), "k2-insights-"));
  const exportFile = join(directory, "events.tsv");
  const commands = join(directory, "report.rsp");
  const log = join(directory, "insights.log");
  const windows = process.platform === "win32";
  // Unreal parses the raw Windows command line and expects quotes around the value.
  const value = (path: string) => windows ? `"${path}"` : path;
  try {
    const filters = [`-threads="${threads.join(",")}"`, `-columns=${columns.join(",")}`];
    if (options.startSec !== undefined) filters.push(`-startTime=${options.startSec.toFixed(6)}`);
    if (options.endSec !== undefined) filters.push(`-endTime=${options.endSec.toFixed(6)}`);
    await writeFile(commands, `TimingInsights.ExportTimingEvents "${exportFile.replaceAll("\\", "/")}" ${filters.join(" ")}\n`);
    try {
      await execute(insights, [`-OpenTraceFile=${value(file)}`, "-AutoQuit", "-NoUI", "-NoTraceServer",
        `-ABSLOG=${value(log)}`, `-ExecOnAnalysisCompleteCmd=${value(`@=${commands}`)}`],
      { signal, timeout: 55_000, windowsHide: true, windowsVerbatimArguments: windows });
    } catch (error) {
      if (signal.aborted) throw error;
      const { code, killed } = error as { code?: string | number; killed?: boolean };
      throw new Error(killed ? "Unreal Insights export exceeded 55 seconds. Try a shorter trace or time range."
        : `Unreal Insights could not analyze ${basename(file)} (exit ${code ?? "unknown"}).`);
    }
    if (!(await stat(exportFile).catch(() => undefined))?.isFile()) {
      throw new Error("Unreal Insights did not produce the TSV export. Check the trace and Insights version.");
    }
    const input = createReadStream(exportFile, { encoding: "utf8", signal });
    const lines = createInterface({ input, crlfDelay: Infinity });
    try {
      const timing = await summarizeTimingEvents(lines, options, signal);
      return { file, ...(options.startSec !== undefined || options.endSec !== undefined
        ? { rangeSec: [options.startSec ?? 0, options.endSec ?? null] } : {}), threads: timing,
        ...(timing.length === 0 ? { note: "No timing events matched. Check the capture channels, thread filters or range." } : {}) };
    } finally {
      lines.close();
      input.destroy();
    }
  } finally {
    await rm(directory, { recursive: true, force: true });
  }
}
