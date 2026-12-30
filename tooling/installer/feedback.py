# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# The redaction rules are those of PianoLogSanitizer.swift, from GuangYiDing/OPPO-Pad-Mini-macOS-Release
# c35cf89582a94cb484649b448839ea98672d941d, tools/tablet/OPDTouchControl/OPDLogSanitizer.swift. Changed: in Python, for the installer's log.
"""The error page's 提交反馈: the installation's log, redacted, to the feedback inbox, once, because the user pressed the button."""
import gzip
import io
import ipaddress
import json
import re
import tarfile
import urllib.error
import urllib.request
import uuid

from board import REPO

ENDPOINT = REPO / 'tooling/feedback/endpoint'
MAX_BUNDLE = 3 << 20   # the inbox's
MAX_LOG = 4 << 20
TIMEOUT = 60

VALUE = r'''("(?:\\[^\r\n]|[^"\\\r\n])*(?:"|(?=[\r\n]|\Z))|'(?:\\[^\r\n]|[^'\\\r\n])*(?:'|(?=[\r\n]|\Z))|'''
# Unquoted profile values may contain spaces, commas and semicolons. Stop at the next field or line.
BARE = r'(?![ \t])[^\r\n]+?(?=[,; \t][ \t]?(?:[\w.-]+[=:]|(?:ch|channel|rssi)[ \t]+-?\d)|[\r\n]|\Z))'
OCTET = r'(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)'
RULES = [(re.compile(pattern, re.ASCII), to) for pattern, to in (
    (r'-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----[\s\S]*?(?:-----END [A-Z0-9 ]*PRIVATE KEY-----|\Z)', '<REDACTED_PRIVATE_KEY>'),
    (r'\b(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{20,}\b|\bgithub_pat_[A-Za-z0-9_]{20,}\b', '<REDACTED_TOKEN>'),
    (r'(?i)\b((?:Bearer|Authorization:[ \t]*Basic)[ \t]+)[A-Za-z0-9._~\-+/=]+', r'\1<REDACTED>'),
    (r'\bsk-[A-Za-z0-9_\-]{20,}', '<REDACTED_TOKEN>'),
    (r'''(?i)(["']?\b(?:psk|passphrase|password|passwd|secret|(?:(?:access|refresh|auth|oauth|id|session)[_-]?)?token|api[_-]?key)\b["']?[ \t]*[=:][ \t]*)''' + VALUE + r'(?!<REDACTED>)' + BARE, r'\1<REDACTED>'),
    (r'''(?i)(["']?\b(?:ssid|(?<!piano-wifi-)bssid|ssid_str|network name)\b["']?[ \t]*[=:][ \t]*)''' + VALUE + r'(?!<SSID>)' + BARE, r'\1<SSID>'),
    (r'(\bnetwork \d+: a name )"[^\r\n]*?"(?= \(it does not say its name\)|, bssid|[\r\n]|\Z)', r'\1<SSID>'),
    (r'''(?i)(["']?(?:\b(?:androidboot\.|ro\.(?:boot\.)?)?serial(?:no|[-_ ]?number)?|\bIOPlatformSerialNumber|\bIOPlatformUUID|\bplatform-uuid|\bunique-?chip-?id'''
     r'''|\becid|\bmlb(?:sn|-serial-number)?|\bimei\d?|\bmeid|\boaid|\bcrashReporter[ _-]?Key|\bdeviceIdentifierForVendor)\b["']?[ \t]*(?:[=:]|[ \t](?=[0-9a-f]{8,}\b|(?=[a-z0-9]*\d)[a-z0-9]{8,}\b))[ \t]*)'''
     + VALUE + r'<(?!SERIAL)[^>\r\n]*>|(?!<SERIAL>)[^\s,;}]+)', r'\1<SERIAL>'),
    (r'''(?i)(["']?\bapple[ _-]?(?:id|account)\b["']?[ \t]*[=:][ \t]*)''' + VALUE + r'''(?!<EMAIL>)(?:\+?\d[\d ().-]{6,}\d|[^\s,;}]+))''', r'\1<EMAIL>'),
    (r'''(?i)(["']?\b(?:mac(?:[-_ ]?address)?(?:-wifi\d+)?|wifi-address|bluetooth-address|rom)\b["']?[ \t]*[=:][ \t]*)(?:["'<]?(?:[0-9a-f]{12}|(?:[0-9a-f]{2}[-:]){5}[0-9a-f]{2})["'>]?(?![0-9a-f]))''', r'\1<MAC>'),
    (r'(?<![A-Za-z0-9._%+\-])[A-Za-z0-9._%+\-]+@[A-Za-z0-9.\-]+\.[A-Za-z]{2,}', '<EMAIL>'),
    (r'''(?i)(\b[A-Z]:[\\/]Users[\\/])[^\\/\r\n<>"']+''', r'\1<user>'),
    (r'''(?i)(\\?/Users\\?/)(?!Shared(?![A-Za-z0-9._\-])|<user>)[^\\/\s"'<>:,;)]+(?:(?:[ \t]+[^\\/\s"'<>:,;)]+)+(?=\\?/))?''', r'\1<user>'),
    (r'''(\\?/home\\?/)(?!<user>)[^\\/\s"'<>:,;)]+''', r'\1<user>'),
    (r'(?i)(\bunit[=:][ \t]*|\bXiaomi[- ]Pad[- ]8[- ]Pro[- ]?\(?|\b(?:piano|Mac(?:Book)?)(?:-| ?\())[0-9a-f]{4}(?![0-9A-Za-z])', r'\1<UNIT>'),
    (r'(?<![0-9A-Fa-f:])(?:(?:[0-9A-Fa-f]{2}[-:]){5}[0-9A-Fa-f]{2}|(?:[0-9A-Fa-f]{4}\.){2}[0-9A-Fa-f]{4})(?![0-9A-Fa-f:])', '<MAC>'),
)]
IPV6 = re.compile(r'(?:(?<![\w:.])|(?<=\w:))(?=[0-9A-Fa-f:.]*:)[0-9A-Fa-f:][0-9A-Fa-f:.]*(?:%[A-Za-z0-9._\-]+)?(?![\w:])', re.ASCII)
IPV4 = re.compile(rf'(?<![\d.vV])(?!127\.0\.0\.1(?!\d))(?!0\.0\.0\.0(?!\d)){OCTET}(?:\.{OCTET}){{3}}(?!\d|\.\d)', re.ASCII)
# In every line of a log: replacing these hides what happened and protects no one.
COMMON = {'piano', 'macos', 'mac', 'root', 'admin', 'user', 'guest', 'apple', 'xiaomi', 'local', 'localhost'}


