# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/setup_server.py (Wi-Fi, proxy, release
# check) and tools/installer/tablet.py (latest_release).
# Changed: a part of the server of its own, this repository's releases and version numbers.
"""The network of the installation environment as the touch interface sees it: the Wi-Fi screen over piano-net, the HTTP proxy typed on
it, which carries every request of the session, and the check for a newer release. network.Network is a base of the server
(setup_server.Server), which has the screens (send, history, current, welcome, confirm), the log (report) and the mode."""
import json
import os
import re
import socket
import subprocess
import threading
import urllib.request

import progress

RELEASES_API = 'https://api.github.com/repos/lenzhang/UniXNU-xiaomipad8pro/releases'
# Linux sends a SYN at 0, 1, 3 and 7 s (initial RTO 1 s, RFC 6298 2.1, doubled each time): four tries.
RELEASE_TIMEOUT = 15
# host:port, the host a name, an IPv4 address or a bracketed IPv6 one.
PROXY = re.compile(r'(?:http://)?([A-Za-z0-9.-]+|\[[0-9A-Fa-f:.]+\]):([0-9]{1,5})')
# Linux sends a SYN at 0, 1 and 3 s (initial RTO 1 s, RFC 6298 2.1, doubled each time): three tries.
PROXY_TIMEOUT = 5


def parse_version(text):
    """Parse a release tag or version string ('v0.2.0-dp2', 'v1.0.0-rc', 'v1.0.0-rc.1', or '0.2.0', which comes after
    its previews: -dpN < -rc == -rc0 < -rcN == -rc.N < final) into (major, minor, patch, stage, preview), or None."""
    s = (text or '').strip()
    match = re.fullmatch(r'[vV]?(\d+)\.(\d+)\.(\d+)(?:-(dp(\d+)|rc(?:\.?(\d+))?))?', s)
    if not match:
        return None
    major, minor, patch, suffix, dp, rc = match.groups()
    core = (int(major), int(minor), int(patch))
    if suffix is None:
        return (*core, 3, 0)
    if dp is not None:
        n = int(dp)
        return None if n > 0xFFFF else (*core, 1, n)
    n = int(rc) if rc is not None else 0
    return None if n > 0xFFFF else (*core, 2, n)


def latest_release(releases_url=RELEASES_API):
    """Newest non-draft release from the GitHub Releases list (all releases are pre-releases, so /releases/latest
    skips them) that publishes both PREBUILT-SHA256SUMS and installer.img, or None."""
    request = urllib.request.Request(
        releases_url,
        headers={'Accept': 'application/vnd.github+json', 'User-Agent': 'piano-installer'},
    )
    with urllib.request.urlopen(request, timeout=RELEASE_TIMEOUT) as response:
        entries = json.loads(response.read().decode('utf-8'))
    best = None
    for entry in entries if isinstance(entries, list) else ():
        if not isinstance(entry, dict) or entry.get('draft'):
            continue
        tag = entry.get('tag_name') or ''
        parsed = parse_version(tag)
        if not parsed:
            continue
        by_name = {a.get('name'): a for a in entry.get('assets') or () if isinstance(a, dict)}
        sums, img = by_name.get('PREBUILT-SHA256SUMS'), by_name.get('installer.img')
        if not (sums and img and sums.get('browser_download_url') and img.get('browser_download_url')):
            continue
        candidate = (parsed, dict(
            version=tag.strip().removeprefix('v'),
            tag=tag,
            sums_url=sums['browser_download_url'],
            image_url=img['browser_download_url'],
        ))
        if best is None or candidate[0] > best[0]:
            best = candidate
    return best[1] if best else None


