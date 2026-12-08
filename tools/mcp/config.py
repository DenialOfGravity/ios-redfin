"""Configuration for redfin-mcp server."""

from __future__ import annotations

import os
import secrets
import subprocess
from pathlib import Path
from urllib.parse import urlparse


def _parse_int(name: str, default: int) -> int:
    raw = os.environ.get(name, "").strip()
    return int(raw) if raw else default


def _parse_bool(name: str, default: bool) -> bool:
    raw = os.environ.get(name, "").strip().lower()
    if not raw:
        return default
    return raw in ("1", "true", "yes", "on")


HOST: str = os.environ.get("REDFIN_MCP_HOST", "127.0.0.1").strip() or "127.0.0.1"
PORT: int = _parse_int("REDFIN_MCP_PORT", 8787)
STATELESS_HTTP: bool = _parse_bool("REDFIN_MCP_STATELESS", True)
JSON_RESPONSE: bool = _parse_bool("REDFIN_MCP_JSON_RESPONSE", True)

_default_issuer = f"http://{HOST}:{PORT}"
ISSUER_URL: str = (os.environ.get("REDFIN_MCP_ISSUER_URL", _default_issuer).strip() or _default_issuer).rstrip("/")
RESOURCE_SERVER_URL: str = f"{ISSUER_URL}/mcp"

STATE_DIR: Path = Path(os.environ.get("REDFIN_MCP_STATE_DIR", str(Path.home() / ".config" / "redfin-mcp"))).expanduser()
STATE_DIR.mkdir(parents=True, exist_ok=True)
try:
    os.chmod(STATE_DIR, 0o700)
except OSError:
    pass

OAUTH_STATE_FILE: Path = Path(
    os.environ.get("REDFIN_MCP_OAUTH_STATE_FILE", str(STATE_DIR / "oauth_state.json"))
).expanduser()
STATIC_CLIENTS_FILE: Path = Path(
    os.environ.get("REDFIN_MCP_STATIC_CLIENTS_FILE", str(STATE_DIR / "static_clients.json"))
).expanduser()
STATIC_CLIENTS_ENV: str = os.environ.get("REDFIN_MCP_STATIC_CLIENTS", "").strip()
SECRET_FILE: Path = STATE_DIR / "secret.txt"


def load_or_create_auth_secret() -> tuple[str, bool]:
    """Return (auth_secret, was_generated)."""
    env_secret = os.environ.get("REDFIN_MCP_AUTH_SECRET", "").strip()
    if env_secret:
        return env_secret, False
    if SECRET_FILE.exists():
        saved = SECRET_FILE.read_text(encoding="utf-8").strip()
        if saved:
            return saved, False
    generated = secrets.token_urlsafe(24)
    SECRET_FILE.write_text(generated + "\n", encoding="utf-8")
    try:
        os.chmod(SECRET_FILE, 0o600)
    except OSError:
        pass
    return generated, True


AUTH_SECRET, AUTH_SECRET_GENERATED = load_or_create_auth_secret()

AGENT_DIR: Path = Path(__file__).resolve().parent.parent / "agent"  # tools/agent in this checkout
import sys as _sys
_sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "agent"))
from pf_env import get_pf as _get_pf
PF_ROOT: Path = Path(_get_pf()).resolve()
REPO_ROOT: Path = Path(os.environ.get("REDFIN_REPO_ROOT", str(Path.home() / "ios-redfin"))).resolve()
REDFIN_BUILD_ROOT: Path = Path(
    os.environ.get("REDFIN_BUILD_ROOT", str(Path.home() / "redfin-build"))
).expanduser().resolve()
SCRATCH_ROOT: Path = Path(
    os.environ.get("REDFIN_SCRATCH_ROOT", str(Path.home() / "redfin-scratch"))
).expanduser().resolve()
SCRATCH_ROOT.mkdir(parents=True, exist_ok=True)


def _parse_extra_roots() -> dict[str, Path]:
    extra: dict[str, Path] = {}
    raw = os.environ.get("REDFIN_MCP_EXTRA_ROOTS", "").strip()
    if not raw:
        return extra
    for item in raw.split(","):
        item = item.strip()
        if "=" not in item:
            continue
        name, raw_path = item.split("=", 1)
        name = name.strip()
        raw_path = raw_path.strip()
        if name and raw_path:
            extra[name] = Path(raw_path).expanduser().resolve()
    return extra


