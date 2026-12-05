# Third-party notices

## Incorporated source

| Component | Source revision | License and notice |
| --- | --- | --- |
| Unreal MCP editor bridge and Node server | [qiqt/unreal-mcp at d1a8539](https://github.com/qiqt/unreal-mcp/tree/d1a85396d9c62328521256005fe7c420725651cc) | [MIT](LICENSE), Copyright (c) 2026 Ziggy |
| Rust asset reader and its original test fixtures | [tera8m4/rust-uasset at a1e2896](https://github.com/tera8m4/rust-uasset/tree/a1e2896fe217139b74cdb9622dc289a27904151e) | [MIT-0](rust-uasset/LICENSE), Copyright 2025 tera8 |

K2 Workbench contains modified versions of both components. The Rust CLI changes, including its compact Blueprint patch and editor transport commands, are distributed under the MIT-0 license in `rust-uasset`. The native RustUAssetEditor integration comes from the locally developed editor extension for those commands. The integrated C++ code is part of K2 Workbench under the root MIT license.

The original Unreal MCP documentation and demo images came from the Unreal MCP revision listed above. Its source history introduced `MCPConsole.cpp` and `MCPLogCapture.h` in [9a11f40](https://github.com/qiqt/unreal-mcp/commit/9a11f40), `MCPImportAsset.cpp` and `MCPMaterialGraph.cpp` in [c4566a6](https://github.com/qiqt/unreal-mcp/commit/c4566a6), `MCPInput.cpp` in [07fb4ae](https://github.com/qiqt/unreal-mcp/commit/07fb4ae), `MCPLiveCoding.cpp` in [abf326f](https://github.com/qiqt/unreal-mcp/commit/abf326f), and `MCPSequence.cpp` in [166004f](https://github.com/qiqt/unreal-mcp/commit/166004f). These files carry upstream file-level Epic notices, which are preserved alongside the upstream MIT license.

## Packaged dependencies

- The Node runtime dependencies are installed from `mcp-server/package-lock.json`. Their license files are in the packaged `mcp-server/node_modules` tree.
- The Rust dependencies are resolved from `rust-uasset/Cargo.lock`. The Win64 packaging script collects their license notices into `Tools/rust-dependencies.txt` alongside `uasset.exe`.

Unreal Engine is a separate installation governed by the [Unreal Engine EULA](https://www.unrealengine.com/eula/unreal). The release archives require that installation. The license terms for Unreal Engine and its distribution channels apply independently of the licenses in this repository.
