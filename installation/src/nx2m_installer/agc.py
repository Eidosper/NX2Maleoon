"""Huawei web login + automatic debug profile request (cross-platform port of nx2h/agc.py).

Flow (same as DevEco Studio's automatic signing):
  login     browser opens cn.devecostudio.huawei.com .../apply?port=<local>&appid=1007&code=<secret>
            local 127.0.0.1 HTTP callback receives tempToken/siteId -> JWT -> accessToken + team
  team      GET  /api/ups/user-permission-service/v1/user-team-list
  cert      EC P-256 key & CSR via keytool -> POST harmony-cert-manage/v1/cert/add (+ list + download)
  devices   GET device-manage/v1/device/list; register connected phone UDID when missing
  profile   POST provision-manage/v1/ide/test/provision/add -> download .p7b for the bundle

Credentials live in ~/.nx2m (DPAPI-sealed on Windows, chmod 0600 elsewhere) and are never logged.
"""
from __future__ import annotations

import base64
import email
import hashlib
import json
import os
import re
import secrets
import string
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from . import hdc, signing
from .config import INSTALL_DIR, InstallerConfig

LOGIN_WEB = "https://cn.devecostudio.huawei.com"
API = "https://connect-api.cloud.huawei.com"
APPID = "1007"
HOME = signing.NX2M_HOME
ACCOUNT = HOME / "account.dat"
KEYS = HOME / "keys"
PROFILES = KEYS / "profiles"
ALIAS = signing.ALIAS_DEFAULT
DNAME = "CN=DebugKey,OU=,O=,L=,ST=,C="
UA = {"User-Agent": "Chrome/49.0.2623.75", "accept-language": "zh-CN"}
SITES = {"1": "CN", "5": "SG", "7": "DE", "8": "RU"}

P_TEAMS = "/api/ups/user-permission-service/v1/user-team-list"
P_CERTS = "/api/cps/harmony-cert-manage/v1/cert/list"
P_CERT_ADD = "/api/cps/harmony-cert-manage/v1/cert/add"
P_CERT_DEL = "/api/cps/harmony-cert-manage/v1/cert/delete"
P_DEVICES = "/api/cps/device-manage/v1/device/list"
P_DEVICE_ADD = "/api/cps/device-manage/v1/device/add"
P_PROFILE_ADD = "/api/cps/provision-manage/v1/ide/test/provision/add"
P_PROFILE_DEL = "/api/cps/provision-manage/v1/provision/delete"
P_DOWNLOAD = "/api/amis/app-manage/v1/objects/url/reapply"

ERRORS = {
    "205389859": "账号登记的设备数量已到上限（AppGallery Connect → 设备管理里删掉不用的）",
    "205389857": "设备名称重复",
    "205389938": "调试 Profile 数量已到上限（AppGallery Connect → Profile 管理里删掉不用的）",
    "205389959": "这个包名的应用 ID 无效",
    "205389830": "Profile 名称重复",
}


class SigningError(Exception):
    pass


def _trace(line: str) -> None:
    try:
        HOME.mkdir(parents=True, exist_ok=True)
        with open(HOME / "login.log", "a", encoding="utf-8") as f:
            f.write(time.strftime("%Y-%m-%d %H:%M:%S ") + line + "\n")
    except OSError:
        pass


