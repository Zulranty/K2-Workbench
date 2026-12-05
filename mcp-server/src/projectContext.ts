import { readdir, realpath, stat } from "node:fs/promises";
import { basename, dirname, extname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { BridgeUnavailableError, toObjectPath } from "./bridgeClient.js";

type ProjectPing = { project?: string; projectFile?: string; workbenchContract?: number };
type LiveProject = { canonical: string; editorPath: string };

function key(path: string): string {
  return process.platform === "win32" ? path.toLowerCase() : path;
}

function gameAssetRelative(path: string): string {
  const object = toObjectPath(path);
  const match = /^\/Game\/((?:[^.\/:\\]+\/)*([^.\/:\\]+))\.([^.:\/\\]+)$/i.exec(object);
  if (!match || match[2].toLowerCase() !== match[3].toLowerCase() || match[1].includes("\0")) {
    throw new Error("Offline reads need an absolute asset filename or a /Game Blueprint path.");
  }
  return match[1];
}

async function findProject(start: string): Promise<string | undefined> {
  for (let dir = start; ; dir = dirname(dir)) {
    const entries = await readdir(dir, { withFileTypes: true }).catch(() => []);
    const projects = entries.filter((entry) => entry.isFile() && extname(entry.name).toLowerCase() === ".uproject");
    if (projects.length === 1) return join(dir, projects[0].name);
    if (projects.length > 1 || dirname(dir) === dir) return undefined;
  }
}

async function canonicalProject(path: string, field: string): Promise<string> {
  const resolved = await realpath(resolve(path)).catch(() => undefined);
  if (!resolved || extname(resolved).toLowerCase() !== ".uproject" || !(await stat(resolved)).isFile()) {
    throw new Error(`${field} must point to an existing .uproject file.`);
  }
  return resolved;
}

export class ProjectContext {
  private pinned?: string;
  private attachment?: Promise<LiveProject>;

  constructor(
    private readonly configured = process.env.K2_PROJECT,
    private readonly expected = process.env.UNREAL_MCP_EXPECT_PROJECT?.trim(),
  ) {}

  get hasBinding(): boolean {
    return !!(this.configured || this.expected || this.pinned);
  }

  private async bind(path: string, name?: string): Promise<string> {
    const canonical = await canonicalProject(path, "The project path");
    const expectedFile = this.expected && extname(this.expected).toLowerCase() === ".uproject"
      ? this.expected : undefined;
    const configured = this.configured ? await canonicalProject(this.configured, "K2_PROJECT") : undefined;
    const required = expectedFile ? await canonicalProject(expectedFile, "UNREAL_MCP_EXPECT_PROJECT") : undefined;
    for (const other of [this.pinned, configured, required]) {
      if (other && key(other) !== key(canonical)) {
        throw new Error(`Wrong K2 project: ${canonical}. This session is bound to ${other}.`);
      }
    }
    if (this.expected && !expectedFile &&
      (name || basename(canonical, extname(canonical))).toLowerCase() !== this.expected.toLowerCase()) {
      throw new Error(`Wrong K2 project: ${canonical}. Expected project ${this.expected}.`);
    }
    this.pinned ??= canonical;
    return this.pinned;
  }

  async attach(ping: () => Promise<ProjectPing>): Promise<LiveProject> {
    const pending = this.attachment ??= (async () => {
      const info = await ping();
      if (!info.projectFile || info.workbenchContract !== 1) {
        throw new Error("Update the editor plugin to the matching K2 Workbench package.");
      }
      return { canonical: await this.bind(info.projectFile, info.project), editorPath: info.projectFile };
    })();
    try {
      return await pending;
    } catch (error) {
      if (this.attachment === pending) this.attachment = undefined;
      throw error;
    }
  }

  async send<T>(
    ping: () => Promise<ProjectPing>,
    dispatch: (projectFile: string) => Promise<T>,
  ): Promise<T> {
    const live = await this.attach(ping);
    try {
      return await dispatch(live.editorPath);
    } catch (error) {
      if (error instanceof Error && error.message.startsWith("k2_project_mismatch:")) {
        // The editor refused the command before dispatch. It is safe to rebind and send it.
        this.attachment = undefined;
        return dispatch((await this.attach(ping)).editorPath);
      }
      if (error instanceof BridgeUnavailableError) this.attachment = undefined;
      throw error;
    }
  }

  async projectFile(ping?: () => Promise<ProjectPing>): Promise<string> {
    if (this.pinned) return this.pinned;
    const expectedPath = this.expected && extname(this.expected).toLowerCase() === ".uproject"
      ? this.expected : undefined;
    if (ping && !this.configured && !expectedPath) {
      try {
        return (await this.attach(ping)).canonical;
      } catch (error) {
        if (!(error instanceof BridgeUnavailableError)) throw error;
      }
    }
    const file = this.configured ?? expectedPath ?? await findProject(dirname(fileURLToPath(import.meta.url)))
      ?? await findProject(process.cwd());
    if (!file) {
      throw new Error("Set K2_PROJECT to the .uproject file, run from its directory, or pass an absolute asset filename.");
    }
    return this.bind(file);
  }

  async offlineFile(path: string): Promise<string> {
    const relative = gameAssetRelative(path);
    const project = dirname(await this.projectFile());
    for (const extension of [".uasset", ".umap"]) {
      const file = join(project, "Content", relative + extension);
      if ((await stat(file).catch(() => undefined))?.isFile()) return file;
    }
    throw new Error(`No saved asset at ${path} in ${project}.`);
  }

  async gitBlueprintFile(path: string, ping: () => Promise<ProjectPing>): Promise<string> {
    const relative = gameAssetRelative(path);
    return join(dirname(await this.projectFile(ping)), "Content", relative + ".uasset");
  }
}
