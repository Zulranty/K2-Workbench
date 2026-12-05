import assert from "node:assert/strict";
import { execFile } from "node:child_process";
import { createHash, randomUUID } from "node:crypto";
import { mkdir, readFile, stat, writeFile } from "node:fs/promises";
import { basename, dirname, join, resolve } from "node:path";
import { parseArgs, promisify } from "node:util";
import { setTimeout as delay } from "node:timers/promises";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { encode } from "gpt-tokenizer/encoding/o200k_base";
import { SERVER_PATH } from "./lib/mcpStdio.mjs";

const { values: options } = parseArgs({ options: {
  project: { type: "string" },
  port: { type: "string" },
  server: { type: "string", default: SERVER_PATH },
  rust: { type: "string" },
  variant: { type: "string", default: "k2" },
  "legacy-k2": { type: "boolean" },
  "baseline-compact": { type: "boolean" },
  paired: { type: "boolean" },
  common: { type: "boolean" },
  "common-baseline": { type: "boolean" },
  "compare-to": { type: "string" },
  fingerprints: { type: "boolean" },
  suite: { type: "string" },
  "reuse-level": { type: "boolean" },
  samples: { type: "string", default: "3" },
  output: { type: "string" },
} });
assert(options.project && options.port && options.output, "Pass --project, --port and --output");
assert(["k2", "stock"].includes(options.variant), "--variant must be k2 or stock");
const stock = options.variant === "stock";
const paired = options.paired === true;
const common = options.common === true;
const baseline = options["common-baseline"] === true;
const packed = common && !stock && !baseline;
assert(!(common && paired), "Choose --common or --paired");
assert(!baseline || (common && !stock), "--common-baseline requires --common with K2");
assert(!options["compare-to"] || common, "--compare-to requires --common");
const fingerprints = paired || common || options.fingerprints === true;
const commonNodes = stock || paired;
const optimized = !common && !commonNodes && !options["legacy-k2"];
const optimizedCleanup = optimized && !options["baseline-compact"];
assert(!options["baseline-compact"] || optimized, "--baseline-compact is only for the full compact K2 scenario");
assert(!(optimized || fingerprints) || options.rust, "Pass --rust to independently check the saved graphs");
assert(!options.suite || /^[a-z0-9]{1,16}$/.test(options.suite), "Suite names use 1–16 lowercase letters and digits");
assert(!options["reuse-level"] || options.suite, "--reuse-level requires --suite");
const profile = common ? (stock ? "search" : "compact") : commonNodes ? "full" : "compact";
const project = resolve(options.project);
const samples = Number(options.samples);
assert(Number.isInteger(samples) && samples > 0, "--samples must be a positive integer");
assert.equal(basename(project), "K2Benchmark.uproject");
await stat(join(dirname(project), ".k2-workbench-benchmark"));

const output = resolve(options.output);
await mkdir(dirname(output), { recursive: true });
const suite = options.suite ?? randomUUID().slice(0, 8);
const level = `/Game/K2Bench/L_Lifecycle_${suite}`;
const system = "/Script/Engine.KismetSystemLibrary";
const setup = "AddBenchmarkCube";
const dispatcher = "OnCubeReady";
const handler = "HandleCubeReady";
const eventGraph = "EventGraph";
const bool = { name: "bReady", type: "bool" };
const mesh = "/Engine/BasicShapes/Cube.Cube";
const material = "/Engine/EngineMaterials/WorldGridMaterial.WorldGridMaterial";
const componentName = "BenchmarkCube";
const log = join(dirname(project), "Saved", "Logs", "K2Benchmark.log");

