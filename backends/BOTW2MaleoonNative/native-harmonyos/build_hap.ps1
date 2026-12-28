# Build the botwrecomp backend HAP. The bundle name comes from <repo>\nx2m.local.json (app.bundleName), unless given by
# -Bundle or $env:NX2M_BUNDLE. The per-user nx2h signing configuration is swapped in before the hvigor build and put back
# afterwards (AppScope/app.json5 holds a neutral placeholder only).
# Usage: pwsh -File backends\BOTW2MaleoonNative\native-harmonyos\build_hap.ps1 [-Tag dev] [-Bundle nx2h.<bundle>]
param([string]$Tag = 'dev', [string]$DevEcoRoot = '', [string]$Bundle = '')
$ErrorActionPreference = 'Stop'
$scriptDir = $PSScriptRoot
$root = (Resolve-Path "$scriptDir\..").Path
$repo = (Resolve-Path "$root\..\..").Path
. "$root\scripts\nx2m_config.ps1"
if (-not $DevEcoRoot) { $DevEcoRoot = Get-Nx2mDevecoRoot }
$node = Join-Path $DevEcoRoot 'tools\node\node.exe'
$ohpm = Join-Path $DevEcoRoot 'tools\ohpm\bin\pm-cli.js'
$hvigor = Join-Path $DevEcoRoot 'tools\hvigor\bin\hvigorw.js'
foreach ($t in $node, $ohpm, $hvigor) { if (-not (Test-Path $t)) { throw "missing $t (set TOTK_DEVECO)" } }
$python = Get-Nx2mPython

$libDir = "$root\entry\libs\arm64-v8a"
$runtime = "$repo\work\botwrecomp-ohos\libmain.so"
$gameLib = "$repo\work\botwrecomp-recomp\gamelib-build\botwgame.so"
$gameLibId = "$gameLib.id"
$sdl = "$repo\prepared\botwrecomp\sdl-ohos\lib\libSDL3.so"
$shaderc = "$repo\prepared\botwrecomp\ohos-deps\lib\libshaderc_shared.so"
$libcxx = "$DevEcoRoot\sdk\default\openharmony\native\llvm\lib\aarch64-linux-ohos\libc++_shared.so"
# Graphics Profiler capture layer (optional: only bundled when the SDK is installed; override the SDK dir with $env:NX2M_GRAPHICS_PROFILER_SDK)
$squidSdk = if ($env:NX2M_GRAPHICS_PROFILER_SDK) { $env:NX2M_GRAPHICS_PROFILER_SDK } else { 'C:\Program Files\Graphics Profiler\frame_profiler\sdk' }
$squidSo = Join-Path $squidSdk 'libsquid.so'
foreach ($f in $runtime, $gameLib, $gameLibId, $sdl, $shaderc, $libcxx) { if (-not (Test-Path $f)) { throw "missing $f (build runtime/gamelib first)" } }

foreach ($stale in "$root\entry\build", "$root\entry\libs") { if (Test-Path $stale) { Remove-Item -Recurse -Force $stale } }
New-Item -ItemType Directory -Force $libDir | Out-Null
Copy-Item $sdl "$libDir\libSDL3.so" -Force
Copy-Item $shaderc "$libDir\libshaderc_shared.so.1" -Force
Copy-Item $libcxx "$libDir\libc++_shared.so" -Force
Copy-Item $gameLib "$libDir\botwgame.so" -Force
Copy-Item $gameLibId "$libDir\botwgame.so.id" -Force
if (Test-Path -LiteralPath $squidSo) { Copy-Item -LiteralPath $squidSo "$libDir\libsquid.so" -Force; "capture layer: $squidSo" }
else { "capture layer: libsquid.so not found at $squidSo, building without Graphics Profiler capture support" }

$env:DEVECO_SDK_HOME = Join-Path $DevEcoRoot 'sdk'
$env:NODE_HOME = Join-Path $DevEcoRoot 'tools\node'
$env:JAVA_HOME = Join-Path $DevEcoRoot 'jbr'
$env:PATH = "$env:NODE_HOME;$(Join-Path $DevEcoRoot 'tools\ohpm\bin');$(Join-Path $DevEcoRoot 'jbr\bin');$env:PATH"

