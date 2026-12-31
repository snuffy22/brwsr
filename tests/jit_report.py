"""Test JIT crash context with an optional JIT-enabled browser."""
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
import os
from pathlib import Path
import re
import resource
import signal
import subprocess
import sys
import tempfile

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
with tempfile.TemporaryDirectory() as tmp:
    probe = Path(tmp) / 'probe'
    log = Path(tmp) / 'report'
    env = dict(os.environ, BRWSR_CRASH_LOG=str(log))
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-O2', '-g',
                    '-fno-omit-frame-pointer', '-Isrc', 'tests/jit_probe.cc',
                    'src/platform/crash_report.cc', '-o', probe], check=True)
    result = subprocess.run([probe], env=env)
    assert result.returncode == -signal.SIGSEGV, result
    report = log.read_text()
    assert "brwsr=" in report and " rivr=" in report
    assert "jit recent probeFunction" in report
    if os.uname().machine in ('x86_64', 'i686', 'aarch64'):
        assert "jit fault probeFunction at probe.js:7:3 tier=2 O2 jitFast" in report, report[-800:]
    if len(sys.argv) > 1:
        log.unlink()
        script = ('function hot(n){let sum=0;for(let i=0;i<n;i++)sum+=i;return sum} '
                  'let z=0;for(let i=0;i<50;i++)z+=hot(10000);'
                  'if(z===2499750000) throw Error("jit-probe");')
        subprocess.run([sys.argv[1], '--headless', '--eval', script, 'about:blank'],
                       env=env, capture_output=True, timeout=30)
        report = log.read_text()
        assert re.search(r'jit recent hot at .*:1:10 tier=[123] O[0123]', report), report
        assert 'jit fault' not in report and report.count('jit recent ') <= 8
    checks = Path(tmp) / 'jit_diagnostics'
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-O2', '-Isrc',
                    'tests/jit_diagnostics.cc', '-o', checks], check=True)
    subprocess.run([checks], check=True)
