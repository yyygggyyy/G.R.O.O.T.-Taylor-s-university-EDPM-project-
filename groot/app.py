import asyncio
import os
import re
import sqlite3
from contextlib import contextmanager
from datetime import datetime, timedelta, timezone
from pathlib import Path
from zoneinfo import ZoneInfo

from dotenv import load_dotenv
from fastapi import FastAPI, Request, Header, HTTPException
from fastapi.responses import FileResponse, StreamingResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel

BASE = Path(__file__).parent
load_dotenv(BASE / ".env")
API_KEY = os.environ["GROOT_API_KEY"]
IMG_DIR = BASE / "images"
IMG_DIR.mkdir(exist_ok=True)
# GROOT_DB lets tests use a different database file
DB_PATH = Path(os.environ.get("GROOT_DB", BASE / "groot.db"))
LOCAL_TZ = ZoneInfo("Asia/Kuala_Lumpur")

# sensor name -> unit shown on the dashboard
SENSORS = {"battery": "%", "battery_pct": "%", "battery_volt": "V", "temperature": "°C", "humidity": "%", "tds": "ppm",
           "water_level": "mV", "water_temp": "°C",
           "solar_volt": "V", "solar_amp": "A", "solar_watt": "W",
           # lead screw: the ESP32 sends these together every 30 s
           "endstop_top": "", "endstop_bottom": "", "lead_screw": "mm",
           "lead_pos_mm": "mm", "lead_level": "", "lead_homed": "", "lead_moving": "",
           "limit_top": "", "limit_bottom": "", "limit_top_hit": "", "limit_bottom_hit": "",
           "esp_last_wake": "", "esp_boot_time": "", "esp_boot_count": "", "esp_reset_reason": ""}
# The base has three hydroponic levels, numbered from the bottom (1) to the top (3).
LEVELS = (1, 2, 3)
# Temperature and humidity belong to a level (the DHT moves between levels). The others are for the whole system.
LEVEL_SENSORS = ("temperature", "humidity")
SYSTEM_SENSORS = ("battery_pct", "battery_volt", "tds", "water_level", "water_temp",
                  "solar_volt", "solar_amp", "solar_watt",
                  "endstop_top", "endstop_bottom", "lead_screw", "lead_pos_mm", "lead_level",
                  "lead_homed", "lead_moving", "limit_top", "limit_bottom",
                  "limit_top_hit", "limit_bottom_hit")
# Lead screw status: the values the ESP32 may send. Anything else is refused with 400.
LEAD_RANGE = {"lead_pos_mm": (0.0, 650.0)}              # mm above the bottom switch
LEAD_ALLOWED = {"lead_level": (0, 1, 2, 3),              # 0 = base (not at a level, moving or not homed)
                "lead_homed": (0, 1), "lead_moving": (0, 1),
                "limit_top": (0, 1), "limit_bottom": (0, 1),
                "limit_top_hit": (0, 1), "limit_bottom_hit": (0, 1)}
# Dashboard warnings
STALL_SECONDS = 300  # no new reading for this long
RETIRED_SECONDS = 86400  # no reading for a day: the sensor was removed, so no warning
BOOT_ONLY = ("esp_boot_time",)  # sent once at boot, so silence is normal
ZERO_RUN = 3         # this many 0 values in a row
# 0 is a normal value for these (switch states, position at the bottom, lead screw at the base)
NOT_ZERO_SENSORS = ("endstop_top", "endstop_bottom", "lead_screw", "lead_pos_mm", "lead_level",
                    "lead_homed", "lead_moving", "limit_top", "limit_bottom",
                    "limit_top_hit", "limit_bottom_hit", "esp_reset_reason",
                    "solar_volt", "solar_amp", "solar_watt")  # solar is 0 at night
# A device time before 2020 is not a real time (the ESP32 has no clock yet), so the receipt time is used
MIN_EPOCH = 1577836800


@contextmanager
def db():
    conn = sqlite3.connect(DB_PATH)
    conn.row_factory = sqlite3.Row
    try:
        yield conn
        conn.commit()
    finally:
        conn.close()


