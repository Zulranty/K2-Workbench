import assert from "node:assert/strict";
import { execFile } from "node:child_process";
import { createHash } from "node:crypto";
import { mkdir, readFile, stat, writeFile } from "node:fs/promises";
import { basename, dirname, join, relative, resolve } from "node:path";
import { parseArgs, promisify } from "node:util";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { encode } from "gpt-tokenizer/encoding/o200k_base";
import { SERVER_PATH } from "./lib/mcpStdio.mjs";

const { values, positionals } = parseArgs({
  allowPositionals: true,
  options: {
    project: { type: "string" },
    stock: { type: "string" },
    k2: { type: "string", default: SERVER_PATH },
    "stock-port": { type: "string" },
    "k2-port": { type: "string" },
    "k2-rust": { type: "string" },
    "skill-rust": { type: "string" },
    "skill-doc": { type: "string" },
    "focus-node": { type: "string" },
    "focus-pin": { type: "string" },
    "focus-value": { type: "string" },
    repeats: { type: "string", default: "5" },
    output: { type: "string" },
  },
});
for (const name of ["project", "stock", "stock-port", "k2-port", "k2-rust", "skill-rust", "skill-doc", "output"]) {
  assert(values[name], `Pass --${name}`);
}
assert(positionals.length, "Pass Blueprint files relative to the project's Content directory");
const focus = [values["focus-node"], values["focus-pin"], values["focus-value"]];
assert(focus.every((value) => value === undefined) || focus.every((value) => value !== undefined),
  "Pass focus-node, focus-pin and focus-value together");
const project = resolve(values.project);
assert.equal(basename(project), "K2Benchmark.uproject");
const root = dirname(project);
await stat(join(root, ".k2-workbench-benchmark"));
const repeats = Number(values.repeats);
assert(Number.isInteger(repeats) && repeats > 0);
const execute = promisify(execFile);
const round = (n) => Math.round(n * 100) / 100;
const tokens = (s) => encode(s).length;
const quote = (s) => "'" + s.replaceAll("'", "''") + "'";
const digest = async (file) => createHash("sha256").update(await readFile(file)).digest("hex");
const forwardSlashes = (file) => file.replaceAll("\\", "/");
const skillRust = forwardSlashes(resolve(values["skill-rust"]));
const k2Rust = resolve(values["k2-rust"]);
const graphName = "EventGraph";
const output = resolve(values.output);
await mkdir(dirname(output), { recursive: true });

const variants = ["stock", "k2-auto", "k2-disk", "skill"];
const files = await Promise.all(positionals.map(async (asset) => {
  assert(/^[\w-]+(?:\/[\w-]+)*\.uasset$/.test(asset), `Expected a Content-relative .uasset path: ${asset}`);
  const file = join(root, "Content", asset);
  return { file, package: `/Game/${asset.slice(0, -7)}`, sha256: await digest(file) };
}));
const report = {
  encoding: "o200k_base", project, repeats, variants, graph: graphName,
  executables: { skill: { path: skillRust, sha256: await digest(skillRust) }, k2: { path: k2Rust, sha256: await digest(k2Rust) } },
  preparation: {}, fixtures: [],
};
const clients = new Map();

async function connect(id, server, port, profile) {
  const client = new Client({ name: "blueprint-reader-benchmark", version: "1" });
  clients.set(id, client);
  const transport = new StdioClientTransport({
    command: process.execPath,
    args: [resolve(server)],
    stderr: "ignore",
    env: { ...process.env, UNREAL_MCP_BRIDGE_PORT: port, UNREAL_MCP_PROFILE: profile,
      UNREAL_MCP_MODE: "standard", UNREAL_MCP_REPEAT_NOTICE: "off", K2_PROJECT: project, K2_UASSET_EXE: k2Rust },
  });
  const started = performance.now();
  await client.connect(transport, { timeout: 15_000 });
  const handshakeMs = round(performance.now() - started);
  const listStarted = performance.now();
  const { tools } = await client.listTools();
  const listMs = round(performance.now() - listStarted);
  const catalogue = tools.map(({ name }) => name).sort();
  assert.deepEqual(catalogue, id === "stock"
    ? ["unreal_call_tool", "unreal_doctor", "unreal_enable_tools", "unreal_list_tools", "unreal_ping"] : ["k2_call"]);
  const schema = id === "stock"
    ? { name: "unreal_list_tools", arguments: { schema: "unreal_read_blueprint_summary" } }
    : { name: "k2_call", arguments: { op: "read" } };
  const schemaResult = await invoke(id, schema);
  assert(id === "stock" ? schemaResult.body.tools?.unreal_read_blueprint_summary?.parameters : schemaResult.body.parameters);
  const ping = id === "stock"
    ? { name: "unreal_ping", arguments: {} } : { name: "k2_call", arguments: { op: "unreal_ping", args: {} } };
  const pingResult = await invoke(id, ping);
  assert.equal(pingResult.body.plugin, id === "stock" ? "UnrealMCPBridge" : "K2Workbench");
  assert.equal(resolve(pingResult.body.projectFile).toLowerCase(), project.toLowerCase());
  report.preparation[id] = {
    profile, instructions: tokens(client.getInstructions() ?? ""), definitions: tokens(JSON.stringify(tools)),
    handshakeMs, listMs, catalogue, schema: schemaResult.measure, ping: pingResult.measure, engine: pingResult.body.engineVersion,
  };
}

