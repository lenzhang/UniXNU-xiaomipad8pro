#!/usr/bin/env python3
"""The native-image builder's one kext-JSON rendering step, callable without a kernel build."""
import argparse
import importlib.util
from pathlib import Path

HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location('plugin_name', HERE / 'plugin-name.py')
plugin_name = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(plugin_name)


def names_from_list(path):
    names = []
    for line in Path(path).read_text().splitlines():
        fields = line.split('#', 1)[0].split()
        if fields:
            names.append(fields[0])
    return names


def render(repo, out_root, names):
    repo, out_root = Path(repo).resolve(), Path(out_root).resolve()
    if len(set(names)) != len(names):
        raise ValueError('duplicate kext in the descriptor list')
    header = repo / 'package/PianoA830/adreno830/NativeAdrenoABI.h'
    outputs = []
    for name in names:
        template = repo / 'tooling/k27/kext' / f'{name}.json'
        output = out_root / 'k27/kext' / f'{name}.json'
        plugin_name.render_json(header, template, output, out_root)
        outputs.append(output)
    return outputs


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--repo', type=Path, default=HERE.parents[1])
    parser.add_argument('--out-root', type=Path, required=True)
    parser.add_argument('--list', type=Path, help='kext list (comments and blank lines allowed)')
    parser.add_argument('names', nargs='*', help='explicit kext names, as build-native-image.sh passes them')
    args = parser.parse_args(argv)
    if bool(args.list) == bool(args.names):
        parser.error('give --list or explicit kext names')
    names = names_from_list(args.list) if args.list else args.names
    try:
        outputs = render(args.repo, args.out_root, names)
    except (OSError, ValueError) as error:
        parser.exit(1, f'render-native-kexts: REFUSED: {error}\n')
    print(f'render-native-kexts: {len(outputs)} descriptors, all placeholders resolved')


if __name__ == '__main__':
    main()
