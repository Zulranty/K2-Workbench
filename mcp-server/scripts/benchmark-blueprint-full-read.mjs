import assert from "node:assert/strict";
import { execFile } from "node:child_process";
import { createHash } from "node:crypto";
import { mkdir, readFile, stat, writeFile } from "node:fs/promises";
import { dirname, join, relative, resolve } from "node:path";
import { parseArgs, promisify } from "node:util";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { encode } from "gpt-tokenizer/encoding/o200k_base";
import { SERVER_PATH } from "./lib/mcpStdio.mjs";

const { values, positionals: graphs } = parseArgs({
  allowPositionals: true,
  options: {
    project: { type: "string" },
    "asset-path": { type: "string" },
    archive: { type: "string" },
    stock: { type: "string" },
    k2: { type: "string", default: SERVER_PATH },
    "stock-port": { type: "string" },
    "k2-port": { type: "string" },
    "k2-rust": { type: "string" },
    "skill-rust": { type: "string" },
    "verify-pin-fields": { type: "boolean" },
    "batch-pins": { type: "boolean" },
    repeats: { type: "string", default: "5" },
    output: { type: "string" },
  },
});
for (const name of ["project", "asset-path", "archive", "stock", "stock-port", "k2-port", "k2-rust", "skill-rust", "output"]) {
  assert(values[name], `Pass --${name}`);
}
assert(graphs.length && new Set(graphs).size === graphs.length, "Pass distinct graph names");
assert(/^\/Game\/[\w/-]+$/.test(values["asset-path"]) && !values["asset-path"].includes("//"));
const project = resolve(values.project);
const root = dirname(project);
const archive = resolve(values.archive);
const assetPath = values["asset-path"];
const file = join(root, "Content", `${assetPath.slice(6)}.uasset`);
const repeats = Number(values.repeats);
assert(Number.isInteger(repeats) && repeats > 0);
const execute = promisify(execFile);
const round = (n) => Math.round(n * 100) / 100;
const tokens = (s) => encode(s).length;
const quote = (s) => "'" + s.replaceAll("'", "''") + "'";
const digest = async (path) => createHash("sha256").update(await readFile(path)).digest("hex");
const forwardSlashes = (path) => path.replaceAll("\\", "/");
const skillRust = forwardSlashes(resolve(values["skill-rust"]));
const k2Rust = resolve(values["k2-rust"]);
const output = resolve(values.output);
await mkdir(dirname(output), { recursive: true });
assert.notEqual(file.toLowerCase(), archive.toLowerCase(), "Use a copy of the archived asset");
const sha256 = await digest(archive);
assert.equal(await digest(file), sha256);

const variants = ["stock", "k2-summary", "k2-pins", "skill"];
const report = {
  encoding: "o200k_base", project, archive, file, assetPath, sha256, graphs, repeats, batchPins: !!values["batch-pins"],
  binaries: { cli: await digest(skillRust), k2Rust: await digest(k2Rust) },
  preparation: {}, coverage: {}, data: {},
};
const clients = new Map();
const firstSummaries = new Map();
const firstPinViews = new Map();
const firstPinResponses = new Map();

const summaryArgs = (graphName) => ({ path: assetPath, graphName, maxNodes: 5000, withPinValues: true });
const stockCall = (tool, args) => ({ name: "unreal_call_tool", arguments: { tool, args } });
const k2Call = (op, args, inline = false) => ({ name: "k2_call", arguments: { op, args, ...(inline ? { output: "inline" } : {}) } });

function measured(input, output, started) {
  return { input, output, tokens: input + output, ms: round(performance.now() - started) };
}

async function invoke(id, request) {
  const started = performance.now();
  const response = await clients.get(id).callTool(request, undefined, { timeout: 90_000 });
  const elapsed = round(performance.now() - started);
  assert(!response.isError, JSON.stringify(response.content));
  const blocks = response.content.filter((part) => part.type === "text").map(({ text }) => text);
  const body = JSON.parse(blocks[0]);
  assert(!body.file, "Received a file reference instead of inline data");
  return {
    body, result: { ...measured(tokens(JSON.stringify(request)), blocks.reduce((sum, block) => sum + tokens(block), 0), started), ms: elapsed },
  };
}

