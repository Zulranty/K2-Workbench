import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { randomUUID } from "node:crypto";
import { access, readFile, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

const [projectArg, port, pluginArg, reportArg, phase = "create"] = process.argv.slice(2);
assert(projectArg && Number(port) > 1024 && pluginArg && reportArg && ["create", "reopen"].includes(phase),
  "Usage: smoke-local-types.mjs <fixture.uproject> <port> <packaged K2Workbench> <report.json> [create|reopen]");
const project = resolve(projectArg);
const plugin = resolve(pluginArg);
const root = dirname(project);
await access(join(root, ".k2-workbench-benchmark"));
const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(port) });
assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());
const report = phase === "create"
  ? { project, directory: `/Game/K2LocalTypes_${randomUUID().slice(0, 8)}`, checks: {} }
  : JSON.parse(await readFile(reportArg, "utf8"));
assert.equal(report.project, project);
const directory = report.directory;
const asset = `${directory}/BP_LocalTypes`;
const file = join(root, "Content", asset.slice("/Game/".length) + ".uasset");
const client = new Client({ name: "k2-local-types-smoke", version: "1" });
const transport = new StdioClientTransport({
  command: process.execPath, args: [join(plugin, "mcp-server/dist/index.js")], stderr: "inherit",
  env: { ...process.env, K2_PROJECT: project, UNREAL_MCP_BRIDGE_PORT: port, UNREAL_MCP_PROFILE: "compact" },
});

const child = `${directory}/BP_Child`;
const childClass = `${child}.BP_Child_C`;
const customEnum = `${directory}/E_LocalTypes`;
const enumObject = `${customEnum}.E_LocalTypes`;
const customStruct = `${directory}/S_LocalTypes`;
const structObject = `${customStruct}.S_LocalTypes`;
const bpi = "/Game/K2LocalTypeFixtures/BPI_LocalTypes";
const bpiClass = `${bpi}.BPI_LocalTypes_C`;
const pawn = "/Script/Engine.Pawn";

const cases = [
  { name: "IntSet", spec: "int<set>", category: "int", container: 2 },
  { name: "ActorSet", spec: `actor:${child}<set>`, category: "object", container: 2, object: childClass },
  { name: "NameToInt", spec: "map<name, int64>", category: "name", container: 3, value: ["int64", "None"] },
  { name: "SoftClassMap", spec: `map<name, softclass:${child}>`, category: "name", container: 3, value: ["softclass", childClass] },
  { name: "CustomMap", spec: `map<enum:${customEnum}, struct:${customStruct}>`, category: "byte", object: enumObject,
    container: 3, value: ["struct", structObject] },
  { name: "SoftObject", spec: `softobject:${child}.BP_Child`, category: "softobject", object: childClass },
  { name: "SoftClass", spec: `softclass:${childClass}`, category: "softclass", object: childClass },
  { name: "Interface", spec: `interface:${bpi}`, category: "interface", object: bpiClass },
  { name: "InterfaceArray", spec: `interface:${bpi}[]`, category: "interface", object: bpiClass, container: 1 },
  { name: "NativeActor", spec: "actor:APawn", category: "object", object: pawn },
  { name: "NativeClass", spec: "class:/Script/Engine.Pawn", category: "class", object: pawn },
  { name: "CustomActor", spec: `actor:${child}`, category: "object", object: childClass },
  { name: "CustomClass", spec: `class:${child}.BP_Child`, category: "class", object: childClass },
  { name: "NativeEnum", spec: "enum:ECollisionChannel", category: "byte", object: "/Script/Engine.ECollisionChannel" },
  { name: "CustomEnum", spec: "enum:E_LocalTypes", category: "byte", object: enumObject },
  { name: "NativeStruct", spec: "vector", category: "struct", object: "/Script/CoreUObject.Vector" },
  { name: "CustomStruct", spec: `struct:${structObject}`, category: "struct", object: structObject },
  { name: "Objects", spec: `object:${child}[]`, category: "object", object: childClass, container: 1 },
];

