"""Local HAP build page support: per-game build profiles, tool preflight and artifact lookup.

Multi-game by design: GAME_BUILD_PROFILES maps each game slug to its own HarmonyOS
project root and official build scripts. BOTW (botwrecomp) is fully mapped from the
repo scripts; other games have their own profile slots (filled in later) so switching
games never wrongly applies BOTW's .so paths. Toolchain audit is shared and primary.

Read-only checks only — the build executor is wired separately.
"""
from __future__ import annotations

import os
import shutil
import sys
from dataclasses import dataclass
from pathlib import Path

from .config import INSTALL_DIR, InstallerConfig
from . import signing

INSTALL_REPO = INSTALL_DIR.parent


@dataclass(frozen=True)
class GameBuildProfile:
    slug: str
    backend_name: str
    project_dir: str            # default HarmonyOS project root ("" = to configure)
    hap_script: str             # relative to project_dir or absolute for backend subfolder
    runtime_script: str
    gamelib_script: str
    integration_ready: bool     # whether game-specific script/lib mapping is wired
    notes: str


def _botw_project() -> str:
    p = INSTALL_REPO / "backends" / "BOTW2MaleoonNative"
    return str(p) if p.is_dir() else str(p)


GAME_BUILD_PROFILES: dict[str, GameBuildProfile] = {
    "botw": GameBuildProfile(
        slug="botw", backend_name="botwrecomp",
        project_dir=_botw_project(),
        hap_script="native-harmonyos/build_hap.ps1",
        runtime_script="scripts/build_ohos_runtime.ps1",
        gamelib_script="scripts/build_gamelib_ohos.ps1",
        integration_ready=True,
        notes="对应 BOTW2MaleoonNative 工程（AppScope / entry 在 backends/BOTW2MaleoonNative 根下，打包脚本在 native-harmonyos/）。",
    ),
    "totk": GameBuildProfile(
        slug="totk", backend_name="totkrecomp", project_dir="",
        hap_script="", runtime_script="", gamelib_script="",
        integration_ready=False,
        notes="王国之泪（totkrecomp）独立构建工程与脚本清单后续填入；通用工具链检查共用。",
    ),
    "za": GameBuildProfile(
        slug="za", backend_name="za_202", project_dir="",
        hap_script="", runtime_script="", gamelib_script="",
        integration_ready=False,
        notes="宝可梦传说 Z-A（za_202）构建工程与脚本清单后续填入（Switch 2 / NUP 形态）。",
    ),
    "oot": GameBuildProfile(
        slug="oot", backend_name="oot_v131072", project_dir="",
        hap_script="", runtime_script="", gamelib_script="",
        integration_ready=False,
        notes="时之笛（oot_v131072）构建工程与脚本清单后续填入。",
    ),
}

GAME_SHORT_NAMES = {
    "botw": "旷野之息", "totk": "王国之泪", "za": "宝可梦 Z-A", "oot": "时之笛",
}

MODE_LABELS = {
    "pack": "仅打包壳层（最快）",
    "runtime": "重编运行时",
    "full": "完整重编（含游戏库）",
}

MODE_DESCRIPTIONS = {
    "pack": (
        "复用本机已编译好的 .so 运行库重新组装 HAP（等价 build_hap.ps1 的打包段：拷贝运行库 → "
        "ohpm install → hvigor assembleHap → 白名单审计，通常 1–3 分钟）。仍需 Native SDK 编译原生桥 libbotwrecomp.so。"
    ),
    "runtime": (
        "先调用该游戏的运行时编译脚本（BOTW 为 scripts/build_ohos_runtime.ps1，OHOS clang 编译 libmain.so，"
        "增量约 3–10 分钟），再组装、签名并审计 HAP。"
    ),
    "full": (
        "完整链路：重编运行时 libmain.so → 基于你选择的 exefs 调游戏库编译脚本生成并编译 botwgame.so → 打包签名并审计。"
        "游戏库重编最慢（可达 10–30 分钟以上），首次需联网给生成器 venv 安装 unicorn / capstone / lz4。"
    ),
}


def profile_for(slug: str) -> GameBuildProfile:
    return GAME_BUILD_PROFILES.get(slug) or GameBuildProfile(
        slug=slug, backend_name=slug, project_dir="", hap_script="",
        runtime_script="", gamelib_script="", integration_ready=False,
        notes="自定义游戏构建档案待配置。")


