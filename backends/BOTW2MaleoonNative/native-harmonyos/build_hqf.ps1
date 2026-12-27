# Build, sign, and optionally push an HQF incremental patch for the botwrecomp HAP.
#
# The patch carries only libs/arm64-v8a/libmain.so (the runtime); the installed HAP keeps everything else
# (ArkTS shell, libbotwrecomp.so, libSDL3.so, libshaderc_shared.so.1, libc++_shared.so, botwgame.so).
# patch.json takes bundleName / bundle version from the installed app on the device (or nx2m.local.json app.*),
# and the patch version code is always newer than what the device already has (never reused).
#
# Usage:
#   pwsh -File backends\BOTW2MaleoonNative\native-harmonyos\build_hqf.ps1 [-Tag dev] [-Push] [-Run]
#     -Tag dev               artifact folder: artifacts\release\<Tag>\botwrecomp-<Tag>.hqf
#     -Bundle <name>         override nx2m.local.json app.bundleName / $env:NX2M_BUNDLE
#     -PatchVersionCode N    override the automatic (installed + 1, at least 3000002)
#     -Push                  hdc send -> `bm quickfix -a -f <hqf> -d -o` -> confirm the new patch version code
#     -Run                   after a push: aa force-stop + aa start (launch only; starting the game is up to the UI)
param(
    [string]$Tag = 'dev',
    [string]$DevEcoRoot = '',
    [string]$Bundle = '',
    [int]$PatchVersionCode = 0,
    # Offline build overrides: when the device is unreachable, pass the installed HAP's bundle version
    # (from the last hqf-patch.json or device) and the currently applied patch code; otherwise the script
    # discovers both from the device.
    [int]$AppVersionCode = 0,
    [string]$AppVersionName = '',
    [int]$CurrentPatchCode = -1,
    [switch]$Push,
    [switch]$Run
)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$root = (Resolve-Path "$here\..").Path
$repo = (Resolve-Path "$root\..\..").Path
. "$root\scripts\nx2m_config.ps1"

if (-not $DevEcoRoot) { $DevEcoRoot = Get-Nx2mDevecoRoot }
$python = Get-Nx2mPython
$java = Join-Path $DevEcoRoot 'jbr\bin\java.exe'
$packingJar = Join-Path $DevEcoRoot 'sdk\default\openharmony\toolchains\lib\app_packing_tool.jar'
$strip = Join-Path $DevEcoRoot 'sdk\default\openharmony\native\llvm\bin\llvm-strip.exe'
foreach ($t in $java, $packingJar, $strip) { if (-not (Test-Path $t)) { throw "missing $t (set TOTK_DEVECO)" } }

$cfg = Get-Nx2mConfig -RepoRoot $repo
if (-not $Bundle) { $Bundle = Resolve-Nx2mBundle -RepoRoot $repo -Config $cfg }
if (-not $Bundle -or $Bundle -eq 'nx2h.u000000.botw') {
    throw 'bundleName not configured: set app.bundleName in nx2m.local.json (or pass -Bundle / set NX2M_BUNDLE)'
}

$runtime = "$repo\work\botwrecomp-ohos\libmain.so"
if (-not (Test-Path -LiteralPath $runtime)) { throw "missing $runtime (run scripts\build_ohos_runtime.ps1 first)" }
$rt = Get-Item -LiteralPath $runtime

# ---- device: the HAP on it fixes bundle version code/name, and its applied patch code bounds the next one
$hdc = $null
try { $hdc = Initialize-Nx2mHdc -RepoRoot $repo -Config $cfg } catch { $hdc = $null }
$device = if ($hdc) { Get-Nx2mDevice -Config $cfg } else { '' }
$info = $null
if ($hdc -and $device) {
    $targets = (& $hdc list targets 2>&1 | Out-String)
    if ($targets -match [regex]::Escape($device)) { $info = Get-Nx2mInstalledInfo -Hdc $hdc -Device $device -Bundle $Bundle }
}
if ($info) {
    $vc = $info.VersionCode; $vn = $info.VersionName; $curPatch = $info.PatchCode
} elseif ($AppVersionCode -gt 0 -and $CurrentPatchCode -ge 0) {
    $vc = $AppVersionCode
    $vn = if ($AppVersionName) { $AppVersionName } else { [string]$vc }
    $curPatch = $CurrentPatchCode
} elseif ($cfg -and $cfg.app -and $cfg.app.versionCode) {
    $vc = [int]$cfg.app.versionCode; $vn = [string]$cfg.app.versionName; $curPatch = 0
} else {
    throw "cannot determine the version of $Bundle`: device '$device' is unreachable or the bundle is not installed (offline build: pass -AppVersionCode and -CurrentPatchCode)"
}
if ($PatchVersionCode -le 0) {
    $floor = 3000002
    if ($cfg -and $cfg.hqf -and $cfg.hqf.nextPatchVersionCode) { $floor = [Math]::Max($floor, [int]$cfg.hqf.nextPatchVersionCode) }
    $PatchVersionCode = [Math]::Max($curPatch + 1, $floor)
}
"bundle: $Bundle ($vc $vn), installed patch: $curPatch -> new patch: $PatchVersionCode"
"runtime: $runtime ($($rt.Length) bytes, $($rt.LastWriteTime.ToString('MM-dd HH:mm:ss')))"

