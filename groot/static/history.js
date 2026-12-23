// History page: average, min and max per sensor, with a simple graph.
// Last 7 / 30 days: one point per day. One day: one point per hour, for the chosen date.
// Temperature and humidity are shown per level (one line and one table each).
// Battery, TDS and the water tank belong to the whole system, so they get one line and one table.
const sensorSel = document.getElementById("sensor");
const rangeSel = document.getElementById("range");
const dateSel = document.getElementById("date");
const svg = document.getElementById("chart");
const legend = document.getElementById("legend");
const noData = document.getElementById("no-data");
const title = document.getElementById("chart-title");
const tablesBox = document.getElementById("tables");

const W = 900, H = 320, PAD = 45;
const LEVEL_SENSORS = ["temperature", "humidity"];
const LEVELS = [1, 2, 3];
const LEVEL_COLORS = { 1: "#5fa776", 2: "#d9a441", 3: "#4a9fd8" };
const SYSTEM_COLOR = "#5fa776";
const HOURS = Array.from({ length: 24 }, (_, h) => `${String(h).padStart(2, "0")}:00`);
const ns = "http://www.w3.org/2000/svg";

// Today's date in the browser's local time, as YYYY-MM-DD (the server stores local dates).
function localDate(d = new Date()) {
  const pad = n => String(n).padStart(2, "0");
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())}`;
}

function drawChart(series, unit, axis, tickIdx) {
  svg.innerHTML = "";
  const withData = series.filter(s => s.days.length);
  if (withData.length === 0) {
    noData.style.display = "block";
    return;
  }
  noData.style.display = "none";

  const all = withData.flatMap(s => s.days);
  let lo = Math.min(...all.map(d => d.min));
  let hi = Math.max(...all.map(d => d.max));
  if (lo === hi) { lo -= 1; hi += 1; }

  const x = i => axis.length === 1 ? W / 2 : PAD + i * (W - 2 * PAD) / (axis.length - 1);
  const y = v => H - PAD - (v - lo) / (hi - lo) * (H - 2 * PAD);

  const el = (tag, attrs, text) => {
    const node = document.createElementNS(ns, tag);
    for (const [k, v] of Object.entries(attrs)) node.setAttribute(k, v);
    if (text !== undefined) node.textContent = text;
    svg.appendChild(node);
    return node;
  };

  // grid lines and axis labels
  el("line", { x1: PAD, x2: W - PAD, y1: y(lo), y2: y(lo), stroke: "#2a2a2a" });
  el("line", { x1: PAD, x2: W - PAD, y1: y(hi), y2: y(hi), stroke: "#2a2a2a" });
  el("text", { x: 5, y: y(hi) + 4 }, `${hi.toFixed(1)} ${unit}`);
  el("text", { x: 5, y: y(lo) + 4 }, `${lo.toFixed(1)} ${unit}`);

  for (const s of withData) {
    const color = s.color;
    const pts = (key) => s.days
      .map(d => `${x(axis.indexOf(d.label))},${y(d[key])}`).join(" ");
    // the system sensors also show their min-max band in grey
    if (s.band) {
      el("polyline", { points: pts("max"), fill: "none", stroke: "#555", "stroke-width": 1.5 });
      el("polyline", { points: pts("min"), fill: "none", stroke: "#555", "stroke-width": 1.5 });
    }
    el("polyline", { points: pts("avg"), fill: "none", stroke: color, "stroke-width": 3 });
    for (const d of s.days) {
      el("circle", { cx: x(axis.indexOf(d.label)), cy: y(d.avg), r: 4, fill: color });
    }
  }

  // labels under the chart (first and last date, or every few hours)
  for (const i of tickIdx(axis)) {
    const anchor = i === 0 ? "start" : i === axis.length - 1 ? "end" : "middle";
    el("text", { x: x(i), y: H - 12, "text-anchor": anchor }, axis[i]);
  }
}

function drawLegend(series) {
  legend.innerHTML = "";
  if (series.length < 2) return;
  for (const s of series) {
    const item = document.createElement("span");
    item.className = "legend-item";
    item.innerHTML = `<span class="swatch" style="background:${s.color}"></span>${s.name}`;
    legend.appendChild(item);
  }
}

function tableHTML(heading, days, unit, firstCol) {
  const rows = [...days].reverse().map(d =>
    `<tr><td>${d.label}</td><td>${d.avg} ${unit}</td><td>${d.min} ${unit}</td>` +
    `<td>${d.max} ${unit}</td><td>${d.n}</td></tr>`
  ).join("");
  // collapsed by default; click the heading to show the rows
  return `<details class="card table-card">` +
    `<summary class="label">${heading}</summary>` +
    `<table><thead><tr><th>${firstCol}</th><th>Average</th><th>Min</th><th>Max</th><th>Readings</th></tr></thead>` +
    `<tbody>${rows}</tbody></table></details>`;
}

function drawTables(series, unit, firstCol) {
  tablesBox.innerHTML = series.map(s => tableHTML(s.name, s.days, unit, firstCol)).join("");
}

// Ask the server for one series: a level, or the whole system.
// `query` is either "days=7" or "day=2026-12-03".
async function fetchSeries(sensor, query, level) {
  const q = `sensor=${sensor}&${query}` + (level ? `&level=${level}` : "");
  const res = await fetch(`/api/history?${q}`, { cache: "no-store" });
  const data = await res.json();
  // older servers name the point "day" instead of "label"
  data.days = data.days.map(d => ({ ...d, label: d.label ?? d.day }));
  return data;
}

async function load() {
  const sensor = sensorSel.value;
  const byHour = rangeSel.value === "day";
  dateSel.style.display = byHour ? "" : "none";
  if (!dateSel.value) dateSel.value = localDate();
  dateSel.max = localDate();

  const query = byHour ? `day=${dateSel.value}` : `days=${rangeSel.value}`;
  // one day: every hour of the day on the axis; several days: only the days that have data
  const axisOf = series => byHour ? HOURS
    : [...new Set(series.flatMap(s => s.days.map(d => d.label)))].sort();
  const ticksOf = axis => byHour
    ? axis.map((_, i) => i).filter(i => i % 3 === 0 || i === axis.length - 1)
    : axis.length ? [...new Set([0, axis.length - 1])] : [];
  const firstCol = byHour ? "Hour" : "Day";
  const timeText = byHour ? `on ${dateSel.value}` : "";

  const sensorName = sensorSel.options[sensorSel.selectedIndex].text;
  try {
    let series, unit;
    if (LEVEL_SENSORS.includes(sensor)) {
      const data = await Promise.all(LEVELS.map(n => fetchSeries(sensor, query, n)));
      unit = data[0].unit;
      series = data.map((d, i) => ({
        name: `Level ${LEVELS[i]}`, color: LEVEL_COLORS[LEVELS[i]], days: d.days, band: false,
      }));
      title.textContent = byHour
        ? `${sensorName} per level: hourly average ${timeText}`
        : `${sensorName} per level: daily average`;
    } else {
      const d = await fetchSeries(sensor, query, null);
      unit = d.unit;
      series = [{ name: sensorName, color: SYSTEM_COLOR, days: d.days, band: true }];
      title.textContent = byHour
        ? `${sensorName}: hourly average, min and max ${timeText}`
        : `${sensorName}: daily average, min and max`;
    }
    const axis = axisOf(series);
    drawLegend(series);
    drawChart(series, unit, axis, ticksOf);
    drawTables(series, unit, firstCol);
  } catch (err) {
    noData.textContent = "Server not reachable.";
    noData.style.display = "block";
    tablesBox.innerHTML = "";
  }
}

sensorSel.addEventListener("change", load);
rangeSel.addEventListener("change", load);
dateSel.addEventListener("change", load);
load();
