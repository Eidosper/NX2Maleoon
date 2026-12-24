# nx2m — PC-side CLI for the NX2Maleoon minimal shell (M4 seed; replaces temp\drive_run.ps1 / watch_run.ps1).
#
#   nx2m status [json]              shell status (pulled from filesDir/nx2m_status.json)
#   nx2m launch                     aa start the shell (no game start)
#   nx2m start -Backend nvn|mln [-EnvExtra "K=V ..."] [-TimeoutSec N]
#   nx2m run   -Backend nvn|mln [-EnvExtra "K=V ..."] [-MinFrames N] [-TimeoutSec N]
#                                   force-stop -> aa start -> start game -> wait frames >= MinFrames (default 1)
#   nx2m input "A,WAIT:20,UP+A:6" [-NoWait] [-TimeoutSec N]
#                                   scripted buttons through the runtime's LARECOMP_INPUT (relative frames)
#   nx2m wait [-MinFrames N] [-Stage text] [-Started] [-TimeoutSec N]
#   nx2m shot <file.jpeg>           snapshot_display + hdc file recv (evidence only; logic never waits on a screenshot)
#   nx2m log <file> [-Since N]      pull botwrecomp.log (optionally from line N) into <file>
#   nx2m stop                       ask the shell to exit (aa force-stop as fallback)
#   nx2m env                        resolved device / bundle / hdc port / files dir
#
# Channel: CLI -> app = `aa start -b <bundle> -a EntryAbility --ps nx2m <base64(json)>` (EntryAbility.onNewWant ->
# AppStorage -> page). App -> CLI = filesDir/nx2m_status.json written by the page every 500 ms (readable by hdc).
param(
  [Parameter(Position = 0)][string]$Command = 'status',
  [Parameter(Position = 1)][string]$Arg = '',
  [string]$Backend = 'nvn',
  [string]$EnvExtra = '',
  [int]$TimeoutSec = 60,
  [int]$MinFrames = 0,
  [string]$Stage = '',
  [int]$Since = -1,
  [string]$Device = '',
  [string]$Bundle = '',
  [switch]$NoWait,
  [switch]$Started
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\nx2m_config.ps1"

$repo = Get-Nx2mRepoRoot
$cfg = Get-Nx2mConfig -RepoRoot $repo
$hdcExe = Initialize-Nx2mHdc -RepoRoot $repo -Config $cfg
$dev = if ($Device) { $Device } else { Get-Nx2mDevice -Config $cfg }
$bundle = Resolve-Nx2mBundle -Bundle $Bundle -RepoRoot $repo -Config $cfg
if (-not $bundle) { throw 'no bundle: pass -Bundle, set NX2M_BUNDLE or nx2m.local.json app.bundleName' }
$filesDir = "/data/app/el2/100/base/$bundle/haps/entry/files"
$work = Join-Path $repo 'work\cli'
New-Item -ItemType Directory -Force -Path $work | Out-Null
$script:Target = @()
if ($dev) { $script:Target = @('-t', $dev) }

function Invoke-HdcRaw([string[]]$HdcArgs) {
  $out = & $hdcExe @script:Target @HdcArgs 2>&1 | Out-String
  return $out
}
function Invoke-Sh([string]$cmd) { return (Invoke-HdcRaw @('shell', $cmd)) }
function Get-AppPid {
  $o = Invoke-Sh "pidof $bundle"
  $m = [regex]::Match($o, '\b(\d+)\b')
  if ($m.Success) { return $m.Groups[1].Value }
  return ''
}
function Test-AppAlive { return ((Get-AppPid) -ne '') }

function Get-Status {
  $local = Join-Path $work 'status.json'
  if (Test-Path -LiteralPath $local) { Remove-Item -LiteralPath $local -Force }
  try { $null = Invoke-HdcRaw @('file', 'recv', "$filesDir/nx2m_status.json", $local) } catch { return $null }
  if (-not (Test-Path -LiteralPath $local)) { return $null }
  try { return (Get-Content -LiteralPath $local -Raw -Encoding utf8 | ConvertFrom-Json) } catch { return $null }
}

# One JSON command to the shell: `aa start ... --ps nx2m <base64(json)>`; returns the seq used.
function Send-Cmd([hashtable]$Cmd) {
  if (-not $Cmd.ContainsKey('seq')) { $Cmd['seq'] = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds() }
  $json = $Cmd | ConvertTo-Json -Compress
  $b64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($json))
  $out = Invoke-Sh "aa start -b $bundle -a EntryAbility --ps nx2m '$b64'"
  if ($out -notmatch 'successfully') { throw "aa start --ps failed: $($out.Trim())" }
  return [long]$Cmd['seq']
}

