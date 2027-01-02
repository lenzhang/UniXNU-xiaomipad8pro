# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/setup_server.py (Wi-Fi, proxy, release
# check) and tools/installer/tablet.py (latest_release).
# Changed: a part of the server of its own, this repository's releases and version numbers.
"""The network of the installation environment as the touch interface sees it: the Wi-Fi screen over piano-net, the HTTP proxy typed on
it, which carries every request of the session, and the check for a newer release. network.Network is a base of the server
(setup_server.Server), which has the screens (send, history, current, welcome, confirm), the log (report) and the mode."""
import http.client
import json
import os
import re
import socket
import subprocess
import threading
import urllib.request

import progress
import transfer

REPO_SLUG = 'lenzhang/UniXNU-xiaomipad8pro'
RELEASES_API = f'https://api.github.com/repos/{REPO_SLUG}/releases'
RELEASE_DOWNLOAD_BASE = f'https://github.com/{REPO_SLUG}/releases/download'
RELEASES_LATEST_HTML = f'https://github.com/{REPO_SLUG}/releases/latest'
RAW_MAIN_VERSION = f'https://raw.githubusercontent.com/{REPO_SLUG}/main/VERSION'
# Linux sends a SYN at 0, 1, 3 and 7 s (initial RTO 1 s, RFC 6298 2.1, doubled each time): four tries.
RELEASE_TIMEOUT = 15
DIRECT_API_TIMEOUT = 5
MIRROR_PROBE_TIMEOUT = 10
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


def _open_candidate(url, idx, timeout, headers=None, follow_redirects=True):
    hdrs = {'User-Agent': 'piano-installer'}
    if headers:
        hdrs.update(headers)
    req = urllib.request.Request(url, headers=hdrs)
    handlers = []
    if idx > 0 and transfer._has_proxy():
        handlers.append(urllib.request.ProxyHandler({}))
    if not follow_redirects:
        class _NoRedirect(urllib.request.HTTPRedirectHandler):
            def redirect_request(self, req, fp, code, msg, hdrs, newurl):
                return None
        handlers.append(_NoRedirect())
    opener = urllib.request.build_opener(*handlers) if handlers else None
    return opener.open(req, timeout=timeout) if opener else urllib.request.urlopen(req, timeout=timeout)


def _fetch_text_with_mirrors(url, limit=256 << 10, headers=None, mirrors=True):
    has_proxy = transfer._has_proxy()
    candidates = transfer.mirror_urls(url, allow_mirrors=mirrors)
    last_err = None
    for idx, candidate in enumerate(candidates):
        timeout = (RELEASE_TIMEOUT if has_proxy else DIRECT_API_TIMEOUT) if idx == 0 else MIRROR_PROBE_TIMEOUT
        try:
            with _open_candidate(candidate, idx, timeout, headers) as resp:
                return resp.read(limit).decode('utf-8', 'replace')
        except OSError as err:
            last_err = err
    if last_err is not None:
        raise last_err
    return None


def _from_github(url, limit=256 << 10, headers=None):
    """The text at URL from GitHub itself and no mirror, or None."""
    try:
        return _fetch_text_with_mirrors(url, limit, headers, mirrors=False)
    except (OSError, ValueError, http.client.HTTPException) as error:
        print(f'GitHub gave no {str(url).rsplit("/", 1)[-1]}: {type(error).__name__}', flush=True)
        return None


def github_sums(url):
    """{file: SHA-256} of the release that the file at URL belongs to, from GitHub itself: the release's list or, where the server of the
    files cannot be reached, the digests GitHub's API has of them. {} when neither answers."""
    release = re.match(r'https://github[.]com/([^/]+/[^/]+)/releases/download/([^/]+)/', str(url))
    if not release:
        return {}
    if sums := transfer.parse_sha256sums(_from_github(release[0] + 'PREBUILT-SHA256SUMS') or ''):
        return sums
    try:
        assets = json.loads(_from_github(f'https://api.github.com/repos/{release[1]}/releases/tags/{release[2]}', 4 << 20) or '{}')['assets']
        return {asset['name']: asset['digest'].removeprefix('sha256:') for asset in assets if str(asset.get('digest')).startswith('sha256:')}
    except (ValueError, KeyError, TypeError, AttributeError):
        return {}


