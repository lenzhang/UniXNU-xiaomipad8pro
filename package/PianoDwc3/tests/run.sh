#!/bin/bash
# Host tests of package/PianoDwc3: the gadget core against a DWC3 model (2 and 3 ports, each without and with the CDC-NCM network
# function; the ACM-only descriptors against their bytes from before it), NTB16 framing, the frame queue and the TX FIFO plan, the
# SMMU planner against an SMMU model, the stage-1 tables of stream 0x40 against a memory map, the input port's command parser and its reports against PianoKeyboard's HID descriptors, the
# USB thread's waits and the interrupt handler's decision (UsbIdle.h), the system sleep's steps and the QSCRATCH guard (UsbSleep.h),
# the controller hand-off's decisions (UsbHandoff.h), the cold start against a model of the USB hardware (UsbCold.h), the console's
# reader of the kernel log ring against racing writers (LogCursor.h), the USB-C presence word and its follower (UsbcPresence.h; with the driver's own code on a model of the port: a stick, a computer, a charger), the cacheable DMA pipeline and composite endpoint traffic across resets and handoffs,
# and the USB thread's own event service with a working and with a dead interrupt route.
#   package/PianoDwc3/tests/run.sh [v]     v: print the gadget core's notes (the event trace) and the cold start's lines
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
if elsewhere "$0" "$@"; then exit 0; fi
P=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
for t in usb_gadget_host acm_rx_host ncm_host smmu_stream_host hid_input_host usb_idle_host usb_sleep_host sleep_clocks_gdsc_host usb_handoff_host usb_cold_host usbc_presence_host log_cursor_host bootflag_sdam_host bootguard_sdam_host dwc3_composite_churn_stress_host usbnet_txflow_model_host dma_pipeline_host dram_stage1_host; do
  c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -I "$P" -I "$P/../PianoKeyboard" -I "$P/../include" "$P/tests/$t.cpp" "$P/UsbIdentity.cpp" -o "$T/$t"
  "$T/$t" "$@"
done
python3 "$P/tests/test_piano_usbnet_tx.py"
python3 "$P/tests/test_log_wake.py"
python3 "$P/tests/test_log_lines.py"
python3 "$P/tests/test_console_gate.py"
python3 "$P/tests/test_completion_loop.py"
python3 "$P/tests/test_sleep_step.py"
python3 "$P/tests/test_usbc_port.py"
python3 "$P/tests/test_usbnet_stats.py"
