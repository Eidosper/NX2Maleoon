param(
  [Parameter(Mandatory = $true)][string]$Path,
  [double]$FromT = -1,
  [double]$ToT = -1,
  [switch]$Detail
)
# Parses the runtime's periodic "[vk] t=..." summary lines (botwrecomp.log) and normalizes the counters per frame.
# Useful for comparing resolution / renderer / frame-rate settings without re-reading raw logs.
$re = [regex]'\[vk\] t=(?<t>[\d.]+) frame (?<frame>\d+) (?<fps>[\d.]+) fps max (?<max>\d+)ms .*?\((?<draws>\d+) draws, (?<skipped>\d+) skipped, (?<passes>\d+) passes, (?<disp>\d+) dispatches.*?(?<flushes>\d+) flushes, wait (?<wait>\d+)ms, compile (?<compile>\d+) \(waited (?<cwait>\d+)ms\), fbcopy (?<fbcopy>\d+) \(read (?<read>\d+), breaks (?<breaks>\d+)\), upload (?<upload>[\d.]+)MB, binds (?<binds>\d+) pipe (?<pipe>\d+) sets, gpu mem (?<mem>\d+)MB, (?<tex>\d+) textures\)'
$w = @{ n = 0; fps = 0.0; fpsMin = 1e9; fpsMax = 0.0; draws = 0.0; skipped = 0.0; passes = 0.0; disp = 0.0; flushes = 0.0; waitPct = 0.0; compile = 0.0; fbcopy = 0.0; read = 0.0; upload = 0.0; binds = 0.0; pipe = 0.0; mem = 0.0; tex = 0.0; maxMs = 0.0 }
$prevT = $null; $prevFrame = $null
foreach ($line in Get-Content -LiteralPath $Path) {
  $m = $re.Match($line)
  if (-not $m.Success) { continue }
  $t = [double]$m.Groups['t'].Value
  $frame = [long]$m.Groups['frame'].Value
  $fps = [double]$m.Groups['fps'].Value
  if ($null -eq $prevT) { $prevT = $t; $prevFrame = $frame; continue }
  $dt = $t - $prevT
  $frames = $frame - $prevFrame
  $prevT = $t; $prevFrame = $frame
  if ($dt -le 0 -or $frames -le 0) { continue }
  if (($FromT -ge 0 -and $t -lt $FromT) -or ($ToT -ge 0 -and $t -gt $ToT)) { continue }
  $draws = [double]$m.Groups['draws'].Value / $frames
  $passes = [double]$m.Groups['passes'].Value / $frames
  $binds = [double]$m.Groups['binds'].Value / $frames
  $pipe = [double]$m.Groups['pipe'].Value / $frames
  $fbcopy = [double]$m.Groups['fbcopy'].Value / $frames
  $read = [double]$m.Groups['read'].Value / $frames
  $upload = [double]$m.Groups['upload'].Value / $frames
  $waitPct = 100.0 * [double]$m.Groups['wait'].Value / ($dt * 1000.0)
  $compile = [double]$m.Groups['compile'].Value / $frames
  if ($Detail) {
    '{0,6} {1,6:F1} fps | {2,6:F0} draws {3,4:F0} passes {4,5:F0} binds {5,6:F0} sets {6,5:F1} fbcopy {7,5:F1} uploadMB | wait {8,4:F1}% compile {9:F2}/f' -f `
      [math]::Round($t,1), $fps, $draws, $passes, $binds, $pipe, $fbcopy, $upload, $waitPct, $compile
  }
  $w.n++; $w.fps += $fps; if ($fps -lt $w.fpsMin) { $w.fpsMin = $fps }; if ($fps -gt $w.fpsMax) { $w.fpsMax = $fps }
  $w.draws += $draws; $w.skipped += ([double]$m.Groups['skipped'].Value / $frames); $w.passes += $passes
  $w.disp += ([double]$m.Groups['disp'].Value / $frames); $w.flushes += ([double]$m.Groups['flushes'].Value / $frames)
  $w.waitPct += $waitPct; $w.compile += $compile; $w.fbcopy += $fbcopy; $w.read += $read; $w.upload += $upload
  $w.binds += $binds; $w.pipe += $pipe; $w.mem += [double]$m.Groups['mem'].Value; $w.tex += [double]$m.Groups['tex'].Value
  $w.maxMs += [double]$m.Groups['max'].Value
}
if ($w.n -eq 0) { Write-Output 'no [vk] summary intervals found'; exit 1 }
$n = $w.n
'{0} intervals ({1})' -f $n, (Split-Path -Leaf $Path)
'fps avg {0:F1} (min {1:F1}, max {2:F1}), max-frame-time avg {3:F0}ms, compile avg {4:F2}/frame' -f ($w.fps/$n), $w.fpsMin, $w.fpsMax, ($w.maxMs/$n), ($w.compile/$n)
'per frame: draws {0:F0} (skipped {1:F0}), passes {2:F0}, dispatches {3:F1}, flushes {4:F1}, binds {5:F0} pipe + {6:F0} sets, fbcopy {7:F1} (read {8:F0}), upload {9:F1} MB' -f ($w.draws/$n), ($w.skipped/$n), ($w.passes/$n), ($w.disp/$n), ($w.flushes/$n), ($w.binds/$n), ($w.pipe/$n), ($w.fbcopy/$n), ($w.read/$n), ($w.upload/$n)
'wait on GPU {0:F1}% of wall time, gpu mem {1:F0} MB, textures {2:F0}' -f ($w.waitPct/$n), ($w.mem/$n), ($w.tex/$n)