# fetch_ohos_deps.ps1 — OHOS 侧第三方头文件/源码（与上游 android/deps/build_deps.sh 同 pin 同 sha256）
# 产物: prepared/botwrecomp/ohos-deps/{include/vulkan,include/vma,include/vk_video,volk/volk.{h,c}}
# 说明: 只取头文件与 volk 源（Vulkan 函数经 volk 从系统 libvulkan.so 加载）；shaderc / FFmpeg 另建，不在这里。
param(
    [string]$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
)
$ErrorActionPreference = 'Stop'
$out = Join-Path $RepoRoot 'prepared\botwrecomp\ohos-deps'
$src = Join-Path $RepoRoot 'work\botwrecomp-deps\ohos-src'
$tmp = Join-Path $RepoRoot 'work\botwrecomp-deps\ohos-unpack'
foreach ($d in @($out, $src, $tmp)) { New-Item -ItemType Directory -Force -Path $d | Out-Null }

$pkgs = @(
    @{ name = 'Vulkan-Headers-1.4.350.1.tar.gz'; url = 'https://codeload.github.com/KhronosGroup/Vulkan-Headers/tar.gz/refs/tags/vulkan-sdk-1.4.350.1'; sha = '6d1bb65e49520344cc0a48af3dc02e993781efff14c7ebdcb8ae9fa23ddf7e83' },
    @{ name = 'VulkanMemoryAllocator-3.3.0.tar.gz'; url = 'https://codeload.github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/tar.gz/refs/tags/v3.3.0'; sha = 'c4f6bbe6b5a45c2eb610ca9d231158e313086d5b1a40c9922cb42b597419b14e' },
    @{ name = 'volk-1.4.350.1.tar.gz'; url = 'https://codeload.github.com/zeux/volk/tar.gz/refs/tags/vulkan-sdk-1.4.350.1'; sha = '078a9411298e4e0f60f5f5398c890783427c25a414619294ca8e69587bbd5eae' }
)
foreach ($p in $pkgs) {
    $f = Join-Path $src $p.name
    if (-not (Test-Path $f)) {
        Write-Host "fetch $($p.name)"
        & curl.exe -fLsS --retry 3 --connect-timeout 15 --max-time 240 -o "$f.part" $p.url
        if ($LASTEXITCODE -ne 0) { throw "download failed: $($p.name)" }
        Move-Item "$f.part" $f -Force
    }
    $h = (Get-FileHash -Algorithm SHA256 -Path $f).Hash.ToLower()
    if ($h -ne $p.sha) { throw "$($p.name) sha256 mismatch: $h" }
}

function Unpack($name, $dir) {
    $d = Join-Path $tmp $dir
    if (Test-Path $d) { Remove-Item -Recurse -Force $d }
    New-Item -ItemType Directory -Force -Path $d | Out-Null
    & tar.exe -xf (Join-Path $src $name) -C $d --strip-components 1
    if ($LASTEXITCODE -ne 0) { throw "tar $name failed" }
    return $d
}

$vkh = Unpack 'Vulkan-Headers-1.4.350.1.tar.gz' 'vkh'
$inc = Join-Path $out 'include'
foreach ($sub in @('vulkan', 'vk_video')) {
    $to = Join-Path $inc $sub
    if (Test-Path $to) { Remove-Item -Recurse -Force $to }
    Copy-Item -Recurse (Join-Path $vkh "include\$sub") $to
}
$vma = Unpack 'VulkanMemoryAllocator-3.3.0.tar.gz' 'vma'
New-Item -ItemType Directory -Force -Path (Join-Path $inc 'vma') | Out-Null
Copy-Item (Join-Path $vma 'include\vk_mem_alloc.h') (Join-Path $inc 'vma\vk_mem_alloc.h') -Force
$volk = Unpack 'volk-1.4.350.1.tar.gz' 'volk'
$vo = Join-Path $out 'volk'
New-Item -ItemType Directory -Force -Path $vo | Out-Null
Copy-Item (Join-Path $volk 'volk.h'), (Join-Path $volk 'volk.c'), (Join-Path $volk 'LICENSE.md') $vo -Force

Write-Host "ohos-deps: $out"
Get-ChildItem $out | ForEach-Object { "  $($_.Name)" }