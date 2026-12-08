import { execFile, spawn, type ChildProcessWithoutNullStreams } from "node:child_process";
import { stat } from "node:fs/promises";
import { homedir } from "node:os";
import { extname, isAbsolute, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { promisify } from "node:util";

const run = promisify(execFile);
const executableName = process.platform === "win32" ? "uasset.exe" : "uasset";
const assetTimeout = 15_000;
const gitAssetTimeout = 120_000;
const isGitDiff = (args: string[]) => args[args[0] === "--detail" ? 2 : 0] === "--git";
const outputLimit = 512 * 1024;
const batchOutputLimit = 8 * 1024 * 1024;
const outputError = "Asset output exceeded 512 KiB. Read one graph or filter by node.";

const batchOutputError = "Graph batch output exceeded 8 MiB. Request fewer graphs or filter by node.";

function cacheDirectory(): string {
  return process.env.K2_UASSET_CACHE_DIR ?? join(
    process.env.LOCALAPPDATA ?? process.env.XDG_CACHE_HOME ?? join(homedir(), ".cache"),
    "K2Workbench", "pins",
  );
}

type WorkerRequest = { op: "read" | "read_batch"; args: string[] } |
  { op: "receipt_status"; project: string; id: string } |
  { op: "asset_workflow"; command: "diff"; args: string[] };
type WorkerReply = { status: "ok"; output: string } | { status: "error"; error: string } | { status: "overflow" };

class WorkerUnavailable extends Error {}

class SavedAssetWorker {
  private child?: ChildProcessWithoutNullStreams;
  private binary?: string;
  private tail: Promise<unknown> = Promise.resolve();
  private idle?: ReturnType<typeof setTimeout>;
  private stopped = false;

  close(): void {
    clearTimeout(this.idle);
    const child = this.child;
    this.child = undefined;
    child?.kill();
  }

  stop(): void {
    this.stopped = true;
    this.close();
  }

  send(binary: string, request: WorkerRequest): Promise<string> {
    const operation = this.tail.then(() => {
      if (this.stopped) throw new Error("The MCP session has closed.");
      return this.exchange(binary, request);
    });
    this.tail = operation.catch(() => {});
    return operation;
  }

  private getChild(binary: string): ChildProcessWithoutNullStreams {
    if (this.child && this.binary === binary) return this.child;
    this.close();
    const child = spawn(binary, ["worker"], {
      windowsHide: true,
      env: { ...process.env, K2_UASSET_CACHE_DIR: cacheDirectory() },
    });
    this.child = child;
    this.binary = binary;
    child.stdout.setEncoding("utf8");
    child.stderr.resume();
    const forget = () => { if (this.child === child) this.child = undefined; };
    child.once("close", forget);
    child.once("error", forget);
    child.stdin.on("error", () => {});
    return child;
  }

  private async exchange(binary: string, request: WorkerRequest): Promise<string> {
    clearTimeout(this.idle);
    try {
      const child = this.getChild(binary);
      const gitDiff = request.op === "asset_workflow" && isGitDiff(request.args);
      return await new Promise<string>((resolveReply, reject) => {
        let response = "";
        let size = 0;
        let active = true;
        const detach = () => {
          active = false;
          clearTimeout(timeout);
          child.off("error", failed);
          child.off("close", failed);
          child.stdout.off("data", data);
        };
        const failed = () => {
          if (!active) return;
          detach();
          if (this.child === child) this.close();
          reject(this.stopped ? new Error("The MCP session has closed.")
            : new WorkerUnavailable("The uasset worker stopped before returning a response."));
        };
        const data = (chunk: string) => {
          size += Buffer.byteLength(chunk);
          const batch = request.op === "read_batch" || request.op === "asset_workflow";
          if (size > 6 * (batch ? batchOutputLimit : outputLimit) + 1024) return failed();
          response += chunk;
          if (!response.endsWith("\n")) return;
          let reply: WorkerReply;
          try { reply = JSON.parse(response) as WorkerReply; } catch { return failed(); }
          if (!reply || (reply.status === "ok" ? typeof reply.output !== "string"
            : reply.status === "error" ? typeof reply.error !== "string" : reply.status !== "overflow")) return failed();
          detach();
          if (reply.status === "ok") resolveReply(reply.output);
          else reject(new Error(reply.status === "error" ? reply.error.trim().slice(0, 1000)
            : batch ? batchOutputError : outputError));
        };
        const timeout = setTimeout(() => {
          detach();
          this.close();
          reject(new Error(request.op === "receipt_status"
            ? "Saved graph verification did not finish within 15 seconds."
            : gitDiff ? "Git graph comparison did not finish within 120 seconds."
            : "Asset inspection did not finish within 15 seconds."));
        }, gitDiff ? gitAssetTimeout : assetTimeout);
        child.once("error", failed);
        child.once("close", failed);
        child.stdout.on("data", data);
        child.stdin.write(JSON.stringify(request) + "\n", (error) => { if (error) failed(); });
      });
    } finally {
      if (this.child) this.idle = setTimeout(() => this.close(), 30_000).unref();
    }
  }
}

const worker = new SavedAssetWorker();
export function stopSavedAssetWorker(): void {
  worker.stop();
}

async function useWorker(binary: string, request: WorkerRequest, oneShot: () => Promise<string>): Promise<string> {
  if (process.env.K2_UASSET_ONESHOT === "1") return oneShot();
  try {
    return await worker.send(binary, request);
  } catch (error) {
    if (!(error instanceof WorkerUnavailable)) throw error;
    return oneShot();
  }
}

async function uassetExecutable(): Promise<string> {
  const configured = process.env.K2_UASSET_EXE;
  if (configured) return resolve(configured);
  const packaged = fileURLToPath(new URL(`../../Tools/${executableName}`, import.meta.url));
  const development = fileURLToPath(new URL(`../../rust-uasset/target/release/${executableName}`, import.meta.url));
  return stat(packaged).then(() => packaged, () => development);
}

export async function savedAssetWorkflow(command: "backup" | "diff", args: string[]): Promise<unknown> {
  const binary = await uassetExecutable();
  const oneShot = async () => {
    try {
      const { stdout } = await run(binary, [command, ...args], {
        encoding: "utf8", maxBuffer: batchOutputLimit, windowsHide: true,
        ...(command === "diff" ? { timeout: isGitDiff(args) ? gitAssetTimeout : assetTimeout } : {}),
        env: { ...process.env, K2_UASSET_CACHE_DIR: cacheDirectory() },
      });
      return stdout;
    } catch (error) {
      const detail = error as Error & { code?: string; stderr?: string };
      if (detail.code === "ENOENT") throw new Error("The K2 Workbench uasset executable is missing.");
      throw new Error(detail.stderr?.trim().slice(0, 1000) || detail.message);
    }
  };
  // A stopped process may already have written files. Only read-only diff may fall back and retry.
  return JSON.parse(await (command === "diff"
    ? useWorker(binary, { op: "asset_workflow", command, args }, oneShot) : oneShot()));
}

type VerifiedPackage = {
  package: string;
  state: "verified" | "failed" | "superseded";
  changes?: { graph: string; nodes: number; added: number; removed: number }[];
  metadata?: { kind: "function" | "variable"; target: string; field: "category" | "access"; value: string }[];
};

export type PatchReceipt = {
  ok: boolean;
  state: string;
  code?: string;
  error?: string;
  diagnostics?: string[];
  changed?: false;
  assets?: { path: string; saved: boolean; warnings?: number }[];
  saved?: string[];
  packages?: VerifiedPackage[];
};

export async function readPatchReceipt(project: string, id: string): Promise<PatchReceipt> {
  const binary = await uassetExecutable();
  try {
    const text = await useWorker(binary, { op: "receipt_status", project, id }, async () => {
      try {
        const { stdout } = await run(binary, ["compile", "--project", project, "--request-status", id], {
          encoding: "utf8", timeout: assetTimeout, maxBuffer: outputLimit, windowsHide: true,
        });
        return stdout;
      } catch (error) {
        const stdout = (error as { stdout?: string }).stdout?.trim();
        if (stdout?.startsWith("{")) return stdout;
        throw error;
      }
    });
    const receipt = JSON.parse(text) as PatchReceipt;
    if (receipt?.ok === true && !receipt.state) return { ...receipt, state: "verified" };
    if (!receipt || typeof receipt.ok !== "boolean" || typeof receipt.state !== "string") {
      throw new Error("The Rust worker returned an invalid operation receipt.");
    }
    return receipt;
  } catch (error) {
    const detail = error as Error & { code?: string; killed?: boolean; stderr?: string };
    if (detail.code === "ENOENT") throw new Error("The K2 Workbench uasset executable is missing.");
    if (detail.killed) throw new Error("Saved graph verification did not finish within 15 seconds.");
    throw new Error(detail.stderr?.trim().slice(0, 1000) || detail.message);
  }
}

export async function readSavedAsset({ file, graph, node, report, cache = false, since, summary = false, canonical = false, fields }: {
  file: string;
  graph?: string;
  node?: string;
  report?: boolean;
  cache?: boolean;
  since?: string;
  summary?: boolean;
  canonical?: boolean;
  fields?: "nodes" | "links" | "values";
}): Promise<string> {
  if (node && !graph) {
    throw new Error("Provide a graph when selecting nodes.");
  }
  if (report && graph) throw new Error("Full report and graph selection are mutually exclusive.");
  if (graph?.startsWith("-")) throw new Error("Expected a Blueprint graph name.");
  const args = [file];
  if (!cache) args.push("--no-cache");
  if (report) args.push("--report");
  if (graph) {
    args.push(node ? `${graph}::${node}` : graph);
    if (summary) args.push(canonical ? "--canonical-summary" : "--summary");
    if (fields) args.push("--fields", fields);
    if (since) args.push("--since", since);
    else if (!summary) args.push("--snapshot");
  }
  return invokeSavedRead("read", args, cache);
}

export async function readSavedPinGraphs(file: string, graphs: Array<{ graph: string; match?: string; since?: string }>): Promise<string> {
  const args = [file, "--snapshot"];
  for (const { graph, match, since } of graphs) {
    const selection = match ? `${graph}::${match}` : graph;
    if (since) args.push("--graph-since", since, selection);
    else args.push(selection);
  }
  return invokeSavedRead("read_batch", args, true);
}

async function invokeSavedRead(op: "read" | "read_batch", args: string[], cache: boolean): Promise<string> {
  const [file] = args;
  if (!isAbsolute(file) || ![".uasset", ".umap"].includes(extname(file).toLowerCase())) {
    throw new Error("Expected an absolute path to a local .uasset or .umap file.");
  }
  if (!(await stat(file)).isFile()) throw new Error("Expected a single saved asset file.");
  const binary = await uassetExecutable();
  try {
    const stdout = await useWorker(binary, { op, args }, async () => {
      const result = await run(binary, args, {
        encoding: "utf8", timeout: assetTimeout,
        maxBuffer: op === "read_batch" ? batchOutputLimit : outputLimit, windowsHide: true,
        ...(cache ? { env: { ...process.env, K2_UASSET_CACHE_DIR: cacheDirectory() } } : {}),
      });
      return result.stdout;
    });
    return stdout.trimEnd();
  } catch (error) {
    const detail = error as Error & { code?: string; killed?: boolean; stderr?: string };
    if (detail.code === "ENOENT") throw new Error("The K2 Workbench uasset executable is missing. Build the Rust release or set K2_UASSET_EXE.");
    if (detail.code === "ERR_CHILD_PROCESS_STDIO_MAXBUFFER") throw new Error(op === "read_batch" ? batchOutputError : outputError);
    if (detail.killed) throw new Error("Asset inspection did not finish within 15 seconds.");
    throw new Error(detail.stderr?.trim().slice(0, 1000) || detail.message);
  }
}
