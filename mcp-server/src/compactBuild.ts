import { z } from "zod/v4";

const name = z.string().min(1);
export const compactBuildArgs = z.object({
  path: name,
  g: name.optional().describe("Graph, defaults to EventGraph."),
  n: z.array(z.array(name).min(2).max(4)).optional().describe(
    "Nodes [ref,kind,name?,class?]. Kinds: call, event, component, get, branch, broadcast, bind, delegate.",
  ),
  w: z.array(z.tuple([name, name])).optional().describe("Wires [from,to]."),
  v: z.array(z.tuple([name, name, z.unknown()])).optional().describe("Defaults [ref,pin,value]."),
  compile: z.boolean().optional().describe("Default false. Compile and verify with save."),
  report: z.literal("full").optional().describe("Include layout and review details."),
}).strict();

const kinds: Record<string, { type: string; fields: string[]; optional?: string }> = {
  call: { type: "CallFunction", fields: ["functionName"], optional: "className" },
  event: { type: "Event", fields: ["eventName"] },
  component: { type: "AddComponent", fields: ["className"] },
  get: { type: "VariableGet", fields: ["variableName"] },
  branch: { type: "Branch", fields: [] },
  broadcast: { type: "CallDispatcher", fields: ["variableName"] },
  bind: { type: "BindDispatcher", fields: ["variableName"] },
  delegate: { type: "CreateDelegate", fields: ["functionName"] },
};

export function expandCompactBuild({ path, g, n, w, v, compile }: z.infer<typeof compactBuildArgs>) {
  return {
    path,
    graphName: g ?? "EventGraph",
    nodes: n?.map(([ref, kind, ...values]) => {
      if (!Object.hasOwn(kinds, kind)) throw new Error(`Unknown node kind "${kind}" for ${ref}.`);
      const { type, fields, optional } = kinds[kind];
      if (values.length < fields.length || values.length > fields.length + Number(!!optional)) {
        throw new Error(`${ref}: ${kind} needs ${[...fields, ...(optional ? [optional + "?"] : [])].join(", ") || "no extra values"}.`);
      }
      const attributes = values.map((value, i) => [fields[i] ?? optional, value]);
      return { ref, nodeType: type, ...Object.fromEntries(attributes) };
    }),
    connections: w?.map(([from, to]) => ({ from, to })),
    pinDefaults: v?.map(([node, pin, value]) => ({ node, pin, value })),
    compile: compile ?? false,
  };
}
