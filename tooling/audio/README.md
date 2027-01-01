# Offline AudioReach checks

`graph-export.py` reads a local rooted ACDB archive, PAL resource-manager and key-manager XML, and a captured DSP module directory. With `--firmware`, it matches library and CAPI tag pointers in the split ADSP ELF to AMDB registry records. The Markdown and JSON contain graph facts and calibration offsets and sizes. Calibration bytes stay in the input archive.

```sh
python3 -B tooling/audio/graph-export.py \
  --archive "$adsp_capture/root/rootcap/files/acdbdata.tgz" \
  --resourcemanager "$adsp_resource_xml" --key-manager "$adsp_keys_xml" \
  --modules "$adsp_module_dir" --firmware "$adsp_firmware_dir" --out "$adsp_private_out"
```

The default archive members are the Mi ODM and Sun MTP ACDBs. Use `--member` for each member when the capture uses another path. Keep the export and any transcript containing vendor data in private storage.

## Packet preflight

The PianoAudio host suite builds a synthetic transcript from its packet builders into the `--out` directory. Replay it with the private graph export to cross-check captured subgraph instance IDs, module IDs and known parameter sizes.

```sh
bash package/PianoAudio/tests/run-audio-host.sh --out out/audio-host
python3 -B tooling/audio/gpr-validate.py out/audio-host/gpr-transcript.json \
  --export "$adsp_private_out/GRAPH-EXPORT.json" --database Mi_acdb_cal.acdb
```

For a new plan, record packets in send order with the exact bytes your builders emit. An out-of-band command uses the exact staged bytes from its local backing. A host-model acknowledgment specifies the outcomes the sequencer should process.

- Set `dma_windows` to the verified carveout spans as arrays of address low word, stream/address high word and byte length. Set `max_packet` if the negotiated capacity differs from PianoAudio’s 512 bytes.
- Each item in `transactions` carries `packet_hex`, optional `oob_hex`, and an `ack` object containing `opcode`, `token` and `status`. Successful readiness, mapping and module-load responses also provide `state`, `map_handle`, and `module_handles`, respectively. Use decimal MID strings as keys in `registered_modules` and `module_handles`.
- Replay the readiness, normal and refusal/unwind paths. Check that the sequencer sends one control command at a time, checks each matching reply, and retains a map if its ownership cannot be resolved. Reject unsafe buffer intervals, truncated parameter records, unbound IIDs or links, and LOAD/UNLOAD handles that fail to match the registration and graph lifetime.
- The packet validator models the wire layout and graph lifetime. The owner’s existing PianoPower quiet and health guards decide when Audio can send. Review parameter semantics and any unmodeled module/parameter pairs against their ABI before using a new plan.

[AudioReach APM API](https://github.com/AudioReach/audioreach-engine/blob/master/fwk/api/apm/apm_api.h) · [AudioReach AMDB API](https://github.com/AudioReach/audioreach-engine/blob/master/fwk/api/modules/amdb_api.h) · [Linux q6apm](https://github.com/torvalds/linux/blob/master/sound/soc/qcom/qdsp6/q6apm.c)

## Private Endfire calibration

Use the owner's stock vendor `etc/acdbdata/sun_mtp/MTP_acdb_cal.acdb`. The Mi ODM database can use the same graph key and subgraph ID for a shorter chain without the Endfire module. Check the graph before selecting a source.

```sh
python3 -B tooling/audio/mic-ns-extract.py --self-test
python3 -B tooling/audio/mic-ns-extract.py params "$ACDB" private/audio/mic-ns.bin
python3 -B tooling/audio/mic-ns-extract.py check private/audio/mic-ns.bin
```

The native PianoAudio build takes that ignored file or `PIANO_AUDIO_MIC_NS` pointing to a private copy.
Stock Endfire also needs a matching set of four DSP libraries. Set `PIANO_AUDIO_FLUENCE` to the owner's
`vendor-dsp.tgz` containing `vendor/dsp/adsp/`, or point it to `fluence_ef_module_fvxiii.so.1` with
`libeai_service.so`, `libQnnLpaiV79_v5.so` and `libQnnLpaiIslandV79_v5.so` in the same directory.
By default the build looks beside PMNS for the archive, then the standalone module and its siblings.
A missing runtime library produces a build warning. An incomplete pack can support a DSP that supplies
the remaining libraries itself. On the stock firmware a missing runtime can fail GRAPH_OPEN after all
Endfire segments have been read.

`pack-fluence.py` puts only the DSP libraries in a read-only file pack. The build stages that pack as
`PianoAudio/fluence-pd.bin` and the calibration as `PianoAudio/mic-ns.bin` under `out/firmware`.
Only their private pins go into the KC. Use the same build's firmware directory for the addon or ESP.
Pass `--firmware-dir out/firmware` for forward ESP composition even when the old ESP has PMNS and
`fluence-ef.bin`. That older single-library file may remain in place for rollback. Keep the inputs and
derived artifacts private. `PIANO_AUDIO_MIC_NS=0` omits both pins. `PIANO_AUDIO_FLUENCE=0` omits the
pack for a DSP with its own loader. Missing calibration leaves the direct mic usable.

## Clicks in a played tone

`tone-clicks.py make` writes the steady tone to play on the tablet and `tone-clicks.py find` lists the clicks and gaps in a recording
of it. `test-tone-clicks.py` checks it on made-up recordings. The tablet check is in [audio.md, section 18](../../docs/drivers/audio.md#18-a-short-noise-now-and-then-while-sound-plays-w-546-2027-01-01-host-tested-not-yet-on-the-tablet).
