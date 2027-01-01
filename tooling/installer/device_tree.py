# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The device tree macOS starts with (kernel.macho.adt), made on the tablet from the release's: its placeholders get this tablet's
identity, and the UUIDs name the volumes of its system disk. The donor's loader does the same at each start, from IDENTITY.BIN and
BOOT.BIN; this repository's loader reads one finished tree beside the kernel."""
import os
import re
import sys

from board import REPO
import identity

sys.path.insert(0, str(REPO / 'tooling/adt'))
import boot_args  # noqa: E402

UUID = re.compile(rb'[0-9A-F]{8}(-[0-9A-F]{4}){3}-[0-9A-F]{12}')
INTERNAL = 'internal-use-only-unit'   # of /chosen: with it, a system may be Apple-internal (lp-sip0 bit 4)
SEED = 'random-seed'   # of /chosen: what XNU's random numbers start from
SLOTS = ('PackedRAMDisk', 'TrustCache')   # of /chosen/memory-map: the files beside the kernel, scratch-data.img and .trustcache
_MAC = {'serial-number': 'serial-number', 'mlb-serial-number': 'mlb-serial-number'}   # of the root node: identity key


def _name(node):
    return next((p[2].rstrip(b'\0').decode('ascii', 'replace') for p in node[0] if p[0] == 'name'), None)


def child(node, name):
    found = [c for c in node[1] if _name(c) == name]
    return found[0] if len(found) == 1 else None


def get(node, name):
    return next((p[2] for p in node[0] if p[0] == name), None)


def put(node, name, value):
    """Give NODE's property NAME this VALUE, adding it when it has none."""
    if len(name) >= 32:
        raise ValueError(f'{name}: a property name has at most 31 characters')
    for prop in node[0]:
        if prop[0] == name:
            prop[1], prop[2] = len(value), value
            return
    node[0].append([name, len(value), value, None])


def _load(data):
    try:
        root = boot_args.load(data)
        return root, boot_args.chosen(root)
    except SystemExit as error:
        raise ValueError(str(error)) from None


def personalise(template, values, hw_serial, boot):
    """TEMPLATE, a release's device tree, for this tablet: VALUES its identity (identity.load), HW_SERIAL its bootloader's serial
    number, BOOT the volumes the kernel looks for (tooling/persist/volumes/build_volumes.py boot_properties)."""
    root, chosen = _load(template)
    for prop, key in _MAC.items():
        put(root, prop, values[key].encode() + b'\0')
    put(chosen, 'piano-unit-rom', values['rom'].encode() + b'\0')
    put(chosen, 'piano-hw-serial', hw_serial.lower().encode() + b'\0')
    if len(get(chosen, 'unique-chip-id') or b'') != 8:
        raise ValueError('the release\'s device tree has no place for a chip identity')
    put(chosen, 'unique-chip-id', bytes.fromhex(values[identity.CHIP]))
    put(chosen, 'mac-address-wifi0', bytes.fromhex(values[identity.WIFI]))
    put(chosen, SEED, os.urandom(256))
    arm_io = child(root, 'arm-io')
    if arm_io is None:
        raise ValueError('the release\'s device tree has no /arm-io')
    radio = child(arm_io, 'piano-bt')
    if radio is None:
        radio = [[['name', 9, b'piano-bt\0', None]], []]
        arm_io[1].append(radio)
    put(radio, 'bt-address', bytes.fromhex(values[identity.BLUETOOTH]))
    # The root volume is matched by a property list with its UUID; Preboot is named by its own.
    matching = get(chosen, 'root-matching')
    if not matching or len(UUID.findall(matching)) != 1:
        raise ValueError('the release\'s device tree does not name one root volume')
    put(chosen, 'root-matching', UUID.sub(boot['root_match_volume_uuid'].encode(), matching))
    for name in ('boot-uuid', 'owner-preboot-uuid'):
        put(chosen, name, boot[name].encode() + b'\0')
    chosen[0][:] = [p for p in chosen[0] if p[0] != 'owner-systemos-uuid']
    data = boot_args.serialize(root)
    if boot_args.sets(data) != boot_args.sets(template):
        raise ValueError('the device tree\'s kernel arguments changed')
    return data


