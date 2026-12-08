param(
    [Parameter(Mandatory)][string]$EngineRoot,
    [Parameter(Mandatory)][string]$Output,
    [string]$Archive
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$engine = (Resolve-Path -LiteralPath $EngineRoot).Path
$destination = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)
$profilePath = [Environment]::GetFolderPath('UserProfile')
$cargoHome = if ($env:CARGO_HOME) { [IO.Path]::GetFullPath($env:CARGO_HOME) } else { Join-Path $profilePath '.cargo' }
$localPaths = @($root, $engine, $destination, $profilePath, $cargoHome, $env:TEMP) | Where-Object { $_ } | Sort-Object -Unique

function Assert-NoLocalBinaryPaths([string]$File, [string[]]$Paths) {
    $bytes = [IO.File]::ReadAllBytes($File)
    $strings = @(
        [Text.Encoding]::UTF8.GetString($bytes)
        [Text.Encoding]::Unicode.GetString($bytes)
        [Text.Encoding]::Unicode.GetString($bytes, 1, $bytes.Length - 1)
    )
    foreach ($text in $strings) {
        $normalized = $text.Replace('\', '/')
        foreach ($path in $Paths) {
            $prefix = $path.Replace('\', '/').TrimEnd('/') + '/'
            if ($normalized.IndexOf($prefix, [StringComparison]::OrdinalIgnoreCase) -ge 0) {
                throw "Local build path in $(Split-Path -Leaf $File). Check compiler path remapping."
            }
        }
    }
}

if ((Split-Path -Leaf $destination) -ne 'K2Workbench') {
    throw 'The packaged plugin folder must be named K2Workbench.'
}
if (Test-Path -LiteralPath $destination) { throw "Output already exists: $destination" }
if ($Archive) {
    $Archive = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Archive)
    if ([IO.Path]::GetExtension($Archive) -ne '.zip' -or
        $Archive.StartsWith($destination + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Archive must be a .zip file outside the packaged plugin folder.'
    }
    if ((Test-Path -LiteralPath $Archive) -or (Test-Path -LiteralPath "$Archive.sha256")) {
        throw "Archive or checksum already exists: $Archive"
    }
}
$buildScratch = Join-Path $root ('.build/package-input-' + [guid]::NewGuid().ToString('N'))
$staged = Join-Path $buildScratch 'K2Workbench'
New-Item -ItemType Directory -Path $staged | Out-Null
foreach ($name in 'K2Workbench.uplugin','Source','Config','README.md','ARCHITECTURE.md','LICENSE','ThirdPartyNotices.md') {
    Copy-Item -LiteralPath (Join-Path $root $name) -Destination $staged -Recurse
}
$rLicense = Join-Path $staged 'rust-uasset'
New-Item -ItemType Directory -Path $rLicense | Out-Null
Copy-Item -LiteralPath (Join-Path $root 'rust-uasset/LICENSE'),(Join-Path $root 'rust-uasset/README.md') -Destination $rLicense
$docs = Join-Path $staged 'docs'
New-Item -ItemType Directory -Path $docs | Out-Null
foreach ($name in 'Workbench-Guide.md','Release-Packaging.md','Benchmark.md','Blueprint-Read-Comparison.md','Lifecycle-Search-Benchmark.md','benchmark-results.json','benchmark-compact-mcp.json','benchmark-compact-catalog.json','benchmark-graph-workflows.json') {
    $source = Join-Path $root "docs/$name"
    if (Test-Path -LiteralPath $source -PathType Leaf) { Copy-Item -LiteralPath $source -Destination $docs }
}

$cargoManifest = Join-Path $root 'rust-uasset/Cargo.toml'
$rustBinary = Join-Path $root 'rust-uasset/target/release/uasset.exe'
$previousRustFlags = $env:CARGO_ENCODED_RUSTFLAGS
$separator = [char]0x1f
$rustFlags = if ($previousRustFlags) { $previousRustFlags -split $separator } elseif ($env:RUSTFLAGS) { $env:RUSTFLAGS -split ' +' }
try {
    $env:CARGO_ENCODED_RUSTFLAGS = (@($rustFlags | Where-Object { $_ }) + @(
        '--remap-path-prefix', "$root=/K2Workbench",
        '--remap-path-prefix', "$cargoHome=/cargo"
    )) -join $separator
    & cargo build --manifest-path $cargoManifest --release --locked --bin uasset
    if ($LASTEXITCODE -ne 0) { throw 'Rust release build failed.' }
} finally { $env:CARGO_ENCODED_RUSTFLAGS = $previousRustFlags }
Assert-NoLocalBinaryPaths $rustBinary $localPaths

$nodePackage = Join-Path $root 'mcp-server'
Push-Location -LiteralPath $nodePackage
try {
    & npm.cmd ci --ignore-scripts
    if ($LASTEXITCODE -ne 0) { throw 'npm ci failed.' }
    & npm.cmd run emit
    if ($LASTEXITCODE -ne 0) { throw 'MCP server build failed.' }
} finally { Pop-Location }

$nativeStage = Join-Path $buildScratch 'UnrealPackage'
# Let UAT stage the plugin, then invoke UBT directly so compiler flags reach the native build.
& (Join-Path $engine 'Engine/Build/BatchFiles/RunUAT.bat') BuildPlugin "-Plugin=$staged/K2Workbench.uplugin" "-Package=$nativeStage" -NoHostPlatform -NoTargetPlatforms -NoDeleteHostProject -WaitForUATMutex
if ($LASTEXITCODE -ne 0) { throw 'Unreal plugin staging failed.' }

$hostRoot = Join-Path $nativeStage 'HostProject'
$hostPlugin = Join-Path $hostRoot 'Plugins/K2Workbench'
$manifestFile = Join-Path $hostRoot 'Saved/Manifest-UnrealEditor.xml'
$engineBinaries = Join-Path $engine 'Engine/Binaries'
$ubt = Join-Path $engineBinaries 'DotNET/UnrealBuildTool/UnrealBuildTool.dll'
$runtimeConfig = Get-Content -LiteralPath ([IO.Path]::ChangeExtension($ubt, '.runtimeconfig.json')) -Raw | ConvertFrom-Json
$dotnetVersion = [version]$runtimeConfig.runtimeOptions.framework.version
$dotnet = Get-ChildItem -LiteralPath (Join-Path $engineBinaries 'ThirdParty/DotNet') -Directory |
    Where-Object { $_.Name -like "$($dotnetVersion.Major).$($dotnetVersion.Minor)*" } |
    ForEach-Object { Join-Path $_.FullName 'win-x64/dotnet.exe' } |
    Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
if (-not $dotnet) { throw "Bundled .NET runtime for UnrealBuildTool was not found." }
$pathTrimFlags = @($engine, $hostRoot) | ForEach-Object {
    '"/d1trimfile:' + $_.TrimEnd('\', '/') + '\\"'
}
$buildArgs = @($ubt, 'UnrealEditor', 'Win64', 'Development', "-Project=$hostRoot/HostProject.uproject",
    "-Plugin=$hostPlugin/K2Workbench.uplugin", "-Manifest=$manifestFile", '-NoUBTMakefiles', '-NoHotReload',
    '-OverrideBuildEnvironment', '-NoXGE', "-CompilerArguments=$($pathTrimFlags -join ' ')")
# Keep quotes inside the compiler argument intact on both Windows PowerShell and PowerShell 7.
$commandLine = ($buildArgs | ForEach-Object { '"' + ($_ -replace '(\\*)"', '$1$1\"' -replace '(\\+)$', '$1$1') + '"' }) -join ' '
$buildLog = Join-Path $buildScratch 'unreal-build.log'
$buildErrors = Join-Path $buildScratch 'unreal-build-errors.log'
$build = Start-Process -FilePath $dotnet -ArgumentList $commandLine -Wait -PassThru -NoNewWindow `
    -RedirectStandardOutput $buildLog -RedirectStandardError $buildErrors
Get-Content -LiteralPath $buildLog -Tail 18
if ($build.ExitCode -ne 0) {
    Get-Content -LiteralPath $buildErrors -Tail 18
    throw "Unreal editor module build failed. See $buildLog"
}

New-Item -ItemType Directory -Path $destination | Out-Null
Get-ChildItem -LiteralPath $nativeStage -Force | Where-Object Name -ne 'HostProject' | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination $destination -Recurse
}
[xml]$manifest = Get-Content -LiteralPath $manifestFile -Raw
$generated = Get-ChildItem -LiteralPath (Join-Path $hostPlugin 'Intermediate/Build') -Directory -Recurse -Filter 'Inc' |
    ForEach-Object {
        Get-ChildItem -LiteralPath $_.FullName -File -Recurse -Include '*.h','*.cpp' | Select-Object -ExpandProperty FullName
    }
$nativePrefix = $hostPlugin + [IO.Path]::DirectorySeparatorChar
foreach ($file in (@($manifest.BuildManifest.BuildProducts.string) + @($generated) | Sort-Object -Unique)) {
    if ($file.StartsWith($nativePrefix, [StringComparison]::OrdinalIgnoreCase) -and [IO.Path]::GetExtension($file) -ne '.pdb') {
        $target = Join-Path $destination ($file.Substring($nativePrefix.Length))
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
        Copy-Item -LiteralPath $file -Destination $target
    }
}
Assert-NoLocalBinaryPaths (Join-Path $destination 'Binaries/Win64/UnrealEditor-K2Workbench.dll') $localPaths

$runtime = Join-Path $destination 'mcp-server'
$tools = Join-Path $destination 'Tools'
$installerScripts = Join-Path $destination 'scripts'
New-Item -ItemType Directory -Path $runtime,$tools,$installerScripts | Out-Null
Copy-Item -LiteralPath (Join-Path $root 'BuildAndInstall.bat') -Destination $destination
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'BuildAndInstall.ps1') -Destination $installerScripts
foreach ($name in 'package.json','package-lock.json','dist') {
    Copy-Item -LiteralPath (Join-Path $nodePackage $name) -Destination $runtime -Recurse
}
Copy-Item -LiteralPath $rustBinary -Destination $tools
& (Join-Path $PSScriptRoot 'Collect-RustNotices.ps1') -Manifest $cargoManifest -Destination (Join-Path $tools 'rust-dependencies.txt')
Push-Location -LiteralPath $runtime
try {
    & npm.cmd ci --omit=dev --ignore-scripts
    if ($LASTEXITCODE -ne 0) { throw 'MCP runtime installation failed.' }
} finally { Pop-Location }
Write-Output "Packaged K2 Workbench at $destination"

if ($Archive) {
    Add-Type -AssemblyName System.IO.Compression
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Archive) | Out-Null
    $archiveTemp = "$Archive.$([guid]::NewGuid().ToString('N')).tmp"
    try {
        $zip = [IO.Compression.ZipFile]::Open($archiveTemp, [IO.Compression.ZipArchiveMode]::Create)
        try {
            Get-ChildItem -LiteralPath $destination -File -Recurse -Force | Sort-Object FullName | ForEach-Object {
                if ($_.Extension -ne '.pdb') {
                    $relative = $_.FullName.Substring($destination.Length + 1).Replace('\', '/')
                    [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $_.FullName, "K2Workbench/$relative") | Out-Null
                }
            }
        } finally { $zip.Dispose() }
        $hash = (Get-FileHash -LiteralPath $archiveTemp -Algorithm SHA256).Hash.ToLowerInvariant()
        Move-Item -LiteralPath $archiveTemp -Destination $Archive
        [IO.File]::WriteAllText("$Archive.sha256", "$hash  $(Split-Path -Leaf $Archive)`n")
    } finally {
        if (Test-Path -LiteralPath $archiveTemp) { Remove-Item -LiteralPath $archiveTemp }
    }
    Write-Output "Created $Archive and SHA-256 checksum"
}