with db() as c:
    c.execute(
        "CREATE TABLE IF NOT EXISTS readings ("
        " id INTEGER PRIMARY KEY,"
        " sensor TEXT NOT NULL,"
        " value REAL NOT NULL,"
        " ts TEXT NOT NULL,"
        " day TEXT NOT NULL,"
        " level INTEGER)"  # NULL for battery and TDS, and for readings sent without a level
    )
    # databases made before levels existed need the column added
    cols = [r["name"] for r in c.execute("PRAGMA table_info(readings)")]
    if "level" not in cols:
        c.execute("ALTER TABLE readings ADD COLUMN level INTEGER")
    c.execute(
        "CREATE TABLE IF NOT EXISTS alerts ("
        " id INTEGER PRIMARY KEY,"
        " sensor TEXT NOT NULL,"
        " ok INTEGER NOT NULL,"  # 0 = problem, 1 = back to normal
        " message TEXT NOT NULL,"
        " ts TEXT NOT NULL)"
    )
    c.execute("CREATE INDEX IF NOT EXISTS idx_sensor_ts ON readings(sensor, ts)")
    c.execute("CREATE INDEX IF NOT EXISTS idx_sensor_level_ts ON readings(sensor, level, ts)")



class RevalidatedStatic(StaticFiles):
    """Static files that browsers re-check on every load, so an updated
    style.css or dashboard.js is never replaced by an old cached copy."""

    async def get_response(self, path, scope):
        response = await super().get_response(path, scope)
        response.headers["Cache-Control"] = "no-cache"
        return response


def page(name):
    return FileResponse(BASE / "static" / name, headers={"Cache-Control": "no-cache"})


import alerts  # after load_dotenv, so NTFY_TOPIC from .env is seen

app = FastAPI()
app.mount("/static", RevalidatedStatic(directory=BASE / "static"), name="static")


class Reading(BaseModel):
    sensor: str
    value: float
    level: int | None = None  # 1-3; only used for temperature and humidity
    ts: int | None = None     # unix seconds when the value was measured; None or 0 = received time


class Position(BaseModel):
    level: int | None = None  # None = between levels, or unknown


# Open dashboards wait here. When new data arrives we send them one tiny
# "update" message, so the browser only refreshes when the ESP32 was awake.
subscribers = set()


def notify():
    for q in list(subscribers):
        q.put_nowait("update")

alerts.configure(db=db, api_key=API_KEY, control_token=os.environ.get("CONTROL_TOKEN"),
                 notify=notify, tz=LOCAL_TZ)
app.include_router(alerts.router)


# Where the camera is now. Kept in memory: only the last report matters.
position = {"level": None, "time": None}
# The ESP32-CAM sends a photo every few seconds. No upload or frame for this long = disconnected.
CAMERA_SECONDS = 30
camera_seen = {"time": None}  # last photo or live frame received


def mark_camera():
    camera_seen["time"] = datetime.now(LOCAL_TZ).isoformat(timespec="seconds")


def check_level(level):
    if level is not None and level not in LEVELS:
        raise HTTPException(status_code=400, detail="level must be 1, 2 or 3")


def set_position(level):
    position["level"] = level
    position["time"] = datetime.now(LOCAL_TZ).isoformat(timespec="seconds")


# A photo taken at a level is saved as L<level>_<timestamp>.jpg, so the level
# is part of its name. Photos from before levels have no prefix.
PHOTO_KEEP = 200  # kept per level
PHOTO_NAME = re.compile(r"^(?:L[1-3]_)?\d{8}_\d{6}\.jpg$")  # only names we create


def photo_level(name):
    m = re.match(r"^L([1-3])_", name)
    return int(m.group(1)) if m else None


def photo_stamp(name):
    return name[-19:-4]  # "YYYYMMDD_HHMMSS", without any L<level>_ prefix


