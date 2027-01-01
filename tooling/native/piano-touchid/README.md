# piano-touchid

The userland half of Touch ID on piano. How it works and what was checked:
[docs/drivers/fingerprint-touchid.md](../../../docs/drivers/fingerprint-touchid.md).

| File | Installed as | What it is |
| --- | --- | --- |
| `piano-biometrickitd.mm` | `/usr/local/libexec/piano-biometrickitd` | answers `com.apple.biometrickitd`: Apple's own server class with the methods that reach for a Secure Enclave replaced. `--check` says whether this macOS, the driver and the sensor's files are the ones it knows |
| `piano-touchid.sh` | `/usr/local/libexec/piano-touchid` | `boot` (a PianoHelper task), `back`, `off`, `on` |
| `com.unixnu.piano-touchid.plist` | `/usr/local/share/piano-touchid/` | the service's job, loaded by `piano-touchid boot` only |
| `piano-goodix-*-macos.c` | in the daemon | the library of `third_party/piano-goodix` on the PianoFingerprint driver |
| `piano-fingerprint-ctl`, `piano-fp-probe` | not installed | commands for work on the driver: `make` builds them |

`make daemon` builds what is installed. Host test: `python3 test_boot_task.py`.
