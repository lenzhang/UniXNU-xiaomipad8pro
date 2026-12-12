"""Stage the optional DarwinBoot/NVRAM binding in an ESP payload's chosen node."""

import hashlib
import struct

PROP = 'piano-nvram-path-b'
MAGIC = b'PNVRMAP1'
BIND_BYTES = 96
HANDOFF_BYTES = 120
KC_MARKER = b'NativeUfs: Path B NVRAM controller registered\n'


def resumes_store(args, store, *, qualifying=False):
    """Mirror the loader's owner/extent checks for explicit and GPT-derived boots."""
    named = {}
    for word in args:
        key, sep, value = word.partition('=')
        if key == 'data-persist' and value != '2':
            return False
        named[key] = value if sep else '1'
    pool = named.get('native-ufs-pool-only') == '1'
    root = named.get('native-ufs-root-part')
    part = named.get('data-store-part', 'macos_data' if pool or root == 'macos_root' else None)
    if part not in ('linux_data', 'macos_data') or part != store.get('partition') or part == root or (pool and root is not None):
        return False
    lba = named.get('data-store-lba', '0')
    reserve = named.get('log-reserve', '1024')
    if not all(v.isascii() and v.isdecimal() for v in (lba, reserve)):
        return False
    return (named.get('data-persist') == '2' and named.get('native-ufs-root') == '1' and
            all(named.get(k, '0') == '0' for k in ('native-ufs-probe', 'data-store-replace', 'sheng-data-reset')) and
            (not qualifying or named.get('data-store-flatten', '0') == '0') and
            int(lba) in (0, store.get('first_lba')) and
            ('reserve_blocks' not in store or int(reserve) * 256 == store['reserve_blocks']))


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
    valid_binding = len(raw) == BIND_BYTES and raw[:8] == MAGIC and all(
        any(raw[a:b]) for a, b in ((8, 24), (24, 40), (40, 72)))
    if valid_binding:
        lba, pages = struct.unpack_from('<QQ', raw, 72)
    else:
        lba = pages = 0
    valid = (valid_binding and 1 < lba <= 0xffffffff and 0 < pages <= 0xffffffff and
             store.get('first_lba') == lba and seed['pages'] == pages and resumes_store(args, store) and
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