async function connect(id, server, profile, port, plugin) {
  const client = new Client({ name: "blueprint-full-read-benchmark", version: "1" });
  clients.set(id, client);
  const started = performance.now();
  await client.connect(new StdioClientTransport({
    command: process.execPath, args: [resolve(server)], stderr: "ignore",
    env: { ...process.env, UNREAL_MCP_BRIDGE_PORT: port, UNREAL_MCP_PROFILE: profile,
      UNREAL_MCP_MODE: "standard", UNREAL_MCP_REPEAT_NOTICE: "off", K2_PROJECT: project, K2_UASSET_EXE: k2Rust },
  }));
  const handshakeMs = round(performance.now() - started);
  const { tools } = await client.listTools();
  assert.deepEqual(tools.map(({ name }) => name).sort(),
    id === "stock" ? ["unreal_call_tool", "unreal_doctor", "unreal_enable_tools", "unreal_list_tools", "unreal_ping"] : ["k2_call"]);
  const ping = await invoke(id, id === "stock" ? { name: "unreal_ping", arguments: {} } : k2Call("unreal_ping", {}));
  assert.equal(ping.body.plugin, plugin);
  assert.equal(resolve(ping.body.projectFile).toLowerCase(), project.toLowerCase());
  report.preparation[id] = {
    profile, handshakeMs, instructions: tokens(client.getInstructions() ?? ""), definitions: tokens(JSON.stringify(tools)),
    engine: ping.body.engineVersion, ping: ping.result,
  };
}

function summaryNodes(body, graph) {
  assert.equal(body.graphName, graph);
  assert(!body.truncated && !body.omitted, `${graph}: summary was truncated`);
  assert(Array.isArray(body.nodes) && body.nodes.length);
  const nodes = body.nodes.map((row) => {
    if (!Array.isArray(row)) return row;
    const [id, type, title, details] = row;
    return { id, type, title, ...details };
  });
  if (body.totalNodes !== undefined) assert.equal(nodes.length, body.totalNodes);
  return Object.fromEntries(nodes.map((node) => [node.id, node]));
}

function pinNames(body, graph) {
  assert.equal(body.graph, graph);
  assert(body.nodes && !body.omitted && !body.truncated, `${graph}: expected all saved pins`);
  const result = {};
  for (const [node, directions] of Object.entries(body.nodes)) {
    result[node] = directions.map((pins) => pins.map(([address]) => address.slice(address.indexOf(".") + 1)).sort());
  }
  return result;
}

async function mcpRead(variant, graph, phase) {
  const request = variant === "stock" ? stockCall("unreal_read_blueprint_summary", summaryArgs(graph))
    : variant === "k2-summary" ? k2Call("summary", summaryArgs(graph), true)
      : k2Call("read", { path: assetPath, graphName: graph, detail: "pins", ...(phase === "snapshot" ? { snapshot: true } : {}) }, true);
  const { body, result } = await invoke(variant === "stock" ? "stock" : "k2", request);
  if (variant !== "k2-pins") {
    const nodes = summaryNodes(body, graph);
    if (variant === "stock" && phase === "first") firstSummaries.set(graph, nodes);
    else assert.deepEqual(nodes, firstSummaries.get(graph), `${graph}: summaries differ`);
    return { ...result, nodes: Object.keys(nodes).length };
  }
  assert.equal(body.source, "disk");
  assert.equal(body.kind, phase === "repeat" ? "unchanged" : "snapshot");
  if (phase === "repeat") return { ...result, unchanged: true };
  if (values["verify-pin-fields"]) {
    assert(!Object.hasOwn(body, "titles") && !Object.hasOwn(body, "types"), `${graph}: default returned pin dictionaries`);
  }
  const pins = pinNames(body, graph);
  if (phase === "first") {
    firstPinViews.set(graph, pins);
    if (values["verify-pin-fields"]) firstPinResponses.set(graph, body);
  }
  else assert.deepEqual(pins, firstPinViews.get(graph));
  return { ...result, nodes: Object.keys(pins).length };
}

