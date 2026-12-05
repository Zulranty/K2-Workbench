import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { randomUUID } from "node:crypto";
import { access, readFile, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

const [projectArg, port, packageArg, reportArg, phase = "create"] = process.argv.slice(2);
assert(projectArg && Number(port) > 1024 && packageArg && reportArg && ["create", "reopen"].includes(phase),
  "Usage: smoke-local-variables.mjs <fixture.uproject> <port> <packaged K2Workbench> <report.json> [create|reopen]");
const project = resolve(projectArg);
const workbench = resolve(packageArg);
await access(join(dirname(project), ".k2-workbench-benchmark"));
const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(port) });
assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());
const report = phase === "create"
  ? { project, asset: `/Game/K2Locals_${randomUUID().slice(0, 8)}/BP_Locals`, checks: {} }
  : JSON.parse(await readFile(reportArg, "utf8"));
assert.equal(report.project, project);
const file = join(dirname(project), "Content", report.asset.slice("/Game/".length) + ".uasset");
const client = new Client({ name: "k2-local-variable-smoke", version: "1" });
const transport = new StdioClientTransport({
  command: process.execPath, args: [join(workbench, "mcp-server/dist/index.js")], stderr: "inherit",
  env: { ...process.env, K2_PROJECT: project, UNREAL_MCP_BRIDGE_PORT: port, UNREAL_MCP_PROFILE: "compact" },
});

async function call(op, args) {
  const reply = await client.callTool({ name: "k2_call", arguments: { op, args } }, undefined, { timeout: 45_000 });
  const message = reply.content.map((part) => part.text ?? "").join("\n");
  assert(!reply.isError, message);
  return JSON.parse(message);
}

