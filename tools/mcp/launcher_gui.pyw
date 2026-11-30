"""Tiny persistent GUI launcher for redfin-mcp (Windows Tkinter)."""

from __future__ import annotations

import json
import os
import queue
import re
import shutil
import subprocess
import tempfile
import threading
import time
import tkinter as tk
from pathlib import Path
from tkinter import messagebox, ttk
from typing import Any
from urllib.parse import urlparse

CREATE_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
START_SH_WSL = "ios-redfin/tools/mcp/start.sh"  # relative to the WSL home (wsl --cd ~)

DEFAULT_SETTINGS_PATH = (
    Path(os.environ.get("APPDATA", str(Path.home()))) / "redfin-mcp" / "launcher_settings.json"
)

DEFAULT_SETTINGS: dict[str, Any] = {
    "mode": "direct",  # "direct" | "cf_quick" | "cf_named"
    "host": "127.0.0.1",
    "port": "8787",
    "issuer_url": "",
    "allowed_hosts": "",
    "tunnel_name": "",
    "auth_secret": "",
    "extra_roots": "",
    "stateless_http": True,
    "json_response": True,
}

_TRYCLOUDFLARE_RE = re.compile(r"https://[a-z0-9-]+\.trycloudflare\.com")
_WSL_PID_RE = re.compile(r"Started server process \[(\d+)\]")


def load_settings(path: Path = DEFAULT_SETTINGS_PATH) -> dict[str, Any]:
    data = dict(DEFAULT_SETTINGS)
    if path.exists():
        try:
            loaded = json.loads(path.read_text(encoding="utf-8"))
            if isinstance(loaded, dict):
                for key, val in loaded.items():
                    if key in data:
                        data[key] = val
        except Exception:
            pass
    return data


def save_settings(data: dict[str, Any], path: Path = DEFAULT_SETTINGS_PATH) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(data, indent=2), encoding="utf-8")
    os.replace(tmp, path)


def find_cloudflared() -> str | None:
    found = shutil.which("cloudflared")
    if found:
        return found
    for candidate in (
        r"C:\Program Files (x86)\cloudflared\cloudflared.exe",
        r"C:\Program Files\cloudflared\cloudflared.exe",
    ):
        if Path(candidate).is_file():
            return candidate
    return None


