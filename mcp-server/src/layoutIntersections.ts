import { normalizeLayoutId, type LayoutGeometry, type PlannedMove } from "./aiLayout.js";

type Point = { x: number; y: number };
type Bounds = { left: number; top: number; right: number; bottom: number };
type Segment = { a: Point; b: Point; bounds: Bounds };
type WireId = LayoutGeometry["edges"][number];
type Average = { count: number; total: number };
type Wire = { id: WireId; start: Point; end: Point; bounds: Bounds; segments: Segment[] };
export type LayoutWireHit =
  | { kind: "wire_node"; wire: WireId; node: string; at: [number, number] }
  | { kind: "wire_crossing"; wire: WireId; otherWire: WireId; at: [number, number] };

const maxFindings = 12;
const knotType = "K2Node_Knot";
const endpointRadiusSquared = 4;

function bounds(a: Point, b: Point): Bounds {
  return { left: Math.min(a.x, b.x), top: Math.min(a.y, b.y), right: Math.max(a.x, b.x), bottom: Math.max(a.y, b.y) };
}

function overlaps(a: Bounds, b: Bounds): boolean {
  return a.left <= b.right && b.left <= a.right && a.top <= b.bottom && b.top <= a.bottom;
}

function midpoint(a: Point, b: Point): Point {
  return { x: (a.x + b.x) / 2, y: (a.y + b.y) / 2 };
}

function distanceSquared(a: Point, b: Point): number {
  return (a.x - b.x) ** 2 + (a.y - b.y) ** 2;
}

function distanceToSegmentSquared(p: Point, a: Point, b: Point): number {
  const dx = b.x - a.x, dy = b.y - a.y;
  const lengthSquared = dx * dx + dy * dy;
  if (!lengthSquared) return distanceSquared(p, a);
  const t = Math.max(0, Math.min(1, ((p.x - a.x) * dx + (p.y - a.y) * dy) / lengthSquared));
  return distanceSquared(p, { x: a.x + t * dx, y: a.y + t * dy });
}

function flatten(a: Point, b: Point, c: Point, d: Point, segments: Segment[], depth = 0): void {
  if (depth >= 9 || Math.max(distanceToSegmentSquared(b, a, d), distanceToSegmentSquared(c, a, d)) <= 1) {
    segments.push({ a, b: d, bounds: bounds(a, d) });
    return;
  }
  const ab = midpoint(a, b), bc = midpoint(b, c), cd = midpoint(c, d);
  const left = midpoint(ab, bc), right = midpoint(bc, cd), split = midpoint(left, right);
  flatten(a, ab, left, split, segments, depth + 1);
  flatten(split, right, cd, d, segments, depth + 1);
}

function makeWire(id: WireId, start: Point, end: Point, reverseStart: boolean, reverseEnd: boolean): Wire {
  // Blueprint draws a Hermite spline with horizontal tangents from Graph Editor's default settings.
  const dx = end.x - start.x, dy = Math.abs(end.y - start.y);
  const tangent = dx >= 0 ? Math.min(dx, 1000) + Math.min(dy, 1000)
    : 2 * Math.min(-dx, 200) + 1.5 * Math.min(dy, 200);
  const b = { x: start.x + (reverseStart ? -tangent : tangent) / 3, y: start.y };
  const c = { x: end.x - (reverseEnd ? -tangent : tangent) / 3, y: end.y };
  const segments: Segment[] = [];
  flatten(start, b, c, end, segments);
  return { id, start, end, segments, bounds: {
    left: Math.min(start.x, b.x, c.x, end.x), right: Math.max(start.x, b.x, c.x, end.x),
    top: Math.min(start.y, end.y), bottom: Math.max(start.y, end.y),
  } };
}

