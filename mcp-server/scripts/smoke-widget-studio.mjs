import assert from "node:assert/strict";
import { execFile, spawn } from "node:child_process";
import { randomUUID } from "node:crypto";
import { once } from "node:events";
import { access, readFile, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { promisify } from "node:util";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

const [projectArg, port, packageArg, reportArg, render] = process.argv.slice(2);
assert(projectArg && Number(port) > 1024 && packageArg && reportArg);
const project = resolve(projectArg);
await access(join(dirname(project), ".k2-workbench-benchmark"));
const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(port) });
assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());

const folder = "K2WidgetStudio_" + randomUUID().slice(0, 8);
const pkg = "/Game/" + folder + "/WBP_Studio";
const path = pkg + ".WBP_Studio";
const file = join(dirname(project), "Content", folder, "WBP_Studio.uasset");
const client = new Client({ name: "k2-designer-studio", version: "1" });
const transport = new StdioClientTransport({
  command: process.execPath, args: [join(resolve(packageArg), "mcp-server/dist/index.js")], stderr: "inherit",
  env: { ...process.env, K2_PROJECT: project, UNREAL_MCP_BRIDGE_PORT: port, UNREAL_MCP_PROFILE: "compact" },
});
const report = { project, path };

async function call(op, args, expectedError) {
  const reply = await client.callTool({ name: "k2_call", arguments: { op, args } }, undefined, { timeout: 60_000 });
  const text = reply.content.map(part => part.text ?? "").join("\n");
  if (expectedError) {
    assert(reply.isError, text);
    assert.match(text, expectedError);
    return text;
  }
  assert(!reply.isError, text);
  return JSON.parse(text);
}
const patch = (steps, mode, capture) => call("widget-patch", { path, steps, mode, capture });
const tree = () => bridge.send("list_widgets", { path });
const inspect = (widget, fields) => bridge.send("k2_widget_inspect", { path, widget, fields });

