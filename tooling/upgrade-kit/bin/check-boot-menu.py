#!/usr/bin/env python3
"""Validate an ESP boot menu.toml and preview a deduplicated staging entry with bootargs overlay.

Stdlib only (Python 3.9+ compatible; does not use Python 3.11 tomllib).
Never overwrites the input menu.toml in place.
"""
import argparse
import re
import sys
from pathlib import Path


def strip_comment(line):
    in_dq = False
    in_sq = False
    escaped = False
    out = []
    for ch in line:
        if escaped:
            out.append(ch)
            escaped = False
            continue
        if in_dq and ch == "\\":
            out.append(ch)
            escaped = True
            continue
        if ch == '"' and not in_sq:
            in_dq = not in_dq
        elif ch == "'" and not in_dq:
            in_sq = not in_sq
        elif ch == "#" and not in_dq and not in_sq:
            break
        out.append(ch)
    return "".join(out).strip()


def parse_value(raw, lineno):
    raw = raw.strip()
    if not raw:
        raise ValueError(f"Line {lineno}: empty value")
    if raw.startswith('"') and raw.endswith('"') and len(raw) >= 2:
        inner = raw[1:-1]
        return re.sub(r'\\(["\\ntr])', lambda m: {"n": "\n", "t": "\t", "r": "\r", '"': '"', "\\": "\\"}[m.group(1)], inner)
    if raw.startswith("'") and raw.endswith("'") and len(raw) >= 2:
        return raw[1:-1]
    if raw == "true":
        return True
    if raw == "false":
        return False
    if re.fullmatch(r"-?\d+", raw):
        return int(raw)
    raise ValueError(f"Line {lineno}: unsupported TOML value {raw!r}")


def parse_menu_toml(text):
    sections = {}
    entries = []
    current = None

    for lineno, raw_line in enumerate(text.splitlines(), 1):
        line = strip_comment(raw_line)
        if not line:
            continue
        if line.startswith("[[") and line.endswith("]]"):
            name = line[2:-2].strip()
            if name != "entry":
                raise ValueError(f"Line {lineno}: unsupported array table [[{name}]]")
            item = {}
            entries.append(item)
            current = item
            continue
        if line.startswith("[") and line.endswith("]"):
            name = line[1:-1].strip()
            sections.setdefault(name, {})
            current = sections[name]
            continue
        if "=" not in line:
            raise ValueError(f"Line {lineno}: expected key = value, got {line!r}")
        if current is None:
            current = sections.setdefault("__root__", {})
        key, val_raw = line.split("=", 1)
        key = key.strip()
        if not re.fullmatch(r"[A-Za-z0-9_-]+", key):
            raise ValueError(f"Line {lineno}: invalid key {key!r}")
        current[key] = parse_value(val_raw, lineno)

    return sections, entries


def split_arg(token):
    if "=" in token:
        k, v = token.split("=", 1)
        return k, v, True
    return token, None, False


def check_duplicate_args(args_str):
    seen = {}
    dups = []
    for tok in args_str.split():
        key, _, _ = split_arg(tok)
        seen[key] = seen.get(key, 0) + 1
        if seen[key] == 2:
            dups.append(key)
    return dups


def parse_overlay(path):
    tokens = []
    for lineno, raw_line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        for tok in line.split():
            if not re.fullmatch(r"[A-Za-z0-9_.:;,=+/\-]+", tok):
                raise ValueError(f"{path}:{lineno}: unexpected character in bootarg token {tok!r}")
            tokens.append(tok)
    return tokens


def apply_overlay(base_args_str, overlay_tokens):
    tokens = base_args_str.split()
    index = {}
    for i, tok in enumerate(tokens):
        key, _, _ = split_arg(tok)
        index[key] = i
    for tok in overlay_tokens:
        key, _, _ = split_arg(tok)
        if key in index:
            tokens[index[key]] = tok
        else:
            index[key] = len(tokens)
            tokens.append(tok)
    return " ".join(tokens)


def toml_quote(val):
    escaped = str(val).replace("\\", "\\\\").replace('"', '\\"')
    return f'"{escaped}"'


