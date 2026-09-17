# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: CC0-1.0
"""pytest hooks for Wi-Fi Aware target tests.

When ``--port`` is not given on the command line, the bench udev symlinks below
are used if those device nodes exist (dut[0] = server, dut[1] = client).
Elsewhere (e.g. local macOS) leave --port unset so the caller passes ports.

``--count`` defaults to 2 and ``--erase-all`` defaults to enabled when not
passed on the CLI (full flash erase before programming each run). After the
session, each configured port is erased again so leftover NAN firmware cannot
keep advertising. GitLab CI skips that hook and uses the job ``after_script``
instead, which still runs if pytest is killed.

The multi-DUT parametrize for count is not reliable with pytest-embedded's
autouse fixture, so count is set here instead.
"""
from __future__ import annotations

import logging
import os
import subprocess
import sys

import pytest

# udev symlinks on the two-DUT ESP32-S2 bench (bound by USB serial).
# dut[0] -> udp_server, dut[1] -> udp_client
DEFAULT_PORTS = '/dev/esp-s2-dut0|/dev/esp-s2-dut1'
_DEFAULT_TARGET = 'esp32s2'


def pytest_configure(config: pytest.Config) -> None:
    # Multi-DUT tests in this folder always need two boards unless overridden.
    if config.getoption('count', default=1) == 1:
        config.option.count = 2

    if config.getoption('port', default=None) is None:
        if all(os.path.exists(p) for p in DEFAULT_PORTS.split('|')):
            config.option.port = DEFAULT_PORTS

    if config.getoption('erase_all', default=None) is None:
        config.option.erase_all = True


def _dut_ports(config: pytest.Config) -> list[str]:
    port = config.getoption('port', default=None)
    if not port:
        return []
    return [p for p in str(port).split('|') if p]


def _sanitize_duts(config: pytest.Config) -> None:
    """Erase flash on every HIL port so leftover NAN firmware cannot advertise."""
    target = config.getoption('target', default=None) or _DEFAULT_TARGET
    for port in _dut_ports(config):
        if not os.path.exists(port):
            logging.warning('Skipping sanitization of missing port %s', port)
            continue
        cmd = [
            sys.executable,
            '-m',
            'esptool',
            '--chip',
            str(target),
            '--port',
            port,
            'erase-flash',
        ]
        logging.info('Sanitizing DUT at %s', port)
        result = subprocess.run(cmd, check=False)
        if result.returncode != 0:
            logging.warning('Failed to erase flash on %s (exit %s)', port, result.returncode)


def pytest_sessionfinish(session: pytest.Session, exitstatus: int) -> None:
    # CI after_script covers timeout/SIGKILL; skip here to avoid a second chip erase.
    if os.environ.get('GITLAB_CI'):
        return
    if getattr(session.config.option, 'collectonly', False):
        return
    _sanitize_duts(session.config)
