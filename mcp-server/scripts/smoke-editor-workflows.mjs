import assert from "node:assert/strict";
import { access, mkdir, readFile, writeFile } from "node:fs/promises";
import { basename, dirname, join, resolve } from "node:path";
import { randomUUID } from "node:crypto";
import { fileURLToPath } from "node:url";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { encode } from "gpt-tokenizer/encoding/o200k_base";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

const [projectArg, portArg, pluginArg, reportArg] = process.argv.slice(2);
assert(projectArg && Number(portArg) > 1024 && pluginArg && reportArg,
  "Usage: smoke-editor-workflows.mjs <fixture.uproject> <port> <packaged K2Workbench> <report.json>");
const project = resolve(projectArg);
const root = dirname(project);
const plugin = resolve(pluginArg);
await access(join(root, ".k2-workbench-benchmark"));
const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(portArg) });
const editor = await bridge.send("ping", {});
assert.equal(resolve(editor.projectFile).toLowerCase(), project.toLowerCase());
assert.equal(editor.workbenchContract, 1);
const transport = new StdioClientTransport({
  command: process.execPath, args: [join(plugin, "mcp-server/dist/index.js")], stderr: "inherit",
  env: { ...process.env, UNREAL_MCP_PROFILE: "compact", K2_PROJECT: project, UNREAL_MCP_BRIDGE_PORT: portArg,
    UNREAL_MCP_REPEAT_NOTICE: "off", K2_UASSET_EXE: join(plugin, "Tools/uasset.exe") },
});
const client = new Client({ name: "workbench-editor-workflow-fixture", version: "1" });
const id = randomUUID().slice(0, 8);
const directory = `/Game/K2Port_${id}`;
const asset = `${directory}/BP_Probe`;
const target = `${directory}/BP_Target`;
const level = `${directory}/L_Probe`;
const graph = "EventGraph";
const work = join(root, "Saved", `K2Port_${id}`);
await mkdir(work, { recursive: true });
const rows = [];
const state = { project, plugin, rows };

function logPath() {
  return join(root, "Saved", "Logs", basename(project, ".uproject") + ".log");
}

async function call(op, args, { error = false, label = op, output, frameImage } = {}) {
  const request = { name: "k2_call", arguments: { op, args, ...(output ? { output } : {}) } };
  const start = performance.now();
  const reply = await client.callTool(request, undefined, { timeout: 180_000 });
  const text = reply.content.map((part) => part.text ?? "").join("\n");
  rows.push({ label, inputTokens: encode(JSON.stringify(request)).length, outputTokens: encode(text).length,
    ms: Math.round((performance.now() - start) * 100) / 100, calls: 1 });
  if (error) {
    assert(reply.isError, `Expected ${op} to fail: ${text}`);
    return text;
  }
  assert(!reply.isError, `${op}: ${text}`);
  if (frameImage !== undefined) {
    const images = reply.content.filter((part) => part.type === "image");
    assert.equal(images.length, frameImage ? 1 : 0);
    if (frameImage) {
      assert.equal(images[0].mimeType, "image/jpeg");
      const { path } = JSON.parse(text);
      assert(Buffer.from(images[0].data, "base64").equals(await readFile(path)), "Embedded JPEG differs from saved frame.");
    }
  }
  try { return JSON.parse(text); }
  catch { return text; }
}

async function assertPng(file) {
  const data = await readFile(file);
  assert.deepEqual([...data.subarray(0, 8)], [137, 80, 78, 71, 13, 10, 26, 10]);
  return data;
}

async function assertJpeg(shot) {
  const data = await readFile(shot.path);
  assert.equal(data.readUInt16BE(0), 0xffd8);
  let size;
  let quantization;
  for (let offset = 2; offset + 4 < data.length;) {
    assert.equal(data[offset], 0xff);
    const marker = data[offset + 1];
    if (marker === 0xda) break;
    const length = data.readUInt16BE(offset + 2);
    if (marker === 0xdb && !quantization) quantization = data.subarray(offset + 4, offset + 2 + length);
    if (marker === 0xc0 || marker === 0xc2) size = [data.readUInt16BE(offset + 7), data.readUInt16BE(offset + 5)];
    offset += 2 + length;
  }
  assert.deepEqual(size, [shot.width, shot.height]);
  assert(quantization?.length);
  return quantization;
}

