#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the canonical Maps and Finder display rows."""

import os
import sys
from pathlib import Path

sys.path.insert(0, os.environ.get("PIANO_UI_SCORE_ROOT", str(Path(__file__).resolve().parent)))

from uiscore.maps_pan import main


if __name__ == "__main__":
    main()
