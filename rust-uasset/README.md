# rust-uasset

Reads Unreal Engine editor packages (`.uasset` / `.umap`, UE 4.21 – 5.8) and prints them as compact,
LLM friendly text (or JSON).

## Usage

```powershell
cargo build --release --locked
$uasset = '.\target\release\uasset.exe'
& $uasset BP_Example.uasset
& $uasset BP_Example.uasset EventGraph UpdateHealth
& $uasset BP_Example.uasset 'EventGraph::PrintError'
```

A Blueprint overview lists its graphs. Naming a graph shows its connected pins and
standalone inputs with useful values. A selector after `::` focuses the view by
exact node name or a fragment of its name or title. Separate multiple selectors
for one graph with commas. Focused nodes include all of
their pins and references to connected pins outside the selection. Specify several
graph arguments to read them in one call.

The first read saves the current snapshot in the project's `Saved/K2WorkbenchAsset/pins`.
Subsequent reads of that graph reuse its saved selection and check the package hash.
They emit changes since the prior read, or `unchanged: true` if there is nothing
new in the view. To see the current pins again, add `--snapshot`. Use `Graph::*`
to switch a saved selection back to a graph-wide view. A new search replaces the
previous selection. Removed nodes are reported once and dropped from the selection
and snapshot.

Use `--since REV` to compare a single graph selection to a specific cached revision.
The cache retains the current view and up to three prior revisions for each selection.
A known baseline is returned as `base`. An unknown or expired baseline returns a
fresh snapshot. Use the same asset, graph and selector that produced the revision.

Add `--summary` for a compact node view with wires by node and pin name and unwired
values. It uses the same cache and can also compare against `--since REV`. Use
`--snapshot` instead when you need typed pins with `@` patch addresses.

Other editor packages use a compact asset view that shows their main content,
including material graphs and parameters, data table rows, struct fields and enum
values.

## Library

```rust
let asset = rust_uasset::Asset::open(std::path::Path::new("BP_Foo.uasset"))?;
println!("{}", asset.to_text(&rust_uasset::render::Options::default()));
```

`asset.package` holds the summary, names, imports and exports; `asset.objects` the decoded
properties and native data (DataTable rows, graph pins, struct fields, ...) of every export.
`asset.widget_animations()` returns the animations of a widget blueprint as bindings, tracks, sections,
channels and keys.

## Limitations

- Cooked packages with unversioned properties cannot be decoded (no type information in the file).
- Bulk data (texture/mesh/audio payloads) and Kismet bytecode are skipped.
- Package-level compression and big-endian packages are not supported.

## Tests

`cargo test` runs on the assets in `tests/data`. To also check a local folder of assets that must not
be committed, set `UASSET_TEST_DIR=/path/to/assets`.

Run `python tests/blueprint_authoring.py --help` for the Unreal integration test.
It takes a release CLI, an Unreal Editor commandlet, and a plugin package from
`RunUAT BuildPlugin`. The test creates a disposable project and can also check
live mode with `--live`.

## Editing Blueprint packages

Inspection and patching work without Unreal. The Windows compile command runs through
the Python Editor Script Plugin supplied with Unreal.

### Edit a Blueprint on disk

1. Read the graph or focus on a node. Use `--snapshot` for current values and full
   pin addresses within that compact view. Each node has input and output lists.
   A pin label uses `ID.PinName`. Copy the part before the first dot into the patch.

   ```powershell
   & $uasset BP_Example.uasset 'EventGraph::K2Node_CallFunction_3' --snapshot
   ```

2. Create a JSON patch for one graph. Replace the illustrative IDs and literal with
   actual values from the read.

   ```json
   {
     "graph": "EventGraph",
     "ops": [
       ["=", "@17bd903f", "5", "10"],
       ["-", "@c5b3821a", "@972a44b0"],
       ["+", "@52e7e811", "@972a44b0"]
     ]
   }
   ```

   `["=", pin, expected, value]` changes a literal. `["-", output, input]`
   disconnects a wire and `["+", output, input]` connects one. Operations run in
   order and a failure prevents writing the package. Existing named-operation
   patches and full pin IDs are still accepted.

   For edits across several graphs in the same asset, put the graph patches in one
   JSON array. `edit` applies them in array order and writes the package once, after
   every patch succeeds.

   ```json
   [
     {"graph": "EventGraph", "ops": [["=", "@17bd903f", "5", "10"]]},
     {"graph": "UpdateHealth", "ops": [["+", "@52e7e811", "@972a44b0"]]}
   ]
   ```

   For a smaller patch, read the graphs with `--numbered`. Each pin label starts
   with its graph-local number and each snapshot includes the same `base` hash.

   ```powershell
   & $uasset BP_Example.uasset EventGraph UpdateHealth --numbered
   ```

   ```json
   {
     "base": "<copy the base hash from the snapshot>",
     "patches": [
       {"graph": "EventGraph", "=": [[3, "10"]], "i": [[11, 6, 8]]},
       {"graph": "UpdateHealth", "-": [[2, 4]], "+": [[2, 7]]}
     ]
   }
   ```

   In a numbered patch, `=` contains `[input, value]`. The `-` and `+`
   groups contain `[output, input]` pairs. An `i` row
   `[input, old_output, new_output]` replaces an input source. An `o` row
   `[output, old_input, new_input]` replaces an output target. Within each
   graph, the tool checks and removes the old wires, sets literals, and then
   adds connections in `+`, `o`, `i` order. The package must match `base`
   before any edit.

