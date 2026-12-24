#!/bin/bash
# List every repository of the ROM checkout that differs from what the manifest says:
# uncommitted changes, untracked files, or local commits not on the synced revision.
#
#   device/realme/rmx3371_mainline/tools/rom-changes.sh [--save DIR]
#
# Run from the top of the checkout. Repositories that belong to us (remote "rmx" in
# manifest/rmx3371_mainline.xml) are marked OURS: commit and push there. Anything else
# is a change to the ROM or to an upstream repo: move it into our trees, fork it, or
# send it upstream, or a repo sync will drop it. --save DIR writes each change as a
# patch (uncommitted and committed) so nothing is lost before a sync.
#
# It checks several repositories at a time. Set JOBS to change how many.
set -u
[ -f .repo/project.list ] || { echo "run from the top of the repo checkout" >&2; exit 1; }
save=""
[ "${1:-}" = "--save" ] && { mkdir -p "${2:?--save needs a directory}"; save=$(cd "$2" && pwd); }

manifest="$(dirname "$0")/../manifest/rmx3371_mainline.xml"
ours=$(grep -o 'path="[^"]*"[^>]*remote="rmx"' "$manifest" 2>/dev/null | sed 's/path="\([^"]*\)".*/\1/')
branch=$(git -C .repo/manifests rev-parse --abbrev-ref --symbolic-full-name '@{u}' 2>/dev/null | sed 's#.*/##')

check() {
    local p=$1 kind="ROM/UPSTREAM" ahead=0 dirty base index f
    [ -d "$p/.git" ] || [ -f "$p/.git" ] || return 0
    dirty=$(git -C "$p" status --porcelain 2>/dev/null | wc -l)
    # repo keeps the synced revision of every project in refs/remotes/m/<manifest branch>
    base=$(git -C "$p" rev-parse -q --verify "refs/remotes/m/$branch" 2>/dev/null)
    [ -n "$base" ] && ahead=$(git -C "$p" rev-list --count "$base..HEAD" 2>/dev/null || echo 0)
    [ "$dirty" = 0 ] && [ "$ahead" = 0 ] && return 0
    grep -qxF "$p" <<< "$ours" && kind="OURS"
    printf '%-13s %4s uncommitted %4s commits  %s\n' "$kind" "$dirty" "$ahead" "$p"
    [ -n "$save" ] || return 0
    f="$save/${p//\//_}"
    if [ "$dirty" != 0 ]; then
        # on a copy of the index, so that staged changes stay staged
        index=$(mktemp)
        cp "$(git -C "$p" rev-parse --path-format=absolute --git-path index)" "$index"
        GIT_INDEX_FILE=$index git -C "$p" add -A
        GIT_INDEX_FILE=$index git -C "$p" diff --cached --binary HEAD > "$f.uncommitted.patch"
        rm -f "$index"
    fi
    [ "$ahead" = 0 ] || git -C "$p" format-patch -q -o "$f.commits" "$base..HEAD"
}
export -f check
export save ours branch

found=$(xargs -P "${JOBS:-$(nproc)}" -I{} bash -c 'check "$1"' _ {} < .repo/project.list | sort -k6)
[ -n "$found" ] && echo "$found"
echo "$(wc -l < .repo/project.list) projects checked, $(grep -c . <<< "$found") changed${save:+, patches in $save}"
