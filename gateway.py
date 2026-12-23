#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Stack-chan 行情网关
拉腾讯行情 -> 计算盈亏 -> 拼成 MQTT payload -> 推给 ESP32

用法:
  python gateway.py --dump          # 打印一只票的原始返回，用于校准字段
  python gateway.py --once          # 拉一次，打印 JSON，不推 MQTT
  python gateway.py                 # 循环推 MQTT

依赖: pip install requests paho-mqtt
"""

import argparse
import json
import os
import threading
import time
import webbrowser
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

try:
    import requests
except ImportError:
    raise SystemExit("先装依赖: pip install requests paho-mqtt")

# ---------------- 配置 ----------------
MQTT_HOST = "192.168.1.100"     # 改成你局域网里 broker 的地址
MQTT_PORT = 1883
MQTT_TOPIC = "stackchan/portfolio"
INTERVAL_OPEN = 3               # 盘中拉取间隔(秒)
INTERVAL_CLOSED = 60            # 非交易时段
HOLDINGS = "holdings.json"

HEADERS = {
    "User-Agent": "Mozilla/5.0",
    # 新浪接口必须带，腾讯不需要，但带上无妨
    "Referer": "https://finance.sina.com.cn",
}


# ---------------- 代码前缀 ----------------
def full_code(code):
    c = str(code).strip()
    if c[:2] in ("sh", "sz", "bj"):
        return c
    if c[0] == "6":
        return "sh" + c
    if c[0] in ("0", "3"):
        return "sz" + c
    if c[0] in ("4", "8"):
        return "bj" + c
    return "sh" + c


# ---------------- 行情 ----------------
def fetch_quotes(codes):
    """一次请求拿全部自选，腾讯接口支持批量。"""
    url = "http://qt.gtimg.cn/q=" + ",".join(codes)
    r = requests.get(url, headers=HEADERS, timeout=5)
    r.encoding = "gbk"
    out = {}
    for line in r.text.strip().split(";"):
        line = line.strip()
        if "=" not in line:
            continue
        key, val = line.split("=", 1)
        code = key.split("_")[-1]
        f = val.strip().strip('"').split("~")
        if len(f) < 40:
            continue
        # 字段位置各家文档有出入，用"14位时间戳"锚定，后面依次是 涨跌/涨跌幅/最高/最低
        ts_idx = next((i for i, x in enumerate(f) if len(x) == 14 and x.isdigit()), None)
        def g(i, default=0.0):
            try:
                return float(f[i])
            except (IndexError, ValueError):
                return default
        if ts_idx is not None:
            change, pct, high, low = g(ts_idx + 1), g(ts_idx + 2), g(ts_idx + 3), g(ts_idx + 4)
        else:
            change, pct, high, low = g(31), g(32), g(33), g(34)
        out[code] = {
            "name": f[1],
            "price": g(3),
            "prev_close": g(4),
            "open": g(5),
            "change": change,
            "pct": pct,
            "high": high,
            "low": low,
        }
    return out


def fetch_spark(code, points=60):
    """当日分时价格序列，降采样到 points 个点。失败返回空列表。"""
    try:
        url = f"http://web.ifzq.gtimg.cn/appstock/app/minute/query?code={code}"
        r = requests.get(url, headers=HEADERS, timeout=5)
        data = r.json()["data"][code]["data"]["data"]
        prices = [float(x.split()[1]) for x in data if len(x.split()) >= 2]
        if len(prices) <= points:
            return prices
        step = len(prices) / points
        return [prices[int(i * step)] for i in range(points)]
    except Exception:
        return []


# ---------------- 盈亏 ----------------
def build_payload(holdings, quotes):
    cash = float(holdings.get("cash", 0))
    rows, total_cost, total_mv, total_day = [], 0.0, 0.0, 0.0

    for h in holdings["stocks"]:
        fc = full_code(h["code"])
        q = quotes.get(fc)
        if not q or q["price"] <= 0:
            continue
        qty = h["qty"]
        cost_amt = h["cost"] * qty
        mv = q["price"] * qty
        total_cost += cost_amt
        total_mv += mv
        total_day += (q["price"] - q["prev_close"]) * qty
        rows.append({
            "code": h["code"],
            "name": h["name"],
            "price": round(q["price"], 2),
            "pct": round(q["pct"], 2),
            "qty": qty,
            "cost": h["cost"],
            "mv": round(mv, 2),
            "pnl": round(mv - cost_amt, 2),
            "pnl_pct": round((mv - cost_amt) / cost_amt * 100, 2) if cost_amt else 0,
            "day": round((q["price"] - q["prev_close"]) * qty, 2),
            "day_pct": round((q["price"] - q["prev_close"]) / q["prev_close"] * 100, 2) if q["prev_close"] else 0,
            "prev_close": round(q["prev_close"], 2),
            "spark": fetch_spark(fc),
        })

    total_asset = total_mv + cash
    total_pnl = total_mv - total_cost
    day_base = max(total_mv - total_day, 0.01)
    day_pct = total_day / day_base * 100
    pnl_pct = total_pnl / total_cost * 100 if total_cost else 0
    position_ratio = total_mv / total_asset if total_asset else 0
    asset_pct = total_pnl / total_asset * 100 if total_asset else 0

    # 每只票占总资产的比例，用来驱动"重心"
    for r in rows:
        r["weight"] = round(r["mv"] / total_asset * 100, 2) if total_asset else 0

    # 自选股：只带行情，不计入总资产/盈亏
    for w in holdings.get("watch", []):
        fc = full_code(w["code"])
        q = quotes.get(fc)
        if not q or q["price"] <= 0:
            continue
        rows.append({
            "code": w["code"],
            "name": w.get("name", w["code"]),
            "price": round(q["price"], 2),
            "pct": round(q["pct"], 2),
            "change": round(q["change"], 2),
            "qty": 0, "cost": 0, "mv": 0,
            "pnl": 0, "pnl_pct": 0,
            "day": 0, "day_pct": round(q["pct"], 2),
            "prev_close": round(q["prev_close"], 2),
            "weight": 0,
            "spark": fetch_spark(fc),
            "watch": True,
        })

    return {
        "ts": datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
        "total": {
            "asset": round(total_asset, 2),
            "cash": round(cash, 2),
            "mv": round(total_mv, 2),
            "cost": round(total_cost, 2),
            "pnl": round(total_pnl, 2),
            "pnl_pct": round(pnl_pct, 2),
            "asset_pct": round(asset_pct, 2),
            "day": round(total_day, 2),
            "day_pct": round(day_pct, 2),
            "position_ratio": round(position_ratio * 100, 2),
        },
        "stocks": rows,
        "mood": mood(day_pct, pnl_pct, position_ratio),
    }


def mood(day_pct, total_pct, position_ratio):
    """
    三层映射，这是整套东西唯一"有灵魂"的地方：
      表情 <- 今天涨跌（短期情绪）
      姿态 <- 累计盈亏 + 仓位压力（长期包袱）
      摇摆 <- 当日波动 + 仓位（重仓更不安）
    """
    if day_pct > 1:
        emotion = "happy"
    elif day_pct < -1:
        emotion = "sad"
    else:
        emotion = "neutral"

    # 仓位超过一半才开始施加"压力"，轻仓不该被装出很痛苦的样子
    pressure = max(0.0, position_ratio - 0.5) * 30
    tilt = max(-30.0, min(15.0, total_pct * 4 - pressure))
    sway = max(0.3, min(2.0, 0.3 + abs(day_pct) / 2 + position_ratio * 0.5))
    return {
        "emotion": emotion,
        "tilt": round(tilt, 1),
        "sway": round(sway, 2),
        "pressure": round(pressure, 1),
    }


# ---------------- 本地配置网页 ----------------
PAGE = """<!doctype html>
<html lang="zh-CN"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>StackChan 行情配置</title>
<style>
*{box-sizing:border-box}
body{margin:0;padding:28px 22px 60px;background:#0a0f1e;color:#e6edf7;
 font:14px/1.7 -apple-system,"Segoe UI",Roboto,"PingFang SC","Microsoft YaHei",sans-serif}
