param(
    [Parameter(Mandatory)][string]$Manifest,
    [Parameter(Mandatory)][string]$Destination
)

$ErrorActionPreference = 'Stop'
$metadata = & cargo metadata --manifest-path $Manifest --format-version 1 --locked --filter-platform x86_64-pc-windows-msvc
if ($LASTEXITCODE -ne 0) { throw 'Could not list Rust dependencies.' }
$packageGraph = $metadata | ConvertFrom-Json
$lines = [Collections.Generic.List[string]]::new()
$lines.Add('Rust build dependency license notices')
foreach ($pkg in ($packageGraph.packages | Where-Object { $_.source } | Sort-Object name,version)) {
    $lines.Add("`n$($pkg.name) $($pkg.version) | $($pkg.license) | $($pkg.repository)")
    $dir = Split-Path -Parent $pkg.manifest_path
    foreach ($notice in (Get-ChildItem -LiteralPath $dir -File | Where-Object { $_.Name -match '^(LICENSE|COPYING|NOTICE|COPYRIGHT)([._-]|$)' } | Sort-Object Name)) {
        $lines.Add("`n$($notice.Name)")
        $lines.Add((Get-Content -LiteralPath $notice.FullName -Raw -Encoding utf8))
    }
}
$lines | Set-Content -LiteralPath $Destination -Encoding utf8
