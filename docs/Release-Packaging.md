# Release packaging

## Build from source

Source builds require the Unreal Engine editor C++ toolchain, Node.js 20 or later, and Rust 1.85 or later. Run `BuildAndInstall.bat` from the checkout. It builds the plugin and installs it into the detected engine. Pass an engine path or set `UE_ROOT` to select one. A checkout inside `Engine/Plugins` builds and installs in place.

## Create a Win64 release

Run the package script in PowerShell from the source checkout. Use the Unreal Engine installation that matches the release target.

```powershell
.\scripts\Package.ps1 -EngineRoot 'C:\Program Files\Epic Games\UE_5.6' `
  -Output '.\.build\ue56\K2Workbench' `
  -Archive '.\.build\dist\K2Workbench-0.1.2-UE5.6.1-Win64.zip'
```

For UE 5.8, use its engine path, output directory and archive name. `-Archive` creates an installable ZIP and a `.sha256` checksum. Debug symbols stay in the local build directory.

For a project-only installation, copy the packaged `K2Workbench` folder into the project's `Plugins` folder and enable the plugin in Unreal Editor.
