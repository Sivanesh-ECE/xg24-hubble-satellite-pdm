import base64
import json
import os
import random
import struct
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from datetime import datetime, timedelta, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

API_BASE = "https://api.hubble.com"
IST = timezone(timedelta(hours=5, minutes=30))
ALERT_9B_STRUCT = struct.Struct("<BBBBHhB")
FAULT_LABELS = {
    0: "NORMAL",
    1: "AE_ANOMALY",
    2: "IDLE_FAN_OFF",
    3: "THERMAL_ALERT",
}

ORG_ID = os.environ.get("HUBBLE_ORG_ID", "").strip("<> ")
API_KEY = os.environ.get("HUBBLE_API_KEY", "").strip("<> ")
DEVICE_ID = os.environ.get("HUBBLE_DEVICE_ID", "").strip("<> ")
PORT = int(os.environ.get("DASHBOARD_PORT", "8050"))

STATE_LOCK = threading.Lock()
STATE = {
    "org_id": ORG_ID,
    "device_id": DEVICE_ID,
    "api_status": "INITIALIZING",
    "api_error": None,
    "last_poll_ist": None,
    "packets": [],          # newest first
    "seen_keys": set(),
    "passes": [],
    "sim_seq": 100,
}


def api_get(path: str, params: dict | None = None) -> dict:
    query = f"?{urllib.parse.urlencode(params)}" if params else ""
    url = f"{API_BASE}{path}{query}"
    req = urllib.request.Request(
        url,
        headers={
            "Authorization": f"Bearer {API_KEY}",
            "Accept": "application/json",
        },
    )
    with urllib.request.urlopen(req, timeout=15) as resp:
        return json.loads(resp.read().decode("utf-8"))


def extract_payload_bytes(pkt: dict) -> bytes | None:
    merged = {**pkt, **pkt["device"]} if isinstance(pkt.get("device"), dict) else pkt
    for key in ("payload_hex", "hex", "data_hex", "raw_hex"):
        val = merged.get(key)
        if isinstance(val, str):
            clean = val.strip().removeprefix("0x")
            if len(clean) >= 18:
                try:
                    return bytes.fromhex(clean[:18])
                except ValueError:
                    pass
    for key in ("payload", "data", "raw_payload"):
        val = merged.get(key)
        if isinstance(val, list) and len(val) >= 9:
            return bytes(val[:9])
        if isinstance(val, str):
            s = val.strip().removeprefix("0x")
            try:
                raw = bytes.fromhex(s)
                if len(raw) >= 9:
                    return raw[:9]
            except ValueError:
                pass
            try:
                raw = base64.b64decode(s, validate=True)
                if len(raw) >= 9:
                    return raw[:9]
            except Exception:
                pass
    return None


def parse_timestamp_ist(pkt: dict) -> tuple[float, str]:
    merged = {**pkt, **pkt["device"]} if isinstance(pkt.get("device"), dict) else pkt
    for key in ("timestamp", "received_at", "created_at", "time"):
        val = merged.get(key)
        if isinstance(val, (int, float)) and val > 0:
            ts = val / 1000.0 if val > 1e12 else float(val)
            dt = datetime.fromtimestamp(ts, tz=IST)
            return ts, dt.strftime("%Y-%m-%d %H:%M:%S IST")
        if isinstance(val, str) and val.strip():
            try:
                dt = datetime.fromisoformat(val.replace("Z", "+00:00")).astimezone(IST)
                return dt.timestamp(), dt.strftime("%Y-%m-%d %H:%M:%S IST")
            except ValueError:
                pass
    now = datetime.now(IST)
    return now.timestamp(), now.strftime("%Y-%m-%d %H:%M:%S IST")