def _http(method: str, url: str, headers=None, body=None, timeout=60):
    data = None
    h = dict(UA, **(headers or {}))
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        h["Content-Type"] = "application/json;charset=UTF-8"
    req = urllib.request.Request(url, data=data, headers=h, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read() or b""
    except urllib.error.URLError as e:
        raise SigningError(f"连不上华为的服务器（{getattr(e, 'reason', e)}）：检查网络或代理")


def _json(raw: bytes) -> dict:
    try:
        v = json.loads(raw.decode("utf-8", "replace"))
        return v if isinstance(v, dict) else {"data": v}
    except ValueError:
        return {}


def _ok(r: dict) -> bool:
    ret = r.get("ret")
    return isinstance(ret, dict) and ret.get("code") in (0, "0")


def _fail(what: str, r: dict, status: int) -> SigningError:
    ret = r.get("ret") if isinstance(r.get("ret"), dict) else {}
    code = str(ret.get("code", status))
    msg = ERRORS.get(code) or ret.get("msg") or r.get("message") or f"HTTP {status}"
    return SigningError(f"{what}失败：{msg}（{code}）")


def _multipart(body: bytes, ctype: str) -> dict:
    msg = email.message_from_bytes(b"Content-Type: " + ctype.encode() + b"\r\n\r\n" + body)
    out = {}
    for part in msg.walk() if msg.is_multipart() else []:
        name = part.get_param("name", header="content-disposition")
        if name:
            out[name] = (part.get_payload(decode=True) or b"").decode("utf-8", "replace")
    return out


def _deveco_version() -> str:
    dev = signing.find_deveco_root()
    if dev:
        try:
            return json.loads((dev / "product-info.json").read_text(encoding="utf-8")).get("version") or "26.0.0.621"
        except (OSError, ValueError):
            pass
    return "26.0.0.621"


def _jwt_payload(jwt: str) -> dict:
    try:
        part = jwt.split(".")[1]
        return json.loads(base64.urlsafe_b64decode(part + "=" * (-len(part) % 4)))
    except (IndexError, ValueError):
        return {}


def _check_jwt(jwt: str, refresh: bool) -> dict:
    status, raw = _http("GET", f"{LOGIN_WEB}/authrouter/auth/api/jwToken/check",
                        headers={"jwtToken": jwt, "refresh": "true" if refresh else "false"})
    r = _json(raw)
    info = r.get("userInfo") if isinstance(r.get("userInfo"), dict) else {}
    if status != 200 or not r.get("status") or not info.get("accessToken"):
        raise SigningError("华为账号登录已失效，需要重新登录")
    return info


def login(say=print, timeout: int = 600) -> dict:
    """Open browser for Huawei account login and wait for localhost callback."""
    secret = uuid.uuid4().hex
    got, done = {}, threading.Event()

    class Callback(BaseHTTPRequestHandler):
        timeout = 20

        def _cors(self) -> None:
            self.send_header("Access-Control-Allow-Origin", self.headers.get("Origin") or "*")
            self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
            self.send_header("Access-Control-Allow-Headers", self.headers.get("Access-Control-Request-Headers") or "*")
            self.send_header("Access-Control-Allow-Private-Network", "true")

        def _body(self) -> bytes:
            if "chunked" in (self.headers.get("Transfer-Encoding") or "").lower():
                out = b""
                while True:
                    line = self.rfile.readline()
                    if not line:
                        break
                    size = int(line.split(b";")[0].strip() or b"0", 16)
                    if not size:
                        self.rfile.readline()
                        break
                    out += self.rfile.read(size)
                    self.rfile.readline()
                return out
            return self.rfile.read(int(self.headers.get("Content-Length") or 0))

        def _handle(self, body: bytes) -> None:
            u = urllib.parse.urlparse(self.path)
            fields = dict(urllib.parse.parse_qsl(u.query))
            ctype = self.headers.get("Content-Type", "")
            if "multipart/form-data" in ctype:
                fields.update(_multipart(body, ctype))
            elif "json" in ctype and body:
                fields.update({k: str(v) for k, v in _json(body).items()})
            elif body:
                fields.update(urllib.parse.parse_qsl(body.decode("utf-8", "replace")))
            ok = u.path == "/callback" and fields.get("code") == secret
            if ok:
                got.update(fields)
                done.set()
            if self.command == "GET" and not ok:
                page = "<meta charset=utf-8><p>NX2Maleoon 正在等待华为账号登录完成……</p>".encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(page)))
                self._cors()
                self.end_headers()
                self.wfile.write(page)
                return
            page = "loginSuccess" if ok and fields.get("tempToken") else "loginFailed"
            self.send_response(302)
            self.send_header("Location", f"{LOGIN_WEB}/console/DevEcoIDE/{page}")
            self._cors()
            self.end_headers()

        def do_OPTIONS(self) -> None:
            _trace(f"OPTIONS {urllib.parse.urlparse(self.path).path}")
            self.send_response(204)
            self._cors()
            self.end_headers()

        def do_POST(self) -> None:
            self._handle(self._body())

        def do_GET(self) -> None:
            self._handle(b"")

        def log_message(self, *a) -> None:
            pass

    srv = ThreadingHTTPServer(("127.0.0.1", 0), Callback)
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    try:
        url = f"{LOGIN_WEB}/console/DevEcoIDE/apply?port={srv.server_address[1]}&appid={APPID}&code={secret}"
        webbrowser.open(url)
        say("已在浏览器打开华为账号登录页，登录成功后会自动回到安装器……")
        if not done.wait(timeout):
            raise SigningError("等待华为账号登录超时（10 分钟）")
    finally:
        srv.shutdown()
    temp = (got.get("tempToken") or "").split("&")[0]
    if not temp:
        raise SigningError("登录被取消或未返回 tempToken")
    params = urllib.parse.urlencode({"tempToken": temp, "site": SITES.get(got.get("siteId", "1"), "CN"),
                                     "version": _deveco_version(), "appid": APPID})
    status, raw = _http("GET", f"{LOGIN_WEB}/authrouter/auth/api/temptoken/check?{params}")
    jwt = raw.decode("utf-8", "replace").strip().strip('"')
    if jwt.startswith("{"):
        r = _json(raw)
        jwt = r.get("jwtToken") or (r.get("data") if isinstance(r.get("data"), str) else "") or ""
    if jwt.count(".") != 2:
        raise SigningError(f"登录未换取到令牌（HTTP {status}）")
    info = _check_jwt(jwt, refresh=False)
    claims = _jwt_payload(jwt)
    acct = {"jwt": jwt, "accessToken": info["accessToken"], "userId": str(claims.get("userId") or ""),
            "userName": str(claims.get("userName") or ""), "time": time.time()}
    if not acct["userId"]:
        raise SigningError("登录令牌里没有用户 ID")
    _status, raw = _http("GET", API + P_TEAMS, headers={"uid": acct["userId"], "oauth2Token": acct["accessToken"]})
    teams = [t for t in (_json(raw).get("teams") or []) if isinstance(t, dict) and t.get("id")]
    if not teams:
        raise SigningError("该华为账号还没有开发者团队：请先在 developer.huawei.com 完成开发者实名认证")
    team = next((t for t in teams if str(t.get("id")) == acct["userId"]), teams[0])
    acct.update(teamId=str(team["id"]), teamName=str(team.get("name") or ""))
    signing.save_secret(ACCOUNT, acct)
    say(f"华为账号已登录：{acct['userName'] or acct['userId']}（团队 {acct['teamName'] or acct['teamId']}）")
    return acct