def photo_files(level=None):
    """Newest first. level=None means every photo, all levels together."""
    pattern = "*.jpg" if level is None else f"L{level}_*.jpg"
    return sorted(IMG_DIR.glob(pattern), key=lambda p: photo_stamp(p.name), reverse=True)


def prune_photos():
    # keep the newest PHOTO_KEEP photos of each level (and of the unlabelled ones)
    groups = {}
    for p in IMG_DIR.glob("*.jpg"):
        groups.setdefault(photo_level(p.name), []).append(p)
    for files in groups.values():
        files.sort(key=lambda p: photo_stamp(p.name))  # oldest first
        for old in files[:-PHOTO_KEEP]:
            old.unlink(missing_ok=True)


def photo_time(p):
    taken = datetime.fromtimestamp(p.stat().st_mtime, timezone.utc)
    return taken.isoformat(timespec="seconds")


prune_photos()  # also clean up once at startup


@app.get("/")
def home():
    return {"status": "ok"}


@app.get("/dashboard")
def dashboard_page():
    return page("dashboard.html")


@app.get("/history")
def history_page():
    return page("history.html")


@app.post("/upload")
async def upload(request: Request, level: int | None = None, x_api_key: str = Header(None)):
    """Photo body. Add ?level=1|2|3 to say which level the camera is at."""
    if x_api_key != API_KEY:
        raise HTTPException(status_code=401)
    check_level(level)
    data = await request.body()
    stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
    name = (f"L{level}_" if level is not None else "") + stamp + ".jpg"
    (IMG_DIR / name).write_bytes(data)
    if level is not None:
        set_position(level)
    mark_camera()
    prune_photos()
    notify()
    return {"saved": name, "bytes": len(data)}


@app.post("/position")
async def post_position(pos: Position, x_api_key: str = Header(None)):
    """Call this when the camera arrives at a level (or leaves it: level null)."""
    if x_api_key != API_KEY:
        raise HTTPException(status_code=401)
    check_level(pos.level)
    set_position(pos.level)
    notify()
    return {"ok": True}


@app.get("/api/events")
async def events():
    q = asyncio.Queue()
    subscribers.add(q)

    async def stream():
        try:
            yield "retry: 5000\n\n"
            while True:
                try:
                    msg = await asyncio.wait_for(q.get(), timeout=25)
                    yield f"data: {msg}\n\n"
                except asyncio.TimeoutError:
                    yield ": keepalive\n\n"  # stops proxies closing the line
        finally:
            subscribers.discard(q)

    return StreamingResponse(
        stream(), media_type="text/event-stream",
        headers={"Cache-Control": "no-cache", "X-Accel-Buffering": "no"},
    )


@app.post("/sensor")
async def post_sensor(reading: Reading, x_api_key: str = Header(None)):
    if x_api_key != API_KEY:
        raise HTTPException(status_code=401)
    if reading.sensor not in SENSORS:
        raise HTTPException(status_code=400, detail="unknown sensor")
    if reading.sensor in LEAD_ALLOWED and reading.value not in LEAD_ALLOWED[reading.sensor]:
        raise HTTPException(status_code=400, detail=f"{reading.sensor} must be one of {list(LEAD_ALLOWED[reading.sensor])}")
    if reading.sensor in LEAD_RANGE:
        lo, hi = LEAD_RANGE[reading.sensor]
        if not lo <= reading.value <= hi:
            raise HTTPException(status_code=400, detail=f"{reading.sensor} must be between {lo} and {hi}")
    check_level(reading.level)
    level = reading.level if reading.sensor in LEVEL_SENSORS else None
    measured = datetime.now(LOCAL_TZ)  # when the value was measured
    if reading.ts and reading.ts >= MIN_EPOCH:
        measured = datetime.fromtimestamp(reading.ts, LOCAL_TZ)
    with db() as c:
        c.execute(
            "INSERT INTO readings (sensor, value, ts, day, level) VALUES (?, ?, ?, ?, ?)",
            (reading.sensor, reading.value,
             measured.isoformat(timespec="seconds"), measured.strftime("%Y-%m-%d"), level),
        )
    if level is not None:
        set_position(level)
    alerts.record_reading(reading.sensor)
    notify()
    return {"ok": True}


