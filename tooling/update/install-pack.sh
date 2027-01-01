#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Local or HTTPS release-hosted macOS packs, run by piano-update, which hands over the next start's trust cache in PIANO_BOOT_TRUST.
# Keep in sync with package.check_pack and enhancement.py.
set -eu
umask 022
export LC_ALL=C COPYFILE_DISABLE=1
R=${PIANO_USERLAND_ROOT:-}
stage=/private/var/piano/userland
state=/private/var/db/piano-userland
ngpu=/private/var/ngpu      # the folder with the driver; its copies: ngpu.next, ngpu.shown (install.sh, "The graphics driver")
tab=$(printf '\t')

die() { echo "piano-update: $*" >&2; exit 1; }

name='' place='' pin='' dry=0
while [ "$#" -gt 0 ]; do
    case $1 in
        --pack|--from|--manifest-sha256)
            [ "$#" -gt 1 ] || die "$1 requires a value"
            option=$1 value=$2
            shift ;;
        --pack=*|--from=*|--manifest-sha256=*) option=${1%%=*} value=${1#*=} ;;
        --dry-run) dry=1; shift; continue ;;
        *) die 'unknown pack argument' ;;
    esac
    [ -n "$value" ] || die "$option requires a value"
    case $option in
        --pack) name=$value ;;
        --from) place=$value ;;
        --manifest-sha256) pin=$value ;;
    esac
    shift
done
case $name in
    directmetal) key=a830_user_client ;;
    directinfer)
        echo 'piano-update: directinfer is retired as a standalone pack (OS NPU and FastRPC drivers now ship in base userland); nothing changed'
        exit 0 ;;
    *) die 'expected --pack directmetal (directinfer is now built into base userland)' ;;
esac
remote=0 base_url='' selected=
if [ -z "$place" ]; then
    remote=1
    case $name in
        directmetal) base_url=${PIANO_DIRECTMETAL_RELEASE_URL:-https://github.com/lenzhang/DirectMetal/releases/latest/download} ;;
        directinfer) base_url=${PIANO_DIRECTINFER_RELEASE_URL:-https://github.com/lenzhang/DirectInfer/releases/latest/download} ;;
    esac
    base_url=${base_url%/}
    printf '%s\n' "$base_url" | grep -Eq '^https://[^[:space:]/]+(/[^[:space:]]*)?$' ||
        die "refusing non-HTTPS or invalid pack release URL: $base_url"
else
    case $place in /*) ;; *) place=./$place ;; esac
    if [ -d "$place" ]; then
        place=$place/$name.manifest.json
    else
        case $place in
            *.tar.gz|*.tar.zst) selected=${place##*/}; place=${place%/*}/$name.manifest.json ;;
        esac
    fi
fi

# Only private snapshots are parsed or extracted, even on a writable shared volume.
sha() {
    sum=$(/usr/bin/openssl dgst -sha256 -r < "$1") || return 1
    printf '%s\n' "${sum%% *}"
}

download() {
    # Require HTTPS for the initial request and every redirect (e.g. GitHub release assets CDN).
    curl --proto '=https' --proto-redir '=https' -fsSL --connect-timeout 15 --max-time 300 -o "$2" "$1" ||
        die "failed to download $3 from $1"
}

field() {
    # Preserve trailing newlines through command substitution so they fail validation.
    raw=$(plutil -extract "$1" raw -expect "${2:-string}" -n -o - "$manifest" 2>/dev/null && printf .) ||
        die "malformed pack manifest at $1"
    case $raw in *'
'*|*"$tab"*) die "unsafe or duplicate file path or malformed $1" ;; esac
    printf '%s\n' "${raw%.}"
}

check_abi() {
    if [ "$name" = directmetal ]; then
        ioreg -r -k MetalPluginName -d 1 -l -w 0 > "$tmp/driver" || die 'cannot determine running kernel ABI'
        sed -nE 's/.*"MetalPluginName"[[:space:]]*=[[:space:]]*"NativeAdrenoMetal([0-9]+)".*/\1/p' "$tmp/driver" > "$tmp/abi"
    else
        sysctl -n machdep.piano_ane_state > "$tmp/driver" || die 'cannot determine running kernel ABI'
        sed -nE 's/^version=([0-9]+)$/\1/p' "$tmp/driver" > "$tmp/abi"
    fi
    running=$(sort -u "$tmp/abi")
    case $running in ''|*[!0-9]*) die 'cannot determine running kernel ABI' ;; esac
    [ "$abi" -gt 0 ] && [ "$abi" -eq "$running" ] || die "kernel ABI mismatch for $key"
}

