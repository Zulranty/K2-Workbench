# K2 Workbench usage guide

See the [quick start](../README.md) for installation and MCP registration. JSON examples below are arguments to `k2_call`.

## Project and editor selection

Set `K2_PROJECT` to the full `.uproject` path to bind the MCP server to a project, including for offline reads. To run several editors, pass a different `-K2WorkbenchPort=<port>` to each editor and set `UNREAL_MCP_BRIDGE_PORT` on the corresponding MCP server. Use `-EnablePlugins=K2Workbench` to enable the plugin for a single editor launch.

## Read and edit

The default `compact` MCP profile exposes one tool, `k2_call`. Read a Blueprint with the `read` operation.

```json
{"op":"read","args":{"path":"/Game/BP_Example"}}
```

Pass `{"op":"read"}` to get its description and exact input schema. Pass `{"match":"widget"}` to find operations by name, group or description. An empty object lists the common aliases and available groups. To execute a no-argument operation such as `unreal_ping`, pass `{"op":"unreal_ping","args":{}}`. The MCP tool list stays fixed as you use the gateway.

Set `UNREAL_MCP_PROFILE=search` in the MCP server config for standalone tools such as `k2_read_blueprint` and `k2_set_pin`. An explicit profile in an existing client config still takes precedence.

- `source: "auto"` is the default. For assets mounted in the open editor, it reads the compact editor view on the first call and returns changes to that view on subsequent calls. It uses disk when the editor is closed or the file is outside the editor's mounted content.
- `source: "disk"` uses the saved package even when the editor has unsaved changes. It returns a compact view of nodes, wires and values. With the editor closed, `/Game` paths work when the server runs from the project or the plugin is installed under its `Plugins` folder. You can also pass an absolute asset filename or set `K2_PROJECT` to the `.uproject` file once.
- `source: "live"` always reads the editor. Both compact views show up to 60 nodes and report the number omitted when capped. Use `match` with a node name or title to narrow either source. Use `graphName` for a graph other than `EventGraph`.

The first read returns a snapshot. Repeat the same call in the same MCP session to get `kind: "delta"` or `kind: "unchanged"`. Nodes are keyed by ID and use rows `[title,type,wires,values,ghost,runsOn]`. A numeric first element references an entry in `shared`, which provides the title, type and common pin values. The rest of the row starts with wires and includes any node-specific values. The shared entries apply to the current reply.

Use `format: "json"` for named node fields and revision metadata. Add `snapshot: true` when you need a fresh view and its `editBase`. Pass `revision` to compare with a specific earlier `rev` for the same graph and filter. An explicit revision returns named fields and a disk revision selects disk in `auto`. An explicit disk read leaves the editor view's baseline available. If the source changes or a requested baseline has expired, the tool returns a fresh snapshot.

Set `fields: "nodes"` for node identities and titles, `"links"` to include wires, or `"values"` to include pin defaults. The selected data is collected by Unreal for live reads and by the Rust reader for saved graphs. Each selection has its own cached view and revision history. The full summary is the default.

The compact gateway returns a local file reference when the main text exceeds 16 KiB. Use `output: "file"` to request a file for a smaller reply or `output: "inline"` to receive the full text through MCP. Put `output` alongside `op` and `args`. Identical payloads reuse the same file under `Saved/K2WorkbenchAsset/responses` when the project is known. Standalone reads use a local temporary directory.

The Rust disk cache keeps the current view and up to three prior revisions in `Saved/K2WorkbenchAsset/pins`. Standalone packages use the user cache directory. Live views have their own bounded, session-local history. Compact deltas give changed nodes and list deleted or filtered-out IDs in `removed`. Compact live and disk views use the same node IDs. The pin view has its own cursor and returns short pin IDs and deltas such as `defaults`, `connect` and `disconnect`.

Use `set` for one literal assignment. It compiles, saves, and checks the written value in the same call. It returns `saved` or `unchanged`. The default graph is `EventGraph`.

```json
{"op":"set","args":{"path":"/Game/BP_Example","pinName":"title:Print String.InString","value":"Hello","from":"Event BeginPlay"}}
```

For a unique title, omit `from`. For duplicate titles, specify an incoming `from` or outgoing `to` neighbor, or pass the exact previous value as `old`. `NodeId.PinName` also works when the node ID is known.

Use `bp` to create a Blueprint, `fn` to add a function or dispatcher, and `build` for compact graph batches. Build rows use `n` for nodes, `w` for wires and `v` for pin values. Use `[ref,"get",variableName]` to add a member getter. The graph defaults to EventGraph. The build returns the new node IDs and defers compilation unless explicitly requested.

