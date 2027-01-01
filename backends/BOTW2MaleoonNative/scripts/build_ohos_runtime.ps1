# Build libmain.so for HarmonyOS with the DevEco Studio OHOS SDK clang (aarch64-linux-ohos, musl) - the same
# compiler / sysroot NX2Harmony's other native scripts use (backends/BOTW/native-harmonyos/build_ohos.py, SDL, shaderc,
# libopus). Output stays in work/botwrecomp-ohos/ (never inside backends/botwrecomp).
#
# Usage: pwsh -File build_ohos_runtime.ps1 [-NoStage] [-Jobs N] [-DebugBuild] [-StubShaders]
#   -NoStage     skip stage_ohos_runtime.py (default: stage first, so overlay edits are picked up)
#   -DebugBuild  -O0 -g (default: -O2 -g like upstream android/CMakeLists.txt)
#   -OptLevel    optimization flag; default -O2, pass -O3 for the O3 A/B build
#   -StubShaders link work/botwrecomp-ohos/stubs/shaders_stub.c instead of the real runtime/nvn/vulkan/shaders.c
#                (+ prepared/botwrecomp/ohos-deps/lib/libshaderc_shared.so from shaderc v2026.3)
param([switch]$NoStage, [int]$Jobs = 0, [switch]$DebugBuild, [ValidateSet('-O2','-O3','-Os')][string]$OptLevel = '-O2', [switch]$StubShaders, [switch]$Lto, [switch]$PgoGen, [string]$PgoUse = '', [switch]$NoFramePointer)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$repo = (Resolve-Path "$here\..\..\..").Path
$backend = (Resolve-Path "$here\..").Path
$upstream = "$backend\upstream"
$work = "$repo\work\botwrecomp-ohos"
$stage = "$work\src"
$obj = "$work\obj"
$gen = "$work\gen"
$compat = "$work\compat"
$deps = "$repo\prepared\botwrecomp\ohos-deps"
$sdl = "$repo\prepared\botwrecomp\sdl-ohos"
$vpx = "$repo\backends\BOTW2MaleoonNative\prebuilt-ohos\native-vpx\ohos"

$deveco = if ($env:TOTK_DEVECO) { $env:TOTK_DEVECO } else { 'C:\Program Files\Huawei\DevEco Studio' }
$sdk = if ($env:TOTK_OHOS_SDK) { $env:TOTK_OHOS_SDK } else { Join-Path $deveco 'sdk\default\openharmony\native' }
$clang = Join-Path $sdk 'llvm\bin\clang.exe'
$sysroot = Join-Path $sdk 'sysroot'
$readelf = Join-Path $sdk 'llvm\bin\llvm-readelf.exe'
foreach ($t in $clang, $sysroot) { if (-not (Test-Path $t)) { throw "missing $t (set TOTK_DEVECO to your DevEco Studio folder)" } }
if ($Jobs -le 0) { $Jobs = [Math]::Min(14, [Environment]::ProcessorCount) }

if (-not $NoStage) {
    $py = if ($env:PYTHON) { $env:PYTHON } else { 'python' }
    & $py "$here\stage_ohos_runtime.py"
    if ($LASTEXITCODE) { throw 'stage_ohos_runtime.py failed' }
}

# --- GAMELIB_ID, computed exactly as upstream android/gamelib_id.cmake ---
$idSrcs = 'tools/gen.py', 'tools/lifter.py', 'tools/analyze.py', 'tools/nso.py', 'tools/passes.py', 'tools/patches.py',
    'tools/simd_c.py', 'tools/gamelib_entry.c', 'runtime/hle/hle_symbols.txt', 'runtime/cpu.h', 'runtime/simd.h',
    'runtime/simd_fp.h', 'runtime/gamelib.h'