def account() -> dict:
    return signing.load_secret(ACCOUNT) if ACCOUNT.is_file() else {}


def _session(say=print, timeout: int = 600) -> dict:
    acct = account()
    if acct.get("jwt"):
        try:
            acct["accessToken"] = _check_jwt(acct["jwt"], refresh=True)["accessToken"]
            signing.save_secret(ACCOUNT, acct)
            return acct
        except SigningError:
            pass
    return login(say=say, timeout=timeout)


def _api(acct: dict, method: str, path: str, body=None, query=None, what: str = "", retry: bool = True) -> dict:
    url = API + path + ("?" + urllib.parse.urlencode(query) if query else "")
    headers = {"uid": acct["userId"], "teamId": acct["teamId"], "oauth2Token": acct["accessToken"]}
    status, raw = _http(method, url, headers=headers, body=body)
    if status in (401, 403) and retry:
        acct["accessToken"] = _check_jwt(acct["jwt"], refresh=True)["accessToken"]
        signing.save_secret(ACCOUNT, acct)
        return _api(acct, method, path, body, query, what, retry=False)
    r = _json(raw)
    if status != 200 or not _ok(r):
        raise _fail(what or path.rsplit("/", 2)[-2], r, status)
    return r


def _download(acct: dict, source: str, what: str) -> bytes:
    r = _api(acct, "POST", P_DOWNLOAD, body={"sourceUrls": source}, what=f"取{what}下载地址")
    urls = r.get("urlsInfo") or []
    if not urls or not urls[0].get("newUrl"):
        raise SigningError(f"{what}没有下载地址")
    status, raw = _http("GET", urls[0]["newUrl"], timeout=120)
    if status != 200 or not raw:
        raise SigningError(f"下载{what}失败（HTTP {status}）")
    return raw


