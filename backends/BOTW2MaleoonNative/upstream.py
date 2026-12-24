"""BOTWRecompAndroid pinned upstream checkout helper.

    python upstream.py            ensure upstream/ exists at the commit in UPSTREAM_PIN
                                  (clone when missing, resume a stopped clone, report otherwise)
    python upstream.py --update   fetch and check out the pin (checkout must be clean)
    python upstream.py --check    exit 0 when upstream/ is at the pin, 2 otherwise

环境变量：
    BOTWRECOMP_UPSTREAM           检出目录（默认：本目录的 upstream/）
    BOTWRECOMP_UPSTREAM_SOURCE    首次克隆的来源（默认 GitHub；本机可指本地镜像仓库，省网）
    BOTWRECOMP_UPSTREAM_UNPINNED=1  构建时允许非 pin 提交（只警告）

只读上游、不修改上游文件；`upstream/` 已被 .gitignore 忽略，也不进完整包。
"""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
URL = "https://github.com/mamcjr/BOTWRecompAndroid.git"
PIN = (HERE / "UPSTREAM_PIN").read_text(encoding="utf-8").split()[0]
UPSTREAM = Path(os.environ.get("BOTWRECOMP_UPSTREAM") or (HERE / "upstream")).resolve()
SOURCE = os.environ.get("BOTWRECOMP_UPSTREAM_SOURCE") or URL


def git_config() -> list[str]:
    """Trust the checkout regardless of owner; keep LF for scripts that run in Linux containers."""
    dirs = []
    for p in (UPSTREAM, UPSTREAM.resolve()):
        d = p.as_posix()
        if os.name == "nt" and d.startswith("//"):
            d = "%(prefix)/" + d
        if d not in dirs:
            dirs.append(d)
    out: list[str] = []
    for d in dirs:
        out += ["-c", f"safe.directory={d}"]
    return out + ["-c", "core.autocrlf=false", "-c", "core.eol=lf"]


def git(*args: str, check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", *git_config(), "-C", str(UPSTREAM), *args],
        capture_output=True, text=True, errors="replace", check=check,
    )


def head() -> str | None:
    if not (UPSTREAM / ".git").exists():
        return None
    try:
        return git("rev-parse", "HEAD").stdout.strip() or None
    except (subprocess.CalledProcessError, FileNotFoundError):
        return None


def status() -> int:
    """0 at the pin, 1 missing, 2 elsewhere."""
    if not UPSTREAM.is_dir():
        print(f"上游检出缺失：{UPSTREAM}；运行 python {HERE.name}/upstream.py 拉取 pin {PIN[:12]}")
        return 1
    h = head()
    if h == PIN:
        print(f"上游检出 {UPSTREAM} 在 pin {PIN[:12]}")
        return 0
    if h is None:
        print(f"{UPSTREAM} 存在但没有 git HEAD（不是 BOTWRecompAndroid 检出）；移走或删掉后重新运行")
        return 2
    print(f"上游检出 {UPSTREAM} 在 {h[:12]}，pin 是 {PIN[:12]}；运行 upstream.py --update 同步")
    return 2


def resume() -> None:
    print(f"续上 {UPSTREAM} 的克隆 ...")
    if subprocess.run(
        ["git", *git_config(), "-C", str(UPSTREAM), "cat-file", "-e", PIN + "^{commit}"],
        capture_output=True,
    ).returncode:
        has_origin = subprocess.run(
            ["git", *git_config(), "-C", str(UPSTREAM), "config", "--get", "remote.origin.url"],
            capture_output=True, text=True,
        ).stdout.strip()
        if not has_origin:
            git("remote", "add", "origin", SOURCE)
        git("fetch", "origin", PIN)
    git("checkout", "--force", "--detach", PIN)


def ensure(update: bool = False) -> int:
    if not UPSTREAM.is_dir():
        if UPSTREAM.exists():
            sys.exit(f"{UPSTREAM} 不是目录，移走后再运行")
        UPSTREAM.parent.mkdir(parents=True, exist_ok=True)
        print(f"克隆 {SOURCE} 到 {UPSTREAM} ...")
        try:
            subprocess.run(
                ["git", *git_config(), "clone", "--no-checkout",
                 "--config", "core.autocrlf=false", "--config", "core.eol=lf",
                 SOURCE, str(UPSTREAM)],
                check=True,
            )
            git("checkout", "--detach", PIN)
        except FileNotFoundError as e:
            sys.exit(f"没有找到 git：{e}")
        except subprocess.CalledProcessError as e:
            sys.exit(f"克隆上游 {SOURCE} 失败：检查网络/来源后重试；中断的克隆再次运行会续上。\n{(e.stderr or '')}")
        return status()
    if head() is None:
        if any(UPSTREAM.iterdir()) and not (UPSTREAM / ".git").exists():
            sys.exit(f"{UPSTREAM} 已有别的文件，不是 BOTWRecompAndroid 检出：移走或删掉后再运行")
        resume()
        return status()
    if update and head() != PIN:
        if git("status", "--porcelain").stdout.strip():
            print(f"{UPSTREAM} 有本地修改，不动它")
            return 2
        try:
            git("fetch", "origin", PIN)
            git("checkout", "--detach", PIN)
        except subprocess.CalledProcessError as e:
            sys.exit(f"把上游移到 pin {PIN[:12]} 失败：\n{(e.stderr or '')}")
    return status()


def require() -> None:
    s = status()
    if s == 0 or os.environ.get("BOTWRECOMP_UPSTREAM_UNPINNED") == "1":
        return
    sys.exit(f"上游检出不在 pin 提交（status {s}）；见 backends/botwrecomp/upstream.py")


if __name__ == "__main__":
    if "--check" in sys.argv:
        sys.exit(status())
    sys.exit(ensure(update="--update" in sys.argv))