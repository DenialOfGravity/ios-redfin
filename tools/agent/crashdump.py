#!/usr/bin/env python3
"""crashdump.py: save, list, and inspect crash dumps when the phone drops to fastboot.

Integrated into `pa` (`pa crashdump ...` / `pa crash ...`) and called automatically by
`phone-agent.sh` when `auto_usb()` detects an unexpected drop from iOS into fastboot.

Usage:
  crashdump.py save [LABEL] [--twrp] [--stay-twrp] [--auto]
  crashdump.py list [N]
  crashdump.py show [NAME|latest]
"""
import argparse
import datetime
import glob
import json
import os
import re
import shutil
import signal
import struct
import subprocess
import sys
import time

import os as _os, sys as _sys; _sys.path.insert(0, _os.path.dirname(_os.path.realpath(__file__)))
from pf_env import get_pf
P = get_pf()
LOGS = os.path.join(P, 'logs')
CRASH_DIR = os.path.join(LOGS, 'crashes')
TWRP_IMG = os.path.join(P, 'twrp-3.7.0_11-0-redfin.img')

UPTIME_RE = re.compile(r'\[ *(\d+)\.(\d{3})\]')
CRASH_RE = re.compile(
    r'panic\(|SWEET STALL|WDT BARK|WDT |CRASH|watchdog|GPU hang|BUG|Synchronous|SError|Backtrace|PC is at|reset into|SWEET CMD: panic',
    re.IGNORECASE,
)


def which_tool(*names):
    for n in names:
        p = shutil.which(n)
        if p:
            return p
    return None


FB = which_tool('fastboot.exe', 'fastboot')
ADB = which_tool('adb.exe', 'adb')


def winpath(tool, path):
    if tool and tool.endswith('.exe'):
        try:
            r = subprocess.run(['wslpath', '-w', path], capture_output=True, text=True, timeout=5)
            if r.returncode == 0 and r.stdout.strip():
                return r.stdout.strip()
        except Exception:
            pass
    return path


def run_cmd(cmd, timeout=15):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, errors='replace')
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return 124, '', f'timeout after {timeout}s'
    except Exception as e:
        return 1, '', str(e)


def fastboot_present():
    if not FB:
        return False
    rc, out, _ = run_cmd([FB, 'devices'], timeout=8)
    return rc == 0 and 'fastboot' in out


def adb_present():
    if not ADB:
        return False
    rc, out, _ = run_cmd([ADB, 'devices'], timeout=8)
    if rc != 0:
        return False
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2 and parts[1] in ('recovery', 'device'):
            return parts[1]
    return False


def phone_ping():
    rc, _, _ = run_cmd(['ping', '-c', '1', '-W', '1', '192.168.7.2'], timeout=4)
    return rc == 0


def flush_netlog_rx():
    """Ask running netlog-rx.py to flush any buffered partial line immediately.
    Only signals a PID recorded in .netlog-state.json (written by the SIGUSR1-aware version).
    """
    state_file = os.path.join(LOGS, '.netlog-state.json')
    if not os.path.isfile(state_file):
        return False
    try:
        st = json.load(open(state_file))
        pid = int(st.get('pid') or 0)
    except Exception:
        return False
    if pid > 0:
        try:
            os.kill(pid, signal.SIGUSR1)
            time.sleep(0.15)
            return True
        except OSError:
            pass
    return False


def newest_file(pattern, min_size=1):
    files = glob.glob(pattern)
    files = [f for f in files if os.path.isfile(f) and os.path.getsize(f) >= min_size]
    if not files:
        return None
    files.sort(key=lambda f: os.path.getmtime(f), reverse=True)
    return files[0]


def copy_bounded(src, dst, max_bytes=None):
    """Copy src to dst. If max_bytes is set and file is larger, copy the tail max_bytes."""
    sz = os.path.getsize(src)
    if max_bytes is None or sz <= max_bytes:
        shutil.copy2(src, dst)
        return sz, False
    with open(src, 'rb') as fi, open(dst, 'wb') as fo:
        fi.seek(sz - max_bytes)
        # Advance to next newline so the tail starts on a clean line boundary
        fi.readline()
        shutil.copyfileobj(fi, fo, 1 << 20)
    return os.path.getsize(dst), True