function segmentThroughNode({ a, b }: Segment, box: Bounds): Point | undefined {
  let start = 0, end = 1;
  for (const [origin, delta, low, high] of [[a.x, b.x - a.x, box.left, box.right], [a.y, b.y - a.y, box.top, box.bottom]]) {
    if (!delta) {
      if (origin <= low || origin >= high) return;
      continue;
    }
    const first = (low - origin) / delta, last = (high - origin) / delta;
    start = Math.max(start, Math.min(first, last));
    end = Math.min(end, Math.max(first, last));
    if (start >= end) return;
  }
  const t = (start + end) / 2;
  return { x: a.x + t * (b.x - a.x), y: a.y + t * (b.y - a.y) };
}

function segmentCrossing(left: Segment, right: Segment): Point | undefined {
  const ax = left.b.x - left.a.x, ay = left.b.y - left.a.y;
  const bx = right.b.x - right.a.x, by = right.b.y - right.a.y;
  const determinant = ax * by - ay * bx;
  if (Math.abs(determinant) < 1e-8) return;
  const x = right.a.x - left.a.x, y = right.a.y - left.a.y;
  const t = (x * by - y * bx) / determinant, u = (x * ay - y * ax) / determinant;
  if (t >= 0 && t <= 1 && u >= 0 && u <= 1) return { x: left.a.x + t * ax, y: left.a.y + t * ay };
}

function wireCrossing(a: Wire, b: Wire): Point | undefined {
  for (const first of a.segments) {
    if (!overlaps(first.bounds, b.bounds)) continue;
    for (const second of b.segments) {
      if (!overlaps(first.bounds, second.bounds)) continue;
      const point = segmentCrossing(first, second);
      if (point && [a.start, a.end, b.start, b.end].every(endpoint => distanceSquared(point, endpoint) > endpointRadiusSquared)) return point;
    }
  }
}

function collectHits(graph: LayoutGeometry, moves: ReadonlyMap<string, PlannedMove>, focus?: ReadonlySet<string>) {
  const nodes = new Map(graph.positions.map(node => {
    const id = normalizeLayoutId(node.id);
    const move = moves.get(id);
    return [id, { ...node, x: move?.x ?? node.x, y: move?.y ?? node.y, pins: new Map(node.pins.map(pin => [normalizeLayoutId(pin[0]), pin])) }];
  }));
  const obstacles = [...nodes].filter(([, node]) => !node.comment && node.type !== knotType && node.width > 2 && node.height > 2)
    .map(([id, node]) => ({ id, left: node.x + 1, top: node.y + 1, right: node.x + node.width - 1, bottom: node.y + node.height - 1 }))
    .sort((a, b) => a.left - b.left);
  const knotInputs = new Map<string, Average>(), knotOutputs = new Map<string, Average>();
  function accumulate(entries: Map<string, Average>, id: string, value: number): void {
    const current = entries.get(id) ?? { count: 0, total: 0 };
    current.count++;
    current.total += value;
    entries.set(id, current);
  }
  let skippedWires = 0;
  const wires: { id: WireId; start: Point; end: Point }[] = [];
  for (const edge of graph.edges) {
    const id: WireId = [normalizeLayoutId(edge[0]), normalizeLayoutId(edge[1]), normalizeLayoutId(edge[2]), normalizeLayoutId(edge[3])];
    const [from, out, to, input] = id;
    const source = nodes.get(from), target = nodes.get(to);
    const a = source?.pins.get(out), b = target?.pins.get(input);
    if (!source || !target || !a || !b) {
      if (!focus || focus.has(from) || focus.has(to)) skippedWires++;
      continue;
    }
    const start = { x: source.x + a[4], y: source.y + a[5] }, end = { x: target.x + b[4], y: target.y + b[5] };
    wires.push({ id, start, end });
    if (target.type === knotType) accumulate(knotInputs, to, start.x);
    if (source.type === knotType) accumulate(knotOutputs, from, end.x);
  }
  const reversed = new Set<string>();
  for (const [id, node] of nodes) {
    if (node.type !== knotType) continue;
    const before = knotInputs.get(id), after = knotOutputs.get(id);
    const center = node.x + node.width / 2;
    if ((after ? after.total / after.count : center) < (before ? before.total / before.count : center)) reversed.add(id);
  }
  const curves = wires.map(({ id, start, end }) => makeWire(id, start, end, reversed.has(id[0]), reversed.has(id[2])))
    .sort((a, b) => a.bounds.left - b.bounds.left);
  const hits = new Map<string, LayoutWireHit>();
  const selectedWire = (wire: Wire) => !focus || focus.has(wire.id[0]) || focus.has(wire.id[2]);
  const location = ({ x, y }: Point): [number, number] => [Math.round(x), Math.round(y)];
  for (let i = 0; i < curves.length; i++) {
    const wire = curves[i];
    const key = wire.id.join(":");
    const selected = selectedWire(wire);
    for (const node of obstacles) {
      if (node.left > wire.bounds.right) break;
      if (node.id === wire.id[0] || node.id === wire.id[2] || (!selected && !focus?.has(node.id)) || !overlaps(node, wire.bounds)) continue;
      for (const segment of wire.segments) {
        if (!overlaps(segment.bounds, node)) continue;
        const crossing = segmentThroughNode(segment, node);
        if (!crossing) continue;
        hits.set(`n:${key}:${node.id}`, { kind: "wire_node", wire: wire.id, node: node.id, at: location(crossing) });
        break;
      }
    }
    for (let j = i + 1; j < curves.length; j++) {
      const other = curves[j];
      if (other.bounds.left > wire.bounds.right) break;
      if ((!selected && !selectedWire(other)) || !overlaps(wire.bounds, other.bounds)) continue;
      const crossing = wireCrossing(wire, other);
      if (!crossing) continue;
      const otherKey = other.id.join(":");
      hits.set(`w:${[key, otherKey].sort().join("/")}`, { kind: "wire_crossing", wire: wire.id, otherWire: other.id, at: location(crossing) });
    }
  }
  return { hits, skippedWires };
}

