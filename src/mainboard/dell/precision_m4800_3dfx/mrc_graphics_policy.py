# SPDX-License-Identifier: GPL-2.0-only
"""Prepare the Haswell MRC memory map used by the M4800 Intel graphics build."""

import argparse
import hashlib
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("graphics_mib", type=int, choices=(32, 64))
    args = parser.parse_args()

    image = bytearray(args.source.read_bytes())
    # These policy fields are specific to this revision of Intel's PEI v15.
    stock_sha256 = "d368ba45096a3b5490ed27014e1f9004bc363434ffdce0c368c08a89c4746722"
    if hashlib.sha256(image).hexdigest() != stock_sha256:
        parser.exit(1, "Unsupported MRC input. Supply the original Haswell PEI v15 mrc.bin.\n")

    # The PCI hole is a 16-bit MiB count. Graphics data is in 32 MiB units.
    # Preserve the intervening 2 MiB GTT setting.
    image[0x3388:0x338A] = (2120).to_bytes(2, "little")
    image[0x3399] = args.graphics_mib // 32
    args.output.write_bytes(image)


if __name__ == "__main__":
    main()
