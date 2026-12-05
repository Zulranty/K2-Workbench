import assert from "node:assert/strict";
import { access, mkdir, readFile, writeFile } from "node:fs/promises";
import { randomUUID } from "node:crypto";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { setTimeout as delay } from "node:timers/promises";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { UnrealBridgeClient } from "../dist/bridgeClient.js";

const [projectArg, portArg, packageArg, reportArg] = process.argv.slice(2);
assert(projectArg && Number(portArg) > 1024 && packageArg && reportArg,
  "Usage: smoke-virtual-input.mjs <fixture.uproject> <port> <packaged K2Workbench> <report.json>");
const cursorTolerance = Number(process.env.K2_FIXTURE_CURSOR_TOLERANCE ?? 0);
assert(Number.isInteger(cursorTolerance) && cursorTolerance >= 0 && cursorTolerance <= 10);
const project = resolve(projectArg);
const root = dirname(project);
await access(join(root, ".k2-workbench-benchmark"));
const bridge = new UnrealBridgeClient({ host: "127.0.0.1", port: Number(portArg) });
assert.equal(resolve((await bridge.send("ping", {})).projectFile).toLowerCase(), project.toLowerCase());
const client = new Client({ name: "k2-virtual-input-fixture", version: "1" });
const transport = new StdioClientTransport({
  command: process.execPath, args: [join(resolve(packageArg), "mcp-server/dist/index.js")], stderr: "inherit",
  env: { ...process.env, K2_PROJECT: project, UNREAL_MCP_BRIDGE_PORT: portArg, UNREAL_MCP_PROFILE: "compact" },
});
const id = randomUUID().slice(0, 8);
const directory = `/Game/K2VirtualInput_${id}`;
const level = `${directory}/L_VirtualInput`;
const evidence = join(root, "Saved", `K2VirtualInput_${id}`);
await mkdir(evidence, { recursive: true });
const report = { project, evidence, calls: [] };
const script = await readFile(join(dirname(fileURLToPath(import.meta.url)), "lib", "virtualInputFixture.py"), "utf8");

async function call(op, args, expectedError) {
  const start = performance.now();
  const reply = await client.callTool({ name: "k2_call", arguments: { op, args } }, undefined, { timeout: 30_000 });
  const text = reply.content.map((part) => part.text ?? "").join("\n");
  report.calls.push({ op, ms: Math.round(performance.now() - start), reply: text });
  if (expectedError) {
    assert(reply.isError, text);
    assert.match(text, expectedError);
    return text;
  }
  assert(!reply.isError, text);
  return JSON.parse(text);
}

async function python(name, data) {
  const file = join(evidence, `${name}.py`);
  await writeFile(file, data);
  const result = await bridge.send("run_console_command", {
    command: `py "${file.replaceAll("\\", "/")}"`, world: "pie",
  });
  assert(!JSON.stringify(result).includes("Traceback"), JSON.stringify(result));
}

async function samples(label) {
  const file = join(evidence, `${label}.json`);
  await python(label, `import builtins\nbuiltins.k2_input_fixture.save(${JSON.stringify(file)}, True)\n`);
  return JSON.parse(await readFile(file, "utf8"));
}

