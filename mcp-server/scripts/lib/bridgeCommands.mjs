export function bridgeCommands(source) {
  const comparisons = [...source.matchAll(/Cmd\s*==\s*TEXT\("([a-z0-9_]+)"\)/g)];
  return new Set([...comparisons.map((match) => match[1]), ...workflowHandlers(source).keys()]);
}

export function workflowHandlers(source) {
  const table = source.match(/\bEditorWorkflows\s*=\s*\{([\s\S]*?)\n\s*\};/)?.[1] ?? "";
  return new Map([...table.matchAll(/\{\s*TEXT\("([a-z0-9_]+)"\),\s*(Handle\w+)\s*\}/g)]
    .map(([, command, handler]) => [command, handler]));
}
