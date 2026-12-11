import assert from "node:assert/strict";
import { randomUUID } from "node:crypto";
import { access, readFile, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

const [projectArg, port, packageArg, reportArg] = process.argv.slice(2);
assert(projectArg && Number(port) > 1024 && packageArg && reportArg);
const project = resolve(projectArg);
await access(join(dirname(project), ".k2-workbench-benchmark"));
const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(port) });
assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());

const prefix = `/Game/K2Delegate_${randomUUID().slice(0, 8)}`;
const owner = `${prefix}/BP_Owner`;
const other = `${prefix}/BP_Other`;
const otherEdit = { path: other, patch: JSON.stringify([["Temporary", [["fn"]]]]) };
const file = asset => join(dirname(project), "Content", asset.slice("/Game/".length) + ".uasset");
const apply = (assets, save = true) => bridge.send("k2_apply_blueprint_patch", { assets, save, verifySaved: true });
const patch = (path, rows, save = true) => apply([{ path, patch: JSON.stringify(rows) }], save);
const inventory = async asset => (await bridge.send("k2_blueprint_snapshot", { asset })).graphs;
const report = { project, owner, other };

try {
  for (const asset of [owner, other]) {
    await bridge.send("create_blueprint", { packagePath: asset, parentClass: "/Script/Engine.Actor", save: true });
  }
  await patch(owner, [["OnTimer", [["fn"]]]]);
  const seed = await bridge.send("build_graph", {
    path: owner, graphName: "EventGraph", compile: true,
    nodes: [
      { ref: "start", nodeType: "CustomEvent", eventName: "StartTimer" },
      { ref: "timer", nodeType: "CallFunction", className: "/Script/Engine.KismetSystemLibrary", functionName: "K2_SetTimerDelegate" },
      { ref: "delegate", nodeType: "CreateDelegate", functionName: "OnTimer" },
    ],
    connections: [{ from: "delegate.OutputDelegate", to: "timer.Delegate" }, { from: "start.then", to: "timer.execute" }],
  });
  assert(seed.compile.success, JSON.stringify(seed));
  await bridge.send("save_blueprint", { path: owner });
  const exported = await bridge.send("k2_blueprint_snapshot", {
    asset: owner, graphs: ["EventGraph"], nodes: [seed.nodes.delegate.id], mode: "export",
  });
  const clipboard = await readFile(exported.graphs[0].file, "utf8");
  assert.match(clipboard, /SelectedFunctionName\s*=\s*"?OnTimer"?/i);
  const rows = (text, name = "UseCopy") => [[name, [
    ["fn"], ["paste", text, "copied"], ["call", "newTimer", "/Script/Engine.KismetSystemLibrary:K2_SetTimerDelegate"],
    ["+", "copied.OutputDelegate", "newTimer.Delegate"], ["+", "entry.then", "newTimer.execute"],
  ]]];
  report.phase = "paste";
  const copied = await patch(owner, rows(clipboard));
  assert(copied.success, JSON.stringify(copied));
  const snapshot = await bridge.send("k2_blueprint_snapshot", { asset: owner, graphs: ["UseCopy"], mode: "geometry" });
  const nodes = snapshot.graphs[0].positions.filter(node => node.type === "K2Node_CreateDelegate");
  assert.equal(nodes.length, 1);
  for (const node of nodes) {
    const exportedNode = await bridge.send("k2_blueprint_snapshot", { asset: owner, graphs: ["UseCopy"], nodes: [node.id], mode: "export" });
    assert.match(await readFile(exportedNode.graphs[0].file, "utf8"), /SelectedFunctionName\s*=\s*"?OnTimer"?/i);
  }

  report.phase = "failed-batch";
  const before = await Promise.all([owner, other].map(asset => readFile(file(asset))));
  const ownerBefore = await inventory(owner);
  const otherBefore = await inventory(other);
  const invalid = clipboard.replace(/(SelectedFunctionName\s*=\s*"?)OnTimer/i, "$1MissingHandler");
  await assert.rejects(() => apply([otherEdit, { path: owner, patch: JSON.stringify(rows(invalid, "FailedCopy")) }]), /Create Event.*MissingHandler/i);
  assert.deepEqual(await Promise.all([owner, other].map(asset => readFile(file(asset)))), before);
  assert.deepEqual(await inventory(owner), ownerBefore);
  assert.deepEqual(await inventory(other), otherBefore);
  assert.equal((await bridge.send("k2_blueprint_snapshot", { asset: owner, graphs: ["UseCopy"], mode: "geometry" })).graphs[0].revision,
    snapshot.graphs[0].revision);

  report.phase = "compile-failed-batch";
  const choices = await bridge.send("k2_find_blueprint_actions", { path: owner, graph: "EventGraph", query: "Create Event" });
  const createEvent = choices.actions.find(action => action.class.endsWith(".K2Node_CreateDelegate"));
  assert(createEvent, "Create Event action must be available");
  const compilerFailure = [["FailedCompile", [
    ["fn"], ["node", "unbound", createEvent.class, createEvent.action],
    ["call", "timer", "/Script/Engine.KismetSystemLibrary:K2_SetTimerDelegate"],
    ["+", "unbound.OutputDelegate", "timer.Delegate"], ["+", "entry.then", "timer.execute"],
  ]]];
  await assert.rejects(() => apply([otherEdit, { path: owner, patch: JSON.stringify(compilerFailure) }]), /compilation failed/i);
  assert.deepEqual(await Promise.all([owner, other].map(asset => readFile(file(asset)))), before);
  assert.deepEqual(await inventory(owner), ownerBefore);
  assert.deepEqual(await inventory(other), otherBefore);

  report.phase = "discard-preview";
  assert((await apply([otherEdit], false)).success);
  assert.deepEqual(await inventory(other), otherBefore);
  assert.deepEqual(await readFile(file(other)), before[1]);
  assert((await apply([otherEdit])).success);
  assert((await inventory(other)).some(graph => graph.graph === "Temporary"));
  report.ok = true;
} catch (error) {
  report.error = String(error);
  throw error;
} finally {
  await writeFile(resolve(reportArg), JSON.stringify(report, null, 2));
}
