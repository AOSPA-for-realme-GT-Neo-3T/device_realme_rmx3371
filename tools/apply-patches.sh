#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# Apply the platform patches in patches/ to the ROM checkout. Run it after every
# repo sync: a sync resets the patched repositories. Patches that are already in
# the tree are skipped.
#
#   patches/common/<repository path>/*.patch   every ROM
#   patches/<rom>/<repository path>/*.patch    only that ROM (aospa or lineage)

here=$(cd "$(dirname "$0")/.." && pwd)
top=$(cd "$here/../../.." && pwd)
sets=common
for rom in aospa lineage; do
    [ -d "$top/vendor/$rom" ] && sets="$sets $rom"
done
fail=0

for set in $sets; do
    [ -d "$here/patches/$set" ] || continue
    while IFS= read -r patch; do
        rel=${patch#"$here/patches/$set/"}
        repo=$top/$(dirname "$rel")
        # Look for the same change in the last commits first: when a later patch of the
        # series changes lines next to it, it can't be taken back on its own.
        id=$(git patch-id --stable < "$patch" | cut -d' ' -f1)
        if git -C "$repo" log -p --no-merges -30 | git patch-id --stable | grep -q "^$id " ||
                git -C "$repo" apply --check -R "$patch" 2>/dev/null; then
            echo "already applied: $rel"
        elif git -C "$repo" am -q "$patch"; then
            echo "applied: $rel"
        else
            git -C "$repo" am --abort 2>/dev/null
            echo "FAILED: $rel" >&2
            fail=1
        fi
    done < <(find "$here/patches/$set" -name '*.patch' | sort)
done

exit $fail
