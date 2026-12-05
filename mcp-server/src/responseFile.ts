import { createHash, randomUUID } from "node:crypto";
import { mkdir, readFile, rename, rm, writeFile } from "node:fs/promises";
import { join } from "node:path";

type Output = "inline" | "file";
const inlineBudgetBytes = 16_384;

/** Reuse identical local responses and publish new files only after all bytes are written. */
export async function fileBackedReply(
  result: unknown,
  output: Output | undefined,
  directory: () => Promise<string>,
  threshold = inlineBudgetBytes,
): Promise<unknown> {
  if (output === "inline" || !result || typeof result !== "object") return result;
  const reply = result as { isError?: boolean; content?: { type: string; text?: string }[]; structuredContent?: unknown };
  if (reply.isError || reply.structuredContent !== undefined || !Array.isArray(reply.content) ||
      reply.content[0]?.type !== "text" || typeof reply.content[0].text !== "string") {
    return result;
  }
  const body = reply.content[0].text;
  const bytes = Buffer.byteLength(body);
  if (output !== "file" && bytes <= threshold) return result;

  let format = "txt";
  if (body.startsWith("{") || body.startsWith("[")) {
    try { JSON.parse(body); format = "json"; } catch { /* The original payload is plain text. */ }
  }
  try {
    const root = await directory();
    await mkdir(root, { recursive: true, mode: 0o700 });
    const key = createHash("sha256").update(body).digest("hex");
    const file = join(root, `${key}.${format}`);
    const existing = await readFile(file, "utf8").catch((error: NodeJS.ErrnoException) => {
      if (error.code !== "ENOENT") throw error;
      return undefined;
    });
    if (existing !== body) {
      const temp = join(root, `.${randomUUID()}.tmp`);
      try {
        await writeFile(temp, body, { flag: "wx", mode: 0o600 });
        try {
          await rename(temp, file);
        } catch (error) {
          // Another request may have already published the same response, and Windows can refuse
          // to replace its destination while that request is opening or closing the file.
          const published = await readFile(file, "utf8").catch(() => undefined);
          if (published !== body) throw error;
        }
      } finally {
        await rm(temp, { force: true });
      }
    }
    return { ...reply, content: [
      { type: "text", text: JSON.stringify({ file, bytes, format }) },
      ...reply.content.slice(1),
    ] };
  } catch {
    // Keep the original result, including a successful mutation, if local storage is unavailable.
    return output === "file" ? { ...reply, content: [...reply.content, {
      type: "text", text: "Could not write the response to a local file.",
    }] } : result;
  }
}
