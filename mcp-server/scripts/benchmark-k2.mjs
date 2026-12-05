import assert from "node:assert/strict";
import { execFile, spawnSync } from "node:child_process";
import { randomUUID } from "node:crypto";
import { copyFile, mkdir, readFile, stat, writeFile } from "node:fs/promises";
import { createServer } from "node:net";
import { basename, dirname, join, relative, resolve } from "node:path";
import { pathToFileURL } from "node:url";
import { parseArgs, promisify } from "node:util";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { encode } from "gpt-tokenizer/encoding/o200k_base";
import { verifyBlueprintRoundtrip } from "./lib/blueprint-roundtrip.mjs";

const run = promisify(execFile);
const cli = parseArgs({ options: {
  "stock-mcp": { type: "string" }, "stock-rust": { type: "string" },
  "k2-mcp": { type: "string", default: "dist/index.js" }, "k2-rust": { type: "string" },
  asset: { type: "string" }, project: { type: "string" },
  "stock-port": { type: "string" }, "k2-port": { type: "string" },
  samples: { type: "string", default: "10" }, output: { type: "string" },
  "prepare-fixture": { type: "boolean" }, edit: { type: "boolean" },
  "unified-read": { type: "boolean" },
  "auto-patch": { type: "boolean" },
  "title-patch": { type: "boolean" },
  "neighbor-patch": { type: "boolean" },
  "advanced-patch": { type: "boolean" },
  "batch-patch": { type: "boolean" },
  "architecture-stage": { type: "string" },
  "compact-baseline": { type: "string" },
  "compact-catalog": { type: "boolean" },
  "graph-workflows": { type: "boolean" },
  "verified-patch": { type: "boolean" },
} }).values;

const count = Number(cli.samples);
assert(Number.isInteger(count) && count >= 3 && count <= 100, "--samples must be 3РІР‚вЂњ100");
for (const name of ["stock-mcp", "stock-rust", "k2-mcp", "k2-rust"]) assert(cli[name], `--${name} is required`);
const stock = { script: resolve(cli["stock-mcp"]), port: cli["stock-port"] };
const k2 = { script: resolve(cli["k2-mcp"]), port: cli["k2-port"], exe: resolve(cli["k2-rust"]) };
const stockRust = resolve(cli["stock-rust"]);
const project = cli.project && resolve(cli.project);
const fixturePath = "/Game/K2Bench/BP_K2Benchmark";
const graphName = "EventGraph";
const fixtureFile = project && join(dirname(project), "Content", "K2Bench", "BP_K2Benchmark.uasset");
const asset = cli.asset ? resolve(cli.asset) : fixtureFile;
assert(asset, "Pass --asset, or use --project for the generated fixture");
if (project) assert(stock.port && k2.port && stock.port !== k2.port, "Pass the two editor ports");
if (cli["unified-read"]) assert(project && cli.edit, "--unified-read requires --project and --edit");
if (cli["auto-patch"]) assert(project && cli.edit, "--auto-patch requires --project and --edit");
if (cli["title-patch"]) assert(cli["auto-patch"], "--title-patch requires --auto-patch");
if (cli["neighbor-patch"]) assert(cli["auto-patch"], "--neighbor-patch requires --auto-patch");
if (cli["advanced-patch"]) assert(cli["neighbor-patch"], "--advanced-patch requires --neighbor-patch");
if (cli["batch-patch"]) assert(cli["auto-patch"], "--batch-patch requires --auto-patch");
if (cli["compact-baseline"]) assert(project && cli.edit, "--compact-baseline requires --project and --edit");
if (cli["compact-catalog"]) assert(project && cli.edit, "--compact-catalog requires --project and --edit");
if (cli["graph-workflows"]) assert(project && cli.edit, "--graph-workflows requires --project and --edit");
if (cli["verified-patch"]) assert(project && cli.edit, "--verified-patch requires --project and --edit");
if (cli["architecture-stage"]) {
  assert(cli["advanced-patch"] && /^[12]$/.test(cli["architecture-stage"]), "--architecture-stage requires 1 or 2 and --advanced-patch");
}

const slash = (path) => path.replaceAll("\\", "/");
const nTokens = (s) => encode(s).length;
const namedNode = (node, shared) => {
  if (!Array.isArray(node)) return node;
  const [title, type, common] = typeof node[0] === "number" ? shared[node[0]] : node.slice(0, 2);
  const [pins, distinct, ghost, runsOn] = node.slice(typeof node[0] === "number" ? 1 : 2);
  const values = common ? { ...common, ...distinct } : distinct;
  return Object.fromEntries(Object.entries({ type, title, ghost, runsOn, values, pins }).filter(([, value]) => value != null));
};
const namedNodes = ({ nodes, shared }) => Object.fromEntries(Object.entries(nodes ?? {}).map(([id, node]) => [id, namedNode(node, shared)]));
const ms = (n) => Math.round(n * 100) / 100;
const quantile = (rows, key, q) => {
  const sorted = rows.map((row) => row[key]).sort((a, b) => a - b);
  return sorted[Math.ceil(sorted.length * q) - 1];
};

async function usingMcp(server, profile, action) {
  const transport = new StdioClientTransport({
    command: process.execPath, args: [server.script], stderr: "ignore",
    env: { ...process.env, UNREAL_MCP_PROFILE: profile, UNREAL_MCP_MODE: "standard",
      ...(server.port ? { UNREAL_MCP_BRIDGE_PORT: server.port } : {}),
      ...(server.exe ? { K2_UASSET_EXE: server.exe } : {}),
      ...(server.oneshot ? { K2_UASSET_ONESHOT: "1" } : {}),
      ...(server.repeatNotice ? { UNREAL_MCP_REPEAT_NOTICE: server.repeatNotice } : {}),
      ...(server.readOnly ? { UNREAL_MCP_READONLY: "1" } : {}),
      ...(server.project ? { K2_PROJECT: server.project } : {}),
    },
  });
  const client = new Client({ name: "k2-workbench-benchmark", version: "1" });
  try {
    await client.connect(transport, { timeout: 15_000 });
    return await action(client);
  } finally {
    await client.close();
  }
}

async function rpc(client, name, args) {
  const request = { name, arguments: args };
  const start = performance.now();
  const reply = await client.callTool(request, undefined, { timeout: 180_000 });
  const elapsed = performance.now() - start;
  const chunks = reply.content.filter((part) => part.type === "text").map((part) => part.text);
  const text = chunks.join("\n");
  assert(!reply.isError, `${name}: ${text}`);
  assert(text, `${name} returned no text`);
  let value;
  try { value = JSON.parse(chunks[0]); } catch {}
  return { elapsed, input: nTokens(JSON.stringify(request)), output: nTokens(text), calls: 1, text, value };
}

async function shell(exe, args) {
  const start = performance.now();
  const { stdout } = await run(exe, args, { encoding: "utf8", timeout: 15_000, maxBuffer: 8 * 1024 * 1024, windowsHide: true });
  const elapsed = performance.now() - start;
  const text = stdout.trimEnd();
  assert(text, `${basename(exe)} returned no text`);
  return { elapsed, input: nTokens(JSON.stringify([basename(exe), ...args])), output: nTokens(text), calls: 1, text };
}

async function sessionProject(server, plugin) {
  const { value } = await usingMcp(server, "search", (client) => rpc(client, "unreal_ping", {}));
  assert.equal(value.plugin, plugin);
  assert.equal(slash(resolve(value.projectFile)).toLowerCase(), slash(project).toLowerCase());
  return value.engineVersion;
}

async function prepareFixture(path = fixturePath, file = fixtureFile, size = 12, parentClass = "Actor") {
  assert.equal(basename(project), "K2Benchmark.uproject");
  await stat(join(dirname(project), ".k2-workbench-benchmark"));
  const exists = await stat(file).then(() => true, () => false);
  if (exists) {
    const saved = JSON.parse((await shell(k2.exe, [file, graphName, "--summary", "--no-cache"])).text);
    if (Object.values(saved.nodes).some((node) => node.values?.InString !== undefined)) {
      const last = `K2Node_CallFunction_${size - 1}`;
      const terminal = JSON.parse((await shell(k2.exe, [file, `${graphName}::${last}`, "--summary", "--no-cache"])).text);
      assert.equal(terminal.nodes[last]?.values?.InString, `K2 benchmark ${size - 1}`, "Incomplete fixture already contains graph edits");
      return;
    }
  }
  await usingMcp(stock, "full", async (client) => {
    if (!exists) {
      await rpc(client, "unreal_create_blueprint", { packagePath: path, parentClass });
    }
    const nodes = [{ ref: "entry", nodeType: "Event", eventName: "ReceiveBeginPlay" }];
    const connections = [];
    const pinDefaults = [];
    for (let i = 0; i < size; i++) {
      const ref = `print${i}`;
      nodes.push({ ref, nodeType: "CallFunction", functionName: "PrintString", className: "/Script/Engine.KismetSystemLibrary" });
      connections.push({ from: `${i === 0 ? "entry" : `print${i - 1}`}.then`, to: `${ref}.execute` });
      pinDefaults.push({ node: ref, pin: "InString", value: `K2 benchmark ${i}` });
    }
    await rpc(client, "unreal_build_graph", { path, graphName, nodes, connections, pinDefaults });
    await rpc(client, "unreal_save_blueprint", { path });
  });
  await stat(file);
}

const report = { encoding: "o200k_base", sampleCount: count, files: [basename(asset)], profiles: [], results: [] };
let revisionView = {};
async function record(scenario, variants, beforeSample = async () => {}) {
  const collected = variants.map(() => []);
  // Alternate which variant goes first so file and OS caches do not consistently favor one side.
  for (let i = -1; i < count; i++) {
    await beforeSample(i);
    const order = Array.from({ length: variants.length }, (_, j) => (j + i + variants.length) % variants.length);
    for (const index of order) {
      const sample = await variants[index].measure(i);
      if (i >= 0) collected[index].push(sample);
    }
  }
  for (const [i, variant] of variants.entries()) {
    const samples = collected[i].map((sample) => ({ ...sample, total: sample.input + sample.output }));
    const result = {
      scenario, variant: variant.name, medianMs: ms(quantile(samples, "elapsed", 0.5)),
      p95Ms: ms(quantile(samples, "elapsed", 0.95)), medianInputTokens: quantile(samples, "input", 0.5),
      medianOutputTokens: quantile(samples, "output", 0.5), medianTotalTokens: quantile(samples, "total", 0.5),
      calls: samples[0].calls,
    };
    report.results.push(result);
    console.log(JSON.stringify(result));
  }
}

