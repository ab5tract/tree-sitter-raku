#!/usr/bin/env python3
"""Broken copies of real files, for the driver's `check` mode.

    mutate.py SEED COUNT LIST ROOT OUT

Takes COUNT files at random from LIST (one path a line, below ROOT), cuts
bytes out of each and puts delimiters in, and writes them to OUT.
"""
import os
import random
import sys

PIECES = [b"/", b"<", b">", b"'", b'"', b"{", b"}", b"(", b")", b"[", b"]", b"\\", b"#", b"#`(", b"\n", b";", b"$", b"@", b"%", b"&",
          "»".encode(), "«".encode(), "「".encode(), b"q:to/X/", b"qq[", b"s{", b"tr/", b"rx:i/", b"token t {", b"=begin pod\n", b"=end pod\n",
          b"...", b"??", b"!!", b"is ", b"nqp::", b"\xff", b"\x00", b"\xe2\x80"]


def main():
    seed, count, listing, root, out = int(sys.argv[1]), int(sys.argv[2]), *sys.argv[3:6]
    rng = random.Random(seed)
    with open(listing) as f:
        paths = f.read().splitlines()
    os.makedirs(out, exist_ok=True)
    for i in range(count):
        with open(os.path.join(root, rng.choice(paths)), "rb") as f:
            data = bytearray(f.read())
        if len(data) > 40000:
            at = rng.randrange(len(data) - 40000)
            data = data[at:at + 40000]
        for _ in range(rng.randint(1, 30)):
            at = rng.randint(0, len(data))
            if rng.random() < 0.4:
                del data[at:at + rng.randint(1, 40)]
            else:
                data[at:at] = rng.choice(PIECES)
        with open(os.path.join(out, f"{i:05}.raku"), "wb") as f:
            f.write(data)


main()
