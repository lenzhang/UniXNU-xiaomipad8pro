#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Called from startup4.sh inside its temporary directory.
set -eu
src=$1
export PIANO_USERLAND_ROOT="$PWD/root" PIANO_USERLAND_NOCHOWN=1
mkdir bin
export PATH="$PWD/bin:/usr/bin:/bin"
printf '%s\n' '#!/bin/sh' 'echo 501' > bin/id
printf '%s\n' '#!/bin/sh' 'exit 0' > bin/logger
printf '%s\n' '#!/bin/sh' > bin/ioreg   # no AppleKeyStore: Wallet's service stays held
cat > bin/launchctl <<'STUB'
#!/bin/sh
case "$1 $2" in
    'print gui/501')
        [ -f gui ] || exit 113
        printf 'gui/501 = {\n}\n' ;;
    'print gui/501/com.apple.passd') exit 113 ;;
    'print-disabled gui/501')
        [ ! -f error ] || exit 5
        printf 'disabled services = {\n "com.apple.passd" => %s\n}\n' "$(cat override)" ;;
    *) echo "$1" >> unexpected; exit 1 ;;
esac
STUB
chmod +x bin/*
# Run a private copy with its launchctl calls pinned to the stand-in.
sed 's|\(timeout --foreground -k 1 5 \)launchctl |\1"$PWD/bin/launchctl" |; s|^\( *\)launchctl |\1"$PWD/bin/launchctl" |' \
    "$src/piano-passd-policy.sh" > policy
status=$PIANO_USERLAND_ROOT/private/var/db/piano-userland/passd-policy/status
run() {
    rc=0
    /bin/sh policy "$1" > log 2>&1 || rc=$?
    [ "$rc" = "$2" ] && grep -q "^$3" "$status" || { cat log; exit 1; }
}
run --install 0 PENDING
run --apply 75 PENDING
touch gui error
run --apply 1 FAIL
rm error
echo disabled > override
run --apply 0 'PASS disabled=true loaded=false'
echo enabled > override
run --apply 0 'PASS disabled=false loaded=false .*policy=owner'
[ ! -e unexpected ]
echo 'passd ok'

# A current choice must survive an older default for the same name.
sed -n '/^startup_choice() {/,/^}/p' "$src/install.sh" > choice
. ./choice
say() { :; }
STARTUP_CHOICES=$PWD/migrated
label=com.unixnu.piano-osk-watch
for state in disabled pending; do
    echo "gui/501 $label unregistered" > migrated.new
    startup_choice gui/501 "$label" "$state"
    startup_choice gui/501 "$label" "$state"
    [ "$(wc -l < migrated.new)" -eq 2 ]
    grep -Fxq "gui/501 $label $state" migrated.new
    grep -Fxq "gui/501 $label unregistered" migrated.new
done
echo 'migration merge ok'