def reading_json(c, sensor, level):
    """Newest reading of a sensor. level=None is the whole-system value."""
    row = c.execute(
        "SELECT value, ts FROM readings WHERE sensor = ? AND level IS ?"
        " ORDER BY ts DESC LIMIT 1",
        (sensor, level),
    ).fetchone()
    if not row:
        return None
    return {"value": row["value"], "time": row["ts"], "unit": SENSORS[sensor]}


BATTERY_WINDOWS = (1, 5, 10)  # minutes


def battery_averages(c):
    """Average battery % over the last 1, 5 and 10 minutes. One reading can jump
    around (the ADC is noisy), so the dashboard shows these instead."""
    now = datetime.now(LOCAL_TZ)
    out = []
    for minutes in BATTERY_WINDOWS:
        # ts is stored in local time (+08:00), so comparing the text is safe
        since = (now - timedelta(minutes=minutes)).isoformat(timespec="seconds")
        row = c.execute(
            "SELECT ROUND(AVG(value), 1) AS avg, COUNT(*) AS n FROM readings"
            " WHERE sensor = 'battery_pct' AND ts >= ?",
            (since,),
        ).fetchone()
        out.append({"minutes": minutes, "value": row["avg"], "n": row["n"]})
    return out


def sensor_warnings(c):
    """Warnings for the dashboard, one per sensor (and level) that has a problem:
    its last ZERO_RUN values are all 0, or it has sent nothing for STALL_SECONDS."""
    now = datetime.now(LOCAL_TZ)
    out = []
    groups = c.execute("SELECT DISTINCT sensor, level FROM readings").fetchall()
    for g in groups:
        sensor, level = g["sensor"], g["level"]
        rows = c.execute(
            "SELECT value, ts FROM readings WHERE sensor = ? AND level IS ?"
            " ORDER BY ts DESC LIMIT ?",
            (sensor, level, ZERO_RUN),
        ).fetchall()
        if not rows:
            continue
        age = (now - datetime.fromisoformat(rows[0]["ts"])).total_seconds()
        if age > RETIRED_SECONDS:
            continue
        if age > STALL_SECONDS and sensor not in BOOT_ONLY:
            out.append({"sensor": sensor, "level": level,
                        "message": f"no data for {int(age // 60)} min"})
        if (sensor not in NOT_ZERO_SENSORS and len(rows) == ZERO_RUN
                and all(r["value"] == 0 for r in rows)):
            out.append({"sensor": sensor, "level": level,
                        "message": f"sent 0 {ZERO_RUN} times in a row"})
    return out


def lead_position(lead):
    """Camera position from the ESP32's lead_level: 1-3 is that level, 0 is not at a level.
    None when the ESP32 has not reported it, so the older position is used."""
    if not lead:
        return None
    level = int(lead["value"])
    return {"level": level if level in LEVELS else None, "time": lead["time"]}


@app.get("/api/latest")
def latest():
    with db() as c:
        result = {s: reading_json(c, s, None) for s in SYSTEM_SENSORS}
        result["warnings"] = sensor_warnings(c)
        result["battery_avg"] = battery_averages(c)
        result["levels"] = {}
        for n in LEVELS:
            entry = {s: reading_json(c, s, n) for s in LEVEL_SENSORS}
            files = photo_files(n)  # newest first
            entry["photo"] = ({"name": files[0].name, "time": photo_time(files[0])}
                              if files else None)
            result["levels"][n] = entry
        result["alerts"] = alerts.active()
    # when the camera last sent something; after a restart, the newest photo file's time
    last = camera_seen["time"]
    if last is None:
        files = photo_files()
        last = photo_time(files[0]) if files else None
    result["camera"] = {"time": last, "seconds": CAMERA_SECONDS}
    result["position"] = lead_position(result.get("lead_level")) or dict(position)
    return result


