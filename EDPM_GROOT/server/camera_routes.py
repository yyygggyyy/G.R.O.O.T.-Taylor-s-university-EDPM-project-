"""ESP32-CAM picture receiver.

ESP32-CAM -> POST /camera/upload   (raw JPEG body, header x-api-key)

Pictures are checked and logged, then dropped. Nothing is written to disk.

Include in the app with:  app.include_router(camera_router)
"""
import os

from fastapi import APIRouter, Header, HTTPException, Request

router = APIRouter(prefix="/camera")

API_KEY = os.environ["GROOT_API_KEY"]   # same key the ESP32 already sends (config.h API_KEY)
MAX_BYTES = 2_000_000                   # reject anything larger than 2 MB


@router.post("/upload")
async def upload(request: Request, x_api_key: str = Header(default="")):
    if x_api_key != API_KEY:
        raise HTTPException(status_code=401, detail="bad api key")

    body = await request.body()
    if len(body) == 0 or len(body) > MAX_BYTES:
        raise HTTPException(status_code=413, detail="empty or too large")
    if not body.startswith(b"\xff\xd8"):   # JPEG start-of-image marker
        raise HTTPException(status_code=400, detail="not a JPEG")

    print(f"camera: received {len(body)} bytes (not stored)", flush=True)
    return {"ok": True, "bytes": len(body)}