# Also constrain retired rows before using an old destination for removal.
allowed() {
    case /$1/ in *[!A-Za-z0-9._+@/-]*|*//*|*/./*|*/../*) return 1 ;; esac
    case $name/$1 in
        directmetal/"$bundle"/Contents/*|directmetal/metallib/*|\
        directinfer/piano-ane/piano-aned-helper|directinfer/piano-ane/piano-ane-cpu|\
        directinfer/piano-ane/piano-ane-dsp|directinfer/piano-ane/libpiano_npu_skel.so|\
        directinfer/fastrpc/*|directinfer/qwen4-infer/*|directinfer/mlx/*|directinfer/llama.cpp/*) return 0 ;;
        directmetal/NativeAdrenoMetal*.bundle/Contents/*)
            # A previous pack may belong to an older ABI.
            [ "${2:-}" = retired ] && printf '%s\n' "${1%%/*}" | grep -Eq '^NativeAdrenoMetal[0-9]*[.]bundle$' ;;
        *) return 1 ;;
    esac
}

check_manifest() {
    actual=$(field name)
    [ "$actual" = "$name" ] || die "expected a $name manifest"
    [ "$(field arch)" = arm64e ] || die 'architecture mismatch, expected arm64e'
    version=$(field version)
    case $version in *[!A-Za-z0-9._-]*) die 'bad pack version' ;; *[!.]*) ;; *) die 'bad pack version' ;; esac
    abi=$(field "abi_requirements.$key" integer)
    check_abi
    bundle=NativeAdrenoMetal.bundle
    if [ "$abi" -gt 5 ]; then bundle=NativeAdrenoMetal$abi.bundle; fi
    format=tar.zst
    if plutil -type archive_format "$manifest" >/dev/null 2>&1; then format=$(field archive_format); fi
    case $format in tar.gz|tar.zst) ;; *) die 'bad pack archive format' ;; esac
    filename=$name-$version-arm64e.$format
    [ -z "$selected" ] || [ "$selected" = "$filename" ] || die 'manifest describes a different archive'
    archive_sha=$(field pack_sha256)
    [ "${#archive_sha}" = 64 ] || die 'invalid pack SHA-256'
    case $archive_sha in *[!0-9a-f]*) die 'invalid pack SHA-256' ;; esac
    count=$(field files array)
    i=0
    while [ "$i" -lt "$count" ]; do
        path=$(field "files.$i.path")
        allowed "$path" || die 'unsafe or duplicate file path'
        size=$(field "files.$i.size" integer)
        digest=$(field "files.$i.sha256")
        printf '%s\t%s\t%s\n' "$path" "$size" "$digest"
        i=$((i + 1))
    done > "$tmp/files"
    awk -F '\t' -v pack="$name" -v prefix="$bundle/Contents/" '
        function fail(msg) { print "piano-update: " msg > "/dev/stderr"; bad=1; exit 1 }
        seen[tolower($1)]++ { fail("unsafe or duplicate file path") }
        $2 !~ /^[0-9]+$/ || length($3)!=64 || $3 ~ /[^0-9a-f]/ { fail("invalid size or SHA-256") }
        { have[$1]=1 }
        tolower($1) ~ /^metallib\/.*\.metallib$/ { shader=1 }
        END {
            if (bad) exit 1
            if (pack=="directmetal") {
                if (!shader) fail("missing shaders")
                n=split("Info.plist MacOS/NativeAdrenoMetal MacOS/libpiano_a830_direct.dylib MacOS/libpiano_a830_compiler.dylib", req, " ")
            } else {
                prefix=""
                n=split("piano-ane/piano-aned-helper piano-ane/piano-ane-cpu piano-ane/piano-ane-dsp piano-ane/libpiano_npu_skel.so fastrpc/libcdsprpc.dylib fastrpc/piano-fastrpc-hello", req, " ")
            }
            for (i=1;i<=n;i++) if (!(prefix req[i] in have)) fail("missing " prefix req[i])
        }' "$tmp/files"
}

unpack() {
    archive=$tmp/$filename
    if [ "$remote" = 1 ]; then
        download "$base_url/$filename" "$archive" "$name archive"
    else
        [ -f "${place%/*}/$filename" ] || die 'missing pack archive'
        cat "${place%/*}/$filename" > "$archive"
    fi
    [ "$(sha "$archive")" = "$archive_sha" ] || die 'archive SHA-256 mismatch'
    # bsdtar auto-detects several other archive filters. Only accept the declared one.
    magic=$(od -An -tx1 -N4 "$archive" | tr -d ' ')
    case $format/$magic in
        tar.gz/1f8b08*) ;;
        tar.zst/28b52ffd) command -v zstd >/dev/null || die 'legacy .tar.zst requires zstd; use a gzip pack' ;;
        *) die 'pack archive format mismatch' ;;
    esac
    # bsdtar escapes control characters. Match the complete names and require only regular
    # files before extraction. Numeric owners keep the size and mode columns unambiguous.
    /usr/bin/tar -tf "$archive" > "$tmp/names"
    /usr/bin/tar --numeric-owner -tvf "$archive" > "$tmp/list"
    awk -v names="$tmp/names" '
        NR==FNR { size[$1]=$2; row[NR]=$0; order[$1]=NR; next }
        {
            if ((getline p < names)!=1 || !(p in size) || $1 !~ /^-/ || $5 != size[p]) exit 1
            delete size[p]
            mode[order[p]]=($1 ~ /[xst]/ ? "0755" : "0644")
        }
        END {
            for (p in size) exit 1
            if ((getline p < names)!=0) exit 1
            for (i=1;i<=FNR;i++) print row[i], mode[i]
        }
    ' "$tmp/files" "$tmp/list" > "$tmp/verified" || die 'unexpected, duplicate or damaged pack member'
    mkdir "$tmp/payload"
    /usr/bin/tar -xkf "$archive" -C "$tmp/payload" --no-mac-metadata --no-same-owner \
        --no-same-permissions --no-xattrs --no-acls --no-fflags
    while read -r path size digest mode; do
        file=$tmp/payload/$path
        [ -f "$file" ] && [ ! -L "$file" ] || die 'invalid pack member'
        chmod "$mode" "$file"
        [ "$(stat -f %z "$file")" = "$size" ] && [ "$(sha "$file")" = "$digest" ] || die 'file SHA-256 mismatch'
    done < "$tmp/verified"
}

check_trust() {
    # WindowServer loads only a driver whose CDHashes are in the trust cache beside the kernel. The running one keeps the old
    # driver, so a pack that is not in there would take the desktop away at the next start.
    trust=${PIANO_BOOT_TRUST:-}
    [ -n "$trust" ] && [ -f "$trust" ] ||
        die 'cannot read the trust cache of the next start, so nothing was changed (run it as sudo piano-update install --pack)'
    # The number of modules (the kernel takes 40), their offsets, then module after module: 24 bytes of version, UUID and number
    # of entries, and 24 bytes for each entry, which starts with the CDHash.
    modules=$(od -An -tu4 -N4 "$trust" | tr -d ' ')
    case $modules in ''|*[!0-9]*) modules=0 ;; esac
    [ "$modules" -gt 0 ] && [ "$modules" -le 40 ] || die 'unknown form of the trust cache of the next start; nothing was changed'
    tail -c "+$((5 + 4 * modules))" "$trust" | hexdump -v -e '24/1 "%02x" "\n"' | awk -v modules="$modules" '
        length($0) != 48 || /[^0-9a-f]/ { bad=1; exit }
        !left {
            if (substr($0, 1, 8) != "02000000") { bad=1; exit }
            for (i=47; i>=41; i-=2)
                left=left * 256 + (index("0123456789abcdef", substr($0, i, 1)) - 1) * 16 + index("0123456789abcdef", substr($0, i + 1, 1)) - 1
            seen++
            next
        }
        { print substr($0, 1, 40); left-- }
        END { exit (bad || left || seen != modules) }' > "$tmp/trusted" ||
        die 'unknown form of the trust cache of the next start; nothing was changed'
    unknown=
    while read -r path size digest mode; do
        case $(od -An -tx1 -N4 "$tmp/payload/$path" | tr -d ' ') in
            cffaedfe) ;;
            cafebabe|cafebabf|cefaedfe) die "unexpected kind of Mach-O file: $path" ;;
            *) continue ;;
        esac
        code=$(/usr/bin/codesign -d --verbose=3 "$tmp/payload/$path" 2>&1 | sed -n 's/^CDHash=//p')
        [ "${#code}" = 40 ] || die "no code signature: $path"
        grep -Fxq -e "$code" "$tmp/trusted" || unknown="$unknown ${path##*/}"
    done < "$tmp/verified"
    [ -z "$unknown" ] || die "this tablet does not trust $name $version at its start (${unknown# }): the desktop would be gone after the next restart. Nothing was changed. A full system update brings a newer driver: Piano Monitor, or sudo piano-update stage-system --restart"
}