async function skillRead(phase) {
  const args = [forwardSlashes(relative(root, file)), ...graphs, ...(phase === "snapshot" ? ["--snapshot"] : [])];
  const started = performance.now();
  const { stdout, stderr } = await execute(skillRust, args, {
    cwd: root, encoding: "utf8", windowsHide: true, timeout: 60_000, maxBuffer: 8 * 1024 * 1024,
  });
  const elapsed = round(performance.now() - started);
  assert(!stderr.trim(), stderr);
  const lines = stdout.trimEnd().split(/\r?\n/);
  const bodies = lines.map((line) => JSON.parse(line));
  assert.deepEqual(bodies.map(({ graph }) => graph), graphs);
  const details = {};
  for (const [idx, body] of bodies.entries()) {
    const graph = graphs[idx];
    if (phase === "repeat") assert.equal(body.unchanged, true, graph);
    else assert.deepEqual(pinNames(body, graph), firstPinViews.get(graph), `${graph}: K2 and skill saved pins differ`);
    details[graph] = { output: tokens(lines[idx]), ...(body.unchanged ? { unchanged: true } : {}) };
  }
  return {
    ...measured(tokens(`& ${[skillRust, ...args].map(quote).join(" ")}`), tokens(stdout.trimEnd()), started), ms: elapsed,
    calls: 1, details,
  };
}

async function batchPinRead(phase) {
  const { body, result } = await invoke("k2", k2Call("read", {
    path: assetPath, graphNames: graphs, ...(phase === "snapshot" ? { snapshot: true } : {}),
  }, true));
  assert.equal(body.source, "disk");
  if (phase === "repeat") {
    assert.deepEqual(body, { source: "disk", kind: "unchanged", rev: firstPinResponses.get(graphs[0]).rev });
    return { ...result, calls: 1 };
  }
  assert.deepEqual(Object.keys(body.graphs), graphs);
  for (const graph of graphs) {
    const row = { source: "disk", graph, rev: body.rev, ...body.graphs[graph] };
    assert.equal(row.kind, "snapshot");
    assert(!Object.hasOwn(row, "titles") && !Object.hasOwn(row, "types"));
    if (phase === "first") {
      firstPinViews.set(graph, pinNames(row, graph));
      firstPinResponses.set(graph, row);
    } else assert.deepEqual(row, firstPinResponses.get(graph));
  }
  return { ...result, calls: 1 };
}

async function run(variant, phase) {
  if (variant === "skill") return skillRead(phase);
  if (variant === "k2-pins" && values["batch-pins"]) return batchPinRead(phase);
  const started = performance.now();
  const details = {};
  for (const graph of graphs) details[graph] = await mcpRead(variant, graph, phase);
  const ms = round(performance.now() - started);
  const rows = Object.values(details);
  const total = (field) => rows.reduce((sum, row) => sum + row[field], 0);
  return { input: total("input"), output: total("output"), tokens: total("tokens"), ms,
    toolMs: round(total("ms")), calls: rows.length, details };
}

async function verifyBatchPinReads() {
  for (const graphName of graphs) {
    const args = { path: assetPath, graphName, detail: "pins" };
    const repeat = await invoke("k2", k2Call("read", args, true));
    assert.equal(repeat.body.kind, "unchanged");
    const snapshot = await invoke("k2", k2Call("read", { ...args, snapshot: true }, true));
    assert.deepEqual(snapshot.body, firstPinResponses.get(graphName));
  }
  if (graphs.length < 2) return;
  const [first, second] = graphs;
  const projection = { path: assetPath, fields: "types", match: "K2Node" };
  const read = await invoke("k2", k2Call("read", { ...projection, graphName: first }, true));
  assert.equal(read.body.kind, "snapshot");
  const mixed = await invoke("k2", k2Call("read", { ...projection, graphNames: [first, second] }, true));
  assert.equal(mixed.body.graphs[first].kind, "unchanged");
  assert.equal(mixed.body.graphs[second].kind, "snapshot");
}

function median(values) {
  const sorted = [...values].sort((a, b) => a - b);
  const middle = Math.floor(sorted.length / 2);
  return sorted.length % 2 ? sorted[middle] : round((sorted[middle - 1] + sorted[middle]) / 2);
}