const report = {
  encoding: "o200k_base", variant: options.variant, paired, common, baseline, packed, optimized, optimizedCleanup, profile, project, level, samples,
  setup: [], runs: [],
};
const transport = new StdioClientTransport({
  command: process.execPath,
  args: [resolve(options.server)],
  stderr: "ignore",
  env: {
    ...process.env,
    UNREAL_MCP_MODE: "standard",
    UNREAL_MCP_PROFILE: profile,
    UNREAL_MCP_REPEAT_NOTICE: "off",
    UNREAL_MCP_BRIDGE_PORT: options.port,
    K2_PROJECT: project,
    ...(options.rust ? { K2_UASSET_EXE: resolve(options.rust) } : {}),
  },
});
const client = new Client({ name: "k2-blueprint-lifecycle-benchmark", version: "1" });
const round = (n) => Math.round(n * 100) / 100;
const tokens = (s) => encode(s).length;
const total = (rows, key) => rows.reduce((sum, row) => sum + row[key], 0);
const node = (ref, nodeType, fields = {}) => ({ ref, nodeType, ...fields });
const fn = (ref, functionName, className) => node(ref, "CallFunction", { functionName, className });
const wire = (from, to) => ({ from, to });
const literal = (node, pin, value) => ({ node, pin, value });
const execute = promisify(execFile);
const aliases = {
  unreal_create_blueprint: "bp", unreal_create_function: "fn", unreal_compile_blueprint: "compile",
  unreal_remove_function: "rmfn", unreal_remove_node: "rmnode",
  unreal_spawn_actor: "spawn", unreal_delete_actor: "rmactor", unreal_delete_asset: "rmasset",
  ...(optimizedCleanup ? { unreal_start_pie: "play", unreal_stop_pie: "stop", unreal_run_console_command: "console" } : {}),
};
const commonAliases = {
  unreal_create_blueprint: "bp", unreal_create_function: "fn", unreal_build_graph: "build",
  unreal_compile_blueprint: "compile", unreal_remove_node: "rmnode", unreal_remove_function: "rmfn",
  unreal_spawn_actor: "spawn", unreal_delete_asset: "rmasset", unreal_run_console_command: "console",
};
const newAliases = {
  unreal_read_blueprint_summary: "summary", unreal_pie_status: "pie",
};
const commonTools = [
  "unreal_create_level", "unreal_open_level", "unreal_create_blueprint", "unreal_add_component",
  "unreal_create_function", "unreal_build_graph", "unreal_compile_blueprint", "unreal_save_blueprint",
  "unreal_list_blueprint_graphs", "unreal_read_blueprint_summary", "unreal_spawn_actor",
  "unreal_start_pie", "unreal_pie_status", "unreal_run_console_command", "unreal_stop_pie",
  "unreal_remove_node", "unreal_remove_function", "unreal_delete_actor", "unreal_list_actors", "unreal_delete_asset",
];

function commonOperation(op, args) {
  if (packed) return newAliases[op] ?? commonAliases[op] ?? op;
  if (op === "unreal_build_graph" && args?.nodes.some(({ nodeType }) => nodeType === "VariableGet")) return op;
  return commonAliases[op] ?? op;
}

function requestFor(op, args) {
  if (common && stock) {
    return (op === "unreal_ping" || op === "unreal_list_tools") ? { name: op, arguments: args }
      : { name: "unreal_call_tool", arguments: { tool: op, ...(Object.keys(args).length ? { args } : {}) } };
  }
  if (common) {
    if (op === "k2_call") return { name: op, arguments: args };
    const alias = commonOperation(op, args);
    if (alias === "build") args = packBuild(args);
    if (alias === "rmnode" && args.graphName === eventGraph) {
      const { graphName, ...remaining } = args;
      args = remaining;
    }
    return { name: "k2_call", arguments: { op: alias, args } };
  }
  return commonNodes ? { name: op, arguments: args }
    : { name: "k2_call", arguments: { op: optimized ? aliases[op] ?? op : op, args } };
}

async function stage(stages, key, work, status, trace) {
  const calls = [];
  const wallStart = performance.now();
  const call = async (op, args = {}) => {
    const request = requestFor(op, args);
    trace?.push({ stage: key, ...(common ? { name: op, arguments: args } : request) });
    const row = { op, ms: 0, input: tokens(JSON.stringify(request)), output: 0 };
    calls.push(row);
    const started = performance.now();
    try {
      const reply = await client.callTool(request, undefined, { timeout: 90_000 });
      row.ms = round(performance.now() - started);
      const parts = reply.content.filter((part) => part.type === "text").map((part) => part.text);
      const text = common ? parts[0] ?? "" : parts.join("\n");
      row.output = common ? parts.reduce((sum, part) => sum + tokens(part), 0) : tokens(text);
      if (common && parts.length > 1) row.additionalOutput = row.output - tokens(text);
      if (reply.isError) {
        const code = /^MCP error (-?\d+): /.exec(text)?.[1];
        throw Object.assign(new Error(`${op}: ${text}`), code ? { code: Number(code) } : {});
      }
      assert(text, `${op}: empty reply`);
      return JSON.parse(text);
    } catch (error) {
      row.ms ||= round(performance.now() - started);
      row.error = error.message;
      if (typeof error.code === "number") {
        row.errorCode = error.code;
        if (row.output === 0) row.output = tokens(error.message.replace(/^MCP error -?\d+: /, ""));
      }
      throw error;
    }
  };
  let error;
  try {
    return await work(call);
  } catch (failure) {
    error = failure.message;
    throw failure;
  } finally {
    const input = total(calls, "input");
    const output = total(calls, "output");
    const result = {
      stage: key, ms: round(performance.now() - wallStart), mcpMs: round(total(calls, "ms")),
      input, output, tokens: input + output, calls,
      ...(status ? { status } : {}),
      ...(error ? { error } : {}),
    };
    stages.push(result);
    console.log(JSON.stringify({ ...result, calls: calls.length }));
  }
}

function canonicalJson(value) {
  if (Array.isArray(value)) return value.map(canonicalJson);
  if (value === null || typeof value !== "object") return value;
  return Object.fromEntries(Object.keys(value).sort().map((key) => [key, canonicalJson(value[key])]));
}

function digest(value) {
  return createHash("sha256").update(JSON.stringify(canonicalJson(value))).digest("hex");
}

