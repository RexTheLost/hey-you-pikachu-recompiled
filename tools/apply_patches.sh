#!/bin/sh
# Apply our patches to pinned submodules (idempotent). Run from the repo root.
#   patches/<submodule>/*.patch  ->  lib/<submodule>
set -e
for dir in patches/*/; do
    sub=$(basename "$dir")
    for p in "$dir"*.patch; do
        # The full F3DAM transform replaces the scale-only hunk from 0002.
        if [ "$p" = "patches/rt64/0002-f3dam-texture-t-scale.patch" ] &&
           git -C lib/rt64 apply --reverse --check ../../patches/rt64/0007-f3dam-texture-transform.patch 2>/dev/null; then
            echo "superseded: $p"
            continue
        fi
        if git -C "lib/$sub" apply --reverse --check "../../$p" 2>/dev/null; then
            echo "already applied: $p"
        else
            git -C "lib/$sub" apply "../../$p" && echo "applied: $p"
        fi
    done
done
