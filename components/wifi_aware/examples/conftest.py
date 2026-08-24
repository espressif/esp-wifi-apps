# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: CC0-1.0
"""pytest hooks for Wi-Fi Aware target tests.

When ``--port`` is not given on the command line, the bench udev symlinks below
are used if those device nodes exist (dut[0] = server, dut[1] = client).
Elsewhere (e.g. local macOS) leave --port unset so the caller passes ports.

``--count`` defaults to 2 and ``--erase-all`` defaults to enabled when not
passed on the CLI (full flash erase before programming each run).

The multi-DUT parametrize for count is not reliable with pytest-embedded's
autouse fixture, so count is set here instead.
"""
from __future__ import annotations

import os

import pytest

# udev symlinks on the two-DUT ESP32-S2 bench (bound by USB serial).
# dut[0] -> udp_server, dut[1] -> udp_client
DEFAULT_PORTS = '/dev/esp-s2-dut0|/dev/esp-s2-dut1'


def pytest_configure(config: pytest.Config) -> None:
    # Multi-DUT tests in this folder always need two boards unless overridden.
    if config.getoption('count', default=1) == 1:
        config.option.count = 2

    if config.getoption('port', default=None) is None:
        if all(os.path.exists(p) for p in DEFAULT_PORTS.split('|')):
            config.option.port = DEFAULT_PORTS

    if config.getoption('erase_all', default=None) is None:
        config.option.erase_all = True
