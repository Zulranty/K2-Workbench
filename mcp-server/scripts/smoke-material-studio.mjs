import assert from "node:assert/strict";
import { createHash, randomUUID } from "node:crypto";
import { access, readFile, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { inflateSync } from "node:zlib";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

const [projectArg, port, packageArg, reportArg, render] = process.argv.slice(2);
assert(projectArg && Number(port) > 1024 && packageArg && reportArg);
const project = resolve(projectArg);
await access(join(dirname(project), ".k2-workbench-benchmark"));
const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(port), timeoutMs: 120_000 });
assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());

const folder = "K2MaterialStudio_" + randomUUID().slice(0, 8);
const base = "/Game/" + folder;
const path = base + "/M_Studio";
const file = join(dirname(project), "Content", folder, "M_Studio.uasset");
const client = new Client({ name: "k2-material-studio", version: "1" });
const transport = new StdioClientTransport({
  command: process.execPath, args: [join(resolve(packageArg), "mcp-server/dist/index.js")], stderr: "inherit",
  env: { ...process.env, K2_PROJECT: project, UNREAL_MCP_BRIDGE_PORT: port, UNREAL_MCP_PROFILE: "compact" },
});
const report = { project, path };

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
const inspect = (extra = {}) => call("material-inspect", { path, properties: true, ...extra });
const patch = (steps, mode, capture) => call("material-patch", { path, steps, mode, capture });
const save = asset => bridge.send("save_asset", { path: asset });
const png = async result => {
  const data = await readFile(result.path);
  assert.equal(data.subarray(1, 4).toString(), "PNG");
  assert.equal(data.readUInt32BE(16), result.width);
  assert.equal(data.readUInt32BE(20), result.height);
  return createHash("sha256").update(data).digest("hex");
};
async function firstPixel(result) {
  const pngData = await readFile(result.path);
  assert.equal(pngData[24], 8);
  assert.equal(pngData[25], 6);
  const chunks = [];
  for (let offset = 8; offset < pngData.length;) {
    const length = pngData.readUInt32BE(offset);
    if (pngData.toString("ascii", offset + 4, offset + 8) === "IDAT") {
      chunks.push(pngData.subarray(offset + 8, offset + 8 + length));
    }
    offset += length + 12;
  }
  // PNG filters have no left pixel or earlier row to predict the first pixel from.
  return [...inflateSync(Buffer.concat(chunks)).subarray(1, 5)];
}

