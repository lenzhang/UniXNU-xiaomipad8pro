#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail

CDPATH='' cd -- "$(dirname -- "$0")/../../.."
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
    bringup_host)
      "${CC:-cc}" -std=c11 "${checks[@]}" -c package/PianoVideo/QcomMdt.c -o "$build_dir/QcomMdt.o"
      "${CXX:-c++}" -std=c++20 "${checks[@]}" -I package/PianoVideo -I package/include -I "$build_dir/gen" \
        package/PianoVideo/tests/bringup_host.cpp "$build_dir/QcomMdt.o" "$build_dir/PianoFwSets.o" -o "$build_dir/bringup_host"
      # The model uses a synthetic image. The native build can also check the optional vpu35_4v.mbn.
      VIDEO_HOST_FW='' "$build_dir/bringup_host"
      ;;
    fixture_host)
      python3 package/PianoVideo/tests/fixture_host.py
      ;;
    hevc_mixed_verdict_host)
      python3 package/PianoVideo/tests/hevc_mixed_verdict_host.py
      ;;
    irq_mmio_host|decode_controls_host|direct_fallback_host|direct_identity_reuse_host|direct_mode_host|arena_kva_row_host)
      python3 "package/PianoVideo/tests/$test.py" "$build_dir"
      ;;
    avc_4k_files_host)
      xcrun clang++ -std=c++17 -arch arm64 -mmacosx-version-min=15.0 "${checks[@]}" -Wno-deprecated-declarations \
        -fobjc-arc -I package/PianoVideo tooling/native/video-avc-audit.mm -framework Foundation -framework AVFoundation \
        -framework CoreFoundation -framework CoreMedia -framework CoreVideo -o "$build_dir/video-avc-audit"
      python3 package/PianoVideo/tests/avc_4k_files_host.py "$build_dir/video-avc-audit"
      ;;
    vt_serializer_host)
      "${CXX:-c++}" -std=c++20 "${checks[@]}" -Wno-deprecated-declarations \
        package/PianoVideo/tests/vt_serializer_host.mm -framework CoreFoundation -framework CoreMedia \
        -framework CoreVideo -framework VideoToolbox -o "$build_dir/vt_serializer_host"
      "$build_dir/vt_serializer_host"
      ;;
    video_4k_multi_host)
      "${CXX:-c++}" -std=c++20 "${checks[@]}" -Wno-deprecated-declarations -fobjc-arc -I package/PianoVideo \
        package/PianoVideo/tests/video_4k_multi_host.mm -framework Foundation -framework AVFoundation \
        -framework CoreMedia -framework CoreVideo -framework VideoToolbox -o "$build_dir/$test"
      "$build_dir/$test"
      ;;
    *)
      "${CXX:-c++}" -std=c++20 "${checks[@]}" -I package/PianoVideo -I package/PianoVideo/vt -I package/include -I "$build_dir/gen" \
        "package/PianoVideo/tests/$test.cpp" "$build_dir/PianoFwSets.o" -o "$build_dir/$test"
      "$build_dir/$test"
      case $test in
        vt_cancel_host)
          python3 package/PianoVideo/tests/vt_pipeline_golden.py "$build_dir/$test"
          # The decoder's borrow ladder once more under piano-video-vt-borrow=1: the registry walk reads the
          # destination through the service's own client, on either lookup miss code.
          "$build_dir/$test" borrow-walk
          ;;
        vt_encode_host)
          # The encoder's borrow ladder once more under piano-video-vt-borrow=1: a client of the service admits
          # the application's surface, the surface object is no rung there (either lookup miss code).
          "$build_dir/$test" borrow1
          ;;
        enc_host)
          python3 package/PianoVideo/tests/enc_stream_check.py --self-test --pattern-tool "$build_dir/enc_host"
          ;;
        hevc_host)
          python3 package/PianoVideo/tests/hevc_files_host.py --host "$build_dir/hevc_host" \
            package/PianoVideo/tests/fixtures/v9/main10-1080.mp4 package/PianoVideo/tests/fixtures/v9/main8-1080.mp4
          ;;
      esac
      ;;
  esac
}

tests=(bringup_host smmu_build_why_host stream_host session_host native_slots_host native_two_session_host arena_pages_host arena_park_host clock_load_host clock_thermal_host video_host geometry_host irq_host direct_host direct_fallback_host direct_identity_reuse_host direct_mode_host hevc_host vp9_host av1_host enc_host enc_contract_host enc_hevc_host fixture_host
       vt_host vt_surface_host vt_sync_host vt_contract_host vt_encode_e2_contract_host vt_encode_g2_lease_host vt_encode_host
       vt_cancel_host video_vt_cancel_e1_handoff_host hevc_random_access_host main8_4k_contract_host avc_4k_host au_4m_host
       hevc_mixed_verdict_host irq_mmio_host decode_controls_host full_capability_model eightk_envelope_host arena_kva_row_host)
if [ "$(uname -s)" = Darwin ]; then
  tests+=(vt_serializer_host avc_4k_files_host video_4k_multi_host)
fi
run_host_jobs "$build_dir" run_video_test "${tests[@]}"
