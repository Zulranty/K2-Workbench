import { createHash } from "node:crypto";
import { realpath } from "node:fs/promises";
import { isAbsolute } from "node:path";
import { BridgeUnavailableError } from "./bridgeClient.js";
import { capGraphSummary, type SummaryNodeLike } from "./graphSummary.js";
import { readSavedAsset, readSavedPinGraphs } from "./savedAsset.js";
import { ProjectContext } from "./projectContext.js";

type Source = "auto" | "disk" | "live";
const summaryFields = ["nodes", "links", "values"] as const;
const pinFields = ["titles", "types", "metadata", "all"] as const;
export const blueprintReadFields = [...summaryFields, ...pinFields] as const;
export type BlueprintFields = typeof blueprintReadFields[number];
type SummaryFields = typeof summaryFields[number];
type PinFields = typeof pinFields[number];

export function isPinReadField(field: BlueprintFields | undefined): field is PinFields {
  return pinFields.some((value) => value === field);
}

type ReadOptions = {
  path: string;
  graphName?: string;
  graphNames?: string[];
  source?: Source;
  match?: string;
  revision?: string;
  snapshot?: boolean;
  detail?: "summary" | "pins";
  fields?: BlueprintFields;
};
type LiveNode = SummaryNodeLike & { id: string; name: string };
type Route = { source: "disk"; file: string } |
  { source: "live"; assetKey: string; file?: string; nodes: LiveNode[]; canonical?: boolean; editBase?: string };
type Summary = { nodes: Record<string, SummaryNodeLike>; omitted?: number };
type Cursor = { view: string; revision: string; request: number; editBase?: string };
type ResolveInEditor = (params: Record<string, unknown>) => Promise<Route>;
type SavedGraph = Record<string, unknown> & { rev: string; base?: string };

const diskRevision = /^(?:[0-9a-f]{16}|[0-9a-f]{64})$/i;
const diskSummaryRevision = /^disk:[0-9a-f]{16}$/i;
const liveRevision = /^live:[0-9a-f]{16}$/i;

interface CompactSummaryNode extends Pick<SummaryNodeLike, "title" | "type" | "values" | "ghost" | "runsOn"> {
  pins?: string[];
}

/** Project a summary for the implicit MCP cursor. Full JSON keeps explicit revision metadata. */
export function compactBlueprintResponse(response: Record<string, unknown>): Record<string, unknown> {
  const { source, kind, nodes, removed, omitted } = response;
  const output: Record<string, unknown> = { source, kind };
  if (nodes) {
    // Both live and disk summaries have this shape after normalization. Typed pin views bypass it.
    const entries = Object.entries(nodes as Record<string, CompactSummaryNode>);
    const groups = new Map<string, [string, CompactSummaryNode][]>();
    for (const [id, node] of entries) {
      const signature = JSON.stringify([node.title, node.type]);
      const group = groups.get(signature);
      if (group) group.push([id, node]);
      else groups.set(signature, [[id, node]]);
    }

    const shared: unknown[][] = [];
    const rows = new Map<string, unknown[]>();
    for (const group of groups.values()) {
      const first = group[0][1];
      const sharedId = group.length >= 3 ? shared.length : undefined;
      const common = new Set<string>();
      if (sharedId !== undefined) {
        const defaults = Object.entries(first.values ?? {}).filter(([pin, value]) =>
          group.every(([, node]) => node.values?.[pin] === value)
        );
        for (const [pin] of defaults) common.add(pin);
        shared.push(defaults.length ? [first.title, first.type, Object.fromEntries(defaults)] : [first.title, first.type]);
      }

      for (const [id, node] of group) {
        const { title, type, pins, values, ghost, runsOn } = node;
        const distinct = common.size ? Object.entries(values ?? {}).filter(([pin]) => !common.has(pin)) : [];
        const defaults = common.size ? (distinct.length ? Object.fromEntries(distinct) : undefined) : values;
        const row = [...(sharedId === undefined ? [title, type] : [sharedId]), pins, defaults, ghost, runsOn];
        while (row.length && row[row.length - 1] === undefined) row.pop();
        rows.set(id, row);
      }
    }
    if (shared.length) output.shared = shared;
    output.nodes = Object.fromEntries(entries.map(([id]) => [id, rows.get(id)]));
  }
  if (removed !== undefined) output.removed = removed;
  if (omitted !== undefined) output.omitted = omitted;
  return output;
}