def release_sums(url):
    """github_sums(); where GitHub does not answer the list a mirror has, which an update takes too; {} without any."""
    if not re.match(r'https?://', str(url)):
        return {}
    if sums := github_sums(url):
        return sums
    try:
        return transfer.parse_sha256sums(_fetch_text_with_mirrors(str(url).rsplit('/', 1)[0] + '/PREBUILT-SHA256SUMS') or '')
    except (OSError, ValueError, http.client.HTTPException) as error:
        print(f'The list of the release\'s files could not be read: {type(error).__name__}', flush=True)
        return {}


def released_initramfs(url):
    """SHA-256 of the initramfs in the installer.img at URL, from the command line in its first page, GitHub's before a mirror's; None where
    that cannot be read."""
    if not re.match(r'https?://', str(url)):
        return None
    first = dict(limit=4096, headers={'Range': 'bytes=0-4095'})
    try:
        page = _from_github(url, **first) or _fetch_text_with_mirrors(url, **first) or ''
    except (OSError, ValueError, http.client.HTTPException) as error:
        print(f'The release\'s installer.img could not be read: {type(error).__name__}', flush=True)
        return None
    found = re.search(r'piano[.]initrd_sha256=([0-9a-f]{64})', page) if page.startswith('ANDROID!') else None
    return found and found[1]


def _probe_redirect_tag():
    """Probe /releases/latest HTTP 302 Location (direct + mirrors) for non-prerelease tags."""
    has_proxy = transfer._has_proxy()
    for idx, candidate in enumerate(transfer.mirror_urls(RELEASES_LATEST_HTML, allow_mirrors=True)):
        timeout = (RELEASE_TIMEOUT if has_proxy else DIRECT_API_TIMEOUT) if idx == 0 else MIRROR_PROBE_TIMEOUT
        location = ''
        try:
            with _open_candidate(candidate, idx, timeout, follow_redirects=False) as resp:
                location = resp.headers.get('Location') or resp.geturl() or ''
        except urllib.error.HTTPError as err:
            if err.code in (301, 302, 303, 307, 308):
                location = err.headers.get('Location') or ''
        except OSError:
            continue
        match = re.search(r'/releases/tag/([vV]?\d+\.\d+\.\d+(?:-(?:dp\d+|rc(?:\.?\d+)?))?)\b', location)
        if match and parse_version(match.group(1)):
            return match.group(1).lstrip('vV')
    return None


def _latest_release_via_mirrors():
    """Fallback release discovery when api.github.com is unreachable without a proxy in mainland China."""
    discovered = []
    redirect_ver = _probe_redirect_tag()
    if redirect_ver:
        discovered.append(redirect_ver)
    try:
        raw_ver = (_fetch_text_with_mirrors(RAW_MAIN_VERSION) or '').strip().lstrip('vV')
        if parse_version(raw_ver) and raw_ver not in discovered:
            discovered.append(raw_ver)
    except OSError:
        pass
    discovered.sort(key=lambda v: parse_version(v) or (), reverse=True)
    for ver in discovered:
        sums_url = f'{RELEASE_DOWNLOAD_BASE}/v{ver}/PREBUILT-SHA256SUMS'
        image_url = f'{RELEASE_DOWNLOAD_BASE}/v{ver}/installer.img'
        try:
            sums_text = _fetch_text_with_mirrors(sums_url) or ''
        except OSError:
            continue
        parsed_sums = transfer.parse_sha256sums(sums_text)
        if 'installer.img' in parsed_sums and 'prebuilt-manifest.json' in parsed_sums:
            return dict(version=ver, tag=f'v{ver}', sums_url=sums_url, image_url=image_url)
    return None


def latest_release(releases_url=RELEASES_API):
    """Newest non-draft release from the GitHub Releases list (all releases are pre-releases, so /releases/latest
    skips them) that publishes both PREBUILT-SHA256SUMS and installer.img, or mirror-verified fallback when
    api.github.com is unreachable without a proxy."""
    api_timeout = RELEASE_TIMEOUT if (releases_url != RELEASES_API or transfer._has_proxy()) else DIRECT_API_TIMEOUT
    request = urllib.request.Request(
        releases_url,
        headers={'Accept': 'application/vnd.github+json', 'User-Agent': 'piano-installer'},
    )
    entries = None
    api_error = None
    try:
        with urllib.request.urlopen(request, timeout=api_timeout) as response:
            entries = json.loads(response.read().decode('utf-8'))
    except (OSError, ValueError) as err:
        if releases_url != RELEASES_API:
            raise
        api_error = err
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
    if best:
        return best[1]
    if api_error is not None and releases_url == RELEASES_API:
        fallback = _latest_release_via_mirrors()
        if fallback is not None:
            return fallback
    if api_error is not None:
        raise api_error
    return None


