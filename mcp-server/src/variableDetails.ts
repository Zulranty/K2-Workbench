import { z } from "zod/v4";
import type { BridgeLike } from "./autoLayout.js";

const flag = z.boolean().optional();
const text = z.string().optional();
const range = z.union([z.number(), z.string()]).optional();

export const variableDetails = {
  category: text,
  tooltip: text,
  instanceEditable: flag,
  blueprintReadOnly: flag,
  private: flag,
  exposeOnSpawn: flag,
  exposeToCinematics: flag,
  show3DWidget: flag,
  config: flag,
  transient: flag,
  saveGame: flag,
  advancedDisplay: flag,
  multiLine: flag,
  deprecated: flag,
  deprecationMessage: text,
  uiMin: range,
  uiMax: range,
  clampMin: range,
  clampMax: range,
  units: text,
  bitmask: flag,
  bitmaskEnum: text,
  getOptions: text,
  fieldNotify: flag,
  fieldNotifyTargets: text,
  replication: z.enum(["none", "replicated", "repnotify"]).optional(),
  replicationCondition: text,
};

export type VariableDetails = z.output<z.ZodObject<typeof variableDetails>>;

/** Older add_variable handlers silently discard unfamiliar parameters. Check before any creation. */
export async function checkVariableSupport(bridge: BridgeLike, variables: VariableDetails[]): Promise<void> {
  const keys = Object.keys(variableDetails).filter(key => key !== "category");
  if (!variables.some(variable => keys.some(key => Object.hasOwn(variable, key)))) return;
  if (!(await bridge.send<{ variableDetails?: boolean }>("ping", {})).variableDetails) {
    throw new Error("The running editor lacks Blueprint variable details. Restart Unreal Editor with the updated K2 Workbench plugin.");
  }
}