try {
  await client.connect(transport);
  await call("input", { actions: [{ op: "press", key: "Q" }] }, /PIE player/);
  await bridge.send("create_level", { packagePath: level });
  await bridge.send("open_level", { path: level });
  await call("play", { viewport: process.env.K2_FIXTURE_PIE_WINDOW !== "separate", ready: {} });

  await python("attach", script + "\nimport builtins\nbuiltins.k2_input_fixture = VirtualInputFixture()\n");
  const start = await samples("initial");
  assert(start.samples.length > 0);
  assert.notEqual(start.samples.at(-1).foregroundPid, start.pid, "Fixture must run in a background editor.");
  assert(start.samples.at(-1).foregroundPid > 0, "A foreground window must exist for this test.");
  await delay(350);
  const idle = await samples("idle");

  const jsonFile = join(evidence, "game-input.json");
  await writeFile(jsonFile, JSON.stringify({ actions: [
    { op: "set", x: 40, y: 30 },
    { op: "moveBy", dx: 50, dy: 28, ms: 320 },
    { op: "wait", ms: 80 },
    { op: "press", key: "Q", ms: 175 },
    { op: "click", ms: 110 },
  ] }));
  const game = await call("input", { file: jsonFile });
  assert.equal(game.state, "done");
  assert.equal(game.completed, 5);
  assert.deepEqual(game.mouse, [90, 58]);
  assert(game.ms >= 685, JSON.stringify(game));
  const gameplay = await samples("gameplay");
  assert(gameplay.samples.some((s) => s.q && s.pieMouse?.[0] === 90 && s.pieMouse?.[1] === 58));
  assert(gameplay.samples.some((s) => s.left));
  assert.equal(gameplay.samples.at(-1).q, false);
  assert.equal(gameplay.samples.at(-1).left, false);
  const moving = new Set(gameplay.samples.filter((s) => s.pieMouse?.[0] > 40 && s.pieMouse?.[0] < 90)
    .map((s) => s.pieMouse[0]));
  assert(moving.size >= 2, "Smooth movement must be observable at intermediate coordinates.");

  const active = await call("input", { actions: [{ op: "down", key: "Q" }, { op: "wait", ms: 2500 }], waitMs: 0 });
  for (let attempt = 0; attempt < 20; ++attempt) {
    const status = await call("input", { action: "status", id: active.id });
    if (status.completed === 1) break;
    await delay(50);
  }
  assert.equal((await call("input", { action: "stop", id: active.id })).state, "cancelled");
  await delay(150);
  const stopped = await samples("cancelled");
  assert(stopped.samples.some((s) => s.q));
  assert.equal(stopped.samples.at(-1).q, false);

  await call("input", { actions: [{ op: "press", key: "XYZ_Internal_Not_A_Key" }] }, /digital key/);
  const [x, y] = [160, 165];
  const move = await call("input", { target: "ui", actions: [{ op: "move", x, y, ms: 125 }] });
  assert.equal(move.state, "done");
  const clicked = await call("input", { target: "ui", actions: [{ op: "click" }] });
  assert.equal(clicked.state, "done");
  assert.deepEqual(clicked.mouse, [x, y]);
  const ui = await samples("ui");
  assert.equal(ui.samples.at(-1).uiClicks, 1, JSON.stringify({ clicked, ui: ui.samples.at(-1) }));
  assert(ui.samples.every((s) => !s.left), "The widget click should leave the gameplay button state clear.");
  const pressed = await call("input", { target: "ui", actions: [{ op: "press", key: "SpaceBar" }] });
  assert.equal(pressed.state, "done");
  const keyboard = await samples("ui-keyboard");
  assert.equal(keyboard.samples.at(-1).uiClicks, 2, JSON.stringify({ pressed, ui: keyboard.samples.at(-1) }));
  const allSamples = [...idle.samples, ...gameplay.samples, ...stopped.samples, ...ui.samples, ...keyboard.samples];
  const first = idle.samples[0];
  const drift = (sample) => Math.max(...sample.osCursor.map((coordinate, axis) => Math.abs(coordinate - first.osCursor[axis])));
  const idleDrift = Math.max(...idle.samples.map(drift));
  const playbackDrift = Math.max(...allSamples.map(drift));
  report.checks = { gameplay, stopped, ui, keyboard, desktop: {
    fixture: start.pid, foreground: first.foregroundPid, cursor: first.osCursor, clip: first.osClip,
    samples: allSamples.length, idleDrift, playbackDrift, cursorTolerance,
  } };
  for (const sample of allSamples) {
    assert.deepEqual(sample.osClip, first.osClip, "Desktop cursor clipping changed.");
    assert.equal(sample.foregroundPid, first.foregroundPid, "The foreground process changed.");
  }
  assert.notEqual(first.foregroundPid, start.pid, "Fixture must stay in the background after it settles.");
  assert(playbackDrift <= cursorTolerance, `Desktop cursor drift: ${playbackDrift}px, idle: ${idleDrift}px.`);
  await python("cleanup", "import builtins\nbuiltins.k2_input_fixture.stop()\ndel builtins.k2_input_fixture\n");
  await call("stop", {});
  report.ok = true;
} catch (error) {
  report.error = String(error);
  await python("cleanup", "import builtins\nif hasattr(builtins, 'k2_input_fixture'):\n    builtins.k2_input_fixture.stop()\n    del builtins.k2_input_fixture\n").catch(() => undefined);
  throw error;
} finally {
  await writeFile(resolve(reportArg), JSON.stringify(report, null, 2));
  await client.close();
  await bridge.send("stop_pie", {}).catch(() => undefined);
}