# ---- stage: stripped lib + patch.json
$stage = "$repo\work\hqf\$Tag"
if (Test-Path -LiteralPath $stage) { Remove-Item -Recurse -Force -LiteralPath $stage }
$libDst = "$stage\libs\arm64-v8a"
New-Item -ItemType Directory -Force $libDst | Out-Null
$stripped = "$libDst\libmain.so"
& $strip --strip-unneeded -o $stripped $runtime
if ($LASTEXITCODE) { throw 'llvm-strip failed' }
$patch = [ordered]@{
    app    = [ordered]@{ bundleName = $Bundle; versionCode = $vc; versionName = $vn; patchVersionCode = $PatchVersionCode; patchVersionName = "$PatchVersionCode" }
    module = [ordered]@{ name = 'entry'; type = 'patch'; deviceTypes = @('phone', 'tablet', '2in1'); originalModuleHash = '' }
}
[IO.File]::WriteAllText("$stage\patch.json", ($patch | ConvertTo-Json -Depth 6), (New-Object System.Text.UTF8Encoding($false)))

# ---- pack (app_packing_tool hqf mode) + sign (hap-sign-tool, same material as the HAP)
$unsigned = "$stage\entry-default-unsigned.hqf"
$signed = "$stage\entry-default-signed.hqf"
$packOut = & $java -jar $packingJar --mode hqf --json-path "$stage\patch.json" --lib-path "$stage\libs" --out-path $unsigned --force true 2>&1
if ($LASTEXITCODE -or -not (Test-Path -LiteralPath $unsigned)) { $packOut | ForEach-Object { "[pack] $_" }; throw 'app_packing_tool failed' }
& $python "$here\sign_hqf.py" $Bundle $unsigned $signed --verify
if ($LASTEXITCODE) { throw "sign_hqf.py failed ($LASTEXITCODE)" }

$out = "$root\artifacts\release\$Tag"
New-Item -ItemType Directory -Force $out | Out-Null
$hqf = "$out\botwrecomp-$Tag.hqf"
Copy-Item -LiteralPath $signed -Destination $hqf -Force
Copy-Item -LiteralPath "$stage\patch.json" -Destination "$out\hqf-patch.json" -Force
$h = (Get-FileHash -LiteralPath $hqf -Algorithm SHA256).Hash.Substring(0, 16).ToLower()
"hqf: $hqf ($([math]::Round((Get-Item -LiteralPath $hqf).Length / 1KB)) KB, sha256 $h...) patchVersionCode=$PatchVersionCode"

# ---- push: send, apply, confirm
if ($Push) {
    if (-not $hdc) { throw 'hdc not found' }
    if (-not $device) { throw 'no device configured (nx2m.local.json device)' }
    $remoteDir = '/data/local/tmp/nx2m'
    $remote = "$remoteDir/botwrecomp-$Tag-$PatchVersionCode.hqf"
    & $hdc -t $device shell "aa force-stop $Bundle" | Out-Null
    & $hdc -t $device shell "mkdir -p $remoteDir" | Out-Null
    $send = (& $hdc -t $device file send $hqf $remote 2>&1 | Out-String)
    if ($send -notmatch 'FileTransfer finish') { throw "hdc file send failed: $send" }
    $apply = (& $hdc -t $device shell "bm quickfix -a -f $remote -d -o" 2>&1 | Out-String)
    $after = Get-Nx2mInstalledInfo -Hdc $hdc -Device $device -Bundle $Bundle
    if (-not $after -or $after.PatchCode -ne $PatchVersionCode) {
        throw "quickfix apply did not take effect (want $PatchVersionCode, got $($after.PatchCode)): $apply"
    }
    & $hdc -t $device shell "rm -f $remote" | Out-Null
    "pushed: device $device now runs patch version code $($after.PatchCode)"
}

if ($Run) {
    if (-not $hdc -or -not $device) { throw 'hdc / device not available' }
    & $hdc -t $device shell "aa force-stop $Bundle" | Out-Null
    Start-Sleep -Milliseconds 1500
    $st = (& $hdc -t $device shell "aa start -b $Bundle -a EntryAbility" 2>&1 | Out-String).Trim()
    "start: $st"
}