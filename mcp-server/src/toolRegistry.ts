import type { McpServer, RegisteredTool, ToolCallback } from "@modelcontextprotocol/sdk/server/mcp.js";
import type { CallToolResult, ToolAnnotations } from "@modelcontextprotocol/sdk/types.js";
import { z } from "zod/v4";
import type { RepeatGuard } from "./repeatGuard.js";

type ToolShape = Readonly<Record<string, z.ZodType>>;
type ToolExtra = Parameters<ToolCallback<ToolShape>>[1];

interface ToolConfig<Shape extends ToolShape> {
  inputSchema: Shape;
  title?: string;
  description?: string;
  annotations?: ToolAnnotations;
}

interface RegisteredOperation {
  title: string;
  description: string;
  summary: string;
  group: string;
  schema: z.ZodObject;
  handle: RegisteredTool;
  invoke(args: Record<string, unknown> | undefined, extra: ToolExtra, compactJson?: boolean): Promise<CallToolResult>;
}

interface RegistryOptions {
  include(name: string): boolean;
  group(name: string): string;
  repeatGuard: RepeatGuard;
  suggest(result: CallToolResult, args: unknown): Promise<CallToolResult>;
  error(err: Error): CallToolResult;
}

function strictSchema<Shape extends ToolShape>(toolName: string, shape: Shape) {
  const accepted = Object.keys(shape);
  const named = accepted.length === 0 ? "" : ` It accepts: ${accepted.join(", ")}.`;

  // The same help for a parameter left out as for one spelled wrong.
  //
  // `.strict()` below only covers unknown keys, so misspelling a name produced "not a parameter of
  // unreal_map_system. It accepts: query, maxAssets, depth, detail" while OMITTING a required one
  // produced zod's bare "Required at of" - the caller told least at the moment they know least.
  // unreal_find_orphans called with no arguments answered "Required at of / Required at pairedWith"
  // and nothing else: two names, no types, no list, no example.
  //
  // Two error paths describing the same problem differently is the defect this project keeps
  // finding, and it is the same repair every time: make the two agree.
  //
  // The field is cloned rather than annotated in place. Attaching the message to the schema instance
  // would name whichever tool registered first if two tools ever share one, and that is a wrong
  // answer that reads exactly like a right one.
  const shapeWithRequiredHints = Object.fromEntries(
    Object.entries(shape).map(([key, field]) => {
      const message =
        `${toolName} requires "${key}".${named} ` +
        `Nothing ran - call again with "${key}" set.`;
      const fieldError = field.def.error as z.core.$ZodErrorMap | undefined;
      return [
        key,
        field.clone({
          ...field.def,
          error: (issue: z.core.$ZodRawIssue) => issue.code === "invalid_type" && issue.input === undefined
            ? message
            : fieldError?.(issue),
        }, { parent: true }),
      ];
    })
  );

  const unexpected = accepted.length === 0
    ? `${toolName} takes no parameters.`
    : `not a parameter of ${toolName}.${named} ` +
      `Nothing was filtered or changed by the unrecognised one - call again with the right name.`;
  return z.strictObject(shapeWithRequiredHints as unknown as Shape, {
    error: (issue) => issue.code === "unrecognized_keys" ? unexpected : undefined,
  });
}

/** Register each operation once for SDK calls, discovery and gateway dispatch. */
export function createToolRegistry(server: McpServer, options: RegistryOptions) {
  const operations = new Map<string, RegisteredOperation>();

  function register<Shape extends ToolShape>(
    name: string,
    config: ToolConfig<Shape>,
    handler: (args: z.output<z.ZodObject<Shape>>, extra: ToolExtra, compactJson?: boolean) => CallToolResult | Promise<CallToolResult>,
  ): void {
    if (!options.include(name)) return;
    const schema = strictSchema(name, config.inputSchema);

    async function run(args: z.output<typeof schema>, extra: ToolExtra, compactJson = false): Promise<CallToolResult> {
      if (name === "k2_call") return handler(args, extra);
      if (name === "k2_read_blueprint" || name === "k2_set_pin") return options.suggest(await handler(args, extra), args);

      const { notice } = options.repeatGuard.record(name, args);
      // A repeated summary has always included the named fields and a separate notice.
      const result = await options.suggest(await handler(args, extra, compactJson && !notice), args);
      if (!notice || !Array.isArray(result.content)) return result;
      return { ...result, content: [...result.content, { type: "text", text: notice }] };
    }

    // The SDK validates with the same Zod object as invoke(). Its generic also supports
    // other schema versions, which obscures the output type of our Zod shape.
    const handle = server.registerTool<z.ZodType, typeof schema>(
      name, { ...config, inputSchema: schema }, run as ToolCallback<typeof schema>,
    );
    const firstSentence = (config.description ?? "").split(". ")[0].trim();
    operations.set(name, {
      title: config.title ?? name,
      description: config.description ?? "",
      summary: firstSentence ? (firstSentence.endsWith(".") ? firstSentence : firstSentence + ".") : config.title ?? name,
      group: options.group(name),
      schema,
      handle,
      async invoke(args, extra, compactJson) {
        let parsed: z.output<typeof schema>;
        try {
          parsed = schema.parse(args ?? {});
        } catch (error) {
          const detail = error instanceof Error ? error.message : String(error);
          return options.error(new Error(`bad_args for ${name}: ${detail}`));
        }
        return run(parsed, extra, compactJson);
      },
    });
  }

  return { operations, register };
}
