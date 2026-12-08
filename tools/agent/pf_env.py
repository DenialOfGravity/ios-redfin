#!/usr/bin/env python3
"""Load local workspace settings (PF, WIFI_HOST) from env or ~/.config/ios-redfin/env."""
import os

_ENV_FILE = os.path.expanduser("~/.config/ios-redfin/env")
_CACHE = None


def _load_file():
    global _CACHE
    if _CACHE is not None:
        return _CACHE
    _CACHE = {}
    if os.path.isfile(_ENV_FILE):
        try:
            with open(_ENV_FILE, encoding="utf-8", errors="ignore") as f:
                for line in f:
                    line = line.strip()
                    if not line or line.startswith("#") or "=" not in line:
                        continue
                    k, v = line.split("=", 1)
                    _CACHE[k.strip()] = v.strip().strip('"').strip("'")
        except OSError:
            pass
    return _CACHE


def get_env(key: str, default: str = "") -> str:
    val = os.environ.get(key)
    if val:
        return val
    return _load_file().get(key, default)


def get_pf(default: str = "") -> str:
    for k in ("PF", "P", "REDFIN_PF_ROOT"):
        v = get_env(k)
        if v:
            return v
    return default or os.path.expanduser("~/ios-redfin-data")


def get_wifi_host(default: str = "") -> str:
    return get_env("WIFI_HOST", default)
