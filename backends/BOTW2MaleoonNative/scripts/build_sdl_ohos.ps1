# Cross-build libSDL3.so for HarmonyOS (OHOS) from an SDL3 main checkout.
# SDL 3.4.16 (what upstream BOTWRecompAndroid pins) has no OHOS backend; SDL main has one
# (video openharmony + audio ohaudio + Vulkan/GLES2). This script builds it with the DevEco SDK CMake toolchain.
#
#   backends\botwrecomp\scripts\build_sdl_ohos.ps1
#   -> prepared\botwrecomp\sdl-ohos\{include\SDL3\..., lib\libSDL3.so}
#
# Inputs (all outside the backend source tree, gitignored):
#   SDL source (default): <repo>\work\botwrecomp-deps\SDL-main  (checked against SDL_PIN)
#   build dir   (default): <repo>\work\botwrecomp-deps\sdl-ohos-build
# Env: BOTWRECOMP_SDL_SOURCE, BOTWRECOMP_SDL_OUT, BOTWRECOMP_DEVECO (default C:\Program Files\Huawei\DevEco Studio)
param(
    [string]$SdlSource = '',
    [string]$OutDir = '',
    [string]$BuildDir = '',
    [string]$DevEcoRoot = ''
)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$backend = (Resolve-Path (Join-Path $here '..')).ProviderPath
$repo = (Resolve-Path (Join-Path $backend '..\..')).ProviderPath
$pin = (Get-Content (Join-Path $backend 'SDL_PIN') -Encoding utf8 | Select-Object -First 1).Trim()
if (-not $DevEcoRoot) { $DevEcoRoot = if ($env:BOTWRECOMP_DEVECO) { $env:BOTWRECOMP_DEVECO } else { 'C:\Program Files\Huawei\DevEco Studio' } }
if (-not $SdlSource) { $SdlSource = if ($env:BOTWRECOMP_SDL_SOURCE) { $env:BOTWRECOMP_SDL_SOURCE } else { Join-Path $repo 'work\botwrecomp-deps\SDL-main' } }
if (-not $OutDir) { $OutDir = if ($env:BOTWRECOMP_SDL_OUT) { $env:BOTWRECOMP_SDL_OUT } else { Join-Path $repo 'prepared\botwrecomp\sdl-ohos' } }
if (-not $BuildDir) { $BuildDir = Join-Path $repo 'work\botwrecomp-deps\sdl-ohos-build' }

if (-not (Test-Path (Join-Path $SdlSource 'CMakeLists.txt'))) {
    throw "SDL source not found: $SdlSource (clone https://github.com/libsdl-org/SDL and check out $pin there, then rerun)"
}
if (Test-Path (Join-Path $SdlSource '.git')) {
    $head = (& git -C $SdlSource rev-parse HEAD 2>$null).Trim()
    if ($head -ne $pin) {
        Write-Warning "SDL source is at $($head.Substring(0,12)), SDL_PIN is $($pin.Substring(0,12)); building anyway"
    }
}

# BOTWRecomp local patch: report the selected 30/60/120 fps tier to ArkUI via SetExpectedFrameRateRange so the
# display can switch refresh rate. Idempotent: skipped when the marker is already in the SDL source.
$sdlCore = Join-Path $SdlSource 'src\core\openharmony\SDL_openharmony.c'
$fpsPatch = Join-Path $here 'sdl-openharmony-expected-fps.patch'
if ((Test-Path $sdlCore) -and (Test-Path $fpsPatch) -and
    -not (Select-String -LiteralPath $sdlCore -Pattern 'BOTWRECOMP_EXPECTED_FPS' -Quiet)) {
    & git -C $SdlSource apply --whitespace=nowarn $fpsPatch
    if ($LASTEXITCODE -ne 0) { throw "failed to apply $fpsPatch to $SdlSource" }
    Write-Output "applied SDL OHOS expected-frame-rate patch"
}

