import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { access, readFile, writeFile } from "node:fs/promises";
import { randomUUID } from "node:crypto";
import { dirname, join, resolve } from "node:path";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

const [projectArg, port, packageArg, reportArg] = process.argv.slice(2);
assert(projectArg && Number(port) > 1024 && packageArg && reportArg,
  "Usage: smoke-local-placement.mjs <fixture.uproject> <port> <packaged K2Workbench> <report.json>");
const project = resolve(projectArg);
const root = dirname(project);
await access(join(root, ".k2-workbench-benchmark"));
const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(port) });
assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());
const asset = `/Game/K2LocalPlacement_${randomUUID().slice(0, 8)}/BP_Layout`;
const client = new Client({ name: "k2-local-placement-smoke", version: "1" });
const transport = new StdioClientTransport({
  command: process.execPath, args: [join(resolve(packageArg), "mcp-server/dist/index.js")], stderr: "inherit",
  env: { ...process.env, K2_PROJECT: project, UNREAL_MCP_BRIDGE_PORT: port, UNREAL_MCP_PROFILE: "compact" },
});
const report = { project, asset, stages: {} };
const print = "/Script/Engine.KismetSystemLibrary:PrintString";
const callNode = (id) => ["call", id, print];
const label = (id) => ["=", `${id}.InString`, id];
const find = (graph, tag) => graph.nodes.find((node) => node.pins.some((pin) => pin.name === "InString" && pin.default_value === tag));
const xy = (node) => [node.x, node.y];

async function call(op, args) {
  const reply = await client.callTool({ name: "k2_call", arguments: { op, args } }, undefined, { timeout: 45_000 });
  const message = reply.content.map((part) => part.text ?? "").join("\n");
  assert(!reply.isError, message);
  return JSON.parse(message);
}

async function patch(graph, ops) {
  const result = await bridge.send("k2_apply_blueprint_patch", {
    path: asset, save: true, verifySaved: true, focusSavedPins: false, patch: JSON.stringify([[graph, ops]]),
  });
  assert(result.success, JSON.stringify(result));
  const verification = spawnSync(join(resolve(packageArg), "Tools/uasset.exe"), ["verify-saved"], {
    input: JSON.stringify(result.saved_graphs), encoding: "utf8", windowsHide: true, timeout: 15_000,
  });
  assert.equal(verification.status, 0, verification.stderr || verification.error?.message);
  const layout = result.saved_graphs.flatMap((item) => item.graphs).find((item) => item.path.endsWith(graph));
  assert(layout, JSON.stringify(result));
  return layout;
}

function chain(graph) {
  const [a, b, c, island] = ["A", "B", "C", "Q"].map((tag) => find(graph, tag));
  for (const node of [a, b, c, island]) assert(node);
  return { a, b, c, island };
}

function hasExecLink(from, to) {
  const input = to.pins.find((pin) => pin.name === "execute");
  return from.pins.some((pin) => pin.category === "exec" && pin.links.some((link) => link.pin === input.id));
}

function record(graph) {
  return Object.fromEntries(graph.nodes.map((node) => [node.pins.find((pin) => pin.name === "InString")?.default_value ?? node.name, xy(node)]));
}

async function moveAndSave(graph, moves) {
  await bridge.send("k2_layout_selection", { path: asset, graph, moves: moves.map(([node, x, y]) => ({
    id: node.id.replaceAll("-", "").toLowerCase(), beforeX: node.x, beforeY: node.y, x, y,
  })) });
  await call("save", { path: asset });
}