function measure(request, result, ms) {
  const input = tokens(request);
  const output = result.reduce((sum, block) => sum + tokens(block), 0);
  return { input, output, tokens: input + output, ms };
}

async function invoke(id, request) {
  const started = performance.now();
  const result = await clients.get(id).callTool(request, undefined, { timeout: 60_000 });
  const ms = round(performance.now() - started);
  assert(!result.isError, JSON.stringify(result.content));
  const blocks = result.content.filter((part) => part.type === "text").map(({ text }) => text);
  return { body: JSON.parse(blocks[0]), measure: measure(JSON.stringify(request), blocks, ms) };
}

async function skillRead(fixture, flags, selector = graphName) {
  const file = forwardSlashes(relative(root, fixture.file));
  const args = [file, selector, ...flags];
  const command = `& ${[skillRust, ...args].map(quote).join(" ")}`;
  const started = performance.now();
  const { stdout, stderr } = await execute(skillRust, args, { cwd: root, windowsHide: true, timeout: 30_000, maxBuffer: 8 * 1024 * 1024 });
  const ms = round(performance.now() - started);
  assert(!stderr.trim(), stderr);
  return { body: JSON.parse(stdout), measure: measure(command, [stdout.trimEnd()], ms) };
}

async function read(id, fixture, force) {
  if (id === "skill") return skillRead(fixture, force ? ["--snapshot"] : []);
  if (id === "stock") {
    return invoke(id, { name: "unreal_call_tool", arguments: { tool: "unreal_read_blueprint_summary",
      args: { path: fixture.package, graphName, withPinValues: true } } });
  }
  return invoke("k2", { name: "k2_call", arguments: { op: "read", args: {
    path: fixture.package,
    ...(id === "k2-disk" ? { source: "disk" } : {}),
    ...(force ? { snapshot: true } : {}),
  } } });
}

function coverage(id, body, expected) {
  assert(!body.file, "Inline response is required for this fixture");
  if (id === "skill") {
    if (body.unchanged) return { unchanged: true };
    assert.equal(body.graph, graphName);
    const names = Object.keys(body.nodes).sort();
    assert.deepEqual(names, expected);
    return { returned: names.length, executable: names.length };
  }
  if (id === "stock") {
    assert(Array.isArray(body.nodes), JSON.stringify(body));
    const executable = body.nodes.filter(({ ghost, type }) => !ghost && type !== "EdGraphNode_Comment").length;
    return { returned: body.nodes.length, executable, omitted: body.totalNodes ? body.totalNodes - body.nodes.length : 0 };
  }
  assert.equal(body.source, id === "k2-disk" ? "disk" : "live");
  if (body.kind === "unchanged") return { unchanged: true };
  assert.equal(body.kind, "snapshot", JSON.stringify(body));
  const rows = Object.values(body.nodes).map((parts) => typeof parts[0] === "number"
    ? { type: body.shared[parts[0]][1], ghost: parts[3] } : { type: parts[1], ghost: parts[4] });
  return { returned: rows.length,
    ...(id === "k2-auto" ? { executable: rows.filter(({ type, ghost }) => !ghost && type !== "EdGraphNode_Comment").length } : {}),
    omitted: body.omitted ?? 0 };
}

async function checkFixture(fixture) {
  const { stdout } = await execute(k2Rust, [fixture.file, graphName, "--snapshot", "--no-cache"], {
    encoding: "utf8", windowsHide: true, timeout: 30_000, maxBuffer: 8 * 1024 * 1024,
  });
  const { nodes } = JSON.parse(stdout);
  return Object.keys(nodes).sort();
}

function median(values) {
  const sorted = [...values].sort((a, b) => a - b);
  const middle = Math.floor(sorted.length / 2);
  return sorted.length % 2 ? sorted[middle] : round((sorted[middle - 1] + sorted[middle]) / 2);
}