def with_release(data, template):
    """DATA, the device tree of a macOS that is kept (adopted.System), with what the release's TEMPLATE decides for every tablet: /product,
    the names macOS shows and what it draws for this display, and what the system may do (/chosen/asmb lp-sip0, and whether it is one of
    Apple's own, internal-use-only-unit, W-530). Nothing of one tablet is in these, and no other part of an update brings them."""
    root, chosen = _load(data)
    release, release_chosen = _load(template)
    old, new = child(root, 'product'), child(release, 'product')
    changed = old is not None and new is not None
    if changed:
        old[:] = new
    asmb, policy = child(chosen, 'asmb'), child(release_chosen, 'asmb')
    allowed = policy and get(policy, 'lp-sip0')
    if asmb and allowed:
        put(asmb, 'lp-sip0', allowed)
        if get(release_chosen, INTERNAL) is None:
            chosen[0][:] = [p for p in chosen[0] if p[0] != INTERNAL]
        changed = True
    return boot_args.serialize(root) if changed else data


def blank(data):
    """The device tree DATA as a release has it: no tablet's values, and no volumes."""
    root, chosen = _load(data)
    for node, name, value in ((root, 'serial-number', b'PLACEHOLDER\0'), (root, 'mlb-serial-number', b'PLACEHOLDER\0'),
                              (chosen, 'piano-unit-rom', b'\0'), (chosen, 'piano-hw-serial', b'\0'), (chosen, 'unique-chip-id', bytes(8)),
                              (chosen, 'mac-address-wifi0', bytes(6)), (chosen, SEED, bytes(256)), (chosen, 'boot-uuid', b'\0'), (chosen, 'owner-preboot-uuid', b'\0')):
        put(node, name, value)
    arm_io = child(root, 'arm-io')
    radio = child(arm_io, 'piano-bt') if arm_io else None
    if radio:
        put(radio, 'bt-address', bytes(6))
    matching = get(chosen, 'root-matching') or b''
    if len(UUID.findall(matching)) != 1:
        raise ValueError('the device tree does not name one root volume')
    put(chosen, 'root-matching', UUID.sub(b'00000000-0000-0000-0000-000000000000', matching))
    chosen[0][:] = [p for p in chosen[0] if p[0] != 'owner-systemos-uuid']
    return boot_args.serialize(root)


def slot_problems(data):
    """What keeps the loader from starting macOS with the device tree DATA: it refuses a file without its slot, and a slot without its file."""
    memory = child(_load(data)[1], 'memory-map')
    names = {prop[0] for prop in memory[0]} if memory else set()
    return [f'the device tree has no {name} slot' for name in SLOTS if name not in names] + \
        ['the device tree has a GpuAddon slot, which is a RAM test\'s'] * ('GpuAddon' in names)


def installed_identity(data):
    """The identity file for a tablet this repository's other tools installed, from the device tree DATA it starts macOS with: its
    Apple state is tied to these values. None when the tree carries none of its own. A tree still on the build's shared
    default unique-chip-id is migrated: a fresh per-unit chip identity and the ROM aligned to its Wi-Fi address.
    identity.adopt() decides what else of it stays."""
    root, chosen = _load(data)
    text = lambda node, name: (get(node, name) or b'').rstrip(b'\0').decode('ascii', 'replace')  # noqa: E731
    arm_io = child(root, 'arm-io')
    radio = child(arm_io, 'piano-bt') if arm_io else None
    chip = get(chosen, 'unique-chip-id') or b''
    wifi = (get(chosen, 'mac-address-wifi0') or b'').hex()
    values = {'serial-number': text(root, 'serial-number'), 'mlb-serial-number': text(root, 'mlb-serial-number'),
              'rom': text(chosen, 'piano-unit-rom'), identity.CHIP: chip.hex(), identity.WIFI: wifi,
              identity.BLUETOOTH: (get(radio, 'bt-address') or b'').hex() if radio else identity.random_address(),
              'platform-uuid': identity.unit_identity.generate()['platform-uuid']}   # read by nothing (docs/identity.md section 10)
    default = int(identity.unit_identity.DEFAULT_ECID, 16)
    if len(chip) == 8 and (int.from_bytes(chip, 'little') == default or int.from_bytes(chip, 'big') == default):
        values[identity.CHIP] = identity.random_chip()
        if identity._address_ok(wifi):
            values['rom'] = wifi
    try:
        identity.parse(identity.text(values))
    except ValueError:
        return None
    return identity.text(values)
