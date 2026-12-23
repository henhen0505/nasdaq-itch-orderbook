# Scale runs on Windows (MSVC Release): one bench_pipeline process per
# cell, cell order shuffled by -Seed. Method: bench/results/scale_preregistration.md.
#
# Usage: powershell -File bench\run_scale.ps1 -Invocation ID -Seed S [-Pilot] [-DryRun]
#
# Needs the binary from `cmake --preset msvc-release; cmake --build build/msvc-release --config Release`.
# Appends to bench\results\msvc_inv<ID>.csv (pilot: msvc_pilot.csv) and writes
# bench\results\msvc_env_inv<ID>.txt. Stops at the first non-zero exit.
# The cell order uses System.Random, so it differs from run_scale.sh for the same seed.

param(
    [Parameter(Mandatory = $true)][string]$Invocation,
    [Parameter(Mandatory = $true)][uint32]$Seed,
    [switch]$Pilot,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'

$Root = Split-Path -Parent $PSScriptRoot
$Results = Join-Path $PSScriptRoot 'results'
# binaryDir of the msvc-release preset (CMakePresets.json); Visual Studio generator adds Release\
$Bin = Join-Path $Root 'build\msvc-release\Release\bench_pipeline.exe'

if ($Pilot) { $Csv = Join-Path $Results 'msvc_pilot.csv' } else { $Csv = Join-Path $Results "msvc_inv$Invocation.csv" }
$EnvFile = Join-Path $Results "msvc_env_inv$Invocation.txt"

$Cells = @()
foreach ($t in 'fixed5', 'top:5', 'top:25', 'top:100', 'top:256', 'all') { $Cells += , @('std', $t, 'single,spsc') }
foreach ($t in 'fixed5', 'top:5', 'top:25', 'top:100', 'top:256') { $Cells += , @('pool', $t, 'single,spsc,mutex') }

$rng = New-Object System.Random ([int]($Seed % [int]::MaxValue))
$order = 0..($Cells.Count - 1)
for ($i = $order.Count - 1; $i -gt 0; $i--) {
    $j = $rng.Next($i + 1)
    $tmp = $order[$i]; $order[$i] = $order[$j]; $order[$j] = $tmp
}
Write-Host "cell order (seed $Seed): $($order -join ' ')"

if (-not $DryRun) {
    if (-not (Test-Path $Bin)) { throw "missing binary: $Bin" }
    New-Item -ItemType Directory -Force -Path $Results | Out-Null
    $cpu = (Get-CimInstance Win32_Processor | Select-Object -First 1).Name
    $os = (Get-CimInstance Win32_OperatingSystem)
    @(
        "invocation: $Invocation  seed: $Seed  pilot: $($Pilot.IsPresent)  date: $((Get-Date).ToUniversalTime().ToString('s'))Z",
        "os: $($os.Caption) $($os.Version)",
        "cpu: $cpu",
        "logical processors: $([Environment]::ProcessorCount)",
        "ram GB: $([math]::Round($os.TotalVisibleMemorySize / 1MB, 1))",
        "power scheme: $((powercfg /getactivescheme) -join ' ')",
        "binary: $Bin"
    ) | Set-Content -Path $EnvFile
    Write-Host "wrote $EnvFile"
}

foreach ($i in $order) {
    $manager, $tickers, $variants = $Cells[$i]
    $cellSeed = [uint64]$Seed * 1000 + $i
    $argv = @('--scale', '--manager', $manager, '--tickers', $tickers, '--blocks', '10', '--seed', "$cellSeed",
        '--invocation', $Invocation, '--platform', 'msvc', '--csv', $Csv)
    if ($Pilot) { $argv += '--pilot' } else { $argv += @('--variants', $variants) }
    Write-Host "+ $Bin $($argv -join ' ')"
    if (-not $DryRun) {
        & $Bin @argv
        if ($LASTEXITCODE -ne 0) { throw "cell failed: $manager $tickers (exit $LASTEXITCODE)" }
    }
}
Write-Host "done: $Csv"
