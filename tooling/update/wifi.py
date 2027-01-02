#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd, boot/installer/erhai-net. Changed: one command that takes the
# network from standard input, waits for the interface and gives it an address of its own; scan, status, the name check and the
# clock are left out (the update server is given by address and its packages are signed).
"""Joins the home Wi-Fi of the maintenance Linux through wpa_supplicant's control socket.

  wifi.py connect < {"ssid": ..., "psk": ..., "mac": ...}
                          exit 0 once associated and with an address; otherwise print the reason (no interface, auth, dhcp or
                          timeout) and exit 1
The radio keeps the firmware's own regulatory domain, as Ubuntu leaves it: on this WCN7860, setting CN cut 5 GHz traffic on channel
149 after the join, while the firmware's domain carried it at 80 MHz HE."""
import json
import os
import socket
import subprocess
import sys
import time
from pathlib import Path

CTRL = Path('/run/wpa_supplicant')
CONF = Path('/run/piano-update/wpa_supplicant.conf')


def interface():
    for _ in range(60):         # the driver loads its firmware over PCIe first; as long as the sister's init waits for storage
        for path in sorted(Path('/sys/class/net').iterdir()):
            if (path / 'wireless').is_dir() or (path / 'phy80211').exists():
                return path.name
        time.sleep(1)
    sys.exit('no Wi-Fi interface')


class Supplicant:
    def __init__(self, ifname, mac):
        self.ifname = ifname
        if not (CTRL / ifname).exists():
            CONF.parent.mkdir(parents=True, exist_ok=True)
            CONF.write_text(f'ctrl_interface={CTRL}\nupdate_config=0\n')
            if mac:             # the tablet's calibration partition is not read here, so the driver has no address of its own
                subprocess.run(['ip', 'link', 'set', ifname, 'address', mac], check=True)
            subprocess.run(['ip', 'link', 'set', ifname, 'up'], check=True)
            subprocess.run(['wpa_supplicant', '-B', '-i', ifname, '-c', CONF, '-P', '/run/wpa_supplicant.pid'],
                           check=True, stdout=subprocess.DEVNULL)
            for _ in range(50):
                if (CTRL / ifname).exists():
                    break
                time.sleep(0.1)
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        # wpa_supplicant replies to the sender's address: an abstract one needs no file and leaves none behind.
        self.sock.bind(f'\0piano-wifi-{os.getpid()}')
        self.sock.connect(str(CTRL / ifname))
        self.sock.settimeout(10)

    def request(self, command):
        self.sock.send(command.encode())
        while True:
            reply = self.sock.recv(65536).decode(errors='replace')
            if not reply.startswith('<'):
                return reply.rstrip('\r\n')   # a network's name may end in spaces

    def event(self):
        """The next unsolicited message after ATTACH, or None when none arrives within the socket timeout."""
        try:
            while True:
                reply = self.sock.recv(65536).decode(errors='replace')
                if reply.startswith('<'):
                    return reply.split('>', 1)[1]
        except TimeoutError:
            return None

    def status(self):
        return dict(line.split('=', 1) for line in self.request('STATUS').splitlines() if '=' in line)


def connect(wpa, ssid, psk):
    wpa.request('REMOVE_NETWORK all')
    network = wpa.request('ADD_NETWORK')
    settings = [('ssid', ssid.encode().hex()), ('scan_ssid', '1')]
    if psk:   # wpa_supplicant takes the bytes between the outer quotes as they are, without escapes
        settings += [('key_mgmt', 'WPA-PSK WPA-PSK-SHA256 SAE'), ('ieee80211w', '1'), ('psk', f'"{psk}"'), ('sae_password', f'"{psk}"')]
    else:
        settings += [('key_mgmt', 'NONE')]
    for key, value in settings:
        if wpa.request(f'SET_NETWORK {network} {key} {value}') != 'OK':
            sys.exit('auth')
    wpa.request('ATTACH')
    wpa.request(f'SELECT_NETWORK {network}')
    deadline = time.monotonic() + 30
    wpa.sock.settimeout(2)
    while wpa.status().get('wpa_state') != 'COMPLETED':
        if time.monotonic() > deadline:
            sys.exit('timeout')
        event = wpa.event() or ''
        if 'reason=WRONG_KEY' in event or 'CTRL-EVENT-AUTH-REJECT' in event:
            wpa.request(f'DISABLE_NETWORK {network}')
            sys.exit('auth')
    if subprocess.run(['udhcpc', '-i', wpa.ifname, '-n', '-q', '-f', '-t', '6', '-T', '3', '-s', '/etc/udhcpc.script'],
                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
        sys.exit('dhcp')


if __name__ == '__main__':
    network = json.load(sys.stdin)
    connect(Supplicant(interface(), network.get('mac')), network['ssid'], network.get('psk', ''))
