# Offline service evidence

Run from the checkout. The tests generate synthetic examples with no service access.

```sh
nice -n 19 python3 -I -B tooling/userland/tests/test_service_readiness.py
for row in ACC1 ACC2 NET2; do
  nice -n 19 python3 -I -B tooling/userland/tests/test_service_readiness.py --example "$row" |
    nice -n 19 python3 -I -B tooling/userland/tests/service_readiness.py
done
```

For review, feed one already sanitized JSON object on stdin. Keep actual observations outside git.
The examples contain invented successes. Never fill gaps with example values. Never supply a log,
identifier, credential, address, account, name, screenshot or personal content. Output contains only
fixed verdicts and field names. Unknown metadata is ignored. Duplicate keys are ambiguous.

The first line scores that record. Subsequent lines identify all issues. STOP overrides missing
evidence. VOID covers missing observations, prerequisites or controls. FAIL identifies a measured
failure. OPEN keeps unsupported software operations unresolved. Only PASS exits zero. This checks
the record's completeness and consistency. It cannot authenticate an observation, authorize a
change, compare noise between arms or establish hardware protection.

- For every row record safety_stop and controls_matched explicitly. Keep the matched A and B
  evidence, denominators, timing spread, rollback hashes and independent control decisions with int.
- ACC1 requires one attended test account after isolation of the service policy trial. Each stage
  needs complete, elapsed_ms and error (none on success, otherwise a coarse class such as offline,
  time, locked, denied, unsupported or unavailable). Record delivery of a push and both readings
  for each disposable round trip. Store enumeration, download, Open and relaunch after restart are
  separate observations. A prompt or a successful login alone cannot qualify any other stage.
- ACC2 uses disposable local users. Record observed denials, authorized change, logout, reboot and
  own data readback. For software_token, volume_owner and reference_keys use verified, failed or
  unsupported independently. A verified reference result requires the supported operations and
  negative controls. Never infer ownership from a password sheet or a successful software wrap.
- NET2 records zero-peer idle wakes over idle_seconds and a consenting one-peer trial. Supply the
  expected and receiver-read SHA-256 of each disposable fixture in order, five each way. All supplied
  pairs must agree. Set airlink_data_observed only with independent evidence of peer channel and
  bidirectional awdl0 payload delivery during those trials. A transfer over an unknown route can
  establish app behavior but cannot qualify the peer path. en0_stable is int's matched station verdict from loss, throughput and reconnect
  against the station control. No new throughput threshold is imposed. Restore voluntary settings.
  Keep initial A, separate BT3 control and post-BT3 A distinct. Only compare peer changes on proven BLE.
