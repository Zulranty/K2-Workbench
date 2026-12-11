import { z } from "zod/v4";

export const layoutGuid = z.string().regex(/^(?:[\da-f]{32}|[\da-f]{8}(?:-[\da-f]{4}){3}-[\da-f]{12})$/i);
export const normalizeLayoutId = (id: string): string => id.replaceAll("-", "").toLowerCase();
const coord = z.number().int().min(-1_000_000).max(1_000_000);

export const aiLayoutPlan = z.object({
  base: z.string().regex(/^[\da-f]{40}$/).describe("Graph revision from snapshot mode geometry."),
  rows: z.array(z.object({
    nodes: z.array(layoutGuid).min(1).max(128).describe("Node GUIDs from left to right."),
    label: z.string().trim().min(1).max(80).optional().describe("Group title for the preview."),
    below: layoutGuid.optional().describe("Start below a fixed node or a node in an earlier row."),
    origin: z.tuple([coord, coord]).optional().describe("Preferred row origin instead of below."),
  }).strict()).max(32).optional(),
  near: z.array(z.object({
    node: layoutGuid,
    target: layoutGuid,
    pin: z.string().min(1).max(256).describe("Input pin GUID or exact name on the consumer. Requires a direct data wire."),
  }).strict()).max(128).optional(),
  at: z.array(z.tuple([layoutGuid, coord, coord])).max(128).optional().describe("Exact positions [node,x,y]."),
  fixed: z.array(layoutGuid).max(256).optional().describe("Nodes that must stay where they are."),
}).strict();

type Plan = z.infer<typeof aiLayoutPlan>;
type Pin = [id: string, name: string, direction: "in" | "out", kind: string, x: number, y: number];
type Edge = [source: string, output: string, target: string, input: string];
type Rect = { x: number; y: number; width: number; height: number };
export type GeometryNode = Rect & { id: string; title: string; type?: string; comment?: boolean; pins: Pin[] };
export type LayoutGeometry = { revision: string; positions: GeometryNode[]; edges: Edge[] };
export type PlannedMove = { id: string; x: number; y: number; beforeX: number; beforeY: number };
type LayoutPreview = { moves: PlannedMove[]; groups: (Rect & { label: string })[] };

const columnGap = 64;
const rowGap = 64;
const pinGap = 48;
const clearance = 12;

function overlaps(a: Rect, b: Rect, gap = 0): boolean {
  return a.x < b.x + b.width + gap && a.x + a.width + gap > b.x
    && a.y < b.y + b.height + gap && a.y + a.height + gap > b.y;
}

function contains(outer: Rect, inner: Rect): boolean {
  return outer.x <= inner.x && outer.y <= inner.y
    && outer.x + outer.width >= inner.x + inner.width && outer.y + outer.height >= inner.y + inner.height;
}

