#!/bin/bash
# List every repository of the ROM checkout that differs from what the manifest says:
# uncommitted changes, untracked files, or local commits not on the synced revision.
#
#   device/realme/spartan_mainline/tools/rom-changes.sh [--save DIR]
#
# Run from the top of the checkout. Repositories that belong to us (remote "rmx" in
# manifest/spartan_mainline.xml) are marked OURS: commit and push there. Anything else
# is a change to the ROM or to an upstream repo: move it into our trees, fork it, or
# send it upstream, or a repo sync will drop it. --save DIR writes each change as a
# patch (uncommitted and committed) so nothing is lost before a sync.
set -u
top=$(pwd)
[ -f .repo/project.list ] || { echo "run from the top of the repo checkout" >&2; exit 1; }
save=""
[ "${1:-}" = "--save" ] && { save=${2:?--save needs a directory}; mkdir -p "$save"; }

manifest="$(dirname "$0")/../manifest/spartan_mainline.xml"
ours=$(grep -o 'path="[^"]*"[^>]*remote="rmx"' "$manifest" 2>/dev/null | sed 's/path="\([^"]*\)".*/\1/')
branch=$(git -C .repo/manifests rev-parse --abbrev-ref --symbolic-full-name '@{u}' 2>/dev/null | sed 's#.*/##')

n=0; found=0
while read -r p; do
    n=$((n + 1))
    [ -d "$p/.git" ] || [ -f "$p/.git" ] || continue
    dirty=$(git -C "$p" status --porcelain 2>/dev/null | wc -l)
    # repo keeps the synced revision of every project in refs/remotes/m/<manifest branch>
    base=$(git -C "$p" rev-parse -q --verify "refs/remotes/m/$branch" 2>/dev/null)
    ahead=0
    [ -n "$base" ] && ahead=$(git -C "$p" rev-list --count "$base..HEAD" 2>/dev/null || echo 0)
    [ "$dirty" = 0 ] && [ "$ahead" = 0 ] && continue
    found=$((found + 1))
    kind="ROM/UPSTREAM"
    echo "$ours" | grep -qx "$p" && kind="OURS"
    printf '%-13s %4s uncommitted %4s commits  %s\n' "$kind" "$dirty" "$ahead" "$p"
    if [ -n "$save" ]; then
        f="$save/$(echo "$p" | tr / _)"
        ( cd "$p" && git add -A -N . && git diff --binary HEAD > "$f.uncommitted.patch"; git reset -q )
        [ "$ahead" != 0 ] && git -C "$p" format-patch -q -o "$f.commits" "$base..HEAD"
        [ -s "$f.uncommitted.patch" ] || rm -f "$f.uncommitted.patch"
    fi
done < .repo/project.list
echo "$n projects checked, $found changed${save:+, patches in $save}"
