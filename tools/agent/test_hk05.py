#!/usr/bin/env python3
"""Host unit & integration test suite for HK-05 (Phases 1-3):
  - Phase 1: palock.py lock hierarchy, concurrent shared vs serialized screen, SIGKILL barrier recovery,
             scoped TTL leases, concurrent `pa start`/`pa end`, verified-only klog.py, fast phonelog observe.
  - Phase 2: state.py composable overlays (disjoint file + KV flag + boot sysctl composition, conflict exit 75,
             single-task drop rollback, suspend/resume for --isolated, ctx.py train & overlay ref resolution).
  - Phase 3: subsystems.toml fail-closed classifier, train.py multi-branch merge packer & deferred conflicts,
             refs/trains/* publishing, bounded auto-bisect (suspect ordering + SYS-02 spontaneous-reset retry),
             testrunner.py monotonic klog slicing, Metal fallback trip diffing, and co-resident recheck output.

Runs 100% in /tmp sandboxes; never touches $PF, /tmp/pa-locks, or the phone.
"""
from __future__ import annotations

from pathlib import Path
import hashlib
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.realpath(__file__))
PY = sys.executable


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


class SandboxMixin:
    def make_sandbox(self):
        self.tmp = tempfile.mkdtemp(prefix='hk05-test-')
        self.pf = os.path.join(self.tmp, 'pf')
        self.ldir = os.path.join(self.tmp, 'locks')
        self.phone_root = os.path.join(self.tmp, 'phone')
        self.repo = os.path.join(self.tmp, 'repo')
        self.work = os.path.join(self.tmp, 'work')
        os.makedirs(os.path.join(self.pf, 'logs'), exist_ok=True)
        os.makedirs(os.path.join(self.pf, 'state'), exist_ok=True)
        os.makedirs(self.ldir, exist_ok=True)
        os.makedirs(self.phone_root, exist_ok=True)
        os.makedirs(self.work, exist_ok=True)
        self.env = {
            **os.environ,
            'PF': self.pf,
            'P': self.pf,
            'PA_LOCK_DIR': self.ldir,
            'PA_BRIDGE_LEGACY_LOCKS': '0',
            'STATE_MOCK_ROOT': self.phone_root,
            'REPO': self.repo,
            'CTX_REPO': self.repo,
            'BR': os.path.join(self.tmp, 'br'),
            'PHONE_AGENT_INSIDE': '1',
        }

    def cleanup_sandbox(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def run_tool(self, script: str, *args: str, env_extra: dict | None = None, timeout: float = 20.0):
        env = {**self.env, **(env_extra or {})}
        return subprocess.run(
            [PY, '-I', os.path.join(HERE, script), *args],
            env=env,
            capture_output=True,
            text=True,
            timeout=timeout,
        )


class Phase1LocksAndPhonelogTests(unittest.TestCase, SandboxMixin):
    def setUp(self):
        self.make_sandbox()

    def tearDown(self):
        self.cleanup_sandbox()

    def test_shared_runs_in_parallel_while_screen_serializes(self):
        # Two shared commands sleeping 0.6s each should finish together in < 1.05s
        t0 = time.monotonic()
        p1 = subprocess.Popen([PY, '-I', os.path.join(HERE, 'palock.py'), 'exec', '--class', 'shared', '--', 'sleep', '0.6'], env=self.env)
        p2 = subprocess.Popen([PY, '-I', os.path.join(HERE, 'palock.py'), 'exec', '--class', 'shared', '--', 'sleep', '0.6'], env=self.env)
        self.assertEqual(p1.wait(timeout=5), 0)
        self.assertEqual(p2.wait(timeout=5), 0)
        self.assertLess(time.monotonic() - t0, 1.15)

        # Two screen commands sleeping 0.45s each must serialize (>= 0.85s)
        t1 = time.monotonic()
        s1 = subprocess.Popen([PY, '-I', os.path.join(HERE, 'palock.py'), 'exec', '--class', 'screen', '--', 'sleep', '0.45'], env=self.env)
        s2 = subprocess.Popen([PY, '-I', os.path.join(HERE, 'palock.py'), 'exec', '--class', 'screen', '--', 'sleep', '0.45'], env=self.env)
        self.assertEqual(s1.wait(timeout=5), 0)
        self.assertEqual(s2.wait(timeout=5), 0)
        self.assertGreaterEqual(time.monotonic() - t1, 0.85)

    def test_sigkill_on_waiting_reboot_clears_want_train_barrier(self):
        # Hold shared train lock for 3s so a reboot waiter blocks holding want-train.lock(EX)
        holder = subprocess.Popen(
            [PY, '-I', os.path.join(HERE, 'palock.py'), 'exec', '--class', 'shared', '--', 'sleep', '3'],
            env=self.env,
        )
        time.sleep(0.2)
        waiter = subprocess.Popen(
            [PY, '-I', os.path.join(HERE, 'palock.py'), 'exec', '--class', 'reboot', '--', 'true'],
            env=self.env,
        )
        time.sleep(0.25)
        # Verify want-train is locked while waiter waits
        self.assertEqual(self.run_tool('palock.py', 'is-locked', 'want-train').returncode, 0)

        # SIGKILL the reboot waiter mid-wait! Kernel must drop want-train.lock immediately.
        os.kill(waiter.pid, signal.SIGKILL)
        waiter.wait(timeout=3)

        self.assertEqual(self.run_tool('palock.py', 'is-locked', 'want-train').returncode, 1)
        # A new shared caller must succeed immediately without waiting for holder to finish!
        t0 = time.monotonic()
        r = self.run_tool('palock.py', 'exec', '--class', 'shared', '--', 'true')
        self.assertEqual(r.returncode, 0)
        self.assertLess(time.monotonic() - t0, 0.5)
        holder.terminate()
        holder.wait(timeout=3)

    def test_scoped_leases_and_concurrent_pa_start(self):
        # Two concurrent tasks call `phonelog.py start` without blocking each other!
        r1 = self.run_tool('phonelog.py', 'start', 'TST-12', '--agent', 'claude')
        r2 = self.run_tool('phonelog.py', 'start', 'GPU-16', '--agent', 'gemini')
        self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
        self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
        self.assertIn('TST-12/claude', r2.stdout)

        # GPU-16 takes a `screen` lease -> TST-12 can still run `shared` Class 0, but `screen` from TST-12 times out!
        la = self.run_tool('palock.py', 'lease', 'acquire', 'GPU-16', '--class', 'screen', '--ttl', '30')
        self.assertEqual(la.returncode, 0)
        ok_sh = self.run_tool('palock.py', 'exec', '--class', 'shared', '--task', 'TST-12', '--wait', '0.5', '--', 'true')
        self.assertEqual(ok_sh.returncode, 0)
        blk_sc = self.run_tool('palock.py', 'exec', '--class', 'screen', '--task', 'TST-12', '--wait', '0.4', '--', 'true')
        self.assertEqual(blk_sc.returncode, 75)
        # GPU-16 itself can run screen commands under its own lease
        own_sc = self.run_tool('palock.py', 'exec', '--class', 'screen', '--task', 'GPU-16', '--wait', '0.5', '--', 'true')
        self.assertEqual(own_sc.returncode, 0)

        self.assertEqual(self.run_tool('phonelog.py', 'end', 'GPU-16').returncode, 0)
        now_ok = self.run_tool('palock.py', 'exec', '--class', 'screen', '--task', 'TST-12', '--wait', '0.5', '--', 'true')
        self.assertEqual(now_ok.returncode, 0)

    def test_pa_run_bash_wrapper_and_locks_cli(self):
        pa_bin = os.path.join(HERE, 'pa')
        r = subprocess.run(
            [pa_bin, 'run', '--class', 'screen', '--task', 'DSP-07', '--', 'echo "held=$PA_LOCK_HELD scr=$PA_HAVE_SCREEN_LOCK task=$PA_TASK"'],
            env=self.env, capture_output=True, text=True, timeout=10,
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('screen:EX', r.stdout)
        self.assertIn('scr=1', r.stdout)
        self.assertIn('task=DSP-07', r.stdout)
        rl = subprocess.run([pa_bin, 'locks'], env=self.env, capture_output=True, text=True, timeout=10)
        self.assertEqual(rl.returncode, 0)
        self.assertIn('idle', rl.stdout)

    def test_klog_refuses_unverified_boot_and_phonelog_settles_train(self):
        # Unverified boot in booted.json -> klog.py must refuse before touching /dev/pmem
        Path(self.pf, 'state', 'booted.json').write_text(json.dumps({'state': 'mismatch', 'image': 'rbad'}))
        rk = self.run_tool('klog.py', '0x101d02710', '--out', os.path.join(self.tmp, 'out.txt'))
        self.assertNotEqual(rk.returncode, 0)
        self.assertIn('refusing /dev/pmem read', rk.stderr + rk.stdout)

        # Create a mock image + kernel with LC_UUID + TRAIN-MANIFEST.json and test fast observe
        kdir = os.path.join(self.pf, 'builds', 'xnu', 'train-abc1234567')
        os.makedirs(kdir, exist_ok=True)
        import struct, uuid as _uuid
        u_bytes = _uuid.UUID('11223344-5566-7788-99AA-BBCCDDEEFF00').bytes
        lc = struct.pack('<II', 0x1B, 24) + u_bytes
        hdr = struct.pack('<IiiIIIII', 0xFEEDFACF, 0x0100000C, 0, 2, 1, len(lc), 0, 0) + lc
        Path(kdir, 'kernel.development.sweet').write_bytes(hdr)
        Path(kdir, 'KLOG_PA.txt').write_text('klog PA 0x101d99000\n')
        tman = {
            'train_id': 'rtr-0001',
            'base_main_sha': '7878def011',
            'constituents': [
                {'task': 'DSP-07', 'ref': 'task/DSP-07', 'sha': 'aaaa111122', 'subsystems': ['mdp']},
                {'task': 'MED-04b', 'ref': 'task/MED-04b', 'sha': 'bbbb333344', 'subsystems': ['camera']},
            ],
        }
        Path(kdir, 'TRAIN-MANIFEST.json').write_text(json.dumps(tman))
        img_dir = os.path.join(self.pf, 'rtr-0001')
        os.makedirs(img_dir, exist_ok=True)
        Path(img_dir, 'README.txt').write_text('kernel builds/xnu/train-abc1234567/kernel.development.sweet\n')

        self.assertEqual(self.run_tool('phonelog.py', 'boot-request', 'rtr-0001', '--rc', '0').returncode, 0)
        bt_epoch = int(time.time())
        bt_hex = struct.pack('<QQ', bt_epoch, 0).hex()
        obs = self.run_tool(
            'phonelog.py', 'observe', '--wait', '5', '--source', 'test',
            env_extra={'PA_PHONE_READ_CMD': f'echo "kern.uuid: 11223344-5566-7788-99AA-BBCCDDEEFF00"; echo "kern.boottime: {bt_hex}"'},
        )
        self.assertEqual(obs.returncode, 0, obs.stdout + obs.stderr)
        self.assertIn('DSP-07@aaaa1111+MED-04b@bbbb3333', obs.stdout)
        bd = json.loads(Path(self.pf, 'state', 'booted.json').read_text())
        self.assertEqual(bd['state'], 'verified')
        self.assertEqual(bd['klog_pa'], '0x101d99000')
        self.assertEqual(len(bd['constituents']), 2)


class Phase2OverlayAndCtxTests(unittest.TestCase, SandboxMixin):
    def setUp(self):
        self.make_sandbox()
        # Init small git repo for main manifest & ctx tests
        subprocess.run(['git', 'init', '-q', '-b', 'main', self.repo], check=True)
        subprocess.run(['git', '-C', self.repo, 'config', 'user.name', 'test'], check=True)
        subprocess.run(['git', '-C', self.repo, 'config', 'user.email', 'test@local'], check=True)

        # Base files in PF & simulated phone root
        os.makedirs(os.path.join(self.pf, 'builds/userland/main-1111111111'), exist_ok=True)
        b_sipa = b'sweettool-main-v1'
        b_wland = b'wland-main-v1'
        open(os.path.join(self.pf, 'builds/userland/main-1111111111/sweettool'), 'wb').write(b_sipa)
        open(os.path.join(self.pf, 'builds/userland/main-1111111111/wland'), 'wb').write(b_wland)

        os.makedirs(os.path.join(self.phone_root, 'var/local/bin'), exist_ok=True)
        os.makedirs(os.path.join(self.phone_root, 'var/local/hmetal'), exist_ok=True)
        open(os.path.join(self.phone_root, 'var/local/bin/sweettool'), 'wb').write(b_sipa)
        open(os.path.join(self.phone_root, 'var/local/bin/wland'), 'wb').write(b_wland)
        open(os.path.join(self.phone_root, 'var/local/hmetal/env'), 'w').write('HM_BASE=1\n')
        json.dump({'kern.sweet_a': 0, 'kern.sweet_b': 0}, open(os.path.join(self.phone_root, '.mock-sysctls.json'), 'w'))

        base_toml = f'''[meta]
schema = 1
[managed]
roots = ["/var/local"]
firmware = ["/var/local/fw/*"]
[sysctl]
"kern.sweet_a" = 0
"kern.sweet_b" = 0
[[process]]
name = "sweettoold"
restart = "/var/local/bin/sweetctl kill sweettoold"
[[process]]
name = "wland"
restart = "/var/local/bin/psx -k wland"
[[file]]
path = "/var/local/bin/sweettool"
source = "builds/userland/main-1111111111/sweettool"
sha256 = "{sha256_bytes(b_sipa)}"
mode = "755"
restart = "sweettoold"
[[file]]
path = "/var/local/bin/wland"
source = "builds/userland/main-1111111111/wland"
sha256 = "{sha256_bytes(b_wland)}"
mode = "755"
restart = "wland"
[[flag]]
path = "/var/local/hmetal/env"
content = "HM_BASE=1\\n"
mode = "644"
'''
        os.makedirs(os.path.join(self.repo, 'state'), exist_ok=True)
        open(os.path.join(self.repo, 'state', 'redfin.toml'), 'w').write(base_toml)
        os.makedirs(os.path.join(self.repo, 'phone', 'hmetal'), exist_ok=True)
        open(os.path.join(self.repo, 'phone', 'hmetal', 'hm.c'), 'w').write('int hm_ver = 1;\n')
        subprocess.run(['git', '-C', self.repo, 'add', '.'], check=True)
        subprocess.run(['git', '-C', self.repo, 'commit', '-q', '-m', 'main init'], check=True)

    def tearDown(self):
        self.cleanup_sandbox()

    def test_composable_overlays_kv_merge_conflicts_suspend_and_drop(self):
        # Task TST-12 modifies sweettool + HM_FOO=10 + kern.sweet_a=1
        os.makedirs(os.path.join(self.pf, 'builds/userland/task_TST-12-2222222222'), exist_ok=True)
        b_sipa2 = b'sweettool-tst12-v2'
        p_sipa2 = os.path.join(self.pf, 'builds/userland/task_TST-12-2222222222/sweettool')
        open(p_sipa2, 'wb').write(b_sipa2)

        m_tst12 = os.path.join(self.tmp, 'tst12.toml')
        txt = open(os.path.join(self.repo, 'state', 'redfin.toml')).read()
        txt_a = (txt
                 .replace('builds/userland/main-1111111111/sweettool', 'builds/userland/task_TST-12-2222222222/sweettool')
                 .replace(sha256_bytes(b'sweettool-main-v1'), sha256_bytes(b_sipa2))
                 .replace('"kern.sweet_a" = 0', '"kern.sweet_a" = 1')
                 .replace('HM_BASE=1\\n', 'HM_BASE=1\\nHM_FOO=10\\n'))
        open(m_tst12, 'w').write(txt_a)

        # Task NET-01 modifies wland + HM_BAR=20 + kern.sweet_b=2 (disjoint!)
        os.makedirs(os.path.join(self.pf, 'builds/userland/task_NET-01-3333333333'), exist_ok=True)
        b_wland2 = b'wland-net01-v2'
        open(os.path.join(self.pf, 'builds/userland/task_NET-01-3333333333/wland'), 'wb').write(b_wland2)
        m_net01 = os.path.join(self.tmp, 'net01.toml')
        txt_b = (txt
                 .replace('builds/userland/main-1111111111/wland', 'builds/userland/task_NET-01-3333333333/wland')
                 .replace(sha256_bytes(b'wland-main-v1'), sha256_bytes(b_wland2))
                 .replace('"kern.sweet_b" = 0', '"kern.sweet_b" = 2')
                 .replace('HM_BASE=1\\n', 'HM_BASE=1\\nHM_BAR=20\\n'))
        open(m_net01, 'w').write(txt_b)

        r_a = self.run_tool('state.py', 'overlay', 'add', 'TST-12', '--manifest', m_tst12)
        self.assertEqual(r_a.returncode, 0, r_a.stdout + r_a.stderr)
        r_b = self.run_tool('state.py', 'overlay', 'add', 'NET-01', '--manifest', m_net01)
        self.assertEqual(r_b.returncode, 0, r_b.stdout + r_b.stderr)

        # Verify BOTH binaries, BOTH KV flag keys, and BOTH boot sysctls in sweet-sysctl.conf are live simultaneously!
        self.assertEqual(open(os.path.join(self.phone_root, 'var/local/bin/sweettool'), 'rb').read(), b_sipa2)
        self.assertEqual(open(os.path.join(self.phone_root, 'var/local/bin/wland'), 'rb').read(), b_wland2)
        env_txt = open(os.path.join(self.phone_root, 'var/local/hmetal/env')).read()
        self.assertIn('HM_BASE=1', env_txt)
        self.assertIn('HM_FOO=10', env_txt)
        self.assertIn('HM_BAR=20', env_txt)
        sc_conf = open(os.path.join(self.phone_root, 'var/local/sweet-sysctl.conf')).read()
        self.assertIn('kern.sweet_a 1', sc_conf)
        self.assertIn('kern.sweet_b 2', sc_conf)
        # Intent-safe restart command from [[process]] was used (`sweetctl kill sweettoold`)
        rlog = open(os.path.join(self.phone_root, '.mock-restarts.log')).read()
        self.assertIn('sweetctl kill sweettoold', rlog)

        # Conflicting 3rd task touching HM_FOO must fail with exit 75!
        r_conf = self.run_tool('state.py', 'overlay', 'set', 'BAD-99', '/var/local/hmetal/env:HM_FOO', '99')
        self.assertEqual(r_conf.returncode, 75)
        self.assertIn('TST-12', r_conf.stderr)

        # Suspend --except NET-01 -> TST-12 reverts to main while NET-01 stays active!
        r_sus = self.run_tool('state.py', 'overlay', 'suspend', '--except', 'NET-01')
        self.assertEqual(r_sus.returncode, 0, r_sus.stdout + r_sus.stderr)
        self.assertEqual(open(os.path.join(self.phone_root, 'var/local/bin/sweettool'), 'rb').read(), b'sweettool-main-v1')
        self.assertEqual(open(os.path.join(self.phone_root, 'var/local/bin/wland'), 'rb').read(), b_wland2)
        self.assertNotIn('HM_FOO=10', open(os.path.join(self.phone_root, 'var/local/hmetal/env')).read())
        self.assertIn('HM_BAR=20', open(os.path.join(self.phone_root, 'var/local/hmetal/env')).read())

        # Resume restores TST-12!
        r_res = self.run_tool('state.py', 'overlay', 'resume')
        self.assertEqual(r_res.returncode, 0, r_res.stdout + r_res.stderr)
        self.assertEqual(open(os.path.join(self.phone_root, 'var/local/bin/sweettool'), 'rb').read(), b_sipa2)
        self.assertIn('HM_FOO=10', open(os.path.join(self.phone_root, 'var/local/hmetal/env')).read())

        # Drop TST-12 -> restores ONLY TST-12, leaves NET-01 untouched!
        r_drop = self.run_tool('state.py', 'overlay', 'drop', 'TST-12')
        self.assertEqual(r_drop.returncode, 0, r_drop.stdout + r_drop.stderr)
        self.assertEqual(open(os.path.join(self.phone_root, 'var/local/bin/sweettool'), 'rb').read(), b'sweettool-main-v1')
        self.assertEqual(open(os.path.join(self.phone_root, 'var/local/bin/wland'), 'rb').read(), b_wland2)
        self.assertIn('HM_BAR=20', open(os.path.join(self.phone_root, 'var/local/hmetal/env')).read())


class Phase3TrainAndTestRunnerTests(unittest.TestCase, SandboxMixin):
    def setUp(self):
        self.make_sandbox()
        sys.path.insert(0, HERE)
        import train as train_mod
        import testrunner as tr_mod
        self.train_mod = train_mod
        self.tr_mod = tr_mod

        # Create realistic git repo with xnu/src files & branches
        subprocess.run(['git', 'init', '-q', '-b', 'main', self.repo], check=True)
        subprocess.run(['git', '-C', self.repo, 'config', 'user.name', 'test'], check=True)
        subprocess.run(['git', '-C', self.repo, 'config', 'user.email', 'test@local'], check=True)
        for rel, content in [
            ('xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp', 'int fb = 1;\n'),
            ('xnu/src/iokit/Kernel/arm/SweetBTNub.cpp', 'int bt = 1;\n'),
            ('xnu/src/iokit/Kernel/arm/SweetVenus.cpp', 'int venus = 1;\n'),
            ('xnu/src/iokit/conf/files.arm64', 'line1\nline2\nline3\nline4\nline5\n'),
        ]:
            fp = os.path.join(self.repo, rel)
            os.makedirs(os.path.dirname(fp), exist_ok=True)
            open(fp, 'w').write(content)
        subprocess.run(['git', '-C', self.repo, 'add', '.'], check=True)
        subprocess.run(['git', '-C', self.repo, 'commit', '-q', '-m', 'base'], check=True)

    def tearDown(self):
        self.cleanup_sandbox()

    def _make_branch(self, branch: str, edits: dict[str, str]) -> str:
        subprocess.run(['git', '-C', self.repo, 'checkout', '-q', '-b', branch, 'main'], check=True)
        for rel, content in edits.items():
            fp = os.path.join(self.repo, rel)
            os.makedirs(os.path.dirname(fp), exist_ok=True)
            open(fp, 'w').write(content)
        subprocess.run(['git', '-C', self.repo, 'add', '.'], check=True)
        subprocess.run(['git', '-C', self.repo, 'commit', '-q', '-m', branch], check=True)
        sha = subprocess.run(['git', '-C', self.repo, 'rev-parse', 'HEAD'], capture_output=True, text=True, check=True).stdout.strip()
        subprocess.run(['git', '-C', self.repo, 'checkout', '-q', 'main'], check=True)
        return sha

    def test_subsystem_classifier_fail_closed_and_merge_safe(self):
        # Known subsystems + merge_safe conf file -> only known tags
        tags = self.train_mod.classify_paths([
            'xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp',
            'xnu/src/iokit/conf/files.arm64',
        ])
        self.assertEqual(tags, ['mdp'])

        # Unrecognized file under xnu/src/** MUST fail closed to core-exclusive!
        tags_unk = self.train_mod.classify_paths(['xnu/src/iokit/Kernel/arm/BrandNewMysteryDriver.cpp'])
        self.assertIn('core-exclusive', tags_unk)
        self.assertIsNotNone(self.train_mod.subsystems_conflict(tags, tags_unk))

        # Disjoint subsystems (mdp vs bt) do NOT conflict
        self.assertIsNone(self.train_mod.subsystems_conflict(['mdp'], ['bt']))
        # Overlapping subsystems (mdp vs gpu) DO conflict
        self.assertIsNotNone(self.train_mod.subsystems_conflict(['mdp'], ['gpu']))

    def test_train_packing_ctx_ref_and_bounded_bisect(self):
        sha_dsp = self._make_branch('task/DSP-07', {'xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp': 'int fb = 2;\n'})
        sha_bt = self._make_branch('task/NET-04', {'xnu/src/iokit/Kernel/arm/SweetBTNub.cpp': 'int bt = 2;\n'})
        sha_gpu = self._make_branch('task/GPU-16', {'xnu/src/bsd/dev/sweet_gpool.c': 'int gp = 2;\n'})
        sha_bt_conflict = self._make_branch('task/NET-05', {'xnu/src/iokit/Kernel/arm/SweetVenus.cpp': 'int venus = 9;\n'})

        cands = [
            {'task': 'DSP-07', 'ref': 'task/DSP-07', 'sha': sha_dsp, 'files': ['xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp'], 'subsystems': ['mdp']},
            {'task': 'GPU-16', 'ref': 'task/GPU-16', 'sha': sha_gpu, 'files': ['xnu/src/bsd/dev/sweet_gpool.c'], 'subsystems': ['gpu']},
            {'task': 'NET-04', 'ref': 'task/NET-04', 'sha': sha_bt, 'files': ['xnu/src/iokit/Kernel/arm/SweetBTNub.cpp'], 'subsystems': ['bt']},
            {'task': 'VEN-01', 'ref': 'task/NET-05', 'sha': sha_bt_conflict, 'files': ['xnu/src/iokit/Kernel/arm/SweetVenus.cpp'], 'subsystems': ['video']},
        ]
        _, head_sha, sel, deferred = self.train_mod.pack_candidates(self.repo, cands, self.work)
        # DSP-07 (mdp) + NET-04 (bt) + VEN-01 (video) merge together; GPU-16 (gpu) deferred because gpu conflicts with mdp!
        self.assertEqual([x['task'] for x in sel], ['DSP-07', 'NET-04', 'VEN-01'])
        self.assertEqual(len(deferred), 1)
        self.assertEqual(deferred[0][0]['task'], 'GPU-16')
        self.assertIn('subsystem-conflict', deferred[0][1])

        # Publish refs/trains/rtr-0001 into repo and verify `ctx.py` resolves `run`!
        self.train_mod.publish_train_ref(self.repo, self.work, 'rtr-0001', head_sha)
        json.dump({'state': 'verified', 'image': 'rtr-0001', 'uuid': 'ABCD1234', 'constituents': sel},
                  open(os.path.join(self.pf, 'state', 'booted.json'), 'w'))
        r_ctx = self.run_tool('ctx.py', 'running')
        self.assertEqual(r_ctx.returncode, 0, r_ctx.stdout + r_ctx.stderr)
        self.assertIn(head_sha[:10], r_ctx.stdout)
        self.assertIn('DSP-07', r_ctx.stdout)
        self.assertIn('NET-04', r_ctx.stdout)

        # Test Auto-Bisect with suspect-ordering: NET-04 causes a panic mentioning SweetBTNub.cpp!
        self.train_mod.PF = self.pf
        self.train_mod.SEQ_PATH = os.path.join(self.pf, 'state', 'train-seq.json')
        pair = [cands[0], cands[2]]  # [DSP-07, NET-04]

        def mock_boot_panic_net04(train_name, subset, manifest):
            tasks = {x['task'] for x in subset}
            if 'NET-04' in tasks:
                return False, {'reason': 'reset-to-fastboot', 'panic_text': 'panic(cpu 0): trap in SweetBTNub.cpp:42', 'deterministic_panic': True}
            return True, {'image': train_name, 'manifest': manifest}

        res = self.train_mod.run_train_with_bisect(self.repo, self.work, pair, boot_runner=mock_boot_panic_net04)
        self.assertTrue(res['ok'])
        self.assertEqual([x['task'] for x in res['booted']], ['DSP-07'])
        self.assertEqual([x[0]['task'] for x in res['evicted']], ['NET-04'])
        # Because SweetBTNub.cpp matched NET-04, DSP-07 was tested FIRST and succeeded -> only 2 boots total!
        self.assertEqual(res['boots_used'], 2)

        # Test SYS-02 spontaneous-reset guard: single patch resets once with NO panic string, succeeds on retry!
        calls = {'n': 0}

        def mock_spontaneous_once(train_name, subset, manifest):
            calls['n'] += 1
            if calls['n'] == 1:
                return False, {'reason': 'reset-to-fastboot', 'panic_text': 'watchdog silence (no panic)', 'deterministic_panic': False}
            return True, {'image': train_name, 'manifest': manifest}

        res_sp = self.train_mod.run_train_with_bisect(self.repo, self.work, [cands[0]], boot_runner=mock_spontaneous_once)
        self.assertTrue(res_sp['ok'])
        self.assertEqual(calls['n'], 2)

        # Test multi-patch ABL/spontaneous reset guard: [DSP-07, NET-04] resets once with NO panic, succeeds on retry with 0 evictions!
        mcalls = {'n': 0}

        def mock_multi_spontaneous_once(train_name, subset, manifest):
            mcalls['n'] += 1
            if mcalls['n'] == 1:
                return False, {'reason': 'reset-to-fastboot', 'panic_text': 'ABL slot-retry-count drop', 'deterministic_panic': False}
            return True, {'image': train_name, 'manifest': manifest}

        res_msp = self.train_mod.run_train_with_bisect(self.repo, self.work, pair, boot_runner=mock_multi_spontaneous_once)
        self.assertTrue(res_msp['ok'])
        self.assertEqual([x['task'] for x in res_msp['booted']], ['DSP-07', 'NET-04'])
        self.assertEqual(res_msp['evicted'], [])

    def test_testrunner_klog_slicing_fallback_diff_and_coresident_recheck(self):
        # 1) Pure klog window slicing (handles ring order, crashes, and grep)
        klog_sample = '\n'.join([
            '[   50.100] early boot line',
            '[  110.250] DSP-07: VIG1 armed',
            '[  112.500] CRASH mediaserverd[88] sig 6',
            '[  109.900] wrapped-order line inside window',
            '[  140.000] later unrelated line',
        ])
        win, crashes, matched = self.tr_mod.slice_klog_window(klog_sample, 109.0, 115.0, 'DSP-07|CRASH')
        self.assertEqual(len(win), 3)
        # Verify monotonic sort put 109.900 first!
        self.assertTrue(win[0].startswith('[  109.900]'))
        self.assertEqual(len(crashes), 1)
        self.assertEqual(len(matched), 2)

        # 2) Metal fallback trip diffing
        trips = self.tr_mod.diff_metal_trips({'MobileSMS': 'old'}, {'MobileSMS': 'old', 'Preferences': 'crash x2'})
        self.assertEqual(trips, [{'process': 'Preferences', 'reason': 'crash x2'}])

        # 3) End-to-end `pa test submit --wait` with co-resident patch -> failure prints `--isolated` recheck without auto-rerunning
        bt_now = int(time.time()) - 111
        json.dump({
            'state': 'verified', 'image': 'rtr-0009', 'uuid': 'DEADBEEF-0000', 'boottime': bt_now,
            'constituents': [
                {'task': 'DSP-07', 'ref': 'task/DSP-07', 'sha': '1111222233'},
                {'task': 'NET-04', 'ref': 'task/NET-04', 'sha': '4444555566'},
            ],
        }, open(os.path.join(self.pf, 'state', 'booted.json'), 'w'))
        klog_f = os.path.join(self.tmp, 'mock-klog.txt')
        open(klog_f, 'w').write(klog_sample + '\n')

        mock_sh = 'date +%s; echo ===TRIPS===; printf "SpringBoard\\tgpu hang\\n"'
        r_fail = self.run_tool(
            'testrunner.py', 'submit',
            '--task', 'DSP-07', '--ref', 'main', '--layer', 'none', '--skip-build',
            '--klog-grep', 'DSP-07', '--wait', '--', 'echo "checking vig1"; exit 1',
            env_extra={'TESTRUNNER_MOCK_PHONE_SH': mock_sh, 'TESTRUNNER_MOCK_KLOG_FILE': klog_f},
        )
        self.assertNotEqual(r_fail.returncode, 0)
        self.assertIn('NET-04@44445555', r_fail.stdout)
        self.assertIn('--isolated', r_fail.stdout)
        # Confirm only ONE job directory was created (no automatic isolated rerun!)
        jobs = os.listdir(os.path.join(self.pf, 'logs', 'jobs'))
        self.assertEqual(len(jobs), 1)
        res_json = json.loads(Path(self.pf, 'logs', 'jobs', jobs[0], 'result.json').read_text())
        self.assertEqual(res_json['status'], 'failed')
        self.assertEqual(res_json['boot']['co_resident_kernel'], ['NET-04@44445555'])
        self.assertIsNotNone(res_json['isolated_recheck_cmd'])

    def test_train_sticky_carry_forward(self):
        sha_dsp = self._make_branch('task/DSP-CARRY', {'xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp': 'int fb = 42;\n'})
        sha_net = self._make_branch('task/NET-CARRY', {'xnu/src/iokit/Kernel/arm/SweetBTNub.cpp': 'int bt = 42;\n'})

        # Record verified booted train containing DSP-CARRY and NET-CARRY
        json.dump({
            'state': 'verified',
            'image': 'rtr-0050',
            'uuid': 'CAFE1234',
            'constituents': [
                {'task': 'DSP-CARRY', 'ref': 'task/DSP-CARRY', 'sha': sha_dsp, 'subsystems': ['mdp']},
                {'task': 'NET-CARRY', 'ref': 'task/NET-CARRY', 'sha': sha_net, 'subsystems': ['bt']},
            ],
        }, open(os.path.join(self.pf, 'state', 'booted.json'), 'w'))

        # Only DSP-CARRY has an active overlay (NET-CARRY has neither active session nor overlay)
        os.makedirs(os.path.join(self.pf, 'state', 'overlays'), exist_ok=True)
        json.dump({'task': 'DSP-CARRY', 'files': {}}, open(os.path.join(self.pf, 'state', 'overlays', 'DSP-CARRY.json'), 'w'))
        json.dump({}, open(os.path.join(self.pf, 'state', 'sessions.json'), 'w'))

        carried = self.train_mod.carry_forward_candidates(self.repo, self.pf, queued_tasks={'NEW-TASK'})
        self.assertEqual([c['task'] for c in carried], ['DSP-CARRY'])
        self.assertTrue(carried[0]['carried_from_boot'])

        # If DSP-CARRY is already in queued_tasks, don't duplicate it
        carried2 = self.train_mod.carry_forward_candidates(self.repo, self.pf, queued_tasks={'DSP-CARRY'})
        self.assertEqual(carried2, [])

        # If NET-CARRY has an active session, both get carried forward
        json.dump({'NET-CARRY': {'task': 'NET-CARRY', 'agent': 'mcp', 'since': time.time(), 'touched': time.time()}},
                  open(os.path.join(self.pf, 'state', 'sessions.json'), 'w'))
        carried3 = self.train_mod.carry_forward_candidates(self.repo, self.pf, queued_tasks={'NEW-TASK'})
        self.assertEqual({c['task'] for c in carried3}, {'DSP-CARRY', 'NET-CARRY'})

    def test_mcp_hk05_helpers(self):
        mcp_py = Path(HERE).parent / 'mcp' / 'server.py'
        src = mcp_py.read_text()
        import contextvars
        ns = {
            're': __import__('re'),
            'LONG_PA_ACTIONS': {'build', 'cycle', 'session', 'trace', 'fpsbench'},
            'LOCK_WAIT_PA_ACTIONS': {'overlay', 'run', 'state', 'put', 'wake', 'shot'},
            'LONG_PA_WAIT_S': 90,
            'LOCK_WAIT_DEFAULT_TIMEOUT_S': 180,
            '_CALL_META': contextvars.ContextVar('_CALL_META', default=None),
        }
        start_idx = src.index('_TASK_ID_RE = ')
        end_idx = src.index('\ndef _check_safe_pa_args(')
        exec(src[start_idx:end_idx], ns)

        is_long = ns['_is_long_pa']
        def_to = ns['_default_pa_timeout']
        prep = ns['_prepare_pa_call']

        # Long-action classification
        self.assertTrue(is_long(['train', 'boot']))
        self.assertTrue(is_long(['train', 'enqueue', 'DSP-15', '--ref', 'task/DSP-15']))
        self.assertFalse(is_long(['train', 'enqueue', 'DSP-15', '--skip-prebuild']))
        self.assertFalse(is_long(['train', 'status']))
        self.assertTrue(is_long(['test', 'submit', '--task', 'X', '--wait']))
        self.assertFalse(is_long(['test', 'submit', '--task', 'X', '--layer', 'none', '--', 'true']))
        self.assertTrue(is_long(['test', 'wait', 'JOB1']))
        self.assertTrue(is_long(['test', 'wait', 'JOB1', '120']))
        self.assertFalse(is_long(['test', 'wait', 'JOB1', '60']))
        self.assertFalse(is_long(['test', 'status', 'JOB1']))
        self.assertTrue(is_long(['run', '--class', 'perf', '--', 'true']))
        self.assertTrue(is_long(['run', '--class=reboot', '--', 'true']))
        self.assertFalse(is_long(['run', '--class', 'screen', '--', 'pa wake']))

        # Lock-aware default timeouts
        self.assertEqual(def_to(['overlay', 'add', 'DSP-15']), 180)
        self.assertEqual(def_to(['run', '--class', 'screen', '--', 'pa wake']), 180)
        self.assertEqual(def_to(['test', 'wait', 'JOB1', '60']), 75)
        self.assertEqual(def_to(['snap', '--short']), 60)

        # Multi-agent PA_ACTOR inference & forwarding
        a1, e1 = prep(['start', 'DSP-15', '--agent', 'gemini'])
        self.assertEqual(e1.get('PA_ACTOR'), 'DSP-15/gemini')
        a2, e2 = prep(['overlay', 'add', 'GPU-20', '--manifest', 'm.toml'])
        self.assertEqual(e2.get('PA_ACTOR'), 'GPU-20/mcp')
        a3, e3 = prep(['end'], task='DSP-15')
        self.assertEqual(a3, ['end', 'DSP-15'])
        self.assertEqual(e3.get('PA_ACTOR'), 'DSP-15/mcp')
        a4, e4 = prep(['run', '--class', 'screen', '--', 'pa wake'], task='DSP-15')
        self.assertEqual(a4, ['run', '--class', 'screen', '--task', 'DSP-15', '--', 'pa wake'])
        self.assertEqual(e4.get('PA_ACTOR'), 'DSP-15/mcp')
        a5, e5 = prep(['snap', '--short'], actor='MED-05/claude')
        self.assertEqual(e5.get('PA_ACTOR'), 'MED-05/claude')


if __name__ == '__main__':
    unittest.main(verbosity=2)
