# Bok choy relative size tracker (prototype)

Measures how much of one pot's ROI is plant, from a fixed-camera image.

## Files

- `size_tracker.py` — image processing: ROI mask, HSV segmentation, cleanup, `plant_pixels`, `coverage_percent`, debug image.
- `run_tracker.py` — runs it over a folder, writes `results.csv` and one `*_debug.jpg` per image.
- `config.json` — ROI polygon (drawn on `roi_reference_size`), HSV ranges, kernel sizes.
- `tests/test_size_tracker.py` — synthetic-image tests with known ground truth.

## Run

```
.venv/bin/python -m pytest -q tests
.venv/bin/python run_tracker.py --input ../images --output debug --csv results.csv
```

## Status

The code is tested on synthetic images only. The HSV ranges and ROI in
`config.json` are placeholders. On the laptop photos in `../images/` (a
corridor, not plants) they report 0–16% coverage, which is false positives
from the room's green colour cast. Tune the ranges on real bok choy photos
of the actual pot before trusting any number.
