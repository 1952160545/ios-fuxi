#!/usr/bin/env python3
"""Pull the fuxi persistent console log through the loader.

The kernel writes its console ring into the last 1025 blocks of userdata
(sweetlog=1). The loader can read that partition before it hands off to XNU,
so this works even when the running kernel has no USB at all.

Requires the loader image built with shim/fuxi-probe/ufslog.c, booted and
still inside its monitor window (no launch request sent).

    sweetlog-over-loader.py OUT.txt [--blocks 1025]
"""
import argparse
from pathlib import Path
import subprocess
import sys
import time

import usb.core
import usb.util

REQ = 0x5E
MAGIC = 0x4C47          # 'GL'
BLOCK = 4096
STATUS_ERR = 0xBAD00000


def device():
    backend = None
    try:
        # pyusb's default lookup misses libusb_package's DLL (backend is None,
        # devices silently disappear); bind it explicitly.
        import libusb_package
        backend = libusb_package.get_libusb1_backend()
    except Exception:
        pass
    devs = list(usb.core.find(find_all=True, idVendor=0x1209, idProduct=0x0001, backend=backend))
    devs = [d for d in devs if usb.util.get_string(d, d.iProduct) == 'Fuxi hardware probe']
    if len(devs) != 1:
        raise SystemExit(f'expected exactly one Fuxi loader probe, found {len(devs)}')
    return devs[0]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('out', type=Path)
    ap.add_argument('--blocks', type=int, default=1025)
    args = ap.parse_args()

    dev = device()
    raw = bytearray()
    t0 = time.monotonic()
    for i in range(args.blocks):
        data = bytes(dev.ctrl_transfer(0xC0, REQ, MAGIC, i, BLOCK, 5000))
        if len(data) != BLOCK:
            raise SystemExit(f'short response at block {i}: {len(data)} bytes')
        if i == 0 and int.from_bytes(data[:4], 'little') & 0xFFFF0000 == STATUS_ERR:
            code = int.from_bytes(data[:4], 'little') & 0xFFFF
            raise SystemExit(f'loader refused: ufslog status {code} '
                             '(1-3 bring-up, 11-17 gpt, 20-21 read)')
        raw += data
    dt = time.monotonic() - t0
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(bytes(raw))
    print(f'{args.out}: {len(raw)} bytes from {args.blocks} blocks in {dt:.1f}s', flush=True)

    # The same parser the recovery path uses.
    parser = Path(__file__).with_name('sweet-log.py')
    if parser.exists():
        subprocess.run([sys.executable, str(parser), str(args.out), str(args.out) + '.txt'], check=False)


if __name__ == '__main__':
    main()