3. Apply the patch. Omit `--output` to replace the original atomically after
   validation. Use `--output` to produce a separate, new test copy.

   ```powershell
   & $uasset edit --patch .\patch.json BP_Example.uasset
   ```

The patch supports scalar pin defaults and wiring between existing nodes in one graph. A new connection requires compatible pin types. Disconnect the previous connection first when changing a single-link endpoint. Object and text pins with separate serialized values, split pins, graph and node creation, and signature changes require Unreal editing APIs. The binary writer currently handles versioned UE5 editor packages with a saved hash (package version 1016–1018 with the tested package layout), native pins, and a single file with an empty payload trailer or a plain package footer. Compile the saved Blueprint before relying on its changed behavior.

### Compile

Run the same command with the editor open or closed. With the current
`K2Workbench` plugin loaded in an open Windows editor, the CLI connects
directly through a project-specific local pipe. Native live requests work with
Python disabled. The editor uses a clean loaded Blueprint when its package
hash matches the file on disk. Save unsaved editor changes before compiling
the disk version. If the file changed outside the editor, reopen the project
to load the saved package.

When the project is closed, the CLI starts one `UnrealEditor-Cmd` process per
batch and enables Python through its command line. An open editor without the
native channel can still use the built-in Python Remote Execution fallback for
saved Blueprints that have yet to load in that editor session.
`uasset compile --project .\Example.uproject --setup` enables that fallback
and configures loopback remote execution. Reopen the editor if it was started
before the settings were loaded.

For each selected Blueprint, the worker saves only after a successful compile.
With the authoring plugin installed it gets status and diagnostics from Unreal's
compiler. The plugin-free compile fallback uses the active editor log.

~~~powershell
# Any number of object paths, package paths, or .uasset files.
& $uasset compile --project 'E:\MyProject\MyProject.uproject' /Game/BP_Example /Game/BP_Second.BP_Second

# A UTF-8 file with one target per line. Blank lines and lines starting with # are fine.
& $uasset compile --project 'E:\MyProject\MyProject.uproject' --list .\blueprints.txt

# Staged, unstaged, and untracked Blueprints in the project's Content and Plugins directories.
& $uasset compile --project 'E:\MyProject\MyProject.uproject' --changed --preview
& $uasset compile --project 'E:\MyProject\MyProject.uproject' --changed
~~~

`--base <Git-ref>` includes working-tree differences from that commit, plus untracked files. `--preview` prints the selected paths without running Unreal, `--no-save` compiles in memory, and `--timeout` sets the wait in seconds. Use `--editor-cmd <exe>` or the `UNREAL_EDITOR_CMD` environment variable if automatic engine discovery needs an explicit path.

The result includes the mode, project, compiler status, available diagnostics and save outcome for each selected asset. A failed asset makes the CLI return a nonzero exit code. Driver and headless logs are written under the project's `Saved/K2WorkbenchAsset` directory.

### Create nodes and edit function signatures

Install [K2 Workbench](../README.md) under the target project's `Plugins`
directory. Build it for that project's Unreal Editor version and reopen the editor
if it was running. The plugin works in the editor and in `UnrealEditor-Cmd`.
It uses Unreal's graph schema, reflection and compiler and has no Unreal MCP dependency.

Pass one saved Blueprint and its patch to the compile command:

~~~powershell
& $uasset compile --project .\Example.uproject --patch .\graph.json /Game/BP_Example
~~~

Pipe JSON directly with `--patch -`:

~~~powershell
'[["EventGraph",[["branch","gate"]]]]' | & $uasset compile --project .\Example.uproject --patch - /Game/BP_Example
~~~

Standard input accepts UTF-8 JSON. Operations like `branch` and `call` generate
nodes directly. An inline `["paste", clipboardText, "gate"]` uses Unreal's
clipboard format. With `--patch -`, any `paste-file` paths are relative to the
current working directory.

A single patch compiles and saves automatically. To queue several patches for
the same Blueprint, repeat `--patch` in the desired order, or send successive
JSON patch documents to `--patch -` and close stdin. Unreal starts applying
the complete queue after input ends. A full compile runs after all edits.
Aliases carry across all rows in the same graph for the duration of a request.
For an existing graph with an ambiguous name, use the package-relative object
path, such as `BP_Example:EventGraph.ChildGraph`. A failed operation prevents the
queue from reaching the save phase.

After saving, `uasset` reopens the affected packages and compares the touched
graphs with the compiled nodes, pins, defaults and connections. This includes
caller graphs updated by a signature edit. A verified save returns only
`{"ok":true}`. Failure includes `code`, `phase` and `state` plus relevant
diagnostics or the patch row and operation. `state:"none"` means no package was
saved, `partial` includes the saved package paths, `saved` reports a verification
failure after saving, and `unknown` means a final result is unavailable. Use
`--request-id <ID>` to bind a retry to the same patch. Use
`uasset compile --project .\Example.uproject --request-status <ID>` to retrieve
its final result after a timeout. The ID appears in failure responses. Read the
result before issuing a new patch. `--no-save` keeps the compile report.

