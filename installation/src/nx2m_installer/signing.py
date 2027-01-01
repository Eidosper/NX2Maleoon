"""Cross-platform signing material lookup, HAP bundle rename and jar signing.

Signing materials are local-only and never logged:
- Own AGC material: ~/.nx2m/keys (p12/cer + profiles/<bundle>.p7b, password sealed by
  Windows DPAPI, or 0600 file on macOS/Linux)
- Manual imports: ~/.nx2m/manual/<bundle>/ (user's own .p12/.cer/.p7b + password)
- Read-only reuse of legacy NX2Harmony AGC material: ~/.nx2h/keys (already on this PC)
"""
from __future__ import annotations

import base64
import ctypes
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import zipfile
from dataclasses import dataclass
from pathlib import Path

from .config import INSTALL_DIR, InstallerConfig
from .hdc import DEV_ECO_DEFAULTS

NX2M_HOME = Path.home() / ".nx2m"
NX2H_HOME = Path.home() / ".nx2h"
OHOS_CONFIG = Path.home() / ".ohos" / "config"
MANUAL_DIR = NX2M_HOME / "manual"
BUILD_HAP_DIR = INSTALL_DIR / "build" / "hap"
ALIAS_DEFAULT = "nx2mKey"

# Official configSchema_rich.json: first label starts with a letter, following labels allow digits
BUNDLE_RULE = re.compile(r"^[A-Za-z][0-9A-Za-z_]*(\.[0-9A-Za-z_]+)+$")


def valid_bundle(name: str) -> bool:
    return bool(BUNDLE_RULE.match(name or "")) and 7 <= len(name.encode("utf-8")) <= 127


# ---------------- Secrets at rest (DPAPI on Windows, 0600 file elsewhere) ----------------

class _Blob(ctypes.Structure):
    _fields_ = [("cbData", ctypes.c_uint32), ("pbData", ctypes.POINTER(ctypes.c_char))]


def _dpapi(data: bytes, protect: bool) -> bytes:
    crypt32, kernel32 = ctypes.windll.crypt32, ctypes.windll.kernel32
    kernel32.LocalFree.argtypes = [ctypes.c_void_p]
    buf = ctypes.create_string_buffer(data, len(data))
    src = _Blob(len(data), ctypes.cast(buf, ctypes.POINTER(ctypes.c_char)))
    dst = _Blob()
    fn = crypt32.CryptProtectData if protect else crypt32.CryptUnprotectData
    if not fn(ctypes.byref(src), None, None, None, None, 0x1, ctypes.byref(dst)):
        raise RuntimeError("无法读取本机加密存储（当前系统用户是否变更？）")
    try:
        return ctypes.string_at(dst.pbData, dst.cbData)
    finally:
        kernel32.LocalFree(ctypes.cast(dst.pbData, ctypes.c_void_p))