async function benchmarkBatchPatches() {
  const parent = { path: "/Game/K2Bench/BP_K2BatchParent", file: join(dirname(fixtureFile), "BP_K2BatchParent.uasset") };
  const child = { path: "/Game/K2Bench/BP_K2BatchChild", file: join(dirname(fixtureFile), "BP_K2BatchChild.uasset") };
  const node = "K2Node_CallFunction_0";
  const member = "K2BatchProbe";
  const parentClass = `${parent.path}.${basename(parent.file, ".uasset")}_C`;
  const readDisk = async (item, scope = `${graphName}::${node}`) =>
    JSON.parse((await shell(k2.exe, [item.file, scope, "--summary", "--no-cache"])).text);
  const value = (view) => view.nodes[node].values.InString;
  const literal = (text, address = `${node}.InString`, ...expected) => [[graphName, [["=", address, text, ...expected]]]];
  const verified = { success: true, saved: true, verified: true };
  const unchanged = { ...verified, changed: false };
  const edit = (client, args) => rpc(client, "unreal_call_tool", {
    tool: "k2_apply_blueprint_patch", args: { save: true, ...args },
  });
  const set = (client, item, text) => edit(client, { path: item.path, patch: literal(text) });
  const both = (client, texts, report) => edit(client, {
    assets: [child, parent].map((item, index) => ({ path: item.path, patch: literal(texts[index]) })), report,
  });

  await prepareFixture(parent.path, parent.file, 1);
  await prepareFixture(child.path, child.file, 1, parentClass);
  report.files.push(basename(parent.file), basename(child.file));
  await usingMcp(k2, "search", async (client) => {
    const graph = await readDisk(child, graphName);
    if (!(await shell(k2.exe, [parent.file, "--no-cache"])).text.includes(member)) {
      const create = await edit(client, { path: parent.path, patch: [[member, [["fn"], ["in", "Message", "string"]]]] });
      assert.deepEqual(create.value, { ...verified, added: 1, nodes: 1 });
    }
    if (!Object.values(graph.nodes).some((entry) => entry.title?.includes(member))) {
      const call = await edit(client, { path: child.path, patch: [[graphName, [
        ["call", "fromParent", `${parentClass}:${member}`],
        ["+", `${node}.then`, "fromParent.execute"], ["=", "fromParent.Message", "Parent call value"],
      ]]] });
      assert.deepEqual(call.value, { ...verified, added: 1, nodes: Object.keys(graph.nodes).length + 1 });
    }

    const priorChild = await readDisk(child);
    const priorParent = await readDisk(parent);
    const original = [value(priorChild), value(priorParent)];
    try {
      const guarded = await edit(client, { path: parent.path, patch: literal("K2 repeated value", "title:Print String.InString", original[1]) });
      assert.deepEqual(guarded.value, verified);
      const firstSave = await readDisk(parent);
      const stamp = (await stat(parent.file, { bigint: true })).mtimeNs;
      const repeated = await edit(client, {
        path: parent.path, patch: literal("K2 repeated value", "title:Print String.InString", original[1]), report: "full",
      });
      assert.equal(repeated.value?.changed, false);
      assert.equal(repeated.value.assets[0]?.changed, false);
      assert.equal(repeated.value.assets[0]?.saved, false);
      assert.equal((await readDisk(parent)).rev, firstSave.rev);
      assert.equal((await stat(parent.file, { bigint: true })).mtimeNs, stamp);
      await assert.rejects(() => edit(client, {
        path: parent.path, patch: { rev: priorParent.rev, patches: literal("K2 repeated value") },
      }), /revision changed/);

      await assert.rejects(() => edit(client, { assets: [
        { path: child.path, patch: literal("Must roll back") },
        { path: parent.path, patch: literal("Bad target", "missing.InString") },
      ] }), /Node not found or ambiguous/);
      assert.equal((await readDisk(child)).rev, priorChild.rev);
      assert.equal((await readDisk(parent)).rev, firstSave.rev);
      await assert.rejects(() => edit(client, {
        assets: [child, child].map(({ path }) => ({ path, patch: literal("Duplicate") })),
      }), /same Blueprint/);
      assert.equal((await readDisk(child)).rev, priorChild.rev);

      const changed = await edit(client, { report: "full", assets: [
        { path: child.path, patch: literal("K2 child batch") },
        { path: parent.path, patch: [...literal("K2 parent batch"), [member, [["rename-in", "Message", "UpdatedMessage"]]]] },
      ] });
      assert(changed.value?.verified && changed.value.assets.every(({ saved }) => saved));
      assert.equal(value(await readDisk(child)), "K2 child batch");
      assert.equal(value(await readDisk(parent)), "K2 parent batch");
      const childCall = Object.values((await readDisk(child, graphName)).nodes).find((entry) => entry.title?.includes(member));
      assert.equal(childCall?.values?.UpdatedMessage, "Parent call value");

      const reset = await edit(client, { assets: [
        { path: child.path, patch: literal(original[0]) },
        { path: parent.path, patch: [...literal(original[1]), [member, [["rename-in", "UpdatedMessage", "Message"]]]] },
      ] });
      assert.deepEqual(reset.value, verified);
      const noWrites = await both(client, original);
      assert.deepEqual(noWrites.value, unchanged);
      const mixed = await both(client, ["K2 mixed child", original[1]], "full");
      assert(mixed.value?.verified && mixed.value.assets.some((entry) => entry.saved)
        && mixed.value.assets.some((entry) => entry.changed === false && !entry.saved));

      const read = (item) => rpc(client, "unreal_call_tool", {
        tool: "k2_read_asset_file", args: { file: item.file, graphName, nodeId: node },
      });
      await assert.rejects(() => rpc(client, "unreal_call_tool", {
        tool: "k2_read_asset_file", args: { file: parent.file, graphName: "MissingGraph" },
      }), /graph/i);
      const [childRead, parentRead] = await Promise.all([read(child), read(parent)]);
      assert(childRead.text.includes("K2 mixed child") && parentRead.text.includes(original[1]));
      assert((await set(client, child, "K2 worker fresh disk")).value?.verified);
      assert((await read(child)).text.includes("K2 worker fresh disk"));

      await record("verified scalar edit and replay", [true, false].map((repeat) => ({
        name: repeat ? "K2 already applied" : "K2 applies and saves",
        measure: async (i) => {
          const current = `K2 repeat value ${i}`;
          const other = `K2 replace value ${i}`;
          await set(client, parent, repeat ? current : other);
          const sample = await set(client, parent, current);
          assert.deepEqual(sample.value, repeat ? unchanged : verified);
          assert.equal(value(await readDisk(parent)), current);
          return sample;
        },
      })));

      await record("edit two dependent Blueprints", [true, false].map((batch) => ({
        name: batch ? "K2 one multi-asset patch" : "K2 separate patches",
        measure: async (i) => {
          const values = ["child", "parent"].map((item) => `K2 ${batch ? "batch" : "split"} ${item} ${i}`);
          const samples = batch ? [await both(client, values)]
            : [await set(client, child, values[0]), await set(client, parent, values[1])];
          assert(samples.every((sample) => sample.value?.verified === true && sample.value?.changed !== false));
          assert.deepEqual([value(await readDisk(child)), value(await readDisk(parent))], values);
          return { calls: samples.length, ...Object.fromEntries(["input", "output", "elapsed"].map((key) =>
            [key, samples.reduce((sum, sample) => sum + sample[key], 0)])) };
        },
      })));
    } finally {
      await both(client, original);
      assert.deepEqual([value(await readDisk(child)), value(await readDisk(parent))], original);
    }
  });
  const repeatedReads = { ...k2, repeatNotice: "off" };
  await usingMcp(repeatedReads, "full", (warm) => usingMcp({ ...repeatedReads, oneshot: true }, "full", async (oneshot) => {
    const args = { file: parent.file, graphName, nodeId: node };
    const read = (client) => rpc(client, "k2_read_asset_file", args);
    const current = await read(warm);
    await record("saved pin read in an open MCP session", [
      { name: "K2 warm Rust worker", measure: () => read(warm) },
      { name: "K2 launches Rust per call", measure: async () => {
        const sample = await read(oneshot);
        assert.equal(sample.text, current.text);
        return sample;
      } },
    ]);
    await record("verify a repeated edit in an open MCP session", [
      { name: "K2 warm Rust worker", measure: async () => {
        const sample = await rpc(warm, "k2_apply_blueprint_patch", { path: parent.path, patch: literal(value(await readDisk(parent))), save: true });
        assert.deepEqual(sample.value, unchanged);
        return sample;
      } },
      { name: "K2 launches Rust per call", measure: async () => {
        const sample = await rpc(oneshot, "k2_apply_blueprint_patch", { path: parent.path, patch: literal(value(await readDisk(parent))), save: true });
        assert.deepEqual(sample.value, unchanged);
        return sample;
      } },
    ]);
  }));
  report.smokeChecks.push(
    "guarded repeat verifies saved data without compiling or rewriting its file; stale revision still fails",
    "bad second asset and duplicate Blueprint paths are rejected before saving",
    "child-first batch compiles inheritance and preserves a renamed parent function argument on its call",
    "mixed batch verifies both unchanged and written packages",
    "warm Rust worker handles an error, concurrent reads and the current value after a write",
  );
}

