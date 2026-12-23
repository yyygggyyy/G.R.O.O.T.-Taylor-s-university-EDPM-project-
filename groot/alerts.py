"""Sensor alerts: bad readings reported by the ESP32, and silent sensors found by a watchdog.

app.py wires it up:
    import alerts
    alerts.configure(db=db, api_key=API_KEY, control_token=..., notify=notify, tz=LOCAL_TZ)
    app.include_router(alerts.router)
and calls alerts.record_reading(sensor) after every reading is saved.

The paths and JSON below are used by the ESP32 firmware. Do not rename them.
    POST /alerts/report   header x-api-key      {"sensor": "...", "message": "..."}
    GET  /alerts/list     header x-control-token
    POST /alert           same as /alerts/report (kept for older firmware)

Alerts are stored in the `alerts` table of groot.db (ok=0 down, ok=1 recovered).
If NTFY_TOPIC is set, every change is also pushed to ntfy.sh.
"""

import hmac
import logging
import os
import threading
import time
import urllib.request
from datetime import datetime

from fastapi import APIRouter, Header, HTTPException
from pydantic import BaseModel, Field

log = logging.getLogger("alerts")

# Seconds without a reading before a sensor counts as down.
SILENT_SECONDS = int(os.getenv("ALERT_SILENT_SECONDS", "300"))  # the ESP32 sends once a minute
# Sensors the ESP32 is expected to send. Add a sensor here once it is wired.
EXPECTED = ("temperature", "humidity", "water_temp", "water_level", "tds",
            "battery_pct", "battery_volt",
            "solar_volt", "solar_amp", "solar_watt")
OFFLINE = "esp32"  # the name used when every expected sensor is silent
# An alert name -> the sensors that clear it. The ESP32 reports "battery" as one
# problem, but it sends battery_pct and battery_volt as two sensors.
ALIASES = {"battery": ("battery_pct", "battery_volt")}
NTFY_TOPIC = os.getenv("NTFY_TOPIC", "").strip()

router = APIRouter()
_db = None
_api_key = None
_control_token = None
_notify = None
_tz = None
_lock = threading.Lock()
_last_seen = {}  # sensor -> monotonic time of its last reading
_active = {}     # sensor -> message, for sensors that are down right now
_started = time.monotonic()


class Report(BaseModel):
    sensor: str = Field(min_length=1, max_length=40)
    message: str = Field(default="", max_length=120)


def configure(db, api_key, control_token, notify, tz):
    """Called once by app.py at startup. Restores active alerts and starts the watchdog."""
    global _db, _api_key, _control_token, _notify, _tz
    _db, _api_key, _control_token, _notify, _tz = db, api_key, control_token, notify, tz
    with _db() as c:
        rows = c.execute(
            "SELECT a.sensor, a.message FROM alerts a"
            " JOIN (SELECT sensor, MAX(id) AS id FROM alerts GROUP BY sensor) m"
            " ON a.id = m.id WHERE a.ok = 0"
        ).fetchall()
    _active.update({r["sensor"]: r["message"] for r in rows})
    threading.Thread(target=_watchdog, daemon=True, name="alert-watchdog").start()


def record_reading(sensor):
    """Call after every reading is saved. A sensor that was down is marked recovered."""
    with _lock:
        _last_seen[sensor] = time.monotonic()
        _recover(sensor)
        for name, sensors in ALIASES.items():
            if sensor in sensors:
                _recover(name)
        _recover(OFFLINE)  # any reading means the ESP32 is back
    _notify()


def _now():
    return datetime.now(_tz).isoformat(timespec="seconds")


def _write(sensor, ok, message):
    with _db() as c:
        c.execute("INSERT INTO alerts (sensor, ok, message, ts) VALUES (?, ?, ?, ?)",
                  (sensor, int(ok), message, _now()))


