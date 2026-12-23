"""Relative plant size from a fixed-camera image of one pot.

Pipeline:
    image -> ROI mask -> HSV colour mask -> morphological cleanup
          -> keep the main plant components -> plant_pixels, coverage_percent

Only the image-processing part lives here. Scheduling, storage and alerts
belong in the dashboard/backend, not in this module.
"""

from __future__ import annotations

import json
from dataclasses import dataclass, field
from pathlib import Path

import cv2
import numpy as np

# OpenCV HSV ranges: H 0-179, S 0-255, V 0-255.
DEFAULT_COLOR_RANGES = (
    # Leaves: clearly saturated green.
    ((35, 60, 40), (85, 255, 255)),
    # Pale-green petioles: lower saturation, bright, and a yellower hue,
    # so brown soil (hue ~5-25, darker) is mostly left out.
    ((25, 25, 130), (45, 110, 255)),
)


@dataclass(frozen=True)
class Measurement:
    plant_pixels: int
    roi_pixels: int
    coverage_percent: float


@dataclass
class TrackerConfig:
    roi_polygon: list[tuple[int, int]]
    # Size the polygon was drawn on. If an image has another size, the
    # polygon is scaled to match (useful if the camera resolution changes).
    roi_reference_size: tuple[int, int] | None = None
    color_ranges: list[tuple[tuple[int, int, int], tuple[int, int, int]]] = field(
        default_factory=lambda: list(DEFAULT_COLOR_RANGES)
    )
    blur_kernel: int = 5          # Gaussian blur before colour thresholding (odd)
    open_kernel: int = 3          # removes specks smaller than this (px)
    close_kernel: int = 7         # fills small holes between leaves (px)
    min_component_fraction: float = 0.05  # keep parts >= 5% of the largest part
    min_component_px: int = 100  # drop any blob smaller than this, even if it is the only one

    @classmethod
    def from_json(cls, path: str | Path) -> "TrackerConfig":
        data = json.loads(Path(path).read_text())
        ranges = data.get("color_ranges")
        ref = data.get("roi_reference_size")
        return cls(
            roi_polygon=[tuple(p) for p in data["roi_polygon"]],
            roi_reference_size=tuple(ref) if ref else None,
            color_ranges=(
                [(tuple(r["lower"]), tuple(r["upper"])) for r in ranges]
                if ranges else list(DEFAULT_COLOR_RANGES)
            ),
            blur_kernel=data.get("blur_kernel", 5),
            open_kernel=data.get("open_kernel", 3),
            close_kernel=data.get("close_kernel", 7),
            min_component_fraction=data.get("min_component_fraction", 0.05),
            min_component_px=data.get("min_component_px", 100),
        )


def scale_polygon(polygon, reference_size, image_size):
    """Scale polygon points from reference_size (w, h) to image_size (w, h)."""
    if reference_size is None:
        return polygon
    sx = image_size[0] / reference_size[0]
    sy = image_size[1] / reference_size[1]
    return [(round(x * sx), round(y * sy)) for x, y in polygon]


def make_roi_mask(image_shape, polygon) -> np.ndarray:
    """Binary mask (0/255) that is 255 inside the polygon."""
    h, w = image_shape[:2]
    mask = np.zeros((h, w), dtype=np.uint8)
    cv2.fillPoly(mask, [np.array(polygon, dtype=np.int32)], 255)
    return mask


def _ellipse(k: int) -> np.ndarray:
    return cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (k, k))


def keep_main_components(mask: np.ndarray, min_fraction: float, min_px: int) -> np.ndarray:
    """Keep blobs that are at least min_fraction of the largest blob and at least min_px.

    Keeping only the single largest blob would drop small separate leaves,
    so the fraction threshold is used instead. The absolute min_px stops
    a lone speck from counting as the "largest" blob.
    """
    count, labels, stats, _ = cv2.connectedComponentsWithStats(mask, connectivity=8)
    if count <= 1:
        return mask
    areas = stats[1:, cv2.CC_STAT_AREA]
    limit = max(min_fraction * areas.max(), min_px)
    keep = [i + 1 for i, area in enumerate(areas) if area >= limit]
    return np.where(np.isin(labels, keep), 255, 0).astype(np.uint8)


def segment_plant(bgr: np.ndarray, roi: np.ndarray, cfg: TrackerConfig) -> np.ndarray:
    """Return a binary mask (0/255) of plant pixels inside the ROI."""
    blurred = cv2.GaussianBlur(bgr, (cfg.blur_kernel, cfg.blur_kernel), 0)
    hsv = cv2.cvtColor(blurred, cv2.COLOR_BGR2HSV)

    mask = np.zeros(bgr.shape[:2], dtype=np.uint8)
    for lower, upper in cfg.color_ranges:
        mask |= cv2.inRange(hsv, np.array(lower), np.array(upper))
    mask = cv2.bitwise_and(mask, roi)

    mask = cv2.morphologyEx(mask, cv2.MORPH_OPEN, _ellipse(cfg.open_kernel))
    mask = cv2.morphologyEx(mask, cv2.MORPH_CLOSE, _ellipse(cfg.close_kernel))
    # Closing can grow past the ROI edge, so clip again.
    mask = cv2.bitwise_and(mask, roi)
    return keep_main_components(mask, cfg.min_component_fraction, cfg.min_component_px)


def measure(mask: np.ndarray, roi: np.ndarray) -> Measurement:
    roi_pixels = int(np.count_nonzero(roi))
    plant_pixels = int(np.count_nonzero(cv2.bitwise_and(mask, roi)))
    coverage = 100.0 * plant_pixels / roi_pixels if roi_pixels else 0.0
    return Measurement(plant_pixels, roi_pixels, round(coverage, 2))


def draw_debug(bgr, polygon, mask, m: Measurement) -> np.ndarray:
    """Image with the ROI outline (yellow), plant overlay (green) and coverage text."""
    out = bgr.copy()
    overlay = out.copy()
    overlay[mask > 0] = (0, 255, 0)
    out = cv2.addWeighted(overlay, 0.45, out, 0.55, 0)

    cv2.polylines(out, [np.array(polygon, dtype=np.int32)], True, (0, 255, 255), 2)

    text = f"coverage {m.coverage_percent:.1f}%  plant px {m.plant_pixels}"
    org = (10, 30)
    (tw, th), base = cv2.getTextSize(text, cv2.FONT_HERSHEY_SIMPLEX, 0.7, 2)
    cv2.rectangle(out, (org[0] - 6, org[1] - th - 6), (org[0] + tw + 6, org[1] + base + 4),
                  (0, 0, 0), -1)
    cv2.putText(out, text, org, cv2.FONT_HERSHEY_SIMPLEX, 0.7, (255, 255, 255), 2)
    return out


@dataclass
class Analysis:
    measurement: Measurement
    mask: np.ndarray
    debug_image: np.ndarray


def analyze_bgr(bgr: np.ndarray, cfg: TrackerConfig) -> Analysis:
    polygon = scale_polygon(cfg.roi_polygon, cfg.roi_reference_size,
                            (bgr.shape[1], bgr.shape[0]))
    roi = make_roi_mask(bgr.shape, polygon)
    mask = segment_plant(bgr, roi, cfg)
    m = measure(mask, roi)
    return Analysis(m, mask, draw_debug(bgr, polygon, mask, m))


def analyze_file(path: str | Path, cfg: TrackerConfig) -> Analysis:
    bgr = cv2.imread(str(path), cv2.IMREAD_COLOR)
    if bgr is None:
        raise ValueError(f"cannot read image: {path}")
    return analyze_bgr(bgr, cfg)
