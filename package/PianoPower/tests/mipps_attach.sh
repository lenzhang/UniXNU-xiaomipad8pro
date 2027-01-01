#!/bin/bash
# The MiPPS authentication as the charger worker runs it, with TEST keys (mipps_attach_host.cpp). Host only.
#   mipps_attach.sh [tree [case]]   tree: the checkout whose package/PianoPower is tested (default: this one)
CHARGE_SOURCE_HOST=mipps_attach_host exec "$(dirname "$0")/charge_source.sh" "$@"
