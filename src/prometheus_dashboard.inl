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
        // Only lift fields the dashboard actually renders — avoids
        // leaking internal keys that may churn between versions.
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
        // Processes: lift pid/name/memoryUsed.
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
    // Self-contained: no CDN, no external fonts, no frameworks. Dark
    // palette tuned to match the Qt window's default theme reasonably
    // well without trying to follow it live (the Qt side owns theme).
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
          border-radius: 10px; padding: 14px; }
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
  .bar > span { display: block; height: 100%; background: var(--accent);
                transition: width 400ms ease; }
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
</style>
</head><body>
<header>
  <h1>gpuwatch</h1>
  <span class="status" id="status">…</span>
</header>
<main id="main"><div class="empty">Loading…</div></main>
<footer>Read-only dashboard — the Qt window owns thresholds, colors, and tray.</footer>
<script>
"use strict";
const main = document.getElementById("main");
const statusEl = document.getElementById("status");
const fmtPct = v => (v === null || v === undefined || v < 0 || !isFinite(v))
  ? "" : Math.round(v) + " %";
function bar(cls, pct) {
  const w = Math.max(0, Math.min(100, Number(pct) || 0));
  return `<div class="bar ${cls}"><span style="width:${w}%"></span></div>`;
}
function row(label, barCls, pct, text) {
  return `<div class="row"><div class="label">${label}</div>${bar(barCls, pct)}<div class="value">${text ?? fmtPct(pct)}</div></div>`;
}
function card(g) {
  const tempPct = Math.min(100, Math.max(0, (Number(g.tempC) || 0) * 100 / 95));
  const alert = g.tempAlert ? " alert" : "";
  const hot = g.tempAlert ? " hot" : "";
  const procs = (g.processes || []).map(p =>
    `<div class="proc"><span>${p.pid}</span><span class="pn">${escape(p.name)}</span><span>${escape(p.memoryUsed)}</span></div>`
  ).join("");
  const procsBlock = procs
    ? `<div class="procs"><h3>${g.processes.length} process${g.processes.length === 1 ? "" : "es"}</h3>${procs}</div>`
    : "";
  return `<article class="card${alert}">
    <h2>${escape(g.name || "GPU")}</h2>
    <div class="sub">${escape(g.host || "local")} #${g.index} · ${escape(g.vendor || "")} · ${escape(g.pci || "")}</div>
    ${row("GPU", "gpu", g.utilGpuPct, g.utilGpu || fmtPct(g.utilGpuPct))}
    ${row("Mem", "mem", g.utilMemPct, g.memoryUsed ? (g.memoryUsed + " / " + (g.memoryTotal || "")) : fmtPct(g.utilMemPct))}
    ${row("Temp", "temp" + hot, tempPct, g.temperature || (g.tempC ? g.tempC + " °C" : ""))}
    ${row("Fan", "fan", g.fanPct >= 0 ? g.fanPct : 0, g.fan || (g.fanPct >= 0 ? g.fanPct + " %" : ""))}
    ${row("Power", "gpu", g.powerW ? Math.min(100, g.powerW * 100 / 350) : 0, g.power || (g.powerW ? g.powerW + " W" : ""))}
    ${procsBlock}
  </article>`;
}
function escape(s) {
  return String(s ?? "").replace(/[&<>"']/g, c => ({"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;","'":"&#39;"})[c]);
}
async function tick() {
  try {
    const r = await fetch("/data", { cache: "no-store" });
    if (!r.ok) throw new Error("HTTP " + r.status);
    const j = await r.json();
    if (!j.gpus || j.gpus.length === 0) {
      main.innerHTML = '<div class="empty">No GPUs reported yet.</div>';
    } else {
      main.innerHTML = j.gpus.map(card).join("");
    }
    const t = new Date();
    statusEl.textContent = j.gpus.length + " GPU" + (j.gpus.length === 1 ? "" : "s")
      + " · " + t.toLocaleTimeString();
    statusEl.style.color = "";
  } catch (e) {
    statusEl.textContent = "offline — " + e.message;
    statusEl.style.color = "var(--alert)";
  }
}
tick();
setInterval(tick, 1000);
</script>
</body></html>
)HTML";
    return QByteArray(kPage);
}