$idText = New-Object System.Collections.Generic.List[byte]
foreach ($f in $idSrcs) {
    $p = Join-Path $upstream $f
    if (-not (Test-Path $p)) { throw "missing $p (GAMELIB_ID inputs)" }
    $idText.AddRange([IO.File]::ReadAllBytes($p))
}
$flagsForId = '-O2;-fno-strict-aliasing;-Wno-return-type;-Wno-unused-label;-fvisibility=hidden;-fPIC'
$idText.AddRange([Text.Encoding]::UTF8.GetBytes("$flagsForId --simd asm --dyn-base"))
$sha = [Security.Cryptography.SHA256]::Create()
$gamelibId = ([BitConverter]::ToString($sha.ComputeHash($idText.ToArray())).Replace('-', '').ToLower()).Substring(0, 16)
"GAMELIB_ID=$gamelibId"

# --- source lists (upstream android/CMakeLists.txt + sweep_ohos_runtime.ps1) ---
$c = @()
$c += Get-ChildItem "$stage\runtime" -Filter *.c | Where-Object { $_.Name -ne 'android.c' }
$c += Get-ChildItem "$stage\runtime\hle" -Filter *.c
$c += Get-ChildItem "$stage\runtime\services" -Filter *.c
$c += Get-ChildItem "$stage\runtime\nvn" -Filter *.c
$c += Get-ChildItem "$stage\runtime\nvn\maxwell" -Filter *.c
$c += Get-ChildItem "$stage\runtime\nvn\vulkan" -Filter *.c | Where-Object { $_.Name -notin @('android_driver.c', 'shaders.c') }
# MLN native graphics layer (overlay/runtime/nvn/mln): game -> MLN API -> Vulkan, same HAP as legacy nvn.
$c += Get-ChildItem "$stage\runtime\nvn\mln" -Filter *.c
# OHOS frame generation: overlay/runtime/ohos_fg.c provides vk_fg_status/vk_fg_frame (HMS FrameGeneration), replacing
# upstream's nolsfg/lsfg_stub.c which is no longer compiled.
$c += Get-Item "$stage\runtime\platform\openharmony.c"
$c += Get-ChildItem "$stage\third_party\lzma" -Filter *.c
$c += Get-Item "$stage\android\common\guest_window.c"
$cxx = @()
$cxx += Get-ChildItem "$stage\runtime\nvn\vulkan" -Filter *.cpp
$cxx += Get-ChildItem "$stage\runtime\nvn\mln" -Filter *.cpp
$cxx += Get-ChildItem "$stage\runtime\ui" -Filter *.mm
$cxx += Get-ChildItem "$stage\runtime\ui" -Filter *.cpp
$cxx += Get-ChildItem "$stage\third_party\imgui" -Filter *.cpp
$cxx += Get-ChildItem "$stage\third_party\imgui\backends" -Filter *.cpp | Where-Object { $_.Name -in @('imgui_impl_sdl3.cpp', 'imgui_impl_vulkan.cpp') }

$incdirs = @("-I$compat", "-I$stage\runtime", "-I$stage\runtime\nvn", "-I$stage\android\common",
    "-I$sdl\include", "-I$deps\include", "-I$deps\volk", "-I$stage\third_party\imgui",
    "-I$stage\third_party\imgui\backends", "-I$stage\third_party\smaa\Textures", "-I$gen", "-I$gen\inc", "-I$gen\benchmark",
    "-I$stage\runtime\nvn\vulkan", "-I$stage\runtime\nvn\mln", "-I$stage\third_party\smaa", "-I$stage\third_party\lzma",
    "-I$repo\马良架构参考项目\MaleoonVK\third_party\maleoon", "-I$repo\马良架构参考项目\MaleoonVK\Common",
    "-I$repo\马良架构参考项目\MaleoonVK\probes\common",
    "-I$vpx\include")
