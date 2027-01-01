#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
tab=$(printf '\t')
# Apple's template of the Data volume, which the System volume carries: an installation fills a new Data volume from it
# (image/data-template.sh), and an update that replaced the System volume brings its own. Once for each system build, the
# Data volume follows it. What System Integrity Protection keeps for Apple's installers alone (a template path that
# rootless.conf gives no owner, less the paths in it that it gives a service or leaves open) becomes the template's: new
# entries added, changed ones replaced, those the template no longer has removed. Everywhere else only what the Data volume has
# no entry for is copied in, and every firmlink but /AppleInternal gets its target; what is there stays.
build=$(/usr/bin/sw_vers -buildVersion)
stamp=/private/var/db/piano-data-template
data=/System/Volumes/Data
template=/System/Library/Templates/Data
nl='
'
if [ -n "$build" ] && [ "$(/bin/cat "$stamp" 2>/dev/null)" != "$build" ]; then
    apple= others=
    while IFS= read -r line; do
        path=${line##*"$tab"}
        case $line in '#'*) continue ;; esac
        case $path in "$template"/*) ;; *) continue ;; esac
        if [ -z "${line%%"$tab"*}" ]; then apple=$apple${path#"$template"/}$nl; else others=$others${path#"$template"/}$nl; fi
    done < /System/Library/Sandbox/rootless.conf
    # Whether a template path is one that rootless.conf leaves to a service or open; whether such a path is below it.
    claimed() { printf '%s' "$others" | { while IFS= read -r other; do [ "$other" = "$1" ] && exit 0; done; exit 1; }; }
    holds() { printf '%s' "$others" | { while IFS= read -r other; do case $other in "$1"/*) exit 0 ;; esac; done; exit 1; }; }
    mirror() (
        if holds "$1"; then
            { [ -d "$template/$1" ] && (cd "$template/$1" && /bin/ls -A); [ -d "$data/$1" ] && (cd "$data/$1" && /bin/ls -A); } |
                /usr/bin/sort -u | while IFS= read -r child; do claimed "$1/$child" || mirror "$1/$child"; done
            exit 0
        fi
        if [ ! -e "$template/$1" ] && [ ! -L "$template/$1" ]; then
            /bin/rm -rf "$data/$1" && printf 'piano-data-template: removed /%s\n' "$1"
            exit 0
        fi
        if [ -d "$data/$1" ] && [ ! -L "$data/$1" ] && [ -d "$template/$1" ] && [ ! -L "$template/$1" ]; then
            (cd "$data/$1" && /usr/bin/find . -depth -print) | while IFS= read -r entry; do
                [ -e "$template/$1/$entry" ] || [ -L "$template/$1/$entry" ] ||
                    { /bin/rm -rf "$data/$1/$entry" && printf 'piano-data-template: removed /%s\n' "$1/${entry#./}"; }
            done
        else
            /bin/rm -rf "$data/$1"
        fi
        if [ -L "$template/$1" ]; then
            /bin/ln -s "$(/usr/bin/readlink "$template/$1")" "$data/$1"
        else
            /usr/bin/ditto "$template/$1" "$data/$1"
        fi && printf 'piano-data-template: /%s follows the system\n' "$1"
    )
    printf '%s' "$apple" | while IFS= read -r path; do
        { [ -e "$template/$path" ] || [ -L "$template/$path" ]; } && mirror "$path"
    done
    (cd "$template" && /usr/bin/find . -print) | while IFS= read -r path; do
        [ -e "$data/$path" ] || [ -L "$data/$path" ] ||
            { /bin/cp -Rp "$template/$path" "$data/$path" && printf 'piano-data-template: added %s\n' "${path#.}"; }
    done
    while IFS="$tab" read -r source target; do
        [ "$target" = AppleInternal ] && continue   # a Mac has none (image/data-template.sh)
        [ -n "$target" ] && [ ! -e "$data/$target" ] && /bin/mkdir -p "$data/$target" && printf 'piano-data-template: added /%s\n' "$target"
    done < /usr/share/firmlinks
    printf '%s\n' "$build" > "$stamp.new" && /bin/mv -f "$stamp.new" "$stamp"
fi
