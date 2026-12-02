"""Create a new Talios FAT32 disk image with a dedicated swap extent."""
import argparse
from pathlib import Path
import shutil
import struct

PAGE = 4096


def add_swap(image, mib):
    """The caller owns this newly created, whole-volume FAT32 image."""
    image.seek(0)
    boot = image.read(512)
    image.seek(0, 2)
    if (len(boot) != 512 or boot[510:] != b"\x55\xaa" or
            struct.unpack_from("<H", boot, 11)[0] != 512 or
            struct.unpack_from("<I", boot, 32)[0] * 512 != image.tell() or
            boot[82:90] != b"FAT32   "):
        raise ValueError("expected a whole-volume FAT32 image without trailing data")
    if not 1 <= mib <= 1023:
        raise ValueError("swap size must be 1..1023 MiB")
    pages = (mib << 20) // PAGE
    end = image.tell() + (pages + 1) * PAGE
    image.write(struct.pack("<8sI", b"TALSWAP1", pages))
    image.truncate(end)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--mib", type=int, default=64)
    args = parser.parse_args()
    with args.source.open("rb") as source, args.output.open("x+b") as output:
        try:
            shutil.copyfileobj(source, output)
            add_swap(output, args.mib)
        except Exception:
            args.output.unlink()
            raise
