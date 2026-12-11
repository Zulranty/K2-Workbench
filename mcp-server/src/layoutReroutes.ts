import { normalizeLayoutId, type LayoutGeometry } from "./aiLayout.js";
import { findLayoutWireHits, type LayoutWireHit } from "./layoutIntersections.js";

type Wire = LayoutGeometry["edges"][number];
type Point = [x: number, y: number];
export type Reroute = { wire: Wire; points: Point[] };

const normalizeWire = (wire: Wire): Wire =>
  [normalizeLayoutId(wire[0]), normalizeLayoutId(wire[1]), normalizeLayoutId(wire[2]), normalizeLayoutId(wire[3])];

function modelReroute(graph: LayoutGeometry, reroute: Reroute, index: number) {
  const virtual = reroute.points.map(([x, y], i) => ({
    id: "mcpVirtualKnot" + index + "_" + i,
    x, y, width: 16, height: 16,
    type: "K2Node_Knot", title: "Reroute",
    pins: [["in", "InputPin", "in", "", 0, 8], ["out", "OutputPin", "out", "", 16, 8]] as LayoutGeometry["positions"][number]["pins"],
  }));
  const [from, out, to, input] = reroute.wire;
  const chain: Wire[] = [];
  let previousNode = from, previousPin = out;
  for (const knot of virtual) {
    chain.push([previousNode, previousPin, knot.id, "in"]);
    previousNode = knot.id;
    previousPin = "out";
  }
  chain.push([previousNode, previousPin, to, input]);
  const key = normalizeWire(reroute.wire).join(":");
  return {
    updated: {
      ...graph,
      positions: [...graph.positions, ...virtual],
      edges: [...graph.edges.filter(wire => normalizeWire(wire).join(":") !== key), ...chain],
    },
    virtual: new Set(virtual.map(node => normalizeLayoutId(node.id))),
  };
}

function hitId(hit: LayoutWireHit, wireId: (wire: Wire) => string) {
  const key = wireId(hit.wire);
  if (hit.kind === "wire_node") return "node:" + key + ":" + hit.node;
  return "wire:" + [key, wireId(hit.otherWire)].sort().join("/");
}

function candidatePoints(graph: LayoutGeometry, hit: LayoutWireHit): Point[][] {
  const [from, out, to, input] = hit.wire;
  const source = graph.positions.find(node => normalizeLayoutId(node.id) === from);
  const target = graph.positions.find(node => normalizeLayoutId(node.id) === to);
  const first = source?.pins.find(pin => normalizeLayoutId(pin[0]) === out);
  const last = target?.pins.find(pin => normalizeLayoutId(pin[0]) === input);
  if (!source || !target || !first || !last) return [];
  const left = source.x + first[4], right = target.x + last[4];
  const centerY = (source.y + first[5] + target.y + last[5]) / 2;
  const obstacle = hit.kind === "wire_node" ? graph.positions.find(node => normalizeLayoutId(node.id) === hit.node) : undefined;
  const snap = (value: number) => Math.round(value / 16) * 16;
  const candidates: Point[][] = [];
  for (const direction of [-1, 1]) {
    const baseline = obstacle ? direction < 0 ? obstacle.y : obstacle.y + obstacle.height : centerY;
    for (const offset of [48, 96, 160, 256]) {
      const y = snap(baseline + direction * offset);
      candidates.push([[snap((left + right) / 2), y]]);
      if (obstacle) {
        const a = snap(obstacle.x - 48), b = snap(obstacle.x + obstacle.width + 48);
        candidates.push(right >= left ? [[a, y], [b, y]] : [[b, y], [a, y]]);
      }
    }
  }
  return candidates.filter(points => points.every(([x, y]) =>
    Math.abs(x) <= 1_000_000 && Math.abs(y) <= 1_000_000 && graph.positions.every(node =>
      node.comment || x + 24 <= node.x || node.x + node.width + 8 <= x || y + 24 <= node.y || node.y + node.height + 8 <= y)));
}

export function proposeLayoutReroutes(original: LayoutGeometry, selection?: string[], limit = 6) {
  const scope = selection && new Set(selection.map(normalizeLayoutId));
  const baseline = findLayoutWireHits(original);
  let graph = original;
  const reroutes: Reroute[] = [];
  const aliases = new Map<string, string>();
  const wireId = (wire: Wire) => aliases.get(wire[0]) ?? aliases.get(wire[2]) ?? wire.join(":");
  const selected = (wire: Wire) => !scope || scope.has(wire[0]) || scope.has(wire[2]);
  const attempted = new Set<string>();
  for (const hit of baseline.hits.values()) {
    if (reroutes.length >= limit || attempted.size >= 24) break;
    const finding = hit.kind === "wire_crossing" && !selected(hit.wire) && selected(hit.otherWire)
      ? { ...hit, wire: hit.otherWire, otherWire: hit.wire } : hit;
    const wire = finding.wire;
    const key = wireId(wire);
    const selectedObstacle = finding.kind === "wire_node" && scope?.has(finding.node);
    if (attempted.has(key) || (!selected(wire) && !selectedObstacle)) continue;
    attempted.add(key);
    const old = new Set([...findLayoutWireHits(graph, new Set([wire[0], wire[2]])).hits.values()]
      .filter(hit => wireId(hit.wire) === key || (hit.kind === "wire_crossing" && wireId(hit.otherWire) === key))
      .map(hit => hitId(hit, wireId)));
    if (!old.size) continue;
    for (const points of candidatePoints(graph, finding)) {
      const route = { wire, points };
      const { updated, virtual } = modelReroute(graph, route, reroutes.length);
      const effectiveId = (other: Wire) => virtual.has(other[0]) || virtual.has(other[2]) ? key : wireId(other);
      const hits = findLayoutWireHits(updated, virtual).hits;
      const after = new Set([...hits.values()].map(hit => hitId(hit, effectiveId)));
      if (after.size >= old.size || [...after].some(id => !old.has(id))) continue;
      for (const node of virtual) aliases.set(node, key);
      graph = updated;
      reroutes.push(route);
      break;
    }
  }
  const after = findLayoutWireHits(graph);
  const beforeIds = new Set([...baseline.hits.values()].map(hit => hitId(hit, wire => wire.join(":"))));
  const afterIds = new Set([...after.hits.values()].map(hit => hitId(hit, wireId)));
  const totals = (hits: ReadonlySet<string>) => {
    const nodes = [...hits].filter(hit => hit.startsWith("node:")).length;
    return { throughNodes: nodes, wireCrossings: hits.size - nodes };
  };
  return {
    reroutes,
    before: totals(beforeIds),
    after: totals(afterIds),
    resolved: [...beforeIds].filter(id => !afterIds.has(id)).length,
    added: [...afterIds].filter(id => !beforeIds.has(id)).length,
    findings: [...after.hits.values()].slice(0, 12),
    skippedWires: after.skippedWires,
  };
}
