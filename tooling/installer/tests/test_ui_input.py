#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tooling/installer/ui/input_map.h and main.c fallback scanners (tablet buttons & USB mouse)."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
UI = HERE.parent / 'ui'

HARNESS_C = r'''
#include <assert.h>
#include <stdio.h>
#include "input_map.h"

#define LV_PREV  18
#define LV_NEXT  17
#define LV_ENTER 10

static void set_bit(unsigned long *arr, unsigned bit)
{
    arr[bit / (8 * sizeof(unsigned long))] |= 1UL << (bit % (8 * sizeof(unsigned long)));
}

static void test_classification(void)
{
    unsigned long keys[EV_LONGS(KEY_MAX)] = { 0 };
    unsigned long rel[EV_LONGS(REL_MAX)] = { 0 };
    unsigned long abs_b[EV_LONGS(ABS_MAX)] = { 0 };

    /* 1) gpio-keys: Volume Up + Volume Down, no KEY_A */
    set_bit(keys, KEY_VOLUMEUP);
    set_bit(keys, KEY_VOLUMEDOWN);
    assert(!input_is_full_kbd(keys));
    assert(input_is_tablet_keys(keys));

    /* 2) pm8941_pwrkey: KEY_POWER only, no KEY_A */
    memset(keys, 0, sizeof keys);
    set_bit(keys, KEY_POWER);
    assert(!input_is_full_kbd(keys));
    assert(input_is_tablet_keys(keys));

    /* 3) Full USB/Pogo keyboard (even with media volume keys): full_kbd ONLY, never tablet_keys */
    set_bit(keys, KEY_A);
    set_bit(keys, KEY_ENTER);
    set_bit(keys, KEY_VOLUMEUP);
    assert(input_is_full_kbd(keys));
    assert(!input_is_tablet_keys(keys));

    /* 4) USB mouse: REL_X + REL_Y + BTN_LEFT without ABS_MT_POSITION_X */
    memset(keys, 0, sizeof keys);
    set_bit(rel, REL_X);
    set_bit(rel, REL_Y);
    set_bit(keys, BTN_LEFT);
    assert(input_is_rel_mouse(rel, keys, abs_b));

    /* 5) Multitouch panel with ABS_MT_POSITION_X is excluded from mouse_scan */
    set_bit(abs_b, ABS_MT_POSITION_X);
    assert(!input_is_rel_mouse(rel, keys, abs_b));
}

static void test_tablet_buttons(void)
{
    btn_state_t st;
    uint32_t k = 0;
    int pressed = 0, more = 0;

    btn_state_reset(&st);
    /* Volume Up -> LV_PREV press then release */
    btn_feed_key(&st, KEY_VOLUMEUP, 1, LV_PREV, LV_NEXT, LV_ENTER);
    btn_feed_key(&st, KEY_VOLUMEUP, 0, LV_PREV, LV_NEXT, LV_ENTER);
    btn_pull_key(&st, &k, &pressed, &more, LV_ENTER);
    assert(k == LV_PREV && pressed == 1 && more == 1);
    btn_pull_key(&st, &k, &pressed, &more, LV_ENTER);
    assert(k == LV_PREV && pressed == 0 && more == 0);

    /* Volume Down autorepeat -> two LV_NEXT cycles */
    btn_feed_key(&st, KEY_VOLUMEDOWN, 1, LV_PREV, LV_NEXT, LV_ENTER);
    btn_feed_key(&st, KEY_VOLUMEDOWN, 2, LV_PREV, LV_NEXT, LV_ENTER);
    btn_feed_key(&st, KEY_VOLUMEDOWN, 0, LV_PREV, LV_NEXT, LV_ENTER);
    for (int i = 0; i < 2; i++) {
        btn_pull_key(&st, &k, &pressed, &more, LV_ENTER);
        assert(k == LV_NEXT && pressed == 1);
        btn_pull_key(&st, &k, &pressed, &more, LV_ENTER);
        assert(k == LV_NEXT && pressed == 0);
    }

    /* Fast sub-tick Power tap (press + release before pull) -> queued LV_ENTER press + release */
    btn_feed_key(&st, KEY_POWER, 1, LV_PREV, LV_NEXT, LV_ENTER);
    btn_feed_key(&st, KEY_POWER, 0, LV_PREV, LV_NEXT, LV_ENTER);
    btn_pull_key(&st, &k, &pressed, &more, LV_ENTER);
    assert(k == LV_ENTER && pressed == 1 && more == 1);
    btn_pull_key(&st, &k, &pressed, &more, LV_ENTER);
    assert(k == LV_ENTER && pressed == 0 && more == 0);

    /* 2-second Power hold: stays PRESSED across multiple pulls until release event arrives */
    btn_feed_key(&st, KEY_POWER, 1, LV_PREV, LV_NEXT, LV_ENTER);
    for (int tick = 0; tick < 70; tick++) {
        btn_pull_key(&st, &k, &pressed, &more, LV_ENTER);
        assert(k == LV_ENTER && pressed == 1 && more == 0);
    }
    btn_feed_key(&st, KEY_POWER, 0, LV_PREV, LV_NEXT, LV_ENTER);
    btn_pull_key(&st, &k, &pressed, &more, LV_ENTER);
    assert(k == LV_ENTER && pressed == 0 && more == 0);
}

static void test_mouse_motion_and_clicks(void)
{
    mouse_pos_t pos;
    mouse_btn_t btn;
    int pressed = 0, more = 0;

    mouse_pos_init(&pos, 3200, 2136);
    mouse_btn_reset(&btn);
    assert(pos.x == 1600 && pos.y == 1068 && pos.moved == 0);

    /* Zero delta does not mark moved */
    mouse_pos_move(&pos, REL_X, 0);
    assert(pos.moved == 0);

    /* Relative accumulation and clamping to 0..3199 x 0..2135 */
    mouse_pos_move(&pos, REL_X, -200);
    mouse_pos_move(&pos, REL_Y, 150);
    assert(pos.x == 1400 && pos.y == 1218 && pos.moved == 1);
    mouse_pos_move(&pos, REL_X, -50000);
    mouse_pos_move(&pos, REL_Y, -50000);
    assert(pos.x == 0 && pos.y == 0);
    mouse_pos_move(&pos, REL_X, 50000);
    mouse_pos_move(&pos, REL_Y, 50000);
    assert(pos.x == 3199 && pos.y == 2135);

    /* Fast sub-frame click (press + release before pull) still reports PRESSED then RELEASED */
    mouse_btn_feed(&btn, 1);
    mouse_btn_feed(&btn, 0);
    mouse_btn_pull(&btn, &pressed, &more);
    assert(pressed == 1 && more == 1);
    mouse_btn_pull(&btn, &pressed, &more);
    assert(pressed == 0 && more == 0);

    /* Sustained hold reports PRESSED on every tick until BTN_LEFT=0 */
    mouse_btn_feed(&btn, 1);
    for (int i = 0; i < 10; i++) {
        mouse_btn_pull(&btn, &pressed, &more);
        assert(pressed == 1 && more == 0);
    }
    mouse_btn_feed(&btn, 0);
    mouse_btn_pull(&btn, &pressed, &more);
    assert(pressed == 0 && more == 0);
}

int main(void)
{
    test_classification();
    test_tablet_buttons();
    test_mouse_motion_and_clicks();
    puts("input_map ok");
    return 0;
}
'''


@unittest.skipUnless(shutil.which('cc'), 'needs host C compiler')
class UiInputMapTest(unittest.TestCase):
    def test_c_input_map_state_machines_and_main_scanners(self):
        main_src = (UI / 'main.c').read_text()
        for symbol in ('btn_scan', 'mouse_scan', 'mouse_sync_cursor', 'input_is_tablet_keys', 'input_is_rel_mouse'):
            self.assertIn(symbol, main_src)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / 'harness.c'
            exe = root / 'harness'
            src.write_text(HARNESS_C)
            subprocess.run(
                ['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                 '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                 f'-I{UI}', str(src), '-o', str(exe)],
                check=True,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertEqual(res.stdout.strip(), 'input_map ok')


if __name__ == '__main__':
    unittest.main()