Use the `rev` from inspection when preparing an edit. A revision-aware request
can address a pin by the printed short ID or the full label.

~~~json
{"rev":"0123456789abcdef","patches":[["CheckLimit",[["=","@9aaabbbb","10"]]]]}
~~~

Search Unreal's available node actions in the target graph and optionally in a
pin's context. Returned actions include available template pins and the selector
to pass to `node`.

~~~powershell
& $uasset compile --project .\Example.uproject --actions CheckLimit 'Sequence' /Game/BP_Example
~~~

~~~powershell
@(
  '[["EventGraph",[["branch","gate"]]]]'
  '[["EventGraph",[["=","gate.Condition","false"]]]]'
) | & $uasset compile --project .\Example.uproject --patch - /Game/BP_Example
~~~

The patch is an ordered list of `[graph, operations]` rows. For example, this
patch adds a function and uses an existing native function to compute its result.

~~~json
[
  ["IsAboveLimit", [
    ["fn"],
    ["in", "Value", "int"],
    ["out", "AboveLimit", "bool"],
    ["call", "compare", "/Script/Engine.KismetMathLibrary:Greater_IntInt"],
    ["+", "entry.Value", "compare.A"],
    ["=", "compare.B", "10"],
    ["+", "compare.ReturnValue", "return.AboveLimit"]
  ]]
]
~~~

- Omit `fn` to edit an existing graph. `entry` and `return` identify the function
  entry and unique return node. Existing nodes can also be addressed by object name.
- `["branch", alias]` creates a Branch. `["call", alias, "self:MyFunction"]`
  calls a function on the Blueprint class. Use an object path for native or
  generated Blueprint classes as in the example. Pins use Unreal's internal names.
- `["node", alias, "/Script/Module.K2Node_Class"]` places a native K2 node using
  its registered Blueprint menu action. For example,
  `["node", "seq", "/Script/BlueprintGraph.K2Node_ExecutionSequence"]` creates a
  Sequence whose `seq.execute` pin can be wired with `+`. Enable the plugin
  or module that supplies the class in the target project. When there are
  several actions, pass the exact available menu label or action signature
  as a fourth argument. Actions that require selections or other interactive
  bindings need a placement method that supplies that context.
- `["in", name, type, default]` adds an input with an optional default.
  `["out", name, type]` adds an output. Types include `bool`, `int`, `int64`, `byte`,
  `float`, `double`, `string`, `name`, `text`, and qualified `struct:`, `enum:`,
  `object:`, `class:` types. Append `[]` for arrays.
- `rename-in`, `rename-out`, `type-in`, `type-out`, `remove-in` and `remove-out`
  update existing parameters. The plugin handles Blueprint call sites of the
  function. Signature changes to overrides or interfaces are rejected. Disconnect
  pins and reset custom defaults before removing them or changing their type.
- `["paste-file", "fragments/setup.txt"]` inserts text copied from Unreal. Resolve
  the file path relative to the patch file. A third argument gives the pasted
  nodes aliases for subsequent operations in the same graph row:
  - For a single imported node, use `["paste-file", "branch.txt", "gate"]`.
  - For several imported nodes, use an object mapping aliases to `NodeGuid`
    values from the clipboard text, such as
    `["paste-file", "setup.txt", {"gate": "01618E284BCC47C6A30320CA167BB08B"}]`.
    Include only the nodes that need an alias. This works even if Unreal assigns
    a different object name to the pasted node.
  - `["paste", text]` takes the same optional third argument when the clipboard
    text is inline.
- `+` connects output to input, `-` disconnects them, and `=` sets an input
  default. Explicitly disconnect an existing wire before replacing it.
- `["replace", oldOutput, oldInput, newOutput, newInput]` rewires a known link.
  `["replace-node", oldNode, newNode, pinRemap?]` transfers connected pins to an
  unconnected replacement in the same graph. The optional object maps source
  pin names to replacement names. A failed transfer aborts the patch.
  `["insert", oldOutput, oldInput, middleInput, middleOutput]` inserts a node into
  an existing wire. `["reset", pin]` restores Unreal's autogenerated default.
  `["delete", node]` requires an unconnected node. Add `"disconnect"` as a
  third argument to remove its links explicitly.

For example, route an existing entry-to-return wire through a pasted Branch in
one patch. `branch.txt` contains one Branch node.

~~~json
[["CheckLimit", [
  ["-", "entry.then", "return.execute"],
  ["paste-file", "branch.txt", "gate"],
  ["+", "entry.then", "gate.execute"],
  ["+", "gate.then", "return.execute"]
]]]
~~~

The plugin compiles the target and affected Blueprint callers before saving any
of them. Use `--no-save` to validate in memory and leave the asset files alone.
`--preview` checks the operation names, arguments and local clipboard references without
starting Unreal. Use the same cached graph read after applying a patch to see
what changed.