function normalizedCalls(trace) {
  const ids = new Map();
  return JSON.parse(JSON.stringify(trace).replace(/\b[\da-f]{32}\b/gi, (id) => {
    if (!ids.has(id.toLowerCase())) ids.set(id.toLowerCase(), `<node:${ids.size + 1}>`);
    return ids.get(id.toLowerCase());
  }));
}

function canonicalNodes(nodes) {
  const keys = new Map(Object.entries(nodes).map(([id, node]) => [id, JSON.stringify([node.type, node.title, !!node.ghost])]));
  assert.equal(new Set(keys.values()).size, keys.size, "Paired fixture node roles must be unique within a graph");
  return Object.fromEntries(Object.entries(nodes).map(([id, node]) => [keys.get(id), {
    ...node,
    ...(node.pins ? { pins: node.pins.map((wire) => wire.replace(/\b[\da-f]{8,32}(?=\.)/gi,
      (peer) => keys.get(peer) ?? keys.get(peer.toUpperCase()) ?? peer)).sort() } : {}),
  }]));
}

function canonicalPins({ nodes, types = {}, input_links: inputLinks = {}, titles = {} }) {
  const addresses = new Map();
  for (const [node, directions] of Object.entries(nodes)) {
    directions.forEach((pins, direction) => pins.forEach(([label], index) => {
      const dot = label.indexOf(".");
      addresses.set(label.slice(0, dot), `${node}:${direction}:${index}:${label.slice(dot + 1)}`);
    }));
  }
  const address = (key) => {
    assert(addresses.has(key), `Unexpected pin reference ${key}`);
    return addresses.get(key);
  };
  return {
    nodes: Object.fromEntries(Object.entries(nodes).map(([node, directions]) => [node, directions.map((pins) =>
      pins.map(([label, ...details]) => [address(label.slice(0, label.indexOf("."))),
        ...details.map((value) => Array.isArray(value) ? value.map(address).sort() : value)]))])),
    types: Object.fromEntries(Object.entries(types).map(([id, type]) => [address(id), type])),
    inputLinks: Object.fromEntries(Object.entries(inputLinks).map(([id, pins]) => [address(id), pins.map(address).sort()])),
    titles,
  };
}

async function expectUnsupported(work, field) {
  await assert.rejects(work, (error) => error.code === -32602 && error.message.includes(field));
}

function packBuild({ path, graphName, nodes, connections, pinDefaults }) {
  return {
    path,
    ...(graphName !== eventGraph ? { g: graphName } : {}),
    n: nodes.map(({ ref, nodeType, functionName, className, eventName, variableName }) => {
      switch (nodeType) {
        case "CallFunction": return [ref, "call", functionName, ...(className ? [className] : [])];
        case "Event": return [ref, "event", eventName];
        case "AddComponent": return [ref, "component", className];
        case "VariableGet": return [ref, "get", variableName];
        case "Branch": return [ref, "branch"];
        case "CallDispatcher": return [ref, "broadcast", variableName];
        case "BindDispatcher": return [ref, "bind", variableName];
        case "CreateDelegate": return [ref, "delegate", functionName];
        default: throw new Error(`Unsupported compact benchmark node ${nodeType}`);
      }
    }),
    ...(connections.length ? { w: connections.map(({ from, to }) => [from, to]) } : {}),
    ...(pinDefaults.length ? { v: pinDefaults.map(({ node, pin, value }) => [node, pin, value]) } : {}),
  };
}

async function build(call, path, graphName, nodes, connections, pinDefaults = []) {
  const args = { path, graphName, nodes, connections, pinDefaults, compile: false };
  const result = optimized ? await call("build", packBuild(args)) : await call("unreal_build_graph", args);
  assert.equal(result.connectionsMade, connections.length, JSON.stringify(result));
  assert.equal(result.pinDefaultsSet, pinDefaults.length, JSON.stringify(result));
  return Object.fromEntries(Object.entries(result.nodes).map(([ref, value]) => [ref, value.id ?? value]));
}