async function benchmarkAdvancedPatches() {
  const largePath = "/Game/K2Bench/BP_K2Large";
  const largeFile = join(dirname(fixtureFile), "BP_K2Large.uasset");
  await prepareFixture(largePath, largeFile, 240);
  report.files.push(basename(largeFile));
  const { UnrealBridgeClient } = await import(pathToFileURL(join(dirname(k2.script), "bridgeClient.js")).href);
  const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(k2.port) });
  const first = "K2Node_CallFunction_0";
  const second = "K2Node_CallFunction_1";
  const rootTitle = "Event BeginPlay";
  const readDisk = async (file) =>
    JSON.parse((await shell(k2.exe, [file, `${graphName}::${first},${second}`, "--summary", "--no-cache"])).text);
  const readValues = (nodes) => [first, second].map((id) => nodes[id].values.InString);
  const rows = (operations) => [[graphName, operations]];
  const select = (value, neighbors) => ["=", "title:Print String.InString", value, neighbors];
  const selectors = [
    { from: { node: rootTitle, pin: "then" }, to: { node: second, pin: "execute" } },
    { from: { node: first, pin: "then" } },
  ];
  const edit = (client, path, operations, options = {}) => rpc(client, "unreal_call_tool", {
    tool: "k2_apply_blueprint_patch", args: { path, save: true, patch: rows(operations), ...options },
  });
  const rawPatch = (path, operations, focusSavedPins) => bridge.send("k2_apply_blueprint_patch", {
    path, save: true, verifySaved: true, focusSavedPins, patch: JSON.stringify(rows(operations)),
  });
  const verifyReceipt = (receipt) => spawnSync(k2.exe, ["verify-saved"], {
    input: JSON.stringify(receipt), encoding: "utf8", windowsHide: true, timeout: 15_000,
  });
  const verified = { success: true, saved: true, verified: true };

  await usingMcp(k2, "search", async (client) => {
    const graph = await readDisk(largeFile);
    if (!graph.nodes[first].pins.some((wire) => wire.includes("K2Node_Knot_"))) {
      const source = graph.nodes[first].pins.find((wire) => wire.startsWith("in execute <- "))?.split(" <- ")[1];
      assert(source, "Large fixture has a BeginPlay node connected to the first Print String");
      const reroutes = ["knot1", "knot2", "knot3"].map((alias) => ["node", alias, "/Script/BlueprintGraph.K2Node_Knot"]);
      const patch = await edit(client, largePath, [
        ...reroutes,
        ["insert", source, `${first}.execute`, "knot1.InputPin", "knot1.OutputPin"],
        ["insert", "knot1.OutputPin", `${first}.execute`, "knot2.InputPin", "knot2.OutputPin"],
        ["insert", `${first}.then`, `${second}.execute`, "knot3.InputPin", "knot3.OutputPin"],
      ]);
      assert.deepEqual(patch.value, { ...verified, added: reroutes.length, nodes: Object.keys(graph.nodes).length + reroutes.length });
    }

    const initial = await readDisk(largeFile);
    const original = readValues(initial.nodes);
    const operations = ["K2 across reroutes", "K2 across outgoing reroute"].map((value, i) => select(value, selectors[i]));
    const failing = [
      [select("wrong successor", { from: rootTitle, to: "K2Node_CallFunction_2" })],
      [select("wrong endpoint pin", { from: { node: rootTitle, pin: "execute" }, to: second })],
      [select("ambiguous chain", { from: "Print String", to: "Print String" })],
      [operations[0], select("fail after first write", { from: "Missing neighbor" })],
    ];
    for (const [i, patch] of failing.entries()) {
      await assert.rejects(() => edit(client, largePath, patch), i === 2 ? /Ambiguous title/ : /specified neighbor/);
      assert.equal((await readDisk(largeFile)).rev, initial.rev, "A rejected edit changed saved bytes");
    }
    const short = await edit(client, largePath, operations);
    assert.deepEqual(short.value, verified);
    assert.deepEqual(readValues((await readDisk(largeFile)).nodes), operations.map((operation) => operation[2]));

    const focused = (await rawPatch(largePath, [operations[0]], true)).saved_graphs;
    const [focusedGraph] = focused[0].graphs;
    assert(focusedGraph.pins_only);
    assert.deepEqual(focusedGraph.nodes.map((node) => [node.name, node.pins.map((pin) => pin.name)]), [[first, ["InString"]]]);
    assert.equal(verifyReceipt(focused).status, 0);
    const tampered = structuredClone(focused);
    tampered[0].graphs[0].nodes[0].pins[0].default_value = "Value that is not on disk";
    assert.match(verifyReceipt(tampered).stderr, /pin default differs/);
    const full = (await rawPatch(largePath, [operations[0]], false)).saved_graphs;
    assert(!full[0].graphs[0].pins_only);
    assert.equal(full[0].graphs[0].nodes.filter(({ name }) => name.startsWith("K2Node_CallFunction_")).length, 240);
    assert.equal(full[0].graphs[0].nodes.filter(({ name }) => name.startsWith("K2Node_Knot_")).length, 3);
    assert.equal(verifyReceipt(full).status, 0);
    const edge = ["K2Node_CallFunction_2.then", "K2Node_CallFunction_3.execute"];
    const structural = (await rawPatch(largePath, [operations[0], ["-", ...edge], ["+", ...edge]], true)).saved_graphs;
    assert(!structural[0].graphs[0].pins_only && structural[0].graphs[0].nodes.length === full[0].graphs[0].nodes.length);
    assert.equal(verifyReceipt(structural).status, 0);
    report.verificationPayloadBytes = {
      focused: Buffer.byteLength(JSON.stringify(focused)),
      full: Buffer.byteLength(JSON.stringify(full)),
    };
    await edit(client, largePath, original.map((value, i) => select(value, selectors[i])));
    assert.deepEqual(readValues((await readDisk(largeFile)).nodes), original);
  });
  report.smokeChecks.push(
    "both neighbor constraints resolve across two incoming and one outgoing K2 reroutes",
    "wrong endpoints, real intervening nodes, ambiguity, and a failed second operation leave saved bytes unchanged",
    "scalar edit sends only the selected pin receipt and independently detects a wrong saved value",
    "explicit full and automatic structural fallback verify complete disk graphs",
  );

  for (const [path, file, size] of [[fixturePath, fixtureFile, 12], [largePath, largeFile, 240]]) {
    await usingMcp(k2, "search", async (client) => {
      const original = readValues((await readDisk(file)).nodes);
      try {
        await record(`one literal edit, ${size} Print String nodes`, [true, false].map((focused) => ({
          name: focused ? "K2 focused verification" : "K2 full verification",
          measure: async (i) => {
            const value = `K2 ${focused ? "focused" : "full"} sample ${i}`;
            const sample = await edit(client, path, [select(value, selectors[0])], focused ? {} : { verify: "full" });
            assert.deepEqual(sample.value, verified);
            assert.equal(readValues((await readDisk(file)).nodes)[0], value);
            return sample;
          },
        })));
        await record(`two literal edits, ${size} Print String nodes`, [true, false].map((batch) => ({
          name: batch ? "K2 one batch" : "K2 separate calls",
          measure: async (i) => {
            const values = ["left", "right"].map((side) => `K2 ${batch ? "batch" : "split"} ${side} ${i}`);
            const edits = values.map((value, j) => select(value, selectors[j]));
            const samples = batch ? [await edit(client, path, edits)]
              : [await edit(client, path, [edits[0]]), await edit(client, path, [edits[1]])];
            assert(samples.every((sample) => sample.value?.verified === true));
            assert.deepEqual(readValues((await readDisk(file)).nodes), values);
            return { calls: samples.length, ...Object.fromEntries(["input", "output", "elapsed"].map((key) =>
              [key, samples.reduce((sum, sample) => sum + sample[key], 0)])) };
          },
        })));
      } finally {
        await edit(client, path, original.map((value, i) => select(value, selectors[i])));
        assert.deepEqual(readValues((await readDisk(file)).nodes), original);
      }
    });
  }
}

