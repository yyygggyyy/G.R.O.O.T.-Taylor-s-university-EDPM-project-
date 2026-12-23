// Dashboard: no 10-second polling. The server tells us when new data arrives
// or the camera moves (the ESP32 woke up and sent something), and we fetch
// once at that moment.

// If the newest reading is younger than this, the badge says "sending data".
// The ESP32-S3 sends once a minute. No data for 5 minutes = device offline.
const AWAKE_SECONDS = 300;

// Lead screw values are shown under the base figure, not as cards.
const HIDDEN_CARDS = ["lead_pos_mm", "lead_level"];

// Battery, TDS and the water tank belong to the whole system.
const SYSTEM_SENSORS = {
  battery_pct: "Battery", tds: "TDS level",
  water_level: "Water level", water_temp: "Water temp",
  solar_volt: "Solar", solar_amp: "Solar", solar_watt: "Solar",
  lead_pos_mm: "Lead position", lead_level: "Lead level",
};
// INA219 readings: one window with three values, shown after Water temp.
const SOLAR = { solar_volt: "V", solar_amp: "A", solar_watt: "W" };
// Temperature and humidity belong to one level, each level has its own box.
const LEVEL_SENSORS = { temperature: "Temperature", humidity: "Humidity" };
// Short names for the alert pill.
const SENSOR_LABELS = {
  battery: "Battery", battery_pct: "Battery", battery_volt: "Battery V",
  temperature: "Temperature", humidity: "Humidity", water_temp: "Water temp",
  water_level: "Water level", tds: "TDS", solar_volt: "Solar V",
  solar_amp: "Solar A", solar_watt: "Solar W", esp32: "ESP32",
};
const LEVELS = [1, 2, 3];

let latest = null;  // last data received from the server
const shownPhoto = {};  // level -> photo name shown now (download only when it changes)

function fmtTime(iso) {
  return new Date(iso).toLocaleString(undefined, { dateStyle: "medium", timeStyle: "short" });
}

function ago(iso) {
  const s = Math.max(0, Math.round((Date.now() - new Date(iso)) / 1000));
  if (s < 60) return "just now";
  if (s < 3600) return `${Math.floor(s / 60)} min ago`;
  if (s < 86400) return `${Math.floor(s / 3600)} h ago`;
  return `${Math.floor(s / 86400)} d ago`;
}

// The newest time that any sensor or the camera reported.
function newestTime() {
  const stamps = [latest.position.time];
  for (const key of Object.keys(SYSTEM_SENSORS)) {
    stamps.push(latest[key] && latest[key].time);
  }
  for (const n of LEVELS) {
    for (const key of Object.keys(LEVEL_SENSORS)) {
      const r = latest.levels[n][key];
      stamps.push(r && r.time);
    }
  }
  const valid = stamps.filter(Boolean);
  if (!valid.length) return null;
  return valid.reduce((a, b) => (new Date(b) > new Date(a) ? b : a));
}

// Camera icon: green when a photo or frame arrived recently, red when not.
// The server sends the time of the last one (latest.camera.time).
function drawCamera() {
  const el = document.getElementById("cam-status");
  const text = document.getElementById("cam-text");
  const last = latest.camera && latest.camera.time;
  const secs = (latest.camera && latest.camera.seconds) || 30;
  if (!last) {
    el.className = "cam-status";
    text.textContent = "Camera: not connected";
    el.title = "No photo received yet";
    return;
  }
  const age = (Date.now() - new Date(last)) / 1000;
  const connected = age < secs;
  el.className = "cam-status " + (connected ? "connected" : "disconnected");
  text.textContent = connected ? "Camera: connected" : "Camera: not connected";
  el.title = `Last photo or frame ${fmtTime(last)} (${ago(last)})`;
}

// ESP32-S3 icon: green when a sensor reading arrived recently, red when not.
// Only the whole-system sensors count (the camera position and the DHT are not the ESP32-S3).
const ESP_SECONDS = 120;  // the ESP32-S3 sends every 30 s; nothing for 2 min = not connected

function esp32Newest() {
  const stamps = Object.keys(SYSTEM_SENSORS).map(k => latest[k] && latest[k].time);
  const valid = stamps.filter(Boolean);
  if (!valid.length) return null;
  return valid.reduce((a, b) => (new Date(b) > new Date(a) ? b : a));
}

let espConnected = false;  // set by drawEsp, read by drawAlertPill

