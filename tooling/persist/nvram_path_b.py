"""Stage the optional DarwinBoot/NVRAM binding in an ESP payload's chosen node."""

import hashlib
import struct

PROP = 'piano-nvram-path-b'
MAGIC = b'PNVRMAP1'
BIND_BYTES = 96
HANDOFF_BYTES = 120
KC_MARKER = b'NativeUfs: Path B NVRAM controller registered\n'


def stage(boot_args, adt, binding, seed, store, args, kc, *, prior=b''):
    """Attach a provisioned binding, or carry forward a compatible base ADT."""
    if binding is None and PROP.encode() not in adt and PROP.encode() not in prior:
        return adt, None
    root = boot_args.load(adt)
    props = boot_args.chosen(root)[0]
    existing = [p[2] for p in props if p[0] == PROP]
    if not existing and PROP.encode() in prior:
        existing = [p[2] for p in boot_args.chosen(boot_args.load(prior))[0] if p[0] == PROP]
    props[:] = [p for p in props if p[0] != PROP]
    raw = binding.read_bytes() if binding is not None else (
        existing[0][:BIND_BYTES] if len(existing) == 1 and len(existing[0]) == HANDOFF_BYTES else b'')
    named = dict(word.split('=', 1) for word in args if '=' in word)
    valid_binding = len(raw) == BIND_BYTES and raw[:8] == MAGIC and all(
        any(raw[a:b]) for a, b in ((8, 24), (24, 40), (40, 72)))
    if valid_binding:
        lba, pages = struct.unpack_from('<QQ', raw, 72)
    else:
        lba = pages = 0
    valid = (valid_binding and store.get('partition') in ('linux_data', 'macos_data') and
             store.get('first_lba') == lba and seed['pages'] == pages and
             named.get('data-persist') == '2' and
             named.get('native-ufs-root') == '1' and named.get('native-ufs-probe', '0') == '0' and
             named.get('native-ufs-root-part') != store.get('partition') and
             all(named.get(k, '0') == '0' for k in ('data-store-replace', 'sheng-data-reset')) and
             KC_MARKER in (kc if isinstance(kc, bytes) else kc.read_bytes()))
    geometry = {p[0]: p[2] for p in props}
    valid = (valid and geometry.get('nvram-bank-size') == struct.pack('<I', 8192) and
             geometry.get('nvram-bank-count') == struct.pack('<I', 1) and
             len(geometry.get('nvram-proxy-data', b'')) == 8192)
    if not valid:
        if binding is not None:
            raise SystemExit('NVRAM binding requires the matching read-write Data store, CHRP proxy and Path B kernel collection')
        return boot_args.serialize(root), None
    needs_flattened = seed['identity_sha256'] != raw[40:72].hex()
    # An alternate seed may only resume a self-contained store. The loader
    # checks the live Data header flag before reading the NVRAM slots.
    payload = raw.ljust(HANDOFF_BYTES - 1, b'\0') + bytes([needs_flattened])
    props.append([PROP, HANDOFF_BYTES, payload, None])
    return boot_args.serialize(root), {'binding_sha256': hashlib.sha256(raw).hexdigest(),
                                       'region_blocks': 8, 'data_first_lba': lba,
                                       'requires_self_contained_data': needs_flattened}