try {
  await client.connect(transport);
  report.phase = "scaffold";
  const scaffold = await call("unreal_scaffold_widget", {
    packagePath: pkg,
    widgets: [
      { widgetClass: "VerticalBox", name: "Box" },
      { widgetClass: "TextBlock", name: "Title", parent: "Box", properties: { Text: "Initial Title" } },
      { widgetClass: "Button", name: "MainButton", parent: "Box" },
    ],
  });
  assert(scaffold.complete, JSON.stringify(scaffold));
  assert.deepEqual(scaffold.propertiesSet, ["Title.Text"]);

  report.phase = "inspect";
  const initial = await tree();
  const details = await call("widget-inspect", { path, widget: "Title", fields: ["Text", "Padding"] });
  assert.match(details.properties.Text, /Initial Title/);
  assert("Padding" in details.slotProperties);
  assert.equal(details.isVariable, false);
  assert("LayoutData" in (await inspect("Box", ["LayoutData"])).slotProperties);

  report.phase = "preview";
  const oldFile = await readFile(file);
  const propertyOnly = await patch([{ op: "set", widget: "Title", property: "Text", value: "Only this field changes" }]);
  assert(propertyOnly.rolledBack);
  const propertyChange = propertyOnly.changes.find(change => change.widget === "Title").fields.properties;
  assert.deepEqual(Object.keys(propertyChange), ["Text"]);
  const rename = { op: "rename", widget: "Title", name: "Headline" };
  const duplicate = { op: "duplicate", widget: "Box", name: "BoxCopy" };
  const wrap = { op: "wrap", widget: "Headline", name: "Frame", widgetClass: "Border" };
  const set = { op: "set", widget: "Headline", property: "Text", value: "After Layout" };
  const analysis = await patch([rename, wrap, duplicate, set]);
  assert(analysis.rolledBack);
  assert(analysis.changes.some(change => change.widget === "Headline"));
  assert.deepEqual(await tree(), initial);
  assert.deepEqual(await readFile(file), oldFile);

  report.phase = "rollback on failure";
  const failure = await call("widget-patch", {
    path, mode: "apply", steps: [rename, { op: "move", widget: "Box", parent: "Box" }],
  }, /widget_patch_failed.*widget_cycle/s);
  assert.match(failure, /"rolledBack":true/);
  assert.deepEqual(await tree(), initial);
  assert.deepEqual(await readFile(file), oldFile);

  report.phase = "save and verify";
  const originalGraph = await bridge.send("build_graph", {
    path, graphName: "EventGraph", compile: true,
    nodes: [{ ref: "read", nodeType: "VariableGet", variableName: "MainButton" }],
  });
  assert(originalGraph.compile.success);
  const saved = await patch([rename, wrap, duplicate, set, { op: "rename", widget: "MainButton", name: "ConfirmButton" }], "save");
  assert(saved.saved && saved.verified, JSON.stringify(saved));
  assert.notDeepEqual(await readFile(file), oldFile);
  const finalTree = (await tree()).widgets;
  assert.equal(finalTree.find(widget => widget.name === "Headline").parent, "Frame");
  assert.equal(finalTree.find(widget => widget.name === "Frame").parent, "Box");
  assert(finalTree.some(widget => widget.parent === "BoxCopy"));
  assert.match((await inspect("Headline", ["Text"])).properties.Text, /After Layout/);
  assert((await bridge.send("compile_blueprint", { path })).success);
  const snapshot = await bridge.send("read_blueprint_graph_summary", { path, graphName: "EventGraph" });
  assert.match(JSON.stringify(snapshot), /Confirm.?Button/i);

  report.phase = "circular widget class";
  const helperPackage = "/Game/" + folder + "/WBP_CycleProbe";
  const helperPath = helperPackage + ".WBP_CycleProbe";
  await bridge.send("create_widget_blueprint", { packagePath: helperPackage, save: false });
  await bridge.send("add_widget", { path: helperPath, widgetClass: path + "_C", name: "UsesStudio" });
  const beforeCycle = await tree();
  await assert.rejects(bridge.send("add_widget", {
    path, parent: "Box", widgetClass: helperPath + "_C", name: "IndirectCycle",
  }), /widget_class_cycle/i);
  assert.deepEqual(await tree(), beforeCycle);

  report.phase = "locked save";
  const savedBytes = await readFile(file);
  const lockCommand = '$lock = [IO.File]::Open($env:K2_FIXTURE_LOCK, "Open", "Read", "Read"); ' +
    'try { [Console]::WriteLine("locked"); [Console]::ReadLine() | Out-Null } finally { $lock.Dispose() }';
  const locker = spawn("powershell.exe", ["-NoProfile", "-EncodedCommand", Buffer.from(lockCommand, "utf16le").toString("base64")], {
    env: { ...process.env, K2_FIXTURE_LOCK: file }, windowsHide: true,
  });
  const exited = once(locker, "exit");
  try {
    const [opened] = await Promise.race([once(locker.stdout, "data"), exited]);
    assert.match(String(opened), /locked/);
    await assert.rejects(bridge.send("save_asset", { path }), /save_failed/i);
    assert.deepEqual(await readFile(file), savedBytes);
    assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());
  } finally {
    locker.stdin.end();
    await exited;
  }
  await bridge.send("save_asset", { path });

  report.phase = "native compile with changed package";
  const compile = () => promisify(execFile)(join(resolve(packageArg), "Tools/uasset.exe"),
    ["compile", "--project", project, "--no-save", "--timeout", "30", path], { windowsHide: true });
  const matching = await compile();
  assert(JSON.parse(matching.stdout).success, matching.stdout);
  const original = await readFile(file);
  const changed = Buffer.from(original);
  changed[Math.floor(changed.length / 2)] ^= 1;
  await writeFile(file, changed);
  try {
    await assert.rejects(async () => {
      const { stdout } = await compile();
      assert(JSON.parse(stdout).success, stdout);
    }, error => /package_reopen_required/.test(JSON.stringify([error.message, error.stdout, error.stderr])));
    assert.deepEqual(await readFile(file), changed);
    assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());
  } finally {
    await writeFile(file, original);
  }
  assert(JSON.parse((await compile()).stdout).success);

  if (render === "render") {
    report.phase = "design capture";
    const change = { op: "set", widget: "Headline", property: "Text", value: "UNREAL DESIGN PREVIEW" };
    const capture = await patch([change], "preview", [{ width: 320, height: 240 }, { width: 480, height: 320 }]);
    assert(capture.rolledBack);
    const images = capture.beforeImages;
    assert.equal(images.length, 2);
    for (const [index, image] of images.entries()) {
      const before = await readFile(image.path);
      const after = await readFile(capture.afterImages[index].path);
      assert.equal(before.readUInt32BE(16), image.width);
      assert.equal(before.readUInt32BE(20), image.height);
      assert.notDeepEqual(before, after);
    }
    assert.equal((await bridge.send("pie_status", {})).running, false);
    report.beforeImages = images.map(image => image.path);
    report.afterImages = capture.afterImages.map(image => image.path);
  }
  report.ok = true;
} catch (error) {
  report.error = String(error);
  throw error;
} finally {
  await client.close();
  await writeFile(resolve(reportArg), JSON.stringify(report, null, 2));
}
