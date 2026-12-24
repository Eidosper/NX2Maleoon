"""Sign and verify an unsigned HQF with the same debug certificate/profile as the installed HAP.

Usage: python sign_hqf.py <bundle> <unsigned.hqf> <signed.hqf> [--verify]

Reads the signing material through temp/nx2h (signing.material_for + agc.decrypt_password); passwords are never printed.
Mirrors what build_hap.ps1 does through signing.apply for a full HAP, without touching build-profile.json5.
"""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]          # native-harmonyos -> BOTW2MaleoonNative -> backends -> <repo>
DEVECO = Path(os.environ.get("TOTK_DEVECO") or r"C:\Program Files\Huawei\DevEco Studio")
JAVA = DEVECO / "jbr" / "bin" / "java.exe"
SIGN_JAR = DEVECO / "sdk" / "default" / "openharmony" / "toolchains" / "lib" / "hap-sign-tool.jar"


def _redact(text: str, secrets) -> str:
    for s in secrets:
        if s:
            text = text.replace(s, "***")
    return text


def _run(args, secrets):
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True, errors="replace")
    return r.returncode, _redact((r.stdout or "") + (r.stderr or ""), secrets)


def main() -> int:
    if len(sys.argv) < 4:
        print(__doc__)
        return 2
    bundle, src, dst = sys.argv[1], Path(sys.argv[2]).resolve(), Path(sys.argv[3]).resolve()
    verify = "--verify" in sys.argv[4:]

    sys.path.insert(0, str(REPO / "temp"))
    from nx2h import agc, signing

    cfg, _proj = signing.material_for(bundle)
    if not cfg:
        print(f"no signing material for {bundle} (checked ~/.nx2h/keys and DevEco projects)")
        return 3
    m = cfg["material"]
    key_pwd = agc.decrypt_password(m["keyPassword"])
    store_pwd = agc.decrypt_password(m["storePassword"])
    secrets = (key_pwd, store_pwd)

    dst.parent.mkdir(parents=True, exist_ok=True)
    code, out = _run([JAVA, "-jar", SIGN_JAR, "sign-app",
                      "-keyAlias", m["keyAlias"], "-signAlg", m["signAlg"], "-mode", "localSign",
                      "-appCertFile", m["certpath"], "-profileFile", m["profile"],
                      "-inFile", src, "-keystoreFile", m["storeFile"], "-outFile", dst,
                      "-keyPwd", key_pwd, "-keystorePwd", store_pwd, "-signCode", "1"], secrets)
    if code != 0 or not dst.is_file():
        print(out.strip()[-2000:])
        print(f"sign-app failed ({code})")
        return 4
    print(f"signed: {dst} ({dst.stat().st_size} bytes)")

    if verify:
        out_dir = dst.parent / "verify"
        out_dir.mkdir(exist_ok=True)
        vcode, vout = _run([JAVA, "-jar", SIGN_JAR, "verify-app",
                            "-inFile", dst, "-outCertChain", out_dir / "verify.cer",
                            "-outProfile", out_dir / "verify.p7b"], secrets)
        if vcode != 0:
            print(vout.strip()[-2000:])
            print(f"verify-app failed ({vcode})")
            return 5
        kept = out_dir / "verify.p7b"
        named = bundle.encode() in (kept.read_bytes() if kept.is_file() else b"")
        print(f"verify-app ok; profile names {bundle}: {named}")
        if not named:
            return 6
    return 0


if __name__ == "__main__":
    raise SystemExit(main())