def _ipv6(match):
    bare = match[0].rstrip('.')
    base = bare.split('%')[0]
    try:
        ipaddress.IPv6Address(base)
    except ValueError:
        return match[0]
    return match[0] if base in ('::', '::1') else '<IPV6>' + match[0][len(bare):]


def sanitize(text, known=()):
    """KNOWN: (value, mask) pairs this session was given (account, network, serial number): mask these after whole addresses so a known name cannot split an email."""
    for pattern, to in RULES:
        text = pattern.sub(to, text)
    text = IPV4.sub('<IP>', IPV6.sub(_ipv6, text))
    for value, mask in sorted(known, key=lambda pair: -len(pair[0] or '')):
        value = (value or '').strip()
        if not value or (mask != '<REDACTED>' and (value.lower() in COMMON or len(value) < (3 if value.isascii() else 2))):
            continue
        text = re.sub(rf'(?<![0-9A-Za-z]){re.escape(value)}(?![0-9A-Za-z])', lambda _: mask, text, flags=re.I)
    return text


def endpoint():
    """The inbox's address, or None while there is none."""
    try:
        text = ENDPOINT.read_text().strip()
    except OSError:
        return None
    return text if re.fullmatch(r'https://[A-Za-z0-9.-]+', text) else None


def bundle(log, meta, known=()):
    """(meta, .tar.gz), both redacted. A log too large loses its beginning."""
    # Value by value: in the JSON as a whole, a rule could take a closing quote with it.
    meta = {key: sanitize(value, known) if isinstance(value, str) else [sanitize(item, known) for item in value] for key, value in meta.items()}
    if 'crash_headlines' in meta:
        meta['crash_headlines'] = [' '.join(line.split())[:200] for line in meta['crash_headlines']]
    log, room = sanitize(log, known).encode()[-MAX_LOG:], MAX_LOG
    while True:
        out = io.BytesIO()
        with gzip.GzipFile(fileobj=out, mode='wb', mtime=0) as packed, tarfile.open(fileobj=packed, mode='w', format=tarfile.USTAR_FORMAT) as tar:
            for name, data in (('meta.json', json.dumps(meta, ensure_ascii=False, indent=2).encode()), ('install.log', log[-room:])):
                info = tarfile.TarInfo(name)   # no owner, no time
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
        if out.tell() <= MAX_BUNDLE:
            return meta, out.getvalue()
        room //= 2


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *args):
        return None


def send(url, meta, archive, timeout=TIMEOUT, *, proxies=None):
    """True once the inbox has it. Uses the session's HTTP proxy, as the downloads do."""
    boundary = 'piano-' + uuid.uuid4().hex
    body = b''.join((
        f'--{boundary}\r\nContent-Disposition: form-data; name="meta"\r\n\r\n'.encode(), json.dumps(meta, ensure_ascii=False).encode(),
        f'\r\n--{boundary}\r\nContent-Disposition: form-data; name="bundle"; filename="bundle.tar.gz"\r\nContent-Type: application/gzip\r\n\r\n'.encode(),
        archive, f'\r\n--{boundary}--\r\n'.encode()))
    request = urllib.request.Request(url + '/v1/feedback', data=body, headers={
        'Content-Type': f'multipart/form-data; boundary={boundary}', 'User-Agent': 'piano-installer'})
    opener = urllib.request.build_opener(urllib.request.ProxyHandler(proxies), _NoRedirect)
    try:
        response = opener.open(request, timeout=timeout)
    except urllib.error.HTTPError as error:
        error.close()
        return False
    with response:
        # A hotel's login page also answers 200.
        return json.loads(response.read(4096)).get('ok') is True
