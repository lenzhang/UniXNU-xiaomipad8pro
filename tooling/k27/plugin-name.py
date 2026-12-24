#!/usr/bin/env python3
"""Derive the A830 Metal bundle selector from NativeAdrenoABI.h.

Current headers define NATIVE_ADRENO_PLUGIN_NAME; this program evaluates that
macro with clang.  An ABI-5-or-earlier checkout predates the macro, so its enum
and marker are read directly and the same name_for(abi) rule is applied.  The
fallback is what lets one release script stage an installed ABI-5 tree and a
new ABI-6 tree without a version switch.
"""
import argparse
import ast
import json
import os
import re
import subprocess
import sys
from pathlib import Path

CLASS_NAME = 'NativeAdrenoMetalDevice'
C_STRING = re.compile(r'"(?:[^"\\]|\\.)*"')


class DefinitionMismatch(ValueError):
    """The header's version, marker and generated selector disagree."""


def name_for(abi):
    abi = int(abi)
    if abi < 1:
        raise ValueError(f'invalid NativeAdrenoAbiVersion {abi}')
    return 'NativeAdrenoMetal' if abi <= 5 else f'NativeAdrenoMetal{abi}'


def c_string(text):
    pieces = C_STRING.findall(text)
    if not pieces or ''.join(pieces) != re.sub(r'\s+', '', text):
        raise ValueError(f'not a C string literal: {text!r}')
    return ''.join(ast.literal_eval(piece) for piece in pieces)


def legacy_definition(text):
    enum = re.search(r'NativeAdrenoAbiVersion\s*=\s*(\d+)\s*,', text)
    marker = re.search(r'"piano-a830-uc-abi=(\d+)"', text)
    if not enum or not marker:
        raise ValueError('no NativeAdrenoAbiVersion enum or ABI marker')
    abi, marked = int(enum.group(1)), int(marker.group(1))
    if abi != marked:
        raise DefinitionMismatch(f'NativeAdrenoAbiVersion {abi} disagrees with marker {marked}')
    return abi, name_for(abi), CLASS_NAME, f'piano-a830-uc-abi={abi}'


def definition(header, clang=None):
    header = Path(header).resolve()
    text = header.read_text()
    if '#define NATIVE_ADRENO_PLUGIN_NAME' not in text:
        return legacy_definition(text)
    clang = clang or os.environ.get('CLANG', 'clang')
    probe = ('NATIVE_ADRENO_ABI_VERSION\n'
             'NATIVE_ADRENO_PLUGIN_NAME\n'
             'NATIVE_ADRENO_PLUGIN_CLASS_NAME\n'
             '"piano-a830-uc-abi=" NATIVE_ADRENO_STR(NATIVE_ADRENO_ABI_VERSION)\n')
    result = subprocess.run([clang, '-E', '-P', '-x', 'c', '-include', str(header), '-'],
                            input=probe, text=True, capture_output=True, check=False)
    if result.returncode:
        raise ValueError(f'clang could not preprocess {header}: {result.stderr.strip()}')
    lines = [line.strip() for line in result.stdout.splitlines() if line.strip()][-4:]
    if len(lines) != 4:
        raise ValueError(f'unexpected preprocessor output for {header}: {result.stdout!r}')
    try:
        abi = int(lines[0])
        plugin, plugin_class, marker = (c_string(line) for line in lines[1:])
    except (ValueError, SyntaxError) as error:
        raise ValueError(f'cannot decode preprocessed ABI definitions: {error}') from error
    if plugin != name_for(abi):
        raise ValueError(f'plugin name {plugin!r} is not name_for({abi}) = {name_for(abi)!r}')
    if plugin_class != CLASS_NAME:
        raise ValueError(f'unexpected Metal plugin class {plugin_class!r}')
    if marker != f'piano-a830-uc-abi={abi}':
        raise ValueError(f'ABI marker {marker!r} disagrees with version {abi}')
    return abi, plugin, plugin_class, marker


def kc_definition(path):
    """The selector published by a finished KC, tied to its one ABI marker."""
    data = Path(path).read_bytes()
    versions = {int(match) for match in re.findall(rb'piano-a830-uc-abi=(\d+)', data)}
    if len(versions) != 1:
        raise ValueError(f'{path}: expected one A830 ABI marker, found {sorted(versions)}')
    abi = versions.pop()
    plugin = name_for(abi)
    if plugin.encode() not in data:
        raise ValueError(f'{path}: ABI {abi} selects {plugin}, but the KC does not carry that MetalPluginName')
    return abi, plugin, CLASS_NAME, f'piano-a830-uc-abi={abi}'


def personality(document):
    try:
        return document['personalities']['AGXAccelerator']
    except (KeyError, TypeError) as error:
        raise ValueError('kext JSON has no AGXAccelerator personality') from error


def render_json(header, template, output, out_root):
    abi, plugin, plugin_class, _ = definition(header)
    text = Path(template).read_text().replace('@OUT@', str(Path(out_root).resolve()))
    document = json.loads(text)
    entry = personality(document)
    entry['MetalPluginName'] = plugin
    entry['MetalPluginClassName'] = plugin_class
    output = Path(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(document, indent=2) + '\n')
    return abi, plugin


def check_json(header, descriptor):
    abi, plugin, plugin_class, _ = definition(header)
    entry = personality(json.loads(Path(descriptor).read_text()))
    for key, expected in (('MetalPluginName', plugin), ('MetalPluginClassName', plugin_class)):
        if entry.get(key) != expected:
            raise ValueError(f'{descriptor}: {key} is {entry.get(key)!r}, header says {expected!r}')
    return abi, plugin


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--header', help='NativeAdrenoABI.h of the tree being built')
    parser.add_argument('--kc', help='finished KC whose MetalPluginName is checked')
    parser.add_argument('--name', action='store_true', help='print the bundle selector (default)')
    parser.add_argument('--bundle', action='store_true', help='print the bundle directory name')
    parser.add_argument('--class-name', action='store_true')
    parser.add_argument('--abi', action='store_true')
    parser.add_argument('--json', help='render this kext JSON template')
    parser.add_argument('--out', help='output of --json')
    parser.add_argument('--out-root', help='replacement for @OUT@ in --json')
    parser.add_argument('--check-json', help='refuse a generated kext JSON that disagrees with the header')
    args = parser.parse_args(argv)
    if bool(args.header) == bool(args.kc):
        parser.error('give exactly one of --header or --kc')
    if (args.json or args.check_json) and not args.header:
        parser.error('--json and --check-json require --header')
    try:
        if args.json:
            if not args.out or not args.out_root:
                parser.error('--json requires --out and --out-root')
            _, value = render_json(args.header, args.json, args.out, args.out_root)
        elif args.check_json:
            _, value = check_json(args.header, args.check_json)
        else:
            abi, plugin, plugin_class, _ = kc_definition(args.kc) if args.kc else definition(args.header)
            value = plugin_class if args.class_name else str(abi) if args.abi else plugin + '.bundle' if args.bundle else plugin
        print(value)
        return 0
    except (OSError, ValueError, json.JSONDecodeError) as error:
        print(f'plugin-name: REFUSED: {error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