async function benchmarkGraphWorkflows({ path, nodeName, readPinFromDisk, verify }) {
  const largePath = "/Game/K2Bench/BP_K2LargeProjection";
  const largeFile = join(dirname(fixtureFile), "BP_K2LargeProjection.uasset");
  await prepareFixture(largePath, largeFile, 240);
  report.files.push(basename(largeFile));
  const { UnrealBridgeClient } = await import(pathToFileURL(join(dirname(k2.script), "bridgeClient.js")).href);
  const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(k2.port) });
  const nativeArgs = { path: largePath, graphName, source: "live" };
  const full = await bridge.send("k2_read_blueprint", nativeArgs);
  const inventory = await bridge.send("k2_read_blueprint", { ...nativeArgs, fields: "nodes" });
  assert.equal(full.nodes.length, inventory.nodes.length);
  assert(inventory.nodes.every((node) => !node.connectedPins && !node.values));
  report.projectionNativeBytes = {
    full: Buffer.byteLength(JSON.stringify(full)), nodes: Buffer.byteLength(JSON.stringify(inventory)),
  };
  await usingMcp({ ...k2, project, repeatNotice: "off" }, "compact", async (client) => {
    const run = (op, args, output) => rpc(client, "k2_call", { op, args, output });
    const call = async (...args) => (await run(...args)).value;
    const read = (args, output = "inline") => run("read", args, output);
    for (const source of ["live", "disk"]) {
      await record(`graph projection: warm ${source} snapshot`, [
        { name: "Full fields", measure: () => read({ path: largePath, source, snapshot: true }) },
        { name: "Nodes only", measure: () => read({ path: largePath, source, snapshot: true, fields: "nodes" }) },
        { name: "Links only", measure: () => read({ path: largePath, source, snapshot: true, fields: "links" }) },
        { name: "Values only", measure: () => read({ path: largePath, source, snapshot: true, fields: "values" }) },
      ]);
    }

    const initial = await readPinFromDisk();
    const probe = { path, match: nodeName, format: "json" };
    const change = (value) => run("set", { path, pinName: `${nodeName}.InString`, value });
    try {
      const before = [];
      for (const source of ["live", "disk"]) {
        const nodes = (await read({ ...probe, source, fields: "nodes" })).value;
        const values = (await read({ ...probe, source, fields: "values" })).value;
        const links = (await read({ ...probe, source, fields: "links" })).value;
        assert.equal(nodes.kind, "snapshot");
        assert.equal(values.kind, "snapshot");
        assert.equal(links.kind, "snapshot");
        assert.equal(new Set([nodes.rev, values.rev, links.rev]).size, 3);
        assert(Object.values(links.nodes)[0].pins.length > 0);
        assert.equal(Object.values(links.nodes)[0].values, undefined);
        before.push({ source, values });
      }
      const next = "Projection cache edit";
      await change(next);
      await verify(next);
      for (const { source, values } of before) {
        for (const fields of ["nodes", "links"]) {
          assert.equal((await read({ ...probe, source, fields })).value.kind, "unchanged");
        }
        const delta = (await read({ ...probe, source, fields: "values", revision: values.rev })).value;
        assert.equal(delta.kind, "delta");
        assert.equal(delta.base, values.rev);
        assert.equal(Object.values(delta.nodes)[0].values.InString, next);
        assert.equal(Object.values(delta.nodes)[0].pins, undefined);
      }
      const diskBase = before.find(({ source }) => source === "disk").values.rev;
      await usingMcp({ ...k2, project }, "compact", async (fresh) => {
        const { value: delta } = await rpc(fresh, "k2_call", {
          op: "read", args: { ...probe, source: "disk", fields: "values", revision: diskBase },
        });
        assert.equal(delta.kind, "delta");
        assert.equal(delta.base, diskBase);
        assert.equal(Object.values(delta.nodes)[0].values.InString, next);
      });
    } finally {
      await change(initial.value);
      await verify(initial.value);
    }
    const largeArgs = { path: largePath, graphName, withPinValues: true, maxNodes: 500 };
    const fullReply = await run("unreal_read_blueprint_summary", largeArgs, "inline");
    const automatic = await run("unreal_read_blueprint_summary", largeArgs);
    assert(automatic.value.file);
    assert.equal(await readFile(automatic.value.file, "utf8"), fullReply.text);
    const modified = (await stat(automatic.value.file)).mtimeMs;
    const cached = await run("unreal_read_blueprint_summary", largeArgs);
    assert.equal(cached.value.file, automatic.value.file);
    assert.equal((await stat(cached.value.file)).mtimeMs, modified);
    await record("large graph gateway reply", [
      { name: "Inline", measure: () => run("unreal_read_blueprint_summary", largeArgs, "inline") },
      { name: "Cached file", measure: () => run("unreal_read_blueprint_summary", largeArgs) },
    ]);

    const suffix = Date.now().toString(36);
    const original = `/Game/K2Bench/BP_DslOriginal_${suffix}`;
    const reconstructed = `/Game/K2Bench/BP_DslRebuilt_${suffix}`;
    report.roundtrip = await verifyBlueprintRoundtrip(call, original, reconstructed);

    const graph = (await read({ path: original, snapshot: true, format: "json" })).value.nodes;
    const [old, print] = Object.entries(graph).find(([, node]) =>
      node.type === "CallFunction" && node.pins?.some((wire) => wire.startsWith("in InString <-")));
    const originalFile = join(dirname(fixtureFile), `BP_DslOriginal_${suffix}.uasset`);
    const before = await readFile(originalFile);
    const replace = (remap) => call("patch", { path: original, save: true, patch: [[graphName, [
      ["call", "new", "/Script/Engine.KismetSystemLibrary:PrintString"],
      ["replace-node", old, "new", remap],
    ]]] });
    await assert.rejects(() => replace({ InString: "Key" }), /same type for InString/);
    assert((await readFile(originalFile)).equals(before), "Rejected transfer leaves saved bytes identical");
    assert.deepEqual(await replace({ InString: "InString" }), {
      success: true, saved: true, verified: true, added: 1, removed: 1, nodes: Object.keys(graph).length,
    });
    const updated = (await read({ path: original, snapshot: true, format: "json" })).value.nodes;
    assert.equal(updated[old], undefined);
    const [newId, newPrint] = Object.entries(updated).find(([, node]) =>
      node.type === "CallFunction" && node.pins?.some((wire) => wire.startsWith("in InString <-")));
    assert.notEqual(newId, old);
    assert.deepEqual(newPrint.pins, print.pins);
    const disk = (await read({ path: original, source: "disk", snapshot: true, format: "json" })).value.nodes;
    assert(disk[newId] && !disk[old], "Saved package contains the replacement and no original node");
    assert(Object.values(disk).some((node) => node.pins?.some((wire) => wire.includes(`${newId}.InString`))),
      "Independent saved read contains the remapped data link");
    const [oldBranch] = Object.entries(updated).find(([, node]) => node.type === "IfThenElse");
    const prior = updated[oldBranch].pins;
    assert.equal((await call("patch", { path: original, save: true, patch: [[graphName, [
      ["branch", "new"], ["replace-node", oldBranch, "new", { then: "else", else: "then" }],
    ]]] })).verified, true);
    const swapped = (await read({ path: original, snapshot: true, format: "json" })).value.nodes;
    const branch = Object.values(swapped).find((node) => node.type === "IfThenElse");
    for (const [from, to] of [["then", "else"], ["else", "then"]]) {
      const wire = prior.find((item) => item.startsWith(`out ${from} -> `));
      assert(branch.pins.includes(wire.replace(`out ${from} -> `, `out ${to} -> `)));
    }
  });
  report.smokeChecks.push("live and disk projections have independent deltas; the disk cache survives a fresh MCP session",
    "native node inventory skips links and defaults; a large reply preserves exact bytes and reuses its file",
    "node replacement rejects incompatible pin mappings and preserves links across save",
    "explicit remapping transfers links to different pin names",
    "native graph to DSL to a fresh native graph preserves typed pins, literals and wiring");
}

async function benchmarkVerifiedPatch() {
  const suffix = Date.now().toString(36);
  const path = `/Game/K2Bench/BP_Verified_${suffix}`;
  const file = join(dirname(fixtureFile), `BP_Verified_${suffix}.uasset`);
  const branchSize = 12;
  await prepareFixture(path, file, 1);
  report.files.push(basename(file));
  await usingMcp({ ...k2, project, repeatNotice: "off" }, "compact", async (client) => {
    const call = (op, args) => rpc(client, "k2_call", { op, args });
    const read = (fields) => call("read", { path, source: "disk", snapshot: true, fields, format: "json" });
    const savedPatch = (rows, extra) => call("patch", { path, save: true, patch: [[graphName, rows]], ...extra });
    const baseline = namedNodes((await read()).value);
    const [anchor] = Object.entries(baseline).find(([, node]) => node.values?.InString === "K2 benchmark 0");
    const preserved = Object.keys(baseline);
    const build = [];
    for (let i = 0; i < branchSize; ++i) {
      build.push(["call", `p${i}`, "/Script/Engine.KismetSystemLibrary:PrintString"]);
      build.push(["+", `${i === 0 ? anchor : `p${i - 1}`}.then`, `p${i}.execute`]);
    }

    const prepareDelete = async () => {
      const { value: added } = await savedPatch(build);
      assert.equal(added.added, branchSize);
      assert.equal(added.nodes, preserved.length + branchSize);
      const current = namedNodes((await read("nodes")).value);
      return Object.keys(current).filter((id) => !preserved.includes(id)).map((id) => ["delete", id, "disconnect"]);
    };
    const check = (reply) => {
      assert.deepEqual(reply, { success: true, saved: true, verified: true, removed: branchSize, nodes: preserved.length });
    };
    const measure = (followUp) => async () => {
      const rows = await prepareDelete();
      assert.equal(rows.length, branchSize);
      const steps = [await savedPatch(rows)];
      check(steps[0].value);
      if (followUp) {
        steps.push(await read("nodes"), await read("links"));
        assert.deepEqual(Object.keys(namedNodes(steps[1].value)).sort(), [...preserved].sort());
        const links = namedNodes(steps[2].value);
        for (const id of preserved) assert.deepEqual(links[id]?.pins, baseline[id].pins);
      }
      return {
        elapsed: steps.reduce((sum, step) => sum + step.elapsed, 0), calls: steps.length,
        input: steps.reduce((sum, step) => sum + step.input, 0),
        output: steps.reduce((sum, step) => sum + step.output, 0),
      };
    };
    await record("delete connected Blueprint branch and verify the saved result", [
      { name: "K2 automatic readback", measure: measure(false) },
      { name: "K2 with explicit node and link reads", measure: measure(true) },
    ]);

    const rows = await prepareDelete();
    const operationId = `verified-${suffix}`;
    const first = (await savedPatch(rows, { operationId, report: "full" })).value;
    assert.deepEqual(first.packages.flatMap((pkg) => pkg.changes), [{
      graph: `BP_Verified_${suffix}:EventGraph`, nodes: preserved.length, added: 0, removed: branchSize,
    }]);
    assert.deepEqual((await savedPatch(rows, { operationId, report: "full" })).value, first);
    assert.deepEqual(namedNodes((await read()).value), baseline);
    const literal = baseline[anchor].values.InString;
    const caseEdit = await savedPatch([["=", `${anchor}.InString`, literal.toUpperCase()]]);
    assert.deepEqual(caseEdit.value, { success: true, saved: true, verified: true });
    assert.equal(namedNodes((await read("values")).value)[anchor].values.InString, literal.toUpperCase());
    await savedPatch([["=", `${anchor}.InString`, literal]]);
  });
  report.smokeChecks.push("one saved patch verifies all deleted nodes and links; remaining nodes and wiring match the independent disk baseline",
    "full verification counts survive replay of the same operation ID",
    "a case-only scalar edit is saved and independently verified");
}

async function benchmarkCompactCatalog({ path, nodeName, readPinFromDisk, verify }) {
  const gateway = (client, op, args) => rpc(client, "k2_call", { op, args });
  const readArgs = { path, match: nodeName };
  const pinName = `${nodeName}.InString`;
  const names = { search: "K2 search", compact: "K2 compact gateway" };
  const read = (client, profile) => profile === "compact" ? gateway(client, "read", readArgs)
    : rpc(client, "k2_read_blueprint", readArgs);
  const set = (client, profile, value) => {
    const args = { path, pinName, value };
    return profile === "compact" ? gateway(client, "set", args) : rpc(client, "k2_set_pin", args);
  };
  await record("catalog: focused first read in a new session", Object.entries(names).map(([profile, name]) => ({
    name, measure: () => usingMcp(k2, profile, async (client) => {
      const sample = await read(client, profile);
      assert.equal(sample.value.kind, "snapshot");
      assert.equal(Object.keys(sample.value.nodes).length, 1);
      return sample;
    }),
  })));
  const initial = await readPinFromDisk();
  await usingMcp(k2, "search", (search) => usingMcp(k2, "compact", async (compact) => {
    const originalTools = (await compact.listTools()).tools;
    assert.deepEqual(originalTools.map(({ name }) => name), ["k2_call"]);
    assert.deepEqual((await read(compact, "compact")).value, (await read(search, "search")).value);
    const docs = await gateway(compact, "set");
    assert.deepEqual(docs.value.parameters.required, ["path", "pinName", "value"]);
    report.catalogDocs = { inputTokens: docs.input, outputTokens: docs.output, elapsedMs: ms(docs.elapsed) };
    await usingMcp({ ...k2, readOnly: true }, "compact", async (client) => {
      assert.equal((await read(client, "compact")).value.kind, "snapshot");
      await assert.rejects(() => set(client, "compact", "Blocked gateway write"), /read.only/i);
      assert.equal((await readPinFromDisk()).revision, initial.revision);
    });
    try {
      await record("catalog: one verified save", [[search, "search"], [compact, "compact"]].map(([client, profile]) => ({
        name: names[profile], measure: async (i) => {
          await set(search, "search", initial.value);
          const value = `Catalog benchmark ${i}`;
          const sample = await set(client, profile, value);
          assert.equal(sample.text, "saved");
          await verify(value);
          return sample;
        },
      })));
    } finally {
      await set(search, "search", initial.value);
      await verify(initial.value);
    }
    assert.deepEqual((await compact.listTools()).tools, originalTools);
  }));
  report.smokeChecks.push("gateway exposes one unchanged tool before and after docs, reads and writes",
    "gateway reads the same graph as a direct call and verifies a saved pin",
    "the gateway preserves the read-only bridge policy");
}