function cubeGraph(entry, useStockNodes) {
  const lib = "/Script/Engine.KismetMathLibrary";
  const component = useStockNodes ? "cast.AsStaticMeshComponent" : "add.ReturnValue";
  const nodes = [
    ...(common ? [node("component", "VariableGet", { variableName: componentName })]
      : [useStockNodes ? fn("add", "AddComponentByClass", "Actor") : node("add", "AddComponent", { className: "StaticMeshComponent" })]),
    fn("valid", "IsValid", system),
    node("guard", "Branch"),
    fn("cube", "SetStaticMesh", "StaticMeshComponent"),
    fn("scale", "SetRelativeScale3D", "SceneComponent"),
    fn("move", "K2_SetRelativeLocation", "SceneComponent"),
    fn("turn", "K2_SetRelativeRotation", "SceneComponent"),
    fn("material", "SetMaterial", "PrimitiveComponent"),
    fn("tick", "SetActorTickEnabled", "Actor"),
  ];
  const componentOutput = common ? `component.${componentName}` : component;
  const connections = [
    ...(common ? [wire(`${entry}.then`, "guard.execute"), wire(componentOutput, "valid.Object")]
      : [wire(`${entry}.then`, "add.execute"), wire("add.then", "guard.execute"), wire("add.ReturnValue", "valid.Object")]),
    wire("valid.ReturnValue", "guard.Condition"),
    ...["cube", "scale", "move", "turn", "material"].map((ref) => wire(componentOutput, `${ref}.self`)),
    wire("cube.then", "scale.execute"), wire("scale.then", "move.execute"), wire("move.then", "turn.execute"),
    wire("turn.then", "material.execute"), wire("material.then", "tick.execute"),
  ];
  const defaults = [
    literal("cube", "NewMesh", mesh), literal("scale", "NewScale3D", "1.25,1.50,0.75"),
    literal("move", "NewLocation", "40.0,20.0,80.0"), literal("turn", "NewRotation", "8.0,20.0,35.0"),
    literal("material", "Material", material), literal("tick", "bEnabled", false),
  ];
  if (useStockNodes && !common) {
    nodes.push(node("cast", "Cast", { targetClass: "StaticMeshComponent" }), fn("transform", "MakeTransform", lib));
    connections.push(wire("guard.then", "cast.execute"), wire("cast.then", "cube.execute"),
      wire("add.ReturnValue", "cast.Object"), wire("transform.ReturnValue", "add.RelativeTransform"));
    defaults.push(literal("add", "Class", "/Script/Engine.StaticMeshComponent"), literal("add", "bDeferredFinish", false));
  } else {
    connections.push(wire("guard.then", "cube.execute"));
  }
  return [nodes, connections, defaults];
}

const compactId = (id) => id.replaceAll("-", "").toLowerCase();
function graphNodes(view) {
  assert.equal(view.kind, "snapshot");
  return Object.fromEntries(Object.entries(view.nodes).map(([id, value]) => [compactId(id), value]));
}

function savedId(nodes, liveId) {
  const guid = compactId(liveId);
  const matches = Object.keys(nodes).filter((id) => guid.startsWith(id));
  assert(matches.length <= 1, `Ambiguous saved node ${liveId}`);
  return matches[0];
}

function assertWire(nodes, from, out, to, input) {
  const source = nodes[savedId(nodes, from)];
  const target = savedId(nodes, to);
  assert(source, `Missing saved node ${from}`);
  assert(target, `Missing saved node ${to}`);
  const prefix = `out ${out} -> `.toLowerCase();
  const ends = source.pins?.map((pin) => pin.toLowerCase()).find((pin) => pin.startsWith(prefix));
  assert(ends?.slice(prefix.length).split(", ").includes(`${target}.${input}`.toLowerCase()),
    `Missing wire ${from}.${out} -> ${to}.${input}: ${JSON.stringify(source.pins)}`);
}

function assertDefault(nodes, id, pin, expected) {
  const actual = nodes[savedId(nodes, id)]?.values?.[pin];
  if (Array.isArray(expected)) {
    assert.deepEqual(String(actual).match(/[-+]?\d+(?:\.\d+)?/g)?.map(Number), expected, `${pin}: ${actual}`);
  } else if (typeof expected === "boolean") {
    assert.equal(String(actual).toLowerCase(), String(expected), `${pin}: ${actual}`);
  } else {
    assert(String(actual).includes(expected), `${pin}: ${actual}`);
  }
}

async function waitForPIE(call, active) {
  for (let attempt = 0; attempt < 30; attempt++) {
    const status = await call("unreal_pie_status");
    if (status.running === active) return;
    await delay(100);
  }
  throw new Error(`PIE did not become ${active ? "active" : "inactive"}`);
}