function drawEsp(newest) {
  const el = document.getElementById("esp-status");
  const text = document.getElementById("esp-text");
  espConnected = false;
  if (!newest) {
    el.className = "cam-status";
    text.textContent = "ESP32-S3: not connected";
    el.title = "No sensor reading yet";
    return;
  }
  const age = (Date.now() - new Date(newest)) / 1000;
  const connected = age < ESP_SECONDS;
  espConnected = connected;
  el.className = "cam-status " + (connected ? "connected" : "disconnected");
  text.textContent = connected ? "ESP32-S3: connected" : "ESP32-S3: not connected";
  el.title = `Last sensor reading ${fmtTime(newest)} (${ago(newest)})`;
}

// Label, value and time of one reading, as HTML.
function readingHTML(name, reading) {
  if (!reading) {
    return `<div class="label">${name}</div><div class="value">--</div><div class="time">No reading yet</div>`;
  }
  return `<div class="label">${name}</div>` +
    `<div class="value">${reading.value}<span class="unit">${reading.unit}</span></div>` +
    `<div class="time">${fmtTime(reading.time)} (${ago(reading.time)})</div>`;
}

// Escape text before putting it into HTML.
function esc(text) {
  return String(text).replace(/[&<>"']/g, ch =>
    ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[ch]);
}

function solarHTML(awake) {
  const values = Object.entries(SOLAR).map(([key, unit]) => {
    const r = latest[key];
    return `<div class="solar-value">${r ? r.value : "—"}<span class="unit">${unit}</span></div>`;
  }).join("");
  const times = Object.keys(SOLAR).map(k => latest[k] && latest[k].time).filter(Boolean).sort();
  const newest = times.length ? times[times.length - 1] : null;
  return `<div class="card accent${awake ? "" : " stale"}">` +
    `<div class="label">Solar</div><div class="solar-row">${values}</div>` +
    `<div class="time">${newest ? `${fmtTime(newest)} (${ago(newest)})` : "No data yet"}</div></div>`;
}

// Battery card: the percentage, and the voltage with a small bolt icon.
const BOLT_ICON = `<svg class="bolt" viewBox="0 0 24 24" width="12" height="12" aria-hidden="true">` +
  `<path d="M13 2 4 14h7l-1 8 9-12h-7z" fill="currentColor"/></svg>`;
function batteryHTML(awake) {
  const pct = latest.battery_pct;
  const volt = latest.battery_volt;
  return `<div class="card accent${awake ? "" : " stale"}">` +
    `<div class="label">Battery</div>` +
    `<div class="value">${pct ? pct.value : "--"}<span class="unit">%</span></div>` +
    `<div class="time">${volt ? `${BOLT_ICON}${volt.value} V` : "--"}</div></div>`;
}

function drawSystem(awake) {
  const box = document.getElementById("system-cards");
  const cards = [];
  for (const [key, name] of Object.entries(SYSTEM_SENSORS)) {
    if (HIDDEN_CARDS.includes(key)) continue;
    if (key === "battery_pct") {
      cards.push(batteryHTML(awake));
      continue;
    }
    if (key in SOLAR) {
      if (key === "solar_volt") cards.push(solarHTML(awake));  // one window for all three
      continue;
    }
    cards.push(`<div class="card accent${awake ? "" : " stale"}">${readingHTML(name, latest[key])}</div>`);
  }
  box.innerHTML = cards.join("");
}

// Each problem is its own chip under the status row: a sensor that is not
// connected (from the watchdog), and each warning (0 readings, or no data for a while).
// The ESP32 has its own icon, so its "offline" alert is not repeated here.
const ALERT_ICON = `<svg viewBox="0 0 24 24" width="12" height="12" aria-hidden="true">` +
  `<circle cx="12" cy="12" r="8" fill="none" stroke="currentColor" stroke-width="2.4"/>` +
  `<path d="M6 18 18 6" stroke="currentColor" stroke-width="2.4"/></svg>`;

function drawAlertPill() {
  const box = document.getElementById("alerts-list");
  const items = [];
  // while the ESP32-S3 is not connected, its sensors cannot report: no sensor alerts
  if (!espConnected) {
    box.hidden = true;
    box.innerHTML = "";
    return;
  }
  for (const a of latest.alerts || []) {
    if (a.sensor === "esp32") continue;
    const name = SENSOR_LABELS[a.sensor] || a.sensor.replace(/_/g, " ");
    items.push({ text: `${name}: not connected`, title: a.message });
  }
  for (const w of latest.warnings || []) {
    const name = SENSOR_LABELS[w.sensor] || w.sensor.replace(/_/g, " ");
    const level = w.level ? ` (level ${w.level})` : "";
    items.push({ text: `${name}${level}: ${w.message}`, title: w.message });
  }
  if (!items.length) {
    box.hidden = true;
    box.innerHTML = "";
    return;
  }
  box.hidden = false;
  box.innerHTML = items.map(i =>
    `<span class="alert-chip" title="${esc(i.title)}">${ALERT_ICON}${esc(i.text)}</span>`).join("");
}

// Lead screw position: a small line under the base figure.
function drawLeadPos() {
  const el = document.getElementById("lead-pos");
  const r = latest.lead_pos_mm;
  el.textContent = r ? `Lead screw: ${r.value} mm` : "Lead screw: --";
}

// One level box: its temperature, humidity and latest photo.
function drawLevel(n, awake, pos) {
  const box = document.querySelector(`.level[data-level="${n}"]`);
  const data = latest.levels[n];
  box.classList.toggle("stale", !awake);

  const tag = box.querySelector(".tag");
  const here = pos.level === n;
  tag.textContent = here ? "Camera here now" : "";
  tag.classList.toggle("live", here);

  box.querySelector(".level-values").innerHTML =
    `<div class="card inset">${readingHTML("Temperature", data.temperature)}</div>` +
    `<div class="card inset">${readingHTML("Humidity", data.humidity)}</div>`;

  // only download the photo again when a new one has arrived
  const holder = box.querySelector(".level-photo");
  const photo = data.photo;
  if (!photo) {
    holder.innerHTML = `<div class="empty">No photo yet</div>`;
    delete shownPhoto[n];
  } else if (shownPhoto[n] !== photo.name) {
    holder.innerHTML =
      `<img class="photo" alt="Latest photo, level ${n}" src="/api/photos/${photo.name}">` +
      `<div class="time">Photo: ${fmtTime(photo.time)} (${ago(photo.time)})</div>`;
    shownPhoto[n] = photo.name;
  } else {
    holder.querySelector(".time").textContent = `Photo: ${fmtTime(photo.time)} (${ago(photo.time)})`;
  }
}

// Light the level the camera is on.
function drawBase(pos) {
  for (const g of document.querySelectorAll(".lvl")) {
    g.classList.toggle("active", Number(g.dataset.level) === pos.level);
  }
}

function drawCameraCaption(pos) {
  const cap = document.getElementById("cam-caption");
  if (pos.level !== null) {
    cap.textContent = `Camera at Level ${pos.level}, last update ${ago(pos.time)}`;
  } else if (pos.time) {
    cap.textContent = `Camera between levels, last update ${ago(pos.time)}`;
  } else {
    cap.textContent = "Camera position not reported yet";
  }
}

// Redraw from the data we already have. This makes NO network request,
// it only updates the "x min ago" text and the awake/sleeping badge.
function render() {
  if (!latest) return;
  const newest = newestTime();
  const awake = newest !== null && (Date.now() - new Date(newest)) / 1000 < AWAKE_SECONDS;
  const pos = latest.position;
  drawEsp(esp32Newest());
  drawCamera();
  drawSystem(awake);
  drawAlertPill();
  for (const n of LEVELS) drawLevel(n, awake, pos);
  drawBase(pos);
  drawCameraCaption(pos);
  drawLeadPos();
}

async function fetchLatest() {
  try {
    const res = await fetch("/api/latest", { cache: "no-store" });
    if (!res.ok) throw new Error(`server answered ${res.status}`);
    latest = await res.json();
  } catch (err) {
    document.getElementById("esp-text").textContent = "Server not reachable. Retrying...";
    return;
  }
  try {
    render();
  } catch (err) {
    // the server answered, but the page could not draw it: say so, don't blame the network
    document.getElementById("esp-text").textContent = "Dashboard error: " + err.message;
    console.error(err);
  }
}

// The browser keeps one quiet connection open. A message only arrives
// when the server received new data or the camera moved.
const events = new EventSource("/api/events");
events.onopen = fetchLatest;                 // also catches up after a reconnect
events.onmessage = fetchLatest;
events.onerror = () => {
  document.getElementById("esp-text").textContent = "Server not reachable. Retrying...";
};

// every 30 s: refresh the "x min ago" text locally (no server request)
setInterval(render, 30000);
