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

  const automatic = await patch("Automatic", [
    ["fn"], ["local", "Message", "string", "seed"], ...["A", "B", "Q"].map(callNode), ...["A", "B", "Q"].map(label),
    ["+", "entry.then", "A.execute"], ["+", "A.then", "B.execute"],
  ]);
  const [before, after, detached] = ["A", "B", "Q"].map((tag) => find(automatic, tag));
  const spliced = await patch("Automatic", [
    ["get-local", "read", "Message"], ["set-local", "write", "Message"], callNode("I"), label("I"),
    ["+", "read.Message", "write.Message"], ["+", "I.then", `${after.name}.execute`],
    ["+", "write.then", "I.execute"], ["+", `${before.name}.then`, "write.execute"],
  ]);
  report.stages.automatic = { before: record(automatic), after: record(spliced) };
  const updatedAfter = find(spliced, "B");
  const middleNode = find(spliced, "I");
  const read = spliced.nodes.find((node) => node.class.endsWith("K2Node_VariableGet"));
  const write = spliced.nodes.find((node) => node.class.endsWith("K2Node_VariableSet"));
  assert(read && write && middleNode && updatedAfter);
  assert(before.x < write.x && write.x < middleNode.x && middleNode.x < updatedAfter.x);
  assert.equal(write.y, before.y);
  assert.equal(middleNode.y, before.y);
  assert(updatedAfter.x > after.x);
  assert(hasExecLink(find(spliced, "A"), write) && hasExecLink(write, middleNode) && hasExecLink(middleNode, updatedAfter));
  const valueInput = write.pins.find((pin) => pin.name === "Message");
  assert(valueInput && read.pins.some((pin) => pin.links.some((link) => link.pin === valueInput.id)));
  assert(read.x < write.x && write.x - read.x < 480 && Math.abs(read.y - write.y) < 360);
  assert.deepEqual(xy(find(spliced, "Q")), xy(detached));

  const assetFile = join(root, "Content", asset.slice("/Game/".length) + ".uasset");
  const beforeRejected = await readFile(assetFile);
  await assert.rejects(() => bridge.send("k2_apply_blueprint_patch", {
    path: asset, save: true, patch: JSON.stringify([["Automatic", [callNode("Incomplete"),
      ["+", `${before.name}.then`, "Incomplete.execute"]]]]),
  }), /Cannot connect/i);
  assert.deepEqual(await readFile(assetFile), beforeRejected);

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

  const aiGraph = "AiLayout";
  const aiSeed = await patch(aiGraph, [
    ["fn"], ["local", "Message", "string", "text"], ["get-local", "read", "Message"], ["branch", "gate"],
    ...["A", "T", "F"].map(callNode), ...["A", "T"].map(label),
    ["+", "entry.then", "A.execute"], ["+", "A.then", "gate.execute"],
    ["+", "gate.then", "T.execute"], ["+", "gate.else", "F.execute"], ["+", "read.Message", "F.InString"],
  ]);
  const geometry = async (nodes) => (await call("snapshot", { asset, graphs: [aiGraph], mode: "geometry", ...(nodes && { nodes }) })).graphs[0];
  const aiBefore = await geometry();
  const aiEntry = aiBefore.positions.find((node) => node.type === "K2Node_FunctionEntry");
  const aiGate = aiBefore.positions.find((node) => node.type === "K2Node_IfThenElse");
  const aiGet = aiBefore.positions.find((node) => node.type === "K2Node_VariableGet");
  assert(aiEntry && aiGate && aiGet && aiBefore.edges.length === 5);
  const aiFalse = aiBefore.edges.find(([id, , , inPin]) => id === aiGet.id && inPin)?.[2];
  const aiFirst = find(aiSeed, "A").id;
  const aiTrue = find(aiSeed, "T").id;
  const focus = await geometry([aiGate.id]);
  assert(focus.positions.some((node) => node.id === aiGate.id && !node.boundary));
  assert(focus.positions.some((node) => node.id === aiFalse && node.boundary));
  assert(!focus.positions.some((node) => node.id === aiGet.id));
  assert.equal(focus.revision, aiBefore.revision);
  assert(aiGate.width > 0 && aiGate.pins.some((pin) => pin[1] === "execute" && pin[3] === "exec" && pin[5] > 0));

  const plan = {
    base: aiBefore.revision,
    rows: [{ nodes: [aiFirst, aiGate.id, aiTrue], origin: [840, 240], label: "Main" }, { nodes: [aiFalse], below: aiGate.id, label: "Fallback" }],
    near: [{ node: aiGet.id, target: aiFalse, pin: "InString" }], fixed: [aiEntry.id],
  };
  const request = { asset, graph: aiGraph, plan };
  const planned = await call("layout", request);
  assert(planned.receipt && planned.moves.length === 5 && planned.groups.length === 2);
  assert.equal(planned.wireCheck.skippedWires, 0);
  assert.equal(typeof planned.wireCheck.added, "number");
  const reportBefore = await call("layout", { asset, graph: aiGraph, checkWires: true });
  assert.equal(reportBefore.wireCheck.skippedWires, 0);
  assert.equal((await geometry()).revision, aiBefore.revision);
  const result = await call("layout", { ...request, preview: false, receipt: planned.receipt });
  assert.equal(result.moved, planned.moves.length);
  const aiAfter = await geometry();
  assert.deepEqual(aiAfter.edges, aiBefore.edges);
  assert.deepEqual(xy(aiAfter.positions.find((node) => node.id === aiEntry.id)), xy(aiEntry));
  const byId = new Map(aiAfter.positions.map((node) => [node.id.toLowerCase(), node]));
  for (const [id, , , x, y] of planned.moves) assert.deepEqual(xy(byId.get(id)), [x, y]);
  for (const [from, outPin, to, inPin] of aiAfter.edges) {
    if (![aiFirst.replaceAll("-", "").toLowerCase(), aiGate.id.toLowerCase()].includes(from.toLowerCase())
      || ![aiGate.id.toLowerCase(), aiTrue.replaceAll("-", "").toLowerCase()].includes(to.toLowerCase())) continue;
    const source = byId.get(from.toLowerCase()), target = byId.get(to.toLowerCase());
    assert.equal(source.y + source.pins.find((pin) => pin[0] === outPin)[5], target.y + target.pins.find((pin) => pin[0] === inPin)[5]);
  }
  await assert.rejects(() => call("layout", { ...request, preview: false, receipt: planned.receipt }), /stale/i);
  await assert.rejects(() => bridge.send("k2_layout_selection", {
    path: asset, graph: aiGraph, revision: aiBefore.revision, moves: [],
  }), /graph changed/i);
  const savedLayout = await call("save", { path: asset });
  assert(savedLayout.saved && savedLayout.verified);
  report.stages.aiLayout = { moves: planned.moves, groups: planned.groups, wires: aiAfter.edges.length, wireCheck: planned.wireCheck };

  const wireGraph = "WireCheck";
  const wireSeed = await patch(wireGraph, [
    ["fn"], ...["A", "B", "Q"].map(callNode), ...["A", "B", "Q"].map(label),
    ["+", "entry.then", "A.execute"], ["+", "A.then", "B.execute"],
  ]);
  const wireGeometry = async () => (await call("snapshot", { asset, graphs: [wireGraph], mode: "geometry" })).graphs[0];
  const [wireStart, wireEnd, obstacle] = ["A", "B", "Q"].map((tag) => find(wireSeed, tag).id);
  const placeWire = { asset, graph: wireGraph, plan: { base: (await wireGeometry()).revision,
    at: [[wireStart, 800, 240], [wireEnd, 2200, 240], [obstacle, 1300, 700]],
  } };
  const spaced = await call("layout", placeWire);
  await call("layout", { ...placeWire, preview: false, receipt: spaced.receipt });
  const uncluttered = await wireGeometry();
  const source = uncluttered.positions.find((node) => node.id.toLowerCase() === wireStart.replaceAll("-", "").toLowerCase());
  const y = source.y + source.pins.find((pin) => pin[1] === "then" && pin[2] === "out")[5] - 12;
  const introduce = { asset, graph: wireGraph, plan: { base: uncluttered.revision, at: [[obstacle, 1300, y]] } };
  const obstructed = await call("layout", introduce);
  assert.equal(obstructed.wireCheck.added, 1);
  assert(obstructed.wireCheck.findings.some((hit) => hit.kind === "wire_node" && hit.status === "new"
    && hit.node === obstacle.replaceAll("-", "").toLowerCase()));
  assert.equal((await wireGeometry()).revision, uncluttered.revision);
  await call("layout", { ...introduce, preview: false, receipt: obstructed.receipt });
  const liveObstruction = await call("layout", { asset, graph: wireGraph, nodes: [obstacle], checkWires: true });
  assert.equal(liveObstruction.wireCheck.throughNodes, 1);
  await call("save", { path: asset });
  report.stages.wireObstruction = obstructed.wireCheck;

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

    await call("unreal_add_variable", { path: asset, variableName: "MemberMessage", type: "string", defaultValue: "hello" });
    const extension = await call("build", {
      path: asset, g: "BuildMe", report: "full",
      n: [["read", "get", "MemberMessage"], ["inserted", "call", "PrintString", "KismetSystemLibrary"]],
      w: [["read.MemberMessage", "inserted.InString"], ["inserted.then", `${middle.id}.execute`], [`${first.id}.then`, "inserted.execute"]],
    });
    const extended = (await bridge.send("k2_blueprint_snapshot", { asset, graphs: ["BuildMe"], mode: "layout" })).graphs[0].positions;
    const get = extended.find((node) => node.id === (extension.nodes.read.id ?? extension.nodes.read));
    const insertedByBuild = extended.find((node) => node.id === (extension.nodes.inserted.id ?? extension.nodes.inserted));
    const shifted = extended.find((node) => node.id === middle.id);
    assert(get && insertedByBuild && shifted);
    assert(first.x < insertedByBuild.x && insertedByBuild.x < shifted.x && first.y === insertedByBuild.y);
    assert(get.x < insertedByBuild.x && insertedByBuild.x - get.x < 480 && Math.abs(get.y - insertedByBuild.y) < 360);
    assert(shifted.x > middle.x);
    await call("save", { path: asset });
    report.stages.buildExtension = { get: xy(get), inserted: xy(insertedByBuild), downstream: xy(shifted) };

    const positioned = await call("unreal_build_graph", {
      path: asset, graphName: "BuildMe",
      nodes: [{ ref: "manual", nodeType: "VariableGet", variableName: "MemberMessage", x: 3600, y: 1200 }],
    });
    const final = (await bridge.send("k2_blueprint_snapshot", { asset, graphs: ["BuildMe"], mode: "layout" })).graphs[0].positions;
    const manual = final.find((node) => node.id === (positioned.nodes.manual.id ?? positioned.nodes.manual));
    assert.deepEqual(xy(manual), [3600, 1200]);
  }
  report.ok = true;
} catch (error) {
  report.error = String(error);
  throw error;
} finally {
  await writeFile(resolve(reportArg), JSON.stringify(report, null, 2));
  await client.close();
}