async function benchmarkCompactMcp({ path, nodeName, target, readPinFromDisk, verify, resultFor }) {
  const read = (client, options = {}) => rpc(client, "k2_read_blueprint", { path, ...options });
  const address = `title:${target.title}.InString`;
  const direct = (client, options) => rpc(client, "k2_set_pin", { path, pinName: address, ...options });
  const legacy = (client, pin, value, selector = []) => rpc(client, "unreal_call_tool", {
    tool: "k2_apply_blueprint_patch",
    args: { path, patch: [[graphName, [["=", pin, value, ...selector]]]], save: true },
  });
  const nodeAddress = `${nodeName}.InString`;
  const variants = [[compactBaseline, "K2 before compact MCP"], [k2, "K2 compact MCP"]];
  for (const [scenario, options] of [
    ["compact MCP: first auto read", {}],
    ["compact MCP: first disk summary", { source: "disk" }],
    ["compact MCP: first focused read", { match: nodeName }],
  ]) {
    await record(scenario, variants.map(([server, name]) => ({
      name, measure: () => usingMcp(server, "search", async (client) => {
        const sample = await read(client, options);
        assert.equal(sample.value.kind, "snapshot");
        assert.equal(sample.value.source, options.source ?? "live");
        assert.equal(Array.isArray(Object.values(sample.value.nodes)[0]), server === k2);
        return sample;
      }),
    })));
  }
  await usingMcp(compactBaseline, "search", (before) => usingMcp(k2, "search", async (after) => {
    assert((await after.listTools()).tools.some(({ name }) => name === "k2_set_pin"));
    for (const source of ["live", "disk"]) {
      const options = { source, snapshot: true };
      const previous = (await read(before, options)).value;
      const reduced = (await read(after, options)).value;
      assert.deepEqual(namedNodes(reduced), previous.nodes);
      assert.deepEqual((await read(after, { ...options, ...revisionView })).value, previous);
    }
    await record("compact MCP: repeated unchanged read", [[before, "K2 before compact MCP"], [after, "K2 compact MCP"]]
      .map(([client, name]) => ({ name, measure: async () => {
        const sample = await read(client, { source: "live" });
        assert.equal(sample.value.kind, "unchanged");
        return sample;
      } })));

    const graph = (await read(before, { snapshot: true })).value.nodes;
    const upstreamId = graph[target.id].pins.find((wire) => wire.includes("execute <-")).split(" <- ")[1].split(".")[0];
    const from = graph[upstreamId].title;
    const initial = await readPinFromDisk();
    const withReset = async (measure, value) => {
      await legacy(before, nodeAddress, initial.value);
      const result = await measure();
      await verify(value);
      return result;
    };
    try {
      await assert.rejects(() => direct(after, { value: "Ambiguous" }), /Ambiguous title:.*12 matches/);
      await assert.rejects(() => direct(after, { value: "Conflicting selectors", old: "", from }), /Use old or from\/to/);
      assert.equal((await readPinFromDisk()).revision, initial.revision);
      const smokeValue = "Compact MCP smoke";
      assert.equal((await direct(after, { from, value: smokeValue })).text, "saved");
      await verify(smokeValue);
      assert.equal((await direct(after, { from, value: smokeValue })).text, "unchanged");
      await assert.rejects(() => direct(after, { old: "", value: initial.value }), /expected current value/);
      assert.equal((await direct(after, { old: smokeValue, value: initial.value })).text, "saved");
      await verify(initial.value);
      await record("compact MCP: edit duplicate title by neighbor", [
        { name: "K2 before compact MCP", measure: (i) => {
          const value = `Compact direct ${i}`;
          return withReset(async () => {
            const result = await legacy(before, address, value, [{ from }]);
            assert.equal(result.value.verified, true);
            return result;
          }, value);
        } },
        { name: "K2 compact MCP", measure: (i) => {
          const value = `Compact direct ${i}`;
          return withReset(async () => {
            const result = await direct(after, { from, value });
            assert.equal(result.text, "saved");
            return result;
          }, value);
        } },
      ]);
      await record("compact MCP: focused read and verified save", variants.map(([server, name]) => ({
        name, measure: (i) => {
          const value = `Compact focused ${i}`;
          return withReset(() => usingMcp(server, "search", async (client) => {
            const start = performance.now();
            const view = await read(client, { match: nodeName });
            const [id] = Object.keys(view.value.nodes);
            const pin = `${id}.InString`;
            const edit = server === k2 ? await rpc(client, "k2_set_pin", { path, pinName: pin, value })
              : await legacy(client, pin, value);
            assert(server === k2 ? edit.text === "saved" : edit.value.verified);
            return resultFor([view, edit], performance.now() - start);
          }), value);
        },
      })));
    } finally {
      await legacy(before, nodeAddress, initial.value);
    }
  }));
  report.smokeChecks.push("compact live and disk rows match the previous named fields",
    "format json preserves the previous response including revisions", "direct setter rejects ambiguity and conflicting selectors",
    "direct setter verifies replays and honors exact expected values");
}

async function benchmarkArchitecture() {
  const stage = Number(cli["architecture-stage"]);
  const graphFixture = "/Game/K2Bench/BP_K2Large";
  const node = "K2Node_CallFunction_0";
  const { UnrealBridgeClient } = await import(pathToFileURL(join(dirname(k2.script), "bridgeClient.js")).href);
  const native = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(k2.port) });
  const rawArgs = { path: graphFixture, graphName, source: "live", match: node };
  const raw = await native.send("k2_read_blueprint", rawArgs);
  const architecture = { stage, internalNodes: raw.nodes.length, internalBytes: Buffer.byteLength(JSON.stringify(raw)) };
  assert(stage === 1 ? raw.nodes.length > 200 : raw.nodes.length === 1 || Object.keys(raw.nodes).length === 1);
  report.architecture = architecture;
  const shadow = join(dirname(project), "Saved", "K2BenchProjectCopy");
  await mkdir(join(shadow, "Content", "K2Bench"), { recursive: true });
  await writeFile(join(shadow, basename(project)), "{}");
  await copyFile(fixtureFile, join(shadow, "Content", "K2Bench", basename(fixtureFile)));
  await usingMcp({ ...k2, project: join(shadow, basename(project)) }, "search", async (client) => {
    await assert.rejects(() => rpc(client, "k2_read_blueprint", { path: fixturePath }), /Wrong K2 project.*bound to/);
  });
  await usingMcp({ ...k2, project }, "search", async (client) => {
    const request = { path: fixturePath, match: node, snapshot: true, ...revisionView };
    const live = (await rpc(client, "k2_read_blueprint", request)).value;
    const disk = (await rpc(client, "k2_read_blueprint", { ...request, source: "disk" })).value;
    const [liveId] = Object.keys(live.nodes);
    const [diskId] = Object.keys(disk.nodes);
    if (stage === 2) {
      assert.equal(liveId, diskId);
      assert(live.editBase && disk.editBase);
      assert.equal(live.editBase, disk.editBase);
      assert.notEqual(live.rev, live.editBase);
    }
    const initial = live.nodes[liveId].values.InString;
    const rows = (value, address = node) => [[graphName, [["=", address + ".InString", value]]]];
    const requestId = () => "mcp-bench-" + randomUUID();
    const deferred = requestId();
    const completed = requestId();
    const dispatch = (patch, operationId) => rpc(client, "unreal_call_tool", {
      tool: "k2_apply_blueprint_patch", args: { path: fixturePath, save: true, patch, operationId },
    });
    const status = (operationId) => rpc(client, "unreal_call_tool", { tool: "k2_patch_status", args: { operationId } });
    try {
      if (stage === 2) {
        const selected = await dispatch({ editBase: live.editBase, patches: rows("Edit by shared ID", liveId) }, requestId());
        assert(selected.value?.verified);
        await assert.rejects(() => dispatch({ editBase: live.editBase, patches: rows("Stale edit base", liveId) }, requestId()),
          /revision changed/);
      }
      const saved = await native.send("k2_apply_blueprint_patch", {
        path: fixturePath, patch: JSON.stringify(rows("Unverified earlier write")), operationId: deferred,
        save: true, verifySaved: true, focusSavedPins: true, skipUnchanged: true,
      });
      assert(saved.success && saved.assets[0]?.saved && !saved.saved_graphs);
      const verified = await dispatch(rows("Verified later write"), completed);
      assert(verified.value?.verified);
      const overwritten = (await status(deferred)).value;
      assert.equal(overwritten.state, "superseded");
      assert.equal(overwritten.packages?.[0]?.state, "superseded");
      assert.notEqual(overwritten.packages?.[0]?.revision, overwritten.packages?.[0]?.current_revision);
      assert.equal((await status(completed)).value.state, "verified");
      assert.equal((await dispatch(rows("Verified later write"), completed)).value.operationId, completed);
      await assert.rejects(() => dispatch(rows("A different payload"), completed), /operation_id_conflict/);
      const final = (await rpc(client, "k2_read_blueprint", { ...request, source: "disk" })).value;
      assert.equal(Object.values(final.nodes)[0].values.InString, "Verified later write");
    } finally {
      if (initial !== undefined) await dispatch(rows(initial), requestId());
    }

    await record("focused Blueprint read in an open editor", [{
      name: "K2 Workbench",
      measure: async () => {
        const result = await rpc(client, "k2_read_blueprint", { path: graphFixture, match: node, snapshot: true });
        assert.equal(Object.keys(result.value.nodes).length, 1);
        return result;
      },
    }]);
  });
  report.smokeChecks.push(
    "same-named copy cannot replace the configured K2 project",
    "an earlier saved package is superseded after a newer write, and replay uses the original operation receipt",
    ...(stage === 2 ? ["live and disk expose the same node ID and edit base; a superseded edit base is rejected"] : []),
  );
}