def copy_tail_lines(src, dst, nlines):
    try:
        with open(src, 'rb') as fi:
            fi.seek(0, os.SEEK_END)
            sz = fi.tell()
            chunk = min(sz, nlines * 1024)
            fi.seek(sz - chunk)
            data = fi.read()
        lines = data.splitlines(keepends=True)[-nlines:]
        with open(dst, 'wb') as fo:
            fo.writelines(lines)
        return len(lines)
    except OSError:
        return 0


def parse_last_uptime(path):
    """Scan the tail of a log file and return (last_uptime_float, last_line_str, line_count_approx)."""
    if not path or not os.path.isfile(path):
        return None, None
    try:
        sz = os.path.getsize(path)
        with open(path, 'rb') as f:
            if sz > 256 * 1024:
                f.seek(sz - 256 * 1024)
            data = f.read().decode('utf-8', 'replace')
        lines = [l for l in data.splitlines() if l.strip()]
        if not lines:
            return None, None
        last_up = None
        last_line = lines[-1]
        for l in reversed(lines):
            m = UPTIME_RE.search(l)
            if m:
                last_up = int(m.group(1)) + int(m.group(2)) / 1000.0
                last_line = l
                break
        return last_up, last_line
    except OSError:
        return None, None


def decode_sweetlog(bin_path, txt_path):
    """Decode UFS persistent console log (patch 0047, SWEETLOG header + 4 MiB ring)."""
    data = open(bin_path, 'rb').read()
    idx = data.find(b'SWEETLOG')
    if idx < 0 or idx + 32 > len(data):
        return None, 'no SWEETLOG header found'
    magic, version, size, total, seq = struct.unpack_from('<8sIIQQ', data, idx)
    ring_off = idx + 4096
    if ring_off + size > len(data):
        return None, f'truncated ring (have {len(data) - ring_off}, need {size})'
    ring = data[ring_off:ring_off + size]
    if total <= size:
        text = ring[:total]
    else:
        start = total % size
        text = ring[start:] + ring[:start]
    out = text.decode('utf-8', 'replace').replace('\r', '').replace('\x00', '')
    with open(txt_path, 'w') as f:
        f.write(out)
    info = {
        'version': version,
        'ring_size': size,
        'total_bytes': total,
        'flush_seq': seq,
        'wrapped': total > size,
        'header_offset': idx,
    }
    return info, None


def capture_fastboot_vars(dst_dir):
    if not fastboot_present():
        return None
    rc, out, err = run_cmd([FB, 'getvar', 'all'], timeout=12)
    # fastboot getvar writes variables to stderr
    combined = (out + '\n' + err).replace('\r', '').strip()
    out_path = os.path.join(dst_dir, 'fastboot-vars.txt')
    with open(out_path, 'w') as f:
        f.write(combined + '\n')
    interesting = {}
    for line in combined.splitlines():
        line = line.strip()
        if line.startswith('(bootloader)'):
            line = line[len('(bootloader)'):].strip()
        if ':' in line:
            k, v = line.split(':', 1)
            k = k.strip()
            v = v.strip()
            if k in (
                'product', 'current-slot', 'battery-voltage', 'battery-soc-ok',
                'off-mode-charge', 'unlocked', 'reboot-reason', 'reason', 'boot-reason',
                'hw-revision', 'serialno', 'version-bootloader',
            ):
                interesting[k] = v
    return interesting