end_compiler() {
    # A program that takes up the new driver must not meet the old compiler. TERM lets a service finish the shader it is at, and
    # only the ones of this moment end: a later one has the new compiler.
    old=$(pgrep -x MTLCompilerService) || return 0
    kill $old 2>/dev/null || :
    sleep 1
    kill -KILL $old 2>/dev/null || :
}

shown() {       # shown FOLDER: the running system shows the driver of this copy of $ngpu
    # by a bundle in it, as install.sh's driver_shown
    for copy_bundle in "$1"/app-library/Frameworks/*.bundle; do
        view=$(stat -L -f %i "$R/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/${copy_bundle##*/}" 2>/dev/null) || continue
        [ "$(stat -f %i "$copy_bundle" 2>/dev/null)" != "$view" ] || return 0
    done
    return 1
}

clean_copies() {
    for copy in "$R$ngpu.shown" "$R$ngpu.next"; do
        if [ -e "$copy" ] || [ -L "$copy" ]; then shown "$copy" || rm -rf "$copy"; fi
    done
    if [ -d "$R$ngpu.next" ]; then mv "$R$ngpu.next" "$R$ngpu.shown"; fi
}

exchange() {    # both names in one step of the file system (renameatx_np with RENAME_SWAP)
    /usr/bin/perl -e 'exit(syscall(488, -2, $ARGV[0], -2, $ARGV[1], 2) == 0 ? 0 : 1)' "$R$ngpu.next" "$R$ngpu"
}

