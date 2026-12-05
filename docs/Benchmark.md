# Benchmark

The benchmark uses Node.js to measure local CLI and MCP calls. It uses `o200k_base` to count tool names and arguments, response text, tool schemas, and initialization instructions. These are payload counts. A model provider can account for framing, conversation history and cache use differently.

## Stock versions and fixture

Use pristine source builds of [unreal-mcp at d1a85396](https://github.com/qiqt/unreal-mcp/tree/d1a85396d9c62328521256005fe7c420725651cc) and [rust-uasset at a1e2896](https://github.com/tera8m4/rust-uasset/tree/a1e2896fe217139b74cdb9622dc289a27904151e). Build the stock MCP server using `npm ci` and `npm run emit`, the stock editor plugin with `RunUAT BuildPlugin` for Win64, and the stock Rust executable using `cargo build --release --locked --bin uasset`.

Build the K2 Workbench package with `scripts/Package.ps1`. The fixture launcher installs both packaged editor modules in a new disposable Blueprint project. The stock and K2 bridges listen on separate ports in the same editor process.

```powershell
.\scripts\New-BenchmarkProject.ps1 -EngineRoot $engine -StockPlugin $stockPlugin `
    -WorkbenchPlugin $k2Package -Directory .\.build\benchmark-project
```

Once the editor has started, run the benchmark from `mcp-server`. Use absolute paths for the binaries and project when switching working directories.

```powershell
npm run benchmark -- --stock-mcp $stockMcpScript --stock-rust $stockUassetExe `
    --k2-mcp $k2McpScript --k2-rust $k2UassetExe --project $benchmarkUproject `
    --stock-port 18766 --k2-port 18765 --samples 12 --prepare-fixture --edit --unified-read --auto-patch --title-patch --neighbor-patch --advanced-patch --batch-patch --architecture-stage 2 `
    --output ../docs/benchmark-results.json
```

`--prepare-fixture` creates an Actor Blueprint with a single event and 12 linked Print String nodes. `--advanced-patch` also creates a 240-call fixture with three reroutes. The edit benchmarks use these disposable fixtures. For an offline read-only run, use `--asset <file>` and omit the project and edit flags.

Add `--compact-baseline $stage2McpScript` to compare the compact MCP interface against the preserved stage 2 server. Both use the same editor process, saved assets, Rust executable and fixture edits. Measure the default request and response separately from the exposed schemas and startup instructions. The compact interface has its own results in [benchmark-compact-mcp.json](benchmark-compact-mcp.json).

Add `--compact-catalog` to compare the one-tool `compact` profile with the `search` profile on the same build. This requires `--project` and `--edit`. The [gateway results](benchmark-compact-catalog.json) include one schema lookup and a read-only check.

Add `--graph-workflows` to measure projected reads and large file replies and verify replacement and the DSL round trip. This requires `--project` and `--edit` and uses a disposable project. The run exercises separate live and disk deltas, exact file reuse, rejected link transfers and reconstruction of an event graph with branching and a typed data edge. See [the workflow results](benchmark-graph-workflows.json).

## Read-only comparison with the installed uasset-inspect skill

Use a fresh disposable project with both editor plugins and copies of the saved fixtures under `Content/K2Bench`. Pass the actual `uasset.exe` and `SKILL.md` from the installed skill. The runner compares stock MCP in `search`, K2 MCP in `compact` using both `auto` and `disk`, and the skill CLI. Every case measures the first read, five unchanged reads, and five forced snapshots. Stock returns its ordinary summary on each request. The runner records node coverage separately and verifies that the asset bytes are unchanged.

```powershell
node .\mcp-server\scripts\benchmark-blueprint-readers.mjs --project $benchmarkUproject `
    --stock $stockMcpScript --stock-port 18766 --k2-port 18765 --k2-rust $k2UassetExe `
    --skill-rust $skillUassetExe --skill-doc $skillDoc --output .\.build\three-blueprint-readers.json `
    --focus-node K2Node_CallFunction_1 --focus-pin InString --focus-value 'DSL round-trip literal' `
    K2Bench/BP_DslOriginal_mx8tr03e.uasset K2Bench/BP_K2Benchmark.uasset K2Bench/BP_K2LargeProjection.uasset
```

The optional focus check uses the first fixture. It asserts the same pin names and directions and the expected value of the selected pin. The stock tool needs a node GUID. Its schema and GUID lookup are recorded separately. See the [measured read comparison](Blueprint-Read-Comparison.md).

Use `benchmark-blueprint-full-read.mjs` for larger archived Blueprints. Supply an editor project with a mounted copy (`--project`, `--asset-path`), the original file (`--archive`), the two bridge ports, the stock server and both Rust executables. Pass the exact graph names as positional arguments. The runner checks the hash, requires uncached package views, measures the two full summary endpoints and the two saved pin readers, and forces inline output.

## Blueprint authoring and teardown

### Stock search and K2 compact on the same Blueprint

Run both variants with `--common` for direct comparison. The first run creates a shared empty level. Both runs open it and build the same fresh Actor Blueprint in each sample. `unreal_add_component` adds a Static Mesh Component. BeginPlay calls the setup function, which checks the component, sets the cube mesh, transform and material, disables Actor tick and calls `HandleCubeReady(true)`. The receiving function branches on its bool input and prints `OK`. The two variants compile, save, check the graph, verify PIE, remove both functions and the BeginPlay nodes, compile and save again, then delete the placed actor and Blueprint asset.

```powershell
node .\mcp-server\scripts\benchmark-blueprint-lifecycle.mjs --common --variant stock `
    --project $benchmarkUproject --port 18766 --server $stockMcpScript --rust $k2UassetExe `
    --samples 5 --suite common --output .\.build\common-stock.json
node .\mcp-server\scripts\benchmark-blueprint-lifecycle.mjs --common --reuse-level `
    --project $benchmarkUproject --port 18765 --server $k2McpScript --rust $k2UassetExe `
    --samples 5 --suite common --output .\.build\common-k2.json --compare-to .\.build\common-stock.json
```

Stock starts in `search`, looks up the named operation schemas in one request, and invokes tools through `unreal_call_tool`. K2 starts in `compact` and uses `k2_call`. Both do the same work with the same number of execution calls. The comparison checks the full request sequence after normalizing generated node IDs, the saved node classes, pins, defaults and wires, the saved graph after teardown, and the PIE result. The package check uses an uncached Rust read on both runs. Fixed PIE waits and local checks contribute to wall time. Use `--common-baseline` with the previous K2 server to measure its existing short operations, individual schema lookups and the original graph-build request for the batch containing the component getter.

The JSON records startup instructions and tool definitions separately from on-demand schema requests, bridge ping, shared level creation and level opening. Token totals include actual MCP request payloads and all text blocks in replies. The first stock graph authoring reply contains one session-only block with exact pin and node conventions. A client connecting without previous knowledge of tool names may also need a discovery query. The script starts with a fixed list of required operations.

See the [measured common-workflow results](Lifecycle-Search-Benchmark.md) for per-stage input, output, time and call counts.

### Dispatcher capability scenario

Run the lifecycle benchmark against a disposable project created by `New-BenchmarkProject.ps1`. Every sample builds a fresh Actor Blueprint, attaches and configures a cube in a function, wires BeginPlay, creates a boolean dispatcher and a handler, and compiles and saves the Blueprint. It checks the saved graphs, runs PIE, then removes the handler, the cube function, the BeginPlay nodes, the placed actor and its Blueprint asset.

```powershell
node .\mcp-server\scripts\benchmark-blueprint-lifecycle.mjs `
    --project $benchmarkUproject --port 18765 --server $k2McpScript --rust $k2UassetExe `
    --samples 3 --output .\.build\benchmark-blueprint-lifecycle.json
```

BeginPlay calls the cube function before binding the handler. The binding stage includes a compile so Unreal can resolve the new delegate signature on the generated class. The PIE check confirms the first broadcast produces no print, then calls the function again and expects one `OK` from the handler. The JSON records each stage and MCP call with input, output, total tokens and elapsed time. Stage wall time includes local checks and PIE waits, while `mcpMs` sums MCP call times. Project setup is reported separately from the sample totals.

The default K2 run uses short operation names and compact graph rows. Both saves use the production `save` operation, which compiles and verifies the written Blueprint in one call. The benchmark independently asserts the saved graph structure with the bundled Rust executable. These local assertions contribute to wall time. They produce no MCP payload. Use `--legacy-k2` with the older K2 server to repeat the previous request and verification sequence.

For the same scenario on stock qiqt/unreal-mcp, pass `--variant stock --port <stock port> --server <stock MCP entry point>` and give the report a separate output path. Stock runs with its default `full` profile and direct tool calls. The benchmark records rejected dispatcher operations and continues the independent steps. It uses the engine's `Actor.AddComponentByClass`, `MakeTransform` and a cast for the cube, checks the live Blueprint after saving, and verifies the cube mesh in PIE. Stock rows marked `alternative` or `partial` describe different graph implementations or levels of verification, while `unsupported` timings are for rejected requests.

The historical `--paired` mode uses direct MCP calls in the `full` profile and invokes the boolean handler directly in PIE. Use `--common` for the shared Blueprint workflow above. Use `--baseline-compact` with the previous compact K2 server to compare the dispatcher scenario before the compact cleanup changes.

## What the results compare

- The stock Rust CLI, K2 Rust CLI and K2 MCP return the same full report for the fixture. The CLI timing includes process launch. MCP timing starts after the MCP handshake. The offline MCP read launches the Rust executable, so its process startup is included.
- Both live MCP versions return the same kind of Event Graph explanation. Compact disk pins are measured in a separate row because they include different information.
- The edit benchmark changes the same `InString` pin and measures compile and save. In the known-pin case the IDs and current revision are acquired before timing. The second case includes inspection, using stock `match` for the node type and K2's exact node query. Each saved result is checked with a fresh disk read outside the timer.
- `--auto-patch` measures the full edit cycle for a targeted read and for a whole-graph summary. The explicit-detail path passes a pin ID and revision. The automatic paths pass `NodeId.PinName`. The two read-back variants request the full patch report and then read the node through MCP. The short-reply variant verifies the saved package inside the patch call. All K2 variants count the dispatcher call. An independent fixture check runs outside the timer.
- `--title-patch` adds a direct edit by display title. The 12-node Print String fixture uses the exact old pin value as known input to distinguish duplicate titles. A separate fixture with one Print String node measures direct editing without that input. Both paths use the same verified save. A fixture read outside the timer checks the saved literal.
- `--neighbor-patch` selects the Print String immediately downstream from BeginPlay through its `then` pin. The timed request contains the title and connection, and the previous string is unknown to the caller. The full edit cycle counts the single verified patch call. The other Print String nodes in the fixture exercise the ambiguity check.
- `--advanced-patch` compares focused disk verification with `verify: "full"` on the same fixtures, measures two edits both separately and as one batch, and checks selector behavior through reroutes. It also records the byte size of the internal verification data on the large fixture.
- `--batch-patch` compares an already-applied scalar edit with a changed value, a warm Rust process with launching the same executable per call, and a multi-asset patch with separate calls to edit the same parent and child Blueprints. The worker comparisons use already-connected clients with repeated-call notices disabled for both variants. The benchmark also exercises a parent signature edit with a caller in the modified child.
- `--architecture-stage` sets the assertions for an architecture build. Use `1` for the project and receipt stage and `2` for the canonical graph stage. Both stages measure the same focused read and exercise project identity, operation replay and superseded package verification.
- Each row has one discarded warm-up and alternating variant order. Median and p95 use nearest rank. The benchmark includes neither model generation nor editor startup.
- `--unified-read` adds initial and repeated reads in the default MCP profile. Each initial read starts a fresh client against the already-running editor. The timed interval covers the read only. The repeated-read rows keep each client connected and verify deltas after changing one literal in the editor and after saving it.
- The stock live summary and K2 `auto` use the editor view. K2 `disk` defaults to named nodes, wires and values from the saved package. `detail: "pins"` requests typed pins and patch addresses. Token counts cover request and response payloads, with schema and startup instructions counted separately.

The raw measurements and smoke-check results are in [benchmark-results.json](benchmark-results.json).

## UE 5.6.1 results

Each cell gives the median wall time in milliseconds and the median total number of request and response tokens. The benchmark used 12 samples per variant.

### Graph projections and local file output

The projection fixture contains 240 Print String calls. The summary rows retain the existing node cap. The separate file test asks for the larger graph summary.

| Read | Full | Nodes | Links | Values |
| --- | ---: | ---: | ---: | ---: |
| Warm live snapshot | 2,483 / 18.66 ms | 560 / 11.82 ms | 1,861 / 19.35 ms | 1,301 / 15.11 ms |
| Warm disk snapshot | 1,941 / 16.67 ms | 571 / 15.75 ms | 1,319 / 16.31 ms | 1,312 / 16.63 ms |

Unreal's internal response shrank from 115,944 to 29,118 bytes in the live node inventory. A large summary used 26,286 tokens inline and 132 tokens with a reference to its cached file, taking 14.52 ms and 16.02 ms respectively. The file figure covers the MCP response and excludes later file reads.

Live and disk projections kept separate deltas after a pin default edit. The disk delta was still available from a new MCP session. The replacement tests covered a rejected incompatible mapping, a verified save with the original execution and data links, and explicit remapping of branch outputs. The DSL round trip compared 5 nodes, 28 typed pins and 4 connections, including a data edge and literal defaults.

### One-tool gateway and on-demand documentation

| Startup cost | `search` | `compact` |
| --- | ---: | ---: |
| Advertised tools | 7 | 1 |
| Tool definitions | 1,832 | 119 |
| Instructions | 337 | 78 |
| Total tokens | 2,169 | 197 |

| Operation | `search` total tokens / median time | `compact` total tokens / median time |
| --- | ---: | ---: |
| First focused read | 143 / 33.30 ms | 148 / 38.57 ms |
| Set one pin and verify the save | 44 / 34.71 ms | 50 / 39.21 ms |

The read returned 109 output tokens in both profiles. The verified save returned one output token in both. The `set` documentation lookup used 13 input tokens and 164 output tokens. The tool list was identical before and after the compact session's documentation requests, reads and writes.

### Compact MCP input and output

The same editor and Blueprint fixture were used for both stages of this comparison. The first-read fixtures have 12 linked Print String nodes. The direct edit uses the same predecessor selector and verifies the same saved value in both versions.

| Scenario | Before, input + output | Compact, input + output | Before / compact median time |
| --- | ---: | ---: | ---: |
| First `auto` read | 24 + 1,382 = 1,406 | 24 + 614 = 638 | 38.71 / 34.25 ms |
| First `disk` summary | 28 + 1,328 = 1,356 | 28 + 497 = 525 | 53.33 / 52.98 ms |
| First focused read | 34 + 148 = 182 | 34 + 110 = 144 | 35.07 / 35.09 ms |
| Repeated unchanged live read | 28 + 29 = 57 | 28 + 10 = 38 | 16.56 / 16.51 ms |
| Edit by neighbor and verify saved value | 70 + 13 = 83 | 46 + 1 = 47 | 35.82 / 35.85 ms |
| Focused read and verified save | 96 + 161 = 257 | 74 + 111 = 185 | 97.03 / 99.50 ms |

With the `search` profile, exposed schemas plus startup instructions fell from 2,614 to 2,169 tokens. This cost is measured separately from the table. The `json` format gives the original named fields and revision metadata on request.

### Two architecture stages

Stage 1 binds all work to the selected project and records a versioned operation receipt. Stage 2 adds shared node IDs, a separate patch base, and native filtering. The focused case selects one node in the graph with 240 Print String calls. Native bytes are measured on the decoded response before the MCP server compacts it.

| Measurement | Stage 1 | Stage 2 |
| --- | ---: | ---: |
| Nodes returned by Unreal for one focused read | 246 | 1 |
| Bytes returned by Unreal for one focused read | 116,759 | 828 |
| Focused read with an open session | 16.41 ms / 182 tokens | 16.51 ms / 188 tokens |
| First auto read in a new session | 35.78 ms / 1389 tokens | 33.28 ms / 1431 tokens |

The focused native response shrank by 99.3%. The warm end-to-end time includes the editor's dispatch. The first read includes the project handshake.

### Full edit cycle

The cycle ends with verification of the saved value. The K2 short-reply path includes verification in the same call as applying, compiling and saving. The full-report paths also use a separate MCP read. Each cell gives median wall time, total tokens and MCP call count.

| Starting point for read-based variants | Stock MCP | K2 pin detail and read-back | K2 automatic pin lookup and read-back | K2 verified save | K2 direct title and known old value | K2 direct title and neighbor |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Target node already known | 118.13 ms / 1,091 / 5 | 107.02 ms / 821 / 3 | 107.01 ms / 603 / 3 | 91.76 ms / 267 / 2 | 74.89 ms / 84 / 1 | 76.04 ms / 89 / 1 |
| Initial whole-graph summary | 113.33 ms / 2,085 / 5 | 113.12 ms / 2,250 / 4 | 96.52 ms / 1,829 / 3 | 92.43 ms / 1,508 / 2 | 79.67 ms / 84 / 1 | 73.58 ms / 89 / 1 |

Both direct variants receive enough context in the patch to skip the initial MCP read. The fixture has 12 Print String nodes with the same title. The neighbor variant receives the title, pin, new value and a connection to BeginPlay. The previous pin value is absent from the request. The single-node fixture also compares direct title selection (69.58 ms / 78 / 1) with reading before editing (85.40 ms / 249 / 2). The figures give time, tokens and calls.

### Focused saved-pin verification

Both variants use the same two-ended selector, compile check and short reply. Full verification adds `verify: "full"` to the request. The 240-call fixture resolves the endpoints through two incoming reroutes and one outgoing reroute. Each measured edit is checked independently by an uncached disk read outside the timer.

| Print String nodes | Full verification | Focused verification |
| ---: | ---: | ---: |
| 12 | 41.34 ms / 112 tokens | 32.90 ms / 108 tokens |
| 240 | 228.54 ms / 112 tokens | 140.97 ms / 108 tokens |

For one pin on the large fixture, the internal verification receipt was 826 bytes in focused mode and 796,034 bytes in full mode. The MCP reply stays at 13 tokens.

### Two edits in the same graph

The two cases use the same neighbor selectors and automatic verification. A separate call compiles and saves each edit. A batch compiles and saves both edits once. The starting values are restored after each set of trials.

| Print String nodes | Two calls | One batch |
| ---: | ---: | ---: |
| 12 | 68.14 ms / 203 tokens | 34.75 ms / 143 tokens |
| 240 | 287.32 ms / 203 tokens | 147.11 ms / 143 tokens |

### Replays, the Rust worker and dependent Blueprints

Each cell gives the median time, total request and response tokens, and MCP call count. The parent and child have small, linked graphs. The repeated patch independently verifies the same disk value and returns `changed:false`.

| Scenario | Comparison | Result with the optimization |
| --- | ---: | ---: |
| One scalar patch | Changed value 37.45 ms / 81 / 1 | Already applied 17.75 ms / 85 / 1 |
| Two dependent Blueprints | Separate patches 66.60 ms / 162 / 2 | One patch 36.30 ms / 128 / 1 |
| Read one saved node | New Rust process 18.03 ms / 407 / 1 | Warm Rust worker 1.65 ms / 407 / 1 |
| Verify a repeated edit | New Rust process 33.70 ms / 74 / 1 | Warm Rust worker 17.07 ms / 74 / 1 |

The child-first test renamed an argument of a parent function and preserved the child call's default value. A locked-child test confirmed that an error reports the parent file that was saved before it. The worker survived an application error, restarted after process termination and closed on MCP disconnect.

### Read and patch checks

| Scenario | Baseline | Unified reader or patch |
| --- | ---: | ---: |
| First read, compact editor view | Stock MCP 14.50 ms / 1,456 | Auto 33.28 ms / 1,431 |
| First read, saved graph | Disk with pin detail 48.67 ms / 2,241 | Default disk 55.93 ms / 1,373 |
| Repeat saved graph read by absolute filename | Legacy K2 disk reader 2.56 ms / 2,314 | Default disk 1.81 ms / 78 |
| One saved pin changed | Disk with pin detail 27.82 ms / 85 | Default disk 25.14 ms / 191 |
| One unsaved pin changed | Stock MCP 16.00 ms / 1,455 | Auto 17.10 ms / 178 |
| Inspect one pin, change it, compile and save | Stock MCP 101.25 ms / 1,584 | K2 pin detail and patch 90.31 ms / 621 |
| Full standalone Rust parser report | Stock Rust 18.44 ms / 349 | K2 Rust 17.89 ms / 352 |

Smoke checks exercised incoming and outgoing neighbor selection, invalid direction and pin, malformed selectors, ambiguous matches and incorrect expected values. Verified patches also passed an independent read of the saved package.