def capture_twrp_logs(dst_dir, stay_twrp=False):
    """Boot TWRP from fastboot (RAM-only, read-only), pull UFS sweetlog + pstore, return to fastboot."""
    result = {'attempted': True, 'ok': False, 'notes': []}
    if not ADB:
        result['notes'].append('adb not found')
        return result
    booted_twrp = False
    adb_st = adb_present()
    if not adb_st:
        if not fastboot_present():
            result['notes'].append('phone neither in fastboot nor in TWRP adb')
            return result
        if not os.path.isfile(TWRP_IMG):
            result['notes'].append(f'missing {TWRP_IMG}')
            return result
        print('crashdump: booting TWRP (RAM-only) to rescue UFS sweetlog...', flush=True)
        rc, out, err = run_cmd([FB, 'boot', winpath(FB, TWRP_IMG)], timeout=60)
        if rc != 0:
            result['notes'].append(f'fastboot boot twrp failed (rc {rc}): {(err or out).strip()[:160]}')
            return result
        booted_twrp = True
        deadline = time.time() + 50
        while time.time() < deadline:
            adb_st = adb_present()
            if adb_st:
                break
            time.sleep(2)
        if not adb_st:
            result['notes'].append('TWRP adb did not appear within 50 s')
            return result

    # Give TWRP a moment to finish settling device nodes
    time.sleep(1.5)

    # Pull last 1025 blocks (4 MiB + 4 KiB) of userdata = SWEETLOG header + 4 MiB ring
    rc1, dev, _ = run_cmd([ADB, '-d', 'shell', 'readlink -f /dev/block/by-name/userdata'], timeout=15)
    dev = dev.strip().replace('\r', '')
    rc2, bstr, _ = run_cmd([ADB, '-d', 'shell', f'blockdev --getsize64 {dev}'], timeout=15)
    bstr = bstr.strip().replace('\r', '')
    if rc1 == 0 and rc2 == 0 and dev and bstr.isdigit():
        nbytes = int(bstr)
        blocks = 1025
        skip = nbytes // 4096 - blocks
        bin_path = os.path.join(dst_dir, 'sweetlog.bin')
        txt_path = os.path.join(dst_dir, 'sweetlog.txt')
        try:
            with open(bin_path, 'wb') as outf:
                p = subprocess.run(
                    [ADB, '-d', 'exec-out', f'dd if={dev} bs=4096 skip={skip} count={blocks} 2>/dev/null'],
                    stdout=outf, stderr=subprocess.PIPE, timeout=90,
                )
            sz = os.path.getsize(bin_path)
            if p.returncode == 0 and sz >= 4096:
                info, err = decode_sweetlog(bin_path, txt_path)
                if info:
                    result['sweetlog'] = info
                    result['ok'] = True
                    result['notes'].append(
                        f"sweetlog decoded: {info['total_bytes']} bytes, flush #{info['flush_seq']}"
                    )
                else:
                    result['notes'].append(f'sweetlog decode failed: {err}')
            else:
                result['notes'].append(f'dd failed (rc {p.returncode}, {sz} bytes)')
        except Exception as e:
            result['notes'].append(f'sweetlog pull error: {e}')
    else:
        result['notes'].append(f'userdata query failed (dev={dev!r} bytes={bstr!r})')

    # Also check /sys/fs/pstore and /proc/last_kmsg (read-only)
    rc, plist, _ = run_cmd([ADB, '-d', 'shell', 'ls -1 /sys/fs/pstore 2>/dev/null'], timeout=10)
    pfiles = [x.strip() for x in plist.replace('\r', '').splitlines() if x.strip()]
    if pfiles:
        pdir = os.path.join(dst_dir, 'pstore')
        os.makedirs(pdir, exist_ok=True)
        saved_p = []
        for pf in pfiles:
            if '/' in pf or '..' in pf:
                continue
            dst_p = os.path.join(pdir, pf)
            try:
                with open(dst_p, 'wb') as outf:
                    subprocess.run([ADB, '-d', 'exec-out', f'cat /sys/fs/pstore/{pf}'],
                                   stdout=outf, stderr=subprocess.DEVNULL, timeout=20)
                if os.path.getsize(dst_p) > 0:
                    saved_p.append(pf)
                else:
                    os.remove(dst_p)
            except Exception:
                pass
        if saved_p:
            result['pstore'] = saved_p
            result['notes'].append(f'pstore saved: {", ".join(saved_p)}')

    if booted_twrp and not stay_twrp:
        print('crashdump: returning phone to fastboot...', flush=True)
        run_cmd([ADB, '-d', 'reboot', 'bootloader'], timeout=15)
        deadline = time.time() + 30
        while time.time() < deadline:
            if fastboot_present():
                result['notes'].append('returned to fastboot')
                break
            time.sleep(2)
    return result


def booted_image():
    """The image really running: state/booted.json via tools/agent/phonelog.py (agent/last-boot.txt is retired)."""
    import sys
    sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
    import phonelog
    return phonelog.running_image() or ''


def read_boot_info(dst_dir):
    info = {}
    lb = booted_image()
    if lb:
        info['last_boot'] = lb
        readme = os.path.join(P, lb, 'README.txt')
        if os.path.isfile(readme):
            shutil.copy2(readme, os.path.join(dst_dir, 'boot-readme.txt'))
            txt = open(readme, errors='replace').read()
            for key, pat in (
                ('kernel', r'^kernel\s+(\S+)'),
                ('klog_pa', r'^KLOG_PA\s+.*?(0x[0-9a-fA-F]+)'),
                ('commit', r'^build\s+source\s+(\S+)'),
                ('ref', r'^\s+ref\s+(\S+)'),
            ):
                m = re.search(pat, txt, re.M)
                if m:
                    info[key] = m.group(1)
        cmdline = os.path.join(P, lb, f'{lb}.cmdline')
        if os.path.isfile(cmdline):
            shutil.copy2(cmdline, os.path.join(dst_dir, 'boot.cmdline'))
    tmp_ov = os.path.join(P, 'state', 'temp-overrides.json')
    if os.path.isfile(tmp_ov):
        try:
            ov = json.load(open(tmp_ov))
            info['temp_overrides'] = ov
            shutil.copy2(tmp_ov, os.path.join(dst_dir, 'temp-overrides.json'))
        except Exception:
            pass
    return info


