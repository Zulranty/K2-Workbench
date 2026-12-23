import type { CallToolResult } from "@modelcontextprotocol/sdk/types.js";
import { z } from "zod/v4";
import type { ActorListLike } from "./actorList.js";
import { compactBuildArgs, expandCompactBuild } from "./compactBuild.js";
import { probeRuntime, runtimeArgs } from "./editorWorkflows.js";
import type { GraphSummaryLike } from "./graphSummary.js";
import { profileRequest } from "./profiling.js";

type Args = Record<string, unknown>;
type JsonResult = (value: unknown) => CallToolResult;

interface CompactDependencies {
  bridge: { send<T>(cmd: string, args: Args): Promise<T> };
  jsonResult: JsonResult;
  errorResult(error: unknown): CallToolResult;
  savedAfter<T extends object>(result: T, path: string, save?: boolean): Promise<T & { saved: boolean }>;
}

const compactPlayArgs = z.object({
  numPlayers: z.number().int().min(1).max(4).optional(),
  listenServer: z.boolean().optional(),
  viewport: z.boolean().optional(),
  checkProjectCompileErrors: z.boolean().optional().describe("Run K2's project-wide Blueprint compile-error check before PIE. Off by default."),
  ignoreCompileErrors: z.boolean().optional(),
  ready: z.object(runtimeArgs).strict().optional().describe("Wait for these PIE requirements in the same call."),
}).strict();
const compactRemoveFunctionArgs = z.object({
  path: z.string().min(1),
  functionName: z.string().min(1).optional(),
  name: z.string().min(1).optional(),
  nodes: z.array(z.string().min(1)).min(1).max(64).optional().describe("Node IDs to remove before the function, in one undo entry."),
  g: z.string().min(1).optional().describe("Graph for nodes, defaults to EventGraph."),
  force: z.boolean().optional(),
  save: z.boolean().optional(),
}).strict();


interface PreparedOperation {
  args: Args;
  full?: boolean;
  ready?: z.infer<typeof compactPlayArgs>["ready"];
  run?: () => Promise<CallToolResult>;
}

type FinishOperation = (
  value: Args, input: PreparedOperation, signal: AbortSignal,
) => CallToolResult | undefined | Promise<CallToolResult | undefined>;

interface CompactOperation {
  tool: string;
  description?: string;
  docs?: Args;
  singleDocs?: Args;
  schema?: (schema: z.ZodObject) => z.ZodType;
  prepare?: (args: Args) => PreparedOperation;
  finish?: FinishOperation;
  compactJson?: boolean;
}

/** One schema drives both operation docs and validation before positional inputs are expanded. */
function withInput<Schema extends z.ZodType>(schema: Schema, prepare: (input: z.output<Schema>) => PreparedOperation) {
  return { schema: () => schema, prepare: (args: Args) => prepare(schema.parse(args)) };
}

/** Render compact rows directly from the summary, before the MCP boundary serializes it. */
export function compactSummaryRows(summary: GraphSummaryLike) {
  if (!Array.isArray(summary.nodes)) return summary;
  return {
    ...summary,
    nodes: summary.nodes.map(({ id, type, title, ...details }) =>
      Object.keys(details).length ? [id, type, title, details] : [id, type, title]),
  };
}

/** Shape an existing named-tool reply for an operation that needs custom confirmation. */
export async function finishCompactReply(
  result: CallToolResult, finish: FinishOperation, input: PreparedOperation, signal: AbortSignal, jsonResult: JsonResult,
): Promise<CallToolResult> {
  const first = result.content?.[0];
  if (result.isError || result.content?.length !== 1 || first?.type !== "text") return result;
  const value = JSON.parse(first.text ?? "{}") as Args;
  const finished = await finish(value, input, signal);
  if (finished) return finished;
  return value.success === true && !(value.messages as { length?: number } | undefined)?.length &&
    !value.warningCount && !value.errorCount ? jsonResult({ success: true }) : result;
}

