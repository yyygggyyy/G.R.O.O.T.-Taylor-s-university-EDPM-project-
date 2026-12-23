"""Sensor health alerts for EDPM_GROOT (runs on the Azure VM with FastAPI).

- Watchdog: a sensor silent for SILENCE_S seconds raises an alert. If every sensor is silent,
  one "ESP32 offline" alert is raised instead.
- ESP32 reports: POST /alerts/report when a sensor gives no valid reading.
- Notifications: written to the log, kept for GET /alerts/list, and pushed to your phone
  through ntfy if NTFY_TOPIC is set.

Hook-up: in your existing /sensor endpoint, call record_reading(<sensor name>) after the
reading is saved. Include this router in your app with app.include_router(alerts_router).
"""
import logging
import os
import threading
import time
import urllib.request
from collections import deque

from fastapi import APIRouter, Header, HTTPException
from pydantic import BaseModel

log = logging.getLogger("alerts")
router = APIRouter(prefix="/alerts")

API_KEY = os.environ["GROOT_API_KEY"]           # same key the ESP32 already sends (config.h API_KEY)
CONTROL_TOKEN = os.environ["CONTROL_TOKEN"]     # same token used for the motor page
NTFY_TOPIC = os.environ.get("NTFY_TOPIC", "")   # optional: pick a long random topic name

SILENCE_S = 60        # no data for this long = problem (ESP32 sends a record every 30 s, so 60 s = 2 missed)
CHECK_EVERY_S = 15
START = time.monotonic()

# Remove any sensor you have not wired up, or it will alert forever
EXPECTED = [
    "temperature", "humidity", "water_temp", "water_level", "tds",
    "endstop_top", "endstop_bottom", "solar_volt", "solar_amp", "solar_watt",
]

_lock = threading.Lock()
_last_seen = {}                     # sensor -> monotonic time of last good reading
_down = {}                          # sensor -> reason, only while it is in failure state
_history = deque(maxlen=200)


def _notify(title, message):
    _history.append({"time": time.strftime("%Y-%m-%d %H:%M:%S"),
                     "title": title, "message": message})
    log.warning("%s: %s", title, message)
    if NTFY_TOPIC:
        try:
            req = urllib.request.Request(
                f"https://ntfy.sh/{NTFY_TOPIC}",
                data=message.encode("utf-8"),
                headers={"Title": title, "Priority": "high", "Tags": "warning"},
            )
            urllib.request.urlopen(req, timeout=5)
        except Exception as exc:
            log.error("ntfy push failed: %s", exc)


def _set_down(name, reason):
    with _lock:
        if name in _down:
            return                  # already alerted, don't spam
        _down[name] = reason
    _notify(f"Down: {name}", reason)


def _set_ok(name):
    with _lock:
        if name not in _down:
            return
        del _down[name]
    _notify(f"Recovered: {name}", "data is coming in again")


def record_reading(sensor):
    """Call from the /sensor endpoint for every accepted reading."""
    with _lock:
        _last_seen[sensor] = time.monotonic()
    _set_ok(sensor)
    _set_ok("ESP32")


def _watchdog():
    while True:
        time.sleep(CHECK_EVERY_S)
        now = time.monotonic()
        with _lock:
            silent = [s for s in EXPECTED
                      if now - _last_seen.get(s, START) > SILENCE_S]
        if len(silent) == len(EXPECTED):
            _set_down("ESP32", f"no data from any sensor for over {SILENCE_S} s (offline, WiFi or power?)")
        else:
            for s in silent:
                _set_down(s, f"no data for over {SILENCE_S} s (sensor stopped or wiring fault)")


threading.Thread(target=_watchdog, daemon=True).start()


class Problem(BaseModel):
    sensor: str
    message: str


@router.post("/report")
def report_problem(p: Problem, x_api_key: str = Header(default="")):
    if x_api_key != API_KEY:
        raise HTTPException(status_code=401, detail="bad api key")
    _set_down(p.sensor, p.message)
    return {"ok": True}


@router.get("/list")
def list_alerts(x_control_token: str = Header(default="")):
    if x_control_token != CONTROL_TOKEN:
        raise HTTPException(status_code=401, detail="bad control token")
    with _lock:
        return {"down": dict(_down), "history": list(_history)}
