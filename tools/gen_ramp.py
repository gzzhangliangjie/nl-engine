#!/usr/bin/env python3
"""M-ASG0: generate raw NxRGBA8 toon ramp LUT files for --toon-ramp.

Usage:
  python tools/gen_ramp.py <out.ramp> [style]
Styles:
  default  two-band artistic curve (thresholds 0.30/0.75, levels 0.28/0.62/1.0)
  legacy   byte-exact replica of the hard-coded 3-step toon bands (0.5/0.85 -> 0.35/0.70/1.0)
Raw format: N entries x RGBA8 (alpha=255), 1 <= N <= 4096. Sampled by integer
Load in model.slang shadeToon() -- no sampler state, bit-identical both backends.
"""
import sys

def ramp_bytes(style):
    N = 256
    rows = bytearray()
    for i in range(N):
        x = i / (N - 1)
        if style == "legacy":
            v = 0.35 if x < 0.5 else (0.70 if x < 0.85 else 1.0)
        else:  # default two-band artistic
            v = 0.28 if x < 0.30 else (0.62 if x < 0.75 else 1.0)
        b = round(v * 255)
        rows += bytes((b, b, b, 255))
    return bytes(rows)

def main():
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(1)
    out = sys.argv[1]
    style = sys.argv[2] if len(sys.argv) > 2 else "default"
    if style not in ("default", "legacy"):
        print(f"unknown style '{style}' (default|legacy)")
        sys.exit(1)
    data = ramp_bytes(style)
    with open(out, "wb") as f:
        f.write(data)
    print(f"wrote {out}: 256 x RGBA8 ({len(data)} bytes, style={style})")

if __name__ == "__main__":
    main()
