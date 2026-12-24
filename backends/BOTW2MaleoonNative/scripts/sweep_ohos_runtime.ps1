# Compile-only sweep of the staged OHOS runtime (D3c): compiles every source that goes into libmain.so for OHOS
# and prints a per-category pass/fail summary. Not a link step.
# Usage: pwsh -File sweep_ohos_runtime.ps1
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$repo = (Resolve-Path "$here\..\..\..").Path
$stage = "$repo\work\botwrecomp-ohos\src"
$obj = "$repo\work\botwrecomp-ohos\obj"
$gen = "$repo\work\botwrecomp-ohos\gen"
New-Item -ItemType Directory -Force $obj | Out-Null
$sdk = 'C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\native'
$clang = "$sdk\llvm\bin\clang.exe"
$sysroot = "$sdk\sysroot"
$deps = "$repo\prepared\botwrecomp\ohos-deps"
$incdirs = @("-I$repo\work\botwrecomp-ohos\compat", "-I$stage\runtime", "-I$stage\runtime\nvn", "-I$stage\android\common",
    "-I$repo\prepared\botwrecomp\sdl-ohos\include", "-I$deps\include", "-I$deps\volk", "-I$stage\third_party\imgui",
    "-I$stage\third_party\imgui\backends", "-I$stage\third_party\smaa\Textures", "-I$gen", "-I$gen\inc", "-I$gen\benchmark",
    "-I$stage\runtime\nvn\vulkan", "-I$stage\third_party\smaa", "-I$stage\third_party\lzma")
$defs = @('-DVK_NO_PROTOTYPES', '-DIMGUI_IMPL_VULKAN_USE_VOLK', '-DVMA_STATIC_VULKAN_FUNCTIONS=0', '-DVMA_DYNAMIC_VULKAN_FUNCTIONS=1', '-DLARECOMP_NO_FFMPEG', '-DGAMELIB_ID="0000000000000000"')
$common = @('--target=aarch64-linux-ohos', "--sysroot=$sysroot", '-O0', '-fPIC', '-fno-strict-aliasing', '-Wno-unused-function', '-Wno-format', '-Wno-int-conversion', '-Wno-incompatible-function-pointer-types', '-Wno-implicit-function-declaration', '-Wno-pointer-sign', '-Wno-deprecated-declarations')

$c = @(); $cxx = @()
$c += Get-ChildItem "$stage\runtime" -Filter *.c | Where-Object { $_.Name -ne 'android.c' }
$c += Get-ChildItem "$stage\runtime\hle" -Filter *.c | Where-Object { $_.Name -ne 'movie.c' }
$c += Get-ChildItem "$stage\runtime\services" -Filter *.c
$c += Get-ChildItem "$stage\runtime\nvn" -Filter *.c
$c += Get-ChildItem "$stage\runtime\nvn\maxwell" -Filter *.c
$c += Get-ChildItem "$stage\runtime\nvn\vulkan" -Filter *.c | Where-Object { $_.Name -notin @('android_driver.c', 'shaders.c') }
$c += Get-Item "$stage\runtime\nvn\vulkan\nolsfg\lsfg_stub.c"
$c += Get-Item "$stage\runtime\platform\openharmony.c"
$c += Get-ChildItem "$stage\third_party\lzma" -Filter *.c
$cxx += Get-ChildItem "$stage\runtime\nvn\vulkan" -Filter *.cpp
$cxx += Get-ChildItem "$stage\runtime\ui" -Filter *.mm
$cxx += Get-ChildItem "$stage\runtime\ui" -Filter *.cpp
$cxx += Get-ChildItem "$stage\third_party\imgui" -Filter *.cpp
$cxx += Get-ChildItem "$stage\third_party\imgui\backends" -Filter *.cpp | Where-Object { $_.Name -in @('imgui_impl_sdl3.cpp', 'imgui_impl_vulkan.cpp') }
# guest_window.c is C, compile with the rest
$c += Get-Item "$stage\android\common\guest_window.c"

$results = @{ ok = @(); fail = @() }
foreach ($f in $c) {
    $o = "$obj\$($f.Directory.Name)_$($f.BaseName).o"
    $err = & $clang @common @incdirs @defs -c $f.FullName -o $o 2>&1
    if ($LASTEXITCODE -eq 0) { $results.ok += $f.Name } else {
        $e = ($err | Select-String -Pattern 'error:' | Select-Object -First 2 | ForEach-Object { $_.Line -replace '^.*?([^\\/]+:\d+:\d+:.*)$', '$1' }) -join ' | '
        $results.fail += ("{0} :: {1}" -f $f.Name, $e)
    }
}
foreach ($f in $cxx) {
    $o = "$obj\cxx_$($f.Directory.Name)_$($f.BaseName).o"
    $err = & $clang @common @incdirs @defs -x c++ -std=c++17 -c $f.FullName -o $o 2>&1
    if ($LASTEXITCODE -eq 0) { $results.ok += $f.Name } else {
        $e = ($err | Select-String -Pattern 'error:' | Select-Object -First 2 | ForEach-Object { $_.Line -replace '^.*?([^\\/]+:\d+:\d+:.*)$', '$1' }) -join ' | '
        $results.fail += ("{0} :: {1}" -f $f.Name, $e)
    }
}
"OK=$($results.ok.Count) FAIL=$($results.fail.Count) (not swept: hle/movie.c, vulkan/shaders.c, vulkan/android_driver.c, platform/android.c, vulkan/lsfg/)"
$results.fail | ForEach-Object { $_ }
if ($results.fail.Count) { exit 1 }