class RedfinMcpLauncher:
    def __init__(self, root: tk.Tk, settings_path: Path = DEFAULT_SETTINGS_PATH) -> None:
        self.root = root
        self.settings_path = settings_path
        self.root.title("redfin-mcp Launcher")
        self.root.minsize(640, 560)

        try:
            ttk.Style().theme_use("vista")
        except tk.TclError:
            pass

        self.log_queue: queue.Queue[tuple[str, Any]] = queue.Queue()
        self.wsl_proc: subprocess.Popen[str] | None = None
        self.tunnel_proc: subprocess.Popen[bytes] | None = None
        self.tunnel_log: Path | None = None
        self.tunnel_err_log: Path | None = None
        self.wsl_server_pid: int | None = None
        self.stop_requested = threading.Event()
        self.running = False

        saved = load_settings(self.settings_path)
        self.mode_var = tk.StringVar(value=str(saved["mode"]))
        self.host_var = tk.StringVar(value=str(saved["host"]))
        self.port_var = tk.StringVar(value=str(saved["port"]))
        self.issuer_var = tk.StringVar(value=str(saved["issuer_url"]))
        self.allowed_var = tk.StringVar(value=str(saved["allowed_hosts"]))
        self.tunnel_name_var = tk.StringVar(value=str(saved["tunnel_name"]))
        self.secret_var = tk.StringVar(value=str(saved["auth_secret"]))
        self.extra_roots_var = tk.StringVar(value=str(saved["extra_roots"]))
        self.stateless_var = tk.BooleanVar(value=bool(saved["stateless_http"]))
        self.json_resp_var = tk.BooleanVar(value=bool(saved["json_response"]))
        self.active_url_var = tk.StringVar(value="(not running)")
        self.status_var = tk.StringVar(value="Stopped")
        self.show_secret = False

        self._build_ui()
        self._on_mode_change()
        self.root.protocol("WM_DELETE_WINDOW", self._on_close)
        self.root.after(100, self._poll_queue)

    def _build_ui(self) -> None:
        outer = ttk.Frame(self.root, padding=12)
        outer.pack(fill="both", expand=True)
        outer.columnconfigure(1, weight=1)

        # Mode selector
        mode_frame = ttk.LabelFrame(outer, text="Expose Mode", padding=8)
        mode_frame.grid(row=0, column=0, columnspan=2, sticky="ew", pady=(0, 8))
        for col, (val, label) in enumerate(
            [
                ("direct", "Direct / NPM / Localhost"),
                ("cf_quick", "Cloudflare Quick Tunnel"),
                ("cf_named", "Cloudflare Named Tunnel"),
            ]
        ):
            rb = ttk.Radiobutton(
                mode_frame,
                text=label,
                value=val,
                variable=self.mode_var,
                command=self._on_mode_change,
            )
            rb.grid(row=0, column=col, padx=(0, 14), sticky="w")

        # Parameters
        cfg = ttk.LabelFrame(outer, text="Server Parameters (saved automatically)", padding=8)
        cfg.grid(row=1, column=0, columnspan=2, sticky="ew", pady=(0, 8))
        cfg.columnconfigure(1, weight=1)
        cfg.columnconfigure(3, weight=1)

        ttk.Label(cfg, text="Bind Host:").grid(row=0, column=0, sticky="w", pady=3)
        ttk.Entry(cfg, textvariable=self.host_var, width=18).grid(row=0, column=1, sticky="ew", padx=(6, 12), pady=3)
        ttk.Label(cfg, text="Port:").grid(row=0, column=2, sticky="w", pady=3)
        ttk.Entry(cfg, textvariable=self.port_var, width=10).grid(row=0, column=3, sticky="w", padx=(6, 0), pady=3)

        ttk.Label(cfg, text="Public / Issuer URL:").grid(row=1, column=0, sticky="w", pady=3)
        self.issuer_entry = ttk.Entry(cfg, textvariable=self.issuer_var)
        self.issuer_entry.grid(row=1, column=1, columnspan=3, sticky="ew", padx=(6, 0), pady=3)

        ttk.Label(cfg, text="Allowed Hosts:").grid(row=2, column=0, sticky="w", pady=3)
        self.allowed_entry = ttk.Entry(cfg, textvariable=self.allowed_var)
        self.allowed_entry.grid(row=2, column=1, columnspan=3, sticky="ew", padx=(6, 0), pady=3)

        ttk.Label(cfg, text="CF Tunnel Name:").grid(row=3, column=0, sticky="w", pady=3)
        self.tunnel_entry = ttk.Entry(cfg, textvariable=self.tunnel_name_var)
        self.tunnel_entry.grid(row=3, column=1, columnspan=3, sticky="ew", padx=(6, 0), pady=3)

        ttk.Label(cfg, text="Owner Passphrase:").grid(row=4, column=0, sticky="w", pady=3)
        secret_row = ttk.Frame(cfg)
        secret_row.grid(row=4, column=1, columnspan=3, sticky="ew", padx=(6, 0), pady=3)
        secret_row.columnconfigure(0, weight=1)
        self.secret_entry = ttk.Entry(secret_row, textvariable=self.secret_var, show="*")
        self.secret_entry.grid(row=0, column=0, sticky="ew")
        self.toggle_secret_btn = ttk.Button(secret_row, text="Show", width=7, command=self._toggle_secret)
        self.toggle_secret_btn.grid(row=0, column=1, padx=(6, 4))
        ttk.Button(secret_row, text="Copy", width=7, command=self._copy_secret).grid(row=0, column=2)

        ttk.Label(cfg, text="Extra Roots:").grid(row=5, column=0, sticky="w", pady=3)
        ttk.Entry(cfg, textvariable=self.extra_roots_var).grid(row=5, column=1, columnspan=3, sticky="ew", padx=(6, 0), pady=3)

        opts = ttk.Frame(cfg)
        opts.grid(row=6, column=1, columnspan=3, sticky="w", padx=(6, 0), pady=(4, 0))
        ttk.Checkbutton(opts, text="Stateless HTTP (recommended for Gemini web)", variable=self.stateless_var).pack(side="left", padx=(0, 14))
        ttk.Checkbutton(opts, text="JSON Response", variable=self.json_resp_var).pack(side="left")

        # Active URL + controls
        ctrl = ttk.Frame(outer)
        ctrl.grid(row=2, column=0, columnspan=2, sticky="ew", pady=(0, 8))
        ctrl.columnconfigure(1, weight=1)

        ttk.Label(ctrl, text="Active MCP URL:").grid(row=0, column=0, sticky="w")
        url_entry = ttk.Entry(ctrl, textvariable=self.active_url_var, state="readonly")
        url_entry.grid(row=0, column=1, sticky="ew", padx=6)
        ttk.Button(ctrl, text="Copy URL", command=self._copy_url).grid(row=0, column=2)

        btns = ttk.Frame(outer)
        btns.grid(row=3, column=0, columnspan=2, sticky="ew", pady=(0, 8))
        self.start_btn = ttk.Button(btns, text="Start Server", command=self.start_server)
        self.start_btn.pack(side="left", padx=(0, 6))
        self.stop_btn = ttk.Button(btns, text="Stop Server", command=self.stop_server, state="disabled")
        self.stop_btn.pack(side="left", padx=(0, 6))
        ttk.Button(btns, text="Save Settings", command=self._save_current).pack(side="left", padx=(0, 6))
        ttk.Button(btns, text="Clear Log", command=self._clear_log).pack(side="left")
        ttk.Label(btns, textvariable=self.status_var, font=("Segoe UI", 9, "bold")).pack(side="right")

        # Log output
        log_frame = ttk.LabelFrame(outer, text="Server Log", padding=6)
        log_frame.grid(row=4, column=0, columnspan=2, sticky="nsew")
        outer.rowconfigure(4, weight=1)
        log_frame.rowconfigure(0, weight=1)
        log_frame.columnconfigure(0, weight=1)

        self.log_text = tk.Text(
            log_frame,
            height=14,
            wrap="word",
            bg="#0f172a",
            fg="#e2e8f0",
            insertbackground="#e2e8f0",
            font=("Consolas", 9),
            state="disabled",
        )
        self.log_text.grid(row=0, column=0, sticky="nsew")
        sb = ttk.Scrollbar(log_frame, orient="vertical", command=self.log_text.yview)
        sb.grid(row=0, column=1, sticky="ns")
        self.log_text.configure(yscrollcommand=sb.set)

    def _on_mode_change(self) -> None:
        mode = self.mode_var.get()
        self.issuer_entry.configure(state="disabled" if mode == "cf_quick" else "normal")
        self.allowed_entry.configure(state="disabled" if mode == "cf_quick" else "normal")
        self.tunnel_entry.configure(state="normal" if mode == "cf_named" else "disabled")

    def _toggle_secret(self) -> None:
        self.show_secret = not self.show_secret
        self.secret_entry.configure(show="" if self.show_secret else "*")
        self.toggle_secret_btn.configure(text="Hide" if self.show_secret else "Show")

    def _collect_settings(self) -> dict[str, Any]:
        return {
            "mode": self.mode_var.get(),
            "host": self.host_var.get().strip() or "127.0.0.1",
            "port": self.port_var.get().strip() or "8787",
            "issuer_url": self.issuer_var.get().strip().rstrip("/"),
            "allowed_hosts": self.allowed_var.get().strip(),
            "tunnel_name": self.tunnel_name_var.get().strip(),
            "auth_secret": self.secret_var.get().strip(),
            "extra_roots": self.extra_roots_var.get().strip(),
            "stateless_http": bool(self.stateless_var.get()),
            "json_response": bool(self.json_resp_var.get()),
        }

    def _save_current(self) -> dict[str, Any]:
        cfg = self._collect_settings()
        save_settings(cfg, self.settings_path)
        self._append_log(f"[launcher] Saved settings to {self.settings_path}\n")
        return cfg

    def _copy_url(self) -> None:
        url = self.active_url_var.get().strip()
        if not url or url.startswith("("):
            return
        self.root.clipboard_clear()
        self.root.clipboard_append(url)
        self._append_log(f"[launcher] Copied MCP URL: {url}\n")

    def _copy_secret(self) -> None:
        sec = self.secret_var.get().strip()
        if not sec:
            try:
                res = subprocess.run(
                    ["wsl", "bash", "-lc", "cat ~/.config/redfin-mcp/secret.txt 2>/dev/null || true"],
                    capture_output=True,
                    text=True,
                    timeout=5,
                    creationflags=CREATE_NO_WINDOW,
                )
                sec = res.stdout.strip()
            except Exception:
                sec = ""
        if not sec:
            messagebox.showinfo("redfin-mcp", "No passphrase found yet; start the server once to generate one.")
            return
        self.root.clipboard_clear()
        self.root.clipboard_append(sec)
        self._append_log("[launcher] Copied Owner Passphrase to clipboard.\n")

    def _clear_log(self) -> None:
        self.log_text.configure(state="normal")
        self.log_text.delete("1.0", "end")
        self.log_text.configure(state="disabled")

    def _append_log(self, text: str) -> None:
        self.log_text.configure(state="normal")
        self.log_text.insert("end", text)
        line_count = int(self.log_text.index("end-1c").split(".")[0])
        if line_count > 1200:
            self.log_text.delete("1.0", f"{line_count - 1000}.0")
        self.log_text.see("end")
        self.log_text.configure(state="disabled")

    def start_server(self) -> None:
        if self.running:
            return
        cfg = self._save_current()
        try:
            port_num = int(cfg["port"])
            if not (1 <= port_num <= 65535):
                raise ValueError
        except ValueError:
            messagebox.showerror("Invalid Port", "Port must be an integer between 1 and 65535.")
            return

        if cfg["mode"] == "cf_named" and (not cfg["tunnel_name"] or not cfg["issuer_url"]):
            messagebox.showerror(
                "Missing Tunnel Settings",
                "Cloudflare Named Tunnel requires both CF Tunnel Name and Public / Issuer URL.",
            )
            return

        self.running = True
        self.stop_requested.clear()
        self.wsl_server_pid = None
        self.start_btn.configure(state="disabled")
        self.stop_btn.configure(state="normal")
        self.status_var.set("Starting...")
        self.active_url_var.set("(starting...)")

        threading.Thread(target=self._start_worker, args=(cfg,), daemon=True).start()

    def _start_worker(self, cfg: dict[str, Any]) -> None:
        try:
            mode = cfg["mode"]
            host = cfg["host"]
            port = cfg["port"]
            issuer_url = cfg["issuer_url"]
            allowed_hosts = cfg["allowed_hosts"]

            if mode in ("cf_quick", "cf_named"):
                cf_bin = find_cloudflared()
                if not cf_bin:
                    raise RuntimeError("cloudflared.exe not found in PATH or Program Files.")

                self.tunnel_err_log = Path(tempfile.mktemp(prefix="redfin-cf-err-", suffix=".log"))
                err_fh = open(self.tunnel_err_log, "wb")
                try:
                    if mode == "cf_named":
                        self.log_queue.put(("log", f"[launcher] Starting Cloudflare Named Tunnel '{cfg['tunnel_name']}'...\n"))
                        self.tunnel_proc = subprocess.Popen(
                            [cf_bin, "tunnel", "run", "--url", f"http://127.0.0.1:{port}", cfg["tunnel_name"]],
                            stdout=subprocess.DEVNULL,
                            stderr=err_fh,
                            creationflags=CREATE_NO_WINDOW,
                        )
                    else:
                        self.tunnel_log = Path(tempfile.mktemp(prefix="redfin-cf-", suffix=".log"))
                        self.log_queue.put(("log", f"[launcher] Starting Cloudflare Quick Tunnel -> http://127.0.0.1:{port} ...\n"))
                        self.tunnel_proc = subprocess.Popen(
                            [cf_bin, "tunnel", "--no-autoupdate", "--url", f"http://127.0.0.1:{port}", "--logfile", str(self.tunnel_log)],
                            stdout=subprocess.DEVNULL,
                            stderr=err_fh,
                            creationflags=CREATE_NO_WINDOW,
                        )
                        tunnel_url = None
                        for _ in range(40):
                            if self.stop_requested.is_set():
                                return
                            if self.tunnel_proc.poll() is not None:
                                txt = self.tunnel_log.read_text(encoding="utf-8", errors="replace") if self.tunnel_log.exists() else ""
                                raise RuntimeError(f"cloudflared exited early ({self.tunnel_proc.returncode}): {txt}")
                            if self.tunnel_log.exists():
                                txt = self.tunnel_log.read_text(encoding="utf-8", errors="replace")
                                m = _TRYCLOUDFLARE_RE.search(txt)
                                if m:
                                    tunnel_url = m.group(0)
                                    break
                            time.sleep(0.5)
                        if not tunnel_url:
                            raise RuntimeError("Timed out waiting for trycloudflare.com URL.")
                        issuer_url = tunnel_url
                        allowed_hosts = urlparse(tunnel_url).netloc
                finally:
                    err_fh.close()

            if not issuer_url:
                issuer_url = f"http://{host}:{port}"
            if not allowed_hosts and issuer_url:
                netloc = urlparse(issuer_url).netloc
                if netloc:
                    allowed_hosts = netloc

            self.log_queue.put(("url", f"{issuer_url.rstrip('/')}/mcp"))

            env = os.environ.copy()
            env_map = {
                "REDFIN_MCP_HOST": host,
                "REDFIN_MCP_PORT": port,
                "REDFIN_MCP_ISSUER_URL": issuer_url,
                "REDFIN_MCP_ALLOWED_HOSTS": allowed_hosts,
                "REDFIN_MCP_STATELESS": "1" if cfg["stateless_http"] else "0",
                "REDFIN_MCP_JSON_RESPONSE": "1" if cfg["json_response"] else "0",
            }
            if cfg["auth_secret"]:
                env_map["REDFIN_MCP_AUTH_SECRET"] = cfg["auth_secret"]
            if cfg["extra_roots"]:
                env_map["REDFIN_MCP_EXTRA_ROOTS"] = cfg["extra_roots"]

            existing_wsl = [x for x in env.get("WSLENV", "").split(":") if x]
            for k, v in env_map.items():
                env[k] = v
                if k not in existing_wsl:
                    existing_wsl.append(k)
            env["WSLENV"] = ":".join(existing_wsl)

            self.wsl_proc = subprocess.Popen(
                ["wsl", "--cd", "~", "bash", START_SH_WSL],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                encoding="utf-8",
                errors="replace",
                creationflags=CREATE_NO_WINDOW,
            )
            self.log_queue.put(("status", "Running"))

            assert self.wsl_proc.stdout is not None
            for line in self.wsl_proc.stdout:
                m = _WSL_PID_RE.search(line)
                if m:
                    self.wsl_server_pid = int(m.group(1))
                self.log_queue.put(("log", line))
                if self.stop_requested.is_set():
                    break

            rc = self.wsl_proc.wait()
            if not self.stop_requested.is_set():
                self.log_queue.put(("log", f"[launcher] Server exited with code {rc}\n"))
        except Exception as exc:
            self.log_queue.put(("log", f"[launcher] ERROR: {exc}\n"))
        finally:
            self._cleanup_processes()
            self.log_queue.put(("stopped", None))

    def _cleanup_processes(self) -> None:
        if self.wsl_server_pid:
            try:
                subprocess.run(
                    ["wsl", "kill", "-TERM", str(self.wsl_server_pid)],
                    capture_output=True,
                    timeout=3,
                    creationflags=CREATE_NO_WINDOW,
                )
            except Exception:
                pass
            self.wsl_server_pid = None

        if self.wsl_proc and self.wsl_proc.poll() is None:
            try:
                self.wsl_proc.terminate()
                self.wsl_proc.wait(timeout=3)
            except Exception:
                try:
                    self.wsl_proc.kill()
                except Exception:
                    pass
        self.wsl_proc = None

        if self.tunnel_proc and self.tunnel_proc.poll() is None:
            try:
                self.tunnel_proc.terminate()
                self.tunnel_proc.wait(timeout=3)
            except Exception:
                try:
                    self.tunnel_proc.kill()
                except Exception:
                    pass
        self.tunnel_proc = None

        for tmp in (self.tunnel_log, self.tunnel_err_log):
            if tmp and tmp.exists():
                try:
                    tmp.unlink()
                except Exception:
                    pass
        self.tunnel_log = None
        self.tunnel_err_log = None

    def stop_server(self) -> None:
        if not self.running:
            return
        self.stop_requested.set()
        self.status_var.set("Stopping...")
        self.stop_btn.configure(state="disabled")
        self._append_log("[launcher] Stopping server...\n")
        threading.Thread(target=self._cleanup_processes, daemon=True).start()

    def _poll_queue(self) -> None:
        try:
            while True:
                kind, payload = self.log_queue.get_nowait()
                if kind == "log":
                    self._append_log(str(payload))
                elif kind == "url":
                    self.active_url_var.set(str(payload))
                elif kind == "status":
                    self.status_var.set(str(payload))
                elif kind == "stopped":
                    self.running = False
                    self.status_var.set("Stopped")
                    self.active_url_var.set("(not running)")
                    self.start_btn.configure(state="normal")
                    self.stop_btn.configure(state="disabled")
        except queue.Empty:
            pass
        self.root.after(100, self._poll_queue)

    def _on_close(self) -> None:
        if self.running:
            self.stop_requested.set()
            self._cleanup_processes()
        self.root.destroy()


def main() -> None:
    root = tk.Tk()
    RedfinMcpLauncher(root)
    root.mainloop()


if __name__ == "__main__":
    main()
