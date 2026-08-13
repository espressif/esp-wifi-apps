# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: CC0-1.0
"""Hardware-in-the-loop test for the Wi-Fi Aware (NAN) UDP examples.

Runs on a runner with two ESP32-S2 boards wired up:
  - dut[0] flashes udp_server (advertises the NAN service, echoes UDP)
  - dut[1] flashes udp_client (discovers, pairs, sends UDP)

Both examples default to a static pairing PIN of 0, so they pair without any
PIN exchange. The test verifies a full UDP round trip over the NAN datapath.
"""
import os
from typing import Tuple

import pytest
from pytest_embedded_idf.dut import IdfDut

SERVER_APP = os.path.join(os.path.dirname(__file__), 'udp_server')
CLIENT_APP = os.path.join(os.path.dirname(__file__), 'udp_client')


@pytest.mark.esp32s2
@pytest.mark.wifi_two_dut
@pytest.mark.parametrize(
    'count, app_path',
    [
        (2, f'{SERVER_APP}|{CLIENT_APP}'),
    ],
    indirect=True,
)
def test_udp_wifi_aware(dut: Tuple[IdfDut, IdfDut]) -> None:
    server = dut[0]
    client = dut[1]

    # 1. Server comes up and starts advertising the NAN service.
    server.expect('Starting Wi-Fi Aware advertisement', timeout=30)
    server.expect(r'Socket bound, port (\d+)', timeout=30)

    # 2. Client discovers, pairs, and resolves the service.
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