ROOTS: dict[str, Path] = {
    "pf": PF_ROOT,
    "repo": REPO_ROOT,
    "scratch": SCRATCH_ROOT,
    **({"redfin-build": REDFIN_BUILD_ROOT} if REDFIN_BUILD_ROOT.is_dir() else {}),
    **_parse_extra_roots(),
}

READONLY_ROOTS: frozenset[str] = frozenset({"redfin-build"})


def get_roots() -> dict[str, Path]:
    """Return configured roots plus active git worktrees from REPO_ROOT."""
    roots = dict(ROOTS)
    try:
        res = subprocess.run(
            ["git", "-C", str(REPO_ROOT), "worktree", "list", "--porcelain"],
            capture_output=True,
            text=True,
            timeout=3,
        )
        if res.returncode == 0:
            for line in res.stdout.splitlines():
                if line.startswith("worktree "):
                    wt_path = Path(line[len("worktree "):].strip()).resolve()
                    name = wt_path.name
                    if name and name not in roots and wt_path.is_dir():
                        roots[name] = wt_path
    except Exception:
        pass
    return roots


def get_root_aliases() -> dict[str, str]:
    """Lower-case branch names of worktrees ('task/tel-11' and 'tel-11') -> the worktree's root name."""
    aliases: dict[str, str] = {}
    try:
        res = subprocess.run(
            ["git", "-C", str(REPO_ROOT), "worktree", "list", "--porcelain"],
            capture_output=True,
            text=True,
            timeout=3,
        )
        if res.returncode != 0:
            return aliases
        name = ""
        for line in res.stdout.splitlines():
            if line.startswith("worktree "):
                name = Path(line[len("worktree "):].strip()).name
            elif line.startswith("branch refs/heads/") and name:
                branch = line[len("branch refs/heads/"):].strip().lower()
                aliases.setdefault(branch, name)
                aliases.setdefault(branch.rsplit("/", 1)[-1], name)
    except Exception:
        pass
    return aliases

PA_BIN: str = os.environ.get("REDFIN_PA_BIN", str(Path.home() / "bin" / "pa"))
CTX_BIN: str = os.environ.get("REDFIN_CTX_BIN", str(Path.home() / "bin" / "ctx"))
JOBS_DIR: Path = Path(os.environ.get("REDFIN_MCP_JOBS_DIR", str(PF_ROOT / "logs" / "mcp-jobs"))).resolve()
JOBS_DIR.mkdir(parents=True, exist_ok=True)

OUT_DIR: Path = Path(os.environ.get("REDFIN_MCP_OUT_DIR", str(PF_ROOT / "logs" / "mcp-out"))).resolve()
OUT_DIR.mkdir(parents=True, exist_ok=True)

AUDIT_LOG_FILE: Path = Path(
    os.environ.get("REDFIN_MCP_AUDIT_LOG", str(PF_ROOT / "logs" / "mcp-audit.jsonl"))
).expanduser().resolve()
AUDIT_LOG_FILE.parent.mkdir(parents=True, exist_ok=True)

DOCS_MAP: dict[str, Path] = {
    "pa": AGENT_DIR / "README-pa.md",
    "ctx": AGENT_DIR / "README-ctx.md",
    "common": REPO_ROOT / "tasks" / "README.md",
    "agents": REPO_ROOT / "AGENTS.md",
    "tools": REPO_ROOT / "docs" / "tools.md",
    "boot": REPO_ROOT / "docs" / "boot.md",
    "build": REPO_ROOT / "docs" / "build-and-test.md",
    "state": REPO_ROOT / "state" / "README.md",
    "status": REPO_ROOT / "docs" / "devices" / "redfin.md",
}


def get_allowed_hosts() -> list[str]:
    """Compute allowed Host headers for TransportSecuritySettings."""
    hosts: list[str] = ["127.0.0.1:*", "localhost:*", "[::1]:*"]
    parsed = urlparse(ISSUER_URL)
    if parsed.netloc:
        hosts.append(parsed.netloc)
        if ":" not in parsed.netloc:
            hosts.append(f"{parsed.netloc}:*")
    extra = os.environ.get("REDFIN_MCP_ALLOWED_HOSTS", "").strip()
    if extra:
        for item in extra.split(","):
            h = item.strip()
            if h and h not in hosts:
                hosts.append(h)
    return list(dict.fromkeys(hosts))