Use `{"docs":["build","summary","pie"]}` to load several operation schemas in one call. Asking for an individual operation with `{"op":"build"}` includes its dedicated documentation. `summary` is the live graph summary with node rows `[id,type,title,details?]`. Use `read` for cached reads and revision deltas. Use `pie` to check the current Play In Editor state.

```json
{"op":"build","args":{"path":"/Game/BP_Example","n":[["e","event","ReceiveBeginPlay"],["p","call","PrintString","KismetSystemLibrary"]],"w":[["e.then","p.execute"]],"v":[["p","InString","OK"]]}}
```

Save assembled editor changes with `{"op":"save","args":{"path":"/Game/BP_Example"}}`. K2 compiles, saves, and verifies the owned K2 graphs against the written package. The short success reply is `{"saved":true,"verified":true}`. Use `report:"full"` for compiler details and the verified package revision. A pre-save error leaves editor edits available for repair, and a readback failure reports the saved state.

Use `rmfn` with `nodes` to remove specified callers or bindings before deleting a function under one undo entry. The nodes default to EventGraph. Set `g` to name another graph. On failure the result reports the completed and failed steps. Use `play` and `stop` to wait for the requested PIE state, and `rmactor` to verify removal from the open level in one call. Actor removal is still an in-memory level change until the level is saved.

`play` starts PIE without building K2's Blueprint index. Unreal still runs its normal PIE compilation and may display compile-error prompts. Use `index` to load or build the index for Blueprint search and project-wide health checks. Set `rebuild: true` to rescan. Use `play` with `checkProjectCompileErrors: true` to run the indexed check before starting PIE.

`pie` lists each world's player controllers, including the controller class and state, its possessed pawn and its spectator pawn. `simulating` reports Simulate In Editor, and `canPossess` tells you if the level viewport can switch back. Run `possess` after ejecting from an in-viewport PIE session, then poll `pie` for `simulating: false`.

### Automation, PIE and Blueprint workflows

| Operation | Usage |
| --- | --- |
| `tests` / `auto` | `tests` runs Unreal Automation by `match`. `auto` checks status with empty args, stops Automation and PIE with `action:"stop"`, or sets the keep-PIE option with `action:"keep", enabled:true`. |
| `play` / `runtime` | `play` uses the active level viewport by default. Pass `ready:{pawn:true,actor:{class:"BP_Example_C"}}` to wait in the same call. `runtime` reads selected actor, component and widget properties, optionally with `waitMs` or `samples`. |
| `input` | Sends virtual mouse and keyboard events to PIE, or plays a local JSON scenario. |
| `profile` | Samples PIE frame timings, compares saved samples, captures an Unreal Insights trace, or reports timers from a trace. |
| `ftest` | Starts native functional tests with `action:"start"` in a single PIE world. Set `waitMs` for the final counts in the same call. Empty args read current results. |
| `frame` / `png` | `frame` returns a JPEG of the viewport, including PIE UI by default. `png` exports a Texture2D by object path. Both save a local file. |
| `snapshot` | Lists graphs, checks pin links, or exports Unreal clipboard text to local files. Use `mode:"transfer"`, one source graph, full node GUIDs and a target graph to get the fragment and its boundary wires. |
| `paste` / `author` | `paste` reads a clipboard file produced by K2 and optionally reconnects listed pins. `author` reads a local JSON patch plan. Both preview by default. Set `save:true` to compile, save and verify. |
| `layout` | Arranges selected node GUIDs or previews an AI layout plan based on graph geometry. Applying either layout is one Undo entry. |
| `backup` / `diff` | `backup` copies saved packages and sidecars into a new directory and writes a BLAKE3 manifest. `diff` reports changed pin values, pin definitions and connections through the Rust cache. Both also run directly via the bundled `Tools/uasset.exe`. |

Load a schema with `{"op":"runtime"}` or several with `{"docs":["play","ftest","snapshot"]}`. Clipboard files and PNGs stay under the project's `Saved` directory. Layout operates on the live graph. Use `save` to persist it.

### AI layout

Read `snapshot` with `mode:"geometry"` and one graph name. Pass `nodes` to focus the reply on a selected area and its directly connected neighbors. The snapshot contains the graph revision, node dimensions, and directed pin connections. Pin offsets come from the editor widgets when available and are estimated otherwise.

Send `layout` with the asset, the graph, and a `plan` containing `base` from the snapshot. Build `rows` from node GUIDs in reading order. Give a row an `origin` in graph coordinates or a `below` anchor. Use `near` entries of `{node,target,pin}` to place a data source beside the input it feeds. Use `at` entries of `[node,x,y]` for exact coordinates and `fixed` for nodes the plan must leave in place. A row `label` names its bounds in the preview. Nodes outside the plan also stay in place.

