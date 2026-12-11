import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { randomUUID } from "node:crypto";
import { once } from "node:events";
import { access, readFile, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

const [projectArg, port, packageArg, reportArg, phase] = process.argv.slice(2);
assert(projectArg && Number(port) > 1024 && packageArg && reportArg);
const project = resolve(projectArg);
await access(join(dirname(project), ".k2-workbench-benchmark"));
const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(port), timeoutMs: 120_000 });
assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());

const folder = "K2BlueprintAuthoring_" + randomUUID().slice(0, 8);
const base = "/Game/" + folder;
const asset = base + "/BP_Authoring";
const classPath = path => path + "." + path.split("/").at(-1) + "_C";
const filename = path => join(dirname(project), "Content", folder, path.split("/").at(-1) + ".uasset");
const client = new Client({ name: "k2-blueprint-authoring", version: "1" });
const transport = new StdioClientTransport({
  command: process.execPath, args: [join(resolve(packageArg), "mcp-server/dist/index.js")], stderr: "inherit",
  env: { ...process.env, K2_PROJECT: project, UNREAL_MCP_BRIDGE_PORT: port, UNREAL_MCP_PROFILE: "compact" },
});
const report = { project, base, checks: {} };

async function call(op, args, expectedError) {
  const reply = await client.callTool({ name: "k2_call", arguments: { op, args } }, undefined, { timeout: 120_000 });
  const result = reply.content.map(part => part.text ?? "").join("\n");
  if (expectedError) {
    assert(reply.isError, result);
    assert.match(result, expectedError);
    return result;
  }
  assert(!reply.isError, result);
  return JSON.parse(result.split("\nNOTE:")[0]);
}
const createBP = (path, parentClass = "/Script/Engine.Actor") =>
  bridge.send("create_blueprint", { packagePath: path, parentClass, save: true });
const graph = async (path, name = "EventGraph") =>
  (await bridge.send("k2_blueprint_snapshot", { asset: path, graphs: [name], mode: "geometry" })).graphs[0];
const idOf = node => node.id.replaceAll("-", "").toLowerCase();
const connect = (path, a, b, name = "EventGraph", from = "then", to = "execute") =>
  bridge.send("connect_pins", { path, graphName: name, sourceNodeId: a, sourcePin: from, targetNodeId: b, targetPin: to });
async function addCall(path, functionName, x, y, graphName = "EventGraph", className = "KismetSystemLibrary") {
  const result = await bridge.send("add_node", { path, graphName, nodeType: "CallFunction", className, functionName, x, y });
  assert(result.id, JSON.stringify(result));
  return idOf(result);
}
async function python(statement, marker) {
  const reply = await bridge.send("run_console_command", { command: "py " + statement, world: "editor" });
  assert(reply.log.some(line => line.includes(marker)), JSON.stringify(reply));
}
async function mark(name, fn) {
  if (phase && phase !== name) return;
  report.phase = name;
  await writeFile(resolve(reportArg), JSON.stringify(report, null, 2));
  report.checks[name] = await fn();
}
async function withReadLock(path, verify) {
  const command = '[Console]::OutputEncoding = [Text.Encoding]::UTF8; ' +
    '$file = [IO.File]::Open($env:K2_FIXTURE_LOCK, "Open", "Read", "Read"); ' +
    'try { [Console]::WriteLine("locked"); [Console]::ReadLine() | Out-Null } finally { $file.Dispose() }';
  const encoded = Buffer.from(command, "utf16le").toString("base64");
  const locker = spawn("powershell.exe", ["-NoProfile", "-EncodedCommand", encoded], {
    env: { ...process.env, K2_FIXTURE_LOCK: path }, windowsHide: true,
  });
  const exited = once(locker, "exit");
  try {
    const [opened] = await Promise.race([once(locker.stdout, "data"), exited]);
    assert.match(String(opened), /locked/);
    await verify();
  } finally {
    locker.stdin.end();
    await exited;
  }
}