def decode_9b(raw9: bytes, ts: float, ts_ist: str, source: str = "LIVE", rssi=None) -> dict:
    status, fault_cls, score, persist, vib_mg, temp_x100, seq_num = ALERT_9B_STRUCT.unpack(raw9)
    return {
        "ts": ts,
        "ts_ist": ts_ist,
        "seq_num": seq_num,
        "status_code": status,
        "status": "NEEDS_ATTENTION" if status else "OK",
        "fault_class": fault_cls,
        "fault_label": FAULT_LABELS.get(fault_cls, f"CLASS_{fault_cls}"),
        "score_pct": score,
        "persist_count": persist,
        "vib_mg": vib_mg,
        "temp_c": round(temp_x100 / 100.0, 2),
        "hex9": raw9.hex().upper(),
        "source": source,
        "rssi": rssi,
    }


def poll_once(include_passes: bool = True) -> None:
    if not (ORG_ID and API_KEY and DEVICE_ID):
        with STATE_LOCK:
            STATE["api_status"] = "CONFIG_ERROR"
            STATE["api_error"] = "Missing HUBBLE_ORG_ID, HUBBLE_API_KEY, or HUBBLE_DEVICE_ID env vars."
        return

    try:
        resp = api_get(f"/v1/org/{ORG_ID}/packets", {"device.id": DEVICE_ID, "limit": "50"})
        raw_pkts = resp.get("packets") or resp.get("data") or resp.get("items") or []

        new_records = []
        for pkt in raw_pkts:
            raw9 = extract_payload_bytes(pkt)
            if not raw9:
                continue
            ts, ts_ist = parse_timestamp_ist(pkt)
            merged = {**pkt, **pkt["device"]} if isinstance(pkt.get("device"), dict) else pkt
            rssi = merged.get("rssi")
            dedup_key = f"{pkt.get('id', '')}|{int(ts)}|{raw9.hex()}"
            new_records.append((dedup_key, decode_9b(raw9, ts, ts_ist, "LIVE", rssi)))

        passes_list = None
        if include_passes:
            p_resp = api_get(
                f"/v1/org/{ORG_ID}/satellite/passes",
                {
                    "latitude": "13.0827",
                    "longitude": "80.2707",
                    "days_ahead": "2",
                    "days_in_the_past": "1",
                    "min_altitude_angle": "20",
                },
            )
            passes_list = []
            for p in p_resp.get("passes", []):
                rise = p.get("rise_timestamp", 0)
                peak = p.get("culmination_timestamp", 0)
                sett = p.get("set_timestamp", 0)
                passes_list.append({
                    "rise_ts": rise,
                    "peak_ts": peak,
                    "set_ts": sett,
                    "rise_ist": datetime.fromtimestamp(rise, tz=IST).strftime("%b %d, %H:%M:%S"),
                    "peak_ist": datetime.fromtimestamp(peak, tz=IST).strftime("%H:%M:%S"),
                    "set_ist": datetime.fromtimestamp(sett, tz=IST).strftime("%H:%M:%S"),
                    "duration_s": max(0, int(sett - rise)),
                    "downlinked": bool(p.get("downlink_completed", False)),
                })

        with STATE_LOCK:
            STATE["api_status"] = "CONNECTED"
            STATE["api_error"] = None
            STATE["last_poll_ist"] = datetime.now(IST).strftime("%H:%M:%S IST")
            for k, rec in new_records:
                if k not in STATE["seen_keys"]:
                    STATE["seen_keys"].add(k)
                    STATE["packets"].append(rec)
            STATE["packets"].sort(key=lambda r: r["ts"], reverse=True)
            STATE["packets"] = STATE["packets"][:200]
            if passes_list is not None:
                STATE["passes"] = passes_list

    except urllib.error.HTTPError as e:
        body = e.read().decode("utf-8", errors="replace")
        with STATE_LOCK:
            STATE["api_status"] = f"HTTP {e.code}"
            STATE["api_error"] = body[:200]
            STATE["last_poll_ist"] = datetime.now(IST).strftime("%H:%M:%S IST")
    except Exception as e:
        with STATE_LOCK:
            STATE["api_status"] = "ERROR"
            STATE["api_error"] = str(e)
            STATE["last_poll_ist"] = datetime.now(IST).strftime("%H:%M:%S IST")


