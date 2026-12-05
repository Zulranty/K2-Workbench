param(
    [Parameter(Mandatory)][string]$EngineRoot,
    [Parameter(Mandatory)][string]$StockPlugin,
    [Parameter(Mandatory)][string]$WorkbenchPlugin,
    [Parameter(Mandatory)][string]$Directory,
    [ValidateRange(1024, 65535)][int]$StockPort = 18766,
    [ValidateRange(1024, 65535)][int]$WorkbenchPort = 18765
)

$ErrorActionPreference = 'Stop'
if ($StockPort -eq $WorkbenchPort) { throw 'Use distinct bridge ports.' }
$existingListeners = Get-NetTCPConnection -State Listen -LocalPort $StockPort,$WorkbenchPort -ErrorAction SilentlyContinue
if ($existingListeners) { throw 'One of the requested bridge ports is already listening.' }
$projectDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Directory)
if (Test-Path -LiteralPath $projectDir) { throw "Fixture directory already exists: $projectDir" }
$editor = (Resolve-Path -LiteralPath (Join-Path $EngineRoot 'Engine/Binaries/Win64/UnrealEditor.exe')).Path
$packages = @{
    UnrealMCPBridge = (Resolve-Path -LiteralPath $StockPlugin).Path
    K2Workbench = (Resolve-Path -LiteralPath $WorkbenchPlugin).Path
}
foreach ($plugin in $packages.Keys) {
    if (!(Test-Path -LiteralPath (Join-Path $packages[$plugin] ($plugin + '.uplugin')) -PathType Leaf)) {
        throw "Missing packaged descriptor for $plugin."
    }
}
New-Item -ItemType Directory -Path (Join-Path $projectDir 'Plugins'),(Join-Path $projectDir 'Content') | Out-Null
foreach ($plugin in $packages.Keys) {
    $destination = Join-Path $projectDir "Plugins/$plugin"
    New-Item -ItemType Directory -Path $destination | Out-Null
    Copy-Item -LiteralPath (Join-Path $packages[$plugin] ($plugin + '.uplugin')),(Join-Path $packages[$plugin] 'Binaries') -Destination $destination -Recurse
}
$projectPath = Join-Path $projectDir 'K2Benchmark.uproject'
@{
    FileVersion = 3
    Plugins = @(
        @{ Name = 'K2Workbench'; Enabled = $true }
        @{ Name = 'UnrealMCPBridge'; Enabled = $true }
        @{ Name = 'RustUAssetEditor'; Enabled = $false }
    )
} | ConvertTo-Json -Depth 3 | Set-Content -LiteralPath $projectPath -Encoding utf8
'Disposable Blueprint benchmark project' | Set-Content -LiteralPath (Join-Path $projectDir '.k2-workbench-benchmark') -Encoding utf8
$proc = Start-Process -FilePath $editor -ArgumentList @(
    ('"' + $projectPath + '"'), '-nullrhi', '-NoSound', '-NoSplash', '-unattended', '-nop4',
    "-MCPBridgePort=$StockPort", "-K2WorkbenchPort=$WorkbenchPort", '-MCPKeepEditorThrottle', '-K2KeepEditorThrottle'
) -WindowStyle Hidden -PassThru
[PSCustomObject]@{ Project = $projectPath; Pid = $proc.Id; StockPort = $StockPort; WorkbenchPort = $WorkbenchPort }