async function benchmarkUnifiedRead(path, getPin, setLiteral) {
  const tool = "k2_read_blueprint";
  const legacyArgs = { file: asset, graphName };
  const stockArgs = { path, graphName, withPinValues: true };
  const stockFull = (client) => rpc(client, "unreal_read_blueprint_summary", stockArgs);
  const oldFull = (client) => rpc(client, "k2_read_asset_file", legacyArgs);
  const check = (client, source, kind, options = {}) => async () => {
    const sample = await rpc(client, tool, { path, ...options });
    assert.equal(sample.value.source, source);
    assert.equal(sample.value.kind, kind, JSON.stringify(sample.value).slice(0, 500));
    return sample;
  };
  await usingMcp(stock, "full", (upstream) => usingMcp(k2, "full", (legacy) =>
    usingMcp(k2, "search", async (current) => {
      assert((await current.listTools()).tools.some(({ name }) => name === tool));
      const disk = (kind, options) => check(current, "disk", kind, { source: "disk", ...options });
      const diskPins = (kind, options) => disk(kind, { detail: "pins", ...options });
      const live = (kind, options) => check(current, "live", kind, options);
      const first = (await live("snapshot", revisionView)()).value;
      const before = (await diskPins("snapshot")()).value;
      const initial = getPin(before);
      const summary = await disk("snapshot", revisionView)();
      const diskNode = summary.value.nodes.K2Node_CallFunction_0 ? "K2Node_CallFunction_0"
        : Object.entries(summary.value.nodes).find(([, node]) => node.values?.InString === initial.value)?.[0];
      assert(diskNode, "Saved view includes the edited node");
      const savedValue = (view) => namedNode(view.nodes?.[diskNode], view.shared)?.values?.InString;
      assert.match(summary.value.rev, /^disk:[0-9a-f]{16}$/);
      assert.equal(savedValue(summary.value), initial.value);
      assert(!summary.value.default_type && !summary.text.includes("@"));
      assert(summary.output < nTokens(JSON.stringify(before)));
      assert(Object.values(summary.value.nodes).some((node) =>
        node.pins?.some((wire) => wire.includes(`${diskNode}.execute`))));
      const liveInitial = await stockFull(upstream);
      assert.deepEqual(first.nodes, Object.fromEntries(liveInitial.value.nodes.map(({ id, ...node }) => [id, node])));
      const byTitle = { match: "Print String" };
      assert.equal(savedValue((await disk("snapshot", byTitle)()).value), initial.value);
      assert(Object.values(namedNodes((await live("snapshot", { ...byTitle, source: "live" })()).value))
        .some((node) => node.values?.InString === initial.value));
      assert.equal((await live("unchanged", { path: asset, ...revisionView })()).value.rev, first.rev);
      assert.equal((await disk("unchanged", { path: asset, ...revisionView })()).value.rev, summary.value.rev);
      assert.equal((await diskPins("unchanged", { path: asset })()).value.rev, before.rev);
      assert.equal((await disk("snapshot", { revision: "disk:0000000000000000" })()).value.rev, summary.value.rev);
      assert.equal((await live("snapshot", { snapshot: true, ...revisionView })()).value.rev, first.rev);

      await record("first read of a saved graph in an MCP session, editor open", [
        { name: "stock unreal-mcp live summary", measure: () => usingMcp(stock, "full", stockFull) },
        { name: "K2 disk summary", measure: () => usingMcp(k2, "search", (client) => check(client, "disk", "snapshot", { source: "disk" })()) },
        { name: "K2 disk pins", measure: () => usingMcp(k2, "search", (client) => check(client, "disk", "snapshot", { source: "disk", detail: "pins" })()) },
        { name: "K2 unified auto", measure: () => usingMcp(k2, "search", (client) => check(client, "live", "snapshot")()) },
      ]);
      await record("repeat saved graph read, unchanged", [
        { name: "stock unreal-mcp live summary", measure: () => stockFull(upstream) },
        { name: "K2 offline reader, uncached", measure: () => oldFull(legacy) },
        { name: "K2 unified auto", measure: live("unchanged") },
        { name: "K2 unified disk, absolute path", measure: disk("unchanged", { path: asset }) },
      ]);

      const liveBase = (await live("unchanged", { source: "live", ...revisionView })()).value;
      await record("repeat live graph read, unchanged", [
        { name: "stock unreal-mcp live summary", measure: () => stockFull(upstream) },
        { name: "K2 unified live", measure: live("unchanged", { source: "live" }) },
      ]);
      let updated;
      await record("repeat live graph read, one unsaved pin changed", [
        { name: "stock unreal-mcp live summary", measure: async () => {
          const sample = await stockFull(upstream);
          assert(sample.value.nodes.some((node) => node.values?.InString === updated));
          return sample;
        } },
        { name: "K2 unified auto", measure: async () => {
          const sample = await live("delta")();
          assert(Object.values(namedNodes(sample.value)).some((node) => node.values?.InString === updated));
          return sample;
        } },
      ], async (i) => {
        updated = `Unsaved delta ${i}`;
        await setLiteral(upstream, updated);
      });
      await live("snapshot", { revision: liveBase.rev })();
      const forcedDisk = (await diskPins("snapshot", { snapshot: true })()).value;
      assert.equal(forcedDisk.rev, before.rev);
      assert.equal(getPin(forcedDisk).value, initial.value);
      await live("unchanged")();

      const save = () => rpc(upstream, "unreal_save_blueprint", { path });
      await save();
      await live("unchanged")();
      const saved = (await diskPins("snapshot", { snapshot: true })()).value;
      assert.equal(getPin(saved).value, updated);
      const explicitDelta = (await check(current, "disk", "delta", { revision: before.rev })()).value;
      assert.equal(explicitDelta.defaults[initial.id.split(".")[0]], updated);
      const summaryDelta = (await check(current, "disk", "delta", { revision: summary.value.rev })()).value;
      assert.equal(summaryDelta.base, summary.value.rev);
      assert.equal(savedValue(summaryDelta), updated);
      await disk("unchanged")();

      let historicalRevision = saved.rev;
      await record("repeat saved graph read, one saved pin changed", [
        { name: "K2 offline reader, uncached", measure: async () => {
          const sample = await oldFull(legacy);
          assert.equal(getPin(sample.value).value, updated);
          return sample;
        } },
        { name: "K2 disk pins", measure: async () => {
          const sample = await diskPins("delta")();
          assert.equal(sample.value.defaults[initial.id.split(".")[0]], updated);
          return sample;
        } },
        { name: "K2 disk summary", measure: async () => {
          const sample = await disk("delta")();
          assert.equal(savedValue(sample.value), updated);
          return sample;
        } },
        { name: "K2 unified auto", measure: async () => {
          const sample = await live("delta")();
          assert(Object.values(namedNodes(sample.value)).some((node) => node.values?.InString === updated));
          return sample;
        } },
      ], async (i) => {
        updated = `Saved delta ${i}`;
        if (i === count - 2) historicalRevision = (await diskPins("unchanged")()).value.rev;
        await setLiteral(upstream, updated);
        await save();
      });
      assert.equal((await diskPins("delta", { revision: historicalRevision })()).value.base, historicalRevision);
      report.smokeChecks.push(
        "unified read visible in search without enable calls", "absolute and Unreal paths share a baseline",
        "unknown base and explicit snapshot return a full view", "forced disk ignores unsaved changes",
        "first auto read contains the same node fields as the stock summary",
        "auto stays on the editor view across a save and explicit disk reads", "historical disk revision survives multiple saves",
        "an explicit disk revision automatically selects the disk view",
        "an evicted live revision yields a fresh snapshot",
        "the same spaced node title finds PrintString in both sources",
        "default disk summary retains connections and values without patch addresses",
        "disk summary and disk pin cursors are independent",
      );
    })));

  const listener = createServer();
  await new Promise((resolve, reject) => {
    listener.once("error", reject);
    listener.listen(0, "127.0.0.1", resolve);
  });
  const port = String(listener.address().port);
  await new Promise((resolve) => listener.close(resolve));
  await usingMcp({ ...k2, port, project }, "search", async (client) => {
    const first = (await rpc(client, tool, { path, ...revisionView })).value;
    assert.equal(first.source, "disk");
    assert.equal(first.kind, "snapshot");
    assert.match(first.rev, /^disk:[0-9a-f]{16}$/);
    assert.equal((await rpc(client, tool, { path: asset })).value.kind, "unchanged");
    await assert.rejects(() => rpc(client, tool, { path, source: "live" }), /nothing is listening/i);
  });
  report.smokeChecks.push("offline auto resolves /Game and absolute paths; forced live reports the missing editor");
}

if (project) {
  const stockEngine = await sessionProject(stock, "UnrealMCPBridge");
  const k2Engine = await sessionProject(k2, "K2Workbench");
  assert.equal(stockEngine, k2Engine);
  report.engine = k2Engine;
  if (cli["prepare-fixture"]) await prepareFixture();
}
await stat(asset);
const compactBaseline = cli["compact-baseline"] && { ...k2, script: resolve(cli["compact-baseline"]) };
for (const [variant, server] of [["stock unreal-mcp", stock], ["K2 Workbench", k2],
  ...(compactBaseline ? [["K2 before compact MCP", compactBaseline]] : [])]) {
  for (const profile of ["search", "full", ...((cli["compact-catalog"] || cli["graph-workflows"]) && server === k2 ? ["compact"] : [])]) {
    const result = await usingMcp(server, profile, async (client) => {
      const { tools } = await client.listTools();
      if (server === k2 && tools.find(({ name }) => name === "k2_read_blueprint")?.inputSchema.properties?.format) {
        revisionView = { format: "json" };
      }
      return { variant, profile, toolCount: tools.length,
        schemaTokens: nTokens(JSON.stringify(tools)), instructionTokens: nTokens(client.getInstructions() ?? "") };
    });
    report.profiles.push(result);
  }
}