export function solveAiLayout(graph: LayoutGeometry, plan: Plan, selection?: string[]): LayoutPreview {
  if (graph.revision !== plan.base) throw new Error("Layout snapshot is stale. Read the graph geometry again.");
  const rows = plan.rows ?? [];
  const near = plan.near ?? [];
  const exact = plan.at ?? [];
  const byId = new Map(graph.positions.map(node => [normalizeLayoutId(node.id), node]));
  const requireNode = (input: string): GeometryNode => {
    const node = byId.get(normalizeLayoutId(input));
    if (!node) throw new Error(`Node ${input} is absent from the layout graph.`);
    return node;
  };
  const fixed = new Set((plan.fixed ?? []).map(id => normalizeLayoutId(requireNode(id).id)));
  const allowed = selection && new Set(selection.map(id => normalizeLayoutId(requireNode(id).id)));
  const requested = [...rows.flatMap(row => row.nodes), ...near.map(item => item.node), ...exact.map(([id]) => id)];
  if (!requested.length || requested.length > 256) throw new Error("Plan placement for 1 to 256 nodes.");
  const movable = new Set<string>();
  for (const input of requested) {
    const node = requireNode(input);
    const id = normalizeLayoutId(node.id);
    if (node.comment || fixed.has(id) || (allowed && !allowed.has(id))) throw new Error(`Node ${input} is fixed or outside the selected area.`);
    if (movable.has(id)) throw new Error(`Node ${input} appears in more than one placement.`);
    movable.add(id);
  }

  const comments = graph.positions.filter(node => node.comment);
  const occupied = new Map([...byId].filter(([id, node]) => !movable.has(id) && !node.comment));
  const placed = new Map<string, Rect>();
  const pinMaps = new Map<string, Map<string, Pin>>();
  const edgesByPair = new Map<string, Edge[]>();
  for (const [source, out, target, input] of graph.edges) {
    const a = normalizeLayoutId(source), b = normalizeLayoutId(target);
    if (!movable.has(a) && !movable.has(b)) continue;
    const key = `${a}:${b}`;
    const edge: Edge = [a, normalizeLayoutId(out), b, normalizeLayoutId(input)];
    const bucket = edgesByPair.get(key);
    if (bucket) bucket.push(edge);
    else edgesByPair.set(key, [edge]);
  }
  function pins(id: string): Map<string, Pin> {
    let found = pinMaps.get(id);
    if (!found) {
      found = new Map(requireNode(id).pins.map(pin => [normalizeLayoutId(pin[0]), pin]));
      pinMaps.set(id, found);
    }
    return found;
  }
  function position(id: string): Rect {
    const key = normalizeLayoutId(id);
    const resolved = placed.get(key);
    if (resolved) return resolved;
    if (movable.has(key)) throw new Error(`Place the anchor node ${id} earlier in the plan.`);
    return requireNode(key);
  }
  function canUseComments(node: GeometryNode, rect: Rect): boolean {
    return comments.every(box => contains(box, node) ? contains(box, rect) : !overlaps(box, rect));
  }
  function record(node: GeometryNode, rect: Rect): void {
    if ([rect.x, rect.y].some(value => !Number.isSafeInteger(value) || Math.abs(value) > 1_000_000)) {
      throw new Error(`Placement of ${node.title} is outside the supported coordinate range.`);
    }
    if (!canUseComments(node, rect)) throw new Error(`Placement of ${node.title} crosses an existing comment box.`);
    placed.set(normalizeLayoutId(node.id), rect);
  }
  for (const [id, x, y] of exact) {
    const node = requireNode(id);
    const rect = { ...node, x, y };
    if ([...occupied.values(), ...placed.values()].some(other => overlaps(rect, other, clearance))) {
      throw new Error(`Exact position for ${node.title} overlaps another node.`);
    }
    record(node, rect);
  }

  const start = requireNode(rows[0]?.nodes[0] ?? requested[0]);
  let nextY = rows[0] ? Math.min(...rows[0].nodes.map(id => requireNode(id).y)) : start.y;
  const groups: LayoutPreview["groups"] = [];
  for (const row of rows) {
    if (row.origin && row.below) throw new Error("A row takes either origin or below.");
    const anchor = row.below && position(row.below);
    let x = row.origin?.[0] ?? (anchor ? anchor.x : start.x);
    let y = 0;
    const line: { node: GeometryNode; rect: Rect }[] = [];
    for (const id of row.nodes) {
      const node = requireNode(id);
      const previous = line.at(-1)?.node;
      if (previous) {
        const from = normalizeLayoutId(previous.id), to = normalizeLayoutId(node.id);
        const exec = (edgesByPair.get(`${from}:${to}`) ?? []).filter(edge => pins(from).get(edge[1])?.[3] === "exec");
        if (exec.length === 1) {
          const output = pins(from).get(exec[0][1]), input = pins(to).get(exec[0][3]);
          if (output && input) y += output[5] - input[5];
        }
      }
      line.push({ node, rect: { x, y, width: node.width, height: node.height } });
      x += node.width + columnGap;
    }
    const top = row.origin?.[1] ?? (anchor ? anchor.y + anchor.height + rowGap : nextY);
    const shift = top - Math.min(...line.map(item => item.rect.y));
    for (const { rect } of line) rect.y += shift;
    const obstacles = [...occupied.values(), ...placed.values()];
    for (;;) {
      let down = 0;
      for (const { node, rect } of line) {
        for (const obstacle of obstacles) {
          if (overlaps(rect, obstacle, clearance)) down = Math.max(down, obstacle.y + obstacle.height + clearance - rect.y);
        }
        for (const box of comments) {
          if (!contains(box, node) && overlaps(rect, box)) down = Math.max(down, box.y + box.height + clearance - rect.y);
        }
      }
      if (!down) break;
      for (const { rect } of line) rect.y += down;
    }
    for (const { node, rect } of line) record(node, rect);
    const bottom = Math.max(...line.map(({ rect }) => rect.y + rect.height));
    nextY = Math.max(nextY, bottom + rowGap);
    if (row.label) {
      const left = line[0].rect.x, groupTop = Math.min(...line.map(({ rect }) => rect.y));
      groups.push({ label: row.label, x: left, y: groupTop, width: x - columnGap - left, height: bottom - groupTop });
    }
  }

  for (const attachment of near) {
    const node = requireNode(attachment.node);
    const from = normalizeLayoutId(node.id), to = normalizeLayoutId(attachment.target);
    const anchor = position(to);
    const matches = (edgesByPair.get(`${from}:${to}`) ?? []).filter(edge => {
      const input = pins(to).get(edge[3]);
      return input && input[2] === "in" && input[3] !== "exec"
        && (edge[3] === normalizeLayoutId(attachment.pin) || input[1] === attachment.pin);
    });
    if (matches.length !== 1) throw new Error(`${node.title} needs one direct data wire to ${attachment.target}.${attachment.pin}.`);
    const input = pins(to).get(matches[0][3]), output = pins(from).get(matches[0][1]);
    if (!input || !output) throw new Error(`Geometry for ${node.title}'s wire is missing.`);
    const preferred = { x: anchor.x - node.width - pinGap, y: anchor.y + input[5] - output[5], width: node.width, height: node.height };
    const obstacles = [...occupied.values(), ...placed.values(), ...comments.filter(box => !contains(box, node))];
    const slots = [-1, 1].map(direction => {
      const rect = { ...preferred };
      for (;;) {
        const hits = obstacles.filter(other => overlaps(rect, other, clearance));
        if (!hits.length) return rect;
        rect.y = direction < 0 ? Math.min(...hits.map(other => other.y - node.height - clearance))
          : Math.max(...hits.map(other => other.y + other.height + clearance));
      }
    }).filter(rect => canUseComments(node, rect));
    slots.sort((a, b) => Math.abs(a.y - preferred.y) - Math.abs(b.y - preferred.y));
    if (!slots[0]) throw new Error(`No free place for ${node.title} near the input within its comment box.`);
    record(node, slots[0]);
  }

  const moves = [...placed].flatMap(([id, rect]) => {
    const before = requireNode(id);
    return before.x === rect.x && before.y === rect.y ? [] : [{ id, x: rect.x, y: rect.y, beforeX: before.x, beforeY: before.y }];
  });
  return { moves, groups };
}
