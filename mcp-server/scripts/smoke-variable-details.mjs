import assert from "node:assert/strict";
import { randomUUID } from "node:crypto";
import { access, readFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";

const [projectArg, port, plugin] = process.argv.slice(2);
assert(projectArg && Number(port) > 1024 && plugin,
  "Usage: smoke-variable-details.mjs <fixture.uproject> <port> <K2Workbench>");
const project = resolve(projectArg);
await access(join(dirname(project), ".k2-workbench-benchmark"));
const client = new Client({ name: "variable-details-test", version: "1" });
const transport = new StdioClientTransport({
  command: process.execPath, args: [join(resolve(plugin), "mcp-server/dist/index.js")],
  env: { ...process.env, K2_PROJECT: project, UNREAL_MCP_BRIDGE_PORT: port, UNREAL_MCP_PROFILE: "compact" },
});
const name = "BP_Details_" + randomUUID().slice(0, 8);
const path = "/Game/" + name;
const file = join(dirname(project), "Content", name + ".uasset");
const variableName = "bReady";

async function call(op, args, expectedError) {
  const reply = await client.callTool({ name: "k2_call", arguments: { op, args, output: "inline" } });
  const message = reply.content.map(part => part.text ?? "").join("\n");
  if (expectedError) {
    assert(reply.isError, message);
    assert.match(message, expectedError);
    return;
  }
  assert(!reply.isError, message);
  return JSON.parse(message);
}

const list = async match => (await call("unreal_list_variables", { path, match })).variables;
const update = details => call("unreal_set_variable_details", { path, variableName, ...details });
const patch = async (rows, save = true, error) => {
  const result = await call("patch", { path, patch: [["EventGraph", rows]], save, report: "full" }, error);
  if (!error && save) assert.equal(result.verified, true, JSON.stringify(result));
  return result;
};

try {
  await client.connect(transport);
  assert.equal(resolve((await call("unreal_ping", {})).projectFile).toLowerCase(), project.toLowerCase());
  await call("bp", { packagePath: path, parentClass: "Actor", save: true });
  await call("unreal_add_variable", { path, variableName, type: "bool", defaultValue: "false",
    blueprintReadOnly: true, private: true, category: "State", tooltip: "Ready?" });
  await call("unreal_compile_blueprint", { path });
  const [ready] = await list(variableName);
  assert.equal(ready.blueprintReadOnly, true);
  assert.equal(ready.private, true);
  assert.equal(ready.defaultValue.toLowerCase(), "false");
  assert.equal(ready.tooltip, "Ready?");
  assert.equal((await update({ blueprintReadOnly: true })).changed, false);
  assert.equal((await update({ blueprintReadOnly: false })).changed, true);
  await call("unreal_set_variable_details", { path, variableName, replicationCondition: "OwnerOnly" }, /replication/i);
  const [writable] = await list(variableName);
  assert(!writable.blueprintReadOnly);
  assert.equal(writable.category, "State");
  assert.equal(writable.private, true);
  await call("unreal_add_variable", { path, variableName: "Bad", type: "bool", bitmask: true }, /bitmask/i);
  assert.equal((await list("Bad")).length, 0);
  await call("unreal_set_variable_details", { path, variableName, private: false, multiLine: true }, /multiLine/i);
  assert.equal((await list(variableName))[0].private, true);
  await call("unreal_add_variable", { path, variableName: "Count", type: "int", defaultValue: 3 });
  await call("unreal_set_variable_details", { path, variableName: "Count", clampMax: "10bad" }, /finite/i);
  await call("unreal_set_variable_details", { path, variableName: "Count", units: "invalid-units" }, /units/i);
  await call("unreal_add_variable", { path, variableName: "Label", type: "string", multiLine: false });
  await call("unreal_add_variable", { path, variableName: "Offset", type: "vector", instanceEditable: true });
  await call("unreal_create_function", { path, functionName: "Choices", outputs: [{ name: "ReturnValue", type: "string[]" }] });
  await call("unreal_add_variable", { path, variableName: "Obsolete", type: "int" });
  await call("unreal_save_blueprint", { path });
  const bool = (key, value) => ["variable-meta", variableName, key, String(value)];
  const count = (key, value) => ["variable-meta", "Count", key, String(value)];
  const rows = [
    ["variable-meta", variableName, "blueprintReadOnly", true], bool("access", "public"), bool("instanceEditable", true),
    bool("exposeOnSpawn", true), bool("exposeToCinematics", true), bool("saveGame", true),
    bool("advancedDisplay", true), bool("description", "Visible\nwith tooltip"),
    ["variable-meta", "Count", "uiMin", 1], count("uiMax", 5), count("clampMin", 0), count("clampMax", 10),
    count("bitmaskEnum", "/Script/Engine.EMIDCreationFlags"),
    ["variable-meta", "Label", "getOptions", "Choices"], bool("config", true),
    ["variable-meta", "Obsolete", "deprecated", "true"],
    ["variable-meta", "Obsolete", "deprecationMessage", "Use Count"],
    count("units", "cm"), count("bitmask", true), count("replication", "repnotify"),
    count("replicationCondition", "OwnerOnly"), ["variable-meta", "Offset", "show3DWidget", "true"],
    ["variable-meta", "Label", "multiLine", "true"], ["variable-meta", "Label", "transient", "true"],
  ];
  const before = await readFile(file);
  await patch(rows, false);
  assert.deepEqual(await readFile(file), before);
  const saved = await patch(rows);
  assert.equal(saved.packages.flatMap(pkg => pkg.metadata).length, rows.length);
  assert.equal((await patch(rows)).changed, false);
  assert.equal((await list(variableName))[0].defaultValue.toLowerCase(), "false");
  assert.equal((await list("Count"))[0].repNotify, "OnRep_Count");
  assert.equal((await list("Count"))[0].uiMin, "1");
  await patch([bool("blueprintReadOnly", false), bool("private", "maybe")], true, /true.*false/i);
  assert.equal((await list(variableName))[0].blueprintReadOnly, true);
  const clear = [bool("blueprintReadOnly", false), bool("exposeOnSpawn", false), bool("description", ""),
    count("units", ""), count("bitmask", false), count("bitmaskEnum", ""), count("replication", "none")];
  await patch(clear);
  assert.equal((await patch(clear)).changed, false);
  assert(!(await list(variableName))[0].blueprintReadOnly);
  assert.equal((await list(variableName))[0].defaultValue.toLowerCase(), "false");
  assert(!(await list("Count"))[0].replicationCondition);
  await patch([count("replication", "repnotify")]);
  assert.equal((await list("Count"))[0].repNotify, "OnRep_Count");
  await patch([count("replication", "none")]);
  const widget = "/Game/W_" + name;
  await call("unreal_create_widget_blueprint", { packagePath: widget });
  for (const variableName of ["Amount", "Total"]) {
    await call("unreal_add_variable", { path: widget, variableName, type: "int" });
  }
  await call("unreal_save_blueprint", { path: widget });
  const notify = await call("patch", { path: widget, save: true, report: "full", patch: [["EventGraph", [
    ["variable-meta", "Total", "fieldNotify", "true"], ["variable-meta", "Amount", "fieldNotify", "true"],
    ["variable-meta", "Amount", "fieldNotifyTargets", "Total"],
  ]]] });
  assert.equal(notify.verified, true);
  const scaffold = await call("unreal_scaffold_blueprint", { packagePath: path + "_Scaffold", parentClass: "Actor",
    variables: [{ name: "bConfigured", type: "bool", defaultValue: false, blueprintReadOnly: true, saveGame: true }] });
  assert(scaffold.saved, JSON.stringify(scaffold));
  const created = await call("unreal_list_variables", { path: path + "_Scaffold", match: "bConfigured" });
  assert.equal(created.variables[0].blueprintReadOnly, true);
  assert.equal(created.variables[0].saveGame, true);
  assert.equal(created.variables[0].defaultValue.toLowerCase(), "false");
  console.log("Variable details passed", path);
} finally {
  await client.close();
}
