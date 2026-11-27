#!/usr/bin/env bash
# Build km225-pappl in a throwaway Fedora container (the host has no compiler
# or PAPPL headers).  Only system PAPPL/libcups are used.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-$HERE/build}
mkdir -p "$OUT"

sudo podman run --rm -v "$HERE:/src:Z" -v "$OUT:/out:Z" \
    quay.io/fedora/fedora:latest bash -c '
      set -e
      dnf -y -q --setopt=install_weak_deps=False install \
          gcc make pappl-devel cups-devel >/dev/null
      cd /src
      cc -O2 -Wall -Wextra -std=gnu11 -I/usr/include \
          -o /out/km225-pappl src/km225-pappl.c \
          -lpappl -lcups -lcupsimage -lusb-1.0
      /out/km225-pappl --version || true
    '
echo "Built $OUT/km225-pappl"
