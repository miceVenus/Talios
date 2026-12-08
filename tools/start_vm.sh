#!/usr/bin/env bash
set -eu

binaries=$1
shift
mkdir -p bin
# Keep the same lock while preparing the media and while Bochs uses them.
exec 9>bin/talios-vm.lock
if ! flock -n 9; then
    echo "The Talios VM is already using bin/talios-4g.img." >&2
    exit 1
fi
if [[ -e bin/talios-4g.img.lock ]]; then
    echo "Bochs has locked bin/talios-4g.img. Check the existing VM before updating its media." >&2
    exit 1
fi
python3 -B tools/vm_images.py boot bin/talios-boot.img --bin-dir "$binaries"
python3 -B tools/vm_images.py disk bin/talios-4g.img --bin-dir "$binaries"
exec "$@"