async function runSample(index) {
  const name = `BP_Lifecycle_${suite}_${index}`;
  const path = `/Game/K2Bench/${name}`;
  const file = join(dirname(project), "Content", "K2Bench", `${name}.uasset`);
  const actor = `K2_Lifecycle_${suite}_${index}`;
  const sample = { index, blueprint: path, actor, stages: [] };
  const trace = paired || common ? [] : undefined;
  report.runs.push(sample);
  const step = (key, work, status) => stage(sample.stages, key, work, stock && !paired && !common ? status : undefined, trace);
  const create = (call, functionName, fields) => call("unreal_create_function", { path, functionName, ...fields });
  const compile = async (call) => {
    const result = await call("unreal_compile_blueprint", { path });
    assert.equal(result.success, true, JSON.stringify(result));
  };
  const save = async (call) => {
    const result = await call(optimized ? "save" : "unreal_save_blueprint", { path });
    assert(result.saved || result.success, JSON.stringify(result));
    if (optimized) assert.equal(result.verified, true, JSON.stringify(result));
    await stat(file);
  };
  const removeNode = (call, nodeId) => call("unreal_remove_node", optimizedCleanup ? { path, nodeId } : { path, graphName: eventGraph, nodeId });
  const readDisk = async (...args) => {
    const { stdout } = await execute(resolve(options.rust), [file, "--no-cache", ...args], {
      encoding: "utf8", windowsHide: true, timeout: 15_000, maxBuffer: 8 * 1024 * 1024,
    });
    return JSON.parse(stdout);
  };
  const read = async (call, graphName) => {
    if (optimized) {
      const { nodes } = await readDisk(graphName, "--canonical-summary");
      return graphNodes({ kind: "snapshot", nodes });
    }
    if (commonNodes || common) {
      const { nodes } = await call("unreal_read_blueprint_summary", { path, graphName, withPinValues: true });
      return Object.fromEntries(nodes.map((node) => {
        if (Array.isArray(node)) {
          const [id, type, title, details] = node;
          node = { id, type, title, ...details };
        }
        return [compactId(node.id), node];
      }));
    }
    return graphNodes(await call("read", { path, graphName, source: "disk", snapshot: true, format: "json" }));
  };
  const savedFingerprint = async () => {
    const { graphs } = await readDisk();
    const shapes = {};
    for (const graph of graphs) {
      const { nodes } = await readDisk(graph, "--canonical-summary");
      const pins = canonicalPins(await readDisk(graph, "--snapshot"));
      shapes[graph] = { nodes: canonicalNodes(nodes), pins };
    }
    return { digest: digest(shapes), graphs: Object.fromEntries(Object.entries(shapes)
      .map(([graph, shape]) => [graph, Object.keys(shape.nodes).length])) };
  };
  const verifyGraphs = async (call, names) => {
    if (optimized) {
      const { graphs } = await readDisk();
      for (const [graph, kind] of Object.entries(names)) assert.equal(graphs.includes(graph), kind !== undefined, JSON.stringify(graphs));
      return;
    }
    const { graphs } = await call("unreal_list_blueprint_graphs", { path });
    for (const [name, kind] of Object.entries(names)) {
      const graph = graphs.find((entry) => entry.name === name);
      if (kind === undefined) assert.equal(graph, undefined, JSON.stringify(graphs));
      else if (common) assert(graph, JSON.stringify(graphs));
      else assert.equal(graph?.kind, kind, JSON.stringify(graphs));
    }
  };
  let placed = false;
  let pie = false;
  let created = false;
  try {
    await step("create_blueprint", async (call) => {
      await call("unreal_create_blueprint", { packagePath: path, parentClass: "Actor" });
      created = true;
      await stat(file);
    });
    if (common) await step("add_cube_component", async (call) => {
      const result = await call("unreal_add_component", { path, componentClass: "StaticMeshComponent", name: componentName });
      assert.equal(result.name, componentName, JSON.stringify(result));
      assert.equal(result.class, "StaticMeshComponent", JSON.stringify(result));
    });
    const entry = await step("create_setup_function", (call) => create(call, setup));
    const body = await step("build_cube_function", (call) => build(call, path, setup, ...cubeGraph(entry.entryNodeId, commonNodes)), "alternative");
    const begin = await step("connect_begin_play", (call) => build(call, path, eventGraph, [
      node("begin", "Event", { eventName: "ReceiveBeginPlay" }), fn("setup", setup),
    ], [wire("begin.then", "setup.execute")]));
    if (!paired && !common) await step("create_bool_dispatcher", (call) => {
      const createDispatcher = () => create(call, dispatcher, { dispatcher: true, inputs: [bool] });
      return stock ? expectUnsupported(createDispatcher, "not a parameter of unreal_create_function") : createDispatcher();
    }, "unsupported");
    const broadcast = paired || common ? undefined : await step("append_broadcast_true", (call) => {
      const addBroadcast = () => build(call, path, setup, [
        node("ready", "CallDispatcher", { variableName: dispatcher }),
      ], [wire(`${body.tick}.then`, "ready.execute")], [literal("ready", bool.name, true)]);
      return stock ? expectUnsupported(addBroadcast, "CallDispatcher") : addBroadcast();
    }, "unsupported");
    const callback = await step(common ? "create_bool_function" : "create_dispatcher_handler",
      (call) => create(call, handler, { inputs: [bool] }));
    const reaction = await step("build_true_branch_print_ok", (call) => build(call, path, handler, [
      node("branch", "Branch"), fn("print", "PrintString", system),
    ], [
      wire(`${callback.entryNodeId}.then`, "branch.execute"),
      wire(`${callback.entryNodeId}.${bool.name}`, "branch.Condition"),
      wire("branch.then", "print.execute"),
    ], [literal("print", "InString", "OK")]));
    const ready = common ? await step("connect_true_function_call", (call) => build(call, path, setup, [
      fn("ready", handler),
    ], [wire(`${body.tick}.then`, "ready.execute")], [literal("ready", bool.name, true)])) : undefined;
    const subscription = paired || common ? undefined : await step("bind_at_end_of_begin_play", async (call) => {
      if (stock) {
        await expectUnsupported(() => build(call, path, eventGraph, [
          node("bind", "BindDispatcher", { variableName: dispatcher }),
        ], [wire(`${begin.setup}.then`, "bind.execute")]), "BindDispatcher");
        await expectUnsupported(() => build(call, path, eventGraph, [
          node("handler", "CreateDelegate", { functionName: handler }),
        ], []), "CreateDelegate");
        return;
      }
      await compile(call);
      return build(call, path, eventGraph, [
        node("bind", "BindDispatcher", { variableName: dispatcher }),
        node("handler", "CreateDelegate", { functionName: handler }),
      ], [wire(`${begin.setup}.then`, "bind.execute"), wire("handler.OutputDelegate", "bind.Delegate")]);
    }, "unsupported");
    if (!optimized) {
      await step("compile_blueprint", compile, "partial");
      await step("save_blueprint", save, "partial");
    }
    await step(optimized ? "compile_save_and_verify" : "verify_saved_graphs", async (call) => {
      if (optimized) await save(call);
      await verifyGraphs(call, common ? { [setup]: "function", [handler]: "function", [dispatcher]: undefined }
        : { [dispatcher]: commonNodes ? undefined : "delegate" });
      const event = await read(call, eventGraph);
      assertWire(event, begin.begin, "then", begin.setup, "execute");
      if (subscription) {
        assertWire(event, begin.setup, "then", subscription.bind, "execute");
        assertWire(event, subscription.handler, "OutputDelegate", subscription.bind, "Delegate");
      }
      const cube = await read(call, setup);
      if (common) {
        assertWire(cube, entry.entryNodeId, "then", body.guard, "execute");
        assertWire(cube, body.component, componentName, body.valid, "Object");
      } else {
        assertWire(cube, body.add, "then", body.guard, "execute");
        assertWire(cube, body.add, "ReturnValue", body.valid, "Object");
      }
      assertWire(cube, body.valid, "ReturnValue", body.guard, "Condition");
      if (commonNodes && !common) {
        assertWire(cube, body.guard, "then", body.cast, "execute");
        assertWire(cube, body.cast, "then", body.cube, "execute");
        assertWire(cube, body.add, "ReturnValue", body.cast, "Object");
      } else {
        assertWire(cube, body.guard, "then", body.cube, "execute");
      }
      for (const to of ["cube", "scale", "move", "turn", "material"]) {
        const [from, pin] = common ? [body.component, componentName]
          : commonNodes ? [body.cast, "AsStatic Mesh Component"] : [body.add, "ReturnValue"];
        assertWire(cube, from, pin, body[to], "self");
      }
      for (const [from, to] of [["cube", "scale"], ["scale", "move"], ["move", "turn"], ["turn", "material"], ["material", "tick"]]) {
        assertWire(cube, body[from], "then", body[to], "execute");
      }
      if (broadcast) assertWire(cube, body.tick, "then", broadcast.ready, "execute");
      if (ready) assertWire(cube, body.tick, "then", ready.ready, "execute");
      assertDefault(cube, body.cube, "NewMesh", mesh);
      assertDefault(cube, body.scale, "NewScale3D", [1.25, 1.5, 0.75]);
      assertDefault(cube, body.move, "NewLocation", [40, 20, 80]);
      assertDefault(cube, body.turn, "NewRotation", [8, 20, 35]);
      assertDefault(cube, body.material, "Material", material);
      assertDefault(cube, body.tick, "bEnabled", false);
      if (broadcast) assertDefault(cube, broadcast.ready, bool.name, true);
      if (ready) assertDefault(cube, ready.ready, bool.name, true);
      const onReady = await read(call, handler);
      assertWire(onReady, callback.entryNodeId, bool.name, reaction.branch, "Condition");
      assertWire(onReady, reaction.branch, "then", reaction.print, "execute");
      assertDefault(onReady, reaction.print, "InString", "OK");
    }, "partial");
    if (fingerprints) sample.savedGraph = await savedFingerprint();
    await step("place_actor", async (call) => {
      await call("unreal_spawn_actor", { actorClass: path, label: actor });
      placed = true;
    });
    await step(common || paired ? "play_and_verify_common_graph" : "play_and_verify_dispatcher", async (call) => {
      const offset = (await readFile(log, "utf8")).length;
      pie = true;
      try {
        const started = await call("unreal_start_pie", optimizedCleanup ? {} : { numPlayers: 1, listenServer: false });
        if (optimizedCleanup) assert.equal(started.running, true);
        else if (paired || common) {
          await delay(350);
          assert.equal((await call("unreal_pie_status")).running, true);
        } else await waitForPIE(call, true);
        const printed = async () => (await readFile(log, "utf8")).slice(offset).split(/\r?\n/)
          .filter((line) => line.includes("LogBlueprintUserMessages") && line.includes(name) && /\bOK\s*$/.test(line));
        if (commonNodes || common) {
          const result = await call("unreal_run_console_command", {
            command: "GETALL StaticMeshComponent StaticMesh", world: "pie",
          });
          assert.equal(result.recognised, true, JSON.stringify(result));
          // GETALL writes the property rows to the engine log, outside the console tool's reply.
          let foundCube = false;
          for (let attempt = 0; attempt < 20; attempt++) {
            const output = (await readFile(log, "utf8")).slice(offset);
            if (output.split(/\r?\n/).some((line) => line.includes(name) && line.includes(mesh))) {
              foundCube = true;
              break;
            }
            await delay(100);
          }
          assert(foundCube, "The live actor did not report a StaticMeshComponent using the cube mesh");
          sample.runtime = { cubeMesh: mesh };
          if (common) {
            assert.equal((await printed()).length, 1, "BeginPlay must reach the bool function and print OK once");
            sample.runtime.beginPlayPrints = 1;
            return;
          }
          if (!paired) return;
        }
        assert.equal((await printed()).length, 0, "BeginPlay does not print before verification");
        const result = await call("unreal_run_console_command", {
          command: paired ? `KE * ${handler} true` : `KE * ${setup}`, world: "pie",
        });
        assert.equal(result.recognised, true, JSON.stringify(result));
        for (let attempt = 0; attempt < 20; attempt++) {
          if ((await printed()).length > 0) break;
          await delay(100);
        }
        assert.equal((await printed()).length, 1, "A true value must reach the handler and print once");
        sample.runtime = paired ? { ...sample.runtime, directHandlerPrints: 1 } : { beginPlayPrints: 0, afterBroadcastPrints: 1 };
      } finally {
        const stopped = await call("unreal_stop_pie");
        if (optimizedCleanup) assert.equal(stopped.running, false);
        else if (paired || common) {
          await delay(250);
          assert.equal((await call("unreal_pie_status")).running, false);
        } else await waitForPIE(call, false);
        pie = false;
      }
    }, "partial");
    const removeHandler = () => step(common ? "remove_bool_function" : "remove_dispatcher_handler", async (call) => {
      if (optimizedCleanup && subscription) {
        const result = await call("rmfn", { path, name: handler, nodes: [subscription.bind, subscription.handler], save: false });
        assert.equal(result.nodesRemoved, 2);
        return;
      }
      if (subscription) {
        await removeNode(call, subscription.bind);
        await removeNode(call, subscription.handler);
      }
      await call("unreal_remove_function", { path, functionName: handler, save: false });
    }, "partial");
    if (!common) await removeHandler();
    await step("remove_cube_function", async (call) => {
      if (optimizedCleanup) {
        const result = await call("rmfn", { path, name: setup, nodes: [begin.setup], save: false });
        assert.equal(result.nodesRemoved, 1);
        return;
      }
      await removeNode(call, begin.setup);
      await call("unreal_remove_function", { path, functionName: setup, save: false });
    });
    if (common) await removeHandler();
    await step("remove_begin_play", (call) => removeNode(call, begin.begin));
    await step("compile_save_and_verify_teardown", async (call) => {
      if (!optimized) await compile(call);
      await save(call);
      await verifyGraphs(call, { [setup]: undefined, [handler]: undefined, [dispatcher]: commonNodes || common ? undefined : "delegate" });
      const event = await read(call, eventGraph);
      for (const id of [...Object.values(begin), ...Object.values(subscription ?? {})]) assert.equal(savedId(event, id), undefined);
    }, "partial");
    if (fingerprints) sample.teardownGraph = await savedFingerprint();
    await step("delete_actor", async (call) => {
      const deleted = await call("unreal_delete_actor", { actor });
      placed = false;
      if (optimizedCleanup) {
        assert.equal(deleted.verified, true, JSON.stringify(deleted));
        return;
      }
      const { actors } = await call("unreal_list_actors", { className: name });
      assert(!actors.some((entry) => entry.label === actor));
    });
    await step("delete_blueprint_asset", async (call) => {
      const result = await call("unreal_delete_asset", { path, force: true });
      assert.equal(result.deleted, 1, JSON.stringify(result));
      await assert.rejects(stat(file), { code: "ENOENT" });
      created = false;
    });
    if (paired || common) {
      sample.requests = normalizedCalls(trace);
      sample.requestDigest = digest(sample.requests);
    }
  } finally {
    if (pie || placed || created) {
      try {
        await step("cleanup_after_failure", async (call) => {
          if (pie) await call("unreal_stop_pie");
          if (placed) await call("unreal_delete_actor", { actor });
          if (created) {
            const result = await call("unreal_delete_asset", { path, force: true });
            assert.equal(result.deleted, 1, JSON.stringify(result));
          }
        });
      } catch (error) {
        sample.cleanupError = error.message;
      }
    }
  }
}

