#!/bin/sh
#
# setup_mips_compilers.sh - install the MIPS cross compilers for run_local_matrix.py on a Debian
# or Ubuntu machine whose own release no longer has them.
#
# Usage:
#   sudo setup_mips_compilers.sh
#   setup_mips_compilers.sh ROOT BIN     (elsewhere, without root)
#
# Unpacks Debian 12, which has them, into ROOT (default /opt/mips-cross, about 550 MB) and puts one
# command per compiler into BIN (default /usr/local/bin) that runs it in there.  Nothing else on the
# machine changes; to undo it, delete ROOT and BIN/mips*-linux-gnu*.  Needs mmdebstrap and bubblewrap.

set -eu

ROOT=${1:-/opt/mips-cross}
BIN=${2:-/usr/local/bin}
TRIPLES="mips-linux-gnu mipsel-linux-gnu mips64el-linux-gnuabi64"

PACKAGES=
for t in $TRIPLES; do
    PACKAGES="$PACKAGES,gcc-$t,g++-$t"
done

# mmdebstrap refuses chrootless mode as root.  "extract" only unpacks, so no package script runs either way.
MODE=chrootless
if [ "$(id -u)" -eq 0 ]; then
    MODE=root
fi

mmdebstrap --mode=$MODE --variant=extract --include="${PACKAGES#,}" bookworm "$ROOT"
mkdir -p "$ROOT/dev" "$ROOT/proc" "$ROOT/home" "$ROOT/tmp" "$BIN"

for t in $TRIPLES; do
    for tool in gcc g++; do
        cat > "$BIN/$t-$tool" <<WRAPPER
#!/bin/sh
exec bwrap --ro-bind $ROOT / --dev-bind /dev /dev --proc /proc --bind /home /home --bind /tmp /tmp \\
    --chdir "\$PWD" /usr/bin/$t-$tool "\$@"
WRAPPER
        chmod 755 "$BIN/$t-$tool"
    done
    "$BIN/$t-gcc" --version | head -n 1
done
