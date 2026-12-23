import math
import sys
from pathlib import Path

import cv2
import numpy as np
import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from size_tracker import TrackerConfig, analyze_bgr  # noqa: E402

W, H = 800, 600
ROI = [(160, 120), (640, 120), (640, 480), (160, 480)]  # 480 x 360 box
ROI_AREA = 480 * 360

SOIL = (45, 70, 95)        # BGR, brown
LEAF = (50, 170, 60)       # BGR, saturated green
PETIOLE = (150, 205, 185)  # BGR, pale green-yellow


def cfg():
    return TrackerConfig(roi_polygon=ROI, roi_reference_size=(W, H))


def scene(*shapes):
    img = np.full((H, W, 3), SOIL, dtype=np.uint8)
    for kind, color, *args in shapes:
        if kind == "circle":
            cv2.circle(img, args[0], args[1], color, -1)
        elif kind == "rect":
            cv2.rectangle(img, args[0], args[1], color, -1)
    return img


def test_bare_soil_gives_zero_coverage():
    res = analyze_bgr(scene(), cfg())
    assert res.measurement.plant_pixels == 0
    assert res.measurement.coverage_percent == 0.0


def test_leaf_disc_inside_roi_is_measured():
    radius = 60
    res = analyze_bgr(scene(("circle", LEAF, (400, 300), radius)), cfg())
    expected = math.pi * radius ** 2
    assert res.measurement.plant_pixels == pytest.approx(expected, rel=0.05)
    assert res.measurement.coverage_percent == pytest.approx(100 * expected / ROI_AREA, rel=0.05)


def test_green_outside_roi_is_ignored():
    res = analyze_bgr(scene(("rect", LEAF, (5, 5), (120, 120))), cfg())
    assert res.measurement.plant_pixels == 0


def test_pale_petioles_are_detected():
    res = analyze_bgr(scene(("rect", PETIOLE, (380, 200), (420, 440))), cfg())
    expected = 40 * 240
    assert res.measurement.plant_pixels == pytest.approx(expected, rel=0.1)


def test_growth_increases_coverage():
    small = analyze_bgr(scene(("circle", LEAF, (400, 300), 30)), cfg())
    big = analyze_bgr(scene(("circle", LEAF, (400, 300), 80)), cfg())
    assert big.measurement.coverage_percent > small.measurement.coverage_percent


def test_small_speck_is_removed_by_opening():
    res = analyze_bgr(scene(("circle", LEAF, (300, 250), 2)), cfg())
    assert res.measurement.plant_pixels == 0


def test_separate_leaves_are_both_kept():
    img = scene(("circle", LEAF, (300, 300), 50), ("circle", LEAF, (500, 300), 25))
    res = analyze_bgr(img, cfg())
    # the smaller leaf is 25% of the larger one, above the 5% keep threshold
    assert res.measurement.plant_pixels > math.pi * (50 ** 2 + 25 ** 2) * 0.9


def test_polygon_scales_to_other_resolution():
    half = TrackerConfig(roi_polygon=ROI, roi_reference_size=(W, H))
    small = cv2.resize(scene(("circle", LEAF, (400, 300), 60)), (W // 2, H // 2))
    res = analyze_bgr(small, half)
    assert res.measurement.coverage_percent == pytest.approx(
        100 * math.pi * 30 ** 2 / (ROI_AREA / 4), rel=0.08)


def test_debug_image_has_same_size_as_input():
    res = analyze_bgr(scene(("circle", LEAF, (400, 300), 60)), cfg())
    assert res.debug_image.shape == (H, W, 3)
