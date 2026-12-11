[CmdletBinding()]
param([Parameter(Position = 0)] [string] $EngineRoot)

$ErrorActionPreference = 'Stop'
$pluginName = 'K2Workbench'
$descriptorName = "$pluginName.uplugin"
$manifestPath = 'Binaries\Win64\UnrealEditor.modules'
$repo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).ProviderPath
$versions = @('5.6', '5.8')

function Read-Json([string] $Path) {
    Get-Content -LiteralPath $Path -Raw | ConvertFrom-Json
}

function Get-Sha256([string] $Path) {
    $stream = [IO.File]::Open($Path, 'Open', 'Read', 'ReadWrite')
    try {
        $algorithm = [Security.Cryptography.SHA256]::Create()
        try { [BitConverter]::ToString($algorithm.ComputeHash($stream)).Replace('-', '').ToLowerInvariant() }
        finally { $algorithm.Dispose() }
    } finally { $stream.Dispose() }
}

function Get-Engine([string] $Path) {
    if (!$Path -or !(Test-Path -LiteralPath $Path -PathType Container)) { return }
    $root = (Resolve-Path -LiteralPath $Path).ProviderPath
    $engine = Join-Path $root 'Engine'
    $build = Join-Path $engine 'Build\Build.version'
    $modules = Join-Path $engine $manifestPath
    if (!(Test-Path -LiteralPath $build -PathType Leaf) -or !(Test-Path -LiteralPath $modules -PathType Leaf)) { return }
    $version = Read-Json $build
    $branch = "$($version.MajorVersion).$($version.MinorVersion)"
    $buildId = (Read-Json $modules).BuildId
    if ($branch -in $versions -and $buildId) {
        [pscustomobject]@{ Root = $root; Directory = $engine; BuildId = $buildId }
    }
}

function Find-Engine([string] $Path, [string] $RequiredBuildId) {
    if (!$Path) { $Path = $env:UE_ROOT }
    if ($Path) {
        $explicit = Get-Engine $Path
        if (!$explicit) { throw "No supported Unreal Engine 5.6 or 5.8 installation at $Path." }
        if ($RequiredBuildId -and $explicit.BuildId -cne $RequiredBuildId) {
            throw "BuildId mismatch. Package: $RequiredBuildId. Engine: $($explicit.BuildId)."
        }
        return $explicit
    }

    for ($dir = [IO.DirectoryInfo]::new($repo).Parent; $dir; $dir = $dir.Parent) {
        if ($dir.Name -eq 'Plugins' -and $dir.Parent.Name -eq 'Engine' -and $dir.Parent.Parent) {
            return (Find-Engine $dir.Parent.Parent.FullName $RequiredBuildId)
        }
    }

    $launcherPath = Join-Path $env:ProgramData 'Epic\UnrealEngineLauncher\LauncherInstalled.dat'
    $installed = if (Test-Path -LiteralPath $launcherPath -PathType Leaf) { (Read-Json $launcherPath).InstallationList }
    foreach ($version in $versions) {
        $locations = @(
            Get-ItemPropertyValue -LiteralPath "HKLM:\SOFTWARE\EpicGames\Unreal Engine\$version" -Name InstalledDirectory -ErrorAction SilentlyContinue
            Get-ItemPropertyValue -LiteralPath "HKLM:\SOFTWARE\WOW6432Node\EpicGames\Unreal Engine\$version" -Name InstalledDirectory -ErrorAction SilentlyContinue
            $installed | Where-Object AppName -EQ "UE_$version" | ForEach-Object InstallLocation
        )
        foreach ($location in $locations) {
            $candidate = Get-Engine $location
            if ($candidate -and (!$RequiredBuildId -or $candidate.BuildId -ceq $RequiredBuildId)) { return $candidate }
        }
    }
    $message = if ($RequiredBuildId) { "No Unreal Engine installation with BuildId $RequiredBuildId was detected." }
        else { 'Unreal Engine 5.6 or 5.8 was not detected.' }
    throw "$message Run BuildAndInstall.bat with the path to the engine installation."
}