const saved = (name) => join(root, "Content", name.replace("/Game/", "") + ".uasset");
const snapshot = (name, mode, extra) => call("snapshot", { asset: name, graphs: [graph], mode, ...extra }, { label: mode });
const positions = async () => (await bridge.send("k2_blueprint_snapshot", { asset, graphs: [graph], mode: "layout" }))
  .graphs[0].positions;

try {
  await client.connect(transport);
  const schema = await client.listTools();
  assert.deepEqual(schema.tools.map((tool) => tool.name), ["k2_call"]);
  state.toolSchemaTokens = encode(JSON.stringify(schema.tools)).length;
  const inventory = await call("auto", {});
  assert.equal(inventory.pie, 0);
  assert.equal((await call("auto", { action: "keep", enabled: true })).keep, true);
  try { assert.equal((await call("auto", {})).keep, true); }
  finally { await call("auto", { action: "keep", enabled: inventory.keep }); }
  assert.deepEqual(await call("runtime", {}), { running: false, ready: false });
  assert.match(await call("ftest", { action: "start" }, { error: true, label: "ftest-without-pie" }), /PIE/);

  await bridge.send("create_level", { packagePath: level });
  await bridge.send("open_level", { path: level });
  const editorFrame = await call("frame", { fileOnly: true }, { label: "editor-frame", frameImage: false });
  assert.equal(editorFrame.quality, 50);
  await assertJpeg(editorFrame);
  for (const path of [asset, target]) {
    await call("bp", { packagePath: path, parentClass: "/Script/Engine.Actor" }, { label: "setup-blueprint" });
  }
  const edits = [
    ["call", "one", "/Script/Engine.KismetSystemLibrary:PrintString"],
    ["call", "two", "/Script/Engine.KismetSystemLibrary:PrintString"],
    ["call", "three", "/Script/Engine.KismetSystemLibrary:PrintString"],
    ["=", "one.InString", "before"],
    ["+", "one.then", "two.execute"],
    ["+", "two.then", "three.execute"],
  ];
  assert.equal((await call("patch", { path: asset, save: true, patch: [[graph, edits]] })).verified, true);
  const before = await positions();
  const calls = before.filter((row) => row.type === "K2Node_CallFunction");
  assert.equal(calls.length, 3);
  const selected = [calls[0].id, calls[1].id];
  const record = await snapshot(asset, "inventory");
  assert.equal(record.graphs[0].nodes, before.length);
  assert.equal((await snapshot(asset, "links")).graphs[0].broken, 0);
  const whole = (await snapshot(asset, "export")).graphs[0];
  assert.match(await readFile(whole.file, "utf8"), /K2Node_CallFunction/);
  const transfer = await snapshot(asset, "transfer", { nodes: selected, target: graph, targetAsset: target });
  assert.equal(transfer.graphs[0].boundary.length, 1);
  assert.equal(transfer.graphs[0].broken, 0);
  const pasted = await call("paste", {
    asset: target, file: transfer.graphs[0].file, save: true, aliases: { first: selected[0] },
    links: [["title:Event BeginPlay.then", "first.execute"]],
  });
  assert.equal(pasted, "saved");
  assert.equal((await snapshot(target, "inventory")).graphs[0].nodes, 5);
  assert.equal((await snapshot(target, "links")).graphs[0].broken, 0);
  const targetRead = await call("read", { path: target, source: "disk", snapshot: true, format: "json" });
  assert.match(JSON.stringify(targetRead), /before/);
  assert.match(JSON.stringify(targetRead), /execute/);

  const selection = { asset, nodes: selected };
  const preview = await call("layout", { ...selection, preview: true }, { label: "layout-preview" });
  assert(preview.moves.length > 0);
  assert.deepEqual(await positions(), before);
  const layout = await call("layout", selection);
  assert.equal(layout.moved, preview.moves.length);
  const after = await positions();
  const expected = new Map(preview.moves.map(([node, x, y]) => [node, [x, y]]));
  for (const old of before) {
    const current = after.find((row) => row.id === old.id);
    assert.deepEqual([current.x, current.y], expected.get(old.id.toLowerCase()) ?? [old.x, old.y]);
  }
  assert.match(await call("layout", { asset, nodes: ["a".repeat(32)] }, { error: true, label: "layout-missing" }), /absent/);
  assert.equal((await bridge.send("undo", {})).undone, 1);
  assert.deepEqual(await positions(), before);
  await call("save", { path: asset });

  const sidecar = saved(target).replace(/\.uasset$/, ".uexp");
  await writeFile(sidecar, "K2 backup sidecar fixture", { flag: "wx" });
  const backupDirectory = join(work, "backup");
  try {
    const backup = await call("backup", { files: [saved(asset), saved(target)], to: backupDirectory });
    assert.equal(backup.files, 3);
    const manifest = JSON.parse(await readFile(backup.manifest, "utf8"));
    for (const file of manifest) {
      assert.match(file.blake3, /^[a-f0-9]{64}$/);
      assert((await readFile(join(backupDirectory, file.file))).equals(await readFile(file.source)));
    }
    assert.match(await call("backup", { files: [saved(asset)], to: backupDirectory },
      { error: true, label: "backup-no-overwrite" }), /exist|183/i);
  } finally {
    const { unlink } = await import("node:fs/promises");
    await unlink(sidecar);
  }
  const old = join(backupDirectory, basename(directory), "BP_Probe.uasset");
  const plan = join(work, "author-plan.json");
  await writeFile(plan, JSON.stringify({
    path: asset, patch: [[graph, [["=", "title:Print String.InString", "after", "before"]]]],
  }));
  const bytesBefore = await readFile(saved(asset));
  await call("author", { file: plan }, { label: "author-preview" });
  assert(bytesBefore.equals(await readFile(saved(asset))), "Preview must preserve saved bytes");
  const change = await call("author", { file: plan, save: true }, { label: "author-save" });
  assert.equal(change, "saved");
  for (const label of ["diff-first", "diff-repeat"]) {
    const diff = await call("diff", { before: old, after: saved(asset), graphs: [graph] }, { label });
    assert.equal(diff.compared, 1);
    assert.equal(diff.changes.length, 1);
    assert.match(JSON.stringify(diff.changes[0]), /after/);
  }
  assert.deepEqual(await call("diff", { before: old, after: old, graphs: [graph] }, { label: "diff-unchanged" }),
    { compared: 1, changes: [] });

  const { setupFile, widgetFile } = await prepareUnrealFixtures(work, directory);
  const python = (file, world) => call("console", { command: `py "${file.replaceAll("\\", "/")}"`, world },
    { label: `setup-${basename(file, ".py")}` });
  const setup = await python(setupFile, "editor");
  assert(!JSON.stringify(setup).includes("Traceback"), JSON.stringify(setup));
  const texture = await call("png", { asset: "/Engine/EngineResources/DefaultTexture.DefaultTexture" });
  await assertPng(texture.path);
  const run = await call("tests", { match: "System.Core.Math", timeoutSeconds: 30 });
  assert(run.passed > 0 && !run.failed && !run.incomplete, JSON.stringify(run));
  state.automation = { passed: run.passed, failed: run.failed };

  const ready = await call("play", { ready: { pawn: true, actor: { class: "FunctionalTest", fields: ["TimeLimit"] } } });
  assert(ready.running && ready.ready && ready.pawn);
  assert.equal(ready.actors[0].fields.TimeLimit, 1);
  const ftest = await call("ftest", { action: "start", waitMs: 15_000 });
  assert(ftest.started && ftest.finished && !ftest.running);
  assert.equal(ftest.passed, 1);
  assert.equal(ftest.failed, 0);
  state.functionalTests = { passed: ftest.passed, failed: ftest.failed };
  const outcome = await call("runtime", { actor: { class: "FunctionalTest", fields: ["Result"] } });
  assert.equal(outcome.actors[0].fields.Result, "Succeeded");
  const noMatch = await call("runtime", { actor: { name: "Missing_K2Port_Actor" }, waitMs: 100 }, { label: "runtime-timeout" });
  assert.equal(noMatch.ready, false);

  const attached = await python(widgetFile, "pie");
  assert(!JSON.stringify(attached).includes("Traceback"), JSON.stringify(attached));
  const runtime = await call("runtime", {
    actor: { class: "FunctionalTest", component: "BillboardComponent", fields: ["bVisible"] },
    widget: { class: "WBP_Probe_C" }, waitMs: 2_000,
  });
  assert(runtime.ready && runtime.widgets[0].visible);
  assert.equal(runtime.actors[0].fields.bVisible, true);
  const series = await call("runtime", {
    widget: { class: "WBP_Probe_C" }, samples: 3, intervalMs: 50,
  }, { label: "runtime-three-samples" });
  assert.deepEqual(series.samples.map((sample) => sample.widgets[0].opacity), [0.75, 0.75, 0.75]);
  const shot = await call("frame", { maxLongEdge: 800 }, { label: "pie-frame", frameImage: true });
  assert(Math.max(shot.width, shot.height) <= 800);
  assert.equal(shot.quality, 50);
  const fullTable = await assertJpeg(shot);
  const region = [25, 30, 20, 20];
  const crop = await call("frame", { region, quality: 90, fileOnly: true }, { label: "pie-frame-crop", frameImage: false });
  assert.equal(crop.quality, 90);
  const cropTable = await assertJpeg(crop);
  assert(!fullTable.equals(cropTable), "JPEG encoder must use the requested quality.");
  const larger = await call("frame", { region: [0, 0, 40, 40], fileOnly: true }, { label: "pie-frame-larger-crop", frameImage: false });
  assert(Math.abs(larger.width - crop.width * 2) <= 3 && Math.abs(larger.height - crop.height * 2) <= 3);
  const scene = await call("frame", { ui: false, region, quality: 1, fileOnly: true }, { label: "pie-scene-crop", frameImage: false });
  assert.equal(scene.quality, 1);
  await assertJpeg(scene);
  await assert.rejects(bridge.send("k2_frame", { region: [90, 0, 20, 100] }), /invalid_frame_region/);
  await assert.rejects(bridge.send("k2_frame", { quality: 101 }), /invalid_frame_quality/);
  state.frame = { editor: editorFrame, full: shot, crop, larger, scene };
  state.log = logPath();
  assert.deepEqual(await call("auto", { action: "stop", waitMs: 5_000 }), { stopped: true });
  assert.deepEqual(await call("runtime", {}), { running: false, ready: false });
  assert.deepEqual(await call("auto", { action: "stop" }, { label: "automation-idle-stop" }), { stopped: true });
  state.ok = true;
} catch (error) {
  state.error = String(error);
  throw error;
} finally {
  await writeFile(resolve(reportArg), JSON.stringify(state, null, 2));
  await client.close();
  await bridge.send("stop_pie", {}).catch(() => undefined);
}

async function prepareUnrealFixtures(work, directory) {
  const fixture = dirname(fileURLToPath(import.meta.url));
  const setupFile = join(work, "setup-probes.py");
  const widgetFile = join(work, "attach-widget.py");
  const source = await readFile(join(fixture, "lib", "editorWorkflowFixture.py"), "utf8");
  for (const [file, action] of [[setupFile, "setup"], [widgetFile, "attach"]]) {
    await writeFile(file, source + `\n${action}(${JSON.stringify(directory)})\n`);
  }
  return { setupFile, widgetFile };
}
