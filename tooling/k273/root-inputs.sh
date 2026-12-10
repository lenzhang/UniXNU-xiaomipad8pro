# SPDX-License-Identifier: GPL-2.0-or-later
# Resolve the three disk images and their trust caches from a 27.3 pins file.
# Call after setting I (input directory) and P (pins file).
k273_root_inputs() {
  local fields os_file cx_file app_file os_trust cx_trust app_trust
  fields=$(python3 - "$P" <<'PY'
import json, sys
from pathlib import PurePosixPath

pins = json.load(open(sys.argv[1]))
members = {member['component']: member for member in pins['members']}
images = [members[key] for key in ('OS', 'Cryptex1,SystemOS', 'Cryptex1,AppOS')]
trust = [members[key] for key in ('StaticTrustCache', 'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache')]
root = pins['root']
size_mib, remainder = divmod(root['systemos']['size'], 1 << 20)
if remainder or size_mib <= 0:
    sys.exit('SystemOS pin must be a positive whole number of MiB')
names = [pins['ipsw']['build'], *(member.get('decrypted', member)['file'] for member in images),
         *(member['file'] for member in trust)]
if any(PurePosixPath(name).parts != (name,) or name == '..' or any(c.isspace() for c in name) for name in names):
    sys.exit('expected basenames in the 27.3 pins')
if names[1] != root['os_window']['from']:
    sys.exit('OS member differs from the pinned root window source')
print(*names, size_mib, sep='\t')
PY
) || return
  IFS=$'\t' read -r OS_BUILD os_file cx_file app_file os_trust cx_trust app_trust SYSTEMOS_SIZE_MIB <<< "$fields"
  M=$I/$OS_BUILD
  OS=$M/$os_file
  CX=$M/$cx_file
  APP=$M/$app_file
  OS_TRUST=$M/$os_trust
  CX_TRUST=$M/$cx_trust
  APP_TRUST=$M/$app_trust
}
