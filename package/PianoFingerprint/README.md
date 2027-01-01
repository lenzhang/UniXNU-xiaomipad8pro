# PianoFingerprint

The driver of the fingerprint sensor in the power key (Goodix GF3656, behind Qualcomm's secure world), and the one place macOS's
credential manager and key store hear of a matching finger. Contributed in
[#50](https://github.com/lenzhang/UniXNU-xiaomipad8pro/pull/50); see [UPSTREAM](UPSTREAM).

- It powers the sensor, resets it and passes its interrupt on.
- It carries a root program's calls to QTEE and reads the answers of the sensor's application, `gfpia`, itself (`FingerEvidence.h`).
- It adds a "biometry matched" credential for one waiting request, once per match that `gfpia` reported.
- It never writes RPMB. It takes no memory, rail or interrupt before the sensor is used.

On by default; `piano-fp=0` leaves it out. Everything else: [docs/drivers/fingerprint-touchid.md](../../docs/drivers/fingerprint-touchid.md).
Tests: `python3 package/PianoFingerprint/tests/test_finger.py` (`--mutants` breaks the driver in 31 ways and expects each to be found).