export function createCompactOperations({ bridge, jsonResult, errorResult, savedAfter }: CompactDependencies) {
  async function removeFunctionAndNodes(args: z.infer<typeof compactRemoveFunctionArgs>) {
    const { path, nodes, g, force, save } = args;
    const functionName = args.functionName ?? args.name;
    if (!functionName) return errorResult("Provide functionName or name.");
    const steps = (nodes ?? []).map((nodeId) => ({ cmd: "remove_node", params: { path, nodeId, graphName: g ?? "EventGraph" } }));
    try {
      const result = await bridge.send<{
        completed: number;
        results: { result: { result?: { removed?: string; callsLeftBroken?: number }; error?: string } }[];
        failedStep?: number;
        note?: string;
      }>("run_batch", {
        label: "Remove function",
        steps: [...steps, { cmd: "remove_function", params: { path, functionName, force } }],
      });
      const last = result.results.at(-1)?.result;
      if (result.completed !== steps.length + 1 || !last?.result?.removed) {
        return { ...jsonResult({
          completed: result.completed, failedStep: result.failedStep, error: last?.error ?? result.note,
          undoableAsOne: true,
        }), isError: true };
      }
      return jsonResult(await savedAfter({ ...last.result, nodesRemoved: steps.length }, path, save));
    } catch (error) {
      return errorResult(error);
    }
  }

  async function waitForPIE(running: boolean, value: Args, { ready }: PreparedOperation, signal: AbortSignal) {
    if (running ? value.requested !== true : typeof value.wasRunning !== "boolean") return undefined;
    try {
      if (running && ready) {
        const status = await probeRuntime(bridge, { waitMs: 5_000, ...ready }, signal);
        return { ...jsonResult({ ...status, projectCompileCheckSkipped: value.projectCompileCheckSkipped,
          startedDespiteBrokenBlueprints: value.startedDespiteBrokenBlueprints }),
          ...(!status.ready ? { isError: true } : {}) };
      }
      const deadline = performance.now() + 5_000;
      do {
        signal.throwIfAborted();
        const status = await bridge.send<{ running: boolean }>("pie_status", {});
        if (status.running === running) {
          return jsonResult({ running, projectCompileCheckSkipped: value.projectCompileCheckSkipped,
            startedDespiteBrokenBlueprints: value.startedDespiteBrokenBlueprints });
        }
        await new Promise((resolve) => setTimeout(resolve, 50));
      } while (performance.now() < deadline);
      return { ...jsonResult({ ...value, error: "PIE did not reach the requested state. Check its current status." }), isError: true };
    } catch (error) {
      return { ...jsonResult({ ...value, error: error instanceof Error ? error.message : String(error) }), isError: true };
    }
  }

  return new Map<string, CompactOperation>([
    ["read", { tool: "k2_read_blueprint" }],
    ["set", { tool: "k2_set_pin" }],
    ["patch", {
      tool: "k2_apply_blueprint_patch",
      description: 'Edit Blueprint graphs or member metadata. A clear exec splice is placed automatically. Explicit splice: ["insert",out,in,newIn,newOut]. Close a chain: ["delete",node,"reconnect"].',
      singleDocs: { locals: [
        ["local", "name", "type", "default?"],
        ["rename-local", "name", "newName"],
        ["type-local", "name", "type", "default?"],
        ["default-local", "name", "value"],
        ["remove-local", "name", "disconnect?"],
        ["get-local", "alias", "name"],
        ["set-local", "alias", "name"],
      ], metadata: [
        ["function-meta", "category", "UI"],
        ["function-meta", "access", "public"],
        ["function-meta", "description", "Describe the function"],
        ["variable-meta", "memberName", "category", "Internal"],
        ["variable-meta", "memberName", "access", "private"],
        ["variable-meta", "memberName", "blueprintReadOnly", "true"],
        ["variable-meta", "memberName", "description", "Describe the variable"],
      ], variableSettings: "Use any unreal_set_variable_details field as a variable-meta key.", types: "int, vector, type[], type<set>, map<key,value>, actor:, object:, class:, softobject:, softclass:, interface:, enum:, struct:. Use a name or full asset path after :." },
    }],
    ["bp", { tool: "unreal_create_blueprint", finish: ({ path, saved }) => jsonResult({ path, saved }) }],
    ["fn", {
      tool: "unreal_create_function",
      finish: ({ inputCount, outputCount, ...created }) => jsonResult(created),
    }],
    ["build", {
      tool: "unreal_build_graph",
      description: "Build nodes, wires and pin defaults in one graph.",
      docs: { pins: ["then", "execute", "self"] },
      ...withInput(compactBuildArgs, (input) => ({ args: expandCompactBuild(input), full: input.report === "full" })),
      finish: ({ layout, mode, ...report }) => jsonResult(report),
    }],
    ["summary", {
      tool: "unreal_read_blueprint_summary",
      description: "Graph summary. Rows are [id,type,title,details?]. Details include wiring and requested values or positions.",
      compactJson: true,
    }],
    ["widget-tree", { tool: "unreal_list_widgets" }],
    ["widget-inspect", { tool: "k2_widget_inspect" }],
    ["widget-patch", { tool: "k2_widget_patch" }],
    ["widget-preview", { tool: "k2_widget_preview" }],
    ["material-inspect", { tool: "k2_material_inspect" }],
    ["material-patch", { tool: "k2_material_patch" }],
    ["material-instance", { tool: "k2_material_instance" }],
    ["material-preview", { tool: "k2_material_preview" }],
    ["move-widget", { tool: "unreal_move_widget" }],
    ["remove-widget", { tool: "unreal_remove_widget" }],
    ["compile", { tool: "unreal_compile_blueprint", finish: () => undefined }],
    ["save", { tool: "unreal_save_blueprint", prepare: (args) => ({ args: { verify: true, ...args } }) }],
    ["rmfn", {
      tool: "unreal_remove_function",
      description: "Remove a function and optionally specified nodes first. One undo entry. Stops on failure.",
      ...withInput(compactRemoveFunctionArgs, ({ nodes, g, ...args }) => {
        if (nodes) return { args, run: () => removeFunctionAndNodes({ nodes, g, ...args }) };
        if (g) throw new Error("Provide nodes when specifying g.");
        return { args };
      }),
      finish: ({ callsLeftBroken, ...result }) => result.removed && callsLeftBroken === 0 ? jsonResult(result) : undefined,
    }],
    ["rmnode", {
      tool: "unreal_remove_node",
      description: "Remove one node. Graph defaults to EventGraph.",
      schema: (schema) => schema.partial({ graphName: true }),
      prepare: (args) => ({ args: { graphName: "EventGraph", ...args } }),
      finish: ({ removed }) => removed === true ? jsonResult({ removed: true }) : undefined,
    }],
    ["spawn", {
      tool: "unreal_spawn_actor",
      finish: ({ actor, label }) => typeof actor === "string" ? jsonResult({ actor, label }) : undefined,
    }],
    ["rmactor", {
      tool: "unreal_delete_actor",
      async finish({ deleted, class: actorClass }, { args }) {
        if (typeof deleted !== "string" || typeof actorClass !== "string") return undefined;
        const confirmation = { deleted, saved: false };
        try {
          const current = await bridge.send<ActorListLike>("list_actors", { classFilter: actorClass, maxResults: 2000 });
          const identifiers = [deleted.toLowerCase(), String(args.actor).toLowerCase()];
          const remains = current.actors?.some(({ label, name, class: actualClass }) => actualClass === actorClass &&
            identifiers.some((id) => label?.toLowerCase() === id || name?.toLowerCase() === id));
          if (current.actors && current.truncated === false && !remains) {
            return jsonResult({ ...confirmation, verified: true });
          }
          return jsonResult({ ...confirmation, verified: false, warning: "Actor absence could not be confirmed." });
        } catch (error) {
          return jsonResult({ ...confirmation, verified: false, warning: error instanceof Error ? error.message : String(error) });
        }
      },
    }],
    ["rmasset", {
      tool: "unreal_delete_asset",
      finish: ({ deleted, requested, warning }) =>
        typeof deleted === "number" && deleted > 0 && deleted === requested && !warning ? jsonResult({ deleted }) : undefined,
    }],
    ["play", {
      tool: "unreal_start_pie",
      description: "Start single-player PIE in the active viewport and wait for it. Pass viewport:false for normal editor placement.",
      ...withInput(compactPlayArgs, ({ ready, ...settings }) => ({
        args: { numPlayers: 1, listenServer: false, viewport: true, ...settings }, ready,
      })),
      finish: (value, input, signal) => waitForPIE(true, value, input, signal),
    }],
    ["stop", { tool: "unreal_stop_pie", finish: (value, input, signal) => waitForPIE(false, value, input, signal) }],
    ["pie", { tool: "unreal_pie_status" }],
    ["possess", { tool: "unreal_possess_pie" }],
    ["index", { tool: "unreal_index_project" }],
    ["runtime", { tool: "k2_runtime_probe" }],
    ["profile", { tool: "k2_profile", schema: () => profileRequest }],
    ["input", { tool: "k2_virtual_input" }],
    ["auto", { tool: "k2_automation" }],
    ["tests", { tool: "unreal_run_tests" }],
    ["ftest", { tool: "k2_functional_tests" }],
    ["frame", { tool: "k2_frame" }],
    ["png", { tool: "k2_texture_png" }],
    ["snapshot", { tool: "k2_blueprint_snapshot" }],
    ["layout", { tool: "k2_layout_selection" }],
    ["bp-structure", { tool: "k2_blueprint_structure" }],
    ["timeline", { tool: "k2_blueprint_timeline" }],
    ["bp-debug", { tool: "k2_blueprint_debug" }],
    ["refactor", { tool: "k2_blueprint_refactor" }],
    ["paste", { tool: "k2_paste_clipboard" }],
    ["author", { tool: "k2_author_plan" }],
    ["backup", { tool: "k2_asset_backup" }],
    ["diff", { tool: "k2_asset_diff" }],
    ["console", { tool: "unreal_run_console_command" }],
  ]);
}
