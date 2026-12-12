# SPDX-License-Identifier: GPL-2.0-only
"""Prepare the Haswell MRC memory map used by the M4800 Intel graphics build."""

import argparse
import hashlib
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()

    image = bytearray(args.source.read_bytes())
    # These policy fields are specific to this revision of Intel's PEI v15.
    stock_sha256 = "d368ba45096a3b5490ed27014e1f9004bc363434ffdce0c368c08a89c4746722"
    if hashlib.sha256(image).hexdigest() != stock_sha256:
        parser.exit(1, "Unsupported MRC input. Supply the original Haswell PEI v15 mrc.bin.\n")

    # ECX points to coreboot's PEI structure. Combine the two adjacent
    # 16-bit immediate stores to make room for a load of igd_stolen_units.
    # AL is overwritten at 0x33a8; none of these instructions change flags.
    image[0x3381:0x339A] = bytes.fromhex(
        "c7 85 6e fa ff ff 48 08 02 00 "  # [ebp-592h]: 2120 MiB hole, 2 MiB GTT
        "8a 81 e6 04 00 00 "              # mov al, [ecx+4e6h]
        "88 85 72 fa ff ff "              # mov [ebp-58eh], al (32 MiB units)
        "90 90 90"
    )
    args.output.write_bytes(image)


if __name__ == "__main__":
    main()