`layout` previews an AI plan by default. It returns coordinate changes as `[node,oldX,oldY,x,y]`, labeled groups and a receipt. Apply the same plan with `preview:false` and that receipt. If the graph changes, read a fresh snapshot and preview again. This operation moves nodes without editing their connections or adding reroutes.

The preview's `wireCheck` estimates standard Blueprint wire curves. It reports wires that pass through another node and crossings between wires. New intersections are marked and cleared intersections are counted. Findings identify the wires by node and pin GUIDs and include graph coordinates. Shared pin endpoints and comment boxes are excluded. Run `layout` with `checkWires:true` and no `plan` to check the current graph without moving nodes. Pass `nodes` to restrict the check to wires and obstructions that touch the selected nodes.

Run `layout` with `reroutes:true` to preview reroute nodes. The response includes wire endpoints, proposed graph coordinates, before and after counts and remaining intersections. The candidate search keeps routes that clear an intersection without introducing another in the model. Apply with `preview:false` and the receipt from the unchanged graph, then run `checkWires:true` to inspect the live result. The preview uses estimated pin positions when the graph has no open editor.

`{"op":"frame","args":{}}` captures the entire viewport at JPEG quality 50%. Use `region: [x, y, width, height]` to crop in percentages from the top left. For example, `{"op":"frame","args":{"region":[50,0,50,50],"quality":85}}` captures the upper-right quarter. The crop is applied before resizing to `maxLongEdge` (1,280 pixels by default). In PIE, `ui:false` captures the game scene alone. Use `fileOnly:true` to get the local path and dimensions without embedding the JPEG in the reply.

Compare named graphs directly between Git revisions using the bound Unreal project's `/Game` path.

```json
{"op":"diff","args":{"path":"/Game/BP_Example","before":"HEAD~1","after":"HEAD","graphs":["EventGraph"]}}
```

For another worktree, provide `repo` and use a repository-relative `.uasset` path. Each revision can be a commit, tag or branch. K2 reads committed blobs and uses the configured Git LFS store for LFS objects, downloading a missing object on demand with Git LFS. The comparison checks all nodes in the selected graphs. The operation works with Unreal Editor closed and leaves the branch and checked-out files in place. The equivalent CLI command is `uasset diff --git <repo-dir> <asset.uasset> <before-ref> <after-ref> [<graph>...]`. Omit `path` to continue comparing two local files.

The default `detail: "pins"` lists changed defaults, pin definitions, removed pins and added or removed wires. Pin addresses use `NodeId.PinName`. Added or removed nodes are identified by ID. Set `detail: "nodes"` to get complete changed-node rows with pin types, values and links. On the CLI, put `--detail nodes` immediately after `diff`.

### Blueprint structure and refactoring

| Operation | Usage |
| --- | --- |
| `bp-structure` | `inspect` reads the parent, interfaces and component hierarchy. Use `reparent` with `parentClass`. A parent outside the current hierarchy requires `allowLoss:true` after reviewing the missing inherited members in the preview. |
| `bp-structure` | Add or remove an interface with `add-interface` or `remove-interface`. Use `implement-interface` to add event implementations, or pass `member` for one event. By default, removal preserves the interface's function graphs as ordinary functions. |
| `bp-structure` | Use `move-component` with `component`, `parent` and an optional `socket`, or use `set-component-root`. With the Actor Blueprint preview open, `keepWorld:true` preserves the preview transform at the new parent or socket. Use `override-component` with `properties` or `reset-component` for Blueprint-inherited component templates. |
| `timeline` | `inspect`, `create`, `edit` or `remove` a named Timeline. Use `steps` for settings, tracks and curve keys. Tracks support float, vector, linear color and event values. `disconnect:true` allows removal of a wired track or Timeline. Use `track` on inspect for per-channel keys. |
| `refactor` | `references` finds calls by function owner. `move-function` takes `targetPath`, optionally `newName` and a typed `receiver` component property. Review callers and blockers, then reuse the receipt with `preview:false`. Set `save:true` to verify written packages. Save existing asset edits before requesting a multi-package save. |
| `refactor` | `extract` takes a `graph`, selected node GUIDs in `nodes`, a `newName` and `kind` of `function`, `macro` or `collapsed`. The preview shows the generated input and output pins. An impure function needs one execution entry and at most one external exit. |

With the exception of a function move using `save:true`, these operations apply to the live graph. Mutations preview by default. Pass `preview:false` to apply, then call `save` to persist the Blueprint. Find exact parameter schemas using `k2_call` with `docs`.

