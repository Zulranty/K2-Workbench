import assert from "node:assert/strict";
import { randomUUID } from "node:crypto";
import { access, chmod, readFile, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

const [projectArg, port, packageArg, reportArg, render] = process.argv.slice(2);
assert(projectArg && Number(port) > 1024 && packageArg && reportArg);
const project = resolve(projectArg);
await access(join(dirname(project), ".k2-workbench-benchmark"));
const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(port), timeoutMs: 120_000 });
assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());

const folder = "K2MaterialFunctions_" + randomUUID().slice(0, 8);
const base = "/Game/" + folder;
const functionPath = base + "/MF_Scale";
const hostPath = base + "/M_Caller";
const layeredPath = base + "/M_Layered";
const background = base + "/ML_Background";
const foreground = base + "/ML_Foreground";
const blend = base + "/MLB_Mix";
const filename = path => join(dirname(project), "Content", folder, path.split("/").at(-1) + ".uasset");
const client = new Client({ name: "k2-material-functions", version: "1" });
const transport = new StdioClientTransport({
  command: process.execPath, args: [join(resolve(packageArg), "mcp-server/dist/index.js")], stderr: "inherit",
  env: { ...process.env, K2_PROJECT: project, UNREAL_MCP_BRIDGE_PORT: port, UNREAL_MCP_PROFILE: "compact" },
});
const report = { project, base };

async function call(op, args, expectedError) {
  const reply = await client.callTool({ name: "k2_call", arguments: { op, args } }, undefined, { timeout: 120_000 });
  const result = reply.content.map(part => part.text ?? "").join("\n");
  if (expectedError) {
    assert(reply.isError, result);
    assert.match(result, expectedError);
    return;
  }
  assert(!reply.isError, result);
  return JSON.parse(result.split("\nNOTE:")[0]);
}
const inspect = (path, extra) => call("material-inspect", { path, properties: true, ...extra });
const patch = (path, steps, mode, error) => call("material-patch", { path, steps, mode }, error);
const deleteNodes = graph => Object.keys(graph.nodes).map(node => ({ op: "delete", node }));
const findNode = (graph, predicate) => {
  const entry = Object.entries(graph.nodes).find(([, node]) => predicate(node));
  assert(entry, JSON.stringify(graph));
  return entry;
};
const create = async (path, cls, factory) => {
  const name = path.split("/").at(-1);
  const statement = "import unreal; asset = unreal.AssetToolsHelpers.get_asset_tools().create_asset(" +
    JSON.stringify(name) + ", " + JSON.stringify(base) + ", unreal." + cls + ", unreal." + factory +
    '()); assert asset; print("K2_FUNCTION_CREATED")';
  const reply = await bridge.send("run_console_command", { command: "py " + statement, world: "editor" });
  assert(reply.log.some(line => line.includes("K2_FUNCTION_CREATED")), JSON.stringify(reply));
};

