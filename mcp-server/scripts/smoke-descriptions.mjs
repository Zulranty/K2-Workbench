import assert from "node:assert/strict";
import { randomUUID } from "node:crypto";
import { access, readFile, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

const [projectArg, port, packageArg, reportArg] = process.argv.slice(2);
assert(projectArg && Number(port) > 1024 && packageArg && reportArg,
  "Usage: smoke-descriptions.mjs <fixture.uproject> <port> <packaged K2Workbench> <report.json>");
const project = resolve(projectArg);
await access(join(dirname(project), ".k2-workbench-benchmark"));
const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(port) });
assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());

const folder = "K2Descriptions_" + randomUUID().slice(0, 8);
const asset = "/Game/" + folder + "/BP_Descriptions";
const file = join(dirname(project), "Content", folder, "BP_Descriptions.uasset");
const client = new Client({ name: "k2-description-smoke", version: "1" });
const transport = new StdioClientTransport({
  command: process.execPath, args: [join(resolve(packageArg), "mcp-server/dist/index.js")], stderr: "inherit",
  env: { ...process.env, K2_PROJECT: project, UNREAL_MCP_BRIDGE_PORT: port, UNREAL_MCP_PROFILE: "full" },
});
const report = { project, asset };
const descriptions = (fn, variable) => [
  ["DescribeMe", [["function-meta", "description", fn]]],
  ["EventGraph", [["variable-meta", "Status", "description", variable]]],
];

const visibility = [
  ["DescribeMe", [["function-meta", "category", "UI"], ["function-meta", "access", "public"]]],
  ["EventGraph", [["variable-meta", "Status", "category", "Internal"], ["variable-meta", "Status", "access", "private"]]],
];

async function apply(patch, save = true) {
  const reply = await client.callTool({
    name: "k2_apply_blueprint_patch", arguments: { path: asset, patch, save, report: "full" },
  }, undefined, { timeout: 45_000 });
  const message = reply.content.map(part => part.text ?? "").join("\n");
  assert(!reply.isError, message);
  const result = JSON.parse(message);
  assert(result.success, message);
  return result;
}

async function verifyDescriptions(fn, variable) {
  const result = await apply(descriptions(fn, variable));
  assert.equal(result.verified, true);
  assert.deepEqual(result.packages.flatMap(pkg => pkg.metadata).map(({ kind, field, value }) => [kind, field, value]), [
    ["function", "description", fn], ["variable", "description", variable],
  ]);
  return result;
}

try {
  await client.connect(transport);
  await bridge.send("create_blueprint", { packagePath: asset, parentClass: "/Script/Engine.Actor", save: true });
  await bridge.send("add_variable", { path: asset, variableName: "Status", type: "int" });
  await bridge.send("save_blueprint", { path: asset });
  await apply([["DescribeMe", [["fn"]]]]);

  report.phase = "set";
  await apply(visibility);
  const fn = "R\u00e9sum\u00e9 du statut.\nSecond line.";
  const variable = "Statut actuel.\r\n  \u0421\u0442\u0440\u043e\u043a\u0430";
  await verifyDescriptions(fn, variable);

  report.phase = "case-only replacement";
  const updatedFn = fn.toUpperCase();
  const updatedVariable = variable.toUpperCase();
  await verifyDescriptions(updatedFn, updatedVariable);

  report.phase = "preview and retry";
  const before = await readFile(file);
  await apply(descriptions("Discard this", "Discard this"), false);
  assert.deepEqual(await readFile(file), before);
  const retry = await verifyDescriptions(updatedFn, updatedVariable);
  assert.equal(retry.changed, false);
  assert.deepEqual(await readFile(file), before);

  report.phase = "clear";
  await verifyDescriptions("", "");
  assert.equal((await verifyDescriptions("", "")).changed, false);
  assert.equal((await apply(visibility)).changed, false);
  report.ok = true;
} catch (error) {
  report.error = String(error);
  throw error;
} finally {
  await client.close();
  await writeFile(resolve(reportArg), JSON.stringify(report, null, 2));
}