def poller_loop() -> None:
    tick = 0
    while True:
        poll_once(include_passes=(tick % 4 == 0))
        tick += 1
        time.sleep(15)


def inject_simulated_packet(mode: str) -> dict:
    with STATE_LOCK:
        seq = STATE["sim_seq"] & 0xFF
        STATE["sim_seq"] += 1

    if mode == "anomaly":
        status, fcls = 1, 1
        score = random.randint(78, 96)
        persist = 6
        vib = random.randint(245, 390)
        temp_x100 = random.randint(3180, 3360)
    elif mode == "thermal":
        status, fcls = 1, 3
        score = 100
        persist = 6
        vib = random.randint(15, 45)
        temp_x100 = random.randint(4510, 4720)
    else:
        status, fcls = 0, 2
        score = 0
        persist = 0
        vib = random.randint(7, 12)
        temp_x100 = random.randint(3020, 3075)

    raw9 = ALERT_9B_STRUCT.pack(status, fcls, score, persist, vib, temp_x100, seq)
    now = datetime.now(IST)
    rec = decode_9b(raw9, now.timestamp(), now.strftime("%Y-%m-%d %H:%M:%S IST"), source="SIM", rssi=-118)
    with STATE_LOCK:
        STATE["packets"].insert(0, rec)
        STATE["packets"] = STATE["packets"][:200]
    return rec


