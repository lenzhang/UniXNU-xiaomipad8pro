#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail

D=$(CDPATH='' cd -- "$(dirname -- "$0")/../../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
# shellcheck source=scripts/ci/host-test-jobs.sh
source scripts/ci/host-test-jobs.sh
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/piano-video-host.XXXXXX")
trap 'rm -r -- "$build_dir"' EXIT

checks=(-O1 -g -Wall -Wextra -Werror '-fsanitize=address,undefined' -fno-sanitize-recover=all)
if [ "${PIANO_VIDEO_HOST_RELEASE:-0}" = 1 ]; then
  checks=(-O2 -Wall -Wextra -Werror)
fi
export ASAN_OPTIONS="${ASAN_OPTIONS:-halt_on_error=1}"
export UBSAN_OPTIONS="halt_on_error=1${UBSAN_OPTIONS:+:$UBSAN_OPTIONS}"

# VideoFirmware.h consults the known-set tables on a pin miss (firmware/known-sets/README.md): generate them and link the
# table into every test, so bringup_host, enc_host and video_vt_cancel_e1_handoff_host resolve piano_fwset_* (default os3).
mkdir -p "$build_dir/gen"
python3 tooling/firmware/make-fwset-header.py --out-dir "$build_dir/gen"
"${CC:-cc}" -std=c11 "${checks[@]}" -I "$build_dir/gen" -c "$build_dir/gen/PianoFwSets.c" -o "$build_dir/PianoFwSets.o"

run_video_test() {
  local test=$1
  case $test in
    bringup_host|full_log_core)
      "${CC:-cc}" -std=c11 "${checks[@]}" -I package/PianoPower -c package/PianoPower/QcomMdt.c -o "$build_dir/QcomMdt-$test.o"
      "${CXX:-c++}" -std=c++20 "${checks[@]}" -I package/PianoVideo -I package/PianoPower -I package/include -I "$build_dir/gen" \
        "package/PianoVideo/tests/$test.cpp" "$build_dir/QcomMdt-$test.o" "$build_dir/PianoFwSets.o" -o "$build_dir/$test"
      # The model uses a synthetic image. The native build can also check the optional vpu35_4v.mbn.
      VIDEO_HOST_FW='' "$build_dir/$test"
      ;;
    fixture_host)
      python3 package/PianoVideo/tests/fixture_host.py
      ;;
    hevc_mixed_verdict_host)
      python3 package/PianoVideo/tests/hevc_mixed_verdict_host.py
      ;;
    burst_host|full_log_native|irq_mmio_host|core_restart_host|vboot_host|decode_controls_host|direct_fallback_host|direct_identity_reuse_host|direct_aerial_slots_host|direct_mode_host|arena_kva_row_host|arena_metadata_host)
      python3 "package/PianoVideo/tests/$test.py" "$build_dir"
      ;;
    avc_4k_files_host|avc_config_files_host)
      xcrun clang++ -std=c++17 -arch arm64 -mmacosx-version-min=15.0 "${checks[@]}" -Wno-deprecated-declarations \
        -fobjc-arc -I package/PianoVideo tooling/native/video-avc-audit.mm -framework Foundation -framework AVFoundation \
        -framework CoreFoundation -framework CoreMedia -framework CoreVideo -o "$build_dir/$test-audit"
      python3 "package/PianoVideo/tests/$test.py" "$build_dir/$test-audit"
      ;;
    vt_serializer_host)
      "${CXX:-c++}" -std=c++20 "${checks[@]}" -Wno-deprecated-declarations \
        package/PianoVideo/tests/vt_serializer_host.mm -framework CoreFoundation -framework CoreMedia \
        -framework CoreVideo -framework VideoToolbox -o "$build_dir/vt_serializer_host"
      "$build_dir/vt_serializer_host"
      ;;
    direct_corevideo_host)
      "${CXX:-c++}" -std=c++20 "${checks[@]}" -I package/PianoVideo -I package/PianoVideo/vt -I package/include \
        package/PianoVideo/tests/direct_corevideo_host.mm -framework CoreFoundation -framework CoreVideo \
        -framework IOSurface -o "$build_dir/$test"
      "$build_dir/$test"
      ;;
    hevc_software_host)
      xcrun clang "${checks[@]}" -c tooling/native/piano-video-encoders/PianoVideoEncoders.c -o "$build_dir/$test.o"
      "${CXX:-c++}" -std=c++20 "${checks[@]}" -Wno-deprecated-declarations -fobjc-arc -I package/PianoVideo \
        package/PianoVideo/tests/hevc_software_host.mm "$build_dir/$test.o" -framework Foundation -framework AVFoundation \
        -framework CoreMedia -framework CoreVideo -framework VideoToolbox -o "$build_dir/$test"
      "$build_dir/$test"
      ;;
    video_4k_multi_host)
      "${CXX:-c++}" -std=c++20 "${checks[@]}" -Wno-deprecated-declarations -fobjc-arc -I package/PianoVideo \
        package/PianoVideo/tests/video_4k_multi_host.mm -framework Foundation -framework AVFoundation \
        -framework CoreMedia -framework CoreVideo -framework VideoToolbox -o "$build_dir/$test"
      "$build_dir/$test"
      ;;
    *)
      "${CXX:-c++}" -std=c++20 "${checks[@]}" -I package/PianoVideo -I package/PianoPower -I package/PianoVideo/vt -I package/include -I "$build_dir/gen" \
        "package/PianoVideo/tests/$test.cpp" "$build_dir/PianoFwSets.o" -o "$build_dir/$test"
      "$build_dir/$test"
      case $test in
        vt_surface_host)
          # One way to a client's surface, for the client's own task: no IOSurfaceRoot client of ours, no table at an offset.
          if grep -nE 'newUserClient|callExternalMethod|waitForMatchingService|vt-borrow' package/PianoVideo/vt/*.cpp package/PianoVideo/vt/*.h; then
            return 1
          fi
          ;;
        vt_cancel_host)
          "$build_dir/$test" full-formats
          python3 package/PianoVideo/tests/vt_pipeline_golden.py "$build_dir/$test"
          ;;
        enc_host)
          python3 package/PianoVideo/tests/enc_stream_check.py --self-test --pattern-tool "$build_dir/enc_host"
          ;;
        hevc_host)
          python3 package/PianoVideo/tests/hevc_files_host.py --host "$build_dir/hevc_host" \
            package/PianoVideo/tests/fixtures/v9/main10-1080.mp4 package/PianoVideo/tests/fixtures/v9/main8-1080.mp4 \
            package/PianoVideo/tests/fixtures/tile/tile-420.mp4
          ;;
      esac
      ;;
  esac
}

tests=(burst_host arena_pages_host native_slots_host native_two_session_host video_vt_cancel_e1_handoff_host clientoffers_host
       avc_4k_host avc_config_host eightk_envelope_host
       bringup_host full_log_core full_log_native log_line lifecycle_host core_restart_host vboot_host smmu_build_why_host stream_host session_host arena_park_host clock_load_host clock_thermal_host geometry_host irq_host direct_host direct_fallback_host direct_identity_reuse_host direct_aerial_slots_host direct_mode_host vp9_host av1_host enc_host enc_contract_host enc_hevc_host
       full_session_queue_host full_session_geometry_host full_session_vt_host
       slices_av1_host slices_host
       vt_host vt_surface_host vt_sync_host vt_contract_host vt_encode_e2_contract_host vt_encode_g2_lease_host vt_encode_host airplay_host
       full_formats_hevc main8_4k_contract_host jianying_avc_host au_4m_host
       hevc_mixed_verdict_host irq_mmio_host decode_controls_host full_capability_model arena_kva_row_host arena_metadata_host)
if elsewhere "$0" "$@"; then tests=(); fi
if [ "$(uname -s)" = Darwin ]; then   # always here: these need ffmpeg and ffprobe, the next ones Apple's frameworks
  tests+=(hevc_host fixture_host vt_cancel_host)
  tests+=(vt_serializer_host direct_corevideo_host avc_4k_files_host avc_config_files_host video_4k_multi_host hevc_software_host)
fi
run_host_jobs "$build_dir" run_video_test "${tests[@]}"
