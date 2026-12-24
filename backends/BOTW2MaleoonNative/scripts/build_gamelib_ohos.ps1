# Generate and compile botwgame.so (+ botwgame.so.id) for HarmonyOS from the player's own 1.9.0 exefs/.
#
#   pwsh -File scripts/build_gamelib_ohos.ps1 -Exefs <exefs dir> [-LibMain <libmain.so>] [-Force] [-Jobs N]
#
# Steps (same as upstream android/build_gamelib.sh, with the OHOS toolchain instead of the NDK):
#   1. work/botwrecomp-recomp/venv: Python venv with unicorn, capstone, lz4 (gen.py needs them)
#   2. tools/gen.py sdk/main --simd asm --dyn-base -> work/botwrecomp-recomp/gen/{sdk,main}
#   3. heavy.txt: files with >15000 labels in one function, compiled -O0
#   4. CMake + Ninja with DevEco's ohos.toolchain.cmake, linking against the runtime's libmain.so
# Output: work/botwrecomp-recomp/gamelib-build/botwgame.so and botwgame.so.id (what build_hap.ps1 copies).
param(
    [Parameter(Mandatory = $true)][string]$Exefs,
    [string]$LibMain = '',
    [switch]$Force,
    [int]$Jobs = 0
)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$backend = (Resolve-Path (Join-Path $here '..')).Path
$repo = (Resolve-Path (Join-Path $backend '..\..')).Path
$upstream = Join-Path $backend 'upstream'
$work = Join-Path $repo 'work\botwrecomp-recomp'
$venv = Join-Path $work 'venv'
$gen = Join-Path $work 'gen'
$build = Join-Path $work 'gamelib-build'
if (-not $LibMain) { $LibMain = Join-Path $repo 'work\botwrecomp-ohos\libmain.so' }
$Exefs = (Resolve-Path $Exefs).Path
if (-not (Test-Path (Join-Path $Exefs 'main'))) { throw "exefs/main not found under $Exefs" }
if (-not (Test-Path $LibMain)) { throw "libmain.so missing: $LibMain (build the runtime first)" }
foreach ($f in (Join-Path $upstream 'tools\gen.py'), (Join-Path $upstream 'android\gamelib\CMakeLists.txt')) {
    if (-not (Test-Path $f)) { throw "upstream checkout incomplete: missing $f (run upstream.py)" }
}
$outSo = Join-Path $build 'botwgame.so'
$outId = Join-Path $build 'botwgame.so.id'
if ((Test-Path $outSo) -and (Test-Path $outId) -and -not $Force) {
    Write-Host "botwgame.so already present: $outSo (use -Force to rebuild)"
    exit 0
}
if ($Jobs -le 0) { $Jobs = [Math]::Min(14, [Environment]::ProcessorCount) }

$py = if ($env:PYTHON) { $env:PYTHON } else { 'python' }
$deveco = if ($env:TOTK_DEVECO) { $env:TOTK_DEVECO } else { 'C:\Program Files\Huawei\DevEco Studio' }
$cmake = Join-Path $deveco 'sdk\default\openharmony\native\build-tools\cmake\bin\cmake.exe'
$ninja = Join-Path $deveco 'sdk\default\openharmony\native\build-tools\cmake\bin\ninja.exe'
$toolchain = Join-Path $deveco 'sdk\default\openharmony\native\build\cmake\ohos.toolchain.cmake'
foreach ($t in $cmake, $ninja, $toolchain) { if (-not (Test-Path $t)) { throw "missing $t (set TOTK_DEVECO)" } }
New-Item -ItemType Directory -Force -Path $work | Out-Null

# 1. venv
$vpy = Join-Path $venv 'Scripts\python.exe'
if (-not (Test-Path $vpy)) {
    Write-Host "creating venv $venv"
    & $py -m venv $venv
    if ($LASTEXITCODE) { throw 'python -m venv failed' }
}
& $vpy -c "import unicorn, capstone, lz4" 2>$null
if ($LASTEXITCODE) {
    Write-Host 'installing capstone==5.0.9 lz4==4.4.5 unicorn==2.1.4'
    & $vpy -m pip install -q capstone==5.0.9 lz4==4.4.5 unicorn==2.1.4
    if ($LASTEXITCODE) { throw 'pip install failed (need network for the generator venv)' }
}

# 2. gen.py (skipped when already generated)
New-Item -ItemType Directory -Force -Path $gen | Out-Null
$needGen = -not ((Test-Path (Join-Path $gen 'main\main_table.c')) -and (Test-Path (Join-Path $gen 'sdk\sdk_table.c')))
if ($needGen) {
    Write-Host 'generating C from exefs (gen.py sdk / main) ...'
    Push-Location (Join-Path $upstream 'tools')
    try {
        & $vpy 'gen.py' sdk (Join-Path $Exefs 'sdk') 0x7004000000 (Join-Path $gen 'sdk') `
            --hle (Join-Path $upstream 'runtime\hle\hle_symbols.txt') --simd asm --dyn-base
        if ($LASTEXITCODE) { throw 'gen.py sdk failed' }
        & $vpy 'gen.py' main (Join-Path $Exefs 'main') 0x7000000000 (Join-Path $gen 'main') --simd asm --dyn-base
        if ($LASTEXITCODE) { throw 'gen.py main failed' }
    } finally { Pop-Location }
}

# 3. heavy.txt
& $vpy (Join-Path $here 'gamelib_heavy.py') $gen
if ($LASTEXITCODE) { throw 'gamelib_heavy.py failed' }

# 4. CMake + Ninja (OHOS clang)
if ($Force -and (Test-Path $build)) { Remove-Item -Recurse -Force $build }
New-Item -ItemType Directory -Force -Path $build | Out-Null
& $cmake -S (Join-Path $upstream 'android\gamelib') -B $build -G Ninja `
    "-DCMAKE_MAKE_PROGRAM=$ninja" "-DCMAKE_TOOLCHAIN_FILE=$toolchain" -DOHOS_ARCH=arm64-v8a `
    -DCMAKE_BUILD_TYPE=Release "-DLAS_GEN=$gen" "-DLAS_LIBMAIN=$LibMain"
if ($LASTEXITCODE) { throw 'cmake configure failed' }
& $cmake --build $build -j $Jobs
if ($LASTEXITCODE) { throw 'cmake build failed' }
if (-not (Test-Path $outSo) -or -not (Test-Path $outId)) { throw "build finished without $outSo / $outId" }
$len = (Get-Item $outSo).Length
Write-Host "botwgame.so: $outSo ($len bytes), id $((Get-Content $outId -Raw).Trim())"