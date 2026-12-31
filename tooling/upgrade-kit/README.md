# Piano Upgrade Kit（社群升級與補丁堆疊工具包）

> Decoupled three-layer upgrade workflow for [UniXNU-piano](https://github.com/lenzhang/UniXNU-xiaomipad8pro): independent userland apps, runtime boot-args overlays, and a single long-lived Git repo with `git rerere` and dual patch tracks.
>
> 把獨立 App、開機參數與核心補丁拆成三層，搭配單一長期 Git 倉庫、`git rerere` 與通用部署/檢查工具，降低每次上游發版時的重基與驗證成本。

---

## Components / 工具清單

| File | Purpose / 用途 |
|---|---|
| `bin/piano-sync.sh` | Single-repo upgrade helper (`init`, `triage`, `rebase`, `export-patches`) with `rerere.enabled=true`, `rerere.autoupdate=true`, `merge.conflictStyle=zdiff3`, automatic `archive/*` backup branches, and `git rebase --empty=drop`. |
| `bin/deploy-app.py` | Generic, zero-hardcoded-hash deployer for signed macOS `.app` bundles over USB serial (`/dev/cu.usbmodemPIANO*` auto-detect or `--serial`). Checks strict `codesign`, enforces zero symlinks, verifies SHA-256 on archive/staged/installed files, never overwrites existing backups, and supports `--dry-run`. |
| `bin/check-boot-menu.py` | Python 3.9+ stdlib-only validator for ESP `menu.toml` (checks `[boot].default`, duplicate IDs, rollback path/initrd isolation, duplicate bootarg keys) and read-only `macos-staging` overlay previewer (refuses in-place overwrite). |
| `templates/bootargs-overlay.conf` | Commented runtime boot-args template (`piano-touch-khz=19200`, `piano-touch-trace=1`, `piano-gpu-delay=0`, etc.) so runtime knobs stay out of C++ patches. |

---

## Architecture / 三層解耦架構

1. **L1 — Independent Apps / 獨立 App 層**: Unentitled userland utilities (such as `PianoPenPair.app`) do not need to rebase or rebuild with every kernel tag. Deploy them with `bin/deploy-app.py`.
2. **L2 — Runtime Boot-Args / 開機參數層**: Keep supported runtime knobs in `templates/bootargs-overlay.conf` and preview them on a dedicated `macos-staging` entry with `bin/check-boot-menu.py`.
3. **L3 — Dual-Track Patch Stack / 雙軌補丁堆疊**:
   ```text
   upstream/<tag>
     └── stack/daily-min   (required hardware/bug fixes)
           └── stack/perf-exp   (optional display/GPU experiments)
   ```

---

## Standard 4-Step Upgrade Workflow / 標準 4 步升級流程

```bash
# 1. Initialize once (enables git rerere & zdiff3)
./tooling/upgrade-kit/bin/piano-sync.sh init <repo_dir> https://github.com/lenzhang/UniXNU-xiaomipad8pro.git

# 2. Triage upstream changes (read-only: hot subsystems, git cherry, file overlaps)
git -C <repo_dir> fetch upstream --tags
./tooling/upgrade-kit/bin/piano-sync.sh triage <repo_dir> v1.3.2 v1.3.3 stack/daily-min stack/perf-exp

# 3. Rebase with automatic archive/* backup and --empty=drop
./tooling/upgrade-kit/bin/piano-sync.sh rebase <repo_dir> v1.3.3 stack/daily-min
./tooling/upgrade-kit/bin/piano-sync.sh rebase <repo_dir> stack/daily-min stack/perf-exp

# 4. Validate menu.toml & preview staging boot-args (read-only)
python3 ./tooling/upgrade-kit/bin/check-boot-menu.py /path/to/menu.toml \
  --overlay ./tooling/upgrade-kit/templates/bootargs-overlay.conf
```

Deploy a signed userland `.app` without hardcoding SHA-256 hashes:

```bash
# Offline check (does not open serial)
python3 ./tooling/upgrade-kit/bin/deploy-app.py --app /path/to/YourApp.app --dry-run

# Live transfer over USB serial (auto-detects single /dev/cu.usbmodemPIANO* device)
python3 ./tooling/upgrade-kit/bin/deploy-app.py \
  --app /path/to/YourApp.app \
  --dest /Applications/YourApp.app \
  --backup /Applications/YourApp-prev.app
```

---

## Requirements / 需求

- **macOS Bash 3.2+ / Linux Bash** for `piano-sync.sh`
- **Python 3.9+** (stdlib only; no third-party packages, no `tomllib` required) for `deploy-app.py` and `check-boot-menu.py`
- **Git** with `rebase --empty=drop` support

## License / 授權

Follows the repository's licensing conventions. See root `NOTICE.md`.
