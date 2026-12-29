#!/usr/bin/env bash
#
# run_local_matrix_vm.sh - run run_local_matrix.py's Linux targets in an Ubuntu 24.04 Lima VM
# on a Mac, on the Mac's own architecture.
#
# Usage:
#   run_local_matrix_vm.sh [run_local_matrix.py arguments]
#   run_local_matrix_vm.sh --only asan tsan
#   run_local_matrix_vm.sh --tier 1
#
# The first run creates and provisions the VM (needs network).  run_remote_matrix.sh does the
# rest; the logs come back to ~/tmp/matrix-lima-$VM.
#
# The VM is plain: no mounts and no port forwarding, so nothing it listens on reaches the Mac.
# It gets 4 CPUs by default, the M1's performance core count.  macOS still runs the VM's
# threads on both core types, so the timing tests are noisier here than on CI.
#
# Environment: LIBPLCTAG_VM (default libplctag-matrix), LIBPLCTAG_VM_CPUS (4),
# LIBPLCTAG_VM_MEMORY (8, GiB), LIBPLCTAG_VM_DISK (60, GiB).

set -eu

VM=${LIBPLCTAG_VM:-libplctag-matrix}
CPUS=${LIBPLCTAG_VM_CPUS:-4}
MEMORY=${LIBPLCTAG_VM_MEMORY:-8}
DISK=${LIBPLCTAG_VM_DISK:-60}
REPO=$(cd "$(dirname "$0")/../../.." && pwd -P)
SSH_CONFIG=$HOME/.lima/$VM/ssh.config

if ! command -v limactl >/dev/null 2>&1; then
    echo "limactl is required: brew install lima" >&2
    exit 2
fi

if ! limactl list --quiet 2>/dev/null | grep -qx "$VM"; then
    echo "Creating VM $VM..."
    limactl create --name="$VM" --vm-type=vz --cpus="$CPUS" --memory="$MEMORY" --disk="$DISK" --plain --tty=false \
        template:ubuntu-24.04
    limactl start "$VM"

    echo "Provisioning VM $VM..."
    limactl shell "$VM" sudo bash -s <<'EOF'
set -eu
export DEBIAN_FRONTEND=noninteractive

# run_local_matrix.py runs every test step in an unprivileged user namespace; Ubuntu 24.04
# blocks those by default.
echo 'kernel.apparmor_restrict_unprivileged_userns=0' > /etc/sysctl.d/60-libplctag-userns.conf
sysctl -p /etc/sysctl.d/60-libplctag-userns.conf

apt-get update
apt-get install -y build-essential cmake ninja-build clang musl-tools valgrind python3 rsync ccache iproute2 curl bubblewrap \
    qemu-user-static binfmt-support

# Tier 2 cross compilers.  One the archive lacks for this host leaves its target as SKIP.
for pkg in gcc-s390x-linux-gnu g++-s390x-linux-gnu gcc-powerpc-linux-gnu g++-powerpc-linux-gnu \
           gcc-sparc64-linux-gnu g++-sparc64-linux-gnu gcc-powerpc64le-linux-gnu g++-powerpc64le-linux-gnu \
           gcc-riscv64-linux-gnu g++-riscv64-linux-gnu gcc-arm-linux-gnueabihf g++-arm-linux-gnueabihf \
           gcc-arm-linux-gnueabi g++-arm-linux-gnueabi; do
    apt-get install -y "$pkg" || echo "Not available on this host: $pkg"
done

# Ubuntu registers no qemu-arm handler on arm64, which assumes the CPU runs 32-bit ARM itself.
# Apple silicon cannot, so armv7hf and armv6 need qemu.  Magic and mask from qemu's
# qemu-binfmt-conf.sh.
echo ':qemu-arm:M::\x7fELF\x01\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\x28\x00:\xff\xff\xff\xff\xff\xff\xff\x00\xff\xff\xff\xff\xff\xff\xff\xff\xfe\xff\xff\xff:/usr/bin/qemu-arm-static:F' \
    > /etc/binfmt.d/qemu-arm.conf
systemctl restart systemd-binfmt
EOF
fi

if [ "$(limactl list --format '{{.Status}}' "$VM")" != "Running" ]; then
    limactl start "$VM"
fi

MATRIX_SSH="ssh -F $SSH_CONFIG" exec "$REPO/src/tests/scripts/run_remote_matrix.sh" "lima-$VM" "$@"
