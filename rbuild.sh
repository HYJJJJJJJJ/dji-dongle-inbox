#!/usr/bin/env bash
# Run ./build.sh on a remote Linux machine that has zig, then copy the outputs back.
# Handy when zig is not installed locally.
#
# Usage: REMOTE=user@host [RDIR=~/dji-dongle-inbox-build] [RZIG=/path/to/zig] ./rbuild.sh [target]
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
: "${REMOTE:?set REMOTE=user@host (an ssh destination with zig installed)}"
RDIR="${RDIR:-dji-dongle-inbox-build}"
target="${1:-djagent}"

rsync -a --delete --exclude .git/ --exclude out/ --exclude .zig-cache/ --exclude src/gen/ \
    "$HERE/" "$REMOTE:$RDIR/"
ssh -o BatchMode=yes "$REMOTE" "cd '$RDIR' && ${RZIG:+ZIG='$RZIG'} ./build.sh '$target'"
mkdir -p "$HERE/out"
case "$target" in
    all) names="djagent qmicli djagent-mock" ;;
    *)   names="$target" ;;
esac
for n in $names; do
    scp -q "$REMOTE:$RDIR/out/$n" "$HERE/out/$n"
    ls -l "$HERE/out/$n"
done
