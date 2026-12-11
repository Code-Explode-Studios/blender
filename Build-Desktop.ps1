# SPDX-License-Identifier: GPL-2.0-or-later
# Build the native Windows desktop fork; never switch or pull the source branch.
[CmdletBinding()]
param(
    [ValidateRange(1,128)][int]$Jobs = 4,
    [ValidateSet('2022','2022b','2026','2026b')][string]$VisualStudio = '2022',
    [switch]$WithTests,
    [switch]$DebugBuild,
    [switch]$ConfigureOnly
)
$ErrorActionPreference = 'Stop'
$Root = $PSScriptRoot
if ($Root -match '\s') { throw 'Blender build scripts require a source path without spaces.' }
$Mode = if ($DebugBuild) { 'debug' } else { 'release' }
$Name = "build_async_mesh_x64_$($VisualStudio)_$Mode"
if ($WithTests) { $Name += '_tests' }
$Build = Join-Path (Split-Path $Root -Parent) $Name

function Invoke-Checked {
    param([string]$Exe, [string[]]$Arguments)
    & $Exe @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Exe failed (exit $LASTEXITCODE)." }
}

$OldJobs = $env:BLENDER_BUILD_JOBS
Push-Location $Root
try {
    foreach ($Tool in @('git','cmake')) {
        if (-not (Get-Command $Tool -ErrorAction SilentlyContinue)) {
            throw "$Tool is required on PATH. See PERFORMANCE.md."
        }
    }
    Invoke-Checked git @('lfs','version')
    Invoke-Checked git @('lfs','install','--local')
    # --checkout overrides the upstream submodule's update=none setting.
    Invoke-Checked git @('submodule','update','--init','--checkout','--','lib/windows_x64')
    Invoke-Checked git @('-C','lib/windows_x64','lfs','pull')
    $env:BLENDER_BUILD_JOBS = "$Jobs"
    $BuildArgs = @('x64', $VisualStudio, 'ninja', 'builddir', $Name)
    if ($DebugBuild) { $BuildArgs += 'debug' }
    if ($WithTests) { $BuildArgs += 'with_tests' }
    if ($ConfigureOnly) { $BuildArgs += 'nobuild' }
    Write-Host "Building $Mode in $Build (up to $Jobs Ninja jobs)"
    Invoke-Checked (Join-Path $Root 'make.bat') $BuildArgs
    $Cache = Join-Path $Build 'CMakeCache.txt'
    if (-not (Test-Path $Cache)) { throw "CMake configuration missing: $Cache" }
    if ($ConfigureOnly) { Write-Host "Configured: $Build"; return }
    $Line = Get-Content $Cache | Where-Object { $_ -match '^CMAKE_INSTALL_PREFIX:[^=]+=' } | Select-Object -First 1
    if (-not $Line) { throw 'CMake install prefix not found.' }
    $Prefix = ($Line -split '=',2)[1].Replace('${BUILD_TYPE}', '')
    $Exe = Join-Path $Prefix 'blender.exe'
    if (-not (Test-Path $Exe)) { throw "Installed blender.exe not found at $Exe" }
    Write-Host "Desktop Blender: $Exe"
    if ($WithTests) { Write-Host "Run tests: ctest --test-dir $Build --output-on-failure" }
} finally {
    $env:BLENDER_BUILD_JOBS = $OldJobs
    Pop-Location
}
