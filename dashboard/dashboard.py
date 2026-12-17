#!/usr/bin/env python3
"""Mac-Dashboard fuer ESP32-C6 Zigbee-Koordinator: liest JSON-Zeilen per USB-Seriell,
zeigt Sensordaten im Browser. Nur Python-Standardbibliothek, keine externen Pakete."""
import sys, os, glob, json, time, threading, termios, tty, re, csv, webbrowser, argparse
from collections import deque
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

DATA_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data")
ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
MAX_LOG = 200
HISTORY_DAYS = 7
LOCK = threading.Lock()

def new_state():
    return {"port": None, "connected": False, "channel": None, "pan": None, "boot_time": None,
            "sensors": {}, "addr2ieee": {}, "log": deque(maxlen=MAX_LOG), "history": {}}

STATE = new_state()
NAMES = {}

def get_sensor(state, ieee):
    s = state["sensors"].get(ieee)
    if s is None:
        # Sonoff-IEEEs enden oft auf ffff, daher die letzten 4 Zeichen davor
        s = {"name": NAMES.get(ieee, "Sensor " + ieee.rstrip("f")[-4:]), "temperature": None, "humidity": None,
             "battery_pct": None, "battery_v": None, "lqi": None, "rssi": None,
             "last_value_time": None, "last_seen": None, "addr": None}
        state["sensors"][ieee] = s
    return s

def append_csv(ieee, now, s):
    os.makedirs(DATA_DIR, exist_ok=True)
    path = os.path.join(DATA_DIR, ieee + ".csv")
    is_new = not os.path.exists(path)
    with open(path, "a", newline="") as f:
        w = csv.writer(f, delimiter=";")
        if is_new:
            w.writerow(["time", "temperature_C", "humidity_pct", "battery_pct"])
        row = [s[k] if s[k] is not None else "" for k in ("temperature", "humidity", "battery_pct")]
        w.writerow([datetime.fromtimestamp(now).strftime("%Y-%m-%d %H:%M:%S"), *row])
        f.flush()

def save_names():
    os.makedirs(DATA_DIR, exist_ok=True)
    with open(os.path.join(DATA_DIR, "names.json"), "w") as f:
        json.dump(NAMES, f)

def load_names():
    path = os.path.join(DATA_DIR, "names.json")
    if os.path.exists(path):
        try:
            with open(path) as f:
                NAMES.update(json.load(f))
        except Exception:
            pass

def csv_num(row, key):
    v = row.get(key)
    return float(v) if v else None

def load_history(state):
    if not os.path.isdir(DATA_DIR):
        return
    cutoff = time.time() - HISTORY_DAYS * 86400
    for fn in glob.glob(os.path.join(DATA_DIR, "*.csv")):
        ieee = os.path.splitext(os.path.basename(fn))[0]
        rows = []
        try:
            with open(fn, newline="") as f:
                for row in csv.DictReader(f, delimiter=";"):
                    try:
                        t = datetime.strptime(row["time"], "%Y-%m-%d %H:%M:%S").timestamp()
                    except Exception:
                        continue
                    if t < cutoff:
                        continue
                    temp, hum, bat = csv_num(row, "temperature_C"), csv_num(row, "humidity_pct"), csv_num(row, "battery_pct")
                    rows.append((t, temp, hum))
                    s = get_sensor(state, ieee)
                    for key, val in (("temperature", temp), ("humidity", hum), ("battery_pct", bat)):
                        if val is not None:
                            s[key] = val
                    s["last_value_time"] = s["last_seen"] = t
        except Exception:
            continue
        if rows:
            state["history"][ieee] = rows

def resolve_ieee(state, msg):
    """Loest ieee aus Nachricht oder addr2ieee-Cache auf, pflegt den Cache."""
    ieee, addr = msg.get("ieee") or "", msg.get("addr")
    if not ieee and addr:
        ieee = state["addr2ieee"].get(addr, "")
    if ieee and addr:
        state["addr2ieee"][addr] = ieee
    return ieee, addr