def _raise(sensor, message, from_esp=False):
    """Caller holds _lock. Records a problem once. Repeats of the same message are ignored.

    The ESP32's own message replaces a watchdog message for the same sensor; the
    watchdog never replaces a message that is already there.
    """
    if sensor in _active and (not from_esp or _active[sensor] == message):
        return False
    _active[sensor] = message
    _write(sensor, False, message)
    _push(f"DOWN: {sensor.replace('_', ' ')} - {message}")
    return True


def _recover(sensor):
    """Caller holds _lock."""
    if sensor not in _active:
        return False
    del _active[sensor]
    _write(sensor, True, "recovered")
    _push(f"RECOVERED: {sensor.replace('_', ' ')}")
    return True


def _push(text):
    """Send to ntfy in the background so a slow network never blocks a request."""
    if not NTFY_TOPIC:
        return

    def send():
        try:
            req = urllib.request.Request(f"https://ntfy.sh/{NTFY_TOPIC}",
                                         data=text.encode(), headers={"Title": "GROOT"})
            urllib.request.urlopen(req, timeout=5).close()
        except Exception as err:  # the alert is already stored; a failed push is only logged
            log.warning("ntfy push failed: %s", err)

    threading.Thread(target=send, daemon=True).start()


def _watchdog():
    while True:
        time.sleep(5)
        changed = False
        with _lock:
            now = time.monotonic()
            silent = 0
            for sensor in EXPECTED:
                if now - _last_seen.get(sensor, _started) > SILENT_SECONDS:
                    silent += 1
                    changed |= _raise(sensor, f"no reading for {SILENT_SECONDS} s")
            if silent == len(EXPECTED):
                changed |= _raise(OFFLINE, "no data from any sensor")
        if changed:
            _notify()


def active():
    """Sensors that are down now, newest first. Used by /api/latest.

    An alert is dropped when its sensor has sent a reading after the alert was
    raised: the data in the readings table is the proof that it is up.
    """
    with _db() as c:
        rows = c.execute(
            "SELECT a.sensor, a.message, a.ts FROM alerts a"
            " JOIN (SELECT sensor, MAX(id) AS id FROM alerts GROUP BY sensor) m"
            " ON a.id = m.id WHERE a.ok = 0 ORDER BY a.ts DESC"
        ).fetchall()
        out = []
        for r in rows:
            d = dict(r)
            if d["sensor"] == OFFLINE:
                newest = c.execute("SELECT MAX(ts) FROM readings").fetchone()[0]
            else:
                names = (d["sensor"],) + ALIASES.get(d["sensor"], ())
                marks = ",".join("?" * len(names))
                newest = c.execute(f"SELECT MAX(ts) FROM readings WHERE sensor IN ({marks})",
                                   names).fetchone()[0]
            if newest and newest > d["ts"]:
                continue  # it reported after the alert: not down any more
            out.append(d)
    return out


def snapshot(limit=50):
    with _db() as c:
        rows = c.execute(
            "SELECT id, sensor, ok, message, ts FROM alerts ORDER BY id DESC LIMIT ?",
            (limit,),
        ).fetchall()
    return {"active": active(), "history": [dict(r) for r in rows]}


def _check_key(key):
    if not hmac.compare_digest(key or "", _api_key):
        raise HTTPException(status_code=401)


def _check_token(token):
    # fails closed: if CONTROL_TOKEN is not set, nobody gets in
    if not _control_token or not hmac.compare_digest(token or "", _control_token):
        raise HTTPException(status_code=401)


@router.post("/alerts/report")
@router.post("/alert")
async def report(r: Report, x_api_key: str = Header(None)):
    """The ESP32 says a sensor gave no valid reading."""
    _check_key(x_api_key)
    with _lock:
        _raise(r.sensor, r.message or "no valid reading", from_esp=True)
    _notify()
    return {"ok": True}


@router.get("/alerts/list")
async def list_alerts(x_control_token: str = Header(None)):
    _check_token(x_control_token)
    return snapshot()
