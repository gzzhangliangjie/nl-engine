#!/usr/bin/env python3
"""AWS Terrarium elevation tiles -> single int16 height grid (.npz).

M-DEM0 data chain: Copernicus GLO-30 single-GeoTIFF tiles are ~50 MB each and
S3 throughput to this host is ~10 KB/s, so the tiled Terrarium mirror
(elevation-tiles-prod, 256x256 PNG, same 30 m source) is used instead: one
z13 tile is ~74 KB and 110 tiles cover the whole Guangzhou main-city bbox.

Terrarium encoding (mapzen):  elevation_m = (R*256 + G + B/256) - 32768

Usage:
    python scripts/dem_terrarium.py --bbox 113.10,22.95,113.55,23.30 \
        --z 13 --out dem-gz.npz [--workers 8] [--cache dem-tiles]

Output .npz keys:
    elev   int16[h, w]  elevation in metres, row 0 = north edge
    bounds float64[4]   west, south, east, north (degrees)
    z, x0, y0           tile origin, for px->lonlat back-projection
"""
import argparse
import io
import math
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np
from PIL import Image

TILE_URL = ("https://s3.amazonaws.com/elevation-tiles-prod/terrarium/"
            "{z}/{x}/{y}.png")


def lon2tile(lon: float, z: int) -> float:
    return (lon + 180.0) / 360.0 * (1 << z)


def lat2tile(lat: float, z: int) -> float:
    r = math.radians(lat)
    return (1.0 - math.log(math.tan(r) + 1.0 / math.cos(r)) / math.pi) / 2.0 \
        * (1 << z)


def tile2lon(x: float, z: int) -> float:
    return x / (1 << z) * 360.0 - 180.0


def tile2lat(y: float, z: int) -> float:
    n = math.pi - 2.0 * math.pi * y / (1 << z)
    return 180.0 / math.pi * math.atan(0.5 * (math.exp(n) - math.exp(-n)))


def fetch_tile(z: int, x: int, y: int, cache: Path, timeout=120) -> np.ndarray:
    """Return int16 elevation tile, using the on-disk cache when present."""
    f = cache / str(z) / str(x) / f"{y}.png"
    if f.exists() and f.stat().st_size > 1024:
        raw = f.read_bytes()
    else:
        f.parent.mkdir(parents=True, exist_ok=True)
        # curl, not urllib: this host's Python OpenSSL dies mid-transfer on
        # TLS (UNEXPECTED_EOF_WHILE_READING) - see user memory. curl is stable.
        last = None
        for _ in range(5):
            r = subprocess.run(["curl", "-sf", "--max-time", str(timeout),
                                TILE_URL.format(z=z, x=x, y=y), "-o", str(f)],
                               capture_output=True)
            if r.returncode == 0 and f.exists() and f.stat().st_size > 1024:
                raw = f.read_bytes()
                break
            last = r.returncode
            f.unlink(missing_ok=True)
            time.sleep(2.0)
        else:
            raise RuntimeError(f"tile {z}/{x}/{y} failed: curl rc={last}")
    im = Image.open(io.BytesIO(raw)).convert("RGB")
    a = np.asarray(im).astype(np.int32)
    return ((a[..., 0] * 256 + a[..., 1] + a[..., 2] / 256.0) - 32768.0) \
        .round().astype(np.int16)


class DemSampler:
    """Bilinear DEM sampler over the .npz grid produced by this script."""

    def __init__(self, npz_path):
        d = np.load(npz_path)
        self.elev = d["elev"].astype(np.float32)
        self.w, self.s, self.e, self.n = (float(v) for v in d["bounds"])

    def sample(self, lon: float, lat: float) -> float:
        h, w = self.elev.shape
        fx = (lon - self.w) / max(self.e - self.w, 1e-9) * (w - 1)
        fy = (self.n - lat) / max(self.n - self.s, 1e-9) * (h - 1)
        fx = min(max(fx, 0.0), w - 1.0)
        fy = min(max(fy, 0.0), h - 1.0)
        x0, y0 = int(fx), int(fy)
        x1, y1 = min(x0 + 1, w - 1), min(y0 + 1, h - 1)
        tx, ty = fx - x0, fy - y0
        a = self.elev[y0, x0] * (1 - tx) + self.elev[y0, x1] * tx
        b = self.elev[y1, x0] * (1 - tx) + self.elev[y1, x1] * tx
        return float(a * (1 - ty) + b * ty)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bbox", required=True, help="west,south,east,north")
    ap.add_argument("--z", type=int, default=13)
    ap.add_argument("--out", required=True)
    ap.add_argument("--workers", type=int, default=8)
    ap.add_argument("--cache", default="dem-tiles")
    a = ap.parse_args()

    w, s, e, n = (float(v) for v in a.bbox.split(","))
    z = a.z
    x0, x1 = int(lon2tile(w, z)), int(lon2tile(e, z))
    y0, y1 = int(lat2tile(n, z)), int(lat2tile(s, z))
    nx, ny = x1 - x0 + 1, y1 - y0 + 1
    print(f"bbox={w},{s},{e},{n} z={z} tiles x[{x0}..{x1}] y[{y0}..{y1}] "
          f"= {nx}x{ny} = {nx * ny} tiles", flush=True)

    cache = Path(a.cache)
    grid = np.zeros((ny * 256, nx * 256), dtype=np.int16)
    coords = [(x, y) for y in range(y0, y1 + 1) for x in range(x0, x1 + 1)]
    done = 0

    def work(pair):
        x, y = pair
        return x, y, fetch_tile(z, x, y, cache)

    with ThreadPoolExecutor(max_workers=a.workers) as pool:
        for x, y, tile in pool.map(work, coords):
            r0 = (y - y0) * 256
            c0 = (x - x0) * 256
            grid[r0:r0 + 256, c0:c0 + 256] = tile
            done += 1
            if done % 10 == 0 or done == len(coords):
                print(f"  {done}/{len(coords)} tiles", flush=True)

    # Crop to the exact bbox.
    def col_of(lon):
        return int(round((lon2tile(lon, z) - x0) * 256))

    def row_of(lat):
        return int(round((lat2tile(lat, z) - y0) * 256))

    c0, c1 = max(0, col_of(w)), min(grid.shape[1], col_of(e))
    r0, r1 = max(0, row_of(n)), min(grid.shape[0], row_of(s))
    elev = grid[r0:r1, c0:c1]
    Path(a.out).parent.mkdir(parents=True, exist_ok=True)
    np.savez_compressed(a.out, elev=elev,
                        bounds=np.array([w, s, e, n], dtype=np.float64),
                        z=np.array(z), x0=np.array(x0), y0=np.array(y0))
    print(f"saved {a.out}: {elev.shape} px, min={elev.min()}m "
          f"max={elev.max()}m mean={elev.mean():.1f}m", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
