# K2 Workbench

K2 Workbench is an Unreal Editor plugin and MCP server for Blueprint inspection, verified edits, Git diffs, and Play In Editor (PIE) profiling. It can read saved Blueprints and compare Git revisions while Unreal Editor is closed.

## What it does

- Read live or saved Blueprint graphs. Filter by node, request pins when needed, read several saved graphs at once, and receive deltas for repeated reads.
- Apply Blueprint patches, including nodes, wires, pin values, function signatures, and local variables. A saved patch compiles the Blueprint and verifies the result against the written package.
- Compare selected graphs across Git revisions without switching branches. Git LFS assets are supported. The default diff reports changes to pins and links.
- Run Unreal Automation and PIE, send virtual mouse and keyboard input to PIE, and capture the full viewport or a cropped region.
- Sample PIE frame timings, compare saved runs, and record and summarize Unreal Insights traces.

## Build and install

Win64 packages are built for Unreal Engine **5.6.1** and **5.8.4**. Choose the installer ZIP that matches your engine build. Running the MCP server requires Node.js 20 or later.

1. Extract the ZIP and run `BuildAndInstall.bat` from the `K2Workbench` folder. It detects a matching Epic Games Launcher installation and installs to `Engine/Plugins/Marketplace/K2Workbench`. The installer enables K2 Workbench by default in editors using that engine.
2. Enable **K2 Workbench** in the project. Restart any open Unreal Editor and MCP server after installing an update.

For a custom engine location, pass its path or set `UE_ROOT`.

```bat
BuildAndInstall.bat "D:\Unreal\UE_5.8"
```

### Connect an MCP client

Configure your MCP client to run `node` with the full path to `mcp-server/dist/index.js` in the installed plugin. To register it in Codex, use your installation path.

```powershell
codex mcp add k2_workbench -- node 'C:\Program Files\Epic Games\UE_5.6\Engine\Plugins\Marketplace\K2Workbench\mcp-server\dist\index.js'
```

K2 listens on `127.0.0.1:18765`. To check the connection, run `node '<plugin path>\mcp-server\dist\index.js' --doctor` directly. For offline reads or several editors, see [Project and editor selection](docs/Workbench-Guide.md#project-and-editor-selection).

## Quick start

The default `compact` profile exposes one tool, `k2_call`. Pass the JSON examples as arguments to that tool. Check which project the editor is serving before editing.

```json
{"op":"unreal_ping","args":{}}
```

Use `read` to focus on the relevant graph or node.

```json
{"op":"read","args":{"path":"/Game/BP_Example","graphName":"EventGraph","match":"Print"}}
```

The default `source:"auto"` can read unsaved editor state. Set `source:"disk"` to read the saved package or `source:"live"` to require the editor. Look up any operation with `{"op":"read"}` or load several schemas with `{"docs":["read","patch","diff"]}`.

Use `set` to update the text on a saved test Blueprint with a matching Print String node.

```json
{"op":"set","args":{"path":"/Game/BP_Example","pinName":"title:Print String.InString","from":"Event BeginPlay","value":"Hello from K2"}}
```

`set` compiles, saves, and checks the written value. For structural changes, use `patch` to preview a batch or pass `save:true` to persist and verify it.

## Documentation and development

- [Usage guide](docs/Workbench-Guide.md) covers patches, local and custom types, compact reads, Git diff, PIE, Automation, and profiling.
- [Architecture](ARCHITECTURE.md) explains the editor, MCP, and Rust components.
- [Rust CLI](rust-uasset/README.md) covers standalone asset reads and the offline workflows.
- [Benchmarks](docs/Benchmark.md) gives the measurement method and results.
- [Building from source](docs/Release-Packaging.md) covers source builds, Win64 archives, and project-only installation.

Run the TypeScript and Rust checks from the repository root.

```powershell
npm --prefix mcp-server ci
npm --prefix mcp-server test
cargo test --locked --manifest-path rust-uasset/Cargo.toml
```

For project-specific C++ builds, copy `mcp-server/build-targets.example.json` to the ignored `mcp-server/build-targets.json` and fill in your local paths. For isolated builds, set `UNREAL_ENGINES` to a semicolon-separated list of engine directories and run `npm --prefix mcp-server run check:engines`.

## License

K2 Workbench uses the [MIT license](LICENSE). The vendored Rust asset reader uses [MIT No Attribution (MIT-0)](rust-uasset/LICENSE). See [Third-party notices](ThirdPartyNotices.md) for source revisions and redistribution notices.
