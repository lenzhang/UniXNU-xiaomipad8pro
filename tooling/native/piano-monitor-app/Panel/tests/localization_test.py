# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check that both languages have the same keys and every key the sources name, however they pass it."""
from pathlib import Path
import re
import unittest

MENU = Path(__file__).resolve().parents[1]
KEY = re.compile(r'[a-z]+(\.[A-Za-z][A-Za-z0-9]*)+')


def table(locale):
    text = (MENU / f'{locale}.lproj/Localizable.strings').read_text()
    entries = re.findall(r'^"([^"]+)"\s*=\s*"(.+)";$', text, re.MULTILINE)
    return entries, dict(entries)


class LocalizationTest(unittest.TestCase):
    def test_keys(self):
        tables = {locale: table(locale) for locale in ('en', 'zh-Hans')}
        for locale, (entries, translations) in tables.items():
            with self.subTest(locale=locale):
                self.assertEqual(len(entries), len(translations), 'duplicate localization key')
        en, zh = (tables[locale][1] for locale in ('en', 'zh-Hans'))
        self.assertEqual(en.keys(), zh.keys())
        for key in en:
            self.assertEqual(re.findall(r'%[a-z@]', en[key]), re.findall(r'%[a-z@]', zh[key]), key)

        # Any string literal shaped like a key in one of the tables' namespaces names a key, but for the identifiers of controls.
        namespaces = {key.split('.')[0] for key in en}
        literals = {literal for source in [*MENU.glob('*.m'), *MENU.glob('*.h')]
                    for literal in re.findall(r'(?<!accessibilityIdentifier = )@"([^"\\]*)"', source.read_text())}
        named = {literal for literal in literals if KEY.fullmatch(literal) and literal.split('.')[0] in namespaces}
        self.assertTrue(named)
        self.assertEqual(named - en.keys(), set())

    def test_boot_choice(self):
        """The restart dialog: "once" and "default" cannot be confused, and the default's sentence says how to get back to macOS."""
        for locale, words in (('en', ('3 seconds', 'volume keys', 'power button', 'only this once')),
                              ('zh-Hans', ('3 秒', '音量键', '电源键', '只重启这一次'))):
            with self.subTest(locale=locale):
                text = table(locale)[1]
                for word in words:
                    self.assertIn(word, text['switch.choiceBody'].lower())
                self.assertEqual(text['switch.choiceBody'].count('%@'), 4)   # main.m passes the system three times, then the other one
                self.assertIn('%@', text['switch.default'])
                self.assertNotIn('%@', text['switch.onceButton'])
                self.assertIn(text['switch.onceButton'].lower(), text['switch.choiceBody'].lower())


if __name__ == '__main__':
    unittest.main()