export function findLayoutWireHits(graph: LayoutGeometry, scope?: ReadonlySet<string>) {
  return collectHits(graph, new Map(), scope);
}

export function reviewLayoutWires(graph: LayoutGeometry, moves?: PlannedMove[], selection?: string[]) {
  const byId = new Map((moves ?? []).map(move => [normalizeLayoutId(move.id), move]));
  // A move can put an unrelated wire through the moved node, so scope both ends of each test.
  const focus = byId.size ? new Set(byId.keys()) : selection && new Set(selection.map(normalizeLayoutId));
  if (byId.size && focus) {
    const knots = new Set(graph.positions.filter(node => node.type === knotType).map(node => normalizeLayoutId(node.id)));
    for (const [source, , target] of graph.edges) {
      const a = normalizeLayoutId(source), b = normalizeLayoutId(target);
      if (byId.has(a) && knots.has(b)) focus.add(b);
      if (byId.has(b) && knots.has(a)) focus.add(a);
    }
  }
  const before = byId.size ? collectHits(graph, new Map(), focus).hits : undefined;
  const { hits, skippedWires } = collectHits(graph, byId, focus);
  const findings = [...hits].map(([key, hit]) => ({ ...hit, status: before && !before.has(key) ? "new" as const : "existing" as const }));
  findings.sort((a, b) => Number(b.status === "new") - Number(a.status === "new") || Number(b.kind === "wire_node") - Number(a.kind === "wire_node"));
  return {
    throughNodes: findings.filter(hit => hit.kind === "wire_node").length,
    wireCrossings: findings.filter(hit => hit.kind === "wire_crossing").length,
    ...(moves && {
      added: findings.filter(hit => hit.status === "new").length,
      resolved: before ? [...before.keys()].filter(key => !hits.has(key)).length : 0,
    }),
    skippedWires,
    findings: findings.slice(0, maxFindings),
    omitted: Math.max(0, findings.length - maxFindings),
  };
}
