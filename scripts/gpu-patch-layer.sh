#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# Operate on a dev overlay without changing the upstream patch or the source index.
# Called by gpu-sources.sh; paths, pin and requested action are explicit.
set -eu
action=$1 dir=$2 rev=$3 patch=$4 overlay=$5
scratch=$(mktemp -d "${TMPDIR:-/tmp}/idroid-gpu-layer.XXXXXX")
trap 'rm -rf "$scratch"' EXIT
export GIT_INDEX_FILE="$scratch/index"
git -C "$dir" read-tree "$rev"
[ ! -f "$patch" ] || git -C "$dir" apply --cached --whitespace=nowarn "$patch"
case "$action" in
    save)
        # The temporary index represents upstream + its iDroid main patch. Newly authored
        # files need intent-to-add only here; the owner's index remains untouched.
        git -C "$dir" add -N .
        git -C "$dir" diff --binary --full-index > "$scratch/overlay.patch"
        # Reject an unusable export before replacing the previous overlay.
        if [ -s "$scratch/overlay.patch" ]; then
            git -C "$dir" apply --cached --check "$scratch/overlay.patch"
        fi
        cp "$scratch/overlay.patch" "$overlay"
        ;;
    check)
        [ ! -s "$overlay" ] || git -C "$dir" apply --cached --whitespace=nowarn "$overlay"
        git -C "$dir" diff --quiet
        ;;
    *) echo "gpu-patch-layer.sh: action must be save or check" >&2; exit 2 ;;
esac