function Find-OtherInstallations([IO.DirectoryInfo] $Directory, [string] $Destination) {
    foreach ($child in $Directory.EnumerateDirectories()) {
        if ($child.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint)) {
            $descriptor = Join-Path $child.FullName $descriptorName
            if (Test-Path -LiteralPath $descriptor -PathType Leaf) { $descriptor }
            continue
        }
        $descriptors = @($child.EnumerateFiles('*.uplugin'))
        if ($descriptors.Count) {
            $descriptors | Where-Object { $_.Name -eq $descriptorName -and $_.DirectoryName -ne $Destination } |
                Select-Object -ExpandProperty FullName
        } else {
            Find-OtherInstallations $child $Destination
        }
    }
}

function Assert-PluginLocation([string] $Plugins, [string] $Destination) {
    $other = @(Find-OtherInstallations ([IO.DirectoryInfo]::new($Plugins)) $Destination)
    if ($other.Count) { throw "Another $pluginName installation exists at $($other -join ', '). Keep one copy per engine." }
}

function Assert-OrdinaryDirectory([string] $Directory) {
    $item = Get-Item -LiteralPath $Directory -Force
    if (!$item.PSIsContainer -or $item.FullName -ne $Directory -or $item.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint)) {
        throw "Unexpected install directory: $Directory"
    }
}

function Remove-InstallerScratch([string] $Directory, [string] $Parent, [string] $Prefix) {
    if (!$Directory -or !(Test-Path -LiteralPath $Directory -PathType Container)) { return }
    $item = Get-Item -LiteralPath $Directory -Force
    if ($item.FullName -eq $Directory -and $item.Parent.FullName -eq $Parent -and $item.Name.StartsWith($Prefix) -and
        !$item.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint)) {
        Remove-Item -LiteralPath $item.FullName -Recurse -Force -ErrorAction Continue
    }
}

function Install-File([string] $Source, [string] $Target, [switch] $RefreshTimestamp) {
    if (!$RefreshTimestamp -and [IO.File]::Exists($Target) -and (Get-Sha256 $Source) -eq (Get-Sha256 $Target)) { return }
    $parent = Split-Path -Parent $Target
    [void][IO.Directory]::CreateDirectory($parent)
    $new = Join-Path $transaction ([guid]::NewGuid().ToString('N'))
    [IO.File]::Copy($Source, $new)
    # UBT uses modification times to invalidate cached rules and build inputs.
    [IO.File]::SetLastWriteTimeUtc($new, [DateTime]::UtcNow)
    $backup = $null
    if ([IO.File]::Exists($Target)) {
        $backup = "$new.old"
        [IO.File]::Replace($new, $Target, $backup)
    } else {
        [IO.File]::Move($new, $Target)
    }
    $changes.Add([pscustomobject]@{ Path = $Target; Backup = $backup; Directory = $false })
}

function Install-RuntimeDirectory([string] $Source, [string] $Name) {
    $target = Join-Path $destination $Name
    $new = Join-Path $transaction "$Name.new"
    Copy-Item -LiteralPath $Source -Destination $new -Recurse -Force
    $backup = $null
    if ([IO.Directory]::Exists($target)) {
        Assert-OrdinaryDirectory $target
        $backup = Join-Path $transaction "$Name.old"
        [IO.Directory]::Move($target, $backup)
    }
    $changes.Add([pscustomobject]@{ Path = $target; Backup = $backup; Directory = $true })
    [IO.Directory]::Move($new, $target)
}