try {
  await client.connect(transport);
  await call("bp", { packagePath: asset, parentClass: "/Script/Engine.Actor" });
  const graph = "ArrangeMe";
  const initial = await patch(graph, [
    ["fn"], ...["C", "B", "Q", "A"].map(callNode), ...["C", "B", "Q", "A"].map(label),
    ["+", "B.then", "C.execute"], ["+", "A.then", "B.execute"], ["+", "entry.then", "A.execute"],
  ]);
  report.stages.fresh = record(initial);
  const { a, b, c, island } = chain(initial);
  assert(a.x < b.x && b.x < c.x && a.y === b.y && b.y === c.y && island.y > a.y);
  const insert = [callNode("I"), label("I"), ["insert", `${a.name}.then`, `${b.name}.execute`, "I.execute", "I.then"]];

  const tight = await patch(graph, insert);
  report.stages.tight = record(tight);
  const t = chain(tight);
  const i = find(tight, "I");
  assert(i && a.x < i.x && i.x < t.b.x && i.y === a.y);
  assert(t.b.x > b.x);
  const forward = t.b.x - b.x;
  assert.deepEqual(xy(t.c), [c.x + forward, c.y]);
  assert.deepEqual(xy(t.island), xy(island));
  assert.deepEqual(xy(t.a), xy(a));
  assert(hasExecLink(t.a, i) && hasExecLink(i, t.b));
  const closed = await patch(graph, [["delete", i.name, "reconnect"]]);
  report.stages.closed = record(closed);
  const r = chain(closed);
  assert.equal(find(closed, "I"), undefined);
  assert(hasExecLink(r.a, r.b) && hasExecLink(r.b, r.c));
  assert.deepEqual(report.stages.closed, report.stages.fresh);

  const slack = forward + 96;
  await moveAndSave(graph, [[r.b, b.x + slack, b.y], [r.c, c.x + slack, c.y]]);
  const roomy = await patch(graph, insert);
  report.stages.roomy = record(roomy);
  const w = chain(roomy);
  const wInserted = find(roomy, "I");
  assert.deepEqual(xy(w.b), [b.x + slack, b.y]);
  assert.deepEqual(xy(w.c), [c.x + slack, c.y]);
  assert.deepEqual(xy(w.island), xy(island));
  assert(a.x < wInserted.x && wInserted.x < w.b.x);

  const wideClosed = await patch(graph, [["delete", wInserted.name, "reconnect"]]);
  const o = chain(wideClosed);
  await moveAndSave(graph, [[o.island, wInserted.x, wInserted.y]]);
  const blocked = await patch(graph, insert);
  report.stages.blocked = record(blocked);
  const d = chain(blocked);
  const inserted = find(blocked, "I");
  assert.deepEqual(xy(d.island), xy(wInserted));
  assert(inserted.y - d.island.y >= island.y - a.y - 48 || Math.abs(inserted.x - d.island.x) >= b.x - a.x - 48);
  assert(hasExecLink(d.a, inserted) && hasExecLink(inserted, d.b));
  const legacy = await call("rmnode", { path: asset, graphName: graph, nodeId: inserted.id.replaceAll("-", "") });
  assert(legacy.removed);
  const afterLegacy = (await bridge.send("k2_blueprint_snapshot", { asset, graphs: [graph], mode: "layout" })).graphs[0].positions;
  assert(!afterLegacy.some((node) => node.id.toLowerCase() === inserted.id.replaceAll("-", "").toLowerCase()));
  const saved = join(root, "Content", asset.slice("/Game/".length) + ".uasset");
  await call("save", { path: asset });
  assert((await readFile(saved)).length > 0);

  const branches = await patch("Branches", [
    ["fn"], ...["A", "T", "F"].map(callNode), ...["A", "T", "F"].map(label), ["branch", "gate"],
    ["+", "entry.then", "A.execute"], ["+", "A.then", "gate.execute"],
    ["+", "gate.then", "T.execute"], ["+", "gate.else", "F.execute"],
  ]);
  const upstream = find(branches, "A");
  const gate = branches.nodes.find((node) => node.class.endsWith("K2Node_IfThenElse"));
  const branched = await patch("Branches", [callNode("I"), label("I"),
    ["insert", `${upstream.name}.then`, `${gate.name}.execute`, "I.execute", "I.then"]]);
  const movedGate = branched.nodes.find((node) => node.id === gate.id);
  const branchShift = movedGate.x - gate.x;
  assert(branchShift > 0);
  for (const tag of ["T", "F"]) {
    const from = find(branches, tag);
    assert.deepEqual(xy(find(branched, tag)), [from.x + branchShift, from.y]);
  }
  assert.deepEqual(xy(find(branched, "A")), xy(upstream));
  report.stages.branches = { shifted: branchShift, before: record(branches), after: record(branched) };

  if (process.env.K2_FIXTURE_PATCH_ONLY !== "1") {
    const unbranched = await patch("Branches", [["delete", movedGate.name, "disconnect"]]);
    const leftShift = find(branched, "T").x - find(unbranched, "T").x;
    assert(leftShift > 0);
    for (const tag of ["T", "F"]) {
      const before = find(branched, tag);
      const after = find(unbranched, tag);
      assert.deepEqual(xy(after), [before.x - leftShift, before.y]);
      assert(!after.pins.find((pin) => pin.name === "execute").links.length);
    }
    assert.deepEqual(xy(find(unbranched, "A")), xy(upstream));
    report.stages.branchDeletion = { shifted: leftShift, after: record(unbranched) };

    const seed = await patch("BuildMe", [["fn"]]);
    const entryId = seed.nodes[0].id.replaceAll("-", "");
    const built = await call("build", {
      path: asset, g: "BuildMe", report: "full",
      n: ["C", "B", "A"].map((tag) => [tag, "call", "PrintString", "KismetSystemLibrary"]),
      w: [["B.then", "C.execute"], ["A.then", "B.execute"], [`${entryId}.then`, "A.execute"]],
    });
    assert(built.layout?.nodesMoved > 0, JSON.stringify(built));
    const layout = (await bridge.send("k2_blueprint_snapshot", { asset, graphs: ["BuildMe"], mode: "layout" })).graphs[0].positions;
    const [first, middle, last] = ["A", "B", "C"].map((tag) => layout.find((node) => node.id === (built.nodes[tag].id ?? built.nodes[tag])));
    assert(first && middle && last, JSON.stringify({ built, layout }));
    assert(first.x < middle.x && middle.x < last.x && first.y === middle.y && middle.y === last.y);
    report.stages.build = { first: xy(first), middle: xy(middle), last: xy(last) };
  }
  report.ok = true;
} catch (error) {
  report.error = String(error);
  throw error;
} finally {
  await writeFile(resolve(reportArg), JSON.stringify(report, null, 2));
  await client.close();
}
