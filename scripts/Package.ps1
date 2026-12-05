param(
    [Parameter(Mandatory)][string]$EngineRoot,
    [Parameter(Mandatory)][string]$Output,
    [string]$Archive
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$engine = (Resolve-Path -LiteralPath $EngineRoot).Path
$destination = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)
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
& cargo build --manifest-path $cargoManifest --release --locked --bin uasset
if ($LASTEXITCODE -ne 0) { throw 'Rust release build failed.' }

$nodePackage = Join-Path $root 'mcp-server'
Push-Location -LiteralPath $nodePackage
try {
    & npm.cmd ci --ignore-scripts
    if ($LASTEXITCODE -ne 0) { throw 'npm ci failed.' }
    & npm.cmd run emit
    if ($LASTEXITCODE -ne 0) { throw 'MCP server build failed.' }
} finally { Pop-Location }

& (Join-Path $engine 'Engine/Build/BatchFiles/RunUAT.bat') BuildPlugin "-Plugin=$staged/K2Workbench.uplugin" "-Package=$destination" -TargetPlatforms=Win64 -NoXGE -WaitForUATMutex
if ($LASTEXITCODE -ne 0) { throw 'Unreal BuildPlugin failed.' }

$runtime = Join-Path $destination 'mcp-server'
$tools = Join-Path $destination 'Tools'
$installerScripts = Join-Path $destination 'scripts'
New-Item -ItemType Directory -Path $runtime,$tools,$installerScripts | Out-Null
Copy-Item -LiteralPath (Join-Path $root 'BuildAndInstall.bat') -Destination $destination
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'BuildAndInstall.ps1') -Destination $installerScripts
foreach ($name in 'package.json','package-lock.json','dist') {
    Copy-Item -LiteralPath (Join-Path $nodePackage $name) -Destination $runtime -Recurse
}
Copy-Item -LiteralPath (Join-Path $root 'rust-uasset/target/release/uasset.exe') -Destination $tools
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

