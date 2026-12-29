# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: yzddmr6/onepluspad-2pro-macos bc2eda77bd192b70119296eda79629b93d7e07ee, tools/project_identity.py.
"""The project's version and commit, in a checkout and in a release's source archive."""
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[2]


def version():
    return (ROOT / 'VERSION').read_text().strip()


# git archive fills this in (.gitattributes export-subst), so a release's source archive knows its commit without .git.
ARCHIVED = '$Format:%H$'


def revision():
    # The builder passes the revision into its containers, which cannot read a worktree's git directory.
    if os.environ.get('PROJECT_REVISION'):
        return os.environ['PROJECT_REVISION']
    if not ARCHIVED.startswith('$'):
        return ARCHIVED[:12]
    return subprocess.check_output(['git', '-C', ROOT, 'rev-parse', '--short=12', 'HEAD'], text=True).strip()
