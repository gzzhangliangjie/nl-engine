#!/usr/bin/env python3
"""GeoJSONSeq (Osmium export) -> Overpass-style building fixture.

M-BLD0: BBBike custom extracts arrive as Osmium GeoJSONSeq 7z (xz) — one
JSON Feature per line, GeoJSON lon/lat order. real_city.py's
load_building_ways() consumes Overpass-shaped
{"elements":[{"type":"way","id":N,"tags":{...},"geometry":[{"lat","lon"}]}]}
so this script converts one into the other, letting the whole existing
building pipeline (rejection grid, min-area rect, calibration) run unchanged
on the new full-bbox data.

Usage:
    python scripts/geojsonseq_to_overpass.py \
        --input gz-buildings.geojsonseq.xz \
        --out modules/citygen/test/zjx-bld-full.json

Notes:
- Osmium GeoJSONSeq features carry ids in "id" ("way/123") or "osm_id".
- MultiPolygon features (building relations) are exploded into per-ring ways
  with synthetic negative ids so dedup in load_building_ways stays safe.
- Non-building features (highways, landuse, ...) are dropped: we filter on
  the same keys load_building_ways would (building tag presence).
"""
import argparse
import json
import lzma
import sys
from pathlib import Path


def feature_ways(feat: dict, next_synth: int) -> tuple[list[dict], int]:
    props = feat.get("properties", {})
    btag = props.get("building")
    if btag is None or btag == "no":
        return [], next_synth
    geom = feat.get("geometry", {})
    gtype = geom.get("type")
    rings: list[list] = []
    if gtype == "Polygon":
        coords = geom.get("coordinates", [])
        if coords:
            rings = [coords[0]]
    elif gtype == "MultiPolygon":
        for poly in geom.get("coordinates", []):
            rings.append(poly[0])
    elif gtype == "LineString":
        # BBBike/Osmium exports many building outlines as CLOSED LineStrings
        # (first coord == last coord). They are real footprints - dropping
        # them lost ~half the buildings (32758 of 65932 in the Guangzhou
        # main-city extract). Treat a closed line as a single outer ring.
        coords = geom.get("coordinates", [])
        if len(coords) >= 4 and coords[0] == coords[-1]:
            rings = [coords]
    else:
        return [], next_synth

    way_id = None
    for key in ("id", "osm_id", "@id"):
        v = props.get(key)
        if isinstance(v, str) and v.startswith("way/"):
            try:
                way_id = int(v.split("/")[1])
                break
            except ValueError:
                pass
        if isinstance(v, int):
            way_id = v
            break

    tags = {"building": btag if isinstance(btag, str) and btag else "yes"}
    for k in ("height", "building:levels", "name", "building:levels:underground"):
        if k in props and props[k] is not None:
            tags[k] = str(props[k])

    ways = []
    for ri, ring in enumerate(rings):
        pts = [{"lat": lat, "lon": lon} for lon, lat in ring]
        if len(pts) < 3:
            continue
        if pts[0] == pts[-1]:
            pts = pts[:-1]
        if len(pts) < 3:
            continue
        if way_id is not None and ri == 0:
            wid = way_id
        else:
            wid = -next_synth
            next_synth += 1
        ways.append({"type": "way", "id": wid, "tags": dict(tags), "geometry": pts})
    return ways, next_synth


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--input", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    raw = Path(args.input).read_bytes()
    if raw[:6] == b"\xfd7zXZ\x00":
        raw = lzma.decompress(raw)
    text = raw.decode("utf-8")

    elements: list[dict] = []
    next_synth = 1
    skipped = 0
    for line in text.splitlines():
        line = line.strip().rstrip(",")
        if not line or line in ("{", "]", "["):
            continue
        try:
            feat = json.loads(line)
        except json.JSONDecodeError:
            skipped += 1
            continue
        if feat.get("type") != "Feature":
            continue
        ways, next_synth = feature_ways(feat, next_synth)
        elements.extend(ways)

    doc = {"version": 0.6, "generator": "geojsonseq_to_overpass.py (BBBike extract)",
           "elements": elements}
    out = Path(args.out)
    out.write_text(json.dumps(doc, separators=(",", ":")), encoding="utf-8")
    print(f"ways={len(elements)} skipped_lines={skipped} -> {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