$defs = @('-DVK_NO_PROTOTYPES', '-DIMGUI_IMPL_VULKAN_USE_VOLK', '-DVMA_STATIC_VULKAN_FUNCTIONS=0', '-DVMA_DYNAMIC_VULKAN_FUNCTIONS=1',
    '-DLARECOMP_NO_FFMPEG', "-DGAMELIB_ID=`"$gamelibId`"")
$opt = if ($DebugBuild) { @('-O0', '-g') } else { @($OptLevel, '-g') }
$ltoFlags = @(if ($Lto) { '-flto=thin' })
$pgoFlags = @()
if ($PgoGen) { $pgoFlags = @('-fprofile-instr-generate=/data/storage/el2/base/haps/entry/files/botwrecomp_%p_%m.profraw') }
elseif ($PgoUse) { $pgoFlags = @("-fprofile-instr-use=$PgoUse") }
$fpFlag = if ($NoFramePointer) { '-fomit-frame-pointer' } else { '-fno-omit-frame-pointer' }
$common = @('--target=aarch64-linux-ohos', "--sysroot=$sysroot") + $opt + $ltoFlags + $pgoFlags + @('-fPIC', '-fno-strict-aliasing', $fpFlag,
    '-Wno-unused-function', '-Wno-format', '-Wno-int-conversion', '-Wno-incompatible-function-pointer-types',
    '-Wno-implicit-function-declaration', '-Wno-pointer-sign', '-Wno-deprecated-declarations', ('-ffile-prefix-map=' + ($repo -replace '\\', '/') + '/=nx2h/'))

# --- incremental compile: skip .o newer than its source, or when the flags stamp changed ---
New-Item -ItemType Directory -Force $obj | Out-Null
$stampFile = "$obj\flags.txt"
$stamp = ($common + $defs) -join "`n"
if ((Test-Path $stampFile) -and ((Get-Content -Raw $stampFile) -ne $stamp)) {
    Get-ChildItem $obj -Filter *.o | Remove-Item -Force
}
Set-Content -LiteralPath $stampFile -Value $stamp -Encoding utf8

$todo = @()
foreach ($f in $c) {
    $o = "$obj\$($f.Directory.Name)_$($f.BaseName).o"
    if ((Test-Path $o) -and ((Get-Item $o).LastWriteTime -ge $f.LastWriteTime)) { continue }
    $todo += [pscustomobject]@{ Src = $f.FullName; Obj = $o; Cxx = $false; Name = $f.Name }
}
foreach ($f in $cxx) {
    $o = "$obj\cxx_$($f.Directory.Name)_$($f.BaseName).o"
    if ((Test-Path $o) -and ((Get-Item $o).LastWriteTime -ge $f.LastWriteTime)) { continue }
    $todo += [pscustomobject]@{ Src = $f.FullName; Obj = $o; Cxx = $true; Name = $f.Name }
}
"compiling $($todo.Count) of $($c.Count + $cxx.Count) sources (jobs=$Jobs, $(if ($DebugBuild) { 'debug -O0' } else { 'release ' + $OptLevel }))"
$failed = @()
if ($todo.Count) {
    $results = $todo | ForEach-Object -Parallel {
        $j = $_
        $clang = $using:clang
        $common = $using:common
        $incdirs = $using:incdirs
        $defs = $using:defs
        if ($j.Cxx) { $err = & $clang @common @incdirs @defs -x c++ -std=c++17 -c $j.Src -o $j.Obj 2>&1 }
        else { $err = & $clang @common @incdirs @defs -c $j.Src -o $j.Obj 2>&1 }
        [pscustomobject]@{ Name = $j.Name; Obj = $j.Obj; Ok = ($LASTEXITCODE -eq 0); Err = @($err | Select-Object -First 3 | ForEach-Object { "$_" }) }
    } -ThrottleLimit $Jobs
    $failed = @($results | Where-Object { -not $_.Ok })
} else {
    "nothing to recompile"
}
if ($failed.Count) {
    $failed | ForEach-Object { "FAILED $($_.Name): $($_.Err -join ' | ')" }
    throw "$($failed.Count) source(s) failed to compile"
}

# --- extra objects: volk + shaders (real shaderc or the D3 stub) ---
$extra = "$obj\extra"
New-Item -ItemType Directory -Force $extra | Out-Null
$volk = "$extra\volk.o"
if (-not (Test-Path $volk) -or ((Get-Item $volk).LastWriteTime -lt (Get-Item "$deps\volk\volk.c").LastWriteTime)) {
    & $clang @common @incdirs @defs -c "$deps\volk\volk.c" -o $volk
    if ($LASTEXITCODE) { throw 'volk.c compile failed' }
}
$shadercLib = "$deps\lib\libshaderc_shared.so"
if ($StubShaders) {
    $shadersObj = "$extra\shaders_stub.o"
    $shadersSrc = "$work\stubs\shaders_stub.c"
    if (-not (Test-Path $shadersObj) -or ((Get-Item $shadersObj).LastWriteTime -lt (Get-Item $shadersSrc).LastWriteTime)) {
        & $clang @common @incdirs @defs -c $shadersSrc -o $shadersObj
        if ($LASTEXITCODE) { throw 'shaders_stub.c compile failed' }
    }
} else {
    if (-not (Test-Path $shadercLib)) { throw "missing ${shadercLib}: build shaderc first (see docs/D3-PORT.md)" }
    $shadersObj = "$extra\shaders.o"
    $shadersSrc = "$stage\runtime\nvn\vulkan\shaders.c"
    if (-not (Test-Path $shadersObj) -or ((Get-Item $shadersObj).LastWriteTime -lt (Get-Item $shadersSrc).LastWriteTime)) {
        & $clang @common @incdirs @defs -c $shadersSrc -o $shadersObj
        if ($LASTEXITCODE) { throw 'runtime/nvn/vulkan/shaders.c compile failed' }
    }
}

# --- link ---
$objs = @()
foreach ($f in $c) { $objs += "$obj\$($f.Directory.Name)_$($f.BaseName).o" }
foreach ($f in $cxx) { $objs += "$obj\cxx_$($f.Directory.Name)_$($f.BaseName).o" }
$objs += $shadersObj, $volk
$rsp = "$work\link.rsp"
$objs | ForEach-Object { '"' + ($_ -replace '\\', '/') + '"' } | Set-Content -LiteralPath $rsp -Encoding ascii
$libs = @(('-L' + ($sdl -replace '\\', '/') + '/lib'), '-lSDL3', '-lhilog_ndk.z', '-lc++', '-lc++abi', '-ldl', '-lm',
    (($vpx -replace '\\', '/') + '/lib/libvpx.a'), '-lnative_media_vdec', '-lnative_media_codecbase', '-lnative_media_core',
    '-lnative_window')
if (-not $StubShaders) { $libs = @(('-L' + ($deps -replace '\\', '/') + '/lib'), '-lshaderc_shared') + $libs }
$outSo = "$work\libmain.so"
$linkArgs = @('--target=aarch64-linux-ohos', "--sysroot=$sysroot") + $ltoFlags + $pgoFlags + @('-shared', '-fuse-ld=lld', '-Wl,-soname,libmain.so',
    '-Wl,-z,nostart-stop-gc', '-Wl,--no-undefined', "@$($rsp -replace '\\', '/')") + $libs + @('-o', $outSo)
$linkOut = & $clang @linkArgs 2>&1
if ($LASTEXITCODE) {
    $linkOut | Select-Object -Last 12 | ForEach-Object { Write-Host "[link] $_" }
    throw "link libmain.so failed (exit $LASTEXITCODE)"
}
& $readelf -d $outSo | Select-String 'NEEDED|SONAME' | ForEach-Object { $_.Line.Trim() }
"built $outSo ($((Get-Item $outSo).Length) bytes, $(($c.Count + $cxx.Count + 2)) objects, $(if ($StubShaders) { 'stub shaders' } else { 'real shaderc' }))"