class Network:
    net = 'piano-net'
    latest_release = staticmethod(latest_release)
    waiting = None   # setup_server.Server's: the page whose report waits for a network
    checking = None   # the thread of the release check the welcome screen waits for
    target_release = None   # what that check found, once the user has asked for it
    last_wifi = None   # {ssid, psk, proxy} connected in this session, for one-shot handoff across update-installer reboot

    def download_bytes(self):
        if self.mode in ('check-update', 'update-installer'):
            return progress.INSTALLER_DOWNLOAD_BYTES
        if self.mode == 'update' and not self.change:
            missing = self.cache_check('missing_bytes', sizes={**(self.release.get('archive_sizes') or {}), 'installer.img': progress.INSTALLER_DOWNLOAD_BYTES})
            if missing:
                return missing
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
        except (RuntimeError, ValueError, AttributeError, subprocess.TimeoutExpired):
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

        def failed(error):   # the download must not go through a proxy that is no longer on the screen
            self.use_proxy(None)
            self.send(self.wifi(error=error))
        self.send(self.wifi(connecting=ssid))
        try:
            self.piano_net('connect', '--', ssid, psk)
        except RuntimeError as error:
            reason = str(error).split()[0] if str(error).split() else 'timeout'
            return failed(reason if reason in ('auth', 'dhcp', 'dns', 'timeout') else 'timeout')
        except subprocess.TimeoutExpired:
            return failed('timeout')
        if typed:
            try:
                socket.create_connection((proxy[1].strip('[]'), int(proxy[2])), timeout=PROXY_TIMEOUT).close()
            except OSError as error:
                self.report(f'HTTP proxy: {error}')
                return failed('proxy')
        self.last_wifi = dict(ssid=ssid, psk=psk, proxy=typed)
        # Back from the next screen shows the list, not the connection that has finished.
        self.history[-1] = self.wifi()
        if self.waiting:
            self.send_waiting()
            return
        if self.mode == 'check-update':
            self.check_for_update()
            return
        self.send(self.confirm())

    def reconnect_saved_wifi(self, saved):
        """Silently restore Wi-Fi and optional HTTP proxy from a one-shot update-installer handoff record."""
        if not isinstance(saved, dict) or not saved.get('ssid'):
            return False
        ssid = str(saved['ssid'])
        psk = str(saved.get('psk') or '')
        typed = str(saved.get('proxy') or '').strip()
        proxy = PROXY.fullmatch(typed)
        if typed and not (proxy and 1 <= int(proxy[2]) <= 65535):
            typed, proxy = '', None
        self.use_proxy(f'http://{proxy[1]}:{int(proxy[2])}' if proxy else None)
        try:
            self.piano_net('connect', '--', ssid, psk)
            if proxy:
                socket.create_connection((proxy[1].strip('[]'), int(proxy[2])), timeout=PROXY_TIMEOUT).close()
        except (RuntimeError, OSError, subprocess.TimeoutExpired) as error:
            # TimeoutExpired includes the connect command with the saved SSID and password.
            self.report(f'Auto-reconnect Wi-Fi failed: {type(error).__name__}')
            self.use_proxy(None)
            return False
        self.last_wifi = dict(ssid=ssid, psk=psk, proxy=typed)
        return True

    def use_proxy(self, url):
        """Requests of this process and of the programs it starts go through URL, or straight out when it is None."""
        for name in ('http_proxy', 'https_proxy', 'HTTP_PROXY', 'HTTPS_PROXY'):
            if url:
                os.environ[name] = url
            else:
                os.environ.pop(name, None)
        # urlopen keeps the opener, and with it the proxies, it built at its first call.
        urllib.request.install_opener(None)
        transfer.reset_sticky_mirrors()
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