function median(values) {
  const sorted = [...values].sort((a, b) => a - b);
  const index = Math.floor(sorted.length / 2);
  return sorted.length % 2 ? sorted[index] : round((sorted[index - 1] + sorted[index]) / 2);
}

async function assertComparable(referenceFile) {
  const reference = JSON.parse(await readFile(referenceFile, "utf8"));
  assert(reference.common && !reference.error, "Reference must be a successful common-scenario run");
  assert.equal(reference.engineVersion, report.engineVersion);
  assert.equal(reference.project, report.project);
  assert.equal(reference.level, report.level);
  assert.equal(reference.runs.length, report.runs.length);
  for (const [index, run] of report.runs.entries()) {
    const expected = reference.runs[index];
    assert.deepEqual(run.requests, expected.requests, `Sample ${run.index}: logical MCP requests differ`);
    assert.deepEqual(run.savedGraph, expected.savedGraph, `Sample ${run.index}: saved Blueprint differs`);
    assert.deepEqual(run.teardownGraph, expected.teardownGraph, `Sample ${run.index}: saved teardown differs`);
    assert.deepEqual(run.runtime, expected.runtime, `Sample ${run.index}: PIE differs`);
  }
  report.comparedTo = { file: resolve(referenceFile), matchedSamples: report.runs.length };
}

