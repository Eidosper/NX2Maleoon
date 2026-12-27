# Run from the trusted NX2Maleoon root, with the scene already stable.
# Uses nx2m.ps1 status json only. Never starts or stops the app or restores a save.
[CmdletBinding()]
param(
    [ValidateSet('mln','nvn')][string]$Backend = 'mln',
    [ValidateRange(10,600)][int]$Seconds = 60,
    [switch]$SelfTest
)
$ErrorActionPreference='Stop'
function ConvertFrom-NxReviewStatus([string[]]$Lines) {
    if ($Lines.Count -lt 2 -or $Lines[0] -notmatch '^app=alive pid=(\d+)\s*$') { throw 'App is stopped or status header is invalid.' }
    $procId=$Matches[1]
    $data=($Lines[1..($Lines.Count-1)] -join [Environment]::NewLine) | ConvertFrom-Json
    if (-not $data.started -or $data.backend -ne $Backend -or $data.inputActive) { throw 'Verify backend, startup and input state.' }
    foreach ($field in 'ts','frames','elapsed','boot') {
        if ($null -eq $data.$field) { throw "Missing status field $field" }
    }
    return [pscustomobject]@{ Process=$procId; Boot=$data.boot; Stamp=[double]$data.ts; Frames=[double]$data.frames; Time=[double]$data.elapsed }
}
function Get-NxReviewWindow($Before,$After,[int]$Width) {
    if ($Before.Process -ne $After.Process -or $Before.Boot -ne $After.Boot) { throw 'App restarted. Discard this run.' }
    $dt=$After.Time-$Before.Time
    $df=$After.Frames-$Before.Frames
    if ($After.Stamp -le $Before.Stamp -or $dt -lt ($Width*0.85) -or $dt -gt ($Width*1.25) -or $df -le 0) {
        throw 'Stale status, unstable window or no advancing frames. Check the scene and sample again.'
    }
    return [pscustomobject]@{ Seconds=[math]::Round($dt,3); Frames=$df; Rate=[math]::Round($df/$dt,3) }
}
function Read-NxReviewStatus {
    $output=@(& $script:Cli status json)
    if ($LASTEXITCODE -ne 0) { throw 'nx2m status failed' }
    ConvertFrom-NxReviewStatus $output
}
if ($SelfTest) {
    $s=@{started=$true;backend=$Backend;inputActive=$false;ts=1000;frames=25;elapsed=5;boot='b'}
    $a=ConvertFrom-NxReviewStatus @('app=alive pid=123',($s | ConvertTo-Json -Compress))
    $s.ts=61000
    $s.frames=505
    $s.elapsed=65
    $b=ConvertFrom-NxReviewStatus @('app=alive pid=123',($s | ConvertTo-Json -Compress))
    $trial=Get-NxReviewWindow $a $b 60
    if ($trial.Rate -ne 8) { throw 'Test failed' }
    $blocked=0
    try { $null=Get-NxReviewWindow $a $a 60 } catch { $blocked++ }
    $b.Process='999'
    try { $null=Get-NxReviewWindow $a $b 60 } catch { $blocked++ }
    try { $null=ConvertFrom-NxReviewStatus @('app=dead pid=','{}') } catch { $blocked++ }
    if ($blocked -ne 3) { throw 'Failed to reject invalid status' }
    Write-Output 'PASS mock status: 480 / 60 = 8. Stale, restart and dead states rejected.'
    exit 0
}
$script:Cli=(Resolve-Path -LiteralPath '.\backends\BOTW2MaleoonNative\scripts\nx2m.ps1').Path
$prev=Read-NxReviewStatus
$rows=@()
foreach ($i in 1..3) {
    Start-Sleep -Seconds $Seconds
    $next=Read-NxReviewStatus
    $item=Get-NxReviewWindow $prev $next $Seconds
    $rows+=$item
    Write-Output "$Backend window $i  $($item.Frames) / $($item.Seconds)s = $($item.Rate)"
    $prev=$next
}
$mid=($rows.Rate | Sort-Object)[1]
$dest=Join-Path (Get-Location).Path 'log\review-d8df0be'
[void](New-Item -Path $dest -ItemType Directory -Force)
$file=Join-Path $dest ("rate-{0}-{1}.json" -f $Backend,(Get-Date -Format 'yyyyMMdd-HHmmssfff'))
[pscustomobject]@{Backend=$Backend;RuntimeRateMedian=$mid;Windows=$rows} | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $file -Encoding utf8
Write-Output "Median runtime frame count per second = $mid. Saved $file"
