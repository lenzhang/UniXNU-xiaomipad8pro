<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Origin of the build and distribution system

From `yzddmr6/onepluspad-2pro-macos`, BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors. Each file keeps its SPDX
header and has an `Origin:` line. The revisions:

- **A** `8ba1bacd308cd8c9f370867ffa0f331450a854c4`
- **B** `bc2eda77bd192b70119296eda79629b93d7e07ee` (the commit a source archive carries, the check for the C library's headers)

| File here | Source there | Adapted |
| --- | --- | --- |
| `tooling/build/board.py` | A `tools/board.py` | the manifest is `boards/piano/modules.toml` |
| `tooling/build/project_identity.py` | B `tools/project_identity.py` | names |
| `.gitattributes` | B `.gitattributes` | path |
| `tooling/build/support/product_cache.py` | A `tools/build-support/product_cache.py` | this repository's product categories |
| `tooling/build/support/prebuilt.py` | A `tools/build-support/prebuilt.py` | the archives hold this repository's drivers, kernel and userland; the gate names its private files |
| `tooling/build/support/firmware.py` | A `tools/build-support/prebuilt.py` (`unpack`), `drivers.py` | the GPU, touch and keyboard images of this board |
| `tooling/build/support/collection.py` | A `tools/build-support/collection.py` | calls `tooling/kc` and the checks of `tooling/k27` |
| `tooling/build/tests/*.py` | A `tests/build/test_*.py` | synthetic inputs of this board |

`tooling/build/content_hash.py`, `support/guard.py` and `support/data_object.py` are this repository's own.
