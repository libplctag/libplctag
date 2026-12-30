#!/usr/bin/env bash
#
# run_remote_matrix.sh - run run_local_matrix.py on a Linux machine, from any machine that has
# this working tree.
#
# Usage:
#   run_remote_matrix.sh [USER@]HOST [run_local_matrix.py arguments]
#   run_remote_matrix.sh myserver
#   run_remote_matrix.sh myserver --only s390x mips
#
# Copies the working tree, uncommitted changes included, to ~/tmp/matrix-src on HOST and runs the
# matrix there.  Then copies the report, and the logs of failed targets, back to ~/tmp/matrix-HOST.
# Files that git ignores are not copied.  HOST needs ssh by key, rsync and python3.  Do not pass
# --out.
#
# The run on HOST outlives this script: after Ctrl-C or a lost connection it goes on, and its
# result is in ~/tmp/matrix/report.txt there.  To stop it:  ssh HOST pkill -f run_local_matrix.py
#
# Environment: MATRIX_SSH, the ssh command (default "ssh -o ServerAliveInterval=30").

set -eu

if [ $# -lt 1 ]; then
    echo "Usage: $0 [USER@]HOST [run_local_matrix.py arguments]" >&2
    exit 2
fi

HOST=$1
shift
SSH=${MATRIX_SSH:-ssh -o ServerAliveInterval=30}
REPO=$(cd "$(dirname "$0")/../../.." && pwd -P)
LOGS=$HOME/tmp/matrix-$HOST
COMMIT=$(git -C "$REPO" describe --always --dirty --exclude='*' --abbrev=40)

# quoted for the remote shell; printf with no arguments would pass one empty argument.
ARGS=
if [ $# -gt 0 ]; then
    ARGS=$(printf '%q ' "$@")
fi

# A run in progress is reading this tree.
if $SSH "$HOST" "mkdir -p tmp/matrix tmp/matrix-src && ! flock -n tmp/matrix/lock true"; then
    echo "A matrix run is in progress on $HOST." >&2
    exit 1
fi

echo "Copying the working tree to $HOST..."
rsync -az --delete --exclude /.git/ --filter=':- .gitignore' -e "$SSH" "$REPO/" "$HOST:tmp/matrix-src/"

rc=0
$SSH "$HOST" "cd tmp/matrix-src || exit 1
    LIBPLCTAG_COMMIT=$COMMIT nohup python3 src/tests/scripts/run_local_matrix.py $ARGS > ~/tmp/matrix.out 2>&1 < /dev/null &
    tail -n +1 -f --pid=\$! ~/tmp/matrix.out
    wait \$!" || rc=$?

echo "Copying logs to $LOGS..."
mkdir -p "$LOGS"
rsync -az --delete --exclude '/*/build/' --exclude '/*/root/' -e "$SSH" "$HOST:tmp/matrix/" "$LOGS/" || true

exit $rc
