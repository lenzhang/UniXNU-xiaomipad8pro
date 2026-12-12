#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the private read-only audiopd filesystem from a stock DSP archive or adjacent libraries."""
import argparse
from pathlib import Path
import runpy
import sys
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PACK = runpy.run_path(str(ROOT / 'package/PianoSensors/tools/make-sensor-pack.py'))
DIRECTORY = '/vendor/dsp/adsp/'
MODULE = 'fluence_ef_module_fvxiii.so.1'
# eai_util_create queries a property even when the algorithm uses no neural model.
# The audio PD resolves these at runtime, so DT_NEEDED does not list them.
RUNTIME = ('libeai_service.so', 'libQnnLpaiV79_v5.so', 'libQnnLpaiIslandV79_v5.so')


def libraries(source):
    if tarfile.is_tarfile(source):
        wanted = {DIRECTORY + name for name in (MODULE, *RUNTIME)}
        files = {}
        with tarfile.open(source) as archive:
            for member in archive:
                name = '/' + member.name.removeprefix('./').lstrip('/')
                if name in wanted and member.isfile():
                    files[name] = archive.extractfile(member).read()
        if DIRECTORY + MODULE not in files:
            raise SystemExit(f'{source} has no {DIRECTORY}{MODULE}')
        return files
    files = {DIRECTORY + MODULE: source.read_bytes()}
    for name in RUNTIME:
        sibling = source.with_name(name)
        if sibling.is_file():
            files[DIRECTORY + name] = sibling.read_bytes()
    return files


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    PACK['check_out'](args.output)
    files = libraries(args.source)
    for name in RUNTIME:
        if DIRECTORY + name not in files:
            print(f'PianoAudio: missing {name}, stock Endfire init may fail', file=sys.stderr)
    # Publish only a complete, owner-readable copy of these private binaries.
    with tempfile.NamedTemporaryFile(dir=args.output.parent, delete=False) as tmp:
        try:
            tmp.write(PACK['pack'](files))
            tmp.flush()
            Path(tmp.name).replace(args.output)
        finally:
            Path(tmp.name).unlink(missing_ok=True)
    print('PianoAudio: audiopd files', ', '.join(sorted(files)), file=sys.stderr)


if __name__ == '__main__':
    main()