def _keytool(cfg: InstallerConfig, args: list, pwd: str) -> None:
    import subprocess
    exe = signing.find_java(cfg, "keytool")
    if not exe:
        raise SigningError("未找到 keytool（请集成 Java 运行时到 tools/ 或安装 DevEco Studio）")
    env = dict(os.environ, NX2M_KS_PASS=pwd)
    proc = subprocess.run([exe] + args + ["-storepass:env", "NX2M_KS_PASS", "-keypass:env", "NX2M_KS_PASS"],
                          capture_output=True, text=True, encoding="utf-8", errors="replace",
                          env=env, timeout=120)
    if proc.returncode:
        msg = ((proc.stdout or "") + (proc.stderr or "")).replace(pwd, "***").strip()
        tail = msg.splitlines()[-1] if msg else "keytool failed"
        raise SigningError("生成签名密钥失败：" + tail[:200])


def _pc_part() -> str:
    """Stable 6-char base36 machine identifier (u-prefixed, cross-platform)."""
    import platform
    seed = platform.node() or str(uuid.getnode())
    n = int.from_bytes(hashlib.sha256(("nx2m-bundle:" + seed).encode()).digest()[:8], "big")
    b36 = string.digits + string.ascii_lowercase
    return "u" + "".join(b36[(n // 36 ** i) % 36] for i in range(6))


def _cert_name() -> str:
    return f"nx2m_debug_{_pc_part()}"


def _ensure_cert(cfg: InstallerConfig, acct: dict, say) -> str:
    key = signing.load_secret(KEYS / "key.dat") if (KEYS / "key.dat").is_file() else {}
    certs = _api(acct, "POST", P_CERTS, body={}, what="查询证书").get("certList") or []
    mine = [c for c in certs if c.get("certName") == key.get("certName", _cert_name())]
    p12, cer = KEYS / "nx2m.p12", KEYS / "nx2m.cer"
    now_ms = time.time() * 1000
    for c in mine:
        if (key.get("certId") == str(c.get("id")) and p12.is_file() and cer.is_file()
                and float(c.get("expireTime") or 0) > now_ms + 7 * 86400e3):
            return key["certId"]
    for c in mine:
        _api(acct, "DELETE", P_CERT_DEL, body={"certIds": [c["id"]]}, what="删除旧证书")
    say("正在生成密钥并申请调试证书（.p12 / .cer）…")
    KEYS.mkdir(parents=True, exist_ok=True)
    pwd = "".join(secrets.choice(string.ascii_letters + string.digits) for _ in range(24))
    for f in (p12, KEYS / "nx2m.csr", cer):
        f.unlink(missing_ok=True)
    _keytool(cfg, ["-genkeypair", "-alias", ALIAS, "-keyalg", "EC", "-sigalg", "SHA256withECDSA",
                   "-groupname", "secp256r1", "-keystore", str(p12), "-storetype", "pkcs12",
                   "-validity", "9125", "-dname", DNAME], pwd)
    _keytool(cfg, ["-certreq", "-alias", ALIAS, "-sigalg", "SHA256withECDSA", "-keystore", str(p12),
                   "-file", str(KEYS / "nx2m.csr")], pwd)
    name = _cert_name()
    _api(acct, "POST", P_CERT_ADD, what="申请调试证书",
         body={"csr": (KEYS / "nx2m.csr").read_text(encoding="utf-8"), "certName": name, "certType": "1"})
    certs = _api(acct, "POST", P_CERTS, body={}, what="查询证书").get("certList") or []
    c = next((x for x in certs if x.get("certName") == name), None)
    if not c:
        raise SigningError("证书申请后在华为账号里未找到")
    cer.write_bytes(_download(acct, c["certObjectId"], "证书"))
    signing.save_secret(KEYS / "key.dat", {"password": pwd, "certId": str(c["id"]), "certName": name})
    return str(c["id"])


def _devices(acct: dict) -> list:
    r = _api(acct, "GET", P_DEVICES, query={"encodeFlag": "0", "start": "1", "pageSize": "100"}, what="查询设备")
    out = list(r.get("list") or [])
    total = int(r.get("totalCount") or 0)
    if total > len(out):
        r = _api(acct, "GET", P_DEVICES, query={"encodeFlag": "0", "start": "1", "pageSize": str(total)}, what="查询设备")
        out = list(r.get("list") or [])
    return [d for d in out if isinstance(d, dict) and d.get("id")]


def _device_type(cfg: InstallerConfig, known: list) -> str:
    kind = hdc.shell("param get const.product.devicetype", cfg, timeout=10).strip().lower()
    types = {"wearable": "2", "tv": "8", "router": "9", "phone": "4", "tablet": "4", "2in1": "4"}
    return types.get(kind, "4")


def profile_path(bundle: str) -> Path:
    return PROFILES / f"{bundle}.p7b"


def ensure(cfg: InstallerConfig, bundle: str, say=print) -> Path:
    """Login (cached session first), ensure cert + device UDID + debug profile for bundle."""
    if not signing.valid_bundle(bundle):
        raise SigningError(f"包名 {bundle} 不符合鸿蒙规范（7–127 字节反向域名，首段以字母开头）")
    say("正在连接华为账号会话…")
    acct = _session(say)
    cert_id = _ensure_cert(cfg, acct, say)
    known = _devices(acct)
    udid = hdc.get_udid(cfg) if hdc.detect_device(cfg)[0] else ""
    if udid and udid not in {str(d.get("udid", "")).upper() for d in known}:
        say("正在把当前连接的手机登记为调试设备…")
        _api(acct, "POST", P_DEVICE_ADD, what="登记手机",
             body={"deviceName": f"nx2m_{int(time.time())}", "udid": udid, "deviceType": _device_type(cfg, known)})
        known = _devices(acct)
    if not known:
        raise SigningError("账号还没有登记任何调试手机：请连接手机（开发者模式 + USB 调试）后重试")
    say(f"正在为 {bundle} 申请调试 Profile（覆盖 {len(known)} 台登记设备）…")
    tag = hashlib.sha256(f"{bundle}:{time.time()}".encode()).hexdigest()[:8]
    r = _api(acct, "POST", P_PROFILE_ADD, what="申请调试 Profile",
             body={"certList": [cert_id], "packageName": bundle, "deviceList": [d["id"] for d in known],
                   "provisionName": f"nx2m_{bundle.rsplit('.', 1)[-1]}_{tag}", "aclPermissionList": []})
    url = r.get("provisionFileUrl") or (r.get("provisionInfo") or {}).get("provisionFileUrl")
    if not url:
        raise SigningError("Profile 申请成功但响应中没有下载地址")
    data = _download(acct, url, "Profile")
    PROFILES.mkdir(parents=True, exist_ok=True)
    out = profile_path(bundle)
    tmp = out.with_suffix(".tmp")
    tmp.write_bytes(data)
    os.replace(tmp, out)

    key = signing.load_secret(KEYS / "key.dat")
    old = (key.get("profiles") or {}).get(bundle)
    new_id = str(r.get("id") or (r.get("provisionInfo") or {}).get("id") or "")
    if old and old != new_id:
        try:
            _api(acct, "DELETE", P_PROFILE_DEL, query={"id": old}, body={}, what="删除旧 Profile")
        except SigningError:
            pass
    key["profiles"] = dict(key.get("profiles") or {}, **{bundle: new_id})
    signing.save_secret(KEYS / "key.dat", key)
    say(f"签名材料就绪：{bundle}")
    return out
