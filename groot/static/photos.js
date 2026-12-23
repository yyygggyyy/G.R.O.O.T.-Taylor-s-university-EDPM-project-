// Photo archive: one column per level, newest first, like a file explorer.
// Each photo is a framed card with its time underneath.
// Clicking a photo opens it at full size in a new tab.
// Photos taken before levels existed have no level: they get their own
// column, shown only when there are any.
const columns = document.getElementById("columns");
const count = document.getElementById("count");
const LEVELS = [1, 2, 3];

function fmtTime(iso) {
  return new Date(iso).toLocaleString(undefined, { dateStyle: "short", timeStyle: "short" });
}

function tile(p) {
  const src = `/api/photos/${p.name}`;
  const a = document.createElement("a");
  a.className = "photo-cell";
  a.href = src;
  a.target = "_blank";
  a.title = fmtTime(p.time);
  a.innerHTML =
    `<img loading="lazy" src="${src}" alt="Photo ${p.name}">` +
    `<div class="caption">${fmtTime(p.time)}</div>`;
  return a;
}

function column(heading, list) {
  const col = document.createElement("section");
  col.className = "photo-col";
  const head = document.createElement("div");
  head.className = "label photo-col-head";
  head.textContent = `${heading} · ${list.length}`;
  col.appendChild(head);
  if (!list.length) {
    const empty = document.createElement("div");
    empty.className = "empty";
    empty.textContent = "No photos yet";
    col.appendChild(empty);
  }
  for (const p of list) col.appendChild(tile(p));
  return col;
}

async function load() {
  try {
    const res = await fetch("/api/photos", { cache: "no-store" });
    const photos = await res.json();
    count.textContent = photos.length
      ? `${photos.length} photos (the newest 200 per level are kept)`
      : "No photos yet";
    columns.innerHTML = "";
    for (const n of LEVELS) {
      columns.appendChild(column(`Level ${n}`, photos.filter(p => p.level === n)));
    }
    const unlabelled = photos.filter(p => p.level === null);
    if (unlabelled.length) columns.appendChild(column("Unlabelled", unlabelled));
  } catch (err) {
    count.textContent = "Server not reachable.";
  }
}

load();