def build_summary(dst_dir, meta):
    sources = []
    for label, fname in (
        ('netlog', 'netlog.txt'),
        ('mon-klog', 'mon-klog.txt'),
        ('sweetlog', 'sweetlog.txt'),
        ('live-tail', 'live-tail.txt'),
    ):
        fpath = os.path.join(dst_dir, fname)
        if os.path.isfile(fpath) and os.path.getsize(fpath) > 0:
            up, last_line = parse_last_uptime(fpath)
            sources.append({
                'name': label,
                'file': fname,
                'bytes': os.path.getsize(fpath),
                'last_up': up,
                'last_line': last_line,
            })

    meta['sources'] = sources

    # Pick the freshest source by highest kernel uptime (preferring netlog/sweetlog on ties)
    prio = {'sweetlog': 3, 'netlog': 2, 'mon-klog': 1, 'live-tail': 0}
    with_up = [s for s in sources if s['last_up'] is not None]
    freshest = None
    if with_up:
        with_up.sort(key=lambda s: (s['last_up'], prio.get(s['name'], 0)), reverse=True)
        freshest = with_up[0]
    elif sources:
        freshest = sources[0]

    meta['freshest'] = freshest['name'] if freshest else None
    meta['last_uptime_s'] = freshest['last_up'] if freshest else None

    # Scan freshest log (last 600 lines) for crash/stall/panic indicators + last 60 lines
    highlights = []
    tail_lines = []
    if freshest:
        fpath = os.path.join(dst_dir, freshest['file'])
        try:
            sz = os.path.getsize(fpath)
            with open(fpath, 'rb') as f:
                if sz > 512 * 1024:
                    f.seek(sz - 512 * 1024)
                text = f.read().decode('utf-8', 'replace')
            all_lines = text.splitlines()
            tail_lines = all_lines[-60:]
            for l in all_lines[-600:]:
                if CRASH_RE.search(l):
                    highlights.append(l[:220])
        except OSError:
            pass
    meta['highlight_count'] = len(highlights)

    lines = []
    lines.append(f"=== CRASH DUMP: {os.path.basename(dst_dir)} ===")
    lines.append(f"saved_at:   {meta['saved_at']}  (trigger: {meta['trigger']}, state: {meta['phone_state']})")
    bi = meta.get('boot') or {}
    lines.append(f"boot:       {bi.get('last_boot', '?')} | kernel {bi.get('kernel', '?')} | ref {bi.get('ref', '?')} {bi.get('commit', '')[:10]}")
    if bi.get('temp_overrides'):
        lines.append(f"overrides:  {', '.join(bi['temp_overrides'].keys())}")
    fbv = meta.get('fastboot_vars') or {}
    if fbv:
        lines.append('fastboot:   ' + ', '.join(f'{k}={v}' for k, v in sorted(fbv.items())))
    mon = meta.get('mon_now') or {}
    if mon:
        lines.append(
            f"last_mon:   uptime={mon.get('uptime_s')}s temp_max={mon.get('temp_max')}C "
            f"thermal={mon.get('thermal')} cpu={mon.get('cpu_avg')}% mem_free={mon.get('mem_free_mb')}MB "
            f"batt={mon.get('battery')} stale={mon.get('stale')}"
        )
    twrp = meta.get('twrp')
    if twrp:
        lines.append(f"twrp:       ok={twrp.get('ok')} | {'; '.join(twrp.get('notes') or [])}")

    lines.append('')
    lines.append('--- log sources (newest kernel uptime) ---')
    best_up = freshest['last_up'] if freshest else None
    for s in sources:
        up_s = f"{s['last_up']:.3f}s" if s['last_up'] is not None else 'n/a'
        delta = ''
        if best_up is not None and s['last_up'] is not None and s is not freshest:
            delta = f" (behind by {best_up - s['last_up']:.3f}s)"
        mark = ' *FRESHEST*' if s is freshest else ''
        lines.append(f"  {s['name']:10s} {s['bytes']:10d} B  last_up={up_s}{delta}{mark}")

    if highlights:
        lines.append('')
        lines.append(f"--- crash/stall/panic highlights ({len(highlights)}, showing last 25) ---")
        for h in highlights[-25:]:
            lines.append('  ' + h)
    else:
        lines.append('')
        lines.append('--- crash/stall/panic highlights: none in last 600 lines ---')

    if tail_lines:
        lines.append('')
        lines.append(f"--- last {min(len(tail_lines), 40)} lines of {freshest['name']} ({freshest['file']}) ---")
        for l in tail_lines[-40:]:
            lines.append(l[:240])

    summary_text = '\n'.join(lines) + '\n'
    with open(os.path.join(dst_dir, 'summary.txt'), 'w') as f:
        f.write(summary_text)
    return summary_text