function verify(receipt, mismatch) {
  const result = spawnSync(join(plugin, "Tools/uasset.exe"), ["verify-saved"], {
    input: JSON.stringify(receipt), encoding: "utf8", windowsHide: true, timeout: 15_000,
  });
  assert.ifError(result.error);
  if (mismatch) {
    assert.notEqual(result.status, 0);
    assert.match(result.stderr, mismatch);
  } else {
    assert.equal(result.status, 0, result.stderr);
  }
}

async function patch(rows) {
  const result = await bridge.send("k2_apply_blueprint_patch", {
    path: asset, save: true, verifySaved: true, patch: JSON.stringify(rows),
  });
  assert(result.success && result.assets.every((entry) => entry.success && entry.saved), JSON.stringify(result));
  verify(result.saved_graphs);
  return result.saved_graphs;
}

async function checkMcp(op, args) {
  const reply = await client.callTool({ name: "k2_call", arguments: { op, args } }, undefined, { timeout: 45_000 });
  const message = reply.content.map((part) => part.text ?? "").join("\n");
  assert(!reply.isError, message);
  return JSON.parse(message);
}

function build(typed) {
  const ops = [["fn"]];
  for (const [index, { name, spec }] of cases.entries()) {
    ops.push(["local", name, typed ? spec : "int"], ["get-local", `g${index}`, name], ["set-local", `s${index}`, name],
      ["+", `g${index}.${name}`, `s${index}.${name}`],
      ["+", index === 0 ? "entry.then" : `s${index - 1}.then`, `s${index}.execute`]);
  }
  return ops;
}

function graph(receipt, name) {
  const match = receipt[0].graphs.find((item) => item.path.split(/[:.]/).at(-1) === name);
  assert(match, name);
  return match;
}

function entry(graph) {
  const node = graph.nodes.find((item) => item.class.endsWith("K2Node_FunctionEntry"));
  assert(node);
  return node;
}

function assertTypes(fact, expected) {
  assert.equal(fact.category, expected.category, expected.name);
  assert.equal(fact.type_object, expected.object ?? "None", expected.name);
  assert.equal(fact.container, expected.container ?? 0, expected.name);
  assert.deepEqual(fact.map_value, expected.value
    ? { category: expected.value[0], subcategory: "None", type_object: expected.value[1] }
    : undefined, expected.name);
}

function examine(graph, scope, typed, before) {
  const declarations = entry(graph).local_variables;
  assert.equal(declarations.length, cases.length);
  let upstream = entry(graph);
  return Object.fromEntries(cases.map((test) => {
    const expected = typed ? test : { name: test.name, category: "int" };
    const declaration = declarations.find((local) => local.name === test.name);
    assert(declaration, test.name);
    const { id } = declaration;
    assert.match(id, /^[a-f0-9]{32}$/i);
    if (before) assert.equal(id, before[test.name].id, test.name);
    assertTypes(declaration, expected);
    const uses = graph.nodes.filter((node) => node.members.VariableReference?.local_id === id);
    assert.equal(uses.length, 2, test.name);
    for (const node of uses) {
      assert.equal(node.members.VariableReference.name, test.name);
      assert.equal(node.members.VariableReference.scope, scope);
    }
    const get = uses.find((item) => item.class.endsWith("K2Node_VariableGet"));
    const set = uses.find((item) => item.class.endsWith("K2Node_VariableSet"));
    assert(get && set, test.name);
    const out = get.pins.find((pin) => pin.name === test.name && pin.direction === 1);
    const input = set.pins.find((pin) => pin.name === test.name && pin.direction === 0);
    assert(out && input, test.name);
    assertTypes(out, expected);
    assertTypes(input, expected);
    assert(out.links.some((link) => link.pin === input.id), test.name);
    const exec = set.pins.find((pin) => pin.name === "execute");
    assert(upstream.pins.find((pin) => pin.name === "then").links.some((link) => link.pin === exec.id), test.name);
    upstream = set;
    return [test.name, { id, category: declaration.category, type: declaration.type_object, container: declaration.container,
      ...(declaration.map_value ? { value: declaration.map_value } : {}) }];
  }));
}