$tempRoot = (Resolve-Path -LiteralPath ([IO.Path]::GetTempPath())).ProviderPath.TrimEnd('\')
$buildRoot = $null
$transaction = $null
$destination = $null
$preserveBackup = $false

try {
    $fromSource = Test-Path -LiteralPath (Join-Path $repo 'rust-uasset\Cargo.toml') -PathType Leaf
    $package = $repo
    $requiredBuildId = if (!$fromSource) {
        (Read-Json (Join-Path $package $manifestPath)).BuildId
    }
    $engine = Find-Engine $EngineRoot $requiredBuildId
    $plugins = Join-Path $engine.Directory 'Plugins'
    Assert-OrdinaryDirectory $plugins
    $inPlace = $repo.StartsWith($plugins + '\', [StringComparison]::OrdinalIgnoreCase)
    $destination = if ($inPlace) { $repo } else { Join-Path $plugins "Marketplace\$pluginName" }
    Assert-PluginLocation $plugins $destination

    if ($fromSource) {
        $buildRoot = Join-Path $tempRoot ("$pluginName-build-" + [guid]::NewGuid().ToString('N'))
        [void][IO.Directory]::CreateDirectory($buildRoot)
        $package = Join-Path $buildRoot $pluginName
        Write-Host "Building $pluginName for Win64 with $($engine.Root)"
        & (Join-Path $PSScriptRoot 'Package.ps1') -EngineRoot $engine.Root -Output $package
    }

    $manifest = Read-Json (Join-Path $package $manifestPath)
    if (!$manifest.BuildId -or $manifest.BuildId -cne $engine.BuildId) {
        throw "BuildId mismatch. Package: $($manifest.BuildId). Engine: $($engine.BuildId)."
    }
    $dll = $manifest.Modules.$pluginName
    if (!$dll -or [IO.Path]::GetFileName($dll) -ne $dll -or [IO.Path]::GetExtension($dll) -ne '.dll') {
        throw "Invalid module file in $manifestPath."
    }
    $dllPath = Join-Path $package "Binaries\Win64\$dll"
    foreach ($required in $descriptorName, 'Tools\uasset.exe', 'mcp-server\dist\index.js', 'mcp-server\node_modules\@modelcontextprotocol\sdk\package.json') {
        if (!(Test-Path -LiteralPath (Join-Path $package $required) -PathType Leaf)) { throw "Incomplete package: $required is missing." }
    }
    $hash = Get-Sha256 $dllPath
    $versionedModule = "UnrealEditor-$pluginName-$($hash.Substring(0, 12)).dll"

    $engineScratch = Join-Path $engine.Directory 'Intermediate'
    [void][IO.Directory]::CreateDirectory($engineScratch)
    Assert-OrdinaryDirectory $engineScratch
    $lock = [IO.File]::Open((Join-Path $engineScratch "$pluginName.install.lock"), 'OpenOrCreate', 'ReadWrite', 'None')
    try {
        Assert-PluginLocation $plugins $destination
        if (!$inPlace) {
            $marketplace = Split-Path -Parent $destination
            [void][IO.Directory]::CreateDirectory($marketplace)
            Assert-OrdinaryDirectory $marketplace
        }
        [void][IO.Directory]::CreateDirectory($destination)
        Assert-OrdinaryDirectory $destination
        foreach ($relative in 'Binaries', 'Binaries\Win64', 'Intermediate') {
            $directory = Join-Path $destination $relative
            if (Test-Path -LiteralPath $directory) { Assert-OrdinaryDirectory $directory }
        }
        $transaction = Join-Path $destination ('.k2-install-' + [guid]::NewGuid().ToString('N'))
        [void][IO.Directory]::CreateDirectory($transaction)
        Assert-OrdinaryDirectory $transaction
        $changes = [Collections.Generic.List[object]]::new()

        try {
            # Read the local descriptor for in-place installs.
            $installedDescriptor = Join-Path $destination $descriptorName
            $sourceDescriptor = if ($inPlace) { $installedDescriptor } else { Join-Path $package $descriptorName }
            $descriptor = Read-Json $sourceDescriptor
            $refreshRules = $false
            if (!$inPlace) {
                $previousVersion = $null
                if ([IO.File]::Exists($installedDescriptor)) {
                    try { $previousVersion = (Read-Json $installedDescriptor).Version }
                    catch { Write-Verbose "Replacing unreadable installed descriptor at $installedDescriptor." }
                }
                # An upgrade must invalidate UBT's cached rules even when their contents match.
                $refreshRules = $previousVersion -ne $descriptor.Version
            }

            if (!$inPlace) { Install-RuntimeDirectory (Join-Path $package 'mcp-server') 'mcp-server' }
            if (!$inPlace -or $fromSource) { Install-RuntimeDirectory (Join-Path $package 'Tools') 'Tools' }
            if ($package -ne $destination) {
                $entries = @('Binaries', 'Intermediate')
                if (!$inPlace) {
                    $entries += @('Source', 'Config', 'docs', 'rust-uasset', 'scripts',
                        'BuildAndInstall.bat', 'README.md', 'ARCHITECTURE.md', 'LICENSE', 'ThirdPartyNotices.md')
                }
                foreach ($entry in $entries) {
                    $source = Join-Path $package $entry
                    if (!(Test-Path -LiteralPath $source)) { continue }
                    foreach ($file in Get-ChildItem -LiteralPath $source -Recurse -File) {
                        $relative = $file.FullName.Substring($package.Length + 1)
                        if ($relative -eq $manifestPath -or $file.FullName -eq $dllPath -or $file.Extension -eq '.pdb') { continue }
                        $refreshRule = $refreshRules -and $file.Name.EndsWith('.Build.cs', [StringComparison]::OrdinalIgnoreCase)
                        Install-File $file.FullName (Join-Path $destination $relative) -RefreshTimestamp:$refreshRule
                    }
                }
            }
            $installedDll = Join-Path $destination "Binaries\Win64\$versionedModule"
            if ([IO.File]::Exists($installedDll) -and (Get-Sha256 $installedDll) -ne $hash) {
                throw "A different DLL already exists at $installedDll."
            }
            Install-File $dllPath $installedDll

            $manifest.Modules.$pluginName = $versionedModule
            $newManifest = Join-Path $transaction 'UnrealEditor.modules'
            [IO.File]::WriteAllText($newManifest, (($manifest | ConvertTo-Json -Depth 10) + [Environment]::NewLine))
            Install-File $newManifest (Join-Path $destination $manifestPath)

            # Engine plugins require an explicit default.
            $descriptor | Add-Member -NotePropertyName 'EnabledByDefault' -NotePropertyValue $true -Force
            $newDescriptor = Join-Path $transaction $descriptorName
            [IO.File]::WriteAllText($newDescriptor, (($descriptor | ConvertTo-Json -Depth 20) + [Environment]::NewLine))
            Install-File $newDescriptor $installedDescriptor
        } catch {
            for ($i = $changes.Count - 1; $i -ge 0; --$i) {
                $change = $changes[$i]
                try {
                    if ($change.Directory) {
                        if ([IO.Directory]::Exists($change.Path)) {
                            Assert-OrdinaryDirectory $change.Path
                            [IO.Directory]::Move($change.Path, (Join-Path $transaction "rollback-$i"))
                        }
                        if ($change.Backup) { [IO.Directory]::Move($change.Backup, $change.Path) }
                    } elseif ($change.Backup) {
                        [IO.File]::Replace($change.Backup, $change.Path, [NullString]::Value)
                    } else {
                        [IO.File]::Delete($change.Path)
                    }
                } catch {
                    $preserveBackup = $true
                    Write-Warning "Could not restore $($change.Path). Recovery files remain in $transaction. $($_.Exception.Message)"
                }
            }
            throw
        }

        Write-Host "Installed $pluginName to $destination"
        Write-Host "Editor module: $versionedModule"
        Write-Host 'Restart Unreal Editor and the K2 Workbench MCP server to load the update.'
    } finally {
        if (!$preserveBackup) { Remove-InstallerScratch $transaction $destination '.k2-install-' }
        $lock.Dispose()
    }
} catch {
    [Console]::Error.WriteLine($_.Exception.Message)
    exit 1
} finally {
    Remove-InstallerScratch $buildRoot $tempRoot "$pluginName-build-"
}