### Blueprint debugger

Use `bp-debug` with a Blueprint path, graph and node ID to set, disable or remove a breakpoint. Use `action: "instance"` with the full object path to select a live PIE instance. `status` returns the current instruction and call stack when paused. With a Blueprint path it also returns the selected instance and watched values. To read a single pin at a breakpoint, use `action: "read-pin"` with its name or GUID in `pin`. Unreal may report that a pin has no debug property or is outside the current stack scope. Use `step-into`, `step-over`, `step-out` or `continue` while paused.

At a breakpoint, `{"op":"bp-debug","args":{"action":"values"}}` shows the innermost Blueprint frame's arguments, locals, reflected Blueprint-visible members and graph outputs, without adding watches. Use `frame` to choose another listed call frame, `scope` to select `variables` or `outputs`, and `match` to filter by name. `graph` and `node` narrow output pins. Use `nextOffset` to fetch the next page. Output values come from the debugger's existing storage. They can still be initial or earlier values if the node has yet to execute, and the reply reports when Unreal has no readable storage for a pin.

#### Virtual PIE input

Use `input` in an active PIE session. Coordinates are pixels relative to the PIE viewport, with the origin at its top left. The virtual pointer position is shared between runs for the same local player. The default `target: "game"` delivers input to gameplay. Use `target: "ui"` to hit-test and interact with widgets, either for the whole plan or on specific steps. Input works when another application has foreground focus.

```json
{"op":"input","args":{"actions":[{"op":"move","x":120,"y":80,"ms":180},{"op":"wait","ms":100},{"op":"click","target":"ui"},{"op":"press","key":"W","ms":400}]}}
```

Save the `actions` array or a JSON object with `actions`, `target` and optional `role`, then pass `{"op":"input","args":{"file":"C:/tests/pie-input.json"}}`. Use `set` for absolute placement without gameplay axis events. Use `moveBy` with `dx` and `dy` for relative movement. Use `down` and `up` within one plan for holds, chords and pointer movement with a button held. A click uses the left button and the current position by default. Give it a `key` to choose another button or both `x` and `y` to set the position before pressing. The engine executes the sequence with frame-level timing.

Use `waitMs: 0` for immediate dispatch and `action: "status"` with the returned ID to check progress. Use `action: "stop"` to cancel. A completed or cancelled plan releases any gameplay keys it still holds. UI hit testing requires a visible, laid-out PIE viewport. `unhandledUi` counts widget presses or releases that a widget did not consume. Gameplay cursor reads through `PlayerController.GetMousePosition` use the virtual position during playback.

#### PIE profiling

Start PIE, then use `profile sample` to measure a workload. The editor records complete frame intervals using its real-time clock. Game, render and GPU readings come from the available engine counters and can be absent, for example on a headless RHI. Frame data describes the editor process, including any other PIE worlds in that process. An `input` plan uses a local PIE player with a rendered viewport. Give the profile window enough time to play the plan.

```json
{"op":"profile","args":{"action":"sample","durationMs":5000,"budgetMs":16.67,"scenario":"Open HUD","input":"C:/tests/open-hud.json"}}
```

`input` also accepts an inline actions array or the same object used by virtual input. Omit it to sample the active viewport while the workload happens. Record another sample under the same conditions and pass both IDs to `compare`. It reports after-minus-before in milliseconds and flags differences in the recorded setup. Set `budgetMs` to use one frame threshold across both runs. Saved comparisons work with the editor closed when the MCP server is bound to the project.

```json
{"op":"profile","args":{"action":"compare","before":"<first sample ID>","after":"<second sample ID>"}}
```

For CPU/GPU timing scopes, use `capture`. It records to `.utrace` with start and end bookmarks. The default channels are CPU, GPU, frame and bookmark. Both recording actions default to five seconds and accept 250–30,000 milliseconds. Captures require an available Unreal trace connection and leave an existing external trace alone.

```json
{"op":"profile","args":{"action":"capture","durationMs":5000,"channels":["cpu","gpu","frame"]}}
{"op":"profile","args":{"action":"report","id":"<capture ID>","threads":["GameThread","Render*","GPU*"],"limit":5}}
```

`report` invokes Unreal Insights in a separate process and ranks timers by their own time, excluding child events. Use the timestamps shown on the Insights timeline for `startSec` and `endSec`, and `match` to filter timer names. Pass an absolute `file` for an existing trace. Set `K2_INSIGHTS_EXE` to the Insights executable when reporting an external trace with the editor closed or using a different engine installation. Trace files and sample data stay in `Saved/K2Workbench/Profiles`.

