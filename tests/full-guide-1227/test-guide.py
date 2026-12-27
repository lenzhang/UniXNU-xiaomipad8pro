# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline N66 guide checks. Read caller source as text. Never load a device tool."""
import ast
import functools
from pathlib import Path
import re
import runpy
import shlex
import unittest

ROOT = Path(__file__).resolve().parents[2]
MD = runpy.run_path(str(ROOT / "scripts/ci/test-doc-links.py"))
GUIDES = ("INSTALL", "AGENT-INSTALL", "BUILD", "FAQ")
LANG = (".en.md", ".md")
SESSION = "tooling/persist/maint-session.py"
DAILY = "tooling/w49-ultimate-installer/pad-install.sh"
STAGES = "tooling/persist/install-pad2.sh"
BUILD = "tooling/repro/fetch-and-build.sh"


@functools.cache
def read(name):
    path = (ROOT / name).resolve()
    if not path.is_relative_to(ROOT):
        raise ValueError(name)
    return path.read_text(encoding="utf-8")


@functools.cache
def scan(name):
    return MD["scan_markdown"](read(name))


def links(name, source):
    for line, url, _ in MD["scan_markdown"](source)[1]:
        target = MD["resolve_link"](name, url)
        if target is None:
            continue
        path, anchor, directory = target
        dest = (ROOT / path).resolve()
        if not dest.is_relative_to(ROOT) or not dest.exists() or (directory and not dest.is_dir()):
            raise ValueError(f"{name}:{line} missing {url}")
        if anchor and anchor not in scan(path)[0]:
            raise ValueError(f"{name}:{line} missing heading {url}")
        yield path


def commands(source):
    # Examples use one foreground command per line. Join shell continuations only.
    blocks = re.findall(r"^[ \t]*```(?:sh|bash)\n(.*?)^[ \t]*```", source, re.M | re.S)
    if len(re.findall(r"^[ \t]*```", source, re.M)) != 2 * len(blocks):
        raise ValueError("unexpected or unclosed example fence")
    for block in blocks:
        for line in block.replace("\\\n", "").splitlines():
            argv = shlex.split(line, comments=True)
            if argv:
                yield argv


@functools.cache
def options(path):
    """Extract literal argparse declarations, including the wrapper's real parser."""
    tree = ast.parse(read(path))
    if path.endswith("pad_install.py"):
        tree = next(n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == "parse_args")
    result = {}
    for call in ast.walk(tree):
        if not isinstance(call, ast.Call) or getattr(call.func, "attr", "") != "add_argument":
            continue
        switch = any(k.arg == "action" and getattr(k.value, "value", "") in ("store_true", "store_false")
                     for k in call.keywords)
        for arg in call.args:
            if isinstance(arg, ast.Constant) and str(arg.value).startswith("-"):
                result[arg.value] = switch
    return result


def check_example(argv):
    def require(ok):
        if not ok:
            raise ValueError("invalid example: " + " ".join(argv))

    if argv in (["sw_vers"], ["sysctl", "machdep.piano_boot_guard"], ["fastboot", "devices"]):
        return
    if argv[0] == "fastboot":
        require(argv[1:3] == ["-s", "SERIAL"])
        if argv[3:4] == ["getvar"]:
            require(len(argv) == 5 and repr(argv[4]) in read(SESSION).split("ABL_EXPECT = ", 1)[1].split("SELECTOR_TAG")[0])
        else:
            require(argv[3:] == ["boot", "out/ram/boot-piano-macos-ram-A-bundled.img"])
            require("boot-piano-macos-ram-{a.fd_name}" in read("tooling/bootimg/build-ram-images.py"))
        return
    require(len(argv) >= 2 and argv[0] in ("python3", "bash"))
    runner, path, *args = argv
    code = read(path)
    if path == STAGES:
        require(runner == "bash" and args[:-1] == ["-s", "SERIAL", "--profile", "PROFILE"])
        require("-s)" in code and "--profile)" in code and f"\n{args[-1]})" in code.split("case $STAGE in")[1])
        return
    if path == BUILD:
        require(runner == "bash")
        if args and args[0].startswith("-"):
            require(args.pop(0) + ")" in code)
        require(all(re.search(r"^    " + re.escape(step) + r"\)", code, re.M) for step in args))
        return
    if path == "tooling/repro/check-host.sh":
        require(runner == "bash" and not args)
        return
    if path == "tooling/k27/check-piano-bootargs-kc.py":
        # This caller parses sys.argv directly.
        require(runner == "python3" and "'--kc' in sys.argv" in code)
        require(args == ["--kc", "out/k27/kc-k27-native.bin"])
        return
    if path == DAILY:
        require(runner == "bash" and 'pad_install.py" "$@"' in code)
        parser = path.replace("pad-install.sh", "pad_install.py")
        require(args[:2] == ["--pad", "UNIT"])
        require(args[2:] in (["--esp", "KIT", "--userland", "LAYER", "--expect-record", "INSTALLED"],
                             ["--resume", "RUN"], ["--rollback", "RUN"]))
    else:
        require(runner == "python3" and path.endswith(".py"))
        parser = path
    flags = options(parser)
    while args and args[0].startswith("-"):
        key = args.pop(0)
        require(key in flags)
        if not flags[key]:
            require(args and not args[0].startswith("-"))
            args.pop(0)
    if path == SESSION:
        require(argv[2:6] == ["--serial", "SERIAL", "--profile", "PROFILE"])
        require(args and all(f"@step('{step}'," in code for step in args))
        require(args in (["abl-check"], ["maint-exit"], ["maint-boot", "map", "maint-exit"]))
    elif path == "tooling/repro/detect-unit.py":
        require({"--no-device", "--getvar", "--getprop", "--meminfo", "--gpt-head", "--out"} <= set(argv))
    elif path == "tooling/persist/write-plan-pad2.py":
        require(argv[2:] == ["--profile", "PROFILE", "--check", "PLAN"])
    elif path == "tooling/adt/check-ram-window.py":
        require(not args and {"--adt", "--kc", "--fd"} <= set(argv))
    elif path == "tooling/bootimg/verify-ram-images.py":
        require(args == ["out/ram/build-A-bundled.json"])
    elif path == "tooling/identity/gen-unit-identity.py":
        require(args == ["$HOME/.config/piano/SERIAL/mac-identity.toml"])
    else:
        require(not args)


