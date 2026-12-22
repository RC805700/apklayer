#!/bin/sh
# Import apps and their data from a stopped Waydroid into an apklayer instance.
#
#   tools/import-waydroid.sh [--instance ID] [--all | --apk-only | --data-only]
#                            [--with-cache] [--dry-run] [--list] [PACKAGE...]
#
# Without PACKAGE it lists the apps installed in Waydroid and asks which to
# import (numbers, 'a' for all); with PACKAGE... those are imported directly.
# --list prints them as rows (package, then "has data" or "apk only") and exits:
# what a user interface (the manager's Waydroid dialog) shows.
# Each app is imported whole: its APK and splits through `apklayer install` (the
# package manager then owns the code path) and its data beside it.
#
# Waydroid's Android data is a plain tree on the host: apps in
# ~/.local/share/waydroid/data/app, their private data in data/user/<n>/<pkg>
# (credential-encrypted, as /data/data) and data/user_de/<n>/<pkg> (device-encrypted),
# shared storage in data/media/0. Android user 0's credential-encrypted data is
# data/data/<pkg> on the host (/data/user/0 is only its mount point in the container,
# often an empty directory on the host); data/user/0/<pkg> is used when present.
# apklayer maps the same paths: an instance's
# app-data/<pkg>/app is /data/data, app-data/<pkg>/device is /data/user_de/0 and
# storage/emulated/0 is /sdcard (bridge/native/paths.c).
#
# The Waydroid data belongs to Android uids (10xxx) in 0700 directories, so the
# data copy runs as root through sudo; the result is chowned to the invoking user.
# Stop the session first (waydroid session stop): a running Android may have
# half-written databases.
#
# Not transferred: Android Keystore keys (Waydroid's keys live in its own
# keystore) - apps that encrypt tokens with them will ask to log in again - and
# the code of a system app that has no APK in data/app (its data is imported,
# nothing to install).
set -u
WD=${WAYDROID_DATA:-$HOME/.local/share/waydroid/data}
APKLAYER=${APKLAYER:-apklayer}
INST=default
MODE=all
CACHE=0
DRY=0
LIST=0
PKGS=
usage() { sed -n '2,32p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
while [ $# -gt 0 ]; do
    case $1 in
        --instance) INST=$2; shift 2 ;;
        --all) MODE=all; shift ;;
        --apk-only) MODE=apk; shift ;;
        --data-only) MODE=data; shift ;;
        --with-cache) CACHE=1; shift ;;
        --dry-run) DRY=1; shift ;;
        --list) LIST=1; shift ;;
        -h|--help) usage ;;
        -*) echo "import-waydroid: unknown option $1" >&2; usage ;;
        *) PKGS="$PKGS $1"; shift ;;
    esac
done
die() { echo "import-waydroid: $*" >&2; exit 1; }
say() { printf '%s\n' "$*"; }
[ -d "$WD" ] || die "no Waydroid data at $WD (set WAYDROID_DATA)"
if [ "$LIST" = 0 ]; then
if command -v waydroid >/dev/null 2>&1 && waydroid status 2>/dev/null | grep -q 'Session:.*RUNNING'; then
    die "the Waydroid session is running: stop it first (waydroid session stop)"
fi
ROOT=$("$APKLAYER" instances 2>/dev/null | awk -F '\t' -v id="$INST" '$1 == id { print $4 }')
[ -n "$ROOT" ] || die "no apklayer instance '$INST' (apklayer instances)"
[ -d "$ROOT" ] || die "instance '$INST' root $ROOT does not exist"
[ "$(id -u)" -ne 0 ] || die "run as your user, not root (the data copy uses sudo itself)"
if [ "$DRY" = 0 ]; then sudo -n true 2>/dev/null || die "sudo is needed for the data copy (passwordless sudo)"; fi
fi