try {
  await client.connect(transport);
  report.phase = "function signature and persistence";
  await create(functionPath, "MaterialFunction", "MaterialFunctionFactoryNew");
  const initial = await inspect(functionPath);
  assert.equal(initial.kind, "function");
  const functionSteps = [
    ...deleteNodes(initial),
    { op: "set", properties: { Description: "Scale the input by two" } },
    { op: "add", type: "FunctionInput", ref: "input", properties: { InputName: "Value", InputType: "FunctionInput_Scalar", SortPriority: 3 } },
    { op: "add", type: "Multiply", ref: "scale", properties: { ConstB: 2 } },
    { op: "add", type: "FunctionOutput", ref: "output", properties: { OutputName: "Result" } },
    { op: "connect", from: "input", to: "scale", input: "A" },
    { op: "connect", from: "scale", to: "output", input: 0 },
  ];
  const initialSave = await patch(functionPath, functionSteps, "save");
  assert(initialSave.saved && initialSave.verified, JSON.stringify(initialSave));
  assert.equal(initialSave.shaderStatus, "requires_material");
  const graph = await inspect(functionPath);
  assert.match(graph.settings.Description, /Scale the input/);
  const [inputId, input] = findNode(graph, node => node.port === "input");
  const [outputId, output] = findNode(graph, node => node.port === "output");
  assert.deepEqual([input.name, input.type, input.sortPriority], ["Value", "FunctionInput_Scalar", 3]);
  assert.equal(output.name, "Result");
  assert(output.inputs[0].from);
  const firstFile = await readFile(filename(functionPath));

  report.phase = "preview, rollback and cycle refusal";
  const move = { op: "move", node: inputId, x: -420 };
  assert((await patch(functionPath, [move])).rolledBack);
  await patch(functionPath, [move, { op: "add", type: "FunctionInput", ref: "duplicate", properties: { InputName: "Value" } }],
    "save", /material_function_signature_invalid/);
  await patch(functionPath, [move, { op: "add", type: "MaterialFunctionCall", ref: "recursive", function: functionPath }],
    "apply", /dependency cycle/);
  await patch(functionPath, [move, { op: "delete", node: outputId }, { op: "connect", from: inputId, to: outputId, input: 0 }],
    "apply", /material_patch_failed/);
  assert.deepEqual(await inspect(functionPath), graph);
  assert.deepEqual(await readFile(filename(functionPath)), firstFile);
  await chmod(filename(functionPath), 0o444);
  try {
    await patch(functionPath, [move], "save", /material_save_failed.*(?:file_read_only|checkout_failed)/);
    assert.deepEqual(await inspect(functionPath), graph);
    assert.deepEqual(await readFile(filename(functionPath)), firstFile);
  } finally {
    await chmod(filename(functionPath), 0o666);
  }

  report.phase = "native function call in Material";
  await bridge.send("create_material", { packagePath: hostPath });
  const caller = await patch(hostPath, [
    { op: "add", type: "Constant", ref: "constant", properties: { R: 0.25 } },
    { op: "add", type: "MaterialFunctionCall", ref: "call", function: functionPath },
    { op: "connect", from: "constant", to: "call", input: "Value" },
    { op: "connect", from: "call", input: "BaseColor" },
  ], "save");
  assert(caller.verified);
  assert.equal(caller.shaderStatus, render ? "compiled" : "unavailable");
  const [, originalCall] = findNode(await inspect(hostPath), node => node.function);
  assert.equal(originalCall.function, functionPath + ".MF_Scale");
  assert(originalCall.inputs[0].from);
  const renamed = await patch(functionPath, [{ op: "set", node: inputId, properties: { InputName: "Amount" } }], "save");
  assert(renamed.verified);
  const [, renamedCall] = findNode(await inspect(hostPath), node => node.function);
  assert.deepEqual([renamedCall.inputs[0].name, renamedCall.inputs[0].from], ["Amount", originalCall.inputs[0].from]);

  report.phase = "Material Layer and Blend assets";
  for (const [path, color] of [[background, "(R=1,G=0,B=0,A=1)"], [foreground, "(R=0,G=0,B=1,A=1)"]]) {
    await create(path, "MaterialFunctionMaterialLayer", "MaterialFunctionMaterialLayerFactory");
    const layer = await inspect(path);
    assert.equal(layer.kind, "layer");
    assert((await patch(path, [
      ...deleteNodes(layer),
      { op: "add", type: "Constant3Vector", ref: "color", properties: { Constant: color } },
      { op: "add", type: "MakeMaterialAttributes", ref: "attributes" },
      { op: "add", type: "FunctionOutput", ref: "output", properties: { OutputName: "Attributes" } },
      { op: "connect", from: "color", to: "attributes", input: 0 },
      { op: "connect", from: "attributes", to: "output", input: 0 },
    ], "save")).verified);
  }
  await create(blend, "MaterialFunctionMaterialLayerBlend", "MaterialFunctionMaterialLayerBlendFactory");
  const blendGraph = await inspect(blend);
  assert.equal(blendGraph.kind, "blend");
  assert((await patch(blend, [
    ...deleteNodes(blendGraph),
    { op: "add", type: "FunctionInput", ref: "bottom", properties: { InputName: "Bottom", InputType: "FunctionInput_MaterialAttributes", SortPriority: 0 } },
    { op: "add", type: "FunctionInput", ref: "top", properties: { InputName: "Top", InputType: "FunctionInput_MaterialAttributes", SortPriority: 1 } },
    { op: "add", type: "BlendMaterialAttributes", ref: "mix" },
    { op: "add", type: "Constant", ref: "alpha", properties: { R: 0.5 } },
    { op: "add", type: "FunctionOutput", ref: "output", properties: { OutputName: "Attributes" } },
    { op: "connect", from: "bottom", to: "mix", input: 0 },
    { op: "connect", from: "top", to: "mix", input: 1 },
    { op: "connect", from: "alpha", to: "mix", input: 2 },
    { op: "connect", from: "mix", to: "output", input: 0 },
  ], "save")).verified);

  report.phase = "default layer stack edits";
  await bridge.send("create_material", { packagePath: layeredPath });
  const createStack = await patch(layeredPath, [
    { op: "set", properties: { bUseMaterialAttributes: true } },
    { op: "add", type: "MaterialAttributeLayers", ref: "stack" },
    { op: "layer", node: "stack", action: "set", index: 0, layer: background },
    { op: "layer", node: "stack", action: "append", layer: foreground, blend, name: "Tint" },
    { op: "layer", node: "stack", action: "append", layer: background, blend, name: "Hidden", visible: false },
    { op: "connect", from: "stack", input: "MaterialAttributes" },
  ], "save");
  assert(createStack.verified);
  const layered = await inspect(layeredPath);
  const [stackId, stack] = findNode(layered, node => node.layers);
  assert.deepEqual(stack.layers.map(layer => layer.layer.split(".")[0]), [background, foreground, background]);
  assert.equal(stack.layers[1].blend.split(".")[0], blend);
  assert.equal(stack.layers[2].visible, false);
  assert(stack.layers[1].guid && stack.layers[2].guid);
  const stackFile = await readFile(filename(layeredPath));
  const layerStep = (action, args) => ({ op: "layer", node: stackId, action, ...args });
  const reorder = layerStep("move", { index: 2, toIndex: 1 });
  await patch(layeredPath, [reorder, layerStep("set", { index: 2, layer: blend })], "save", /Expected a Material Layer/);
  await patch(layeredPath, [layerStep("remove", { index: 0 })], "preview", /background/);
  assert.deepEqual(await inspect(layeredPath), layered);
  assert.deepEqual(await readFile(filename(layeredPath)), stackFile);
  assert((await patch(layeredPath, [reorder], "save")).verified);
  const reordered = (await inspect(layeredPath, { nodeId: stackId })).layers;
  assert.deepEqual(reordered.map(layer => [layer.guid, layer.visible]), [stack.layers[0], stack.layers[2], stack.layers[1]].map(layer => [layer.guid, layer.visible]));
  const remove = layerStep("remove", { index: 1 });
  assert((await patch(layeredPath, [remove], "save")).verified);
  assert.equal((await inspect(layeredPath, { nodeId: stackId })).layers.length, 2);

  if (render) {
    report.phase = "live Material Function editor";
    const savedGraph = await readFile(filename(functionPath));
    await bridge.send("run_console_command", {
      command: 'py import unreal; unreal.get_editor_subsystem(unreal.AssetEditorSubsystem).open_editor_for_assets([unreal.load_asset("' + functionPath + '")])',
      world: "editor",
    });
    const opened = await inspect(functionPath);
    assert(opened.editorPreview);
    const [multiply] = findNode(opened, node => node.class === "MaterialExpressionMultiply");
    const openSteps = [
      move,
      { op: "add", type: "Constant", ref: "factor", properties: { R: 0.75 } },
      { op: "connect", from: "factor", to: multiply, input: "B" },
    ];
    assert((await patch(functionPath, openSteps)).rolledBack);
    assert.deepEqual(await inspect(functionPath), opened);
    await patch(functionPath, openSteps, "apply");
    assert.equal((await inspect(functionPath, { nodeId: inputId })).x, -420);
    const live = await inspect(functionPath);
    const [factor] = findNode(live, node => node.class === "MaterialExpressionConstant");
    assert.equal(live.nodes[multiply].inputs[1].from, factor);
    assert.deepEqual(await readFile(filename(functionPath)), savedGraph);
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