class Network:
    net = 'piano-net'
    latest_release = staticmethod(latest_release)
    checking = None   # the thread of the release check the welcome screen waits for
    target_release = None   # what that check found, once the user has asked for it

    def download_bytes(self):
        if self.mode in ('check-update', 'update-installer'):
            return progress.INSTALLER_DOWNLOAD_BYTES
        if self.mode == 'update' and not self.change:
            archives = self.probe.assembly()['update_bytes'](self.release.get('archive_sizes'))
            return archives + (0 if self.esp.get('environment') else progress.INSTALLER_DOWNLOAD_BYTES)
        return progress.NOMINAL_BYTES['download']

    def wifi(self, networks=None, connecting=None, error=None):
        previous = self.current() if self.current() and self.current()['screen'] == 'wifi' else {}
        return dict(screen='wifi', networks=networks if networks is not None else previous.get('networks', []),
                    connecting=connecting, error=error, download_mib=self.download_bytes() >> 20)

    def online(self):
        try:
            status = json.loads(self.piano_net('status'))
            return status.get('state') == 'COMPLETED' and bool(status.get('ip'))
        except (RuntimeError, ValueError, AttributeError):
            return False

    def piano_net(self, *args):
        result = subprocess.run([self.net, *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)
        self.report(f'piano-net {args[0]}: exit {result.returncode}')
        if result.returncode:
            raise RuntimeError(result.stdout.strip())
        return result.stdout

    def scan(self):
        networks = []
        try:
            for line in self.piano_net('scan').splitlines():
                if line.strip():
                    item = json.loads(line)
                    networks.append(dict(ssid=item['ssid'], signal=item.get('signal', 0), secure=item.get('secure', True)))
        except (RuntimeError, ValueError, KeyError, OSError, subprocess.TimeoutExpired) as error:
            self.report(f'Wi-Fi scan failed: {error}')
        return networks

    def connect(self, ssid, psk, proxy):
        typed, proxy = proxy.strip(), PROXY.fullmatch(proxy.strip())
        if typed and not (proxy and 1 <= int(proxy[2]) <= 65535):
            self.send(self.wifi(error='proxy'))
            return
        self.use_proxy(f'http://{proxy[1]}:{int(proxy[2])}' if typed else None)
        self.send(self.wifi(connecting=ssid))
        try:
            self.piano_net('connect', '--', ssid, psk)
        except RuntimeError as error:
            reason = str(error).split()[0] if str(error).split() else 'timeout'
            self.send(self.wifi(error=reason if reason in ('auth', 'dhcp', 'dns', 'timeout') else 'timeout'))
            return
        except subprocess.TimeoutExpired:
            self.send(self.wifi(error='timeout'))
            return
        if typed:
            try:
                socket.create_connection((proxy[1].strip('[]'), int(proxy[2])), timeout=PROXY_TIMEOUT).close()
            except OSError as error:
                self.report(f'HTTP proxy: {error}')
                self.send(self.wifi(error='proxy'))
                return
        # Back from the next screen shows the list, not the connection that has finished.
        self.history[-1] = self.wifi()
        if self.mode == 'check-update':
            self.check_for_update()
            return
        self.send(self.confirm())

    def use_proxy(self, url):
        """Requests of this process and of the programs it starts go through URL, or straight out when it is None."""
        for name in ('http_proxy', 'https_proxy', 'HTTP_PROXY', 'HTTPS_PROXY'):
            if url:
                os.environ[name] = url
            else:
                os.environ.pop(name, None)
        # urlopen keeps the opener, and with it the proxies, it built at its first call.
        urllib.request.install_opener(None)
        self.report(f'HTTP proxy: {url or "none"}')

    def show_check(self, state, version=None, detail=None):
        """The welcome screen with a release check's state; Back to it later shows it without."""
        welcome = self.welcome()
        self.history = [welcome]
        self.send(dict(welcome, update_check=dict(state=state, version=version, detail=detail)), remember=False)

    def check_for_update(self):
        self.show_check('checking')
        self.checking = threading.Thread(target=self.find_release, daemon=True)
        self.checking.start()

    def find_release(self):
        """The release check, in a thread of its own: the buttons work while the network takes its time."""
        latest = failure = None
        try:
            latest = self.latest_release()
        except Exception as error:
            self.report(f'Release check failed: {error}')
            failure = ' '.join(str(error).split())[:300] or type(error).__name__
        self.guarded(self.checked, latest, failure)

    def checked(self, latest, failure):
        if self.checking is not threading.current_thread():   # the user has gone on
            return
        self.checking = None
        own = self.release.get('version')
        if failure:
            self.show_check('error', detail=failure)
        elif latest and parse_version(latest['version']) > (parse_version(own) or ()):
            self.history = [self.welcome()]
            self.mode, self.target_release = 'update-installer', latest
            self.send(self.confirm())
        else:
            self.show_check('up_to_date', version=own)