def cmd_save(args):
    os.makedirs(CRASH_DIR, exist_ok=True)
    label = re.sub(r'[^A-Za-z0-9._-]+', '-', args.label or ('auto-fastboot' if args.auto else 'crash')).strip('-') or 'crash'
    stamp = datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
    dst_dir = os.path.join(CRASH_DIR, f'{label}-{stamp}')
    os.makedirs(dst_dir, exist_ok=True)

    # Flush netlog-rx.py first so any buffered partial line hits disk before we copy
    flushed = flush_netlog_rx()

    # Determine phone state
    fb_up = fastboot_present()
    adb_st = adb_present()
    ios_up = phone_ping()
    if fb_up:
        phone_state = 'fastboot'
    elif adb_st:
        phone_state = f'adb({adb_st})'
    elif ios_up:
        phone_state = 'ios'
    else:
        phone_state = 'offline'

    meta = {
        'name': os.path.basename(dst_dir),
        'saved_at': datetime.datetime.now().isoformat(' ', 'seconds'),
        'trigger': 'auto-fastboot' if args.auto else 'manual',
        'phone_state': phone_state,
        'netlog_flushed': flushed,
    }

    # 1. Boot & state metadata
    meta['boot'] = read_boot_info(dst_dir)

    # 2. Fastboot variables (read-only)
    if fb_up:
        meta['fastboot_vars'] = capture_fastboot_vars(dst_dir)

    # 3. Host-side logs
    # 3a. Kernel NETLOG (UDP 6666)
    nl = newest_file(os.path.join(LOGS, 'netlog-2*.txt'))
    if nl:
        copy_bounded(nl, os.path.join(dst_dir, 'netlog.txt'), max_bytes=16 << 20)
        meta['netlog_src'] = os.path.relpath(nl, P)
    nl_stall = os.path.join(LOGS, 'netlog-stall.txt')
    if os.path.isfile(nl_stall) and os.path.getsize(nl_stall) > 0:
        copy_bounded(nl_stall, os.path.join(dst_dir, 'netlog-stall.txt'), max_bytes=256 << 10)

    # 3b. sweetmon klog, now.json, metrics, collector.log
    mk = newest_file(os.path.join(LOGS, 'mon', 'klog-*.txt'))
    if mk:
        copy_bounded(mk, os.path.join(dst_dir, 'mon-klog.txt'), max_bytes=16 << 20)
        meta['mon_klog_src'] = os.path.relpath(mk, P)

    now_path = os.path.join(LOGS, 'mon', 'now.json')
    if os.path.isfile(now_path):
        shutil.copy2(now_path, os.path.join(dst_dir, 'mon-now.json'))
        try:
            now = json.load(open(now_path))
            meta['mon_now'] = {
                'stale': now.get('stale'),
                'uptime_s': (now.get('phone') or {}).get('uptime_s'),
                'temp_max': (now.get('temp') or {}).get('max'),
                'thermal': (now.get('thermal') or {}).get('level'),
                'cpu_avg': (now.get('cpu') or {}).get('avg'),
                'mem_free_mb': (now.get('mem') or {}).get('free_mb'),
                'battery': now.get('battery'),
                'crashes': now.get('crashes'),
            }
        except Exception:
            pass

    met = newest_file(os.path.join(LOGS, 'mon', 'metrics-*.jsonl'))
    if met:
        copy_tail_lines(met, os.path.join(dst_dir, 'mon-metrics.jsonl'), 600)

    clog = os.path.join(LOGS, 'mon', 'collector.log')
    if os.path.isfile(clog):
        copy_tail_lines(clog, os.path.join(dst_dir, 'collector-tail.txt'), 150)

    # 3c. Live UDP 5140 log tail
    lv = newest_file(os.path.join(LOGS, 'live-*.txt'))
    if lv:
        copy_bounded(lv, os.path.join(dst_dir, 'live-tail.txt'), max_bytes=512 << 10)

    # 4. Optional TWRP UFS sweetlog + pstore rescue
    if args.twrp:
        meta['twrp'] = capture_twrp_logs(dst_dir, stay_twrp=args.stay_twrp)

    # 5. Summary + meta.json
    summary = build_summary(dst_dir, meta)
    with open(os.path.join(dst_dir, 'meta.json'), 'w') as f:
        json.dump(meta, f, indent=2)

    # Concise stdout report
    rel = os.path.relpath(dst_dir, P)
    print(f"crashdump saved -> {rel}/")
    for line in summary.splitlines():
        if line.startswith(('saved_at:', 'boot:', 'fastboot:', 'last_mon:', 'twrp:', '  netlog', '  mon-klog', '  sweetlog', '  live-tail', '--- crash/stall')):
            print(line)
    # Print up to last 12 lines of the freshest log
    idx = summary.find('--- last ')
    if idx >= 0:
        tail_block = summary[idx:].splitlines()
        print(tail_block[0])
        for l in tail_block[-12:]:
            print('  ' + l[:200])
    if phone_state == 'fastboot' and not args.twrp:
        print('tip: phone is in fastboot; run `pa crashdump --twrp` before booting iOS to also rescue UFS sweetlog + pstore')