# Live video: the ESP32-CAM pushes its newest frame here. Only the latest
# frame is kept in memory, so no files pile up.
live = {"frame": None, "n": 0}
MAX_FRAME_BYTES = 2_000_000


@app.post("/stream/frame")
async def post_frame(request: Request, x_api_key: str = Header(None)):
    if x_api_key != API_KEY:
        raise HTTPException(status_code=401)
    data = await request.body()
    if not data:
        raise HTTPException(status_code=400, detail="empty frame")
    if len(data) > MAX_FRAME_BYTES:
        raise HTTPException(status_code=413, detail="frame too large")
    live["frame"] = data
    live["n"] += 1
    mark_camera()
    return {"ok": True, "n": live["n"]}


@app.get("/api/stream/live")
async def live_video():
    """MJPEG stream: a browser shows it with <img src="/api/stream/live">."""
    async def frames():
        last = -1
        while True:
            if live["frame"] is not None and live["n"] != last:
                last = live["n"]
                f = live["frame"]
                yield (b"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: "
                       + str(len(f)).encode() + b"\r\n\r\n" + f + b"\r\n")
            await asyncio.sleep(0.05)

    return StreamingResponse(
        frames(), media_type="multipart/x-mixed-replace; boundary=frame",
        headers={"Cache-Control": "no-cache"},
    )


@app.get("/api/photo/latest")
def latest_photo(level: int | None = None):
    check_level(level)
    files = photo_files(level)
    if not files:
        raise HTTPException(status_code=404)
    return FileResponse(files[0], media_type="image/jpeg",
                        headers={"Cache-Control": "no-store"})


@app.get("/photos")
def photos_page():
    return page("photos.html")


@app.get("/api/photos")
def list_photos(level: int | None = None, limit: int = 0):
    """Newest first. ?level=2 gives one level; ?limit=6 gives the first 6 (0 = all)."""
    check_level(level)
    files = photo_files(level)
    if limit > 0:
        files = files[:limit]
    return [{"name": p.name, "time": photo_time(p), "level": photo_level(p.name)}
            for p in files]


@app.get("/api/photos/{name}")
def get_photo(name: str):
    if not PHOTO_NAME.match(name):
        raise HTTPException(status_code=404)
    path = IMG_DIR / name
    if not path.is_file():
        raise HTTPException(status_code=404)
    return FileResponse(path, media_type="image/jpeg",
                        headers={"Cache-Control": "public, max-age=86400"})


@app.get("/api/history")
def history(sensor: str, days: int = 30, level: int | None = None,
            day: str | None = None):
    """Stats per day (last N days), or per hour for one day with ?day=YYYY-MM-DD.
    ?level=1|2|3 narrows to one level; without it, all rows are included."""
    if sensor not in SENSORS:
        raise HTTPException(status_code=400, detail="unknown sensor")
    check_level(level)
    args = [sensor]
    level_sql = ""
    if level is not None:
        level_sql = " AND level = ?"
        args.append(level)
    stats = ("SELECT {label} AS label, ROUND(AVG(value), 2) AS avg, MIN(value) AS min,"
             " MAX(value) AS max, COUNT(*) AS n"
             " FROM readings WHERE sensor = ?" + level_sql)
    if day is not None:
        try:
            datetime.strptime(day, "%Y-%m-%d")
        except ValueError:
            raise HTTPException(status_code=400, detail="day must be YYYY-MM-DD")
        # ts is local ISO time (2026-12-03T14:05:00+03:00), so characters 12-13 are the hour
        sql = (stats.format(label="substr(ts, 12, 2) || ':00'")
               + " AND day = ? GROUP BY label ORDER BY label DESC")
        args.append(day)
    else:
        days = max(1, min(days, 365))
        sql = (stats.format(label="day")
               + " GROUP BY label ORDER BY label DESC LIMIT ?")
        args.append(days)
    with db() as c:
        rows = c.execute(sql, args).fetchall()
    # oldest first, so the graph reads left to right
    return {"sensor": sensor, "unit": SENSORS[sensor], "level": level, "day": day,
            "days": [dict(r) for r in reversed(rows)]}