.wrap{max-width:760px;margin:0 auto}
h1{font-size:19px;font-weight:600;margin:0 0 6px}
.sub{color:#8a9bb0;font-size:12.5px;margin-bottom:24px;line-height:1.7}
.card{background:#101c38;border:1px solid #1b2c4a;border-radius:12px;padding:18px 20px;margin-bottom:16px}
.card h2{font-size:12px;font-weight:600;color:#8a9bb0;margin:0 0 14px;letter-spacing:1.2px;text-transform:uppercase}
table{width:100%;border-collapse:collapse;table-layout:fixed}
th{text-align:left;font-size:11px;color:#5a6478;font-weight:500;padding:0 6px 8px 0}
td{padding:0 6px 8px 0}
input{width:100%;background:#0a0f1e;border:1px solid #1b2c4a;color:#e6edf7;
 border-radius:7px;padding:8px 10px;font-size:13px;font-family:inherit;transition:border-color .15s}
input:focus{outline:none;border-color:#3dff9e}
input::placeholder{color:#3d4a63}
button{cursor:pointer;border:none;border-radius:7px;font-family:inherit;font-size:13px;transition:.15s}
.add{background:#1b2c4a;color:#8a9bb0;padding:7px 14px;margin-top:2px}
.add:hover{color:#e6edf7}
.del{background:transparent;color:#3d4a63;padding:6px 6px;font-size:16px;line-height:1}
.del:hover{color:#ff5f6d}
.save{background:#3dff9e;color:#08121f;font-weight:700;padding:11px 26px;font-size:14px}
.save:hover{filter:brightness(1.08)}
.bar{display:flex;align-items:center;gap:14px;margin-top:6px}
.msg{font-size:13px}.ok{color:#3dff9e}.err{color:#ff5f6d}
.tip{color:#5a6478;font-size:12px;margin:10px 0 0;line-height:1.8}
.cash{max-width:220px}
</style></head><body><div class="wrap">
<h1>StackChan 行情配置</h1>
<div class="sub">改完点保存，正在跑的 gateway 会立刻读到新配置，下一轮推送就生效，不需要重启。</div>

<div class="card">
  <h2>现金</h2>
  <input id="cash" class="cash" inputmode="decimal" placeholder="10000.00">
</div>

<div class="card">
  <h2>持仓（参与盈亏与仓位计算）</h2>
  <table><thead><tr>
    <th style="width:120px">代码</th><th style="width:130px">名称</th>
    <th style="width:110px">成本价</th><th style="width:100px">数量</th><th style="width:34px"></th>
  </tr></thead><tbody id="holdBody"></tbody></table>
  <button class="add" onclick="addRow('hold')">+ 添加持仓</button>
  <p class="tip">成本价填券商显示的摊薄成本（含手续费），四位小数。</p>
</div>

<div class="card">
  <h2>自选（只看行情，不计入总资产）</h2>
  <table><thead><tr>
    <th style="width:120px">代码</th><th style="width:130px">名称</th><th></th>
  </tr></thead><tbody id="watchBody"></tbody></table>
  <button class="add" onclick="addRow('watch')">+ 添加自选</button>
  <p class="tip">持仓 + 自选合计最多 8 只，这是固件里的数组上限。</p>
</div>

<div class="bar"><button class="save" onclick="save()">保存并下发</button><span id="msg" class="msg"></span></div>
</div>
<script>
let data = {cash: 0, stocks: [], watch: []};

function row(t, i, v) {
  if (t === 'hold') return `<tr>
    <td><input value="${v.code||''}" placeholder="600519" oninput="set('hold',${i},'code',this.value)"></td>
    <td><input value="${v.name||''}" placeholder="贵州茅台" oninput="set('hold',${i},'name',this.value)"></td>
    <td><input value="${v.cost||''}" placeholder="1500.0000" inputmode="decimal" oninput="set('hold',${i},'cost',this.value)"></td>
    <td><input value="${v.qty||''}" placeholder="100" inputmode="numeric" oninput="set('hold',${i},'qty',this.value)"></td>
    <td><button class="del" onclick="del('hold',${i})">×</button></td></tr>`;
  return `<tr>
    <td><input value="${v.code||''}" placeholder="600519" oninput="set('watch',${i},'code',this.value)"></td>
    <td><input value="${v.name||''}" placeholder="贵州茅台" oninput="set('watch',${i},'name',this.value)"></td>
    <td><button class="del" onclick="del('watch',${i})">×</button></td></tr>`;
}

function draw() {
  document.getElementById('cash').value = data.cash;
  document.getElementById('holdBody').innerHTML = data.stocks.map((v,i)=>row('hold',i,v)).join('');
  document.getElementById('watchBody').innerHTML = data.watch.map((v,i)=>row('watch',i,v)).join('');
}
function set(t,i,k,v){ data[t==='hold'?'stocks':'watch'][i][k]=v; }
function del(t,i){ data[t==='hold'?'stocks':'watch'].splice(i,1); draw(); }
function addRow(t){ data[t==='hold'?'stocks':'watch'].push({}); draw(); }

async function load(){
  const r = await fetch('/api/holdings');
  const j = await r.json();
  data = {cash: j.cash ?? 0, stocks: j.stocks ?? [], watch: j.watch ?? []};
  draw();
}

async function save(){
  const msg = document.getElementById('msg');
  data.cash = parseFloat(document.getElementById('cash').value || 0);
  data.stocks = data.stocks.filter(s => s.code);
  data.watch  = data.watch.filter(s => s.code);
  data.stocks.forEach(s => { s.cost = parseFloat(s.cost||0); s.qty = parseInt(s.qty||0); });
  const r = await fetch('/api/holdings', {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify(data)});
  const j = await r.json();
  if (j.ok) { msg.className='msg ok'; msg.textContent='已保存，下一轮推送生效'; }
  else { msg.className='msg err'; msg.textContent='保存失败：' + (j.err||''); }
  setTimeout(()=>{ msg.textContent=''; }, 4000);
}
load();
</script></body></html>
"""


class CfgHandler(BaseHTTPRequestHandler):
    def _send(self, code, ctype, body):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path in ("/", "/index.html"):
            self._send(200, "text/html; charset=utf-8", PAGE.encode("utf-8"))
        elif self.path.startswith("/api/holdings"):
            try:
                with open(HOLDINGS, encoding="utf-8") as f:
                    body = f.read().encode("utf-8")
                self._send(200, "application/json; charset=utf-8", body)
            except Exception as e:
                self._send(500, "application/json", json.dumps({"err": str(e)}).encode())
        else:
            self._send(404, "text/plain", b"not found")

    def do_POST(self):
        if not self.path.startswith("/api/holdings"):
            self._send(404, "text/plain", b"not found")
            return
        try:
            n = int(self.headers.get("Content-Length", 0))
            new = json.loads(self.rfile.read(n).decode("utf-8"))
            cash = float(new.get("cash", 0))
            stocks, watch = [], []
            for s in new.get("stocks", []):
                if not s.get("code"):
                    continue
                stocks.append({
                    "code": str(s["code"]).strip(),
                    "name": str(s.get("name", "")).strip() or str(s["code"]).strip(),
                    "cost": round(float(s.get("cost", 0)), 4),
                    "qty": int(s.get("qty", 0)),
                })
            for w in new.get("watch", []):
                if not w.get("code"):
                    continue
                watch.append({
                    "code": str(w["code"]).strip(),
                    "name": str(w.get("name", "")).strip() or str(w["code"]).strip(),
                })
            if len(stocks) + len(watch) > 8:
                raise ValueError("持仓 + 自选合计不能超过 8 只")

            # 保留原有注释字段
            old = {}
            try:
                with open(HOLDINGS, encoding="utf-8") as f:
                    old = json.load(f)
            except Exception:
                pass
            out = {k: v for k, v in old.items() if k.startswith("_")}
            out["cash"] = round(cash, 2)
            out["stocks"] = stocks
            out["watch"] = watch

            tmp = HOLDINGS + ".tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(out, f, ensure_ascii=False, indent=2)
            os.replace(tmp, HOLDINGS)
            self._send(200, "application/json", b'{"ok":true}')
        except Exception as e:
            self._send(400, "application/json",
                       json.dumps({"ok": False, "err": str(e)}, ensure_ascii=False).encode("utf-8"))

    def log_message(self, *a):
        pass


def start_web(port, open_browser=True):
    srv = ThreadingHTTPServer(("127.0.0.1", port), CfgHandler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{port}"
    print(f"配置页: {url}")
    if open_browser:
        threading.Thread(target=lambda: (time.sleep(0.6), webbrowser.open(url)), daemon=True).start()


# ---------------- 主循环 ----------------
def is_trading_time(now=None):
    now = now or datetime.now()
    if now.weekday() >= 5:
        return False
    hm = now.hour * 100 + now.minute
    return (930 <= hm <= 1130) or (1300 <= hm <= 1500)


def load_holdings():
    with open(HOLDINGS, encoding="utf-8") as f:
        h = json.load(f)
    codes = [full_code(s["code"]) for s in h["stocks"]]
    codes += [full_code(w["code"]) for w in h.get("watch", [])]
    return h, codes


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dump", action="store_true", help="打印原始返回")
    ap.add_argument("--once", action="store_true", help="只跑一次，打印JSON")
    ap.add_argument("--serial", metavar="PORT", help="直接通过串口推送，例如 COM5（无需 WiFi/MQTT）")
    ap.add_argument("--web", type=int, nargs="?", const=8080, default=None,
                    help="启动本地配置网页（默认端口 8080）")
    ap.add_argument("--no-browser", action="store_true", help="启动网页时不自动打开浏览器")
    args = ap.parse_args()

    holdings, codes = load_holdings()

    if args.web:
        start_web(args.web, not args.no_browser)

    if args.dump:
        r = requests.get("http://qt.gtimg.cn/q=" + ",".join(codes), headers=HEADERS, timeout=5)
        r.encoding = "gbk"
        print(r.text)
        return

    client = None
    ser = None
    if args.serial:
        import serial
        ser = serial.Serial()
        ser.port = args.serial
        ser.baudrate = 115200
        ser.timeout = 0.1
        ser.write_timeout = 2
        ser.dtr = False          # 关键：别拉 DTR/RTS，否则 S3 会复位回初始画面
        ser.rts = False
        ser.open()
        time.sleep(1.5)
        ser.reset_input_buffer()
        print(f"串口 {args.serial} 已打开，开始推送")
    elif not args.once:
        try:
            import paho.mqtt.client as mqtt
            client = mqtt.Client()
            client.connect(MQTT_HOST, MQTT_PORT, 60)
            client.loop_start()
        except Exception as e:
            client = None
            print(f"MQTT 连接失败（{e}）。未指定 --serial 时只打印，不推送。")

    try:
        cfg_mtime = os.path.getmtime(HOLDINGS)
        while True:
            try:
                m = os.path.getmtime(HOLDINGS)
                if m != cfg_mtime:
                    holdings, codes = load_holdings()
                    cfg_mtime = m
                    print(f"[{datetime.now():%H:%M:%S}] 配置已更新：持仓 {len(holdings['stocks'])} 只，"
                          f"自选 {len(holdings.get('watch', []))} 只")

                payload = build_payload(holdings, fetch_quotes(codes))
                body = json.dumps(payload, ensure_ascii=False)
                if ser:
                    # CDC 接收缓冲只有几百字节，必须分块限速，否则固件端会被截断
                    data = (body + "\n").encode("utf-8")
                    for i in range(0, len(data), 64):
                        ser.write(data[i:i + 64])
                        ser.flush()
                        time.sleep(0.002)
                    time.sleep(0.15)
                    ack = ser.readline().decode("utf-8", "ignore").strip()
                    print(f"[{payload['ts']}] -> {args.serial}  {len(body)}B  {ack or '(无回执)'}  仓位 {payload['total']['position_ratio']}%  当日 {payload['total']['day']:+.2f}")
                elif client:
                    client.publish(MQTT_TOPIC, body)
                    print(f"[{payload['ts']}] 已推送 {len(payload['stocks'])} 只  仓位 {payload['total']['position_ratio']}%  当日 {payload['total']['day']:+.2f}  累计 {payload['total']['pnl']:+.2f}")
                else:
                    print(f"[{payload['ts']}] {len(payload['stocks'])} 只  仓位 {payload['total']['position_ratio']}%  当日 {payload['total']['day']:+.2f}")
                    if args.once:
                        print(json.dumps(payload, ensure_ascii=False, indent=2))
                        return
            except Exception as e:
                print(f"[{datetime.now():%H:%M:%S}] 拉取/发送失败: {e}")

            time.sleep(INTERVAL_OPEN if is_trading_time() else INTERVAL_CLOSED)
    except KeyboardInterrupt:
        pass
    finally:
        if client:
            client.loop_stop()
        if ser:
            ser.close()


if __name__ == "__main__":
    main()
