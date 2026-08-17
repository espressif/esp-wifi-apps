# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: CC0-1.0
"""Hardware-in-the-loop test for the Wi-Fi Aware (NAN) UDP examples.

Runs on a runner with two boards of the same target wired up:
  - dut[0] flashes udp_server (advertises the NAN service, echoes UDP)
  - dut[1] flashes udp_client (discovers, connects, sends UDP)

Parametrized over the three idf-build-apps configs (build_<target>_<config>):

  - pairing  (sdkconfig.ci.pairing):  PIN pairing
  - password (sdkconfig.ci.password): passphrase-secured NDP
  - default  (sdkconfig.ci):          open NAN (same as sdkconfig.defaults)

Expect strings follow the flashed sdkconfig, not the config name: on IDF
versions without NAN pairing/security the ci overlays are ignored and the
open-path logs still apply. Marked for ESP32-S2 and ESP32-C5; pass matching
``--target``. Do not pass ``--build-dir`` — each case supplies its own.
"""
import os
from typing import Tuple

import pytest
from pytest_embedded_idf.dut import IdfDut

SERVER_APP = os.path.join(os.path.dirname(__file__), 'udp_server')
CLIENT_APP = os.path.join(os.path.dirname(__file__), 'udp_client')
APPS = f'{SERVER_APP}|{CLIENT_APP}'

# idf-build-apps config suffix -> build_<target>_<suffix>
SECURITY_CONFIGS = ('pairing', 'password', 'default')


def _kconfig_y(sdk: dict, name: str) -> bool:
    """True if the option is set in pytest-embedded's sdkconfig.json dict.

    IDF writes keys without the ``CONFIG_`` prefix (``WIFI_AWARE_PAIRING``),
    which pytest-embedded 2.x also uses internally. Accept both spellings so
    a stale 1.x env and a 2.x env take the same branch.
    """
    yes = (True, 'y', '1', 1)
    bare = name[7:] if name.startswith('CONFIG_') else name
    return sdk.get(bare) in yes or sdk.get(name) in yes or sdk.get(f'CONFIG_{bare}') in yes


def pytest_generate_tests(metafunc: pytest.Metafunc) -> None:
    """Parametrize multi-DUT security configs; build_dir follows --target."""
    if 'config_name' not in metafunc.fixturenames:
        return

    target = metafunc.config.getoption('target', default=None) or 'esp32s2'

    argvalues = []
    for config_name in SECURITY_CONFIGS:
        build_dir = f'build_{target}_{config_name}'
        argvalues.append((2, APPS, build_dir, config_name))

    metafunc.parametrize(
        'count, app_path, build_dir, config_name',
        argvalues,
        indirect=['count', 'app_path', 'build_dir'],
        ids=list(SECURITY_CONFIGS),
    )


@pytest.mark.esp32s2
@pytest.mark.esp32c5
@pytest.mark.wifi_two_dut
def test_udp_wifi_aware(dut: Tuple[IdfDut, IdfDut], config_name: str) -> None:
    server = dut[0]
    client = dut[1]
    pairing = _kconfig_y(client.app.sdkconfig, 'CONFIG_WIFI_AWARE_PAIRING')
    assert config_name in SECURITY_CONFIGS

    # 1. Server comes up and starts advertising the NAN service.
    server.expect('Starting Wi-Fi Aware advertisement', timeout=30)
    server.expect(r'Socket bound, port (\d+)', timeout=60)

    # 2. Client discovers (and pairs, when compiled in) then resolves.
    if pairing:
        client.expect('Pairing complete, ready to resolve datapath', timeout=60)
    else:
        client.expect('Service matched, ready to resolve', timeout=60)
    client.expect('Datapath established, peer service port', timeout=60)
    client.expect('Socket created, sending to', timeout=30)
    client.expect('Message sent', timeout=30)

    # 3. Server receives the client's datagram and replies with an "OK: " ack.
    server.expect('Received', timeout=30)
    server.expect('Message from ESP32', timeout=10)

    # 4. Client receives the ack and recognizes it -> full round trip confirmed.
    client.expect(r'Received \d+ bytes', timeout=30)
    client.expect('Received expected ack from server', timeout=10)