HTML_PAGE = r"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8" />
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<title>Hubble Satellite PDM — Mission Control</title>
<script src="https://cdn.jsdelivr.net/npm/chart.js@4.4.3/dist/chart.umd.min.js"></script>
<style>
  :root {
    --bg: #0b0f19;
    --panel: #111827;
    --panel-2: #161f33;
    --border: #1f2a44;
    --text: #e5e7eb;
    --muted: #94a3b8;
    --ok: #10b981;
    --warn: #f59e0b;
    --crit: #ef4444;
    --accent: #38bdf8;
    --purple: #a78bfa;
  }
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body {
    font-family: 'Segoe UI', system-ui, -apple-system, sans-serif;
    background: var(--bg);
    color: var(--text);
    padding: 20px 24px 36px;
    line-height: 1.45;
  }
  .header {
    display: flex; flex-wrap: wrap; justify-content: space-between; align-items: center;
    gap: 14px; padding-bottom: 18px; border-bottom: 1px solid var(--border); margin-bottom: 20px;
  }
  .title-wrap h1 { font-size: 1.35rem; font-weight: 700; letter-spacing: 0.2px; display: flex; align-items: center; gap: 10px; }
  .title-wrap .sub { font-size: 0.82rem; color: var(--muted); margin-top: 4px; font-family: ui-monospace, Consolas, monospace; }
  .controls { display: flex; flex-wrap: wrap; align-items: center; gap: 8px; }
  .pill {
    display: inline-flex; align-items: center; gap: 7px; padding: 6px 12px; border-radius: 999px;
    font-size: 0.78rem; font-weight: 600; background: var(--panel-2); border: 1px solid var(--border);
  }
  .dot { width: 8px; height: 8px; border-radius: 50%; background: var(--muted); }
  .dot.ok { background: var(--ok); box-shadow: 0 0 8px var(--ok); }
  .dot.crit { background: var(--crit); box-shadow: 0 0 8px var(--crit); }
  .dot.warn { background: var(--warn); box-shadow: 0 0 8px var(--warn); }
  button {
    background: var(--panel-2); color: var(--text); border: 1px solid var(--border);
    padding: 7px 12px; border-radius: 8px; font-size: 0.78rem; font-weight: 600; cursor: pointer;
    transition: background 0.15s, border-color 0.15s;
  }
  button:hover { background: #1e293b; border-color: var(--accent); }
  button.primary { background: #0284c7; border-color: #0284c7; }
  button.primary:hover { background: #0369a1; }
  button.danger { border-color: #7f1d1d; color: #fca5a5; }
  button.danger:hover { background: #450a0a; border-color: var(--crit); }

  .kpi-grid {
    display: grid; grid-template-columns: repeat(auto-fit, minmax(210px, 1fr));
    gap: 14px; margin-bottom: 18px;
  }
  .card {
    background: var(--panel); border: 1px solid var(--border); border-radius: 12px; padding: 16px 18px;
  }
  .card .label { font-size: 0.74rem; text-transform: uppercase; letter-spacing: 0.8px; color: var(--muted); font-weight: 600; }
  .card .value { font-size: 1.65rem; font-weight: 700; margin-top: 8px; display: flex; align-items: baseline; gap: 6px; }
  .card .meta { font-size: 0.78rem; color: var(--muted); margin-top: 6px; font-family: ui-monospace, Consolas, monospace; }
  .bar-bg { height: 6px; background: #1e293b; border-radius: 4px; margin-top: 10px; overflow: hidden; }
  .bar-fill { height: 100%; width: 0%; background: var(--ok); transition: width 0.35s ease; }

  .badge {
    display: inline-block; padding: 2px 8px; border-radius: 6px; font-size: 0.72rem; font-weight: 700;
    letter-spacing: 0.4px; font-family: ui-monospace, Consolas, monospace;
  }
  .b-ok { background: rgba(16,185,129,0.16); color: #34d399; border: 1px solid rgba(16,185,129,0.35); }
  .b-crit { background: rgba(239,68,68,0.16); color: #f87171; border: 1px solid rgba(239,68,68,0.4); }
  .b-warn { background: rgba(245,158,11,0.16); color: #fbbf24; border: 1px solid rgba(245,158,11,0.35); }
  .b-info { background: rgba(56,189,248,0.16); color: #38bdf8; border: 1px solid rgba(56,189,248,0.35); }
  .b-sim { background: rgba(167,139,250,0.16); color: #c4b5fd; border: 1px solid rgba(167,139,250,0.35); }
  .b-muted { background: rgba(148,163,184,0.12); color: var(--muted); border: 1px solid var(--border); }

  .charts-grid { display: grid; grid-template-columns: 1fr 1fr; gap: 14px; margin-bottom: 18px; }
  .chart-box { height: 240px; margin-top: 10px; position: relative; }

  .bottom-grid { display: grid; grid-template-columns: 1.65fr 1fr; gap: 14px; }
  .panel-head { display: flex; justify-content: space-between; align-items: center; margin-bottom: 12px; }
  .panel-head h2 { font-size: 0.95rem; font-weight: 700; }
  .table-wrap { overflow-x: auto; max-height: 360px; overflow-y: auto; }
  table { width: 100%; border-collapse: collapse; font-size: 0.8rem; }
  th {
    text-align: left; padding: 9px 10px; color: var(--muted); font-size: 0.72rem;
    text-transform: uppercase; letter-spacing: 0.6px; border-bottom: 1px solid var(--border);
    position: sticky; top: 0; background: var(--panel);
  }
  td { padding: 9px 10px; border-bottom: 1px solid #182235; font-family: ui-monospace, Consolas, monospace; white-space: nowrap; }
  tr:hover td { background: rgba(56,189,248,0.05); }
  .empty { text-align: center; padding: 36px 16px; color: var(--muted); font-family: 'Segoe UI', sans-serif; }
  .err-banner {
    display: none; background: rgba(239,68,68,0.14); border: 1px solid rgba(239,68,68,0.4);
    color: #fca5a5; padding: 10px 14px; border-radius: 8px; margin-bottom: 14px; font-size: 0.82rem;
  }

  @media (max-width: 1024px) {
    .charts-grid, .bottom-grid { grid-template-columns: 1fr; }
  }
</style>
</head>
<body>
  <div class="header">
    <div class="title-wrap">
      <h1>🛰️ Hubble Satellite PDM — Telemetry Control</h1>
      <div class="sub" id="idsLine">ORG: — | DEVICE: — | LINK: xG24 DK → BRD4187C → LEO SAT</div>
    </div>
    <div class="controls">
      <div class="pill"><span class="dot" id="apiDot"></span><span id="apiStatus">Connecting...</span></div>
      <div class="pill" id="lastPoll">Last poll: —</div>
      <button class="primary" onclick="refreshNow()">Poll Cloud Now</button>
      <button onclick="simPacket('ok')">+ Sim OK</button>
      <button class="danger" onclick="simPacket('anomaly')">+ Sim Anomaly</button>
      <button onclick="clearSim()">Clear Sim</button>
    </div>
  </div>

  <div class="err-banner" id="errBanner"></div>

  <div class="kpi-grid">
    <div class="card">
      <div class="label">Machine Health</div>
      <div class="value" id="kpiHealth"><span class="badge b-muted">AWAITING UPLINK</span></div>
      <div class="meta" id="kpiFault">Class: — | Seq: —</div>
    </div>
    <div class="card">
      <div class="label">Anomaly Score (MVP AE)</div>
      <div class="value"><span id="kpiScore">—</span><span style="font-size:0.9rem;color:var(--muted)">%</span></div>
      <div class="bar-bg"><div class="bar-fill" id="scoreBar"></div></div>
      <div class="meta" id="kpiPersist">Persistence: 0 / 6 windows</div>
    </div>
    <div class="card">
      <div class="label">AC Vibration (IMU)</div>
      <div class="value"><span id="kpiVib">—</span><span style="font-size:0.9rem;color:var(--muted)">mg</span></div>
      <div class="meta" id="kpiVibMeta">3-axis gravity-removed RMS</div>
    </div>
    <div class="card">
      <div class="label">Temperature (Si7021)</div>
      <div class="value"><span id="kpiTemp">—</span><span style="font-size:0.9rem;color:var(--muted)">°C</span></div>
      <div class="meta">Thermal fault ceiling: 45.00°C</div>
    </div>
    <div class="card">
      <div class="label">Next LEO Pass (Chennai)</div>
      <div class="value" id="kpiPassCountdown" style="font-family:ui-monospace,Consolas,monospace;color:var(--accent)">—</div>
      <div class="meta" id="kpiPassWindow">Fetching ephemeris...</div>
    </div>
  </div>

  <div class="charts-grid">
    <div class="card">
      <div class="panel-head">
        <h2>Vibration (mg) &amp; Anomaly Score (%)</h2>
        <span class="badge b-info" id="pktCountBadge">0 packets</span>
      </div>
      <div class="chart-box"><canvas id="vibChart"></canvas></div>
    </div>
    <div class="card">
      <div class="panel-head">
        <h2>Temperature Trend (°C)</h2>
        <span class="badge b-muted">9-Byte Binary Decode</span>
      </div>
      <div class="chart-box"><canvas id="tempChart"></canvas></div>
    </div>
  </div>

  <div class="bottom-grid">
    <div class="card">
      <div class="panel-head">
        <h2>Decoded 9-Byte Telemetry Packets</h2>
        <span style="font-size:0.76rem;color:var(--muted)">Struct: &lt;BBBBHhB (pdm_alert_9b_t)</span>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Time (IST)</th><th>Src</th><th>Seq</th><th>Status</th><th>Fault Class</th>
              <th>Score</th><th>Persist</th><th>Vib</th><th>Temp</th><th>9-Byte HEX</th>
            </tr>
          </thead>
          <tbody id="pktBody">
            <tr><td colspan="10" class="empty">Waiting for satellite downlink from Hubble Cloud... Use "+ Sim OK" or "+ Sim Anomaly" to test the dashboard now.</td></tr>
          </tbody>
        </table>
      </div>
    </div>

    <div class="card">
      <div class="panel-head">
        <h2>Chennai Satellite Passes (≥20° Elev)</h2>
        <span style="font-size:0.76rem;color:var(--muted)">13.08°N, 80.27°E</span>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr><th>Rise (IST)</th><th>Peak</th><th>Dur</th><th>Downlink</th></tr>
          </thead>
          <tbody id="passBody">
            <tr><td colspan="4" class="empty">Loading pass schedule...</td></tr>
          </tbody>
        </table>
      </div>
    </div>
  </div>

<script>
let vibChart = null, tempChart = null;
let latestPasses = [];

function initCharts() {
  if (typeof Chart === 'undefined') return;
  const gridColor = '#1f2a44';
  const tickColor = '#94a3b8';

  vibChart = new Chart(document.getElementById('vibChart'), {
    type: 'line',
    data: {
      labels: [],
      datasets: [
        { label: 'Vibration (mg)', data: [], borderColor: '#38bdf8', backgroundColor: 'rgba(56,189,248,0.12)', tension: 0.3, fill: true, yAxisID: 'y' },
        { label: 'Anomaly Score (%)', data: [], borderColor: '#f59e0b', backgroundColor: 'rgba(245,158,11,0.08)', tension: 0.3, yAxisID: 'y1' }
      ]
    },
    options: {
      responsive: true, maintainAspectRatio: false, animation: false,
      plugins: { legend: { labels: { color: tickColor, font: { size: 11 } } } },
      scales: {
        x: { ticks: { color: tickColor, maxTicksLimit: 7 }, grid: { color: gridColor } },
        y: { position: 'left', ticks: { color: '#38bdf8' }, grid: { color: gridColor }, beginAtZero: true },
        y1: { position: 'right', min: 0, max: 100, ticks: { color: '#f59e0b' }, grid: { drawOnChartArea: false } }
      }
    }
  });

  tempChart = new Chart(document.getElementById('tempChart'), {
    type: 'line',
    data: {
      labels: [],
      datasets: [
        { label: 'Temperature (°C)', data: [], borderColor: '#10b981', backgroundColor: 'rgba(16,185,129,0.12)', tension: 0.3, fill: true }
      ]
    },
    options: {
      responsive: true, maintainAspectRatio: false, animation: false,
      plugins: { legend: { labels: { color: tickColor, font: { size: 11 } } } },
      scales: {
        x: { ticks: { color: tickColor, maxTicksLimit: 7 }, grid: { color: gridColor } },
        y: { ticks: { color: '#10b981' }, grid: { color: gridColor }, suggestedMin: 25, suggestedMax: 48 }
      }
    }
  });
}

function updatePassCountdown() {
  const nowS = Math.floor(Date.now() / 1000);
  const elCd = document.getElementById('kpiPassCountdown');
  const elWin = document.getElementById('kpiPassWindow');
  if (!latestPasses.length) return;

  const active = latestPasses.find(p => nowS >= p.rise_ts && nowS <= p.set_ts);
  if (active) {
    const rem = active.set_ts - nowS;
    const m = String(Math.floor(rem / 60)).padStart(2, '0');
    const s = String(rem % 60).padStart(2, '0');
    elCd.textContent = `LIVE ${m}:${s}`;
    elCd.style.color = '#10b981';
    elWin.textContent = `PASS ACTIVE | Set ${active.set_ist} IST`;
    return;
  }

  const next = latestPasses.find(p => p.rise_ts > nowS);
  if (next) {
    const diff = next.rise_ts - nowS;
    const h = Math.floor(diff / 3600);
    const m = String(Math.floor((diff % 3600) / 60)).padStart(2, '0');
    const s = String(diff % 60).padStart(2, '0');
    elCd.textContent = h > 0 ? `T-${h}h ${m}m ${s}s` : `T-${m}:${s}`;
    elCd.style.color = '#38bdf8';
    elWin.textContent = `${next.rise_ist} → ${next.set_ist} IST`;
  } else {
    elCd.textContent = '—';
    elWin.textContent = 'No upcoming passes in window';
  }
}

function renderState(data) {
  document.getElementById('idsLine').textContent =
    `ORG: ${data.org_id || '—'} | DEVICE: ${data.device_id || '—'} | LINK: xG24 DK → BRD4187C → LEO SAT`;

  const dot = document.getElementById('apiDot');
  document.getElementById('apiStatus').textContent = `Hubble Cloud: ${data.api_status}`;
  dot.className = 'dot ' + (data.api_status === 'CONNECTED' ? 'ok' : (data.api_status === 'INITIALIZING' ? 'warn' : 'crit'));
  document.getElementById('lastPoll').textContent = `Last poll: ${data.last_poll_ist || '—'}`;

  const errEl = document.getElementById('errBanner');
  if (data.api_error) {
    errEl.style.display = 'block';
    errEl.textContent = `API Notice: ${data.api_error}`;
  } else {
    errEl.style.display = 'none';
  }

  const pkts = data.packets || [];
  document.getElementById('pktCountBadge').textContent = `${pkts.length} packet${pkts.length === 1 ? '' : 's'}`;

  if (pkts.length > 0) {
    const latest = pkts[0];
    const isCrit = latest.status_code !== 0;
    document.getElementById('kpiHealth').innerHTML =
      `<span class="badge ${isCrit ? 'b-crit' : 'b-ok'}" style="font-size:0.95rem;padding:5px 10px;">${latest.status}</span>`;
    document.getElementById('kpiFault').textContent = `Class: ${latest.fault_label} | Seq: #${String(latest.seq_num).padStart(3,'0')} (${latest.source})`;
    document.getElementById('kpiScore').textContent = latest.score_pct;
    const bar = document.getElementById('scoreBar');
    bar.style.width = `${Math.min(100, latest.score_pct)}%`;
    bar.style.background = latest.score_pct >= 70 ? '#ef4444' : (latest.score_pct >= 35 ? '#f59e0b' : '#10b981');
    document.getElementById('kpiPersist').textContent = `Persistence: ${latest.persist_count} / 6 windows`;
    document.getElementById('kpiVib').textContent = latest.vib_mg;
    document.getElementById('kpiTemp').textContent = latest.temp_c.toFixed(2);
  } else {
    document.getElementById('kpiHealth').innerHTML = '<span class="badge b-muted">AWAITING UPLINK</span>';
    document.getElementById('kpiFault').textContent = 'Class: — | Seq: —';
    document.getElementById('kpiScore').textContent = '—';
    document.getElementById('scoreBar').style.width = '0%';
    document.getElementById('kpiVib').textContent = '—';
    document.getElementById('kpiTemp').textContent = '—';
  }

  const tbody = document.getElementById('pktBody');
  if (!pkts.length) {
    tbody.innerHTML = '<tr><td colspan="10" class="empty">Waiting for satellite downlink from Hubble Cloud... Use "+ Sim OK" or "+ Sim Anomaly" to preview the dashboard now.</td></tr>';
  } else {
    tbody.innerHTML = pkts.map(p => `
      <tr>
        <td>${p.ts_ist.replace(' IST','')}</td>
        <td><span class="badge ${p.source === 'LIVE' ? 'b-info' : 'b-sim'}">${p.source}</span></td>
        <td>#${String(p.seq_num).padStart(3,'0')}</td>
        <td><span class="badge ${p.status_code ? 'b-crit' : 'b-ok'}">${p.status}</span></td>
        <td>${p.fault_label}</td>
        <td>${p.score_pct}%</td>
        <td>${p.persist_count}/6</td>
        <td>${p.vib_mg} mg</td>
        <td>${p.temp_c.toFixed(2)} °C</td>
        <td style="color:var(--muted)">${p.hex9}</td>
      </tr>`).join('');
  }

  if (vibChart && tempChart) {
    const chrono = [...pkts].slice(0, 30).reverse();
    const labels = chrono.map(p => p.ts_ist.split(' ')[1] || '');
    vibChart.data.labels = labels;
    vibChart.data.datasets[0].data = chrono.map(p => p.vib_mg);
    vibChart.data.datasets[1].data = chrono.map(p => p.score_pct);
    vibChart.update();

    tempChart.data.labels = labels;
    tempChart.data.datasets[0].data = chrono.map(p => p.temp_c);
    tempChart.update();
  }

  latestPasses = data.passes || [];
  const nowS = Math.floor(Date.now() / 1000);
  const passBody = document.getElementById('passBody');
  if (latestPasses.length) {
    passBody.innerHTML = latestPasses.map(p => {
      const m = Math.floor(p.duration_s / 60), s = p.duration_s % 60;
      const isLive = nowS >= p.rise_ts && nowS <= p.set_ts;
      let dlBadge = p.downlinked
        ? '<span class="badge b-ok">DOWNLINKED</span>'
        : (isLive ? '<span class="badge b-warn">IN PASS</span>' : '<span class="badge b-muted">PENDING</span>');
      return `<tr>
        <td>${p.rise_ist}</td>
        <td>${p.peak_ist}</td>
        <td>${m}m ${String(s).padStart(2,'0')}s</td>
        <td>${dlBadge}</td>
      </tr>`;
    }).join('');
  }
  updatePassCountdown();
}

async function fetchState() {
  try {
    const res = await fetch('/api/state');
    if (res.ok) renderState(await res.json());
  } catch (e) {}
}
async function refreshNow() {
  await fetch('/api/refresh', { method: 'POST' });
  await fetchState();
}
async function simPacket(mode) {
  await fetch(`/api/simulate?mode=${mode}`, { method: 'POST' });
  await fetchState();
}
async function clearSim() {
  await fetch('/api/clear_sim', { method: 'POST' });
  await fetchState();
}

initCharts();
fetchState();
setInterval(fetchState, 5000);
setInterval(updatePassCountdown, 1000);
</script>
</body>
</html>
"""


class DashboardHandler(BaseHTTPRequestHandler):
    def log_message(self, format, *args):
        return  # keep terminal clean

    def _send_json(self, obj: dict, code: int = 200) -> None:
        raw = json.dumps(obj).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def do_GET(self):
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path == "/":
            raw = HTML_PAGE.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
            return

        if parsed.path == "/api/state":
            with STATE_LOCK:
                snapshot = {
                    "org_id": STATE["org_id"],
                    "device_id": STATE["device_id"],
                    "api_status": STATE["api_status"],
                    "api_error": STATE["api_error"],
                    "last_poll_ist": STATE["last_poll_ist"],
                    "packets": STATE["packets"],
                    "passes": STATE["passes"],
                }
            self._send_json(snapshot)
            return

        self.send_response(404)
        self.end_headers()

    def do_POST(self):
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path == "/api/refresh":
            poll_once(include_passes=True)
            self._send_json({"ok": True})
            return
        if parsed.path == "/api/simulate":
            qs = urllib.parse.parse_qs(parsed.query)
            mode = qs.get("mode", ["ok"])[0]
            rec = inject_simulated_packet(mode)
            self._send_json({"ok": True, "packet": rec})
            return
        if parsed.path == "/api/clear_sim":
            with STATE_LOCK:
                STATE["packets"] = [p for p in STATE["packets"] if p["source"] != "SIM"]
            self._send_json({"ok": True})
            return

        self.send_response(404)
        self.end_headers()


if __name__ == "__main__":
    threading.Thread(target=poller_loop, daemon=True).start()
    server = ThreadingHTTPServer(("127.0.0.1", PORT), DashboardHandler)
    print(f"Hubble PDM Dashboard running at http://localhost:{PORT}")
    print("Press Ctrl+C to stop.")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        server.shutdown()