export function projectPinResponse(result: Record<string, unknown> & { rev: string }, fields?: PinFields) {
  if (fields === "all" || result.unchanged) return result;
  const { titles, types, ...pins } = result;
  if (!fields) return pins;
  const { graph, rev, base, scope } = pins;
  return {
    graph, rev, base, scope,
    ...(fields !== "types" && titles !== undefined ? { titles } : {}),
    ...(fields !== "titles" && types !== undefined ? { types } : {}),
  };
}

function remember<K, V>(map: Map<K, V>, key: K, value: V, limit: number): void {
  map.delete(key);
  map.set(key, value);
  if (map.size > limit) map.delete(map.keys().next().value!);
}

function fileKey(path: string): string {
  return process.platform === "win32" ? path.toLowerCase() : path;
}

function validGraphName(name: string): boolean {
  return !!name.trim() && !name.startsWith("-") && !name.includes("::");
}

function graphScope(asset: string, graph: string, terms: string[], detail: string, fields?: BlueprintFields): string {
  return JSON.stringify([asset, graph, terms, detail, ...(fields ? [fields] : [])]);
}

function liveSummary(nodes: LiveNode[], terms: string[]): Summary {
  let selected = nodes;
  if (terms.length > 0) {
    const names = new Set(nodes.map((node) => node.name.toLowerCase()));
    const selectors = terms.map((term) => ({ term, compact: term.replace(/\s+/g, "") }));
    selected = nodes.filter((node) => {
      const name = node.name.toLowerCase();
      return selectors.some(({ term, compact }) => {
        if (names.has(term)) return name === term;
        return node.id.toLowerCase().startsWith(term) ||
          [name, node.type, node.title].some((value) => value?.toLowerCase().replace(/\s+/g, "").includes(compact));
      });
    });
  }
  const view = capGraphSummary({ nodes: selected });
  return {
    nodes: Object.fromEntries((view.nodes ?? []).map(({ id, ...node }) => [id, node])),
    ...(view.truncated ? { omitted: view.omitted as number } : {}),
  };
}

export class BlueprintReader {
  private readonly cursors = new Map<string, Cursor>();
  private readonly history = new Map<string, Map<string, Summary>>();
  private request = 0;

  constructor(private readonly resolveInEditor: ResolveInEditor, private readonly project = new ProjectContext()) {}

  private async route(path: string, graphName: string, source: Source, terms: string[], fields?: SummaryFields): Promise<Route> {
    const isFile = isAbsolute(path) && /\.(uasset|umap)$/i.test(path);
    if (isFile && source === "disk") return { source, file: path };
    if (!isFile && !path.replace(/\\/g, "/").startsWith("/")) {
      throw new Error("Provide an Unreal Blueprint path or an absolute .uasset/.umap filename.");
    }
    try {
      return await this.resolveInEditor({ [isFile ? "file" : "path"]: path, graphName, source,
        ...(fields ? { fields } : {}),
        ...(terms.length ? { match: terms.join(",") } : {}) });
    } catch (error) {
      if (source === "live" || !(error instanceof BridgeUnavailableError)) throw error;
      return { source: "disk", file: isFile ? path : await this.project.offlineFile(path) };
    }
  }

