# NoxLang v0.2 In-Process Benchmark Suite Runner
# Compares pure in-process compute time (zero OS process startup distortion, 1 warmup + best of 5 runs):
#   - Hand-Written C++23 (-O2)
#   - NoxLang Native (noxlang build -O2)
#   - C# (.NET Release, JIT-warmed)
#   - NoxLang Bytecode VM (Release -O3)
#   - Python 3 (bytecode VM reference)

$ErrorActionPreference = "Stop"
$RepoRoot   = Split-Path -Parent $PSScriptRoot
$BenchDir   = Join-Path $RepoRoot "benchmarks"
$BuildDir   = Join-Path $RepoRoot "build-release"
$NoxExe     = Join-Path $BuildDir "noxlang.exe"
$BinDir     = Join-Path $BuildDir "bench_bins"
$CSharpProj = Join-Path $BenchDir "csharp\BenchCSharp.csproj"
$CSharpOut  = Join-Path $BinDir "csharp_release"
$OutJson    = Join-Path $BenchDir "results.json"

Write-Host "Ensuring Release noxlang.exe (-O3) is up to date..." -ForegroundColor Cyan
if (-not (Test-Path (Join-Path $BuildDir "build.ninja"))) {
    cmake -B $BuildDir -G Ninja -DCMAKE_BUILD_TYPE=Release -DNOX_BUILD_TESTS=OFF | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed" }
}
cmake --build $BuildDir | Out-Null
if ($LASTEXITCODE -ne 0) { throw "CMake build failed" }

New-Item -ItemType Directory -Force -Path $BinDir | Out-Null

$HasDotnet = $null -ne (Get-Command dotnet -ErrorAction SilentlyContinue)
$HasPython = $null -ne (Get-Command python -ErrorAction SilentlyContinue)
$DotnetVer = if ($HasDotnet) { ".NET " + (dotnet --version).ToString().Trim() } else { "not installed" }
$PythonVer = if ($HasPython) { (python --version 2>&1).ToString().Trim() } else { "not installed" }
$GxxVer    = (g++ --version | Select-Object -First 1).ToString().Trim()
$NoxVer    = (& $NoxExe --version).ToString().Trim()

$CSharpExe = $null
if ($HasDotnet -and (Test-Path $CSharpProj)) {
    $candExe = Join-Path $CSharpOut "BenchCSharp.exe"
    $progCs  = Join-Path $BenchDir "csharp\Program.cs"
    $needsCsBuild = (-not (Test-Path $candExe)) -or ((Get-Item $progCs).LastWriteTimeUtc -gt (Get-Item $candExe).LastWriteTimeUtc)
    if ($needsCsBuild) {
        Write-Host "Building C# ($DotnetVer) Release benchmark binary..." -ForegroundColor Cyan
        dotnet build $CSharpProj -c Release -o $CSharpOut --nologo -v quiet
        if ($LASTEXITCODE -ne 0) { throw "dotnet build failed" }
    }
    $CSharpExe = $candExe
}

Write-Host "============================================================================" -ForegroundColor Cyan
Write-Host "NoxLang Pure In-Process Benchmark Suite (1 warmup + best of 5 runs)" -ForegroundColor Cyan
Write-Host "  NoxLang: $NoxVer (VM built Release -O3; Native compiled -O2)"
Write-Host "  C++23:   $GxxVer (-std=c++23 -O2)"
Write-Host "  C#:      $DotnetVer (Release, JIT-warmed)"
Write-Host "  Python:  $PythonVer"
Write-Host "============================================================================" -ForegroundColor Cyan
Write-Host ""

function Parse-BenchOutput {
    param([string[]]$Lines, [string]$Tag)
    $resVal = ""
    $timeMs = -1.0
    foreach ($ln in $Lines) {
        if ($ln -match "^RESULT:\s*(.+)$") {
            $resVal = ($Matches[1] -replace "\.0+$", "").Trim()
        } elseif ($ln -match "^TIME_MS:\s*([0-9eE.+,-]+)$") {
            $raw = $Matches[1].Replace(",", ".")
            $timeMs = [double]::Parse($raw, [System.Globalization.CultureInfo]::InvariantCulture)
        }
    }
    if (-not $resVal -or $timeMs -lt 0) {
        throw "Failed to parse RESULT/TIME_MS from ${Tag}: $($Lines -join ' | ')"
    }
    return @{
        result  = $resVal
        time_ms = [Math]::Round($timeMs, 4)
    }
}