def cmd_list(args):
    if not os.path.isdir(CRASH_DIR):
        print('no crash dumps in logs/crashes/')
        return
    dirs = sorted(
        [d for d in os.listdir(CRASH_DIR) if os.path.isdir(os.path.join(CRASH_DIR, d))],
        reverse=True,
    )
    if not dirs:
        print('no crash dumps in logs/crashes/')
        return
    for d in dirs[:args.n]:
        mp = os.path.join(CRASH_DIR, d, 'meta.json')
        if os.path.isfile(mp):
            try:
                m = json.load(open(mp))
                boot = (m.get('boot') or {}).get('last_boot', '?')
                up = m.get('last_uptime_s')
                up_s = f'{up:.1f}s' if up is not None else '?'
                fr = m.get('freshest') or '?'
                hi = m.get('highlight_count', 0)
                tw = ' +sweetlog' if (m.get('twrp') or {}).get('ok') else ''
                print(f"  {d:32s} boot={boot:8s} state={m.get('phone_state','?'):8s} up={up_s:8s} freshest={fr}{tw} hits={hi}")
                continue
            except Exception:
                pass
        print(f"  {d}")


def cmd_show(args):
    if not os.path.isdir(CRASH_DIR):
        sys.exit('no crash dumps in logs/crashes/')
    target = args.name
    if not target or target == 'latest':
        dirs = sorted(
            [d for d in os.listdir(CRASH_DIR) if os.path.isdir(os.path.join(CRASH_DIR, d))],
            reverse=True,
        )
        if not dirs:
            sys.exit('no crash dumps in logs/crashes/')
        target = dirs[0]
    p = os.path.join(CRASH_DIR, target, 'summary.txt')
    if not os.path.isfile(p):
        sys.exit(f'no summary.txt for {target}')
    sys.stdout.write(open(p).read())


def main():
    ap = argparse.ArgumentParser(prog='crashdump.py')
    sub = ap.add_subparsers(dest='cmd')

    p_save = sub.add_parser('save')
    p_save.add_argument('label', nargs='?', default='')
    p_save.add_argument('--twrp', action='store_true')
    p_save.add_argument('--stay-twrp', action='store_true')
    p_save.add_argument('--auto', action='store_true')

    p_list = sub.add_parser('list')
    p_list.add_argument('n', nargs='?', type=int, default=15)

    p_show = sub.add_parser('show')
    p_show.add_argument('name', nargs='?', default='latest')

    args = ap.parse_args()
    if args.cmd == 'list':
        cmd_list(args)
    elif args.cmd == 'show':
        cmd_show(args)
    elif args.cmd == 'save':
        cmd_save(args)
    else:
        ap.print_help()
        sys.exit(2)


if __name__ == '__main__':
    main()
