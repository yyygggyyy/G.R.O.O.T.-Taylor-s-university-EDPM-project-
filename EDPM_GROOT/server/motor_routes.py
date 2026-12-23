"""Manual lead screw control: 10 cm up/down, stop, latched emergency stop.

Website -> POST /motor/cmd   (header x-control-token)
ESP32   -> GET  /motor/poll  (header x-api-key)

Include in the app with:  app.include_router(motor_router)
Run uvicorn with ONE worker, the state lives in memory.
"""
import os
import threading
import time

from fastapi import APIRouter, Header, HTTPException, Query
from fastapi.responses import HTMLResponse
from pydantic import BaseModel

router = APIRouter(prefix="/motor")

API_KEY = os.environ["GROOT_API_KEY"]           # same key the ESP32 already sends (config.h API_KEY)
CONTROL_TOKEN = os.environ["CONTROL_TOKEN"]     # password for the dashboard buttons
MAX_MM = 410.0
MOVE_MM = 100.0
ALLOWED = {"up10", "down10", "stop", "zero", "estop", "reset"}
OFFLINE_AFTER_S = 5

_lock = threading.Lock()
_state = {
    "id": 0, "cmd": "none",            # the command the ESP32 executes once per id
    "estop": False,                    # latched emergency stop (set from the dashboard)
    "pos_mm": None, "top": None, "bottom": None,
    "btn": None, "moving": False, "last_poll": None,
}


class Cmd(BaseModel):
    action: str


def _check_control(token):
    if token != CONTROL_TOKEN:
        raise HTTPException(status_code=401, detail="bad control token")


def _online():
    lp = _state["last_poll"]
    return lp is not None and time.time() - lp < OFFLINE_AFTER_S


def _issue(name):
    _state["id"] += 1
    _state["cmd"] = name


@router.post("/cmd")
def send_cmd(c: Cmd, x_control_token: str = Header(default="")):
    _check_control(x_control_token)
    if c.action not in ALLOWED:
        raise HTTPException(status_code=400, detail="unknown action")

    with _lock:
        if c.action == "reset":
            _state["estop"] = False
            return {"ok": True, "estop": False}

        if c.action == "estop":
            _state["estop"] = True
            _issue("stop")
            return {"ok": True, "estop": True}

        if _state["estop"]:
            raise HTTPException(status_code=409, detail="emergency stop is latched, press RESET first")

        if c.action in ("up10", "down10", "zero"):
            if not _online():
                raise HTTPException(status_code=503, detail="motor controller offline")
            if _state["moving"]:
                raise HTTPException(status_code=409, detail="motor is still moving")

        if c.action == "up10" and _state["pos_mm"] is not None \
                and _state["pos_mm"] + MOVE_MM > MAX_MM:
            raise HTTPException(status_code=409, detail="would exceed max travel")
        if c.action == "down10" and _state["pos_mm"] is not None \
                and _state["pos_mm"] - MOVE_MM < 0:
            raise HTTPException(status_code=409, detail="would go below level 1")

        _issue(c.action)
        return {"ok": True, "cmd": c.action}


@router.get("/poll")
def poll(pos_mm: float = Query(0.0),
         top: int = Query(0),
         bottom: int = Query(0),
         btn: int = Query(0),
         moving: int = Query(0),
         x_api_key: str = Header(default="")):
    if x_api_key != API_KEY:
        raise HTTPException(status_code=401, detail="bad api key")
    with _lock:
        _state.update(pos_mm=pos_mm, top=top, bottom=bottom, btn=btn,
                      moving=bool(moving), last_poll=time.time())
        return {"estop": _state["estop"], "id": _state["id"], "cmd": _state["cmd"]}


@router.get("/status")
def status(x_control_token: str = Header(default="")):
    _check_control(x_control_token)
    with _lock:
        return {
            "online": _online(),
            "estop": _state["estop"],
            "button_pressed": bool(_state["btn"]),
            "moving": _state["moving"],
            "pos_mm": _state["pos_mm"],
            "top_endstop": _state["top"],
            "bottom_endstop": _state["bottom"],
        }


@router.get("/ui", response_class=HTMLResponse)
def ui():
    return HTML_PAGE


HTML_PAGE = """<!doctype html>
<html><head><meta charset="utf-8"><title>Lead screw</title>
<style>
body{font-family:sans-serif;max-width:460px;margin:30px auto;text-align:center}
button{font-size:18px;padding:14px 18px;margin:6px;border:0;border-radius:8px;background:#2a7;color:#fff}
button:disabled{background:#aaa}
.stop{background:#e90}
.estop{background:#c00;font-size:22px;padding:20px 30px;font-weight:bold}
.reset{background:#555}
#status{font-family:monospace;text-align:left;background:#eee;padding:10px;border-radius:8px;white-space:pre}
</style></head><body>
<h2>Lead screw</h2>
<div>
  <button id="up">+10 cm UP</button>
  <button id="down">-10 cm DOWN</button>
</div>
<div><button class="stop" id="stop">STOP</button></div>
<div><button class="estop" id="estop">EMERGENCY STOP</button></div>
<div><button class="reset" id="reset">RESET E-STOP</button></div>
<div><button class="reset" id="zero">Set current position = 0 cm</button></div>
<pre id="status">connecting...</pre>
<script>
let token = sessionStorage.getItem('ctok') || prompt('Control token:');
if (token) sessionStorage.setItem('ctok', token);
let last = {};

async function send(action) {
  const r = await fetch('/motor/cmd', {method: 'POST',
    headers: {'Content-Type': 'application/json', 'x-control-token': token},
    body: JSON.stringify({action})});
  if (!r.ok) {
    const j = await r.json().catch(() => ({}));
    alert('Refused: ' + (j.detail || r.status));
  }
  refresh();
}

document.getElementById('up').onclick = () => send('up10');
document.getElementById('down').onclick = () => send('down10');
document.getElementById('stop').onclick = () => send('stop');
document.getElementById('estop').onclick = () => send('estop');
document.getElementById('reset').onclick = () => send('reset');
document.getElementById('zero').onclick = () => {
  if (confirm('Make the current position 0 cm (level 1)?')) send('zero');
};

async function refresh() {
  try {
    const r = await fetch('/motor/status', {headers: {'x-control-token': token}});
    if (!r.ok) return;
    last = await r.json();
    document.getElementById('status').textContent = JSON.stringify(last, null, 2);
    const canMove = last.online && !last.moving && !last.estop;
    document.getElementById('up').disabled = !canMove;
    document.getElementById('down').disabled = !canMove;
    document.getElementById('zero').disabled = !last.online || last.moving;
  } catch (e) {}
}
setInterval(refresh, 1000);
refresh();
</script></body></html>
"""