Pass the operation name as `op`. The short alias `patch` runs `k2_apply_blueprint_patch`.

| Tool | Purpose |
| --- | --- |
| `k2_read_asset_file` | Read a saved file by absolute path. Supply `graphName` and optionally `nodeId` to inspect pins. Supply `report: true` for the full parser report. |
| `k2_find_blueprint_actions` | Search for node actions available in the target graph and optional origin pin. |
| `k2_apply_blueprint_patch` | Apply an ordered list of graph operations to a clean saved Blueprint under `/Game`. By default the editor compiles a preview and discards it. Set `save: true` to persist successful edits. |
| `k2_patch_status` | Read a saved patch by operation ID from the bound project, including with the editor closed. |
| `unreal_explain_graph` | Read editor state as an execution summary or DSL. Use this when the editor has unsaved changes. |
| `unreal_build_graph` | Use the original MCP tools to build, wire and compile Blueprint logic. |

If you know the visible node title and pin name, edit directly with `title:Display Title.PinName`. The match is exact within the selected graph and pin direction. With a duplicate title, the optional fourth argument to `=` is the case-sensitive current value. The editor reports a short list of candidates when the selector is still ambiguous.

```json
{"op":"patch","args":{"path":"/Game/BP_Example","patch":[["EventGraph",[["=","title:Print String.InString","Hello","Old message"]]]],"save":true}}
```

For a unique title, omit `"Old message"`. When you already have the node ID from an `auto` read or its exact saved node name, `NodeId.PinName` remains available.

When titles repeat, use a neighbor selector as the fourth argument. `from` follows an incoming link and `to` follows an outgoing link. Use either or both. Each endpoint accepts a display title, node address, or an object with `node` and `pin`. The search follows Blueprint reroutes until it reaches the next executable or data node. For a single string endpoint, `"pin"` is also accepted alongside `"from"` or `"to"`.

```json
{"op":"patch","args":{"path":"/Game/BP_Example","patch":[["EventGraph",[["=","title:Print String.InString","Hello",{"from":{"node":"Event BeginPlay","pin":"then"},"to":"Delay"}]]]],"save":true}}
```

The connection can be on a different pin of the target node from the one being edited. The selector must identify exactly one target. Put related operations for one Blueprint in the same patch. K2 applies them in order and runs one compile, save and verification cycle.

A pasted `Create Event` keeps the handler name from its clipboard data. In the same patch, connect its output to a compatible delegate and connect its target object if the handler is external. K2 validates the binding before compilation. In a live editor, a patch preview or an error before saving rolls back through the transaction for that patch.

Use `["replace-node",oldNode,newNode]` to transfer connected pins to an unconnected replacement in the same graph. Add a fourth object such as `{"then":"else","else":"then"}` to remap pin names. Pin directions and types must match, and each connection must be restorable without displacing another link. The replacement takes the original position. Set any desired literal defaults with `=` in the same patch.

Use `["insert",sourcePin,destinationPin,newInput,newOutput]` to place a node or a linear strip in an existing wire. K2 uses the free space after the source and shifts the downstream chain only when the inserted nodes need more room. `["delete",node,"reconnect"]` joins a simple predecessor and successor and closes the available gap. `disconnect` keeps the explicit unlink behavior. Nodes created while authoring a fresh function are placed in execution order with separate space for detached or pure data nodes.

`patch` also recognizes an insertion when ordinary `+` rows in the same run of connections replace one existing execution wire with a linear path through new nodes. Linear chains rewired with `-` and `+` use the same placement. `build` applies that placement when its connections replace an existing execution wire with a new linear chain. New variable Get nodes go near the nodes they feed, and Set nodes follow their execution links when present. Explicit `build` coordinates take precedence.

Function locals use the same `patch` rows as other graph edits.

| Operation | Arguments |
| --- | --- |
| Declare a local | `["local",name,type,default?]` |
| Rename it and update its references | `["rename-local",name,newName]` |
| Change its type | `["type-local",name,type,default?]` |
| Change its initial value | `["default-local",name,value]` |
| Remove it | `["remove-local",name,"disconnect"?]` |
| Add a Get or Set node | `["get-local",alias,name]` or `["set-local",alias,name]` |

Use the function's graph row for function metadata and any existing graph row for Blueprint-declared member variables.

```json
[
  ["UpdateIndicator", [
    ["function-meta", "category", "UI"],
    ["function-meta", "access", "public"],
    ["function-meta", "description", "Refreshes the status indicator."]
  ]],
  ["EventGraph", [
    ["variable-meta", "bIndicatorActive", "category", "Internal"],
    ["variable-meta", "bIndicatorActive", "access", "private"],
    ["variable-meta", "bIndicatorActive", "blueprintReadOnly", "true"],
    ["variable-meta", "bIndicatorActive", "description", "Whether the status indicator is active."]
  ]]
]
```

