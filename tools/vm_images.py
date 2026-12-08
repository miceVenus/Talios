"""Prepare the Talios boot floppy or persistent 4 GiB IDE disk."""
import argparse
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "checks"))
from swap_image import PAGE, add_swap


FLOPPY_BYTES = 1440 * 1024
DISK_BYTES = 4 << 30
SWAP_MIB = 512
FAT_BYTES = DISK_BYTES - (SWAP_MIB << 20) - PAGE


def verify_disk(path):
    with path.open("rb") as image:
        boot = image.read(512)
        if (path.stat().st_size != DISK_BYTES or boot[510:] != b"\x55\xaa" or
                boot[82:90] != b"FAT32   " or struct.unpack_from("<H", boot, 11)[0] != 512 or
                struct.unpack_from("<I", boot, 32)[0] * 512 != FAT_BYTES):
            raise ValueError(f"{path} does not contain the expected Talios FAT32 volume")
        image.seek(FAT_BYTES)
        if image.read(12) != struct.pack("<8sI", b"TALSWAP1", (SWAP_MIB << 20) // PAGE):
            raise ValueError(f"{path} does not contain the expected Talios swap extent")


def prepare(kind, output, binaries):
    mcopy = shutil.which("mcopy") or ROOT / ".cache/mtools/usr/bin/mcopy"
    if not Path(mcopy).is_file():
        raise ValueError("install mtools to provide mcopy")

    floppy = kind == "boot"
    files = ["loader.bin", "kernel.bin"] if floppy else ["init.bin"]
    boot = (binaries / "boot.bin").read_bytes()[:512] if floppy else None
    if floppy and (len(boot) != 512 or boot[510:] != b"\x55\xaa"):
        raise ValueError("boot.bin is missing its boot sector signature")
    exists = output.exists()
    if exists:
        if floppy:
            with output.open("rb") as image:
                sector = image.read(512)
            if output.stat().st_size != FLOPPY_BYTES or sector[11:36] != boot[11:36]:
                raise ValueError(f"{output} does not contain the expected FAT12 floppy")
        else:
            verify_disk(output)
        # Guest writes can change the image mtime independently of the build.
        changed = []
        for name in files:
            result = subprocess.run([mcopy, "-i", output, "::" + name.upper(), "-"],
                                    capture_output=True)
            if result.returncode or result.stdout != (binaries / name).read_bytes():
                changed.append(name)
        files = changed
        if not files and (not floppy or sector == boot):
            return

    # Publish only a complete image. Updating init on a full guest disk, or an
    # interrupted copy, must leave the previous disk and all guest files intact.
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as work:
        staged = Path(work) / "image"
        if exists:
            subprocess.run(["cp", "--reflink=auto", "--sparse=always", "--", output, staged],
                           check=True)
        else:
            with staged.open("xb") as image:
                image.truncate(FLOPPY_BYTES if floppy else FAT_BYTES)
            # -a keeps the exact volume length rather than rounding it down to
            # the FAT geometry's last complete track. The kernel probes this LBA.
            fmt = ["-F", "12", "-s", "1"] if floppy else ["-F", "32", "-s", "8", "-a"]
            subprocess.run(["mkfs.fat", "-S", "512", *fmt, staged], check=True)
        for name in files:
            subprocess.run([mcopy, "-o", "-i", staged, binaries / name, "::" + name.upper()],
                           check=True)
        if floppy:
            with staged.open("r+b") as image:
                image.write(boot)
        elif not exists:
            subprocess.run([mcopy, "-i", staged, "-", "::KEYBOARD.DEV"], input=b"", check=True)
            with staged.open("r+b") as image:
                add_swap(image, SWAP_MIB)
            verify_disk(staged)
        staged.replace(output)
        print(f"{'Updated' if exists else 'Created'} {output}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kind", choices=["boot", "disk"])
    parser.add_argument("output", type=Path)
    parser.add_argument("--bin-dir", type=Path, default=Path("bin"))
    args = parser.parse_args()
    try:
        prepare(args.kind, args.output, args.bin_dir)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