def save_secret(path: Path, obj: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    raw = json.dumps(obj, ensure_ascii=False).encode("utf-8")
    out = path.with_suffix(path.suffix + ".tmp")
    if sys.platform == "win32":
        out.write_bytes(_dpapi(raw, True))
    else:
        out.write_bytes(base64.b64encode(raw))
    os.chmod(out, 0o600)
    os.replace(out, path)


def load_secret(path: Path) -> dict:
    try:
        raw = path.read_bytes()
        if sys.platform == "win32":
            data = _dpapi(raw, False)
        else:
            data = base64.b64decode(raw)
        v = json.loads(data.decode("utf-8"))
        return v if isinstance(v, dict) else {}
    except Exception:
        return {}


# ---------------- hvigor password decryption (for legacy nx2h material) ----------------

_COMPONENT = bytes([49, 243, 9, 115, 214, 175, 91, 184, 211, 190, 177, 88, 101, 131, 192, 119])


def _gcm_open(key: bytes, blob: bytes) -> bytes:
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    n = int.from_bytes(blob[:4], "big")
    iv = blob[4:len(blob) - n]
    return AESGCM(key).decrypt(iv, blob[len(blob) - n:], None)


def _one_file(d: Path) -> bytes:
    files = [f for f in d.iterdir() if f.is_file()]
    if not files:
        raise RuntimeError(f"密钥材料目录为空: {d}")
    return files[0].read_bytes()


def _work_key(material_dir: Path) -> bytes:
    m = Path(material_dir)
    parts = [_one_file(d) for d in sorted((m / "fd").iterdir()) if d.is_dir()]
    if len(parts) != 3 or any(len(p) != 16 for p in parts):
        raise RuntimeError(f"密钥材料不完整: {m}")
    x = bytes(p ^ q ^ r ^ s for p, q, r, s in zip(*parts, _COMPONENT))
    salt = _one_file(m / "ac")
    root = hashlib.pbkdf2_hmac("sha256", x.decode("utf-8", "replace").encode("utf-8"), salt, 10000, 16)
    return _gcm_open(root, _one_file(m / "ce"))


def decrypt_hvigor_password(hexed: str, material_dir: Path) -> str:
    return _gcm_open(_work_key(Path(material_dir)), bytes.fromhex(hexed)).decode("utf-8")


# ---------------- Toolchain discovery ----------------

def find_deveco_root() -> Path | None:
    roots = []
    if os.environ.get("TOTK_DEVECO"):
        roots.append(Path(os.environ["TOTK_DEVECO"]))
    if os.environ.get("DEVECO_HOME"):
        roots.append(Path(os.environ["DEVECO_HOME"]))
    if sys.platform == "win32":
        roots += [Path(p) for p in DEV_ECO_DEFAULTS]
    for r in roots:
        if (r / "sdk").is_dir():
            return r
    return None


def find_java(cfg: InstallerConfig | None = None, exe: str = "java") -> str:
    plat_exe = exe + (".exe" if sys.platform == "win32" else "")
    bundled = [
        Path(INSTALL_DIR / "tools") / exe / plat_exe,
        Path(INSTALL_DIR / "tools") / "jre" / "bin" / plat_exe,
        Path(INSTALL_DIR / "tools") / "jdk" / "bin" / plat_exe,
    ]
    dev = find_deveco_root()
    if dev:
        bundled.append(dev / "jbr" / "bin" / plat_exe)
    jh = os.environ.get("JAVA_HOME", "")
    if jh:
        bundled.append(Path(jh) / "bin" / plat_exe)
    for p in bundled:
        if p.is_file():
            return str(p)
    w = shutil.which(exe)
    return w or ""


def find_jar(kind: str) -> str:
    """kind: 'sign' -> hap-sign-tool.jar, 'pack' -> app_packing_tool.jar."""
    name = "hap-sign-tool.jar" if kind == "sign" else "app_packing_tool.jar"
    bundled = [
        Path(INSTALL_DIR / "tools") / name,
        Path(INSTALL_DIR / "tools") / "lib" / name,
        Path(INSTALL_DIR / "tools") / "jar" / name,
    ]
    dev = find_deveco_root()
    if dev:
        bundled += [
            dev / "sdk" / "default" / "openharmony" / "toolchains" / "lib" / name,
            dev / "sdk" / "default" / "hms" / "toolchains" / "lib" / name,
        ]
    for p in bundled:
        if p.is_file():
            return str(p)
    return ""


# ---------------- Profile & material model ----------------

def profile_info(p7b: Path) -> dict | None:
    try:
        data = Path(p7b).read_bytes()
    except OSError:
        return None
    m = re.search(rb'"bundle-name"\s*:\s*"([^"]+)"', data)
    if not m:
        return None
    t = re.search(rb'"type"\s*:\s*"(debug|release)"', data)
    na = re.search(rb'"not-after"\s*:\s*(\d+)', data)
    dev = re.search(rb'"device-ids"\s*:\s*\[([^\]]*)\]', data)
    return {
        "bundle": m.group(1).decode("utf-8", "replace"),
        "type": t.group(1).decode() if t else "",
        "not_after": int(na.group(1)) if na else 0,
        "devices": dev.group(1).count(b'"') // 2 if dev else 0,
    }


def profile_device_ids(p7b: Path) -> list[str]:
    try:
        data = Path(p7b).read_bytes()
    except OSError:
        return []
    m = re.search(rb'"device-ids"\s*:\s*\[([^\]]*)\]', data)
    if not m:
        return []
    return [x.decode().upper() for x in re.findall(rb'"([0-9A-Za-z]+)"', m.group(1))]


@dataclass
class SigningMaterial:
    store_file: str
    key_alias: str
    cert_path: str
    profile: str
    store_pwd: str
    key_pwd: str
    source: str = ""

    @property
    def ready(self) -> bool:
        return all(Path(p).is_file() for p in (self.store_file, self.cert_path, self.profile)) \
            and bool(self.store_pwd and self.key_pwd)


def _candidate_materials(cfg: InstallerConfig, bundle: str) -> list[SigningMaterial]:
    out: list[SigningMaterial] = []

    # 1. Own AGC material (~/.nx2m/keys)
    kdir = NX2M_HOME / "keys"
    kd = load_secret(kdir / "key.dat") if (kdir / "key.dat").is_file() else {}
    p12, cer, p7b = kdir / "nx2m.p12", kdir / "nx2m.cer", kdir / "profiles" / f"{bundle}.p7b"
    if kd.get("password") and p12.is_file() and cer.is_file() and p7b.is_file():
        out.append(SigningMaterial(str(p12), ALIAS_DEFAULT, str(cer), str(p7b),
                                   kd["password"], kd["password"], source="本机自动申请 (~/.nx2m)"))

    # 2. Legacy NX2Harmony AGC material (~/.nx2h/keys) — read-only reuse
    hk = NX2H_HOME / "keys"
    hkd = load_secret(hk / "key.dat") if (hk / "key.dat").is_file() else {}
    hp12, hcer, hp7b = hk / "nx2h.p12", hk / "nx2h.cer", hk / "profiles" / f"{bundle}.p7b"
    if hkd.get("password") and hp12.is_file() and hcer.is_file() and hp7b.is_file():
        out.append(SigningMaterial(str(hp12), "debugKey", str(hcer), str(hp7b),
                                   hkd["password"], hkd["password"], source="复用 NX2Harmony 已签材料"))

    # 3. Manual imports (~/.nx2m/manual/<bundle>) and config manual_sign map
    imp_dirs = [MANUAL_DIR / bundle]
    extra = (cfg.manual_sign or {}).get(bundle) if cfg else None
    if isinstance(extra, dict) and extra.get("dir"):
        imp_dirs.insert(0, Path(extra["dir"]))
    for d in imp_dirs:
        md = load_secret(d / "material.dat")
        meta = load_secret(d / "info.dat") or (extra or {})
        p12f = d / meta.get("p12_name", "sign.p12")
        cerf = d / meta.get("cer_name", "sign.cer")
        p7bf = d / meta.get("p7b_name", "profile.p7b")
        if md.get("password") and p12f.is_file() and cerf.is_file() and p7bf.is_file():
            out.append(SigningMaterial(str(p12f), meta.get("keyAlias", ALIAS_DEFAULT),
                                       str(cerf), str(p7bf), md["password"], md["password"],
                                       source="手动导入材料"))
    return out


def validate_material(mat: SigningMaterial, bundle: str, udid: str = "") -> tuple[bool, list[str]]:
    """Return (ok, problems). Does not log or print secrets."""
    problems: list[str] = []
    if not mat or not mat.ready:
        return False, ["签名材料文件缺失或密码为空"]
    info = profile_info(Path(mat.profile))
    if not info:
        return False, ["Profile (.p7b) 无法解析"]
    if info["bundle"] != bundle:
        problems.append(f"Profile 包名 ({info['bundle']}) 与当前包名 ({bundle}) 不一致")
    if info["not_after"] and info["not_after"] < time.time():
        problems.append("调试 Profile 已过期")
    if udid:
        ids = profile_device_ids(Path(mat.profile))
        if info["type"] == "debug" and ids and udid.upper() not in ids:
            problems.append(f"设备 UDID ({udid[-8:]}) 不在调试 Profile 白名单内")
    return not problems, problems


def material_info(mat: SigningMaterial) -> dict:
    info = profile_info(Path(mat.profile)) or {}
    ts = info.get("not_after") or 0
    exp = time.strftime("%Y-%m-%d", time.localtime(ts / 1000 if ts > 1e11 else ts)) if ts else "未知"
    return {
        "bundle": info.get("bundle", ""),
        "type": info.get("type", ""),
        "expires": exp,
        "devices": info.get("devices", 0),
        "source": mat.source,
    }


def material_for(cfg: InstallerConfig, bundle: str, udid: str = "") -> tuple[SigningMaterial | None, dict]:
    """Find a valid material for (bundle, udid); returns (mat_or_None, info_dict)."""
    fallback = None
    fallback_info: dict = {}
    for mat in _candidate_materials(cfg, bundle):
        ok, probs = validate_material(mat, bundle, udid)
        inf = material_info(mat)
        inf["problems"] = probs
        inf["valid"] = ok
        if ok:
            return mat, inf
        if fallback is None and info_matches_bundle(mat, bundle):
            fallback, fallback_info = mat, inf
    return (fallback, fallback_info) if fallback is not None else (None, {})


def info_matches_bundle(mat: SigningMaterial, bundle: str) -> bool:
    info = profile_info(Path(mat.profile))
    return bool(info and info["bundle"] == bundle)


# ---------------- Manual import ----------------

def _keytool_list(keytool: str, p12: Path, password: str) -> tuple[bool, str, str]:
    """Verify keystore password and return (ok, combined_output, first_alias)."""
    env = dict(os.environ, NX2M_KS_PASS=password)
    try:
        r = subprocess.run(
            [keytool, "-list", "-keystore", str(p12), "-storetype", "PKCS12",
             "-storepass:env", "NX2M_KS_PASS"],
            capture_output=True, text=True, encoding="utf-8", errors="replace",
            timeout=30, env=env)
    except (OSError, subprocess.SubprocessError) as e:
        return False, str(e), ""
    out = ((r.stdout or "") + (r.stderr or ""))
    alias = ""
    for ln in out.splitlines():
        m = re.match(r"^\s*([A-Za-z0-9_.-]+)\s*,\s*(?:PrivateKeyEntry| trustedCertEntry|私钥条目)", ln, re.I)
        if m:
            alias = m.group(1)
            break
    if not alias:
        # English keytool non-verbose format: 'alias, <date>, PrivateKeyEntry,'
        for ln in out.splitlines():
            m = re.match(r"^\s*([^\s,]+)\s*,.*(?:PrivateKey|Entry)", ln, re.I)
            if m and m.group(1) not in ("Your", "Keystore", "Alias"):
                alias = m.group(1)
                break
    return r.returncode == 0, out.replace(password, "***"), alias


def import_manual_material(cfg: InstallerConfig, p12: str, cer: str, p7b: str,
                           password: str, alias: str = "", udid: str = "") -> tuple[bool, str, dict]:
    for label, p in ((".p12 密钥库", p12), (".cer 证书", cer), (".p7b Profile", p7b)):
        if not p or not Path(p).is_file():
            return False, f"未选择有效的 {label} 文件", {}
    info = profile_info(Path(p7b))
    if not info:
        return False, "Profile (.p7b) 无法解析，请确认是华为 AGC 下载的调试 Profile", {}
    bundle = info["bundle"]
    keytool = find_java(cfg, exe="keytool")
    if not keytool:
        return False, "未找到 keytool（用于校验密钥库口令与别名）", {}
    if not alias:
        ok, out, found = _keytool_list(keytool, Path(p12), password)
        if not ok:
            tail = out.strip().splitlines()[-1] if out.strip() else "密码错误"
            return False, f"密钥库密码校验未通过：{tail}", {}
        alias = found or ALIAS_DEFAULT
    else:
        env = dict(os.environ, NX2M_KS_PASS=password)
        try:
            r = subprocess.run([keytool, "-list", "-keystore", p12, "-alias", alias,
                                "-storetype", "PKCS12", "-storepass:env", "NX2M_KS_PASS"],
                               capture_output=True, text=True, encoding="utf-8", errors="replace",
                               timeout=30, env=env)
        except (OSError, subprocess.SubprocessError) as e:
            return False, f"keytool 调用失败：{e}", {}
        if r.returncode != 0:
            return False, f"别名或密码不正确：{(r.stdout + r.stderr).replace(password, '***').strip()[-200:]}", {}

    dst = MANUAL_DIR / bundle
    dst.mkdir(parents=True, exist_ok=True)
    p12n, cern, p7bn = f"{bundle}.p12", f"{bundle}.cer", f"{bundle}.p7b"
    shutil.copy2(p12, dst / p12n)
    shutil.copy2(cer, dst / cern)
    shutil.copy2(p7b, dst / p7bn)
    save_secret(dst / "material.dat", {"password": password})
    meta = {"keyAlias": alias, "p12_name": p12n, "cer_name": cern, "p7b_name": p7bn}
    save_secret(dst / "info.dat", meta)
    cfg.manual_sign[bundle] = {"dir": str(dst), "keyAlias": alias}
    cfg.save()
    mat = SigningMaterial(str(dst / p12n), alias, str(dst / cern), str(dst / p7bn),
                          password, password, source="手动导入材料")
    ok, probs = validate_material(mat, bundle, udid)
    return ok, ("签名材料导入并校验通过" if ok else "材料已导入，但需注意：" + "；".join(probs)), material_info(mat)


# ---------------- HAP read / rename / sign ----------------

def read_hap_bundle(hap: Path) -> str:
    try:
        with zipfile.ZipFile(hap) as z:
            for name in ("pack.info", "module.json"):
                if name in z.namelist():
                    obj = json.loads(z.read(name).decode("utf-8"))
                    b = (obj.get("summary", {}).get("app", {}) if name == "pack.info" else obj.get("app", {})).get("bundleName")
                    if b:
                        return b
    except (OSError, zipfile.BadZipFile, ValueError):
        pass
    return ""


def repack_hap_bundle(src: Path, dst: Path, new_bundle: str) -> Path:
    """Rewrite module.json + pack.info bundleName into a fresh unsigned zip (strips old sign block)."""
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_suffix(".tmp.hap")
    with zipfile.ZipFile(src) as zin, zipfile.ZipFile(tmp, "w") as zout:
        for info in zin.infolist():
            data = zin.read(info.filename)
            if info.filename in ("module.json", "pack.info"):
                obj = json.loads(data.decode("utf-8"))
                changed = False
                if info.filename == "module.json":
                    if "app" in obj and "bundleName" in obj["app"]:
                        obj["app"]["bundleName"] = new_bundle
                        changed = True
                elif info.filename == "pack.info":
                    if "summary" in obj and "app" in obj["summary"]:
                        obj["summary"]["app"]["bundleName"] = new_bundle
                        changed = True
                if changed:
                    data = json.dumps(obj, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
            zi = zipfile.ZipInfo(info.filename, date_time=info.date_time)
            zi.compress_type = info.compress_type
            zi.external_attr = info.external_attr
            zi.extra = b""    # drop signature extra field from prior signature
            zout.writestr(zi, data)
    os.replace(tmp, dst)
    return dst


def _redact(text: str, secrets: tuple[str, ...]) -> str:
    for s in secrets:
        if s:
            text = text.replace(s, "***")
    return text


def sign_hap(cfg: InstallerConfig, src: Path, dst: Path, mat: SigningMaterial, log=None) -> tuple[bool, str]:
    java = find_java(cfg, "java")
    jar = find_jar("sign")
    if not java or not jar:
        return False, "缺少 Java 运行时或 hap-sign-tool.jar（请集成到 installation/tools/ 或安装 DevEco Studio）"
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists():
        dst.unlink()
    secrets = (mat.key_pwd, mat.store_pwd)
    args = [java, "-jar", jar, "sign-app",
            "-keyAlias", mat.key_alias, "-signAlg", "SHA256withECDSA", "-mode", "localSign",
            "-appCertFile", mat.cert_path, "-profileFile", mat.profile,
            "-inFile", str(src), "-keystoreFile", mat.store_file, "-outFile", str(dst),
            "-keyPwd", mat.key_pwd, "-keystorePwd", mat.store_pwd, "-signCode", "1"]
    try:
        r = subprocess.run(args, capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=300)
    except (OSError, subprocess.SubprocessError) as e:
        return False, f"调用签名工具失败: {e}"
    out = _redact((r.stdout or "") + (r.stderr or ""), secrets)
    if r.returncode != 0 or not dst.is_file():
        return False, "HAP 签名失败：" + (out.strip().splitlines()[-1] if out.strip() else f"exit={r.returncode}")
    if log:
        log("HAP 签名完成，正在校验签名与 Profile...")

    with tempfile.TemporaryDirectory(prefix="nx2m-vfy-") as td:
        td = Path(td)
        try:
            rv = subprocess.run([java, "-jar", jar, "verify-app", "-inFile", str(dst),
                                 "-outCertChain", str(td / "v.cer"), "-outProfile", str(td / "v.p7b")],
                                capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=180)
        except (OSError, subprocess.SubprocessError) as e:
            return False, f"校验签名失败: {e}"
        vout = _redact((rv.stdout or "") + (rv.stderr or ""), secrets)
        p7bf = td / "v.p7b"
        if rv.returncode != 0 or not p7bf.is_file() or b"Verify success" not in vout.encode() and b"success" not in vout.lower():
            return False, "签名校验未通过：" + vout.strip()[-200:]
        if mat.profile and Path(mat.profile).read_bytes() != p7bf.read_bytes():
            # Profile content may be re-encoded; compare embedded bundle instead
            vinfo = profile_info(p7bf)
            if not vinfo or vinfo.get("bundle") != profile_info(Path(mat.profile)).get("bundle"):
                return False, "签名校验输出的 Profile 包名与签名材料不一致"
    return True, str(dst)


def default_source_hap(cfg: InstallerConfig, slug: str = "") -> Path | None:
    """Bundled installation/hap -> user-picked cfg.hap_path -> repo artifacts fallback."""
    bundled = sorted((INSTALL_DIR / "hap").glob("*.hap"), key=lambda p: p.stat().st_mtime, reverse=True)
    if cfg.hap_path and Path(cfg.hap_path).is_file():
        # prefer explicit bundled release HAP for this game when matching name hint, else cfg.hap_path
        if bundled and slug and any(slug in p.name.lower() for p in bundled):
            for p in bundled:
                if slug in p.name.lower():
                    return p
        return Path(cfg.hap_path)
    if bundled:
        for p in bundled:
            if slug and slug in p.name.lower():
                return p
        return bundled[0]
    # Local development convenience: pick newest release signed HAP in repo artifacts
    repo = INSTALL_DIR.parent
    candidates = list(repo.glob("backends/*/artifacts/release/*/*.hap"))
    if candidates:
        candidates.sort(key=lambda p: (("signed" in p.name) and (p.stat().st_size > 50 << 20), p.stat().st_mtime), reverse=True)
        return candidates[0]
    return None


def prepare_signed_hap(cfg: InstallerConfig, bundle: str, mat: SigningMaterial,
                       src_hap: Path | None = None, log=None) -> tuple[Path | None, str]:
    """Rename HAP bundleName if needed and sign with material for target bundle (cached)."""
    src = src_hap or default_source_hap(cfg, "")
    if not src or not Path(src).is_file():
        return None, "未找到源 HAP：请把编译好的 .hap 放进 installation/hap/，或在安装界面选择 HAP 文件"
    src = Path(src)
    orig_bundle = read_hap_bundle(src)
    BUILD_HAP_DIR.mkdir(parents=True, exist_ok=True)
    tag = hashlib.sha1(f"{src}:{src.stat().st_mtime_ns}:{bundle}:{mat.profile}".encode()).hexdigest()[:10]
    safe_tag = re.sub(r"[^0-9A-Za-z_-]", "_", bundle)
    out = BUILD_HAP_DIR / f"{safe_tag}-{tag}.hap"
    meta_p = BUILD_HAP_DIR / f"{safe_tag}-{tag}.json"
    prof_mtime = Path(mat.profile).stat().st_mtime_ns if Path(mat.profile).is_file() else 0
    sig_info = {"src_mtime": src.stat().st_mtime_ns, "profile_mtime": prof_mtime, "bundle": bundle}
    if out.is_file() and meta_p.is_file():
        try:
            if json.loads(meta_p.read_text(encoding="utf-8")) == sig_info:
                if log:
                    log(f"复用已签好的 HAP 缓存：{out.name}")
                return out, ""
        except ValueError:
            pass

    if log:
        log(f"源 HAP：{src.name}（内嵌包名 {orig_bundle or '未知'}）")
        if orig_bundle != bundle:
            log(f"正在改写包名：{orig_bundle} -> {bundle}，并按新包名签名...")
        else:
            log(f"包名与目标一致（{bundle}），重新签名以确保 Profile 与设备匹配...")
    unsigned = BUILD_HAP_DIR / f"unsigned-{tag}.hap"
    try:
        repack_hap_bundle(src, unsigned, bundle)
    except Exception as e:
        return None, f"HAP 解包/改写包名失败：{e}"
    ok, msg = sign_hap(cfg, unsigned, out, mat, log=log)
    unsigned.unlink(missing_ok=True)
    if not ok:
        out.unlink(missing_ok=True)
        return None, msg
    meta_p.write_text(json.dumps(sig_info), encoding="utf-8")
    if log:
        log(f"重签 HAP 就绪：{out.name} ({out.stat().st_size / (1 << 20):.1f} MB)")
    return out, ""
