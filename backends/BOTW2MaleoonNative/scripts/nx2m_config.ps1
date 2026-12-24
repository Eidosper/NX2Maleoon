# Shared local configuration for the NX2Maleoon scripts (build_hap.ps1 / build_hqf.ps1 / nx2m CLI).
# Dot-source it:  . "$backend\scripts\nx2m_config.ps1"
#
# Everything machine-specific lives in <repo>\nx2m.local.json (gitignored):
#   {
#     "device": "7QB0226728001177",          # hdc target serial
#     "hdcPort": 8710,                        # HDC_SERVER_PORT
#     "app": { "bundleName": "nx2h.ujx94pc.botw" },
#     "hqf": { "nextPatchVersionCode": 3000002 },
#     "testPrefix": { "nvn": "nvn", "mln": "mln" }
#   }
#
# Bundle-name resolution (highest first):
#   1. -Bundle <name>          (caller argument)
#   2. $env:NX2M_BUNDLE
#   3. nx2m.local.json  app.bundleName
#   4. AppScope\app.json5      (neutral placeholder only; not signable until configured)

function Get-Nx2mRepoRoot {
    param([string]$From = $PSScriptRoot)
    return (Resolve-Path (Join-Path $From '..\..\..')).Path   # <repo>\backends\BOTW2MaleoonNative\<here> -> <repo>
}

function Get-Nx2mConfig {
    param([string]$RepoRoot = (Get-Nx2mRepoRoot))
    $path = Join-Path $RepoRoot 'nx2m.local.json'
    if (-not (Test-Path -LiteralPath $path)) { return $null }
    try {
        return (Get-Content -LiteralPath $path -Raw -Encoding utf8 | ConvertFrom-Json)
    } catch {
        throw "nx2m.local.json is not valid JSON: $path ($($_.Exception.Message))"
    }
}

# Python for nx2h signing helpers: $env:PYTHON, the user's Python 3 (has cryptography), else python on PATH.
function Get-Nx2mPython {
    $cands = @()
    if ($env:PYTHON) { $cands += $env:PYTHON }
    $cands += @("$env:LOCALAPPDATA\Programs\Python\Python313\python.exe", 'python')
    foreach ($c in $cands) {
        $cmd = Get-Command $c -ErrorAction SilentlyContinue
        if (-not $cmd) { continue }
        & $cmd.Source -c 'import cryptography' 2>$null
        if ($LASTEXITCODE -eq 0) { return $cmd.Source }
    }
    throw 'no Python with the cryptography module found (set PYTHON)'
}

function Get-Nx2mBackendRoot {
    param([string]$RepoRoot = (Get-Nx2mRepoRoot))
    return (Join-Path $RepoRoot 'backends\BOTW2MaleoonNative')
}

function Get-Nx2mDevecoRoot {
    param([string]$DevEcoRoot = '')
    if ($DevEcoRoot) { return $DevEcoRoot }
    if ($env:TOTK_DEVECO) { return $env:TOTK_DEVECO }
    return 'C:\Program Files\Huawei\DevEco Studio'
}

function Resolve-Nx2mBundle {
    param(
        [string]$Bundle = '',
        [string]$RepoRoot = (Get-Nx2mRepoRoot),
        $Config = $null
    )
    if ($Bundle) { return $Bundle.Trim() }
    if ($env:NX2M_BUNDLE) { return $env:NX2M_BUNDLE.Trim() }
    if ($null -eq $Config) { $Config = Get-Nx2mConfig -RepoRoot $RepoRoot }
    if ($Config -and $Config.app -and $Config.app.bundleName) { return ([string]$Config.app.bundleName).Trim() }
    $appJson = Join-Path $RepoRoot 'backends\BOTW2MaleoonNative\AppScope\app.json5'
    if (Test-Path -LiteralPath $appJson) {
        $m = [regex]::Match((Get-Content -LiteralPath $appJson -Raw -Encoding utf8), '"bundleName"\s*:\s*"([^"]+)"')
        if ($m.Success) { return $m.Groups[1].Value }
    }
    return ''
}

function Get-Nx2mDevice {
    param($Config = $null)
    if ($env:NX2M_DEVICE) { return $env:NX2M_DEVICE.Trim() }
    if ($Config -and $Config.device) { return ([string]$Config.device).Trim() }
    return ''
}

function Get-Nx2mHdcPort {
    param($Config = $null)
    if ($Config -and $Config.hdcPort) { return ([string]$Config.hdcPort).Trim() }
    if ($env:HDC_SERVER_PORT) { return ([string]$env:HDC_SERVER_PORT).Trim() }
    return '8710'
}

# Sets HDC_SERVER_PORT for hdc invocations in this process; returns the hdc executable path.
function Initialize-Nx2mHdc {
    param([string]$RepoRoot = (Get-Nx2mRepoRoot), $Config = $null)
    if ($null -eq $Config) { $Config = Get-Nx2mConfig -RepoRoot $RepoRoot }
    $env:HDC_SERVER_PORT = Get-Nx2mHdcPort -Config $Config
    $cmd = Get-Command hdc -ErrorAction SilentlyContinue
    if (-not $cmd) { throw 'hdc not found on PATH (HarmonyOS SDK toolchains)' }
    return $cmd.Source
}

# Runs a shell command on the device; returns stdout+stderr as one string.
function Invoke-Nx2mHdcShell {
    param([string]$Hdc, [string]$Device, [string]$Command)
    $target = @()
    if ($Device) { $target = @('-t', $Device) }
    return (& $Hdc @target shell $Command 2>&1 | Out-String)
}

# Queries the installed bundle: version code/name and the applied quickfix patch version code (0 = none).
# Returns $null when the device cannot be reached or the bundle is not installed.
function Get-Nx2mInstalledInfo {
    param([string]$Hdc, [string]$Device, [string]$Bundle)
    $out = Invoke-Nx2mHdcShell -Hdc $Hdc -Device $Device -Command "bm quickfix -q -b $Bundle"
    $vc = [regex]::Match($out, 'bundle version code:\s*(\d+)')
    if (-not $vc.Success) { return $null }
    $vn = [regex]::Match($out, 'bundle version name:\s*([^\r\n]+)')
    $pc = [regex]::Match($out, 'patch version code:\s*(\d+)')
    return [pscustomobject]@{
        Bundle        = $Bundle
        VersionCode   = [int]$vc.Groups[1].Value
        VersionName   = if ($vn.Success) { $vn.Groups[1].Value.Trim() } else { '' }
        PatchCode     = if ($pc.Success) { [int]$pc.Groups[1].Value } else { 0 }
        Raw           = $out
    }
}