Function access accepts `public`, `protected`, or `private`. Member access accepts `public` or `private` and controls the Blueprint Private flag independently of Instance Editable. Use an empty category for Unreal's default category. Use the `description` field to edit Unreal's Description. It accepts line breaks and Unicode. Pass an empty string to clear it. A saved patch reports the metadata it verified against the package on disk.

### Member variable settings

Use `unreal_add_variable` or a `variables` entry in `unreal_scaffold_blueprint` to set the initial value and Details options together.

```json
{"op":"unreal_add_variable","args":{"path":"/Game/BP_Example","variableName":"bReady","type":"bool","defaultValue":false,"blueprintReadOnly":true}}
```

For an existing member, pass only the settings to change. Compile and save after editing. To compile, save and verify the edit together, use a saved `patch` with `variable-meta`.

```json
{"op":"unreal_set_variable_details","args":{"path":"/Game/BP_Example","variableName":"bReady","blueprintReadOnly":true}}
```

| Details group | Fields |
| --- | --- |
| Organization | `category`, `tooltip` |
| Access and exposure | `instanceEditable`, `blueprintReadOnly`, `private`, `exposeOnSpawn`, `exposeToCinematics`, `show3DWidget` |
| Storage and display | `config`, `transient`, `saveGame`, `advancedDisplay`, `multiLine`, `deprecated`, `deprecationMessage` |
| Slider and value limits | `uiMin`, `uiMax`, `clampMin`, `clampMax`, `units` |
| Type-specific options | `bitmask`, `bitmaskEnum` (enum path), `getOptions` (function name) |
| Field notifications | `fieldNotify`, `fieldNotifyTargets` (names separated by `\|`) |
| Networking | `replication` (`none`, `replicated` or `repnotify`), `replicationCondition` (such as `OwnerOnly` or `COND_OwnerOnly`) |

Use JSON booleans for flags. Set a flag to `false` to turn it off or use an empty string to clear a text field or range. An empty category restores Default. In `variable-meta`, `description` is an alias for `tooltip`, and `access` sets `private`. Patch rows also accept `"true"` and `"false"`.

Edit the Blueprint that declares the member. Available options depend on its type and owner. In a patch, enable Instance Editable before Show 3D Widget, Field Notify before its targets and replication before its condition. A single details call handles this ordering. Disabling replication clears the condition and keeps the existing notification graph.

Read back with `unreal_list_variables`. False flags are omitted. Use `match` to include zero defaults. For existing members use `unreal_rename_variable`, `unreal_set_variable_type` and `unreal_set_class_default` to change the name, type and default respectively.

```json
{"op":"patch","args":{"path":"/Game/BP_Example","patch":[["UpdateCount",[["fn"],["local","Count","int","7"],["get-local","read","Count"],["set-local","write","Count"],["+","entry.then","write.execute"],["+","read.Count","write.Count"]]]],"save":true}}
```

Local variables, function parameters and member variables use the same type syntax.

| Type | Examples |
| --- | --- |
| Primitives and common structs | `int`, `double`, `bool`, `string`, `vector`, `rotator`, `transform` |
| Array, Set and Map | `int[]`, `name<set>`, `map<name,int>` |
| Actor, object and class references | `actor:Pawn`, `object:/Script/Engine.Texture2D`, `class:/Game/Actors/BP_Child` |
| Soft references | `softobject:/Script/Engine.StaticMesh`, `softclass:/Game/Actors/BP_Child` |
| Interface, enum and struct | `interface:/Game/BPI_Interact`, `enum:/Game/Data/E_State`, `struct:/Game/Data/S_Item` |

A class descriptor can use the Blueprint package path, asset object path, or generated class path ending in `_C`. The chosen Blueprint can be a subclass of another Blueprint. Save new enum, struct and interface assets before saving a Blueprint that references them. Use the full path to disambiguate types with the same name. Sets and map keys require a type Unreal can hash, and containers hold non-container elements or values.

Defaults are strings in Unreal property format. Use an empty string to clear a default. A type change can supply a new initial value and keeps compatible links. Disconnect incompatible links and reset custom Set values before changing the type. Pass `"disconnect"` to remove a declaration together with its remaining Get/Set references. On save, K2 verifies the persisted declarations and reference bindings as part of the same call.

For several Blueprints, pass `assets` with one `path` and `patch` per asset. The editor applies the patches in list order and compiles changed Blueprints in one Unreal compilation queue when several need compilation. Saving starts after all edits, compilation and graph checks pass. If a disk write fails partway through saving, the error lists which assets were saved.