def find_deveco_root(configured: str = "") -> str:
    cands = [
        configured,
        os.environ.get("TOTK_DEVECO", ""),
        os.environ.get("NX2M_DEVECO", ""),
        r"C:\Program Files\Huawei\DevEco Studio",
        r"C:\Program Files\Huawei\DevEcoStudio",
        r"D:\Huawei\DevEco Studio",
        r"D:\Program Files\Huawei\DevEco Studio",
    ]
    for c in cands:
        if c and (Path(c) / "tools" / "hvigor" / "bin" / "hvigorw.js").is_file():
            return str(Path(c))
    for c in cands:
        if c and Path(c).is_dir():
            return str(Path(c))
    return configured or r"C:\Program Files\Huawei\DevEco Studio"


def ps_host() -> Path | None:
    for name in ("pwsh", "powershell.exe"):
        hit = shutil.which(name)
        if hit and Path(hit).is_file():
            return Path(hit)
    win_ps = (Path(os.environ.get("SystemRoot", r"C:\Windows"))
              / "System32" / "WindowsPowerShell" / "v1.0" / "powershell.exe")
    return win_ps if win_ps.is_file() else None


def python_has_crypto() -> bool:
    try:
        import cryptography  # noqa: F401
        return True
    except Exception:
        return False


def exefs_for_entry(entry) -> str:
    if not entry:
        return ""
    for s in entry.sources or []:
        if s.get("kind") == "dir":
            d = Path(s.get("path", ""))
            for cand in (d / "exefs", d):
                if (cand / "main").is_file():
                    return str(cand)
    return ""


def find_existing_built_haps() -> list[Path]:
    out: list[Path] = []
    backends = INSTALL_REPO / "backends"
    if backends.is_dir():
        for p in backends.glob("*/artifacts/release/*/*.hap"):
            if p.is_file():
                out.append(p)
    out.sort(key=lambda p: p.stat().st_mtime if p.exists() else 0, reverse=True)
    return out


def _t(label: str, status: str, detail: str) -> dict:
    """status: ok / miss / todo / info"""
    return {"label": label, "status": status, "detail": detail}


def audit_build_tools(deveco_root: str) -> tuple[list[dict], int, int]:
    """Tool-by-tool preflight shared by all games. Returns (items, ok_count, total_count).

    Only `ok` vs `miss` count toward tool readiness.
    """
    droot = Path(deveco_root) if deveco_root else Path("__none__")
    exe = ".exe" if sys.platform == "win32" else ""
    items: list[dict] = []

    # 1. PowerShell host (official build scripts)
    ps = ps_host()
    items.append(_t(
        "PowerShell 宿主", "ok" if ps else "miss",
        f"{ps}" if ps else "未找到 powershell.exe / pwsh（官方构建脚本通过 PowerShell 运行）"))

    # 2. Node.js
    node = droot / "tools" / "node" / f"node{exe}"
    items.append(_t(
        "Node.js（DevEco 内置）", "ok" if node.is_file() else "miss",
        str(node) if node.is_file() else f"缺失：{node}（需安装 DevEco Studio 或修正其根目录）"))

    # 3. ohpm
    ohpm = droot / "tools" / "ohpm" / "bin" / "pm-cli.js"
    items.append(_t(
        "ohpm 包管理器", "ok" if ohpm.is_file() else "miss",
        str(ohpm) if ohpm.is_file() else f"缺失：{ohpm}（用于 ohpm install）"))

    # 4. hvigor
    hv = droot / "tools" / "hvigor" / "bin" / "hvigorw.js"
    items.append(_t(
        "hvigor 构建器", "ok" if hv.is_file() else "miss",
        str(hv) if hv.is_file() else f"缺失：{hv}（用于 hvigor assembleHap）"))

    # 5. JBR Java
    java = droot / "jbr" / "bin" / f"java{exe}"
    items.append(_t(
        "JBR Java 运行时", "ok" if java.is_file() else "miss",
        str(java) if java.is_file() else f"缺失：{java}（hvigor / 签名工具链 JAVA_HOME 需要）"))

    # 6. HarmonyOS / OpenHarmony SDK root
    sdk = droot / "sdk" / "default" / "openharmony"
    sdk_alt = droot / "sdk" / "default" / "harmonyos"
    sdk_hit = sdk if sdk.is_dir() else sdk_alt
    items.append(_t(
        "HarmonyOS / OHOS SDK", "ok" if sdk_hit.is_dir() else "miss",
        str(sdk_hit) if sdk_hit.is_dir() else f"未找到 {sdk}（DEVECO_SDK_HOME 指向 <DevEco>/sdk）"))

    # 7. OHOS clang + sysroot (needed by native shell CMake & runtime build)
    native = droot / "sdk" / "default" / "openharmony" / "native"
    clang = native / "llvm" / "bin" / f"clang{exe}"
    sysroot = native / "sysroot"
    clang_ok = clang.is_file() and sysroot.is_dir()
    items.append(_t(
        "OHOS clang 与 sysroot", "ok" if clang_ok else "miss",
        (f"{clang} + sysroot（编译原生桥 libbotwrecomp.so 与重编运行库都需要）" if clang_ok
         else f"缺 clang 或 sysroot（{native / 'llvm'}；需在 DevEco SDK Manager 安装 Native 组件）")))

    # 8. CMake + Ninja
    cmb = native / "build-tools" / "cmake" / "bin"
    cmake, ninja = cmb / f"cmake{exe}", cmb / f"ninja{exe}"
    cm_ok = cmake.is_file() and ninja.is_file()
    items.append(_t(
        "CMake 与 Ninja", "ok" if cm_ok else "miss",
        (f"{cmake} / ninja（hvigor externalNativeOptions 原生编译必需）" if cm_ok
         else f"缺 cmake 或 ninja：{cmb}")))

    # 9. libc++_shared.so
    cxx = native / "llvm" / "lib" / "aarch64-linux-ohos" / "libc++_shared.so"
    items.append(_t(
        "C++ 运行库 libc++_shared.so", "ok" if cxx.is_file() else "miss",
        str(cxx) if cxx.is_file() else f"缺失：{cxx}（打包必须随 HAP 携带）"))

    # 10. Python + cryptography
    items.append(_t(
        "Python + cryptography", "ok" if python_has_crypto() else "miss",
        (f"{sys.executable}（官方脚本用于 stage / signing.apply / 解包）" if python_has_crypto()
         else "当前 Python 缺少 cryptography 模块")))

    ok_n = sum(1 for i in items if i["status"] == "ok")
    return items, ok_n, len(items)