try {
  await client.connect(transport);
  if (phase === "create") {
    await bridge.send("create_blueprint", { packagePath: `${directory}/BP_Parent`, parentClass: "/Script/Engine.Actor" });
    await bridge.send("create_blueprint", { packagePath: child, parentClass: `${directory}/BP_Parent` });
    await bridge.send("create_enum", { packagePath: customEnum, entries: ["First", "Second"] });
    await bridge.send("create_struct", { packagePath: customStruct, fields: [{ name: "Amount", type: "int" }] });
    for (const path of [customEnum, customStruct]) {
      const saved = await bridge.send("save_asset", { path });
      assert(saved.saved, JSON.stringify(saved));
      await access(join(root, "Content", path.slice("/Game/".length) + ".uasset"));
    }
    const memberAsset = `${directory}/BP_MemberParity`;
    await bridge.send("create_blueprint", { packagePath: memberAsset, parentClass: "Actor" });
    const member = { path: memberAsset, variableName: "Value" };
    await bridge.send("add_variable", { ...member, type: `struct:${customStruct}` });
    const changed = await bridge.send("set_variable_type", { ...member, type: `map<name,softclass:${child}>` });
    assert(changed.changed, JSON.stringify(changed));
    const current = (await bridge.send("list_variables", { path: memberAsset })).variables.find(({ name }) => name === "Value");
    assert.equal(current.container, "map");
    report.checks.memberVariableGrammar = true;
    await checkMcp("bp", { packagePath: asset, parentClass: "Actor" });
    const initial = await patch([["Declared", build(true)], ["Retyped", build(false)]]);
    report.checks.created = examine(graph(initial, "Declared"), "Declared", true);
    const scalars = examine(graph(initial, "Retyped"), "Retyped", false);
    const retype = cases.map(({ name, spec }) => ["type-local", name, spec]);
    const migrated = await patch([["Retyped", retype]]);
    report.checks.retyped = examine(graph(migrated, "Retyped"), "Retyped", true, scalars);

    const saved = await readFile(file);
    const invalid = [
      ["bool<set>", /Set element has no Blueprint hash/i], ["map<bool,int>", /Map key has no Blueprint hash/i],
      ["map<name,int[]>", /non-container types/i], ["interface:Actor", /Expected an interface/i],
      ["actor:Material", /Expected Actor/i], ["struct:/Game/DoesNotExist", /struct_not_found/i],
    ];
    for (const [type, message] of invalid) {
      await assert.rejects(() => bridge.send("k2_apply_blueprint_patch", {
        path: asset, save: true, verifySaved: true, patch: JSON.stringify([["Declared", [["local", "Invalid", type]]]]),
      }), message);
      assert.deepEqual(await readFile(file), saved);
    }
    report.checks.rejectedWithoutWrite = invalid.map(([type]) => type);

    const mcp = await checkMcp("patch", { path: asset, save: true,
      patch: [["Retyped", [["type-local", "SoftClass", `softclass:${child}`]]]] });
    assert.deepEqual(mcp, { success: true, saved: true, verified: true });
    report.checks.mcp = mcp;
    const receipt = await patch(["Declared", "Retyped"].map((name) => [name, [["default-local", "IntSet", ""]]]));
    const tampered = structuredClone(receipt);
    const local = entry(graph(tampered, "Retyped")).local_variables.find(({ name }) => name === "CustomMap");
    local.map_value.type_object = "/Script/CoreUObject.Vector";
    verify(tampered, /CustomMap: local type differs/i);
    report.checks.mapVerifierRejectsWrongValue = true;
    report.receipt = receipt;
  } else {
    verify(report.receipt);
    const receipt = await patch(["Declared", "Retyped"].map((name) => [name, [["default-local", "IntSet", ""]]]));
    assert.deepEqual(examine(graph(receipt, "Declared"), "Declared", true), report.checks.created);
    assert.deepEqual(examine(graph(receipt, "Retyped"), "Retyped", true), report.checks.retyped);
    report.checks.reopened = true;
    report.receipt = receipt;
  }
  await writeFile(reportArg, JSON.stringify(report, null, 2) + "\n");
} finally {
  await client.close();
}