```json
{"op":"patch","args":{"assets":[{"path":"/Game/BP_Child","patch":[["EventGraph",[["=","title:Print String.InString","Child text"]]]]},{"path":"/Game/BP_Parent","patch":[["EventGraph",[["=","title:Print String.InString","Parent text"]]]]}],"save":true}}
```

K2 checks the edited graph before and after compilation. After saving, the Rust reader independently verifies the written revision in the same patch call. For supported scalar defaults on ordinary function call nodes, it checks the edited pins and their identities. Structural edits and other pin or node types use full verification for the affected graphs, including node identities and positions, pin types and values, and connections. Set `verify: "full"` to check the entire affected graph for any patch. The short reply includes `added` or `removed` when node membership changes, plus `nodes` for the verified final node count when one graph changed membership. Set `report: "full"` for per-graph counts and compiler details. A verification failure reports the saved state and the mismatch separately.

When all supported literal assignments already match, the patch verifies the values on disk and adds `"changed":false` to the success reply. It skips compilation and file writes. Revision guards still apply. During an open MCP session, disk reads and verification reuse one Rust worker. Verification opens the package from disk for each request.

Supply `operationId` to make a saved patch resumable. Keep using the returned ID for status queries. Repeating the same patch under that ID reuses its receipt. A first verification of an already replaced package reports `superseded`. Full replies include per-package versions.

Use the `editBase` from a saved or clean live summary requested with `format: "json", snapshot: true` to guard a named patch. The view's `rev` belongs to delta reads. For duplicate pin names or typed pin inspection, use `detail: "pins"` and optionally `match`. Detailed pin reads return a patch revision for their short `@` pin IDs.

The saved pin view returns node pin rows, pin categories, defaults and links. Request `fields: "titles"` for node titles, `fields: "types"` for pin type paths, or `fields: "metadata"` for both dictionaries alone. Use `fields: "all"` for pins and both dictionaries in one response. These selections use separate implicit read cursors. Add `snapshot: true` to request the current view again.

Use `graphNames` to read several saved graphs from one Blueprint in one call. The reply contains the shared package revision and each graph's snapshot or delta. A repeated batch whose graphs are all unchanged returns a single `unchanged` acknowledgement. Each graph shares its cache with individual pin reads. Use `output: "inline"` to return the full batch in MCP instead of the default local file reference for a large response.

```json
{"op":"read","args":{"path":"/Game/BP_Example","graphNames":["EventGraph","UpdateHealth"],"source":"disk","detail":"pins"},"output":"inline"}
```

```json
{"op":"patch","args":{"path":"/Game/BP_Example","patch":{"rev":"0123456789abcdef","patches":[["EventGraph",[["=","@12345678","Hello"]]]]},"save":true}}
```

Use source control to revert a compact patch that was saved. The original MCP graph-editing tools still use Unreal transactions where supported.

The [Rust CLI guide](../rust-uasset/README.md) covers the compact patch language, standalone reads, binary pin edits and the editor-backed `compile` command. The MCP patch uses native editor APIs. `k2_read_asset_file` continues to provide a stateless disk read.

## Move and remove Designer widgets

Use `widget-tree` to find the widget and its destination by name. `move-widget` accepts a new
`parent`, a zero-based `index` in the final panel child order, or a `position` with
`x` and `y` for a Canvas slot. The position is relative to that slot's anchors. Use `slot`
for a named slot on `parent`, or omit `parent` for an inherited named slot.

```json
{"op":"move-widget","args":{"path":"/Game/UI/WBP_HUD","widget":"HealthBar","parent":"StatusPanel","index":0}}
```

`remove-widget` deletes the selected widget and its descendants. Use `force: true` when
you intend to remove associated graph references. Designer changes are undoable and stay in the
editor until saved. Save the Widget Blueprint using the editor or `unreal_save_asset`.

## Inspect and patch Designer widgets

`widget-inspect` reads one widget's current Designer properties, its layout slot, its variable
flag and named slots. Pass `fields` to return only selected properties. For example, use
`["LayoutData","ZOrder"]` for Canvas layout or `["Padding","HorizontalAlignment"]` for a box slot.

`widget-patch` accepts ordered `add`, `set`, `move`, `remove`, `rename`, `duplicate` and
`wrap` steps. New names are available to later steps in the same patch. Use `name` for the
destination name in rename, duplicate and wrap. Use `widgetClass` for the wrapper panel.
Duplicate copies the Designer subtree, with new names for its children. The original widget's
graph and animation bindings remain on the original. Duplicate can select a target `parent`
or defaults to the current panel. Use `onSlot: true` to set a slot property.