$sdk = Join-Path $DevEcoRoot 'sdk\default\openharmony\native'
$cmake = Join-Path $sdk 'build-tools\cmake\bin\cmake.exe'
$ninja = Join-Path $sdk 'build-tools\cmake\bin\ninja.exe'
$readelf = Join-Path $sdk 'llvm\bin\llvm-readelf.exe'
$toolchain = Join-Path $sdk 'build\cmake\ohos.toolchain.cmake'
foreach ($f in $cmake, $ninja, $toolchain) { if (-not (Test-Path $f)) { throw "missing $f (set BOTWRECOMP_DEVECO)" } }

New-Item -ItemType Directory -Force $BuildDir | Out-Null
$ErrorActionPreference = 'Continue'
$cfgLog = Join-Path $BuildDir 'configure.log'
& $cmake -S $SdlSource -B $BuildDir -G Ninja "-DCMAKE_MAKE_PROGRAM=$ninja" "-DCMAKE_TOOLCHAIN_FILE=$toolchain" `
    -DOHOS_ARCH=arm64-v8a -DCMAKE_BUILD_TYPE=Release -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF `
    -DCMAKE_PLATFORM_NO_VERSIONED_SONAME=ON `
    "-DCMAKE_INSTALL_PREFIX=$(Join-Path $OutDir 'tmp-install')" *> $cfgLog
if ($LASTEXITCODE -ne 0) { $ErrorActionPreference = 'Stop'; throw "SDL CMake configure failed, see $cfgLog" }
$buildLog = Join-Path $BuildDir 'build.log'
& $cmake --build $BuildDir --target SDL3-shared -j 8 *> $buildLog
$buildCode = $LASTEXITCODE
$ErrorActionPreference = 'Stop'

# Windows without symlink rights: hvigor/cmake's post-link symlink step (libSDL3.so -> .so.0 -> .so.0.5.3) may fail
# even though the real ELF is produced. Take the real ELF and name it libSDL3.so directly.
$real = Get-ChildItem $BuildDir -Filter 'libSDL3.so.*' -File |
    Where-Object { $_.Length -gt 100000 -and $_.Name -notmatch '\.so\.0$' } |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not $real) {
    throw "SDL build failed (exit $buildCode) and no libSDL3.so.* produced; see $buildLog"
}
if ($buildCode -ne 0) { Write-Warning "build step exited $buildCode (likely the Windows symlink post-step); real ELF found: $($real.Name)" }

New-Item -ItemType Directory -Force (Join-Path $OutDir 'lib') | Out-Null
Copy-Item $real.FullName (Join-Path $OutDir 'lib\libSDL3.so') -Force
$incRoot = Join-Path $OutDir 'include'
$incDst = Join-Path $incRoot 'SDL3'
if (Test-Path $incDst) { Remove-Item -Recurse -Force $incDst }
New-Item -ItemType Directory -Force $incRoot | Out-Null
# SDL3's headers are included as <SDL3/SDL.h>; source include/SDL3/*.h
Copy-Item (Join-Path $SdlSource 'include\SDL3') $incDst -Recurse -Force
if (-not (Test-Path (Join-Path $OutDir 'include\SDL3\SDL.h'))) { throw "headers not copied correctly to $OutDir\include\SDL3" }

$so = Join-Path $OutDir 'lib\libSDL3.so'
$machine = if (Test-Path $readelf) { (& $readelf -h $so | Select-String 'Machine:' | Select-Object -First 1).Line.Trim() } else { '(no readelf)' }
$sizeMb = [math]::Round((Get-Item $so).Length / 1MB, 2)
Write-Output "libSDL3.so: $so ($sizeMb MB) $machine"
if ($machine -notmatch 'AArch64') { throw "not an AArch64 ELF: $machine" }
Write-Output "SDL headers: $(Join-Path $OutDir 'include\SDL3')"
exit 0