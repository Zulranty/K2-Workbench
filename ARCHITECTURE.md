# K2 Workbench architecture

K2 Workbench ships as one editor plugin with a native Unreal module, an MCP adapter in Node.js and the `uasset` executable in Rust. MCP and the editor-backed Rust CLI use the same native Blueprint patch pipeline and the same Rust receipt reader.

| Component | Responsibility |
| --- | --- |
| MCP adapter | Resolve the project and source, expose tools, and keep compact read cursors. |
| Unreal module | Resolve mounted assets, inspect live graphs, apply edits on the game thread, compile and save packages. |
| Rust runtime | Inspect saved packages, maintain the disk read cache, and independently verify recorded package versions. The MCP session reuses a local Rust worker. |

## Project identity

A Workbench session binds to a canonical `.uproject` path. `K2_PROJECT` can set that path explicitly. The initial editor handshake checks the binding, and each guarded request includes the editor's expected project path. Unreal checks it before dispatch. If the editor becomes unavailable, `auto` resolves project-relative assets under the same bound project. An explicit absolute filename in `disk` mode can inspect a standalone asset.

## Saved operations

The native pipeline prepares all requested assets and applies operations before compilation and saving. Each package carries its compile result, save path and verification data through the ordered pipeline. The editor records each completed save and the BLAKE3 version of the resulting package. If a batch fails while writing, its receipt identifies the packages that were already saved.

A saved MCP patch uses an operation ID and writes its native receipt to the same project-local store used by the Rust CLI. The store is under `Saved/K2WorkbenchAsset/requests`. Reusing an operation ID with the same patch returns the existing result. Reusing the ID with different inputs is rejected. MCP exposes `k2_patch_status` and the CLI exposes `uasset compile --request-status` for recovering a recorded result.

Rust opens the package and hashes the same bytes it will use for verification. A newer version produces a `superseded` result. For a matching version, Rust compares the selected pin facts or the full graph snapshot requested by the edit. The persisted result records that verification for later receipt queries. Supported scalar no-ops use the same check and skip compile and save.

## Blueprint views

The compact live and disk views identify nodes by a shared short GUID, lengthened when prefixes collide. A node with no usable or unique GUID uses its object name. Native node detail and patch commands both resolve those addresses. The legacy and Workbench summary commands share one native graph reader, which filters Workbench `match` queries before building the live response. The Rust reader projects canonical IDs over saved graphs. Detailed saved pins retain their existing patch addresses.

`rev` identifies a representation for delta reads. `editBase` identifies the saved package version for a guarded patch. A clean live view can expose the same `editBase` as a disk view of that package. Unsaved editor state has its own live revision.

Live view history is bounded inside the MCP session. Disk snapshots and their view history are kept by the Rust cache. Package fingerprints invalidate disk reads. The focused and full views keep separate cursors.

Field selections have separate MCP cursors and Rust cache keys. Live selections skip unwanted pin traversal and Rust builds only the requested portion of a summary. The compact gateway can publish a large response as a content-addressed local file while leaving the underlying snapshot and cursor rules in place.

The MCP adapter renders the default summary as positional rows and shares node titles, types and common values within each reply. A summary with named fields is available with `format: "json"`. Both representations use the same source, filtering and cursor. The single-pin MCP call delegates to the same patch and saved-receipt pipeline as a batch patch.

## MCP discovery

The default profile advertises `k2_call` for discovery, operation documentation and execution. Each registered operation owns its schema, handler and discovery metadata. An alias with a different input shape validates and documents that shape before forwarding to the named operation. The compact graph summary builds its positional rows before the MCP response is serialized. Explicit named-tool profiles remain available for clients that prefer standalone definitions.

## Editor and offline workflows

The Unreal module owns Automation control, play-session placement, functional tests, runtime inspection, screenshots and graph clipboard I/O. The adapter waits for observed PIE or test state and assembles the requested runtime samples. Blueprint placement uses the same policy as graph building. The native handler validates selected positions and records the move as one transaction.

Virtual input is scheduled on the editor's game thread. The game route passes key events to the chosen local controller and updates the scene viewport's cached pointer. The UI route hit-tests the chosen PIE window and gives Slate a separate user for widget events and capture. The adapter can load a local JSON plan and wait for one run receipt. Playback releases its own input on cancellation, completion and PIE teardown.

Profiling installs a frame callback only during an active sample or capture. The native recorder owns PIE lifetime, writes the completed artifact, and restores trace channel settings. The MCP adapter aggregates local samples, compares saved run IDs and runs the Unreal Insights exporter outside the editor process.

Clipboard fragments use Unreal's graph export and live compatibility check. Their boundary wires are returned to the caller. Local patch plans and clipboard imports enter the existing patch pipeline for compile, save and readback. The Rust executable owns offline backup and comparison. Comparison uses the same cache and graph representation as saved reads. PIE state stays live.

Git comparison resolves both refs per request and reads their committed blobs in one Git batch. Rust materializes and verifies LFS content in memory before passing it to the saved graph comparator. Historical views have their own bounded cache keys in the local client cache, with content fingerprints for reuse across refs. Both diff details use the same complete saved pin snapshot. The default compares canonical pin addresses and connections. Node detail projects full records for the affected nodes.

## Verification

The integration benchmark exercises both adapters against a disposable UE 5.6.1 project. It checks project routing, operation replay, superseded receipts, native filtering, and agreement between live and saved node IDs. The stock editor commands and the standalone Rust CLI keep their existing entry points. See [the benchmark guide](docs/Benchmark.md).