const stockText = (await shell(stockRust, [asset])).text;
const viaMcp = (name, args) => usingMcp(k2, "full", (client) => rpc(client, name, args));
assert.equal((await viaMcp("k2_read_asset_file", { file: asset, report: true })).text, stockText, "full fixture report differs from stock Rust");
await record("full saved asset report", [
  { name: "stock rust-uasset CLI", measure: () => shell(stockRust, [asset]) },
  { name: "K2 Rust CLI", measure: () => shell(k2.exe, [asset, "--report"]) },
  { name: "K2 MCP offline reader", measure: () => viaMcp("k2_read_asset_file", { file: asset, report: true }) },
]);

if (project) {
  const contentRelative = slash(relative(join(dirname(project), "Content"), asset));
  assert(!contentRelative.startsWith("../") && contentRelative.endsWith(".uasset"), "The asset must belong to this editor project");
  const path = `/Game/${contentRelative.slice(0, -7)}`;
  const read = (server, name, args) => usingMcp(server, "full", (client) => rpc(client, name, args));
  await record("live EventGraph, same explanation", [stock, k2].map((server) => ({
    name: server === stock ? "stock unreal-mcp" : "K2 Workbench",
    measure: async () => {
      const reply = await read(server, "unreal_explain_graph", { path, graphName });
      assert(reply.value?.nodeCount > 0);
      return reply;
    },
  })));
  await record("saved EventGraph, compact pins", [
    { name: "K2 Rust CLI", measure: () => shell(k2.exe, [asset, graphName, "--snapshot", "--no-cache"]) },
    { name: "K2 MCP offline reader", measure: () => viaMcp("k2_read_asset_file", { file: asset, graphName }) },
  ]);
  if (cli.edit) {
    assert.equal(basename(project), "K2Benchmark.uproject");
    await stat(join(dirname(project), ".k2-workbench-benchmark"));
    assert.equal(path, fixturePath);
    const query = { path, graphName, match: "Print String", withPinValues: true };
    const nodeName = "K2Node_CallFunction_0";
    const getPin = (view) => {
      const pins = view?.nodes?.[nodeName]?.[0];
      const pin = pins?.find(([label]) => label.endsWith(".InString"));
      assert(pin && view.rev, "Fixture pin and revision are required");
      return { id: pin[0], value: pin.at(-1), revision: view.rev };
    };
    const readPinFromDisk = async () => getPin(JSON.parse((await shell(k2.exe, [asset, `${graphName}::${nodeName}`, "--snapshot", "--no-cache"])).text));
    const initial = await readPinFromDisk();
    const stockView = (await read(stock, "unreal_read_blueprint_summary", query)).value;
    const target = stockView.nodes.find((node) => node.values?.InString === initial.value);
    assert(target?.id, "Fixture pin must be identifiable in both representations");
    const verify = async (value) => assert.equal((await readPinFromDisk()).value, value);
    const resultFor = (steps, elapsed) => ({ elapsed, calls: steps.length,
      input: steps.reduce((sum, step) => sum + step.input, 0), output: steps.reduce((sum, step) => sum + step.output, 0) });
    const requestFor = ({ id, revision }, value, save) => ({
      path, save, report: "full", patch: { rev: revision, patches: [[graphName, [["=", id, value]]]] },
    });
    const preview = await viaMcp("k2_apply_blueprint_patch", requestFor(initial, "K2 unsaved preview", false));
    assert(preview.value.success && preview.value.assets.every((asset) => !asset.saved));
    assert.equal((await readPinFromDisk()).revision, initial.revision, "Preview changed the saved asset");
    await assert.rejects(() => viaMcp("k2_apply_blueprint_patch", requestFor({ ...initial, revision: "0000000000000000" }, "stale", true)), /revision changed/);
    assert.equal((await readPinFromDisk()).revision, initial.revision, "A stale patch changed the saved asset");
    const actions = await viaMcp("k2_find_blueprint_actions", { path, graphName, match: "Sequence", limit: 3 });
    assert(actions.value?.success && actions.value.actions.length > 0);
    report.smokeChecks = ["preview leaves saved bytes unchanged", "stale patch refused", "graph-context node search"];
    if (cli["graph-workflows"]) await benchmarkGraphWorkflows({ path, nodeName, readPinFromDisk, verify });
    if (cli["verified-patch"]) await benchmarkVerifiedPatch();
    if (cli["compact-catalog"]) await benchmarkCompactCatalog({ path, nodeName, readPinFromDisk, verify });
    if (compactBaseline) await benchmarkCompactMcp({ path, nodeName, target, readPinFromDisk, verify, resultFor });
    if (cli["batch-patch"]) await benchmarkBatchPatches();
    if (cli["advanced-patch"]) await benchmarkAdvancedPatches();
    if (cli["architecture-stage"]) await benchmarkArchitecture();
    if (cli["auto-patch"]) {
      const readGraph = (client, options = {}) => rpc(client, "k2_read_blueprint", { path, ...options });
      const readNode = (client) => readGraph(client, { match: nodeName });
      const readStockNode = (client) => rpc(client, "unreal_read_node_detail", { path, graphName, nodeId: target.id });
      const liveValue = ({ value }, id = target.id) => namedNode(value.nodes[id], value.shared)?.values?.InString;
      const stockValue = ({ value }) => value.pins.find((pin) => pin.name === "InString")?.defaultValue;
      const namedRows = (nodeId, literal, pin = "InString") => [[graphName, [["=", `${nodeId}.${pin}`, literal]]]];
      const byTitle = (title, literal, ...expected) => [[graphName, [["=", `title:${title}.InString`, literal, ...expected]]]];
      const edit = (client, args) => rpc(client, "unreal_call_tool", { tool: "k2_apply_blueprint_patch", args });
      let predecessorTitle;

      await usingMcp(k2, "search", async (client) => {
        const base = await readPinFromDisk();
        const inspected = await readNode(client);
        const [nodeId] = Object.keys(inspected.value.nodes);
        assert.match(nodeId, /^[0-9a-f]{8,32}$/i);
        assert.equal(liveValue(inspected, nodeId), base.value);
        const preview = await edit(client, { path, patch: namedRows(nodeId, "Named preview") });
        assert(preview.value.success && preview.value.assets.every((asset) => !asset.saved));
        assert.equal((await readPinFromDisk()).revision, base.revision);
        await assert.rejects(() => edit(client, { path, save: true, patch: namedRows(nodeId, "Invalid", "MissingPin") }),
          /Available pins:.*InString/);
        await assert.rejects(() => edit(client, { path, save: true, patch: namedRows(nodeId.slice(0, 7), "Invalid") }),
          /Node not found or ambiguous/);
        assert.equal((await readPinFromDisk()).revision, base.revision);

        const graph = { nodes: namedNodes((await readGraph(client)).value) };
        const incoming = graph.nodes[nodeId].pins.find((wire) => /^in execute <- [0-9a-f]+\.then$/i.test(wire));
        assert(incoming, "Fixture has an incoming execution wire");
        const source = incoming.split(" <- ")[1];
        predecessorTitle = graph.nodes[source.split(".")[0]]?.title;
        const wirePreview = await edit(client, { path, patch: [[graphName, [
          ["-", source, `${nodeId}.execute`],
          ["+", source, `${nodeId}.execute`],
        ]]] });
        assert(wirePreview.value.success && wirePreview.value.assets.every((asset) => !asset.saved));
        const disk = (await readGraph(client, { source: "disk", match: nodeName, ...revisionView })).value;
        const namedDiskPreview = await edit(client, {
          path, patch: disk.editBase
            ? { editBase: disk.editBase, patches: namedRows(nodeName, "Disk named preview") }
            : { rev: disk.rev, patches: namedRows(nodeName, "Disk named preview") },
        });
        assert(namedDiskPreview.value.success && namedDiskPreview.value.assets.every((asset) => !asset.saved));
        assert.equal((await readPinFromDisk()).revision, base.revision);

        const short = await edit(client, { path, save: true, patch: namedRows(nodeId, "K2 verified smoke") });
        assert.deepEqual(short.value, { success: true, saved: true, verified: true });
        await verify("K2 verified smoke");
        if (cli["title-patch"]) {
          const revision = (await readPinFromDisk()).revision;
          await assert.rejects(() => edit(client, { path, save: true, patch: byTitle(target.title, "Ambiguous") }),
            /Ambiguous title:.*12 matches.*Candidates:/);
          await assert.rejects(() => edit(client, {
            path, save: true, patch: byTitle(target.title, "Wrong case", "K2 VERIFIED SMOKE"),
          }), /expected current value/);
          assert.equal((await readPinFromDisk()).revision, revision);
          const selectedByValue = await edit(client, {
            path, save: true, patch: byTitle(target.title, "K2 title selected", "K2 verified smoke"),
          });
          assert.deepEqual(selectedByValue.value, { success: true, saved: true, verified: true });
          await verify("K2 title selected");
        }
        if (cli["neighbor-patch"]) {
          assert(predecessorTitle, "Fixture has a named upstream node");
          const revision = (await readPinFromDisk()).revision;
          const withNeighbor = (selector, value = "Unwanted edit") =>
            edit(client, { path, save: true, patch: byTitle(target.title, value, selector) });
          await assert.rejects(() => withNeighbor({ from: predecessorTitle, to: predecessorTitle, pin: "then" }),
            /endpoint object/);
          await assert.rejects(() => withNeighbor({ to: predecessorTitle, pin: "then" }),
            /specified neighbor/);
          await assert.rejects(() => withNeighbor({ from: predecessorTitle, pin: "MissingOutput" }),
            /specified neighbor/);
          await assert.rejects(() => withNeighbor({ from: target.title, pin: "then" }),
            /Ambiguous title:.*11 matches/);
          assert.equal((await readPinFromDisk()).revision, revision);
          let selected = await withNeighbor({ from: predecessorTitle, pin: "then" }, "K2 selected by predecessor");
          assert.deepEqual(selected.value, { success: true, saved: true, verified: true });
          await verify("K2 selected by predecessor");

          const outgoing = graph.nodes[nodeId].pins.find((wire) => /^out then -> [0-9a-f]+\.execute$/i.test(wire));
          assert(outgoing, "Fixture has an outgoing execution wire");
          const nextId = outgoing.split(" -> ")[1].split(".")[0];
          selected = await withNeighbor({ to: nextId, pin: "execute" }, "K2 selected by successor");
          assert.deepEqual(selected.value, { success: true, saved: true, verified: true });
          await verify("K2 selected by successor");
        }
      });
      await usingMcp({ ...k2, exe: process.execPath }, "search", async (client) => {
        const failedVerificationValue = "K2 saved before verification failed";
        await assert.rejects(() => edit(client, {
          path, save: true, patch: namedRows(nodeName, failedVerificationValue),
        }), /"saved":true,"verified":false/);
        await verify(failedVerificationValue);
      });
      report.smokeChecks.push(
        "default search profile edits a named pin from the compact editor read via dispatch",
        "unknown node or pin is rejected before any save and missing pins list the target node's pins",
        "named link endpoints resolve on both sides",
        "a disk summary revision protects a named patch",
        "default patch reports verified save without graph snapshots or a follow-up read",
        "verification failure after a successful save reports the saved state",
      );
      if (cli["title-patch"]) {
        report.smokeChecks.push("ambiguous title and incorrect old value refused before save",
          "duplicate title and exact old value select the intended node");
      }
      if (cli["neighbor-patch"]) {
        report.smokeChecks.push("predecessor title and successor ID select the same intended duplicate",
          "wrong pin, wrong direction, ambiguous neighbor and malformed selector leave saved bytes unchanged");
      }

      const measureTitle = (i) => usingMcp(k2, "search", async (client) => {
        const before = await readPinFromDisk();
        const value = `K2 title cycle ${i}`;
        const start = performance.now();
        const applied = await edit(client, { path, save: true, patch: byTitle(target.title, value, before.value) });
        const elapsed = performance.now() - start;
        assert.deepEqual(applied.value, { success: true, saved: true, verified: true });
        await verify(value);
        return resultFor([applied], elapsed);
      });
      const measureNeighbor = (i) => usingMcp(k2, "search", async (client) => {
        const value = `K2 neighbor cycle ${i}`;
        const start = performance.now();
        const applied = await edit(client, {
          path, save: true, patch: byTitle(target.title, value, { from: predecessorTitle, pin: "then" }),
        });
        const elapsed = performance.now() - start;
        assert.deepEqual(applied.value, { success: true, saved: true, verified: true });
        await verify(value);
        return resultFor([applied], elapsed);
      });

      for (const focused of [true, false]) {
        const scenario = focused
          ? "full edit cycle, target node known"
          : "full edit cycle, start from graph summary";
        const measureK2 = (autoPins, short = false) => (i) => usingMcp(k2, "search", async (client) => {
          const value = `K2 ${short ? "verified" : autoPins ? "auto" : "pin"} cycle ${i}`;
          const before = await readPinFromDisk();
          const start = performance.now();
          const steps = [];
          let selectedId = target.id;
          if (autoPins || !focused) {
            const inspected = focused ? await readNode(client) : await readGraph(client);
            if (focused) [selectedId] = Object.keys(inspected.value.nodes);
            assert.equal(liveValue(inspected, selectedId), before.value);
            steps.push(inspected);
          }
          let args = { path, save: true, report: short ? undefined : "full", patch: namedRows(selectedId, value) };
          if (!autoPins) {
            const inspected = await readGraph(client, { detail: "pins", match: nodeName });
            const pin = getPin(inspected.value);
            assert.equal(pin.value, before.value);
            steps.push(inspected);
            args = requestFor(pin, value, true);
          }
          const applied = await edit(client, args);
          assert(applied.value.success && applied.value.saved && applied.value.verified);
          steps.push(applied);
          if (!short) {
            assert(applied.value.assets.some((asset) => asset.saved));
            const verified = await readNode(client);
            assert.equal(liveValue(verified, selectedId), value);
            steps.push(verified);
          } else {
            assert.deepEqual(applied.value, { success: true, saved: true, verified: true });
          }
          const elapsed = performance.now() - start;
          await verify(value);
          return resultFor(steps, elapsed);
        });
        await record(scenario, [
          { name: "stock unreal-mcp", measure: (i) => usingMcp(stock, "full", async (client) => {
            const value = `Stock edit cycle ${i}`;
            const before = await readPinFromDisk();
            const start = performance.now();
            const inspected = focused ? await readStockNode(client)
              : await rpc(client, "unreal_read_blueprint_summary", { path, graphName, withPinValues: true });
            const prior = focused ? stockValue(inspected)
              : inspected.value.nodes.find((node) => node.id === target.id)?.values?.InString;
            assert.equal(prior, before.value);
            const steps = [inspected];
            steps.push(await rpc(client, "unreal_set_pin_default_value", { path, graphName, nodeId: target.id, pinName: "InString", value }));
            steps.push(await rpc(client, "unreal_compile_blueprint", { path }));
            steps.push(await rpc(client, "unreal_save_blueprint", { path }));
            const verified = await readStockNode(client);
            assert.equal(stockValue(verified), value);
            steps.push(verified);
            const elapsed = performance.now() - start;
            await verify(value);
            return resultFor(steps, elapsed);
          }) },
          { name: "K2 explicit pin detail", measure: measureK2(false) },
          { name: "K2 automatic pin lookup", measure: measureK2(true) },
          { name: "K2 verified save", measure: measureK2(true, true) },
          ...(cli["title-patch"] ? [{ name: "K2 title and known old value", measure: measureTitle }] : []),
          ...(cli["neighbor-patch"] ? [{ name: "K2 neighbor lookup, old value unknown", measure: measureNeighbor }] : []),
        ]);
      }

      if (cli["title-patch"]) {
        const uniquePath = "/Game/K2Bench/BP_K2TitleUnique";
        const uniqueFile = join(dirname(fixtureFile), "BP_K2TitleUnique.uasset");
        if (!(await stat(uniqueFile).catch(() => undefined))) {
          await usingMcp(stock, "full", async (client) => {
            await rpc(client, "unreal_create_blueprint", { packagePath: uniquePath, parentClass: "Actor" });
            await rpc(client, "unreal_build_graph", {
              path: uniquePath, graphName,
              nodes: [
                { ref: "entry", nodeType: "Event", eventName: "ReceiveBeginPlay" },
                { ref: "print", nodeType: "CallFunction", functionName: "PrintString",
                  className: "/Script/Engine.KismetSystemLibrary" },
              ],
              connections: [{ from: "entry.then", to: "print.execute" }],
              pinDefaults: [{ node: "print", pin: "InString", value: "Unique title fixture" }],
            });
            await rpc(client, "unreal_save_blueprint", { path: uniquePath });
          });
        }
        report.files.push(basename(uniqueFile));
        const measureUnique = (direct) => (i) => usingMcp(k2, "search", async (client) => {
          const value = `K2 unique ${direct ? "title" : "read"} ${i}`;
          const steps = [];
          const start = performance.now();
          let patch = byTitle(target.title, value);
          if (!direct) {
            const inspected = await rpc(client, "k2_read_blueprint", { path: uniquePath, match: target.title });
            const nodeIds = Object.keys(inspected.value.nodes);
            assert.equal(nodeIds.length, 1);
            patch = namedRows(nodeIds[0], value);
            steps.push(inspected);
          }
          const applied = await edit(client, { path: uniquePath, patch, save: true });
          const elapsed = performance.now() - start;
          assert.deepEqual(applied.value, { success: true, saved: true, verified: true });
          steps.push(applied);
          const raw = await shell(k2.exe, [uniqueFile, `${graphName}::${nodeName}`, "--snapshot", "--no-cache"]);
          assert.equal(getPin(JSON.parse(raw.text)).value, value);
          return resultFor(steps, elapsed);
        });
        await record("full edit cycle, unique title", [
          { name: "K2 verified save after focused read", measure: measureUnique(false) },
          { name: "K2 direct title", measure: measureUnique(true) },
        ]);
        report.smokeChecks.push("unique display title resolves directly and the saved value is verified");
      }
    }

    if (cli["unified-read"]) {
      await benchmarkUnifiedRead(path, getPin, (client, value) =>
        rpc(client, "unreal_set_pin_default_value", { path, graphName, nodeId: target.id, pinName: "InString", value }));
    }

    for (const includeRead of [false, true]) {
      const scenario = includeRead ? "inspect pin, change default, compile and save" : "known pin: change default, compile and save";
      await record(scenario, [
        { name: "stock unreal-mcp", measure: (i) => usingMcp(stock, "full", async (client) => {
          const value = `Stock benchmark ${i}`;
          const previous = await readPinFromDisk();
          const start = performance.now();
          const steps = [];
          if (includeRead) {
            const inspected = await rpc(client, "unreal_read_blueprint_summary", query);
            assert.equal(inspected.value.nodes.find((node) => node.id === target.id)?.values?.InString, previous.value);
            steps.push(inspected);
          }
          steps.push(await rpc(client, "unreal_set_pin_default_value", { path, graphName, nodeId: target.id, pinName: "InString", value }));
          steps.push(await rpc(client, "unreal_compile_blueprint", { path }));
          steps.push(await rpc(client, "unreal_save_blueprint", { path }));
          const elapsed = performance.now() - start;
          await verify(value);
          return resultFor(steps, elapsed);
        }) },
        { name: "K2 compact patch", measure: (i) => usingMcp(k2, "full", async (client) => {
          const value = `Unified benchmark ${i}`;
          let pin = includeRead ? undefined : await readPinFromDisk();
          const start = performance.now();
          const steps = [];
          if (includeRead) {
            const inspected = cli["unified-read"]
              ? await rpc(client, "k2_read_blueprint", { path, detail: "pins", match: nodeName })
              : await rpc(client, "k2_read_asset_file", { file: asset, graphName, nodeId: nodeName });
            pin = getPin(inspected.value);
            steps.push(inspected);
          }
          const step = await rpc(client, "k2_apply_blueprint_patch", requestFor(pin, value, true));
          steps.push(step);
          const elapsed = performance.now() - start;
          assert(step.value.success && step.value.verified && step.value.assets.some((asset) => asset.saved));
          await verify(value);
          return resultFor(steps, elapsed);
        }) },
      ]);
    }
  }
}
if (cli.output) await writeFile(resolve(cli.output), `${JSON.stringify(report, null, 2)}\n`);
console.log(JSON.stringify({ profiles: report.profiles }, null, 2));