flush() {
    "$R/usr/local/libexec/PianoHelper" sync-volume "$R/Library" 2>/dev/null || [ -n "$R" ] || sync
}

# The running system goes on with the whole old driver, and the next start has the whole new one.
switch_driver() {
    flush
    saved=$((saved + 1))
    echo exchange > "$work/dest-$saved"
    stat -f %i "$R$ngpu" > "$work/old-$saved"
    exchange || die 'the folder of the driver could not be exchanged'
    flush
}

directory() {
    # Walk from the Data root. mkdir -p alone would follow an existing parent link.
    here=$R rest=${1#/}
    while [ -n "$rest" ]; do
        here=$here/${rest%%/*}
        [ ! -L "$here" ] || die 'symbolic link in pack destination'
        [ -d "$here" ] || mkdir "$here"
        case $rest in */*) rest=${rest#*/} ;; *) break ;; esac
    done
}

destinations() {
    group=${1%%/*} inside=${1#*/}
    case $name/$group in
        directmetal/metallib) echo "/usr/local/share/directmetal/$1" ;;
        directmetal/*)
            if [ -d "$R/Library/GPUBundles/$group" ]; then
                echo "/Library/GPUBundles/$1"
            else
                echo "/private/var/ngpu/app-library/Frameworks/$1"
                case $inside in
                    Contents/_CodeSignature/*) ;;
                    *) echo "/private/var/ngpu/addons/$1" ;;
                esac
            fi ;;
        directinfer/piano-ane)
            case $inside in
                libpiano_npu_skel.so) echo "/private/var/piano/npu-dsp/$inside" ;;
                *) echo "/usr/local/libexec/$inside" ;;
            esac ;;
        directinfer/fastrpc) echo "/usr/local/libexec/piano-fastrpc/$inside" ;;
        directinfer/*) echo "/usr/local/libexec/directinfer/$1" ;;
    esac
}

prepare() {
    prepared=$work/$name
    mkdir "$prepared"
    cp "$manifest" "$prepared/manifest.json"
    n=0
    while read -r path size digest mode; do
        mkdir -p "$prepared/${path%/*}"
        cp "$tmp/payload/$path" "$prepared/$path"
        [ "$(sha "$prepared/$path")" = "$digest" ] || die 'staged SHA-256 mismatch'
        destinations "$path" > "$work/dests"
        while read -r dest; do
            n=$((n + 1))
            kind=file rel=$path want=$digest
            case $dest in
                /private/var/ngpu/addons/"$bundle"/Contents/MacOS/*)
                    kind=link rel=links/$path mode=0755
                    link=/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/$path
                    mkdir -p "$prepared/${rel%/*}"
                    printf %s "$link" > "$prepared/$rel"
                    want=$(sha "$prepared/$rel")
                    ln -s "$link" "$work/new-$n" ;;
                *)
                    cp "$prepared/$path" "$work/new-$n"
                    [ "$(sha "$work/new-$n")" = "$digest" ] || die 'installed copy SHA-256 mismatch' ;;
            esac
            printf '%s\t%s\t1\t%s\troot\twheel\t%s\tfiles/%s/%s\t%s\t-\n' \
                "$name" "$kind" "$mode" "$want" "$name" "$rel" "$dest"
        done < "$work/dests"
    done < "$tmp/verified" > "$work/rows"
}

merge() {
    # Keep the OS and peer pack entries. Only the effective manifest controls retirements.
    [ ! -L "$1" ] || die 'symbolic link in installed file list'
    previous=$1
    [ -e "$previous" ] || previous=/dev/null
    awk -F '\t' -v pack="$name" -v retired="$2" '
        NR==FNR { replacing[tolower($9)]=1; next }
        /^#/ || /^$/ { print; next }
        NF<9 { exit 1 }
        tolower($9) in replacing { next }
        $1==pack { print $7, $8, $9 > retired; next }
        { print }
    ' "$work/rows" "$previous" || die 'cannot read installed file list'
    cat "$work/rows"
}

# All replacements are on the same volume. Back up each old inode before its rename,
# recording the destination first so an interrupt can unwind the changes in reverse.
publish() {
    case $1 in "$ngpu"/*)
        # In the copy, which nothing shows and nothing needs back.
        in_copy=$ngpu.next${1#"$ngpu"}
        directory "${in_copy%/*}"
        if [ -d "$R$in_copy" ] && [ ! -L "$R$in_copy" ]; then die 'occupied pack destination'; fi
        if [ -n "$2" ]; then mv -fh "$2" "$R$in_copy"; else rm -f "$R$in_copy"; fi
        return ;;
    esac
    directory "${1%/*}"
    target=$R$1
    next=$((saved + 1))
    backup=$work/old-$next
    printf '%s\n' "$1" > "$work/dest-$next"
    if [ -L "$target" ] || [ -f "$target" ]; then
        ln -P "$target" "$backup"
    elif [ -e "$target" ]; then
        [ "$1" = "$stage/files/$name" ] && [ -d "$target" ] || die 'occupied pack destination'
        saved=$next
        mv "$target" "$backup"
    else
        : > "$work/absent-$next"
    fi
    saved=$next
    if [ -n "$2" ]; then mv -fh "$2" "$target"; else rm -f "$target"; fi
}

restore() {
    IFS= read -r dest < "$work/dest-$saved" || return 1
    if [ "$dest" = exchange ]; then
        [ "$(stat -f %i "$R$ngpu")" = "$(cat "$work/old-$saved")" ] || exchange
        return
    fi
    target=$R$dest backup=$work/old-$saved
    if [ -d "$target" ] && [ ! -L "$target" ] && [ "$dest" = "$stage/files/$name" ]; then
        # A failed initial directory rename leaves the original in place.
        [ -e "$backup" ] || [ -L "$backup" ] || [ -f "$work/absent-$saved" ] || return 0
        mv "$target" "$work/discard" || return 1
    fi
    if [ -f "$work/absent-$saved" ]; then
        rm -f "$target"
    else
        mv -fh "$backup" "$target"
    fi
}

cleanup() {
    trap '' HUP INT TERM
    failed=0
    while [ "$saved" -gt 0 ]; do
        restore || failed=1
        saved=$((saved - 1))
    done
    rm -rf "$tmp"
    if [ "$copied" = 1 ]; then clean_copies || failed=1; fi
    [ "$failed" = 0 ] || die "rollback incomplete; backups retained in $work"
    if [ -n "$work" ]; then rm -rf "$work"; fi
}

retire() {
    while read -r digest source dest; do
        rel=${source#files/"$name"/}
        rel=${rel#links/}
        allowed "$rel" retired || die 'invalid previous pack entry'
        destinations "$rel" > "$work/dests"
        grep -Fxq -e "$dest" "$work/dests" || die 'invalid previous pack destination'
        directory "${dest%/*}"
        if [ -L "$R$dest" ]; then
            readlink -n "$R$dest" > "$work/link"
            have=$(sha "$work/link")
        elif [ -f "$R$dest" ]; then
            have=$(sha "$R$dest")
        else
            continue
        fi
        if [ "$have" = "$digest" ]; then publish "$dest" ''; fi
    done < "$work/retired"
}

activate() {
    directory "$state"
    [ ! -L "$R$state/install.lock" ] || die 'symbolic link in installer lock'
    exec 9>> "$R$state/install.lock"
    /usr/bin/lockf 9
    directory "$stage/files"
    work=$(mktemp -d "$R$stage/.pack-XXXXXXXX")
    prepare
    effective=$stage/manifest.packs.tsv
    previous=$R$effective
    [ -e "$previous" ] || previous=$R$stage/manifest.tsv
    : > "$work/retired"
    merge "$previous" "$work/retired" > "$work/manifest.tsv"
    receipt=$state/receipt.tsv
    if [ -f "$R$receipt" ]; then merge "$R$receipt" /dev/null > "$work/receipt.tsv"; fi

    if grep -Fq "$tab$ngpu/" "$work/rows"; then
        directory "$ngpu"
        clean_copies
        copied=1
        cp -cRp "$R$ngpu" "$R$ngpu.next"
    fi
    n=0 compiler=0
    while IFS="$tab" read -r _ kind _ _ _ _ digest _ dest _; do
        n=$((n + 1))
        case $kind:$dest in
            file:/Library/*/Contents/MacOS/libpiano_a830_compiler.dylib)     # in place: the running system sees it at once
                [ ! -f "$R$dest" ] || [ "$(sha "$R$dest")" = "$digest" ] || compiler=1 ;;
        esac
        publish "$dest" "$work/new-$n"
    done < "$work/rows"
    retire
    if [ "$copied" = 1 ]; then switch_driver; fi
    if [ -f "$work/receipt.tsv" ]; then publish "$receipt" "$work/receipt.tsv"; fi
    publish "$stage/files/$name" "$prepared"
    # Publish the boot list last. manifest.tsv and SHA256SUMS still identify the OS stage.
    publish "$effective" "$work/manifest.tsv"
    saved=0
    [ "$compiler" = 0 ] || end_compiler
}

saved=0 copied=0 work=''
tmp=$(mktemp -d)
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
manifest=$tmp/manifest.json
if [ "$remote" = 1 ]; then
    download "$base_url/$name.manifest.json" "$manifest" "$name manifest"
else
    [ -f "$place" ] || die 'missing pack manifest'
    cat "$place" > "$manifest"
fi
if [ -n "$pin" ]; then
    [ "$(sha "$manifest")" = "$pin" ] || die 'manifest SHA-256 mismatch'
fi
check_manifest
unpack
check_trust
if [ "$dry" = 1 ]; then
    echo "$name $version: verified"
else
    activate
    echo "$name $version: installed. It starts with the next restart; until then everything keeps the old driver"
fi
