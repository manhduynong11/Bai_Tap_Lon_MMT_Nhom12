$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
$BuildDir = Join-Path $RepoRoot "build"
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

$Targets = @(
    @{ Name = "test_framing"; Src = "src/test_framing.cpp" },
    @{ Name = "test_system";  Src = "src/test_system.cpp"  },
    @{ Name = "server";       Src = "src/server.cpp"       },
    @{ Name = "client";       Src = "src/client.cpp"       },
    @{ Name = "fault_proxy";  Src = "src/fault_proxy.cpp"  },
    @{ Name = "benchmark";    Src = "src/benchmark.cpp"    }
)

foreach ($t in $Targets) {
    $srcPath = Join-Path $RepoRoot $t.Src
    $outPath = Join-Path $BuildDir ($t.Name + ".exe")
    Write-Host "[BUILD] g++ -std=c++17 -O2 $($t.Src) -> build/$($t.Name).exe"
    & g++ -std=c++17 -O2 -Wall -Wextra $srcPath -o $outPath -lws2_32
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to compile $($t.Src)"
    }
}

Write-Host "[SUCCESS] Compiled all 6 executables into $BuildDir"