def handle_line(raw, state):
    """Verarbeitet eine rohe Seriellzeile: Log fuellen + ggf. JSON auswerten."""
    line = ANSI_RE.sub("", raw).strip()
    if not line:
        return
    now = time.time()
    with LOCK:
        state["log"].append(line)
    if not line.startswith("{"):
        return
    try:
        msg = json.loads(line)
    except Exception:
        return
    ev = msg.get("ev")
    with LOCK:
        if ev == "boot":
            state["boot_time"] = now
        elif ev == "net":
            state["channel"], state["pan"] = msg.get("ch"), msg.get("pan")
        elif ev == "join":
            ieee, addr = resolve_ieee(state, {"ieee": msg.get("ieee"), "addr": msg.get("addr")})
            if msg.get("ieee"):
                s = get_sensor(state, msg["ieee"])
                s["addr"], s["last_seen"] = addr, now
        elif ev == "attr":
            ieee, addr = resolve_ieee(state, msg)
            if not ieee:
                return
            s = get_sensor(state, ieee)
            s["addr"], s["last_seen"] = addr, now
            cluster, attr, value, changed = msg.get("cluster"), msg.get("attr"), msg.get("value"), False
            if cluster == 1026 and attr == 0 and value != -32768:
                s["temperature"], changed = value / 100, True
            elif cluster == 1029 and attr == 0 and value != 65535:
                s["humidity"], changed = value / 100, True
            elif cluster == 1 and attr == 33 and value != 255:
                s["battery_pct"] = value / 2
            elif cluster == 1 and attr == 32 and value not in (0, 255):
                s["battery_v"] = value / 10
            if changed:
                s["last_value_time"] = now
                state["history"].setdefault(ieee, []).append((now, s["temperature"], s["humidity"]))
                append_csv(ieee, now, s)
        elif ev == "link":
            ieee, addr = resolve_ieee(state, msg)
            if not ieee:
                return
            s = get_sensor(state, ieee)
            s["addr"], s["lqi"], s["rssi"], s["last_seen"] = addr, msg.get("lqi"), msg.get("rssi"), now

# ---------- Seriell ----------

def find_port():
    for pattern in ("/dev/cu.wchusbserial*", "/dev/cu.usbserial*", "/dev/cu.usbmodem*"):
        matches = sorted(glob.glob(pattern))
        if matches:
            return matches[0]
    return None