# the package of an installed app directory (com.example.app-<hash>==: a package name never has '-')
all_pkgs() {
    for d in "$WD"/app/~~*/*/; do
        p=$(basename "$d"); echo "${p%%-*}"
    done | sort -u
}
has_data() {
    for d in "$WD/data/$1" "$WD"/user/*/"$1" "$WD"/user_de/*/"$1"; do [ -d "$d" ] && return 0; done
    return 1
}
# User 0's credential-encrypted data: data/data is the host's /data/data (the real user 0 directory; /data/user/0 is a mount
# point in the container and often empty on the host). Some images keep it under user/0 instead; other users (user/10, ...) are
# only taken when user 0 has no data at all.
user0_data() {
    for d in "$WD/data/$1" "$WD/user/0/$1"; do [ -d "$d" ] && { printf '%s\n' "$d"; return 0; }; done
    return 1
}
if [ "$LIST" = 1 ]; then
    apps=${XDG_DATA_HOME:-$HOME/.local/share}/applications
    for p in $(all_pkgs); do
        apk=$(ls "$WD"/app/~~*/"$p"-*/base.apk 2>/dev/null | head -1)
        [ -n "$apk" ] || apk=$(ls "$WD"/app/~~*/"$p"-*/*.apk 2>/dev/null | head -1)
        if has_data "$p"; then d="has data"; else d="apk only"; fi
        # Waydroid already extracted each app's name and icon into its desktop entry
        entry=$apps/waydroid.$p.desktop
        [ -f "$entry" ] || entry=/usr/share/applications/waydroid.$p.desktop
        label= icon=
        if [ -f "$entry" ]; then
            label=$(sed -n 's/^Name=//p' "$entry" | head -1)
            icon=$(sed -n 's/^Icon=//p' "$entry" | head -1)
        fi
        printf '%s\t%s\t%s\t%s\t%s\n' "$p" "$d" "$apk" "$label" "$icon"
    done
    exit 0
fi
if [ -z "$PKGS" ]; then
    [ "$MODE" = all ] || die "name a package (or --all)"
    LIST=$(all_pkgs)
    [ -n "$LIST" ] || die "no apps in $WD/app"
    say "Apps in Waydroid ($WD):"
    NAMES=; n=0
    for p in $LIST; do
        n=$((n+1)); NAMES="$NAMES $p"
        has_data "$p" && d="has data" || d="apk only"
        say "  $n) $p ($d)"
    done
    printf 'Import which? numbers separated by spaces, a = all, Enter = none: '
    read -r answer || exit 0
    case $answer in
        ''|q|Q) say "nothing selected"; exit 0 ;;
        a|A|all) PKGS=$NAMES ;;
        *)
            PKGS=
            for tok in $answer; do
                case $tok in *[!0-9]*) die "not a number: $tok" ;; esac
                p=$(echo $NAMES | cut -d' ' -f "$tok")
                [ -n "$p" ] || die "no app number $tok"
                PKGS="$PKGS $p"
            done ;;
    esac
fi

RSYNC="rsync -rlpt --no-xattrs --no-acls"
[ "$CACHE" = 1 ] || RSYNC="$RSYNC --exclude=/cache/ --exclude=/code_cache/"
import_data() { # import_data <src> <dst> <what>
    [ -d "$1" ] || return 1
    say "  $3 $1 -> $2"
    if [ "$DRY" = 0 ]; then
        mkdir -p "$2" || return 1
        sudo $RSYNC "$1/" "$2/" && sudo chown -R "$(id -u):$(id -g)" "$2"
    fi
}
for pkg in $PKGS; do
    say "$pkg"
    if [ "$MODE" != data ]; then
        apks=$(ls "$WD"/app/~~*/"$pkg"-*/*.apk 2>/dev/null)
        if [ -n "$apks" ]; then
            say "  install: $apks"
            if [ "$DRY" = 0 ]; then "$APKLAYER" --instance "$INST" install $apks || die "install of $pkg failed"; fi
        else
            say "  no APK in $WD/app (a system app): data only"
        fi
    fi
    if [ "$MODE" != apk ]; then
        src=$(user0_data "$pkg")
        if [ -n "$src" ]; then
            import_data "$src" "$ROOT/app-data/$pkg/app" "data (Android user 0):"
        else
            for d in "$WD"/user/*/"$pkg"; do
                if [ -d "$d" ]; then
                    u=${d#*/user/}; u=${u%%/*}
                    import_data "$d" "$ROOT/app-data/$pkg/app" "data (Android user $u):"
                fi
            done
        fi
        src_de= u=
        for d in "$WD"/user_de/0/"$pkg" "$WD"/user_de/*/"$pkg"; do
            if [ -d "$d" ]; then
                src_de=$d; u=${d#*/user_de/}; u=${u%%/*}
                break
            fi
        done
        [ -n "$src_de" ] && import_data "$src_de" "$ROOT/app-data/$pkg/device" "device data (Android user $u):"
        for what in data obb; do
            import_data "$WD/media/0/Android/$what/$pkg" "$ROOT/storage/emulated/0/Android/$what/$pkg" "external $what:"
        done
    fi
done
say "done - run it: $APKLAYER --instance $INST run <package>"
