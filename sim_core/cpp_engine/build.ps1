$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
Push-Location $Root
try {
    New-Item -ItemType Directory -Force -Path "build" | Out-Null

    $Flags = @("-O3", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pthread", "-Iinclude", "-I../../kernel_scx/include")
    $CoreSrcs = @("src/workloads.cpp", "src/scheduler_engine.cpp")

    Write-Host "[build.ps1] Compiling build/neurosched_sim.exe..."
    & g++ @Flags @CoreSrcs "src/main.cpp" -o "build/neurosched_sim.exe"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "[build.ps1] Compiling build/test_sim_core.exe..."
    & g++ @Flags @CoreSrcs "tests/test_sim_core.cpp" -o "build/test_sim_core.exe"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "[build.ps1] Running unit tests..."
    & ".\build\test_sim_core.exe"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "[build.ps1] Build & tests succeeded: build/neurosched_sim.exe"
}
finally {
    Pop-Location
}