async function verifyPinFields() {
  const checks = {};
  for (const graphName of graphs) {
    const args = { path: assetPath, graphName };
    const full = await invoke("k2", k2Call("read", { ...args, fields: "all" }, true));
    const { titles, types, ...pins } = full.body;
    assert.deepEqual(pins, firstPinResponses.get(graphName));
    const dictionaries = { titles, types };
    checks[graphName] = { all: full.result };
    for (const fields of ["titles", "types", "metadata"]) {
      const request = k2Call("read", { ...args, fields }, true);
      const { body, result } = await invoke("k2", request);
      const { source, kind, graph, rev, ...metadata } = body;
      assert.equal(source, "disk");
      assert.equal(kind, "snapshot");
      assert.equal(graph, graphName);
      assert.equal(rev, pins.rev);
      assert.deepEqual(metadata, fields === "metadata"
        ? Object.fromEntries(Object.entries(dictionaries).filter(([, value]) => value !== undefined))
        : dictionaries[fields] === undefined ? {} : { [fields]: dictionaries[fields] });
      assert.equal((await invoke("k2", request)).body.kind, "unchanged");
      checks[graphName][fields] = result;
    }
    assert.equal((await invoke("k2", k2Call("read", { ...args, detail: "pins" }, true))).body.kind, "unchanged");
  }
  return checks;
}

try {
  for (const cache of ["RustUAsset", "K2WorkbenchAsset"]) {
    await assert.rejects(stat(join(root, "Saved", cache, "pins")), { code: "ENOENT" },
      "Use a new fixture with empty package caches");
  }
  await connect("stock", values.stock, "search", values["stock-port"], "UnrealMCPBridge");
  await connect("k2", values.k2, "compact", values["k2-port"], "K2Workbench");
  assert.equal(report.preparation.stock.engine, report.preparation.k2.engine);
  const preload = await invoke("stock", stockCall("unreal_list_blueprint_graphs", { path: assetPath }));
  for (const graph of graphs) assert(preload.body.graphs.some(({ name }) => name === graph), `Missing graph ${graph}`);
  report.preparation.preload = preload.result;
  for (const phase of ["first", "repeat", "snapshot"]) {
    report.data[phase] = Object.fromEntries(variants.map((id) => [id, []]));
    for (let iteration = 0; iteration < (phase === "first" ? 1 : repeats); iteration++) {
      const offset = iteration % variants.length;
      for (const id of [...variants.slice(offset), ...variants.slice(0, offset)]) {
        const row = await run(id, phase);
        report.data[phase][id].push(row);
        console.log({ phase, id, iteration: iteration + 1, ms: row.ms, tokens: row.tokens, calls: row.calls });
      }
    }
  }
  if (values["batch-pins"]) {
    await verifyBatchPinReads();
    report.batchParity = true;
  }
  if (values["verify-pin-fields"]) report.pinFields = await verifyPinFields();
  for (const graph of graphs) {
    const nodes = Object.values(firstSummaries.get(graph));
    const saved = firstPinViews.get(graph);
    const active = nodes.filter(({ ghost, type }) => !ghost && type !== "EdGraphNode_Comment").length;
    const pins = Object.values(saved).flat(2).length;
    report.coverage[graph] = { editorNodes: nodes.length, editorExecutableNodes: active, savedNodes: Object.keys(saved).length, savedPins: pins };
  }
  report.medians = Object.fromEntries(Object.entries(report.data).map(([phase, runs]) => [phase,
    Object.fromEntries(Object.entries(runs).map(([variant, rows]) => [variant, {
      ...Object.fromEntries(["input", "output", "tokens", "ms", "calls"].map((key) => [key, median(rows.map((row) => row[key]))])),
      toolMs: median(rows.map((row) => row.toolMs ?? row.ms)),
    }])),
  ]));
  assert.equal(await digest(file), sha256);
  assert.equal(await digest(archive), sha256);
} catch (error) {
  report.error = error.message;
  throw error;
} finally {
  await Promise.allSettled([...clients.values()].map((client) => client.close()));
  await writeFile(output, JSON.stringify(report, null, 2) + "\n");
}