try {
  await client.connect(transport);
  await mark("structure", async () => {
    await createBP(asset);
    const structure = (action, options = {}, expectedError) => call("bp-structure", { path: asset, action, ...options }, expectedError);
    const parent = { parentClass: "/Script/Engine.Pawn" };
    const plan = await structure("reparent", parent);
    assert(plan.rolledBack);
    assert.match(plan.after.parent, /Pawn$/);
    assert.match((await structure("inspect")).parent, /Actor$/);
    assert.match((await structure("reparent", { ...parent, preview: false })).after.parent, /Pawn$/);
    for (const [name, attach] of [["First", undefined], ["Second", undefined], ["Child", "First"]]) {
      await bridge.send("add_component", { path: asset, name, componentClass: "SceneComponent", parent: attach });
    }
    await bridge.send("compile_blueprint", { path: asset });
    const attachment = { component: "Child", parent: "Second" };
    assert((await structure("move-component", attachment)).rolledBack);
    const lookup = (state, name) => state.components.find(component => component.name === name);
    assert.equal(lookup(await structure("inspect"), "Child").parent, "First");
    assert.equal(lookup((await structure("move-component", { ...attachment, preview: false })).after, "Child").parent, "Second");
    await structure("move-component", { component: "Second", parent: "Child" }, /cycle/i);
    assert(lookup((await structure("set-component-root", { component: "Second", preview: false })).after, "Second").root);

    const child = base + "/BP_Child";
    await call("save", { path: asset });
    await createBP(child, classPath(asset));
    const overridden = await call("bp-structure", { path: child, action: "override-component",
      component: "Child", properties: { RelativeLocation: "(X=31,Y=0,Z=0)" }, preview: false });
    assert(lookup(overridden.after, "Child").override);
    const resetPlan = await call("bp-structure", { path: child, action: "reset-component", component: "Child" });
    assert(resetPlan.rolledBack && !lookup(resetPlan.after, "Child").override);
    const stillOverridden = await call("bp-structure", { path: child, action: "inspect" });
    assert.equal(lookup(stillOverridden, "Child").relativeTransform, lookup(overridden.after, "Child").relativeTransform);
    const reset = await call("bp-structure", { path: child, action: "reset-component", component: "Child", preview: false });
    assert.equal(lookup(reset.after, "Child").override, false);

    const interfaceAsset = base + "/BPI_Authoring";
    await python("import unreal; value = unreal.AssetToolsHelpers.get_asset_tools().create_asset('BPI_Authoring', " +
      JSON.stringify(base) + ", unreal.Blueprint, unreal.BlueprintInterfaceFactory()); assert value; print('K2_INTERFACE_CREATED')",
    "K2_INTERFACE_CREATED");
    await bridge.send("create_function", { path: interfaceAsset, functionName: "Signal" });
    await bridge.send("compile_blueprint", { path: interfaceAsset });
    const i = { interface: classPath(interfaceAsset) };
    assert.equal((await structure("add-interface", { ...i, preview: false })).after.interfaces.length, 1);
    const implemented = await structure("implement-interface", { ...i, member: "Signal", preview: false });
    assert(implemented.members.includes("Signal"));
    assert((await graph(asset)).positions.some(node => node.title.includes("Signal")));
    assert.equal((await structure("remove-interface", { ...i, preview: false })).after.interfaces.length, 0);
    return true;
  });

  await mark("timeline", async () => {
    const path = base + "/BP_Timeline";
    await createBP(path);
    const timeline = (action, options = {}, expectedError) => call("timeline", { path, action, timeline: "Pulse", ...options }, expectedError);
    const steps = [
      { op: "settings", lengthSeconds: 2, loop: true },
      { op: "add-track", kind: "float", track: "Alpha" },
      { op: "add-track", kind: "vector", track: "Position" },
      { op: "add-track", kind: "linearColor", track: "Tint" },
      { op: "add-track", kind: "event", track: "Signal" },
      { op: "set-key", track: "Alpha", time: 0.75, value: 0.5, interpolation: "cubic" },
      { op: "set-key", track: "Position", channel: 2, time: 0.5, value: 8 },
      { op: "set-key", track: "Signal", time: 1.25 },
    ];
    const planned = await timeline("create", { steps });
    assert(planned.rolledBack);
    await timeline("inspect", {}, /not_found/i);
    const added = await timeline("create", { steps, preview: false });
    assert.equal(added.after.tracks.length, 4);
    const timelineNode = (await graph(path)).positions.find(node => node.type === "K2Node_Timeline");
    assert(["Alpha", "Position", "Tint", "Signal"].every(name => timelineNode?.pins.some(pin => pin[1] === name)),
      JSON.stringify(timelineNode));
    const alpha = (await timeline("inspect", { track: "Alpha" })).tracks[0].channels[0].keys;
    assert.deepEqual(alpha.map(key => [key.time, key.value, key.interpolation]), [[0.75, 0.5, "cubic"]]);
    await timeline("edit", { steps: [{ op: "remove-key", track: "Alpha", time: 0.75 },
      { op: "set-key", track: "NoSuchTrack", time: 1, value: 2 }], preview: false }, /not found/i);
    assert.deepEqual((await timeline("inspect", { track: "Alpha" })).tracks[0].channels[0].keys, alpha);
    await call("save", { path });
    assert((await readFile(filename(path))).length > 0);
    const removal = await timeline("remove");
    assert(removal.rolledBack);
    assert.equal((await timeline("inspect")).tracks.length, 4);
    await timeline("remove", { preview: false });
    await timeline("inspect", {}, /not_found/i);
    return true;
  });

  await mark("extract", async () => {
    for (const kind of ["function", "macro", "collapsed"]) {
      const path = base + "/BP_Extract_" + kind;
      await createBP(path);
      const custom = await bridge.send("add_node", { path, graphName: "EventGraph", nodeType: "CustomEvent", eventName: "RunExtraction" });
      const middle = await addCall(path, "PrintString", 400, 900);
      const end = await addCall(path, "PrintString", 800, 900);
      await connect(path, custom.id, middle);
      await connect(path, middle, end);
      await bridge.send("compile_blueprint", { path });
      const baseline = (await graph(path)).revision;
      const args = { action: "extract", path, graph: "EventGraph", kind, newName: "Extract_" + kind, nodes: [middle] };
      const planned = await call("refactor", args);
      assert(planned.preview && planned.inputs.length === 1 && planned.outputs.length === 1, JSON.stringify(planned));
      assert.equal((await graph(path)).revision, baseline);
      const applied = await call("refactor", { ...args, preview: false });
      const outer = await graph(path);
      assert(!outer.positions.some(node => idOf(node) === middle));
      assert(outer.positions.some(node => idOf(node) === applied.node.toLowerCase()), JSON.stringify({ applied, outer }));
      const inner = await graph(path, applied.graph);
      assert(inner.positions.some(node => idOf(node) === middle), JSON.stringify({ applied, inner }));
      assert((await call("save", { path })).verified);
    }
    return true;
  });

  await mark("move", async () => {
    const path = base + "/BP_Owner";
    const targetPath = base + "/BP_Component";
    await createBP(path);
    await createBP(targetPath, "/Script/Engine.ActorComponent");
    await bridge.send("add_component", { path, name: "Logic", componentClass: classPath(targetPath) });
    await bridge.send("create_function", {
      path, functionName: "FindValue", outputs: [{ name: "Message", type: "string" }],
    });
    await bridge.send("compile_blueprint", { path });
    const caller = await addCall(path, "FindValue", 500, 1400, "EventGraph", classPath(path));
    const receiver = await addCall(path, "PrintString", 900, 1400);
    await connect(path, caller, receiver);
    await connect(path, caller, receiver, "EventGraph", "Message", "InString");
    await call("save", { path });
    await call("save", { path: targetPath });
    const args = { path, targetPath, functionName: "FindValue", newName: "ReadValue", action: "move-function" };
    const before = await Promise.all([path, targetPath].map(p => readFile(filename(p))));
    const graphBefore = await graph(path);
    const plan = await call("refactor", args);
    assert.deepEqual(plan.blockers, []);
    assert.deepEqual(plan.callers.map(caller => caller.receiver), ["Logic"]);
    await call("refactor", { ...args, preview: false, save: true, receipt: "stale" }, /fresh migration preview/i);
    assert.deepEqual(await Promise.all([path, targetPath].map(p => readFile(filename(p)))), before);
    await withReadLock(filename(path), async () => {
      const failed = await call("refactor", { ...args, preview: false, save: true, receipt: plan.receipt }, /could not save/i);
      assert.match(failed, /"diskRestored":true/);
      assert.match(failed, /"rolledBack":true/);
      assert.deepEqual(await Promise.all([path, targetPath].map(p => readFile(filename(p)))), before);
      const restored = await graph(path);
      assert.deepEqual(restored.positions.map(idOf).sort(), graphBefore.positions.map(idOf).sort());
      assert.equal(restored.edges.length, graphBefore.edges.length);
    });
    const refreshed = await call("refactor", args);
    if (refreshed.blockers.length) {
      report.rollbackDiagnostic = {
        plan: refreshed,
        caller: await bridge.send("read_blueprint_node_detail", { path, graphName: "EventGraph", nodeId: caller }),
        components: await bridge.send("list_components", { path }),
      };
    }
    assert.deepEqual(refreshed.callers, plan.callers, JSON.stringify(refreshed));
    const result = await call("refactor", { ...args, preview: false, save: true, receipt: refreshed.receipt });
    assert(result.saved && result.verified && result.rebound === 1, JSON.stringify(result));
    assert((await graph(targetPath, "ReadValue")).positions.length > 0);
    assert.equal((await graph(path)).edges.filter(edge =>
      edge[0].toLowerCase() === caller && edge[2].toLowerCase() === receiver).length, 2);
    return true;
  });

  await mark("reroute", async () => {
    const path = base + "/BP_Reroute";
    await createBP(path);
    const source = await addCall(path, "PrintString", 0, 1800);
    const destination = await addCall(path, "PrintString", 1200, 1800);
    await addCall(path, "PrintString", 580, 1800);
    await connect(path, source, destination);
    const args = { asset: path, reroutes: true };
    const before = await graph(path);
    const plan = await call("layout", args);
    assert(plan.resolved > 0 && plan.added === 0, JSON.stringify(plan));
    assert.equal((await graph(path)).revision, before.revision);
    const applied = await call("layout", { ...args, preview: false, receipt: plan.receipt });
    assert(applied.reroutesAdded > 0, JSON.stringify(applied));
    assert((await graph(path)).positions.some(node => node.type === "K2Node_Knot"));
    const checked = await call("layout", { asset: path, checkWires: true });
    assert.equal(checked.wireCheck.throughNodes, plan.after.throughNodes);
    await call("save", { path });
    return true;
  });

  await mark("pie-controls", async () => {
    const indexPath = join(dirname(project), "Saved", "K2Workbench", "index.json");
    await createBP(base + "/BP_IndexFixture");
    await assert.rejects(access(indexPath), { code: "ENOENT" });
    await call("possess", {}, /pie_not_running/);
    const started = await call("play", {});
    assert(started.running);
    assert.equal(started.projectCompileCheckSkipped, true);

    async function waitForStatus(predicate) {
      let status;
      for (let attempt = 0; attempt < 50; attempt++) {
        status = await call("pie", {});
        if (predicate(status)) return status;
        await delay(100);
      }
      assert.fail(`PIE did not reach the requested state: ${JSON.stringify(status)}`);
    }

    const controller = status => status.worlds?.[0]?.controllers.find(entry => entry.local);
    try {
      const playing = await waitForStatus(status => !status.simulating && controller(status)?.pawn);
      assert.match(controller(playing).class, /Controller/);
      assert.match(controller(playing).pawn.class, /Pawn/);
      assert.equal((await call("possess", {})).requested, false);
      await assert.rejects(access(indexPath), { code: "ENOENT" });
      await call("stop", {});

      await python("import unreal; unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).editor_play_simulate(); print('K2_SIE_REQUESTED')", "K2_SIE_REQUESTED");
      const simulating = await waitForStatus(status => status.simulating);
      assert.equal(simulating.canPossess, true);
      assert.equal((await call("possess", {})).requested, true);
      const possessed = await waitForStatus(status => !status.simulating && controller(status)?.pawn);
      assert.equal(possessed.canPossess, false);
      assert.equal((await call("possess", {})).requested, false);
      await call("stop", {});
      const indexed = await call("index", {});
      assert(indexed.blueprintCount >= 1);
      await access(indexPath);
      assert.equal((await call("index", { rebuild: true })).blueprintCount, indexed.blueprintCount);
      assert.equal((await call("play", { checkProjectCompileErrors: true })).projectCompileCheckSkipped, false);
      return controller(playing);
    } finally {
      await call("stop", {});
    }
  });

  await mark("debug", async () => {
    const path = base + "/BP_Debug";
    await createBP(path);
    const initial = await graph(path);
    let begin = initial.positions.find(node => node.title.includes("BeginPlay"));
    if (!begin) {
      const added = await bridge.send("add_node", { path, graphName: "EventGraph", nodeType: "Event", eventName: "ReceiveBeginPlay" });
      begin = { id: added.id };
    }
    const first = await addCall(path, "PrintString", 320, 900);
    const second = await addCall(path, "PrintString", 680, 900);
    const functionName = "InspectScope";
    const fn = await bridge.send("create_function", { path, functionName,
      inputs: [{ name: "Sample", type: "string" }], outputs: [{ name: "Result", type: "string" }] });
    const functionStop = await addCall(path, "PrintString", 320, 0, functionName);
    await call("save", { path });
    await call("patch", { path, patch: [[functionName, [
      ["local", "LocalMessage", "string", "Local value"],
      ["get-local", "local", "LocalMessage"],
      ["insert", `${fn.entryNodeId}.then`, `${fn.resultNodeId}.execute`, `${functionStop}.execute`, `${functionStop}.then`],
      ["+", "local.LocalMessage", `${functionStop}.InString`],
      ["+", `${fn.entryNodeId}.Sample`, `${fn.resultNodeId}.Result`],
    ]]], save: true });
    const functionCall = await addCall(path, functionName, 100, 900, "EventGraph", classPath(path));
    await bridge.send("set_pin_default_value", { path, graphName: "EventGraph", nodeId: functionCall, pinName: "Sample", value: "Argument value" });
    await bridge.send("add_variable", { path, variableName: "DebugMessage", type: "string", defaultValue: "Watched message" });
    const getter = await bridge.send("add_node", {
      path, graphName: "EventGraph", nodeType: "VariableGet", variableName: "DebugMessage", x: 440, y: 1120,
    });
    await connect(path, begin.id, functionCall);
    await connect(path, functionCall, first);
    await connect(path, first, second);
    await connect(path, functionCall, first, "EventGraph", "Result", "InString");
    await connect(path, getter.id, second, "EventGraph", "DebugMessage", "InString");
    await call("save", { path });
    await python("import unreal; actor = unreal.get_editor_subsystem(unreal.EditorActorSubsystem).spawn_actor_from_class(" +
      "unreal.load_class(None, " + JSON.stringify(classPath(path)) + "), unreal.Vector()); assert actor; print('K2_DEBUG_ACTOR')",
    "K2_DEBUG_ACTOR");
    const debug = (action, extra = {}) => call("bp-debug", { path, action, ...extra });
    assert.equal((await debug("breakpoint", { node: first })).enabled, true);
    assert.equal((await debug("disable-breakpoint", { node: first })).enabled, false);
    assert((await debug("breakpoint", { node: first })).canHit);
    assert((await debug("breakpoint", { graph: functionName, node: functionStop })).canHit);
    assert((await debug("watch", { node: getter.id, pin: "DebugMessage" })).watched);
    const watchedPin = { node: getter.id, pin: "DebugMessage" };
    await call("bp-debug", { path, action: "read-pin", ...watchedPin }, /blueprint_debug_not_paused/);
    await call("bp-debug", { action: "values" }, /blueprint_debug_not_paused/);
    assert((await bridge.send("start_pie", { viewport: true, numPlayers: 1 })).projectCompileCheckSkipped);
    async function waitForBreakpoint(node) {
      let status;
      for (let i = 0; i < 50; i++) {
        await delay(200);
        status = await debug("status");
        if (status.paused && status.instruction?.node.toLowerCase() === node) return status;
      }
      assert.fail(`Breakpoint ${node} was not reached: ${JSON.stringify(status)}`);
    }
    await waitForBreakpoint(functionStop);
    const locals = await call("bp-debug", { action: "values", scope: "variables" });
    assert.equal(locals.frames[0].function, functionName);
    assert.match(locals.values.find(value => value.kind === "argument" && value.name === "Sample")?.value ?? "", /Argument value/);
    assert.match(locals.values.find(value => value.kind === "local" && value.name === "LocalMessage")?.value ?? "", /Local value/);
    assert.match(locals.values.find(value => value.kind === "member" && value.name === "DebugMessage")?.value ?? "", /Watched message/);
    const firstPage = await debug("values", { scope: "variables", limit: 1 });
    assert.equal(firstPage.nextOffset, 1);
    const secondPage = await debug("values", { scope: "variables", limit: 1, offset: firstPage.nextOffset });
    assert.deepEqual(secondPage.values, locals.values.slice(1, 2));
    const callerFrame = locals.frames.find(frame => frame.function.startsWith("ExecuteUbergraph_"));
    assert(callerFrame, JSON.stringify(locals.frames));
    assert.equal((await debug("values", { frame: callerFrame.frame, scope: "variables", match: "DebugMessage", limit: 1 })).values.length, 1);
    await call("bp-debug", { action: "values", frame: locals.frameCount }, /debug_frame_out_of_range/);
    assert((await debug("continue")).requested);
    const stopped = await waitForBreakpoint(first);
    assert(stopped.stack.includes("BP_Debug"), JSON.stringify(stopped));
    assert.match(stopped.instance, /UEDPIE/);
    assert.equal((await debug("instance", { instance: stopped.instance })).instance, stopped.instance);
    assert.match(stopped.watches.find(watch => watch.pin === "DebugMessage")?.value ?? "", /Watched message/);
    const pin = await debug("read-pin", watchedPin);
    assert.equal(pin.status, "valid");
    assert.match(pin.value, /Watched message/);
    assert.equal((await debug("read-pin", { ...watchedPin, pin: pin.pinId })).value, pin.value);
    assert.equal((await debug("read-pin", { node: first, pin: "then" })).status, "not_watchable");
    const outputs = await debug("values", { scope: "outputs", node: functionCall });
    const returnPin = outputs.values.find(value => value.name === "Result");
    assert.equal(returnPin?.status, "valid", JSON.stringify(outputs));
    assert.match(returnPin.value, /Argument value/);
    assert((await debug("step-over")).requested);
    let stepped;
    for (let i = 0; i < 30; i++) {
      await delay(160);
      const status = await debug("status");
      if (status.paused && status.instruction.node.toLowerCase() === second) { stepped = status; break; }
    }
    assert(stepped, JSON.stringify(stopped));
    assert((await debug("continue")).requested);
    await delay(500);
    assert.equal((await debug("status")).paused, false);
    await bridge.send("stop_pie", {});
    assert.equal((await debug("remove-breakpoint", { node: first })).breakpoint, false);
    assert.equal((await debug("remove-breakpoint", { graph: functionName, node: functionStop })).breakpoint, false);
    return { stack: stopped.stack, stepped: stepped.instruction.title };
  });

  await mark("transform", async () => {
    const path = base + "/BP_Transform";
    await createBP(path);
    for (const [name, parent] of [["First", undefined], ["Second", undefined], ["Child", "First"]]) {
      await bridge.send("add_component", { path, name, componentClass: "SceneComponent", parent });
    }
    for (const [component, x] of [["Second", 100], ["Child", 37]]) {
      await bridge.send("set_component_property", { path, component, property: "RelativeLocation", value: "(X=" + x + ",Y=0,Z=0)" });
    }
    await call("save", { path });
    await python("import unreal; asset = unreal.load_asset(" + JSON.stringify(path) + "); " +
      "assert unreal.get_editor_subsystem(unreal.AssetEditorSubsystem).open_editor_for_assets([asset]); print('K2_BLUEPRINT_OPEN')",
    "K2_BLUEPRINT_OPEN");
    await delay(500);
    const common = { path, action: "move-component", component: "Child", parent: "Second", keepWorld: true };
    const location = state => Number(state.components.find(component => component.name === "Child").relativeTransform.split(",")[0]);
    await call("bp-structure", { ...common, socket: "MissingSocket" }, /does not have socket/i);
    const preview = await call("bp-structure", common);
    assert(preview.rolledBack);
    assert.deepEqual([location(preview.before), location(preview.after)], [37, -63]);
    const applied = await call("bp-structure", { ...common, preview: false });
    assert.equal(location(applied.after), -63);
    return true;
  });
  report.ok = true;
} catch (error) {
  report.error = error.stack ?? String(error);
  throw error;
} finally {
  await client.close();
  await writeFile(resolve(reportArg), JSON.stringify(report, null, 2));
}