function Test-StatusFresh($s) {
  if (-not $s) { return $false }
  $age = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds() - [long]$s.ts
  return ($age -ge 0 -and $age -lt 3000)
}

function Wait-Status([scriptblock]$Cond, [int]$Timeout, [string]$What) {
  $t0 = Get-Date
  while (((Get-Date) - $t0).TotalSeconds -lt $Timeout) {
    $st = Get-Status
    if ($st -and (& $Cond $st)) { return $st }
    Start-Sleep -Milliseconds 400
  }
  return $null
}

function Format-Status($st) {
  if (-not $st) { return '' }
  $el = [math]::Round([double]$st.elapsed, 1)
  $tail = [string]$st.logTail
  if ($tail.Length -gt 90) { $tail = $tail.Substring(0, 90) + '...' }
  return ("started={0} backend={1} frames={2} stage='{3}' elapsed={4}s inputActive={5} inputUntil={6} cmdSeq={7} notice='{8}' logTail='{9}'" -f `
      $st.started, $st.backend, $st.frames, $st.stage, $el, $st.inputActive, $st.inputUntil, $st.cmdSeq, $st.notice, $tail)
}

$exit = 0
switch ($Command.ToLower()) {
  'status' {
    $alive = Test-AppAlive
    $st = Get-Status
    $pidv = Get-AppPid
    if (-not $st) {
      "app=$(if ($alive) { 'alive' } else { 'dead' }) pid=$pidv status=missing"
      $exit = 1
    }
    elseif ($Arg -eq 'json') {
      "app=$(if ($alive) { 'alive' } else { 'dead' }) pid=$pidv"
      Get-Content -LiteralPath (Join-Path $work 'status.json') -Raw -Encoding utf8
      if (-not $alive) { $exit = 1 }
    }
    else {
      "app=$(if ($alive) { 'alive' } else { 'dead' }) pid=$pidv $(Format-Status $st)"
      if (-not $alive) { $exit = 1 }
    }
  }

  'env' {
    "repo=$repo"
    "device=$dev"
    "hdcPort=$env:HDC_SERVER_PORT"
    "bundle=$bundle"
    "filesDir=$filesDir"
  }

  'launch' {
    if (-not (Test-AppAlive)) {
      $out = Invoke-Sh "aa start -b $bundle -a EntryAbility"
      if ($out -notmatch 'successfully') { throw "aa start failed: $($out.Trim())" }
    }
    $st = Wait-Status { param($s) Test-StatusFresh $s } 15 'status fresh'
    if (-not $st) { throw 'shell did not write a fresh nx2m_status.json (is the HAP with the CLI channel installed?)' }
    "launched pid=$(Get-AppPid) $(Format-Status $st)"
  }

  'start' {
    if (-not (Test-AppAlive)) { throw 'app not running: run `nx2m launch` (or `nx2m run`) first' }
    $cmd = @{ cmd = 'start'; backend = $Backend }
    if ($EnvExtra) { $cmd['env'] = $EnvExtra }
    $seq = Send-Cmd $cmd
    $st = Wait-Status { param($s) $s.started -eq $true } $TimeoutSec 'started'
    if (-not $st) { throw "timeout after ${TimeoutSec}s waiting for started (last: $(Format-Status (Get-Status)))" }
    "started backend=$($st.backend) cmdSeq=$($st.cmdSeq) seq=$seq"
  }

  'run' {
    Invoke-Sh "aa force-stop $bundle" | Out-Null
    Start-Sleep -Milliseconds 600
    $out = Invoke-Sh "aa start -b $bundle -a EntryAbility"
    if ($out -notmatch 'successfully') { throw "aa start failed: $($out.Trim())" }
    $st = Wait-Status { param($s) Test-StatusFresh $s } 20 'status fresh'
    if (-not $st) { throw 'shell did not write a fresh nx2m_status.json (is the HAP with the CLI channel installed?)' }
    $cmd = @{ cmd = 'start'; backend = $Backend }
    if ($EnvExtra) { $cmd['env'] = $EnvExtra }
    $seq = Send-Cmd $cmd
    $st = Wait-Status { param($s) $s.started -eq $true } $TimeoutSec 'started'
    if (-not $st) { throw "timeout after ${TimeoutSec}s waiting for started (last: $(Format-Status (Get-Status)))" }
    $mf = if ($MinFrames -gt 0) { $MinFrames } else { 1 }
    $st = Wait-Status { param($s) [int]$s.frames -ge $mf } $TimeoutSec "frames>=$mf"
    if (-not $st) { throw "timeout after ${TimeoutSec}s waiting for frames>=$mf (last: $(Format-Status (Get-Status)))" }
    "running backend=$($st.backend) frames=$($st.frames) stage='$($st.stage)' elapsed=$([math]::Round([double]$st.elapsed, 1))s"
  }

  'input' {
    if (-not $Arg) { throw 'usage: nx2m input "A,WAIT:20,UP+A:6"' }
    if (-not (Test-AppAlive)) { throw 'app not running' }
    $seq = Send-Cmd @{ cmd = 'input'; keys = $Arg }
    if ($NoWait) { "sent keys=$Arg seq=$seq"; break }
    $st = Wait-Status { param($s) [long]$s.cmdSeq -ge $seq } 6 'cmd ack'
    if (-not $st) { throw 'input command was not picked up (is the game started? see `nx2m status`)' }
    if (-not $st.started) { throw 'input ignored: game not started' }
    $until = [int]$st.inputUntil
    $st = Wait-Status { param($s) [int]$s.frames -ge ($until + 2) } $TimeoutSec "input done"
    if (-not $st) { throw "timeout after ${TimeoutSec}s waiting for the input sequence to finish (until=$until)" }
    "input done: keys=$Arg untilFrame=$until frames=$($st.frames)"
  }

  'wait' {
    $hasCond = $Started -or ($MinFrames -gt 0) -or $Stage
    if (-not $hasCond) { $MinFrames = 1 }
    $cond = {
      param($s)
      $ok = $true
      if ($Started) { $ok = $ok -and ($s.started -eq $true) }
      if ($MinFrames -gt 0) { $ok = $ok -and ([int]$s.frames -ge $MinFrames) }
      if ($Stage) { $ok = $ok -and ([string]$s.stage -like "*$Stage*") }
      return $ok
    }
    $st = Wait-Status $cond $TimeoutSec 'wait'
    if (-not $st) { throw "timeout after ${TimeoutSec}s (last: $(Format-Status (Get-Status)))" }
    "ok $(Format-Status $st)"
  }

  'shot' {
    $remote = '/data/local/tmp/nx2m_shot.jpeg'
    Invoke-Sh "snapshot_display -f $remote" | Out-Null
    $local = if ($Arg) { $Arg } else { Join-Path $work 'shot.jpeg' }
    $out = Invoke-HdcRaw @('file', 'recv', $remote, $local)
    if (-not (Test-Path -LiteralPath $local)) { throw "snapshot recv failed: $($out.Trim())" }
    $len = (Get-Item -LiteralPath $local).Length
    "shot: $local ($len bytes)"
  }

  'log' {
    $local = if ($Arg) { $Arg } else { Join-Path $work 'botwrecomp.log' }
    $tmp = Join-Path $work 'botwrecomp_full.log'
    if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Force }
    $out = Invoke-HdcRaw @('file', 'recv', "$filesDir/botwrecomp.log", $tmp)
    if (-not (Test-Path -LiteralPath $tmp)) { throw "log recv failed: $($out.Trim())" }
    $sr = New-Object System.IO.StreamReader($tmp, [Text.Encoding]::UTF8)
    $parent = Split-Path -Parent $local
    if ($parent -and -not (Test-Path -LiteralPath $parent)) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
    $sw = New-Object System.IO.StreamWriter($local, $false, (New-Object System.Text.UTF8Encoding($false)))
    $idx = 0; $kept = 0
    while ($null -ne ($line = $sr.ReadLine())) {
      if ($Since -lt 0 -or $idx -ge $Since) { $sw.WriteLine($line); $kept++ }
      $idx++
    }
    $sw.Close(); $sr.Close()
    "log: $kept lines (of $idx) -> $local"
  }

  'stop' {
    if (Test-AppAlive) {
      try { $null = Send-Cmd @{ cmd = 'stop' } } catch { }
      $t0 = Get-Date
      while ((Test-AppAlive) -and (((Get-Date) - $t0).TotalSeconds -lt 5)) { Start-Sleep -Milliseconds 300 }
      if (Test-AppAlive) { Invoke-Sh "aa force-stop $bundle" | Out-Null }
    }
    "stopped (alive=$(if (Test-AppAlive) { 'yes' } else { 'no' }))"
  }

  default { throw "unknown command '$Command' (status|launch|start|run|input|wait|shot|log|stop|env)" }
}
exit $exit