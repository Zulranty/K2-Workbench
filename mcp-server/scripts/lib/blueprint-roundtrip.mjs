import assert from "node:assert/strict";

/** Compare realized graph semantics, using graph-local names assigned by traversing from BeginPlay. */
async function graphShape(call, path, graphName) {
  const graph = await call("unreal_read_blueprint_summary", { path, graphName });
  const active = graph.nodes.filter((node) => !node.ghost);
  const ids = new Map();
  for (const { id } of active) {
    const node = await call("unreal_read_node_detail", { path, graphName, nodeId: id });
    ids.set(node.id, node);
  }
  const root = [...ids.values()].find((node) => node.type === "K2Node_Event" && /BeginPlay/i.test(node.title.replaceAll(" ", "")));
  assert(root, "Round-trip fixture has an active BeginPlay event");
  const order = [root.id];
  const addresses = new Map([[root.id, 0]]);
  const shape = [];
  for (const id of order) {
    const node = ids.get(id);
    const pins = [...node.pins].sort((a, b) => `${a.direction}:${a.name}`.localeCompare(`${b.direction}:${b.name}`));
    shape.push({
      type: node.type, title: node.title, enabled: node.enabled,
      pins: pins.map(({ name, direction, category, subCategory, isArray, defaultValue, linkedTo }) => ({
        name, direction, category, subCategory, isArray, defaultValue,
        linkedTo: linkedTo.map(({ node, pin }) => {
          assert(ids.has(node), `Link points outside the active graph at ${node}.${pin}`);
          if (!addresses.has(node)) {
            addresses.set(node, order.length);
            order.push(node);
          }
          return [addresses.get(node), pin];
        }),
      })),
    });
  }
  assert.equal(order.length, active.length, "Every active fixture node participates in the comparison");
  return shape;
}

export async function verifyBlueprintRoundtrip(call, original, reconstructed) {
  const graphName = "EventGraph";
  const library = "/Script/Engine.KismetSystemLibrary";
  const nodes = [
    { ref: "entry", nodeType: "Event", eventName: "ReceiveBeginPlay" },
    { ref: "branch", nodeType: "Branch" },
    { ref: "yes", nodeType: "CallFunction", className: library, functionName: "PrintString" },
    { ref: "no", nodeType: "CallFunction", className: library, functionName: "PrintString" },
    { ref: "name", nodeType: "CallFunction", className: library, functionName: "GetGameName" },
  ];
  const connections = [
    { from: "entry.then", to: "branch.execute" },
    { from: "branch.then", to: "yes.execute" },
    { from: "branch.else", to: "no.execute" },
    { from: "name.ReturnValue", to: "yes.InString" },
  ];
  const pinDefaults = [
    { node: "branch", pin: "Condition", value: "false" },
    { node: "no", pin: "InString", value: "DSL round-trip literal" },
  ];
  for (const path of [original, reconstructed]) {
    await call("unreal_create_blueprint", { packagePath: path, parentClass: "Actor" });
  }
  await call("unreal_build_graph", { path: original, graphName, nodes, connections, pinDefaults });
  await call("unreal_save_blueprint", { path: original });
  const before = await graphShape(call, original, graphName);
  assert.equal(before.length, nodes.length);
  assert(before.some((node) => node.pins.some((pin) => pin.defaultValue === "DSL round-trip literal")));
  const dsl = await call("unreal_explain_graph", { path: original, graphName, format: "dsl" });
  assert.equal(dsl.orphaned, 0);
  assert.deepEqual(dsl.warnings, []);
  const built = await call("unreal_build_graph", { path: reconstructed, graphName, dsl: dsl.code });
  assert(built.nodes, JSON.stringify(built));
  await call("unreal_save_blueprint", { path: reconstructed });
  const after = await graphShape(call, reconstructed, graphName);
  assert.deepEqual(after, before);
  return {
    original, reconstructed, nodes: before.length,
    pins: before.reduce((total, node) => total + node.pins.length, 0),
    links: before.reduce((total, node) => total + node.pins.reduce((sum, pin) => sum + (pin.direction === "out" ? pin.linkedTo.length : 0), 0), 0),
  };
}