$Benchmarks = @(
    @{ id = "01_fib";          name = "Recursive Fibonacci (fib(30))";            desc = "Pure function call & integer arithmetic overhead" },
    @{ id = "02_math_structs"; name = "Vec2 Value Structs & Math (200k steps)";   desc = "Stack-copied structs, sqrt, clamp, lerp loop" },
    @{ id = "03_maps_decides"; name = "Map<string,int> + <decides> (20k lookups)";desc = "200-key map lookups & Verse failable guards" },
    @{ id = "04_entity_tick";  name = "Gameplay Entity Tick (2k entities x 20f)"; desc = "Polymorphic interface calls & component mutation" },
    @{ id = "05_alloc_list";   name = "Allocation & List Throughput (50k objs)";  desc = "500 batches x 100 short-lived class allocations" }
)

$Results = @()

foreach ($b in $Benchmarks) {
    $id      = $b.id
    $noxlSrc = Join-Path $BenchDir "$id.noxl"
    $cppSrc  = Join-Path $BenchDir "$id.cpp"
    $pySrc   = Join-Path $BenchDir "$id.py"
    $cppExe  = Join-Path $BinDir "${id}_cpp.exe"
    $natExe  = Join-Path $BinDir "${id}_nox_native.exe"

    Write-Host "Running [$id] $($b.name)..." -ForegroundColor Yellow

    g++ -std=c++23 -O2 $cppSrc -o $cppExe
    if ($LASTEXITCODE -ne 0) { throw "g++ failed on $cppSrc" }

    & $NoxExe build $noxlSrc -o $natExe | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "noxlang build failed on $noxlSrc" }

    $rCpp = Parse-BenchOutput (& $cppExe) "C++23:$id"
    $rNat = Parse-BenchOutput (& $natExe) "NoxNative:$id"
    $rVm  = Parse-BenchOutput (& $NoxExe run $noxlSrc) "NoxVM:$id"
    $rCs  = if ($CSharpExe) { Parse-BenchOutput (& $CSharpExe $id) "CSharp:$id" } else { $null }
    $rPy  = if ($HasPython -and (Test-Path $pySrc)) { Parse-BenchOutput (python $pySrc) "Python:$id" } else { $null }

    if ($rCpp.result -ne $rNat.result -or $rCpp.result -ne $rVm.result) {
        throw "Output mismatch on ${id}! C++='$($rCpp.result)', Native='$($rNat.result)', VM='$($rVm.result)'"
    }
    if ($rCs -and $rCs.result -ne $rCpp.result) {
        throw "C# output mismatch on ${id}! C++='$($rCpp.result)', C#='$($rCs.result)'"
    }
    if ($rPy -and $rPy.result -ne $rCpp.result) {
        throw "Python output mismatch on ${id}! C++='$($rCpp.result)', Py='$($rPy.result)'"
    }

    $inv = [System.Globalization.CultureInfo]::InvariantCulture
    Write-Host ("  Output:         {0} (verified identical across all engines)" -f $rCpp.result) -ForegroundColor Green
    Write-Host ("  C++23 (-O2):    {0,9} ms" -f $rCpp.time_ms.ToString("F3", $inv))
    Write-Host ("  NoxLang Native: {0,9} ms" -f $rNat.time_ms.ToString("F3", $inv))
    if ($rCs) { Write-Host ("  C# (.NET 10):   {0,9} ms" -f $rCs.time_ms.ToString("F3", $inv)) }
    Write-Host ("  NoxLang VM:     {0,9} ms" -f $rVm.time_ms.ToString("F3", $inv))
    if ($rPy) { Write-Host ("  Python 3:       {0,9} ms" -f $rPy.time_ms.ToString("F3", $inv)) }
    Write-Host ""

    $Results += [PSCustomObject]@{
        id           = $id
        name         = $b.name
        desc         = $b.desc
        output       = $rCpp.result
        cpp_ms       = $rCpp.time_ms
        native_ms    = $rNat.time_ms
        csharp_ms    = if ($rCs) { $rCs.time_ms } else { $null }
        vm_ms        = $rVm.time_ms
        python_ms    = if ($rPy) { $rPy.time_ms } else { $null }
    }
}

$Payload = [PSCustomObject]@{
    generated_at    = (Get-Date).ToString("yyyy-MM-dd HH:mm:ss")
    methodology     = "Pure in-process timing (1 warmup + best of 5 runs; zero OS process-launch noise)"
    noxlang_version = $NoxVer
    cxx_compiler    = $GxxVer
    dotnet_version  = $DotnetVer
    python_version  = $PythonVer
    benchmarks      = $Results
}

$Payload | ConvertTo-Json -Depth 5 | Set-Content -Path $OutJson -Encoding UTF8
Write-Host "Saved pure in-process benchmark results to: $OutJson" -ForegroundColor Cyan