def format_entry(entry):
    order = ["id", "title", "type", "path", "initrd", "dtb", "action", "args"]
    keys = [k for k in order if k in entry] + [k for k in entry if k not in order]
    lines = ["[[entry]]"]
    for k in keys:
        v = entry[k]
        if isinstance(v, bool):
            v_str = "true" if v else "false"
        elif isinstance(v, int):
            v_str = str(v)
        else:
            v_str = toml_quote(v)
        lines.append(f"{k} = {v_str}")
    return "\n".join(lines) + "\n"


def validate_menu(sections, entries):
    errors = []
    warnings = []
    by_id = {}

    for idx, entry in enumerate(entries, 1):
        eid = entry.get("id")
        if not eid or not isinstance(eid, str):
            errors.append(f"entry #{idx} is missing a string 'id'")
            continue
        if eid in by_id:
            errors.append(f"duplicate entry id: {eid!r}")
        else:
            by_id[eid] = entry
        if entry.get("type") == "xnu":
            dups = check_duplicate_args(str(entry.get("args", "")))
            if dups:
                errors.append(f"entry {eid!r} has duplicate bootarg key(s): {', '.join(dups)}")

    boot = sections.get("boot", {})
    default_id = boot.get("default")
    if not default_id:
        errors.append("[boot].default is missing")
    elif default_id not in by_id:
        errors.append(f"[boot].default={default_id!r} does not match any entry id")

    if "macos" in by_id and "macos-rollback" in by_id:
        m = by_id["macos"]
        r = by_id["macos-rollback"]
        if m.get("path") and m.get("path") == r.get("path"):
            errors.append("rollback safety: 'macos' and 'macos-rollback' share the same path")
        if m.get("initrd") and m.get("initrd") == r.get("initrd"):
            errors.append("rollback safety: 'macos' and 'macos-rollback' share the same initrd")
    elif "macos" in by_id:
        warnings.append("no 'macos-rollback' entry found")

    return errors, warnings, by_id


def parse_args():
    p = argparse.ArgumentParser(description="Validate menu.toml and preview staging entry with bootargs overlay.")
    p.add_argument("menu", help="Path to menu.toml (read-only)")
    p.add_argument("--overlay", default=None, help="Optional bootargs-overlay.conf file")
    p.add_argument("--entry", default="macos", help="Source entry id for staging preview (default: macos)")
    p.add_argument("--staging-id", default="macos-staging", help="Entry id for preview (default: macos-staging)")
    p.add_argument("--staging-title", default=None, help="Title for preview entry")
    p.add_argument("--out", default=None, help="Write generated staging TOML snippet to a NEW file (never overwrites input)")
    return p.parse_args()


def main():
    args = parse_args()
    menu_path = Path(args.menu).resolve()
    sections, entries = parse_menu_toml(menu_path.read_text(encoding="utf-8"))
    errors, warnings, by_id = validate_menu(sections, entries)

    print(f"Menu: {menu_path} ({len(entries)} entries, default={sections.get('boot', {}).get('default')!r})")
    for w in warnings:
        print(f"WARN: {w}")
    for e in errors:
        print(f"ERROR: {e}")

    if errors:
        return 1
    print("Validation: OK")

    if args.overlay:
        overlay_path = Path(args.overlay).resolve()
        if args.entry not in by_id:
            print(f"ERROR: Source entry {args.entry!r} not found in menu.toml", file=sys.stderr)
            return 1
        src = by_id[args.entry]
        if src.get("type") != "xnu":
            print(f"ERROR: Source entry {args.entry!r} is type {src.get('type')!r}, not 'xnu'", file=sys.stderr)
            return 1
        overlay_tokens = parse_overlay(overlay_path)
        staging = dict(src)
        staging["id"] = args.staging_id
        staging["title"] = args.staging_title or f"{src.get('title', args.entry)} (staging)"
        staging["args"] = apply_overlay(str(src.get("args", "")), overlay_tokens)

        rendered = format_entry(staging)
        print(f"\n--- Overlay Preview ({len(overlay_tokens)} active token(s) from {overlay_path.name}) ---")
        print(rendered, end="")

        if args.out:
            out_path = Path(args.out).resolve()
            if out_path == menu_path:
                print("ERROR: --out must not overwrite the input menu.toml in place", file=sys.stderr)
                return 2
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_text(rendered, encoding="utf-8")
            print(f"Wrote staging snippet to: {out_path}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