def open_serial(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    tty.setraw(fd)
    attrs = termios.tcgetattr(fd)
    attrs[4] = attrs[5] = termios.B115200
    attrs[2] |= (termios.CLOCAL | termios.CREAD)
    attrs[2] &= ~termios.PARENB
    attrs[2] &= ~termios.CSTOPB
    attrs[2] &= ~termios.CSIZE
    attrs[2] |= termios.CS8
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return fd

def serial_reader(state, port_arg):
    while True:
        path = port_arg or find_port()
        fd = None
        if path:
            try:
                fd = open_serial(path)
            except OSError:
                fd = None
        if fd is None:
            with LOCK:
                state["connected"] = False
            time.sleep(2)
            continue
        with LOCK:
            state["port"], state["connected"] = path, True
        buf = b""
        try:
            while True:
                chunk = os.read(fd, 4096)
                if not chunk:
                    raise OSError("EOF")
                buf += chunk
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    handle_line(raw.decode("utf-8", errors="replace"), state)
        except OSError:
            try:
                os.close(fd)
            except OSError:
                pass
            with LOCK:
                state["connected"] = False
            time.sleep(2)

# ---------- HTTP ----------

def downsample(rows, limit=600):
    if len(rows) <= limit:
        return rows
    step = len(rows) / limit
    return [rows[int(i * step)] for i in range(limit)]

class Handler(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def _send(self, body, ctype, code=200):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _json(self, obj, code=200):
        self._send(json.dumps(obj).encode("utf-8"), "application/json; charset=utf-8", code)

    def do_GET(self):
        u = urlparse(self.path)
        if u.path == "/":
            self._send(PAGE.encode("utf-8"), "text/html; charset=utf-8")
        elif u.path == "/state":
            with LOCK:
                sensors = [dict(s, ieee=ieee) for ieee, s in STATE["sensors"].items()]
                out = {k: STATE[k] for k in ("port", "connected", "channel", "pan", "boot_time")}
                out["sensors"], out["log"] = sensors, list(STATE["log"])
                self._json(out)
        elif u.path == "/history":
            qs = parse_qs(u.query)
            hours = float(qs.get("hours", ["6"])[0])
            cutoff = time.time() - hours * 3600
            with LOCK:
                out = {}
                for ieee, rows in STATE["history"].items():
                    filtered = [r for r in rows if r[0] >= cutoff]
                    out[ieee] = downsample(filtered)
            self._json(out)
        else:
            self.send_error(404)

    def do_POST(self):
        u = urlparse(self.path)
        if u.path == "/name":
            length = int(self.headers.get("Content-Length", 0))
            try:
                data = json.loads(self.rfile.read(length))
                ieee = data["ieee"]
                name = data["name"].strip()[:40]
            except Exception:
                self.send_error(400)
                return
            with LOCK:
                NAMES[ieee] = name
                save_names()
                if ieee in STATE["sensors"]:
                    STATE["sensors"][ieee]["name"] = name
            self._json({"ok": True})
        else:
            self.send_error(404)

PAGE = """<!doctype html>
<html lang="de"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Zigbee Dashboard</title>
<style>
:root{--bg:#f4f5f7;--card:#fff;--text:#1a1a1a;--sub:#666;--border:#e0e0e0;--accent:#2a7de1;--green:#2ecc71;--red:#e74c3c;}
@media (prefers-color-scheme:dark){:root{--bg:#14161a;--card:#1f2228;--text:#eee;--sub:#999;--border:#333;--accent:#4da3ff;}}
*{box-sizing:border-box} body{margin:0;background:var(--bg);color:var(--text);font-family:-apple-system,Helvetica,Arial,sans-serif}
header{display:flex;align-items:center;gap:10px;padding:14px 18px;flex-wrap:wrap} header .sub{color:var(--sub);font-size:13px}
.dot{width:11px;height:11px;border-radius:50%;background:var(--red)} .dot.on{background:var(--green)}
.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(220px,1fr));gap:12px;padding:0 18px}
.card{background:var(--card);border:1px solid var(--border);border-radius:10px;padding:12px 14px;border-top:4px solid var(--stripe,var(--accent))}
.card.stale{opacity:.45} .card h3{margin:0 0 6px;font-size:15px;cursor:pointer}
.card .big{font-size:28px;font-weight:600} .card .row{display:flex;justify-content:space-between;font-size:13px;color:var(--sub);margin-top:2px}
.summary{padding:10px 18px;color:var(--sub);font-size:13px} .chartwrap{padding:10px 18px}
canvas{width:100%;height:340px;background:var(--card);border:1px solid var(--border);border-radius:10px}
.ranges{display:flex;gap:6px;margin-bottom:8px}
.ranges button{background:var(--card);color:var(--text);border:1px solid var(--border);border-radius:6px;padding:4px 10px;cursor:pointer}
.ranges button.active{background:var(--accent);color:#fff;border-color:var(--accent)}
.legend{display:flex;gap:12px;flex-wrap:wrap;padding:6px 18px;font-size:12px;color:var(--sub)} .legend span{display:inline-flex;align-items:center;gap:4px}
.sw{width:10px;height:10px;border-radius:2px;display:inline-block} details{margin:14px 18px 30px}
#log{max-height:220px;overflow:auto;background:var(--card);border:1px solid var(--border);border-radius:8px;padding:8px;font-family:ui-monospace,Menlo,monospace;font-size:12px;white-space:pre-wrap}
</style></head>
<body>
<header><div class="dot" id="dot"></div><b>Zigbee Dashboard</b>
<span class="sub" id="portinfo">-</span><span class="sub" id="netinfo">-</span><span class="sub" id="countinfo">-</span></header>
<div class="summary" id="summary">Spanne ab 2 Sensoren</div>
<div class="chartwrap"><div class="ranges">
<button data-h="1">1 h</button><button data-h="6" class="active">6 h</button><button data-h="24">24 h</button><button data-h="168">7 d</button>
</div><canvas id="chart"></canvas></div>
<div class="legend" id="legend"></div>
<div class="grid" id="grid"></div>
<details><summary>Log</summary><div id="log"></div></details>
<script>
const PALETTE=["#2a7de1","#e67e22","#2ecc71","#e74c3c","#9b59b6","#1abc9c","#f1c40f","#34495e"];
const colorFor=(ieee,list)=>PALETTE[list.indexOf(ieee)%PALETTE.length];
let rangeHours=6, lastState=null, lastHistory=null;
function fmtAge(sec){if(sec==null)return "-";if(sec<60)return "vor "+Math.round(sec)+" s";if(sec<3600)return "vor "+Math.round(sec/60)+" min";return "vor "+Math.round(sec/3600)+" h";}
function sensorCard(s,ieees,now){
  const dT=s.temperature!=null&&s._meanT!=null?s.temperature-s._meanT:null, dH=s.humidity!=null&&s._meanH!=null?s.humidity-s._meanH:null;
  const div=document.createElement("div");
  div.className="card"+(s.last_value_time==null||(now-s.last_value_time)>1800?" stale":"");
  div.style.setProperty("--stripe",colorFor(s.ieee,ieees));
  div.innerHTML=`<h3 onclick="renameSensor('${s.ieee}')">${s.name}</h3>
    <div class="big">${s.temperature!=null?s.temperature.toFixed(1)+" °C":"-"}</div>
    <div>${s.humidity!=null?s.humidity.toFixed(1)+" %":"-"}</div>
    <div class="row"><span>${dT!=null?"Δ "+(dT>=0?"+":"−")+Math.abs(dT).toFixed(1)+" °C":""}</span><span>${dH!=null?"Δ "+(dH>=0?"+":"−")+Math.abs(dH).toFixed(1)+" %":""}</span></div>
    <div class="row"><span>Batt ${s.battery_pct!=null?s.battery_pct.toFixed(0)+" %":"-"}</span><span>LQI ${s.lqi!=null?s.lqi:"-"} / ${s.rssi!=null?s.rssi:"-"} dBm</span></div>
    <div class="row"><span>${fmtAge(s.last_value_time!=null?now-s.last_value_time:null)}</span></div>`;
  return div;
}
function renderState(st){
  lastState=st;
  document.getElementById("dot").className="dot"+(st.connected?" on":"");
  document.getElementById("portinfo").textContent=st.port||"kein Port";
  document.getElementById("netinfo").textContent=st.channel!=null?("Kanal "+st.channel+" PAN "+st.pan):"kein Netz";
  document.getElementById("countinfo").textContent=st.sensors.length+" Sensoren";
  const now=Date.now()/1000, ieees=st.sensors.map(s=>s.ieee);
  const vals=st.sensors.filter(s=>s.temperature!=null), humVals=st.sensors.filter(s=>s.humidity!=null);
  const meanT=vals.length?vals.reduce((a,s)=>a+s.temperature,0)/vals.length:null;
  const meanH=humVals.length?humVals.reduce((a,s)=>a+s.humidity,0)/humVals.length:null;
  const grid=document.getElementById("grid"); grid.innerHTML="";
  for(const s of st.sensors){s._meanT=meanT; s._meanH=meanH; grid.appendChild(sensorCard(s,ieees,now));}
  const summary=document.getElementById("summary");
  if(vals.length>=2){
    const temps=vals.map(s=>s.temperature), hums=humVals.map(s=>s.humidity);
    let txt="Mittel "+meanT.toFixed(1)+" °C, Spanne "+(Math.max(...temps)-Math.min(...temps)).toFixed(1)+" °C";
    if(hums.length>=2)txt+=" | Mittel "+meanH.toFixed(1)+" %, Spanne "+(Math.max(...hums)-Math.min(...hums)).toFixed(1)+" %";
    summary.textContent=txt;
  } else summary.textContent="Spanne ab 2 Sensoren";
  const log=document.getElementById("log"), atBottom=log.scrollTop+log.clientHeight>=log.scrollHeight-4;
  log.textContent=st.log.join("\\n");
  if(atBottom)log.scrollTop=log.scrollHeight;
  document.getElementById("legend").innerHTML=st.sensors.map(s=>`<span><span class="sw" style="background:${colorFor(s.ieee,ieees)}"></span>${s.name}</span>`).join("");
}
function renameSensor(ieee){
  const name=prompt("Neuer Name:");
  if(!name)return;
  fetch("/name",{method:"POST",body:JSON.stringify({ieee:ieee,name:name})}).then(loadState).then(loadHistory);
}
const loadState=()=>fetch("/state").then(r=>r.json()).then(renderState);
const loadHistory=()=>fetch("/history?hours="+rangeHours).then(r=>r.json()).then(h=>{lastHistory=h;drawChart();});
function drawLine(ctx,rows,idx,xf,yf,col){
  ctx.strokeStyle=col; ctx.lineWidth=1.6; ctx.beginPath(); let started=false;
  for(const r of rows){if(r[idx]==null)continue;const px=xf(r[0]),py=yf(r[idx]);if(!started){ctx.moveTo(px,py);started=true;}else ctx.lineTo(px,py);}
  ctx.stroke();
}
function drawChart(){
  if(!lastState||!lastHistory)return;
  const canvas=document.getElementById("chart"), dpr=window.devicePixelRatio||1, rect=canvas.getBoundingClientRect();
  canvas.width=rect.width*dpr; canvas.height=rect.height*dpr;
  const ctx=canvas.getContext("2d");
  ctx.setTransform(dpr,0,0,dpr,0,0); ctx.clearRect(0,0,rect.width,rect.height);
  const ieees=Object.keys(lastHistory), allIeees=lastState.sensors.map(s=>s.ieee);
  const w=rect.width, h=rect.height, topH=h*0.48, botH=h*0.48, padL=46, padR=10;
  const now=Date.now()/1000, from=now-rangeHours*3600;
  let allT=[],allH=[];
  for(const ie of ieees)for(const r of lastHistory[ie]){if(r[1]!=null)allT.push(r[1]);if(r[2]!=null)allH.push(r[2]);}
  const tMin=allT.length?Math.min(...allT):0, tMax=allT.length?Math.max(...allT):1;
  const hMin=allH.length?Math.min(...allH):0, hMax=allH.length?Math.max(...allH):1;
  const x=t=>padL+(t-from)/(now-from)*(w-padL-padR);
  const yT=v=>10+topH-((v-tMin)/((tMax-tMin)||1))*(topH-20);
  const yH=v=>topH+30+botH-((v-hMin)/((hMax-hMin)||1))*(botH-20);
  ctx.strokeStyle="#8888"; ctx.lineWidth=1;
  ctx.strokeRect(padL,10,w-padL-padR,topH-20); ctx.strokeRect(padL,topH+30,w-padL-padR,botH-20);
  ctx.fillStyle=getComputedStyle(document.body).color; ctx.font="11px sans-serif";
  ctx.fillText(tMax.toFixed(1)+" °C",2,20); ctx.fillText(tMin.toFixed(1)+" °C",2,topH+5);
  ctx.fillText(hMax.toFixed(1)+" %",2,topH+45); ctx.fillText(hMin.toFixed(1)+" %",2,topH+30+botH-5);
  for(let i=0;i<=4;i++){const t=from+(now-from)*i/4; ctx.fillText(new Date(t*1000).toTimeString().slice(0,5),x(t)-14,h-2);}
  for(const ie of ieees){
    const rows=lastHistory[ie];
    if(!rows.length)continue;
    const col=colorFor(ie,allIeees);
    drawLine(ctx,rows,1,x,yT,col); drawLine(ctx,rows,2,x,yH,col);
  }
}
document.querySelectorAll(".ranges button").forEach(b=>b.addEventListener("click",()=>{
  document.querySelectorAll(".ranges button").forEach(x=>x.classList.remove("active"));
  b.classList.add("active"); rangeHours=parseFloat(b.dataset.h); loadHistory();
}));
window.addEventListener("resize",drawChart);
loadState().then(loadHistory);
setInterval(loadState,2000);
setInterval(loadHistory,30000);
</script>
</body></html>
"""

# ---------- main ----------

def main():
    p = argparse.ArgumentParser()
    p.add_argument("--port")
    p.add_argument("--http-port", type=int, default=8765)
    args = p.parse_args()
    load_names()
    load_history(STATE)
    threading.Thread(target=serial_reader, args=(STATE, args.port), daemon=True).start()
    server = ThreadingHTTPServer(("127.0.0.1", args.http_port), Handler)
    url = f"http://127.0.0.1:{args.http_port}/"
    print(f"Dashboard: {url}")
    webbrowser.open(url)
    server.serve_forever()

def selftest():
    import tempfile, shutil
    global DATA_DIR
    tmp = tempfile.mkdtemp()
    DATA_DIR = tmp
    try:
        state = new_state()
        lines = [
            '{"ev":"join","ieee":"00124b0012345678","addr":"1a2b"}',
            '{"ev":"attr","ieee":"00124b0012345678","addr":"1a2b","cluster":1026,"attr":0,"value":2345}',
            '{"ev":"attr","ieee":"00124b0012345678","addr":"1a2b","cluster":1029,"attr":0,"value":4820}',
            '{"ev":"attr","ieee":"00124b0012345678","addr":"1a2b","cluster":1,"attr":33,"value":180}',
            '{"ev":"link","ieee":"00124b0012345678","addr":"1a2b","lqi":200,"rssi":-60,"age":3}',
            '{"ev":"attr","ieee":"","addr":"1a2b","cluster":1026,"attr":0,"value":2350}',
        ]
        for ln in lines:
            handle_line(ln, state)
        ieee = "00124b0012345678"
        assert ieee in state["sensors"], "Sensor nicht angelegt"
        s = state["sensors"][ieee]
        assert abs(s["temperature"] - 23.50) < 1e-9, s["temperature"]
        assert abs(s["humidity"] - 48.20) < 1e-9, s["humidity"]
        assert abs(s["battery_pct"] - 90.0) < 1e-9, s["battery_pct"]
        assert s["lqi"] == 200 and s["rssi"] == -60
        assert len(state["log"]) == len(lines)
        path = os.path.join(tmp, ieee + ".csv")
        assert os.path.exists(path), "CSV fehlt"
        with open(path) as f:
            rows = list(csv.reader(f, delimiter=";"))
        assert rows[0] == ["time", "temperature_C", "humidity_pct", "battery_pct"]
        assert len(rows) == 4, rows
        print("SELFTEST OK")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    main()
