"""Run the size tracker over a folder (or one file) and write a CSV plus debug images.

Example:
    .venv/bin/python run_tracker.py --input ../images --output debug --csv results.csv
"""

from __future__ import annotations

import argparse
import csv
import re
import sys
from datetime import datetime
from pathlib import Path

from size_tracker import TrackerConfig, analyze_file

HERE = Path(__file__).resolve().parent
IMAGE_EXTS = {".jpg", ".jpeg", ".png"}
STAMP = re.compile(r"(\d{8}_\d{6})")  # e.g. 20261126_112954 or L1_20261126_112954


def timestamp_from_name(name: str) -> str:
    m = STAMP.search(name)
    if not m:
        return ""
    return datetime.strptime(m.group(1), "%Y%m%d_%H%M%S").isoformat(timespec="seconds")


def collect_inputs(path: Path) -> list[Path]:
    if path.is_file():
        return [path]
    return sorted(p for p in path.iterdir() if p.suffix.lower() in IMAGE_EXTS)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--input", required=True, type=Path, help="image file or folder")
    ap.add_argument("--config", type=Path, default=HERE / "config.json")
    ap.add_argument("--output", type=Path, default=HERE / "debug", help="folder for debug images")
    ap.add_argument("--csv", type=Path, default=HERE / "results.csv")
    args = ap.parse_args()

    cfg = TrackerConfig.from_json(args.config)
    files = collect_inputs(args.input)
    if not files:
        print(f"no images found in {args.input}", file=sys.stderr)
        return 1

    args.output.mkdir(parents=True, exist_ok=True)
    args.csv.parent.mkdir(parents=True, exist_ok=True)
    import cv2  # local import keeps --help fast

    with args.csv.open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["file", "timestamp", "plant_pixels", "roi_pixels", "coverage_percent"])
        for path in files:
            try:
                result = analyze_file(path, cfg)
            except ValueError as err:
                print(f"skip: {err}", file=sys.stderr)
                continue
            m = result.measurement
            writer.writerow([path.name, timestamp_from_name(path.name),
                             m.plant_pixels, m.roi_pixels, m.coverage_percent])
            # coverage in the filename, so the folder can be sorted by it
            out_name = f"{path.stem}_cov{m.coverage_percent:05.2f}.jpg"
            cv2.imwrite(str(args.output / out_name), result.debug_image)
            print(f"{path.name}: coverage {m.coverage_percent:6.2f}%  plant px {m.plant_pixels}")

    print(f"wrote {args.csv} and debug images to {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
