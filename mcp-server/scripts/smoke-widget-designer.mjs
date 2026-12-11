import assert from "node:assert/strict";
import { randomUUID } from "node:crypto";
import { access, readFile, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

const [projectArg, port, packageArg, reportArg, mode] = process.argv.slice(2);
assert(projectArg && Number(port) > 1024 && packageArg && reportArg);
const project = resolve(projectArg);
await access(join(dirname(project), ".k2-workbench-benchmark"));
const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(port) });
assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());

if (mode === "reopen") {
  const report = JSON.parse(await readFile(reportArg, "utf8"));
  try {
    assert.equal(report.phase, "saved");
    const tree = await bridge.send("list_widgets", { path: report.path });
    assert.deepEqual(tree.widgets, report.expected);
    const position = await bridge.send("move_widget", { path: report.path, widget: "Next", position: { x: 31.5, y: 42.25 } });
    assert.equal(position.changed, false);
    report.ok = true;
  } finally {
    await writeFile(reportArg, JSON.stringify(report, null, 2));
  }
} else {
  const folder = "K2Designer_" + randomUUID().slice(0, 8);
  const pkg = "/Game/" + folder + "/WBP_Designer";
  const path = pkg + ".WBP_Designer";
  const file = join(dirname(project), "Content", folder, "WBP_Designer.uasset");
  const report = { project, path };
  const client = new Client({ name: "k2-designer-smoke", version: "1" });
  const transport = new StdioClientTransport({
    command: process.execPath, args: [join(resolve(packageArg), "mcp-server/dist/index.js")], stderr: "inherit",
    env: { ...process.env, K2_PROJECT: project, UNREAL_MCP_BRIDGE_PORT: port, UNREAL_MCP_PROFILE: "compact" },
  });

  async function call(op, args = {}, expectedError) {
    const reply = await client.callTool({ name: "k2_call", arguments: { op, args: { path, ...args } } }, undefined, { timeout: 45_000 });
    const text = reply.content.map(part => part.text ?? "").join("\n");
    if (expectedError) {
      assert(reply.isError, text);
      assert.match(text, expectedError);
      return;
    }
    assert(!reply.isError, text);
    return JSON.parse(text);
  }

  const create = packagePath => bridge.send("create_widget_blueprint", { packagePath });
  const add = (name, widgetClass, parent, target = path) => bridge.send("add_widget", { path: target, widgetClass, name, parent });
  const move = (widget, args, expectedError) => call("move-widget", { widget, ...args }, expectedError);
  const remove = (widget, expectedError) => call("remove-widget", { widget }, expectedError);
  const tree = () => bridge.send("list_widgets", { path });
  const children = async parent => (await tree()).widgets.filter(w => w.parent === parent).map(w => w.name);
  const undo = () => bridge.send("undo", { count: 1 });
  try {
    await client.connect(transport);
    const { rootWidget: root } = await create(pkg);
    await add("Left", "VerticalBox", root);
    await add("Right", "VerticalBox", root);
    await add("Holder", "HorizontalBox", "Left");
    await add("Label", "TextBlock", "Holder");
    await add("Next", "TextBlock", "Left");
    await add("Last", "TextBlock", "Left");
    await add("Single", "Border", root);
    await add("Existing", "TextBlock", "Single");
    await bridge.send("save_asset", { path });
    const savedBefore = await readFile(file);
    assert.deepEqual((await call("widget-tree")).widgets, (await tree()).widgets);

    report.phase = "reorder and move";
    assert.equal((await move("Holder", { index: 2 })).index, 2);
    assert.deepEqual(await children("Left"), ["Next", "Last", "Holder"]);
    await undo();
    assert.deepEqual(await children("Left"), ["Holder", "Next", "Last"]);
    await bridge.send("set_widget_property", { path, widget: "Holder", property: "Padding", value: "(Left=9,Top=7,Right=5,Bottom=3)", onSlot: true });
    assert.equal((await move("Holder", { parent: "Right" })).slotClass, "VerticalBoxSlot");
    assert.deepEqual(await children("Right"), ["Holder"]);
    assert.deepEqual(await children("Holder"), ["Label"]);
    await move("Holder", { parent: "Holder" }, /widget_cycle/);
    await move("Right", { parent: "Holder" }, /widget_cycle/);
    await move("Next", { parent: "Single" }, /parent_full/);
    await move("Next", { index: 9 }, /invalid_index/);
    await move("Next", { position: { x: 16, y: 24 } }, /position_requires_canvas/);
    assert.deepEqual(await children("Left"), ["Next", "Last"]);

    report.phase = "position";
    assert.deepEqual((await move("Next", { parent: root, position: { x: 31.5, y: 42.25 } })).position, { x: 31.5, y: 42.25 });
    assert.equal((await move("Next", { position: { x: 31.5, y: 42.25 } })).changed, false);
    await undo();
    assert.deepEqual(await children("Left"), ["Next", "Last"]);
    await move("Next", { parent: root, position: { x: 31.5, y: 42.25 } });

    report.phase = "named slot";
    const hostPkg = "/Game/" + folder + "/WBP_Host";
    const hostPath = hostPkg + ".WBP_Host";
    const host = await create(hostPkg);
    await add("HostContent", "NamedSlot", host.rootWidget, hostPath);
    await bridge.send("compile_blueprint", { path: hostPath });
    await bridge.send("save_asset", { path: hostPath });
    await add("Host", hostPath + "_C", root);
    assert.equal((await move("Last", { parent: "Host", slot: "HostContent" })).slot, "HostContent");
    assert.deepEqual(await children("Host"), ["Last"]);
    await move("Next", { parent: "Host", slot: "HostContent" }, /named_slot_full/);
    await move("Last", { parent: "Left" });
    assert.deepEqual(await children("Left"), ["Last"]);
    assert.deepEqual(await children("Host"), []);

    report.phase = "delete and undo";
    assert.deepEqual((await remove("Holder")).removed.sort(), ["Holder", "Label"]);
    assert(!((await tree()).widgets.some(w => w.name === "Holder" || w.name === "Label")));
    await undo();
    assert.deepEqual(await children("Holder"), ["Label"]);
    assert.deepEqual(await children("Right"), ["Holder"]);
    await remove("Holder");
    await remove("missing", /widget_not_found/);
    assert.deepEqual(await readFile(file), savedBefore);

    report.phase = "root";
    const emptyPkg = "/Game/" + folder + "/WBP_Empty";
    const emptyPath = emptyPkg + ".WBP_Empty";
    const empty = await create(emptyPkg);
    await bridge.send("remove_widget", { path: emptyPath, widget: empty.rootWidget });
    assert.equal((await bridge.send("list_widgets", { path: emptyPath })).count, 0);
    await add("NewRoot", "Overlay", undefined, emptyPath);
    assert.equal((await bridge.send("list_widgets", { path: emptyPath })).root, "NewRoot");

    report.phase = "graph references";
    await add("ReferencedButton", "Button", root);
    assert((await bridge.send("compile_blueprint", { path })).success);
    await bridge.send("build_graph", {
      path, graphName: "EventGraph", compile: true,
      nodes: [{ ref: "reference", nodeType: "VariableGet", variableName: "ReferencedButton" }],
    });
    await remove("ReferencedButton", /widget_in_use/);
    const forced = await call("remove-widget", { widget: "ReferencedButton", force: true });
    assert.deepEqual(forced.removed, ["ReferencedButton"]);
    assert((await bridge.send("compile_blueprint", { path })).success);
    assert.deepEqual(await readFile(file), savedBefore);

    report.phase = "save";
    const result = await bridge.send("save_asset", { path });
    assert(result.saved);
    assert.notDeepEqual(await readFile(file), savedBefore);
    report.expected = (await tree()).widgets;
    report.phase = "saved";
  } catch (error) {
    report.error = String(error);
    throw error;
  } finally {
    await client.close();
    await writeFile(reportArg, JSON.stringify(report, null, 2));
  }
}