  async read({
    path, graphName, graphNames, source = "auto", match, revision, snapshot, detail, fields,
  }: ReadOptions): Promise<Record<string, unknown>> {
    if (revision && !diskRevision.test(revision) && !diskSummaryRevision.test(revision) && !liveRevision.test(revision)) {
      throw new Error("Use a revision returned by k2_read_blueprint.");
    }
    if (revision && snapshot) throw new Error("Choose revision or snapshot.");
    const terms = match?.trim() && match.trim() !== "*" ? match.toLowerCase().split(",").map((part) => part.trim()) : [];
    if (terms.some((term) => !term)) throw new Error("Give a node name or title between commas.");

    if (graphNames) {
      if (graphName !== undefined) throw new Error("Choose graphName or graphNames.");
      if (source === "live" || detail === "summary" || (fields && !isPinReadField(fields)) ||
        (revision && !diskRevision.test(revision))) {
        throw new Error("graphNames requires saved pin reads and a saved pin revision if provided.");
      }
      if (!graphNames.length || graphNames.some((name) => !validGraphName(name)) || new Set(graphNames).size !== graphNames.length) {
        throw new Error("Provide distinct Blueprint graph names.");
      }
      return this.readPinBatch(path, graphNames, terms, fields, snapshot ? undefined : revision?.toLowerCase(), !!snapshot);
    }

    graphName ??= "EventGraph";
    if (!validGraphName(graphName)) throw new Error("Expected a Blueprint graph name.");
    const request = ++this.request;
    const savedRevision = revision ? diskRevision.test(revision) || diskSummaryRevision.test(revision) : false;
    const pinProjection = isPinReadField(fields);
    const summarySelection = pinProjection ? undefined : fields;
    const readDetail = detail ?? (pinProjection || (revision && diskRevision.test(revision) && source !== "live") ? "pins" : "summary");
    if (readDetail === "pins" && source === "live") throw new Error('Use source "disk" or "auto" for the saved pin view.');
    if (summarySelection && readDetail === "pins") throw new Error("Use nodes, links or values with the summary view.");
    if (pinProjection && readDetail === "summary") throw new Error("Use titles, types, metadata or all with the saved pin view.");
    const requestedSource = source === "auto" && (readDetail === "pins" || savedRevision) ? "disk" : source;
    const route = await this.route(path, graphName, requestedSource, terms, summarySelection);
    const file = route.file ? await realpath(route.file).catch((error: unknown) => {
      if (route.source === "disk") throw error;
      return undefined;
    }) : undefined;
    const asset = fileKey(file ?? (route.source === "live" ? route.assetKey : route.file));
    const scope = graphScope(asset, graphName, terms, readDetail, fields);
    const view = JSON.stringify([route.source, scope]);
    const cursor = JSON.stringify([requestedSource === "disk", scope]);
    const previous = this.cursors.get(cursor);
    const since = snapshot ? undefined : revision?.toLowerCase() ?? (previous?.view === view ? previous.revision : undefined);
    let response: Record<string, unknown> & { rev: string };
    let editBase: string | undefined;

    if (route.source === "disk") {
      const summary = readDetail === "summary";
      const matchingRevision = summary ? diskSummaryRevision : diskRevision;
      const result = JSON.parse(await readSavedAsset({
        file: file ?? route.file,
        graph: graphName,
        node: terms.join(",") || undefined,
        cache: true,
        summary,
        canonical: summary,
        fields: summarySelection,
        since: since && matchingRevision.test(since) ? (summary ? since.slice(5) : since) : undefined,
      })) as SavedGraph;
      editBase = result.editBase as string | undefined;
      delete result.editBase;
      if (summary) {
        result.rev = `disk:${result.rev}`;
        if (result.base) result.base = `disk:${result.base}`;
      }
      response = result.unchanged
        ? { kind: "unchanged", graph: result.graph, rev: result.rev }
        : {
          kind: result.base ? "delta" : "snapshot",
          ...(summary ? result : projectPinResponse(result, pinProjection ? fields : undefined)),
        };
    } else {
      // Older editors can still return a full view. Keep the requested contract at the MCP boundary.
      const sourceNodes = summarySelection ? route.nodes.map((node) => ({
        ...node, ...(summarySelection !== "links" ? { connectedPins: undefined } : {}),
        ...(summarySelection !== "values" ? { values: undefined } : {}),
      })) : route.nodes;
      const summary = liveSummary(sourceNodes, route.canonical ? [] : terms);
      editBase = route.editBase;
      const rev = "live:" + createHash("sha256").update(JSON.stringify([view, summary])).digest("hex").slice(0, 16);
      const history = this.history.get(view) ?? new Map<string, Summary>();
      const base = since ? history.get(since) : undefined;
      const header = { graph: graphName, rev };
      if (since === rev) {
        response = { kind: "unchanged", ...header, ...(summary.omitted ? { omitted: summary.omitted } : {}) };
      } else if (since && base) {
        const nodes = Object.fromEntries(Object.entries(summary.nodes).filter(([id, node]) =>
          JSON.stringify(base.nodes[id]) !== JSON.stringify(node)
        ));
        const removed = Object.keys(base.nodes).filter((id) => !Object.hasOwn(summary.nodes, id));
        response = {
          kind: "delta", ...header, base: since,
          ...(Object.keys(nodes).length ? { nodes } : {}),
          ...(removed.length ? { removed } : {}),
          ...(base.omitted !== summary.omitted ? { omitted: summary.omitted ?? 0 } : {}),
        };
      } else {
        response = { kind: "snapshot", ...header, ...summary };
      }
      remember(history, rev, summary, 4);
      remember(this.history, view, history, 32);
    }

    if ((this.cursors.get(cursor)?.request ?? 0) < request) {
      remember(this.cursors, cursor, { view, revision: response.rev, request, editBase }, 128);
    }
    const exposeBase = editBase && (response.kind !== "unchanged" || previous?.editBase !== editBase);
    return { source: route.source, ...response, ...(exposeBase ? { editBase } : {}) };
  }

