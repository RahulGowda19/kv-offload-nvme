# One command for Windows:
#   1. builds autoswap with clang (first time, or after the code changed)
#   2. checks this machine (Windows version, CPU, RAM, pagefile disk, heat, admin)
#   3. starts autoswap
#
# Usage (run.cmd passes everything through to this script):
#   .\run.cmd                      daily profile
#   .\run.cmd gaming               or: coding, llm
#   .\run.cmd coding --dry-run --protect "Code*"

$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot

$workload = 'daily'
$extra = @($args)
if ($extra.Count -gt 0 -and -not ([string]$extra[0]).StartsWith('-')) {
    $workload = [string]$extra[0]
    $extra = @($extra | Select-Object -Skip 1)
}

# Find clang++: on PATH, or where the LLVM installer puts it.
$clang = $null
$onPath = Get-Command clang++ -ErrorAction SilentlyContinue
if ($onPath) {
    $clang = $onPath.Source
} elseif (Test-Path (Join-Path $env:ProgramFiles 'LLVM\bin\clang++.exe')) {
    $clang = Join-Path $env:ProgramFiles 'LLVM\bin\clang++.exe'
}
if (-not $clang) {
    Write-Host 'clang++ was not found. Install it, open a new terminal, then run this again:'
    Write-Host '  winget install LLVM.LLVM'
    Write-Host '  winget install Microsoft.VisualStudio.2022.BuildTools --override "--wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"'
    exit 1
}

$bin = 'build\autoswap.exe'
$needBuild = -not (Test-Path $bin)
if (-not $needBuild) {
    $builtAt = (Get-Item $bin).LastWriteTime
    $changed = Get-ChildItem -Path src, include -Recurse -File |
        Where-Object { $_.LastWriteTime -gt $builtAt } | Select-Object -First 1
    $needBuild = [bool]$changed
}
if ($needBuild) {
    Write-Host "Building autoswap with $((& $clang --version | Select-Object -First 1)) ..."
    New-Item -ItemType Directory -Force -Path build | Out-Null
    $sources = @(Get-ChildItem -Path src -Filter *.cpp -File | ForEach-Object { $_.FullName })
    & $clang -std=c++17 -O2 -Iinclude @sources src\platform\windows.cpp `
        -lpsapi -luser32 -ladvapi32 -lpowrprof -lole32 -o $bin
    if ($LASTEXITCODE -ne 0) {
        Write-Host 'Build failed. If clang cannot find the Windows libraries, install the'
        Write-Host 'Visual Studio Build Tools (see above) or run this from "Developer PowerShell for VS".'
        exit 1
    }
    Write-Host ''
}

& $bin check --profile $workload
$check = $LASTEXITCODE
if ($check -eq 1) {
    Write-Host ''
    Write-Host 'Some features need setup (see the [FAIL] items above); starting the rest.'
}
if ($check -ne 0 -and $check -ne 1 -and $check -ne 3) { exit $check }

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$isAdmin = ([Security.Principal.WindowsPrincipal]$identity).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Host ''
    Write-Host 'Tip: this terminal is not "Run as administrator", so apps started as'
    Write-Host 'Administrator are left alone. Everything else works.'
}

Write-Host ''
Write-Host "Starting autoswap with the '$workload' profile. Press Ctrl+C to stop."
Write-Host ''
& $bin run --profile $workload @extra
exit $LASTEXITCODE
