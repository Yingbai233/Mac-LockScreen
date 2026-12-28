# Assemble the uncompressed portable folder from the built binaries and clean defaults.
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File scripts\make-portable.ps1 [-Force]
# Output: dist\Mac-LockScreen-Portable\
param(
    [string]$OutputDirectory = '',
    [switch]$Force
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if (-not $OutputDirectory) { $OutputDirectory = Join-Path $root 'dist\Mac-LockScreen-Portable' }
$OutputDirectory = [System.IO.Path]::GetFullPath($OutputDirectory)
$distRoot = [System.IO.Path]::GetFullPath((Join-Path $root 'dist'))
if (Test-Path -LiteralPath $OutputDirectory) {
    if (-not $Force) { throw "Output exists: $OutputDirectory. Pass -Force to replace it." }
    if (-not $OutputDirectory.StartsWith($distRoot + [System.IO.Path]::DirectorySeparatorChar, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "-Force only removes an old package below $distRoot."
    }
    Remove-Item -LiteralPath $OutputDirectory -Recurse -Force
}

$binaries = @('MacLockScreen.exe', 'MacLockScreenSetting.exe', 'MacLockScreenGuard.exe')
$runtime  = @('cp_probe\MacLockScreenCP.dll', 'cp_probe\probe.on')
$scripts  = @('restore-native.bat', 'restore-native.ps1')
$defaults = @('config.ini')
$tuning   = @('LiquidGlass.ini', 'PopupGlass.ini')
$defaultRoot = Join-Path $root 'packaging\defaults'
foreach ($f in @($binaries + $runtime)) {
    if (-not (Test-Path -LiteralPath (Join-Path $root $f))) { throw "Missing build output: $f" }
}
foreach ($f in $scripts) {
    if (-not (Test-Path -LiteralPath (Join-Path $root (Join-Path 'scripts' $f)))) { throw "Missing script: scripts\$f" }
}
foreach ($f in $defaults) {
    if (-not (Test-Path -LiteralPath (Join-Path $defaultRoot $f))) { throw "Missing template: packaging\defaults\$f" }
}
foreach ($f in $tuning) {
    if (-not (Test-Path -LiteralPath (Join-Path $defaultRoot (Join-Path 'data' $f)))) { throw "Missing template: packaging\defaults\data\$f" }
}

New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $OutputDirectory 'cp_probe') -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $OutputDirectory 'scripts') -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $OutputDirectory 'data') -Force | Out-Null
foreach ($f in $binaries) { Copy-Item -LiteralPath (Join-Path $root $f) -Destination $OutputDirectory }
foreach ($f in $runtime)  { Copy-Item -LiteralPath (Join-Path $root $f) -Destination (Join-Path $OutputDirectory 'cp_probe') }
foreach ($f in $scripts)  { Copy-Item -LiteralPath (Join-Path $root (Join-Path 'scripts' $f)) -Destination (Join-Path $OutputDirectory 'scripts') }
foreach ($f in $defaults) { Copy-Item -LiteralPath (Join-Path $defaultRoot $f) -Destination $OutputDirectory }
foreach ($f in $tuning) {
    $dest = Join-Path $OutputDirectory (Join-Path 'data' $f)
    Copy-Item -LiteralPath (Join-Path $defaultRoot (Join-Path 'data' $f)) -Destination $dest -Force
    (Get-Item -LiteralPath $dest -Force).Attributes = 'Archive'
}
Copy-Item -LiteralPath (Join-Path $root 'packaging\README-Portable.txt') -Destination (Join-Path $OutputDirectory '使用说明.txt')

# Clean package only: no fonts, user settings, legacy install state, logs, cache or debug state.
# Do not add a build manifest or other build-info file to the distributable.
foreach ($f in $tuning) {
    (Get-Item -LiteralPath (Join-Path $OutputDirectory (Join-Path 'data' $f)) -Force).Attributes = 'Hidden'
}

$total = (Get-ChildItem -LiteralPath $OutputDirectory -Recurse -File -Force | Measure-Object Length -Sum).Sum
Write-Host ("Portable folder ready: {0} ({1:N1} MB, uncompressed)" -f $OutputDirectory, ($total / 1MB))