try {
  await client.connect(transport);
  report.phase = "read";
  await bridge.send("create_material", { packagePath: path });
  await save(path);
  const initial = await inspect();
  assert.equal(initial.editorPreview, false);
  assert.equal(Object.keys(initial.nodes).length, 3);
  assert(initial.nodes[initial.root.BaseColor.from]);
  const roughness = initial.root.Roughness.from;
  assert.equal((await inspect({ nodeId: roughness })).properties.ParameterName, "Roughness");
  const originalFile = await readFile(file);

  report.phase = "legacy rollback";
  const nodes = [{ ref: "one", type: "Constant" }, { ref: "two", type: "Multiply" }];
  for (const [extra, expected] of [
    [{ connections: [{ from: "one", to: "two", toInput: "BadPin" }] }, /connection_refused/],
    [{ outputs: [{ from: "one", property: "BaseColor" }, { from: "one", property: "BadOutput" }] }, /unknown_output/],
    [{ nodes: [nodes[0], { ...nodes[1], properties: { BadProperty: "1" } }] }, /property_not_set/],
  ]) {
    await assert.rejects(() => bridge.send("build_material_graph", { path, nodes, ...extra }), expected);
    assert.deepEqual(await inspect(), initial);
    assert.deepEqual(await readFile(file), originalFile);
  }
  report.legacyNodes = { before: 3, after: Object.keys((await inspect()).nodes).length };

  report.phase = "patch preview and rollback";
  const move = { op: "move", node: roughness, x: -340, y: 120 };
  const set = { op: "set", node: roughness, properties: { DefaultValue: 0.25 } };
  const trial = await patch([move, set, { op: "delete", node: initial.root.BaseColor.from }]);
  assert.equal(trial.rolledBack, true);
  assert(trial.changes.nodes[roughness]);
  assert.deepEqual(await inspect(), initial);
  await patch([move, { op: "connect", from: roughness, to: roughness, input: 0 }], "apply")
    .then(() => assert.fail("Invalid material input succeeded"), error => assert.match(String(error), /material_patch_failed/));
  assert.deepEqual(await inspect(), initial);

  report.phase = "instance parent parameters";
  const switchSteps = [
    { op: "add", ref: "lit", type: "Constant", properties: { R: 0.25 } },
    { op: "add", ref: "dark", type: "Constant", properties: { R: 0 } },
    { op: "add", ref: "toggle", type: "StaticSwitchParameter", properties: { ParameterName: "UseGlow", DefaultValue: false } },
    { op: "connect", from: "lit", to: "toggle", input: 0 },
    { op: "connect", from: "dark", to: "toggle", input: 1 },
    { op: "connect", from: "toggle", input: "EmissiveColor" },
  ];
  const persisted = await patch([move, set, { op: "set", properties: { TwoSided: true } }, ...switchSteps], "save");
  assert(persisted.saved && persisted.verified, JSON.stringify(persisted));
  assert.equal(persisted.shaderStatus, render ? "compiled" : "unavailable");
  assert.notDeepEqual(await readFile(file), originalFile);
  const updated = await inspect();
  assert.equal(updated.nodes[roughness].x, -340);
  assert.equal(Number(updated.nodes[roughness].properties.DefaultValue), 0.25);
  assert(updated.root.EmissiveColor.from);

  const mi = base + "/MI_Studio";
  const miParent = base + "/MI_Parent";
  const createInstance = packagePath => bridge.send("create_material_instance", { packagePath, parentMaterial: path });
  await createInstance(mi);
  await createInstance(miParent);
  const instance = (args, asset = mi, error) => call("material-instance", { path: asset, ...args }, error);
  const scalar = { name: "Roughness", kind: "scalar", association: "global" };
  const toggle = { name: "UseGlow", kind: "switch" };
  const param = async spec => (await instance(spec)).parameters[0];
  const oldRoughness = await param(scalar);
  assert.deepEqual([oldRoughness.value, oldRoughness.parentValue, oldRoughness.overridden], [0.25, 0.25, false]);
  await instance({ action: "set", ...scalar, value: 0.5 }, miParent);
  await instance({ action: "set", ...scalar, value: 0.75 });
  const oldSwitch = await param(toggle);
  assert.deepEqual([oldSwitch.value, oldSwitch.parentValue, oldSwitch.overridden], [false, false, false]);
  assert.equal((await instance({ action: "set", ...toggle, value: true })).parameter.value, true);
  await instance({ action: "parent", parent: miParent });
  await instance({ action: "parent", parent: mi }, miParent, /invalid_material_parent/);
  const override = await param(scalar);
  assert.deepEqual([override.value, override.parentValue, override.overridden], [0.75, 0.5, true]);
  const reset = (await instance({ action: "reset", ...scalar })).parameter;
  assert.deepEqual([reset.value, reset.parentValue, reset.overridden], [0.5, 0.5, false]);
  assert.equal((await instance({ action: "reset", ...toggle })).parameter.value, false);
  await save(miParent);
  await save(mi);

  if (render) {
    report.phase = "shader failure rollback";
    const snapshot = await inspect();
    const savedFile = await readFile(file);
    await call("material-patch", { path, mode: "save", steps: [
      { op: "add", ref: "d", type: "TextureSample" },
      { op: "connect", from: "d", input: "BaseColor" },
    ] }, /material_compile_failed/);
    assert.deepEqual(await inspect(), snapshot);
    assert.deepEqual(await readFile(file), savedFile);

    report.phase = "sphere, plane and fixed time UI";
    const size = { width: 128, height: 128, time: 0 };
    const preview = (asset, extra) => call("material-preview", { path: asset, ...size, ...extra });
    const sphere = await preview(mi, { shape: "sphere" });
    const plane = await preview(mi, { shape: "plane" });
    assert.notEqual(await png(sphere), await png(plane));
    assert.equal(await png(sphere), await png(await preview(mi, { shape: "sphere" })));
    const ui = base + "/M_UI";
    await bridge.send("create_material", { packagePath: ui });
    await call("material-patch", { path: ui, mode: "save", steps: [
      { op: "set", properties: { MaterialDomain: "MD_UI" } },
      { op: "add", ref: "timer", type: "Time" },
      { op: "add", ref: "wave", type: "Sine" },
      { op: "add", ref: "tint", type: "Constant3Vector", properties: { Constant: "(R=1,G=0,B=0,A=1)" } },
      { op: "add", ref: "mix", type: "Multiply" },
      { op: "connect", from: "timer", to: "wave", input: 0 },
      { op: "connect", from: "wave", to: "mix", input: 0 },
      { op: "connect", from: "tint", to: "mix", input: 1 },
      { op: "connect", from: "mix",  input: "EmissiveColor" },
    ] });
    const zero = await preview(ui);
    const quarter = await preview(ui, { time: 0.25 });
    assert.equal(zero.shape, "ui");
    assert.notEqual(await png(zero), await png(quarter));
    const graph = await inspect({ path: ui });
    const tint = Object.keys(graph.nodes).find(id => graph.nodes[id].class === "MaterialExpressionConstant3Vector");
    const blue = { op: "set", node: tint, properties: { Constant: "(R=0,G=0,B=1,A=1)" } };
    const comparison = await call("material-patch", { path: ui, capture: { ...size, time: 0.25 }, steps: [blue] });
    assert.equal(comparison.rolledBack, true);
    assert.equal(await png(comparison.beforeImage), await png(quarter));
    assert.notEqual(await png(comparison.afterImage), await png(quarter));
    assert.deepEqual(await inspect({ path: ui }), graph);
    report.images = { sphere, plane, zero, quarter, before: comparison.beforeImage, after: comparison.afterImage };
    const applied = await call("material-patch", { path: ui, mode: "save", steps: [blue] });
    assert(applied.verified);
    const bluePreview = await preview(ui, { time: 0.25 });
    report.images.blueSaved = bluePreview;
    report.savedTint = (await inspect({ path: ui, nodeId: tint })).properties.Constant;
    assert.deepEqual(await firstPixel(quarter), [255, 0, 0, 255]);
    assert.deepEqual(await firstPixel(bluePreview), [0, 0, 255, 255]);
    const blueHash = await png(bluePreview);
    assert.equal(await png(comparison.afterImage), blueHash);
    for (let attempt = 0; attempt < 3; attempt++) {
      assert.equal(await png(await preview(ui, { time: 0.25 })), blueHash);
    }

    report.phase = "open editor graph";
    await bridge.send("run_console_command", {
      command: 'py import unreal; unreal.get_editor_subsystem(unreal.AssetEditorSubsystem).open_editor_for_assets([unreal.load_asset("' + path + '")])',
      world: "editor",
    });
    const open = await inspect();
    assert.equal(open.editorPreview, true);
    await patch([{ op: "move", node: roughness, x: -999 }], "apply");
    assert.equal((await inspect()).nodes[roughness].x, -999);
    assert.deepEqual(await readFile(file), savedFile);
  }
  report.phase = "complete";
  report.ok = true;
} catch (error) {
  report.error = error.stack ?? String(error);
  throw error;
} finally {
  await writeFile(reportArg, JSON.stringify(report, null, 2));
  await client.close();
}