$out = "$root\artifacts\release\$Tag"
New-Item -ItemType Directory -Force $out | Out-Null
$log = "$out\build.log"
$fromPc = [bool]$env:TOTK_OHOS_BUNDLE
$cfg = Get-Nx2mConfig -RepoRoot $repo
if (-not $Bundle -and $env:TOTK_OHOS_BUNDLE) { $Bundle = $env:TOTK_OHOS_BUNDLE }
if (-not $Bundle) { $Bundle = Resolve-Nx2mBundle -RepoRoot $repo -Config $cfg }
if (-not $fromPc) {
    if (-not $Bundle) { throw 'no bundleName: pass -Bundle, set NX2M_BUNDLE, or set app.bundleName in nx2m.local.json' }
    "bundle: $Bundle"
    $signCode = "import sys; from pathlib import Path; sys.path.insert(0, r'$repo\temp'); from nx2h import signing; print(signing.apply(Path(r'$root'), '$Bundle'))"
    & $python -c $signCode 2>&1 | Tee-Object -FilePath $log
    if ($LASTEXITCODE) { throw 'signing.apply failed' }
    if (-not (Test-Path "$root\build-profile.json5")) { throw "signing.apply produced no build-profile.json5 for $Bundle" }
} else {
    Set-Content -Path $log -Value '' -Encoding utf8
}
try {
    $ErrorActionPreference = 'Continue'
    Push-Location $root
    & $node $ohpm install 2>&1 | Out-File -Append -Encoding utf8 $log
    $code = $LASTEXITCODE
    if ($code -eq 0) {
        & $node $hvigor --no-daemon assembleHap --mode module -p module=entry@default -p product=default 2>&1 | Out-File -Append -Encoding utf8 $log
        $code = $LASTEXITCODE
    }
    Pop-Location
    $ErrorActionPreference = 'Stop'
    if ($code -ne 0) { throw "the HAP build failed ($code), see $log" }
} finally {
    if (-not $fromPc) {
        & $python -c "import sys; from pathlib import Path; sys.path.insert(0, r'$repo\temp'); from nx2h import signing; signing.restore(Path(r'$root'))" 2>&1 | Out-File -Append -Encoding utf8 $log
    }
}
$signed = "$root\entry\build\default\outputs\default\entry-default-signed.hap"
if (-not (Test-Path $signed)) { throw "no signed package at $signed" }
$hap = "$out\botwrecomp-harmonyos-$Tag-signed.hap"
Copy-Item $signed $hap -Force

# Audit every package entry: native libs + ArkTS/resources only, never game data or saves.
$allow = @('^module\.json$', '^pack\.info$', '^pkgContextInfo\.json$', '^resources\.index$', '^\.pages\.info$', '^ets/', '^resources/',
           '^libs/arm64-v8a/libbotwrecomp\.so$', '^libs/arm64-v8a/libmain\.so$', '^libs/arm64-v8a/libSDL3\.so$',
           '^libs/arm64-v8a/libshaderc_shared\.so\.1$', '^libs/arm64-v8a/libc\+\+_shared\.so$',
           '^libs/arm64-v8a/botwgame\.so$', '^libs/arm64-v8a/botwgame\.so\.id$', '^libs/arm64-v8a/libsquid\.so$')
Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = [IO.Compression.ZipFile]::OpenRead((Resolve-Path $hap).ProviderPath)
$lines = @(); $bad = @()
try {
    foreach ($e in $zip.Entries) {
        if (-not $e.FullName -or $e.FullName.EndsWith('/')) { continue }
        $ok = $false; foreach ($p in $allow) { if ($e.FullName -match $p) { $ok = $true; break } }
        if (-not $ok) { $bad += $e.FullName }
        $lines += ('{0,12} {1}' -f $e.Length, $e.FullName)
    }
} finally { $zip.Dispose() }
$lines | Set-Content -Encoding utf8 "$out\audit.txt"
if ($bad.Count) { throw ("package audit: unexpected entries: " + ($bad -join ', ')) }
"hap: $hap ($([math]::Round((Get-Item $hap).Length / 1MB)) MB); audit passed, $($lines.Count) entries"