class Guide(unittest.TestCase):
    def guide(self, name):
        self.assertTrue((ROOT / name).is_file(), f"missing {name}")
        return read(name)

    def test_entry_points(self):
        for lang in LANG:
            entry = "docs/INSTALL" + lang
            sources = ["README" + lang]
            if lang == LANG[0]:
                sources.append("docs/install-per-unit.md")
            for name in sources:
                urls = [url for _, url, _ in scan(name)[1] if url.split("#")[0].split("/")[-1] == "INSTALL" + lang]
                self.assertTrue(urls, name)
                for url in urls:
                    self.assertIn(entry, list(links(name, f"[entry]({url})")))
            reached = set(links(entry, read(entry)))
            for stem in GUIDES[1:]:
                self.assertIn("docs/" + stem + lang, reached)

    def test_links_and_languages(self):
        count = 0
        for lang, other in (LANG, LANG[::-1]):
            for stem in GUIDES:
                name = "docs/" + stem + lang
                targets = list(links(name, self.guide(name)))
                self.assertIn("docs/" + stem + other, targets)
                self.assertIn("docs/INSTALL" + lang, targets)
                count += len(targets)
        print(f"{count} local guide links")

    def test_commands_against_callers(self):
        count = 0
        for stem in GUIDES:
            en, zh = [list(commands(self.guide("docs/" + stem + lang))) for lang in LANG]
            self.assertEqual(en, zh)
            if stem in ("BUILD", "INSTALL"):
                self.assertTrue(en, stem)
            for argv in en:
                try:
                    check_example(argv)
                except (OSError, ValueError) as error:
                    self.fail(str(error))
            if stem == "BUILD":
                self.assertEqual([cmd[-1] for cmd in en if STAGES in cmd],
                                 ["detect", "backup", "build", "gpt", "android", "system", "verify"])
                self.assertEqual([cmd[4] for cmd in en if DAILY in cmd], ["--esp", "--resume", "--rollback"])
            count += len(en)
        print(f"{count} examples per language")

    def test_recovery_and_slot_decisions(self):
        for lang in LANG:
            install = read("docs/INSTALL" + lang)
            for token in ("is-userspace", "current-slot", "slot-unbootable:a", "slot-successful:a",
                          "battery-soc-ok", "machdep.piano_boot_guard", "Restart and Update", "piano-update"):
                self.assertIn(token, install)
            build = read("docs/BUILD" + lang)
            for token in ("pad2-write-plan.json", "install-intent.json", "install-complete.json",
                          "PASS-PENDING-LOGIN", "rollback.json", "--resume", "--rollback"):
                self.assertIn(token, build)
            faq = read("docs/FAQ" + lang)
            for token in ("Time Machine", "SMB", "Command", "Option", "I2C", "Wn8030Piano.h"):
                self.assertIn(token, faq)

    def test_broken_command(self):
        fixture, = commands(Path(__file__).with_name("broken-command.md").read_text())
        valid = list(commands(self.guide("docs/BUILD.en.md")))
        self.assertIn(fixture[:-1] + ["maint-exit"], valid)
        with self.assertRaisesRegex(ValueError, "maint-exiit"):
            check_example(fixture)

    def test_corrupt_update_and_link(self):
        source = self.guide("docs/BUILD.en.md")
        resume, = (cmd for cmd in commands(source) if "--resume" in cmd)
        with self.assertRaises(ValueError):
            check_example(resume + ["--userland", "DIR"])
        with self.assertRaises(ValueError):
            check_example([s.replace("--resume", "--resuem") for s in resume])
        with self.assertRaisesRegex(ValueError, "missing heading"):
            list(links("docs/BUILD.en.md", "[lost](INSTALL.en.md#missing-step)"))


if __name__ == "__main__":
    unittest.main()
