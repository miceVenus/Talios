#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "$0")/.." && pwd)
source_dir=${BOCHS_SRC:-"$HOME/bochs"}
output=${1:-"$root/bin/tools/bochs-smp"}
if [[ ! -x "$source_dir/configure" ]]; then
    echo "Set BOCHS_SRC to the Bochs 3.0 source directory (tried $source_dir)." >&2
    exit 1
fi

# Bochs includes generated headers relative to its source. Build a private,
# clean copy so an existing single-CPU build cannot supply stale objects.
work=$(mktemp -d /tmp/talios-bochs.XXXXXXXX)
staged=
trap 'rm -rf -- "$work"; if [[ -n "$staged" ]]; then rm -f -- "$staged"; fi' EXIT
tar -C "$source_dir" --exclude=.git --exclude=.libs --exclude='./bochs' \
    --exclude='*.o' --exclude='*.lo' --exclude='*.a' --exclude='*.la' -cf - . |
    tar -C "$work" -xf -

jobs=${JOBS:-$(nproc)}
if [[ -z ${JOBS:-} && $jobs -gt 8 ]]; then jobs=8; fi
(
    cd -- "$work"
    ./configure --with-x11 --with-nogui --enable-smp --enable-cpu-level=6 \
        --enable-x86-64 --enable-avx --enable-evex --enable-vmx=2 --enable-svm \
        --enable-cet --enable-3dnow --enable-pci --enable-hpet \
        CFLAGS="${CFLAGS:--O1}" CXXFLAGS="${CXXFLAGS:--O1}"
    make -j"$jobs" bochs
)

mkdir -p -- "$(dirname -- "$output")"
staged=$(mktemp -- "$output.XXXXXXXX")
install -m 755 -- "$work/bochs" "$staged"
mv -f -- "$staged" "$output"
staged=
echo "Built $output"
