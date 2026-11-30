#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The known-set helper (tooling/firmware/fwsets.py) against the two committed sets (firmware/known-sets/).

  - load() by short name and full id, unknown id raises FwSetError;
  - matches()/matches_prefix() exact accept for every row a driver or build gate pins, in both sets;
  - a fabricated (size, sha256) refuses: matches/matches_prefix false, find() None for an absent name;
  - active_set() honours PIANO_FWSET (default os3, also for the empty value);
  - cross-check: the os3 rows carry, by value, the repository's own compile-time pins (public in the repo:
    package/PianoAudio/AudioSha256.c, package/PianoA830/board/piano-gpu-firmware.json, package/PianoWifi/WifiHw.h
    kAmssStockSha256 and its BHI prefix, package/PianoVideo/VideoFirmware.h, package/PianoTouch/UPSTREAM,
    package/PianoKeyboard/UPSTREAM); the os4 rows carry OS4.0.5's own verdicts (firmware/known-sets/README.md:
    fs19xx.fsm, the GPU GMU, the touch panels and the keyboard MCU are byte-identical to OS3; sqe/aqe are the larger
    13T-sized images, vpu35_4v.mbn is larger, amss20.bin changed with its first 512 KiB).
"""
import os
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import fwsets  # noqa: E402

# The OS3.0.303.0 compile-time pins: name -> (bytes, sha256). Hardcoded here because they are public in the repository.
OS3_PINS = {
    'fs19xx.fsm': (4348, 'ab060b8476065bd789f327f7f8e724a2e17d94e93a85e2e8aa4b4954ce88b90e'),
    'gen80000_gmu.bin': (88896, '1ad8175e6cd01ea76c64d20b83600038c52dd29844b48d57b11b769b038863a5'),
    'gen80000_sqe.fw': (111476, '30ee3301534f95799d4afaf73864f3c369baa5a5dea8481e7f0cb8cc941f396c'),
    'gen80000_aqe.fw': (25044, '67562ad5baae3a133c92a6e48a9d1b1a9a867fe2f85b49324e244e963f3b89c5'),
    'vpu35_4v.mbn': (2409160, '95c5882f9b66b93ad2635604b7db563cc310481e017fa6b82e0ce6cbb9eae01b'),
    'novatek_nt36532_piano_fw_boe.bin': (245760, 'b7999389d49decb14019e24ce68c6fbb0a388e26391b9b0ab913e285c5e44c6b'),
    'novatek_nt36532_piano_fw_csot.bin': (245760, '14b30bb7799d273f6c5d967376694c2cbd3056f3939135ceda70ebec64abfa7a'),
    'MCU_Upgrade.bin': (83436, 'c03d6b650cb85a983359c6686d831875df10ee1206fd31afc1403baefeb7e407'),
    'amss20.bin': (6930496, '02bbc028f73229c96ccede7474b230d39d2186dc5d9db7737f69381b8dd33cac'),
}
OS3_AMSS_PREFIX = (524288, 'c0e4bb917b2979f57790922860aa01a52ca7772db62e0f9597e0bd56ff79d708')

# OS4.0.5: the same driver rows, with the rows the README's table says changed replaced by OS4's own identities;
# the rest (fs19xx.fsm, gmu, touch boe/csot, MCU_Upgrade.bin) are byte-identical to OS3.
OS4_EXPECTED = dict(OS3_PINS)
OS4_EXPECTED.update({
    'gen80000_sqe.fw': (111892, '9c8f009bea112d7c06dd2ccb67e889999459e53b92f0f4859f5ea0db067ad6b5'),
    'gen80000_aqe.fw': (25340, 'f04cb97e1e629b9003a26c5670b8f7e5b7bfeca95d35b2abd581fd8672efed20'),
    'vpu35_4v.mbn': (2413256, 'e70e9e88dee9c6c76d9f19c33ba09560e11ce194cf772a41d951e5f739d4b5ee'),
    'amss20.bin': (6930496, '90e365a5371c7fb698943e45a0b26e60edbba17d4e9f1e5bf9fdc673538a97fc'),
})
OS4_AMSS_PREFIX = (524288, 'fd913b3ef49e52894c05861173a268c997db25e81ebcae4d98f3b39a388c24fe')


class TestFwSets(unittest.TestCase):
    def test_load_short_and_full_ids(self):
        self.assertEqual(fwsets.load('os3')['id'], 'os3.0.303')
        self.assertEqual(fwsets.load('os4')['id'], 'os4.0.5')
        self.assertEqual(fwsets.load('os3.0.303')['short_name'], 'os3')
        self.assertEqual(fwsets.load('os4.0.5')['short_name'], 'os4')

    def test_unknown_set_raises(self):
        with self.assertRaises(fwsets.FwSetError):
            fwsets.load('os9')

    def test_os3_rows_accept_the_pins(self):
        s = fwsets.load('os3')
        for name, (size, sha) in OS3_PINS.items():
            row = fwsets.find(s, name)
            self.assertIsNotNone(row, name)
            self.assertTrue(fwsets.matches(row, size, sha), name)
        self.assertTrue(fwsets.matches_prefix(fwsets.find(s, 'amss20.bin'), *OS3_AMSS_PREFIX))

    def test_os4_rows_accept_the_expected_identities(self):
        s = fwsets.load('os4')
        for name, (size, sha) in OS4_EXPECTED.items():
            row = fwsets.find(s, name)
            self.assertIsNotNone(row, name)
            self.assertTrue(fwsets.matches(row, size, sha), name)
        self.assertTrue(fwsets.matches_prefix(fwsets.find(s, 'amss20.bin'), *OS4_AMSS_PREFIX))

    def test_unknown_hash_refuses(self):
        s = fwsets.load('os3')
        row = fwsets.find(s, 'fs19xx.fsm')
        self.assertFalse(fwsets.matches(row, 4348, 'a' * 64))          # fabricated sha256
        self.assertFalse(fwsets.matches(row, 4347, row['sha256']))     # fabricated size
        self.assertFalse(fwsets.matches(None, 4348, row['sha256']))    # no row at all
        self.assertFalse(fwsets.matches_prefix(fwsets.find(s, 'amss20.bin'), 524288, 'b' * 64))
        self.assertFalse(fwsets.matches_prefix(fwsets.find(s, 'fs19xx.fsm'), *OS3_AMSS_PREFIX))  # a row without a prefix
        self.assertIsNone(fwsets.find(s, 'no-such-file.bin'))
        # the OS3 pin that OS4.0.5 no longer ships (the larger 13T-sized image replaced it) misses on os4
        s4 = fwsets.load('os4')
        self.assertFalse(fwsets.matches(fwsets.find(s4, 'gen80000_sqe.fw'), *OS3_PINS['gen80000_sqe.fw']))
        self.assertFalse(fwsets.matches(fwsets.find(s4, 'vpu35_4v.mbn'), *OS3_PINS['vpu35_4v.mbn']))
        self.assertFalse(fwsets.matches(fwsets.find(s4, 'amss20.bin'), *OS3_PINS['amss20.bin']))
        self.assertFalse(fwsets.matches_prefix(fwsets.find(s4, 'amss20.bin'), *OS3_AMSS_PREFIX))

    def test_active_set_default_and_override(self):
        saved = os.environ.pop('PIANO_FWSET', None)
        try:
            self.assertEqual(fwsets.active_set()['id'], 'os3.0.303')          # default os3
            os.environ['PIANO_FWSET'] = 'os4'
            self.assertEqual(fwsets.active_set()['id'], 'os4.0.5')            # env override, short name
            os.environ['PIANO_FWSET'] = 'os4.0.5'
            self.assertEqual(fwsets.active_set()['id'], 'os4.0.5')            # env override, full id
            os.environ['PIANO_FWSET'] = ''                                    # empty: the default
            self.assertEqual(fwsets.active_set()['id'], 'os3.0.303')
            self.assertEqual(fwsets.active_set('os4')['id'], 'os4.0.5')       # the env argument directly
        finally:
            if saved is None:
                os.environ.pop('PIANO_FWSET', None)
            else:
                os.environ['PIANO_FWSET'] = saved

    def test_os3_rows_equal_the_compile_time_pins(self):
        """Cross-check (values are public in the repo): the os3 set's rows are, byte for byte, the pins."""
        s = fwsets.load('os3')
        for name, (size, sha) in OS3_PINS.items():
            row = fwsets.find(s, name)
            self.assertEqual((row['bytes'], row['sha256']), (size, sha), name)
        amss = fwsets.find(s, 'amss20.bin')
        self.assertEqual((amss['prefix_bytes'], amss['prefix_sha256']), OS3_AMSS_PREFIX)


if __name__ == '__main__':
    unittest.main()
