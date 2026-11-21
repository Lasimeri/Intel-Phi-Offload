#!/usr/bin/env bash
# oldroot-run.sh TREE COMMAND...: runs COMMAND (bash -c) in a private mount namespace where the
# project's recorded root "/media/1TB-NVMe/Xeon-Phi/Intel Phi Offload" is TREE (bind mount), so
# restored scripts that name that root run unmodified. Network and the rest of the file system
# are as they are; nothing outside the namespace sees the bind.
set -euo pipefail
TREE=$(realpath "$1"); shift
exec unshare -rm -- bash -c '
  set -e
  mount -t tmpfs none /media/1TB-NVMe/Xeon-Phi
  mkdir -p "/media/1TB-NVMe/Xeon-Phi/Intel Phi Offload"
  mount --bind "$0" "/media/1TB-NVMe/Xeon-Phi/Intel Phi Offload"
  cd "/media/1TB-NVMe/Xeon-Phi/Intel Phi Offload"
  bash -c "$1"' "$TREE" "$*"