function verify(receipt, mismatch) {
  const result = spawnSync(join(workbench, "Tools/uasset.exe"), ["verify-saved"], {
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
    path: report.asset, save: true, verifySaved: true, patch: JSON.stringify(rows),
  });
  assert(result.success, JSON.stringify(result));
  assert(result.assets.every((asset) => asset.success && asset.saved), JSON.stringify(result));
  verify(result.saved_graphs);
  return result.saved_graphs;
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

function local(graph, name, category, initial) {
  const item = entry(graph).local_variables.find((variable) => variable.name === name);
  assert(item, name);
  assert.equal(item.category, category);
  assert.equal(item.default_value, initial);
  assert.match(item.id, /^[A-Fa-f0-9]{32}$/);
  return item;
}

function references(graph, variable, scope) {
  const nodes = graph.nodes.filter((node) => node.members.VariableReference);
  assert.equal(nodes.length, 2);
  for (const { members: { VariableReference: reference } } of nodes) {
    assert.equal(reference.name, variable.name);
    assert.equal(reference.scope, scope);
    assert.equal(reference.local_id, variable.id);
  }
  const get = nodes.find((node) => node.class.endsWith("K2Node_VariableGet"));
  const set = nodes.find((node) => node.class.endsWith("K2Node_VariableSet"));
  assert(get && set);
  const output = get.pins.find((pin) => pin.name === variable.name && pin.direction === 1);
  const input = set.pins.find((pin) => pin.name === variable.name && pin.direction === 0);
  assert(output && input);
  for (const pin of [output, input]) {
    assert.equal(pin.category, variable.category);
    assert.equal(pin.subcategory, variable.subcategory);
    assert.equal(pin.container, variable.container);
  }
  assert(output.links.some((link) => link.pin === input.id));
  const exec = set.pins.find((pin) => pin.name === "execute");
  assert(entry(graph).pins.some((pin) => pin.links.some((link) => link.pin === exec.id)));
}

function declare(type, initial) {
  return [
    ["fn"], ["local", "Counter", type, initial], ["get-local", "read", "Counter"], ["set-local", "write", "Counter"],
    ["+", "entry.then", "write.execute"], ["+", "read.Counter", "write.Counter"],
  ];
}

async function rejected(rows, error) {
  const before = await readFile(file);
  await assert.rejects(() => bridge.send("k2_apply_blueprint_patch", {
    path: report.asset, save: true, verifySaved: true, patch: JSON.stringify(rows),
  }), error);
  assert.deepEqual(await readFile(file), before);
}

try {
  await client.connect(transport);
  if (phase === "create") {
    await call("bp", { packagePath: report.asset, parentClass: "/Script/Engine.Actor" });
    const first = await patch([["Choose", declare("int", "7")], ["Retain", declare("int", "11")],
      ["RoundTrip", declare("int", "13")]]);
    const created = local(graph(first, "Choose"), "Counter", "int", "7");
    const independent = local(graph(first, "Retain"), "Counter", "int", "11");
    references(graph(first, "Choose"), created, "Choose");
    references(graph(first, "Retain"), independent, "Retain");
    assert.notEqual(created.id, independent.id);
    report.checks.created = created;

    const rename = [["rename-local", "Counter", "Total"]];
    const renamed = graph(await patch([["Choose", rename], ["RoundTrip", rename]]), "Choose");
    const total = local(renamed, "Total", "int", "7");
    assert.equal(total.id, created.id);
    references(renamed, total, "Choose");
    report.checks.renamed = total;

    const retype = [["type-local", "Total", "int64", "42"]];
    const typed = await patch([["Choose", retype], ["RoundTrip", retype]]);
    const retyped = graph(typed, "Choose");
    const wide = local(retyped, "Total", "int64", "42");
    assert.equal(wide.id, created.id);
    references(retyped, wide, "Choose");
    report.checks.retyped = wide;
    report.checks.roundTrip = local(graph(typed, "RoundTrip"), "Total", "int64", "42");
    assert.equal(report.checks.roundTrip.id, local(graph(first, "RoundTrip"), "Counter", "int", "13").id);
    references(graph(typed, "RoundTrip"), report.checks.roundTrip, "RoundTrip");

    await rejected([["Choose", [["local", "Total", "int"]]]], /(?:already|name)/i);
    await rejected([["Choose", [["local", "Other", "int"], ["get-local", "other", "Other"],
      ["local", "Target", "int"], ["set-local", "target", "Target"], ["+", "other.Other", "target.Target"],
      ["type-local", "Other", "string"]]]], /incompatible link/i);
    await rejected([["Choose", [["default-local", "Total", "invalid integer"]]]], /invalid local default/i);
    await rejected([["Choose", [["remove-local", "Total"]]]], /disconnect/i);
    await rejected([["EventGraph", [["local", "Invalid", "int"]]]], /function graph/i);
    report.checks.rejectedWithoutWrite = ["duplicate", "incompatible link", "invalid default", "referenced deletion", "non-function"];

    const mcp = await call("patch", { path: report.asset, save: true,
      patch: [["Retain", [["default-local", "Counter", "29"], ["local", "Flags", "bool[]"]]]] });
    assert.deepEqual(mcp, { success: true, saved: true, verified: true });

    const final = await patch([["Choose", [["remove-local", "Total", "disconnect"]]],
      ["Retain", [["default-local", "Counter", "29"]]], ["RoundTrip", [["default-local", "Total", "42"]]]]);
    const removed = graph(final, "Choose");
    assert.deepEqual(entry(removed).local_variables, []);
    assert(!removed.nodes.some((node) => node.members.VariableReference));
    const preserved = graph(final, "Retain");
    const retained = local(preserved, "Counter", "int", "29");
    assert.equal(local(preserved, "Flags", "bool", "").container, 1);
    assert.equal(retained.id, independent.id);
    references(preserved, retained, "Retain");
    report.checks.removed = true;
    report.checks.compactMcp = mcp;
    report.checks.retained = retained;

    const wrongDefault = structuredClone(final);
    entry(graph(wrongDefault, "Retain")).local_variables[0].default_value = "99";
    verify(wrongDefault, /local default differs/);
    const wrongBinding = structuredClone(final);
    graph(wrongBinding, "Retain").nodes.find((node) => node.members.VariableReference).members.VariableReference.scope = "Choose";
    verify(wrongBinding, /VariableReference differs/);
    report.checks.verifierRejects = ["wrong default", "wrong scope"];
    report.receipt = final;
  } else {
    verify(report.receipt);
    const probe = (name) => [["get-local", "probe", name], ["delete", "probe", "disconnect"]];
    const reopened = await patch([["Choose", [["local", "Total", "int"], ["remove-local", "Total"]]],
      ["Retain", probe("Counter")], ["RoundTrip", probe("Total")]]);
    const restored = graph(reopened, "Retain");
    assert.deepEqual(local(restored, "Counter", "int", "29"), report.checks.retained);
    assert.equal(local(restored, "Flags", "bool", "").container, 1);
    references(restored, report.checks.retained, "Retain");
    const roundTrip = graph(reopened, "RoundTrip");
    assert.deepEqual(local(roundTrip, "Total", "int64", "42"), report.checks.roundTrip);
    references(roundTrip, report.checks.roundTrip, "RoundTrip");
    assert.deepEqual(entry(graph(reopened, "Choose")).local_variables, []);
    report.checks.reopened = true;
    report.receipt = reopened;
  }
  await writeFile(reportArg, JSON.stringify(report, null, 2) + "\n");
} finally {
  await client.close();
}
