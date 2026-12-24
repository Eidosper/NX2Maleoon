param(
    [Parameter(Mandatory=$true)][string]$Mode,
    [Parameter(Mandatory=$true)][string]$EvName,
    [string]$Passes = "26,27,28,56,57"
)
$ErrorActionPreference = "Continue"
Set-Location D:\NX2Maleoon
$EvNamedir = "log\evidence-20261225-$EvName"
New-Item -ItemType Directory -Force -Path $EvNamedir | Out-Null
pwsh -NoProfile -File backends\BOTW2MaleoonNative\scripts\nx2m.ps1 run -Backend mln -EnvExtra "LARECOMP_MLN_GLSLDBG=$Mode" -MinFrames 2600 -TimeoutSec 240
Start-Sleep -Seconds 12
py -3.13 tools\passdbg_cli.py req_next
Start-Sleep -Seconds 6
pwsh -NoProfile -File backends\BOTW2MaleoonNative\scripts\nx2m.ps1 log "$EvNamedir\b_log.txt" | Select-Object -Last 1
py -3.13 tools\passdbg_cli.py pullpng "$EvNamedir\pd" $Passes
$pl = $Passes.Split(",")
$code = @"
from PIL import Image
import numpy as np, sys
pids = sys.argv[1].split(',')
for p in pids:
    try:
        im = Image.open(r'$EvNamedir\pd\p'+p+'.png').convert('RGBA')
    except Exception as e:
        print(p, 'MISSING'); continue
    a = np.array(im); r,g,b = [a[:,:,i].astype(int) for i in range(3)]
    hit = (r>150)&(g<60)&(b>150)
    ys,xs = np.nonzero(hit)
    if len(xs): print(p, im.size, 'magenta', len(xs), 'x %d..%d y %d..%d'%(xs.min(),xs.max(),ys.min(),ys.max()))
    else: print(p, im.size, 'magenta 0')
"@
py -3.13 -c $code ($pl -join ",")