  private async readPinBatch(path: string, graphNames: string[], terms: string[], fields: PinFields | undefined,
    revision: string | undefined, snapshot: boolean): Promise<Record<string, unknown>> {
    const request = ++this.request;
    const route = await this.route(path, graphNames[0], "disk", []);
    if (route.source !== "disk") throw new Error("The Blueprint pin batch requires a saved asset file.");
    const file = await realpath(route.file);
    const asset = fileKey(file);
    const match = terms.join(",") || undefined;
    const selections = graphNames.map((graph) => {
      const scope = graphScope(asset, graph, terms, "pins", fields);
      const cursor = JSON.stringify([true, scope]);
      const view = JSON.stringify(["disk", scope]);
      const previous = this.cursors.get(cursor);
      const since = snapshot ? undefined : revision ?? (previous?.view === view ? previous.revision : undefined);
      return { graph, match, since, cursor, view };
    });
    const records = (await readSavedPinGraphs(file, selections)).split(/\r?\n/).map((line) => JSON.parse(line) as SavedGraph);
    if (records.length !== selections.length || records.some(({ graph, rev }, index) =>
      graph !== selections[index].graph || typeof rev !== "string" || !diskRevision.test(rev))) {
      throw new Error("The uasset worker returned an incomplete graph batch.");
    }
    const rev = records[0].rev;
    if (records.some((record) => record.rev !== rev)) {
      throw new Error("The saved asset changed while reading its graphs. Retry the batch.");
    }
    const graphs = Object.fromEntries(selections.map(({ graph, cursor, view }, index) => {
      const { editBase, ...result } = records[index];
      if ((this.cursors.get(cursor)?.request ?? 0) < request) {
        remember(this.cursors, cursor, { view, revision: result.rev, request, editBase: editBase as string | undefined }, 128);
      }
      if (result.unchanged) return [graph, { kind: "unchanged" }];
      const { graph: _, rev: __, ...payload } = projectPinResponse(result, fields);
      return [graph, { kind: result.base ? "delta" : "snapshot", ...payload, ...(editBase ? { editBase } : {}) }];
    }));
    return records.every((record) => record.unchanged) ? { source: "disk", kind: "unchanged", rev }
      : { source: "disk", rev, graphs };
  }
}