async function readFocusedPin(fixture, [node, pin, value]) {
  const schema = await invoke("stock", { name: "unreal_list_tools", arguments: { schema: "unreal_read_node_detail" } });
  assert(schema.body.tools.unreal_read_node_detail.parameters);
  const lookup = await read("stock", fixture, false);
  const matches = lookup.body.nodes.filter((row) => row.values?.[pin] === value);
  assert.equal(matches.length, 1, "The saved literal must identify one stock node");
  const requests = {
    stock: () => invoke("stock", { name: "unreal_call_tool", arguments: { tool: "unreal_read_node_detail",
      args: { path: fixture.package, graphName, nodeId: matches[0].id } } }),
    k2: () => invoke("k2", { name: "k2_call", arguments: { op: "read",
      args: { path: fixture.package, match: node, detail: "pins", snapshot: true } } }),
    skill: () => skillRead(fixture, ["--snapshot"], `${graphName}::${node}`),
  };
  const validate = {
    stock: ({ pins }) => {
      assert.equal(pins.find(({ name }) => name === pin)?.defaultValue, value);
      return pins.map(({ name, direction }) => `${direction} ${name}`).sort();
    },
    k2: (body) => {
      assert.equal(body.source, "disk");
      return validate.skill(body);
    },
    skill: ({ nodes }) => {
      assert.deepEqual(Object.keys(nodes), [node]);
      assert.equal(nodes[node][0].find(([name]) => name.endsWith(`.${pin}`))?.[2], value);
      return nodes[node].flatMap((pins, direction) =>
        pins.map(([address]) => `${direction ? "out" : "in"} ${address.slice(address.indexOf(".") + 1)}`)).sort();
    },
  };
  const reads = Object.fromEntries(Object.keys(requests).map((id) => [id, []]));
  let expectedPins;
  for (let iteration = 0; iteration < repeats; iteration++) {
    const ids = Object.keys(requests);
    const offset = iteration % ids.length;
    for (const id of [...ids.slice(offset), ...ids.slice(0, offset)]) {
      const { body, measure } = await requests[id]();
      const pins = validate[id](body);
      expectedPins ??= pins;
      assert.deepEqual(pins, expectedPins, `${id} must return the same pins`);
      reads[id].push({ ...measure, pins: pins.length });
    }
  }
  report.focused = { asset: fixture.package, node, pin, value, pins: expectedPins,
    stockAdditionalSchema: schema.measure, stockNodeLookup: lookup.measure, reads,
    medians: Object.fromEntries(Object.entries(reads).map(([id, rows]) =>
      [id, Object.fromEntries(["input", "output", "tokens", "ms", "pins"].map((key) => [key, median(rows.map((row) => row[key]))]))])),
  };
}

try {
  for (const cache of ["RustUAsset", "K2WorkbenchAsset"]) {
    await assert.rejects(stat(join(root, "Saved", cache, "pins")), { code: "ENOENT" },
      "Use a fresh disposable project or move its existing benchmark cache before running");
  }
  await connect("stock", values.stock, values["stock-port"], "search");
  await connect("k2", values.k2, values["k2-port"], "compact");
  assert.equal(report.preparation.stock.engine, report.preparation.k2.engine);
  report.preparation.skill = { instructions: tokens(await readFile(resolve(values["skill-doc"]), "utf8")) };
  for (const fixture of files) {
    const expected = await checkFixture(fixture);
    const set = { ...fixture, executableNodes: expected.length, reads: Object.fromEntries(variants.map((id) => [id, {}])) };
    report.fixtures.push(set);
    for (const [phase, count] of [["first", 1], ["repeat", repeats], ["snapshot", repeats]]) {
      for (let iteration = 0; iteration < count; iteration++) {
        const offset = (iteration + report.fixtures.length - 1) % variants.length;
        const order = [...variants.slice(offset), ...variants.slice(0, offset)];
        for (const id of order) {
          const result = await read(id, fixture, phase === "snapshot");
          const span = coverage(id, result.body, expected);
          if (phase === "repeat" && id !== "stock") assert.equal(span.unchanged, true);
          else {
            assert(span.returned > 0);
            if (!span.omitted) {
              if (id === "k2-disk") assert(span.returned >= expected.length);
              else assert.equal(span.executable, expected.length, `${id} ${fixture.package}`);
            }
          }
          const rows = set.reads[id][phase] ??= [];
          rows.push({ ...result.measure, ...span });
          if (iteration === 0) console.log({ asset: fixture.package, phase, id, ...rows[0] });
        }
      }
    }
    for (const reads of Object.values(set.reads)) {
      reads.medians = Object.fromEntries(["first", "repeat", "snapshot"].map((phase) =>
        [phase, Object.fromEntries(["input", "output", "tokens", "ms"].map((field) =>
          [field, median(reads[phase].map((r) => r[field]))]))]));
    }
    const disk = set.reads["k2-disk"].first[0];
    if (!disk.omitted) assert.equal(disk.returned, set.reads.stock.first[0].returned, fixture.package);
    assert.equal(await digest(fixture.file), fixture.sha256, "The benchmark must leave saved packages unchanged");
  }
  if (focus[0]) {
    await readFocusedPin(files[0], focus);
    assert.equal(await digest(files[0].file), files[0].sha256);
  }
} catch (error) {
  report.error = error.message;
  throw error;
} finally {
  await Promise.allSettled([...clients.values()].map((client) => client.close()));
  await writeFile(output, JSON.stringify(report, null, 2) + "\n");
}