```json
{"op":"widget-patch","args":{"path":"/Game/UI/WBP_HUD","steps":[{"op":"rename","widget":"HealthBar","name":"HealthGauge"},{"op":"wrap","widget":"HealthGauge","widgetClass":"Border","name":"HealthFrame"},{"op":"duplicate","widget":"HealthFrame","name":"HealthFrameCopy"}]}}
```

The default `mode: "preview"` diffs the live Designer and rolls back. `mode: "apply"` keeps
the edits in memory as one Undo action. `mode: "save"` compiles, saves, and checks the Designer
against an independent read of the written package.

If a Designer edit reports `widget_guid_repair_required`, run `compile` on the Widget Blueprint
to restore missing GUIDs and remove entries for deleted templates. Compile preserves valid GUIDs
and reports identities that need manual resolution when two live objects share a GUID.

`widget-preview` renders the current Designer into PNG without entering PIE. Supply
`sizes: [{"width":1280,"height":720},{"width":768,"height":1024}]` for multiple sizes. Add the same
size array as `capture` to `widget-patch` for before and after PNGs in the patch result.
Rendering requires an editor with graphics enabled. Images are written under
`Saved/K2Workbench/WidgetPreviews`.

## Work with Materials

`material-inspect` returns the graph, root inputs and settings, including unsaved edits from an open Material Editor. Nodes are keyed by expression ID. Pass `nodeId` to focus on one expression or `properties: true` to include editable expression properties. Input arrays are zero-based. Each link has the source expression ID and output index.

`material-patch` accepts ordered `add`, `set`, `move`, `delete`, `connect` and `disconnect` steps. Reuse an expression ID from inspect or a `ref` assigned by an `add` step. A connection targets a named root input or an expression input by name or index. `set` targets Material settings when `node` is omitted.

```json
{"op":"material-patch","args":{"path":"/Game/Materials/M_Glow","steps":[{"op":"add","ref":"glow","type":"Constant","x":-250,"y":0,"properties":{"R":0.6}},{"op":"connect","from":"glow","input":"EmissiveColor"}]}}
```

The default `mode: "preview"` returns a diff and restores the graph. Use `mode: "apply"` for an undoable edit with shader diagnostics. `mode: "save"` also checks the graph in an independent load of the written package. When the material is open in the Material Editor, use `apply` and save in that tab. Shader diagnostics and image capture require an editor with graphics enabled.

`material-instance` inspects effective and parent values and reports whether the instance overrides each parameter. Use `action: "set"` or `"reset"` with the parameter name and kind (`scalar`, `color`, `texture` or `switch`). Include `association` and `index` for a parameter from a material layer or blend. `action: "parent"` changes the parent. Save the edited instance with `unreal_save_asset`.

`material-preview` renders a base Material or Instance as PNG on a sphere, a plane or a UI surface selected by the material domain. Set the dimensions and `time` in seconds. To compare edits at the same camera and time, add `capture: {"shape":"sphere","width":512,"height":512,"time":0}` to a patch and read `beforeImage` and `afterImage`. The files are written to `Saved/K2Workbench/MaterialPreviews`.

### Material Functions, Layers and Blends

`material-inspect` and `material-patch` also accept Material Function, Material Layer and Material Layer Blend asset paths. Inspect reports the asset `kind` and the function signature on its `FunctionInput` and `FunctionOutput` nodes. Set `InputName`, `InputType`, `SortPriority` or `OutputName` in a node's `properties`. Connect a function output node at input index `0`.

Use the `function` field on an `add` or `set` step to bind a `MaterialFunctionCall` node to an asset. Wire the call inputs by their declared names or indices. A function patch checks the signature and supports the same preview, apply and save modes. For shader diagnostics and PNG capture, use a consuming Material. If the function is open in the editor, apply the edits and save in that tab.

A `MaterialAttributeLayers` node in a base Material exposes its default layer stack as `layers` in the inspection result. A `layer` patch step can `append`, `set`, `move`, or `remove` an entry. Use `index` and `toIndex` for moves. Use `layer`, `blend`, `name` or `visible` on append or set, and `null` to clear a layer or blend reference. Index `0` is the permanent background and has no blend. This edits the flat stack stored in the base Material. Material Instance overrides and experimental nested stacks have separate editor workflows.

```json
{"op":"material-patch","args":{"path":"/Game/Materials/M_Wall","steps":[{"op":"layer","node":"<expression-id>","action":"append","layer":"/Game/Materials/ML_Dirt","blend":"/Game/Materials/MLB_Height","name":"Dirt"}]}}
```