def audit_game_build(cfg: InstallerConfig, slug: str, project_dir: str, mode: str,
                     exefs_dir: str, bundle: str, sign_mode: str,
                     udid: str = "") -> list[dict]:
    """Game-specific build config, scripts, prebuilt libs / exefs and signing checks."""
    prof = profile_for(slug)
    items: list[dict] = []

    if not prof.integration_ready:
        pd = Path(project_dir) if project_dir else None
        if pd is None:
            items.append(_t("游戏构建工程目录", "todo",
                            f"{prof.notes} 可在上方指定该游戏的鸿蒙工程目录（非必填，仅用于浏览/检查）。"))
        else:
            ok = (pd / "AppScope").is_dir() and (pd / "hvigorfile.ts").is_file()
            items.append(_t("游戏构建工程目录", "ok" if ok else "todo",
                            (f"已识别鸿蒙工程：{pd}" if ok else
                             f"目录已选：{pd}（尚未确认含 AppScope / hvigorfile.ts）；专属脚本清单后续接入")))
        items.append(_t("游戏专属构建脚本与 .so 清单", "todo",
                        f"待后续填入（backend = {prof.backend_name}）：该游戏独立的打包脚本、重编脚本与原生库依赖表"))
    else:
        proj = Path(project_dir) if project_dir else Path(prof.project_dir)
        # scripts (hap_script may live under native-harmonyos/ relative to project root)
        hap_s = proj / prof.hap_script if prof.hap_script else None
        rt_s = proj / prof.runtime_script if prof.runtime_script else None
        gl_s = proj / prof.gamelib_script if prof.gamelib_script else None
        s_ok = bool(hap_s and hap_s.is_file())
        items.append(_t(
            "HAP 打包脚本 build_hap.ps1", "ok" if s_ok else "miss",
            (str(hap_s) if s_ok else f"未找到：{hap_s}（请检查工程目录设置）")))
        if mode in ("runtime", "full"):
            rt_ok = bool(rt_s and rt_s.is_file())
            items.append(_t("运行时编译脚本", "ok" if rt_ok else "miss",
                            str(rt_s) if rt_ok else f"未找到：{rt_s}"))
        if mode == "full":
            gl_ok = bool(gl_s and gl_s.is_file())
            items.append(_t("游戏库编译脚本", "ok" if gl_ok else "miss",
                            str(gl_s) if gl_ok else f"未找到：{gl_s}"))

        p_ok = (proj / "AppScope" / "app.json5").is_file() and (proj / "entry" / "src").is_dir() \
            and (proj / "entry" / "src" / "main" / "cpp" / "CMakeLists.txt").is_file()
        items.append(_t(
            "工程 ArkTS / 原生桥源码", "ok" if p_ok else "miss",
            (f"AppScope/app.json5 + entry/src + cpp/CMakeLists.txt 齐全（{proj}）" if p_ok
             else f"工程源码不完整：{proj}（需含 AppScope、entry/src 与 entry/src/main/cpp/CMakeLists.txt）")))

        # prebuilt .so chain (specific to botwrecomp; profile.is_botw handled by slug)
        libmain = INSTALL_REPO / "work" / "botwrecomp-ohos" / "libmain.so"
        gdir = INSTALL_REPO / "work" / "botwrecomp-recomp" / "gamelib-build"
        gso, gid = gdir / "botwgame.so", gdir / "botwgame.so.id"
        if mode in ("runtime", "full"):
            items.append(_t("运行时 libmain.so（本次重编）", "info",
                            f"将生成到 {libmain}（同时编译阶段需预置依赖 SDL3 / shaderc 与 MaleoonVK 头文件）"))
        else:
            items.append(_t("预编译 libmain.so", "ok" if libmain.is_file() else "miss",
                            (f"{libmain}（{libmain.stat().st_size // (1024 * 1024)} MB）" if libmain.is_file()
                             else f"未找到 {libmain}；请改用「重编运行时」模式或先跑 build_ohos_runtime.ps1")))

        if mode == "full":
            ex = Path(exefs_dir) if exefs_dir else None
            ex_ok = bool(ex and (ex / "main").is_file())
            ex_sdk = bool(ex and (ex / "sdk").exists())
            items.append(_t(
                "重编游戏库来源 exefs", "ok" if (ex_ok and ex_sdk) else "miss",
                (f"{ex}（含 main 与 sdk，将重新生成 botwgame.so）" if (ex_ok and ex_sdk)
                 else f"exefs 目录需含 main 和 sdk：当前「{exefs_dir or '未选择'}」")))
        else:
            ok = gso.is_file() and gid.is_file()
            items.append(_t(
                "预编译游戏库 botwgame.so (.id)", "ok" if ok else "miss",
                (f"{gdir}（{gso.stat().st_size // (1024 * 1024)} MB + .id）" if ok
                 else "缺少 botwgame.so 或 .id；请改用「完整重编」模式并指定 1.9.0 exefs")))

        sdl = INSTALL_REPO / "prepared" / "botwrecomp" / "sdl-ohos" / "lib" / "libSDL3.so"
        shc = INSTALL_REPO / "prepared" / "botwrecomp" / "ohos-deps" / "lib" / "libshaderc_shared.so"
        s_missing = [n for n, p in (("libSDL3.so", sdl), ("libshaderc_shared.so", shc)) if not p.is_file()]
        items.append(_t(
            "预置依赖 SDL3 / shaderc", "miss" if s_missing else "ok",
            (f"缺 {', '.join(s_missing)}（需先准备 prepared/botwrecomp 依赖）" if s_missing
             else "libSDL3.so 与 libshaderc_shared.so 在位（可选 libsquid.so 抓图层未装不影响构建）")))

    # Signing material for target bundle
    if sign_mode == "later":
        items.append(_t("目标包名与签名材料", "info",
                        f"本次不内嵌签名（推送 HAP 时按安装页包名自动改名重签）。目标构建包名：{bundle or '未填'}"))
    elif not signing.valid_bundle(bundle or ""):
        items.append(_t("目标包名与签名材料", "miss",
                        f"包名「{bundle}」不合法（首段须字母开头，如 nx2m.000000.botw）"))
    else:
        mat, info = signing.material_for(cfg, bundle, udid=udid)
        if mat and info.get("valid", True):
            items.append(_t("目标包名与签名材料", "ok",
                            f"{bundle} · 已匹配 {info.get('source', mat.source)} · 有效期 {info.get('expires', '?')}"))
        else:
            probs = info.get("problems") or []
            items.append(_t("目标包名与签名材料", "miss",
                            (f"有材料但不可用：{'；'.join(probs)}" if probs else
                             f"本机暂无 {bundle} 的调试 Profile。建议改用「暂不签名（推送时重签）」，或先到安装页为该包名获取材料")))

    return items
