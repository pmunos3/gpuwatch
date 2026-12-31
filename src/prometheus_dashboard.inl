// Appended by prometheus.cpp via #include at EOF — keeps the new HTML
// dashboard + /data JSON mirror in their own file so prometheus.cpp's
// original metrics code reads unchanged.

QByteArray PrometheusServer::renderDataJson() const {
    if (!m_backend) return "{\"gpus\":[]}";
    const QVariantList gpus = m_backend->gpus();
    QJsonArray arr;
    for (const QVariant &v : gpus) {
        const QVariantMap r = v.toMap();
        QJsonObject o;
        auto copyStr = [&](const char *k){ o.insert(k, r.value(k).toString()); };
        auto copyNum = [&](const char *k){ o.insert(k, r.value(k).toDouble()); };
        copyStr("host");
        copyStr("vendor");
        copyNum("index");
        copyStr("name");
        copyStr("uuid");
        copyStr("pci");
        copyStr("utilGpu");
        copyStr("utilMemory");
        copyStr("memoryUsed");
        copyStr("memoryTotal");
        copyStr("temperature");
        copyStr("power");
        copyStr("fan");
        copyNum("utilGpuPct");
        copyNum("utilMemPct");
        copyNum("tempC");
        copyNum("powerW");
        copyNum("fanPct");
        copyNum("fanRpm");
        o.insert("tempAlert", r.value("tempAlert").toBool());
        QJsonArray procs;
        for (const QVariant &pv : r.value("processes").toList()) {
            const QVariantMap p = pv.toMap();
            QJsonObject po;
            po.insert("pid", p.value("pid").toString());
            po.insert("name", p.value("name").toString());
            po.insert("memoryUsed", p.value("memoryUsed").toString());
            procs.append(po);
        }
        o.insert("processes", procs);
        arr.append(o);
    }
    QJsonObject root;
    root.insert("gpus", arr);
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

QByteArray PrometheusServer::renderIndexHtml() const {
    // Self-contained: no CDN, no fonts, no framework. The client builds
    // each card's DOM once, keyed by GPU UUID, and from then on only
    // updates text content and bar widths. That keeps the element
    // identity stable so CSS transitions actually animate between poll
    // ticks instead of restarting from zero on every innerHTML swap.
    static const char *kPage = R"HTML(<!doctype html>
<html lang="en"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>gpuwatch</title>
<style>
  :root {
    --bg: #11131a; --panel: #1b1f2a; --panel2: #252a38;
    --fg: #e6e9f2; --muted: #8b93a7; --accent: #4a90e2;
    --ok: #4CC38A; --warn: #e2b04a; --alert: #e26b6b;
  }
  @media (prefers-color-scheme: light) {
    :root { --bg:#f5f6f8; --panel:#ffffff; --panel2:#eef1f5;
            --fg:#1a1d26; --muted:#5b6476; }
  }
  * { box-sizing: border-box; }
  body { background: var(--bg); color: var(--fg); margin: 0;
         font: 14px/1.4 ui-sans-serif, system-ui, -apple-system, Segoe UI,
               Roboto, Inter, sans-serif; }
  header { padding: 14px 20px; display: flex; align-items: center;
           justify-content: space-between; border-bottom: 1px solid var(--panel2); }
  header h1 { margin: 0; font-size: 16px; font-weight: 600; }
  header .status { color: var(--muted); font-size: 12px; font-variant-numeric: tabular-nums; }
  main { padding: 16px; display: grid; gap: 12px;
         grid-template-columns: repeat(auto-fill, minmax(360px, 1fr)); }
  .card { background: var(--panel); border: 1px solid var(--panel2);
          border-radius: 10px; padding: 14px; transition: border-color 300ms ease; }
  .card.alert { border-color: var(--alert); }
  .card h2 { margin: 0 0 2px; font-size: 14px; font-weight: 600; }
  .card .sub { color: var(--muted); font-size: 12px; margin-bottom: 10px;
               font-variant-numeric: tabular-nums; }
  .row { display: grid; grid-template-columns: 56px 1fr 72px; gap: 8px;
         align-items: center; margin: 4px 0; }
  .row .label { color: var(--muted); font-size: 12px; }
  .row .value { font-variant-numeric: tabular-nums; font-size: 12px;
                text-align: right; }
  .bar { height: 8px; background: var(--panel2); border-radius: 4px; overflow: hidden; }
  /* 280ms matches the 300ms poll interval — the fill arrives just
     before the next sample, so motion is continuous instead of
     stepping every tick. */
  .bar > span { display: block; height: 100%; background: var(--accent); width: 0;
                transition: width 280ms linear, background-color 300ms ease; }
  .bar.temp > span { background: var(--ok); }
  .bar.temp.hot > span { background: var(--alert); }
  .bar.fan > span { background: var(--warn); }
  .bar.mem > span { background: var(--accent); }
  .procs { margin-top: 10px; padding-top: 10px; border-top: 1px solid var(--panel2);
           max-height: 160px; overflow-y: auto; }
  .procs h3 { margin: 0 0 6px; font-size: 11px; color: var(--muted);
              font-weight: 500; letter-spacing: 0.02em; text-transform: uppercase; }
  .proc { display: grid; grid-template-columns: 60px 1fr 90px; gap: 8px;
          font-size: 11px; font-variant-numeric: tabular-nums;
          padding: 2px 0; color: var(--muted); }
  .proc .pn { color: var(--fg); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .empty { color: var(--muted); text-align: center; padding: 40px; font-size: 13px; }
  footer { text-align: center; color: var(--muted); font-size: 11px;
           padding: 10px 20px 20px; }
  /* Pulse the status dot while a request is in flight so you can tell
     the client is live even when every GPU is idle and bars don't move. */
  .dot { display: inline-block; width: 6px; height: 6px; border-radius: 50%;
         background: var(--ok); margin-right: 6px; vertical-align: middle;
         transition: background 180ms ease; }
  .dot.stale { background: var(--warn); }
  .dot.offline { background: var(--alert); }
</style>
</head><body>
<header>
  <h1>gpuwatch</h1>
  <span class="status"><span class="dot" id="dot"></span><span id="status">connecting…</span></span>
</header>
<main id="main"><div class="empty">Loading…</div></main>
<footer>Read-only dashboard — the Qt window owns thresholds, colors, and tray.</footer>
<script>
"use strict";
const main = document.getElementById("main");
const statusEl = document.getElementById("status");
const dotEl = document.getElementById("dot");

function num(v) {
  if (v === null || v === undefined) return NaN;
  if (typeof v === "number") return v;
  const m = String(v).match(/-?\d+(?:\.\d+)?/);
  return m ? parseFloat(m[0]) : NaN;
}
function pick(...vs) {
  for (const v of vs) { const n = num(v); if (isFinite(n) && n !== 0) return n; }
  for (const v of vs) { const n = num(v); if (isFinite(n)) return n; }
  return 0;
}
function fmtPct(v) {
  return (v === null || v === undefined || !isFinite(v)) ? "" : Math.round(v) + " %";
}
function escapeHtml(s) {
  return String(s ?? "").replace(/[&<>"']/g, c =>
    ({"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;","'":"&#39;"})[c]);
}

// Build one card's DOM skeleton once; return a `handle` with refs to
// the elements that will change later, so updates touch only text and
// bar widths.
function buildCard(g) {
  const article = document.createElement("article");
  article.className = "card";
  article.dataset.uuid = g.uuid || (g.host + ":" + g.index);
  article.innerHTML = `
    <h2></h2>
    <div class="sub"></div>
    ${buildRow("GPU", "gpu")}
    ${buildRow("Mem", "mem")}
    ${buildRow("Temp", "temp")}
    ${buildRow("Fan", "fan")}
    ${buildRow("Power", "gpu")}
    <div class="procs" style="display:none"><h3></h3><div class="plist"></div></div>
  `;
  const rows = article.querySelectorAll(".row");
  return {
    node: article,
    title: article.querySelector("h2"),
    sub:   article.querySelector(".sub"),
    util:  rowRefs(rows[0]),
    mem:   rowRefs(rows[1]),
    temp:  rowRefs(rows[2]),
    fan:   rowRefs(rows[3]),
    power: rowRefs(rows[4]),
    procsWrap: article.querySelector(".procs"),
    procsHead: article.querySelector(".procs h3"),
    procsList: article.querySelector(".plist"),
  };
}
function buildRow(label, cls) {
  return `<div class="row"><div class="label">${label}</div>` +
         `<div class="bar ${cls}"><span></span></div>` +
         `<div class="value"></div></div>`;
}
function rowRefs(row) {
  return {
    bar: row.querySelector(".bar"),
    fill: row.querySelector(".bar > span"),
    value: row.querySelector(".value"),
  };
}

// Update an existing row's bar + text in place. Bar fill transitions
// via CSS; text is a one-pass textContent write.
function setRow(ref, pct, text) {
  const w = Math.max(0, Math.min(100, Number(pct) || 0));
  ref.fill.style.width = w + "%";
  ref.value.textContent = text || "";
}

// Card registry keyed by GPU identity so rebuilds happen only when a
// GPU appears, disappears, or changes identity.
const cards = new Map();  // uuid -> handle

function keyFor(g) { return g.uuid || (g.host + ":" + g.index); }

function render(gpus) {
  const seen = new Set();
  // Clear the "Loading…" placeholder on first good fetch.
  if (main.querySelector(".empty")) main.textContent = "";
  for (const g of gpus) {
    const k = keyFor(g);
    seen.add(k);
    let h = cards.get(k);
    if (!h) { h = buildCard(g); cards.set(k, h); main.appendChild(h.node); }

    const util = pick(g.utilGpuPct, g.utilGpu);
    // VRAM fill level, not memory-controller utilization. utilMemPct is
    // "% time memory bus was active" and bounces with traffic — it
    // looked like a data-transfer meter, not "how full is VRAM". Parse
    // the "<N> MiB" strings from memoryUsed/memoryTotal and show the
    // allocation ratio; fall back to utilMemPct only if those are
    // absent (very old nvidia-smi or a vendor path that doesn't fill
    // them in).
    const memUsedMiB  = num(g.memoryUsed);
    const memTotalMiB = num(g.memoryTotal);
    const mem = (memTotalMiB > 0 && isFinite(memUsedMiB))
      ? (memUsedMiB * 100 / memTotalMiB)
      : pick(g.utilMemPct, g.utilMemory);
    const temp = pick(g.tempC, g.temperature);
    const fan  = pick(g.fanPct, g.fan);
    const pw   = pick(g.powerW, g.power);
    const tempPct = Math.min(100, Math.max(0, temp * 100 / 95));
    const powerPct = Math.min(100, Math.max(0, pw * 100 / 350));

    h.title.textContent = g.name || "GPU";
    h.sub.textContent = `${g.host || "local"} #${g.index} · ${g.vendor || ""} · ${g.pci || ""}`;
    h.node.classList.toggle("alert", !!g.tempAlert);
    h.temp.bar.classList.toggle("hot", !!g.tempAlert);

    setRow(h.util,  util,     g.utilGpu || fmtPct(util));
    const memText = g.memoryUsed
      ? (g.memoryUsed + (g.memoryTotal ? " / " + g.memoryTotal : ""))
      : fmtPct(mem);
    setRow(h.mem,   mem,      memText);
    setRow(h.temp,  tempPct,  g.temperature ? g.temperature + " °C" : (temp ? temp.toFixed(1) + " °C" : ""));
    setRow(h.fan,   fan,      g.fan || (fan ? Math.round(fan) + " %" : ""));
    setRow(h.power, powerPct, g.power || (pw ? pw.toFixed(1) + " W" : ""));

    // Processes: diff by pid to preserve row identity. A row that
    // stays costs one textContent write; a new one is appended; a
    // vanished one is removed. Cheap and avoids churn.
    const procs = g.processes || [];
    const existing = new Map();
    for (const el of h.procsList.children) existing.set(el.dataset.pid, el);
    h.procsWrap.style.display = procs.length ? "" : "none";
    h.procsHead.textContent = procs.length
      ? `${procs.length} process${procs.length === 1 ? "" : "es"}` : "";
    const keep = new Set();
    for (const p of procs) {
      keep.add(p.pid);
      let el = existing.get(p.pid);
      if (!el) {
        el = document.createElement("div");
        el.className = "proc";
        el.dataset.pid = p.pid;
        el.innerHTML = `<span class="pid"></span><span class="pn"></span><span class="mem"></span>`;
        h.procsList.appendChild(el);
      }
      el.querySelector(".pid").textContent = p.pid;
      el.querySelector(".pn").textContent = p.name;
      el.querySelector(".mem").textContent = p.memoryUsed;
    }
    for (const [pid, el] of existing) if (!keep.has(pid)) el.remove();
  }
  // Remove cards for GPUs no longer present.
  for (const [k, h] of cards) if (!seen.has(k)) { h.node.remove(); cards.delete(k); }
}

let lastOkTs = 0;
async function tick() {
  dotEl.classList.remove("offline");
  try {
    const r = await fetch("/data", { cache: "no-store" });
    if (!r.ok) throw new Error("HTTP " + r.status);
    const j = await r.json();
    render(j.gpus || []);
    lastOkTs = Date.now();
    dotEl.classList.remove("stale");
    const now = new Date();
    statusEl.textContent = (j.gpus ? j.gpus.length : 0) + " GPU"
      + ((j.gpus && j.gpus.length === 1) ? "" : "s")
      + " · " + now.toLocaleTimeString();
  } catch (e) {
    dotEl.classList.add("offline");
    statusEl.textContent = "offline — " + e.message;
  }
}

// Mark the dot stale if no good fetch for ~800 ms. Visible warning
// that the stream has stopped even if the last values are still on
// screen.
setInterval(() => {
  if (Date.now() - lastOkTs > 800 && !dotEl.classList.contains("offline"))
    dotEl.classList.add("stale");
}, 250);

tick();
// 300 ms — faster than the backend's 1 Hz data cadence, so each new
// sample reaches the browser within ~300 ms of being produced. Cards
// and rows update in-place so CSS transitions actually run between
// ticks, giving the bars a continuous feel.
setInterval(tick, 300);
</script>
</body></html>
)HTML";
    return QByteArray(kPage);
}