try {
  const connectStarted = performance.now();
  await client.connect(transport, { timeout: 15_000 });
  if (common) {
    const handshakeMs = round(performance.now() - connectStarted);
    const listStarted = performance.now();
    const { tools } = await client.listTools();
    assert.deepEqual(tools.map(({ name }) => name).sort(),
      stock ? ["unreal_call_tool", "unreal_doctor", "unreal_enable_tools", "unreal_list_tools", "unreal_ping"] : ["k2_call"]);
    const instructions = tokens(client.getInstructions() ?? "");
    const toolDefinitions = tokens(JSON.stringify(tools));
    report.startup = { handshakeMs, listMs: round(performance.now() - listStarted), instructions, toolDefinitions,
      tokens: instructions + toolDefinitions, names: tools.map(({ name }) => name) };
    const needed = commonTools.filter((op) => op !== "unreal_create_level");
    await stage(report.setup, "load_operation_schemas", async (call) => {
      if (stock) {
        const { tools: schemas, unknown } = await call("unreal_list_tools", { schema: needed });
        assert(!unknown?.length, JSON.stringify(unknown));
        for (const op of needed) assert(schemas[op]?.parameters, `Missing schema for ${op}`);
      } else if (packed) {
        const docs = needed.map((op) => commonOperation(op));
        const { operations, unknown } = await call("k2_call", { docs });
        assert(!unknown?.length, JSON.stringify(unknown));
        for (const op of docs) assert(operations[op]?.parameters, `Missing schema for ${op}`);
      } else {
        const docs = [...needed.map((op) => commonOperation(op)), "unreal_build_graph"];
        for (const op of docs) assert((await call("k2_call", { op })).parameters, `Missing schema for ${op}`);
      }
    });
  }
  await stage(report.setup, "connect_disposable_editor", async (call) => {
    const info = await call("unreal_ping");
    assert.equal(info.plugin, stock ? "UnrealMCPBridge" : "K2Workbench");
    assert.equal(resolve(info.projectFile).toLowerCase(), project.toLowerCase());
    report.engineVersion = info.engineVersion;
  });
  if (common && !options["reuse-level"]) {
    await stage(report.setup, "create_shared_empty_level", (call) => call("unreal_create_level", { packagePath: level }));
  }
  await stage(report.setup, "prepare_empty_level", async (call) => {
    if (!common && !options["reuse-level"]) await call("unreal_create_level", { packagePath: level });
    await call("unreal_open_level", { path: level });
  });
  if (stock && !paired && !common) {
    await stage(report.setup, "probe_direct_add_component", (call) => expectUnsupported(
      () => build(call, `/Game/K2Bench/BP_Lifecycle_${suite}_Probe`, setup, [
        node("add", "AddComponent", { className: "StaticMeshComponent" }),
      ], []), "AddComponent"), "unsupported");
  }
  for (let i = 1; i <= samples; i++) await runSample(i);
  if (common) {
    const { tools } = await client.listTools();
    assert.deepEqual(tools.map(({ name }) => name), report.startup.names, "The startup catalogue changed during the benchmark");
  }
  if (options["compare-to"]) await assertComparable(resolve(options["compare-to"]));
  report.totals = report.runs.map(({ index, stages }) => ({
    index, ms: round(total(stages, "ms")), mcpMs: round(total(stages, "mcpMs")),
    calls: stages.reduce((sum, stage) => sum + stage.calls.length, 0),
    input: total(stages, "input"), output: total(stages, "output"), tokens: total(stages, "tokens"),
  }));
  report.medianTotal = Object.fromEntries(["ms", "mcpMs", "calls", "input", "output", "tokens"]
    .map((key) => [key, median(report.totals.map((row) => row[key]))]));
  report.medians = report.runs[0].stages.map(({ stage, status }, index) => {
    const runs = report.runs.map((run) => run.stages[index]);
    return {
      stage, ...(status ? { status } : {}), ms: median(runs.map((row) => row.ms)),
      calls: median(runs.map((row) => row.calls.length)),
      input: median(runs.map((row) => row.input)), output: median(runs.map((row) => row.output)),
      tokens: median(runs.map((row) => row.tokens)),
    };
  });
} catch (error) {
  report.error = error.message;
  throw error;
} finally {
  await client.close();
  await writeFile(output, `${JSON.stringify(report, null, 2)}\n`);
}
