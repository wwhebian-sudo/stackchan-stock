/*
 * Stack-chan 行情终端 — M5Stack StackChan（横屏 320x240）
 * 独立运行版：自带 WiFi 配网 + HTTP 拉腾讯行情 + 本机盈亏计算
 */

#include <M5Unified.h>
#include <Wire.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <time.h>

#define gfx M5.Display

// 深色终端配色（RGB565）
static const uint16_t C_BG    = 0x0863;   // #0A0F1E 深海军蓝
static const uint16_t C_PANEL = 0x1948;   // #1A2A44 面板/网格
static const uint16_t C_CARD  = 0x1969;   // #1B2C4A 卡片底（比背景亮一档）
static const uint16_t C_RED   = 0xFAED;   // #FF5F6D 涨
static const uint16_t C_GREEN = 0x3FF3;   // #3DFF9E 跌
static const uint16_t C_GREY  = 0x5B2F;   // #5A6478 弱化
static const uint16_t C_WHITE = 0xFFFF;
static const uint16_t C_DIM   = 0x8CD6;   // #8A9BB0 次要文字

static int W = 320;
static int H = 240;
static int ROT = 1;

struct StockView {
  char  code[10] = {0};
  char  name[32] = {0};
  float price = 0, pct = 0, pnl = 0, day = 0, prev = 0, weight = 0, change = 0;
  bool  watch = false;
  static const int MAXP = 64;
  float spark[MAXP];
  int   n = 0;
};

static StockView stocks[8];
static int   nStocks = 0;
static size_t arrSize = 0;
static int   cur = 0;

// 分区脏标记：只有内容变化的区域才重绘，避免整屏闪
#define D_STRIP 0x01
#define D_HEAD  0x02
#define D_CHART 0x04
#define D_STAT  0x08
#define D_FOOT  0x10
#define D_ALL   0xFF

static uint8_t dirty = D_ALL;
static int   lastCur = -1;
static float lastPrice = -1, lastPct = -999, lastDay = 0, lastPnl = 0, lastPos = 0, lastAsset = 0;
static char  lastTs[12] = "";

static float tAsset = 0, tCash = 0, tDay = 0, tPnl = 0, tPnlPct = 0, tAssetPct = 0, tPosRatio = 0;
static char  emotion[12] = "neutral";
static float tiltDeg = 0, sway = 0;

static bool  hasData = false;
static char  tsStr[12] = "--:--:--";
static char  rxbuf[9000];
static int   rxlen = 0;
static char  lastErr[40] = "";

static unsigned long nextBlink = 0;
static bool  blinking = false;
static unsigned long blinkStart = 0;

// 舵机（SCS0009 串口总线，UART1 GPIO6/7 @1Mbps）
static bool s1Ok = false, s2Ok = false;
static bool vmOn = false;
static uint8_t swayPulse = 0;
static unsigned long swayUntil = 0;

#define ENABLE_YAW 0   // 水平 360° 舵机：协议确认前先关闭

// PY32L020 @0x6F：IO1 = VM_EN（舵机电源），默认低电平关断
static bool ioeWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(0x6F);
  Wire.write(reg);
  Wire.write(val);
  return Wire.endTransmission() == 0;
}

static uint8_t ioeRead(uint8_t reg) {
  Wire.beginTransmission(0x6F);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return 0xFF;
  if (Wire.requestFrom((uint8_t)0x6F, (uint8_t)1) != 1) return 0xFF;
  return Wire.read();
}

// ---- SCS0009 驱动 ----
static void scsSend(uint8_t id, uint8_t instr, const uint8_t* p, uint8_t n) {
  uint8_t buf[16];
  buf[0] = 0xFF; buf[1] = 0xFF; buf[2] = id; buf[3] = (uint8_t)(n + 2); buf[4] = instr;
  for (uint8_t i = 0; i < n; i++) buf[5 + i] = p[i];
  uint8_t sum = (uint8_t)(id + (n + 2) + instr);
  for (uint8_t i = 0; i < n; i++) sum = (uint8_t)(sum + p[i]);
  buf[5 + n] = (uint8_t)(~sum);

  for (int k = 0; k < 64 && Serial1.available(); k++) Serial1.read();   // 清残留
  Serial1.write(buf, 6 + n);
  Serial1.flush();
  delay(3);
  for (int k = 0; k < 64 && Serial1.available(); k++) Serial1.read();   // 丢弃应答
}

static int scsReadPos(uint8_t id) {
  uint8_t cmd[6] = {0xFF, 0xFF, id, 0x02, 0x02, 0};
  cmd[5] = (uint8_t)(~(id + 0x02 + 0x02));
  for (int k = 0; k < 64 && Serial1.available(); k++) Serial1.read();
  Serial1.write(cmd, 6);
  Serial1.flush();
  uint8_t r[12] = {0};
  int idx = 0;
  uint32_t t0 = millis();
  while (millis() - t0 < 15 && idx < 12) {
    if (Serial1.available()) r[idx++] = (uint8_t)Serial1.read();
  }
  if (idx >= 7 && r[0] == 0xFF && r[1] == 0xFF && r[2] == id) return r[5] | (r[6] << 8);
  Serial.printf("RD%u len=%d %02X%02X%02X%02X%02X%02X%02X\n", id, idx,
                r[0], r[1], r[2], r[3], r[4], r[5], r[6]);
  return -1;
}

// 竖直舵机（ID 2）：位置模式，pos 0-1000
static void setTilt(int pos, int ms) {
  if (pos < 300) pos = 300;
  if (pos > 700) pos = 700;
  uint8_t p[4] = {(uint8_t)(pos & 0xFF), (uint8_t)(pos >> 8),
                  (uint8_t)(ms & 0xFF), (uint8_t)(ms >> 8)};
  scsSend(2, 0x01, p, 4);
}

// 水平舵机（ID 1）：360° 电机模式，-1000..1000
static void setSway(int spd) {
  if (spd > 400) spd = 400;
  if (spd < -400) spd = -400;
  uint8_t dir = spd < 0 ? 1 : 0;
  int s = spd < 0 ? -spd : spd;
  uint8_t modeP[2] = {1, 0};
  uint8_t p2[4] = {(uint8_t)dir, (uint8_t)s, 0, 0};
  scsSend(1, 0x1D, modeP, 2);                      // 电机模式
  scsSend(1, 0x01, p2, 4);                         // 速度
}

static bool servoPowerOn() {
  ioeWrite(0x03, 0x02);   // IO1 输出
  ioeWrite(0x13, 0xFD);   // IO1 推挽
  ioeWrite(0x05, 0x02);   // IO1 拉高 = VM_EN
  delay(300);
  return (ioeRead(0x07) & 0x02) != 0;   // 回读实际引脚电平
}

static bool scsPing(uint8_t id) {
  uint8_t cmd[6] = {0xFF, 0xFF, id, 0x02, 0x01, 0};
  cmd[5] = (uint8_t)(~(id + 0x02 + 0x01));
  for (int k = 0; k < 32 && Serial1.available(); k++) Serial1.read();
  delayMicroseconds(60);
  Serial1.write(cmd, 6);
  Serial1.flush();

  uint8_t resp[10] = {0};
  int idx = 0;
  uint32_t t0 = millis();
  while (millis() - t0 < 12 && idx < 10) {
    if (Serial1.available()) resp[idx++] = (uint8_t)Serial1.read();
  }
  if (idx >= 6 && resp[0] == 0xFF && resp[1] == 0xFF && resp[2] == id) return true;
  return false;
}

// ================= 配置（NVS 持久化） =================
#define MAXS 8

struct HoldCfg { char code[12] = {0}; float cost = 0; int qty = 0; };

static HoldCfg holds[MAXS];
static int      nHold = 0;
static char     watchCodes[MAXS][12];
static int      nWatch = 0;
static float    cashAmt = 0;

static char     wifiSsid[33] = "";
static char     wifiPass[65] = "";

static Preferences prefs;
static WebServer   web(80);
static DNSServer   dns;
static bool        apMode = false;
static bool        cfgLoaded = false;
static unsigned long lastFetch = 0;
static unsigned long lastSpark = 0;
static int         fetchFails = 0;

static String fullCode(const char* c) {
  if (!c[0]) return "";
  if (strlen(c) > 2 && (c[0] == 's' || c[0] == 'b')) return String(c);
  switch (c[0]) {
    case '6': return String("sh") + c;
    case '0': case '3': return String("sz") + c;
    case '4': case '8': return String("bj") + c;
    default: return String("sh") + c;
  }
}

static void loadCfg() {
  prefs.begin("sc", false);
  String s = prefs.getString("cfg", "");
  nHold = nWatch = 0;
  cashAmt = 0;
  wifiSsid[0] = wifiPass[0] = 0;
  if (s.length()) {
    JsonDocument d;
    if (!deserializeJson(d, s)) {
      strncpy(wifiSsid, d["ssid"] | "", sizeof(wifiSsid) - 1);
      strncpy(wifiPass, d["pass"] | "", sizeof(wifiPass) - 1);
      cashAmt = d["cash"] | 0.0f;
      for (JsonVariant it : d["h"].as<JsonArray>()) {
        if (nHold >= MAXS) break;
        JsonObject o = it.as<JsonObject>();
        strncpy(holds[nHold].code, o["c"] | "", sizeof(holds[nHold].code) - 1);
        holds[nHold].cost = o["cost"] | 0.0f;
        holds[nHold].qty  = o["q"] | 0;
        if (holds[nHold].code[0]) nHold++;
      }
      for (JsonVariant it : d["w"].as<JsonArray>()) {
        if (nWatch >= MAXS) break;
        const char* c = it.as<const char*>();
        if (c && c[0]) { strncpy(watchCodes[nWatch], c, sizeof(watchCodes[nWatch]) - 1); nWatch++; }
      }
    }
  }
  cfgLoaded = true;
}

static void saveCfg() {
  JsonDocument d;
  d["ssid"] = wifiSsid;
  d["pass"] = wifiPass;
  d["cash"] = cashAmt;
  JsonArray a = d["h"].to<JsonArray>();
  for (int i = 0; i < nHold; i++) {
    JsonObject o = a.add<JsonObject>();
    o["c"] = holds[i].code; o["cost"] = holds[i].cost; o["q"] = holds[i].qty;
  }
  JsonArray b = d["w"].to<JsonArray>();
  for (int i = 0; i < nWatch; i++) b.add(watchCodes[i]);

  String s;
  serializeJson(d, s);
  prefs.putString("cfg", s);
}

// ================= 行情拉取 =================
static bool httpGet(const String& url, String& out) {
  HTTPClient http;
  http.setConnectTimeout(4000);
  http.setTimeout(6000);
  if (!http.begin(url)) return false;
  int code = http.GET();
  if (code != 200) { http.end(); return false; }
  out = http.getString();
  http.end();
  return true;
}

// v_sh600519="1~贵州茅台~600519~..."; 用 14 位时间戳锚定涨跌字段
static bool parseQuote(const String& body, const String& fc, StockView& v) {
  String key = "v_" + fc + "=\"";
  int p = body.indexOf(key);
  if (p < 0) return false;
  int e = body.indexOf('"', p + key.length());
  if (e < 0) return false;
  String seg = body.substring(p + key.length(), e);

  String f[48];
  int nf = 0, start = 0;
  for (int i = 0; i <= (int)seg.length() && nf < 48; i++) {
    if (i == (int)seg.length() || seg[i] == '~') {
      f[nf++] = seg.substring(start, i);
      start = i + 1;
    }
  }
  if (nf < 35) return false;

  int ts = -1;
  for (int i = 0; i < nf; i++) {
    if (f[i].length() == 14) {
      bool digit = true;
      for (int k = 0; k < 14; k++) if (!isDigit(f[i][k])) { digit = false; break; }
      if (digit) { ts = i; break; }
    }
  }
  float price = f[3].toFloat();
  float prev  = f[4].toFloat();
  if (price <= 0) return false;

  v.price  = price;
  v.prev   = prev;
  v.pct    = (ts > 0 ? f[ts + 2] : f[32]).toFloat();
  v.change = (ts > 0 ? f[ts + 1] : f[31]).toFloat();
  return true;
}

static void fetchSparkFor(StockView& v, const String& fc) {
  // 分时接口强制 302 到 HTTPS，必须走 TLS（跳过证书校验，只取公开行情）
  String url = "https://web.ifzq.gtimg.cn/appstock/app/minute/query?code=" + fc;
  WiFiClientSecure tls;
  tls.setInsecure();
  tls.setHandshakeTimeout(8);
  HTTPClient http;
  http.setConnectTimeout(6000);
  http.setTimeout(10000);
  http.setUserAgent("Mozilla/5.0");
  if (!http.begin(tls, url)) { Serial.printf("SPK begin FAIL %s\n", fc.c_str()); return; }
  int code = http.GET();
  Serial.printf("SPK %s http=%d\n", fc.c_str(), code);
  if (code != 200) { http.end(); return; }
  String body = http.getString();
  http.end();
  Serial.printf("SPK %s body=%d\n", fc.c_str(), body.length());
  if (body.length() < 20) return;

  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, body);
  if (e) { Serial.printf("SPK json ERR %s\n", e.c_str()); return; }
  JsonArray arr = doc["data"][fc]["data"]["data"].as<JsonArray>();
  Serial.printf("SPK %s arr=%d\n", fc.c_str(), arr.size());
  int total = arr.size();
  if (total < 2) return;
  v.n = 0;
  int step = total > StockView::MAXP ? total / StockView::MAXP : 1;
  for (int i = 0; i < total && v.n < StockView::MAXP; i += step) {
    String s = arr[i].as<String>();
    int sp = s.indexOf(' ');
    if (sp < 0) continue;
    int sp2 = s.indexOf(' ', sp + 1);
    v.spark[v.n++] = s.substring(sp + 1, sp2 < 0 ? s.length() : sp2).toFloat();
  }
}

static bool computeAndFill() {
  if (nHold == 0 && nWatch == 0) return false;

  String q;
  for (int i = 0; i < nHold; i++)   q += fullCode(holds[i].code) + ",";
  for (int i = 0; i < nWatch; i++)  q += fullCode(watchCodes[i]) + ",";
  if (q.endsWith(",")) q.remove(q.length() - 1);

  String body;
  if (!httpGet("http://qt.gtimg.cn/q=" + q, body)) return false;

  float total_cost = 0, total_mv = 0, total_day = 0;
  int idx = 0;
  float mvOf[MAXS] = {0};

  for (int i = 0; i < nHold && idx < MAXS; i++) {
    StockView& v = stocks[idx];
    v.price = v.pct = v.pnl = v.day = v.prev = v.weight = v.change = 0;
    v.watch = false;
    // 只有换了标的才清分时，否则每 3 秒刷新列表会把线抹掉
    if (strncmp(v.code, holds[i].code, sizeof(v.code) - 1) != 0) v.n = 0;
    strncpy(v.code, holds[i].code, sizeof(v.code) - 1);
    if (!parseQuote(body, fullCode(holds[i].code), v)) continue;
    float mv = v.price * holds[i].qty;
    float costAmt = holds[i].cost * holds[i].qty;
    v.pnl = mv - costAmt;
    v.day = (v.price - v.prev) * holds[i].qty;
    mvOf[idx] = mv;
    total_cost += costAmt;
    total_mv += mv;
    total_day += v.day;
    idx++;
  }

  for (int i = 0; i < nWatch && idx < MAXS; i++) {
    StockView& v = stocks[idx];
    v.price = v.pct = v.pnl = v.day = v.prev = v.weight = v.change = 0;
    v.watch = true;
    if (strncmp(v.code, watchCodes[i], sizeof(v.code) - 1) != 0) v.n = 0;
    strncpy(v.code, watchCodes[i], sizeof(v.code) - 1);
    if (!parseQuote(body, fullCode(watchCodes[i]), v)) continue;
    mvOf[idx] = 0;
    idx++;
  }

  nStocks = idx;
  if (nStocks == 0) return false;

  float asset = total_mv + cashAmt;
  for (int i = 0; i < nStocks; i++)
    stocks[i].weight = asset > 0 ? mvOf[i] / asset * 100.0f : 0;

  tCash    = cashAmt;
  tAsset   = asset;
  tPnl     = total_mv - total_cost;
  tPnlPct  = total_cost > 0 ? tPnl / total_cost * 100.0f : 0;
  tDay     = total_day;
  tPosRatio = asset > 0 ? total_mv / asset * 100.0f : 0;
  tAssetPct = asset > 0 ? tPnl / asset * 100.0f : 0;

  float dayBase = total_mv - total_day;
  if (dayBase < 0.01f) dayBase = 0.01f;
  float dayPct = total_day / dayBase * 100.0f;

  // 表情与姿态（同网关侧规则）
  const char* emo = dayPct > 1 ? "happy" : (dayPct < -1 ? "sad" : "neutral");
  strncpy(emotion, emo, sizeof(emotion) - 1);
  float position = tPosRatio / 100.0f;
  float pressure = position > 0.5f ? (position - 0.5f) * 30.0f : 0;
  float tilt = tPnlPct * 4.0f - pressure;
  if (tilt > 15) tilt = 15;
  if (tilt < -30) tilt = -30;
  tiltDeg = tilt;
  float sw = 0.3f + fabsf(dayPct) / 2.0f + position * 0.5f;
  if (sw > 2.0f) sw = 2.0f;
  sway = sw;

  if (s2Ok) setTilt(500 + (int)(tiltDeg * 4.0f), 600);

  time_t now = time(nullptr);
  struct tm ti;
  localtime_r(&now, &ti);
  strftime(tsStr, sizeof(tsStr), "%H:%M", &ti);

  // 只有数值真的变了才重绘对应区块
  if (cur >= nStocks) cur = 0;
  if (cur != lastCur) { dirty = D_ALL; lastCur = cur; }
  if (nStocks > 0) {
    StockView& cv = stocks[cur];
    if (cv.price != lastPrice || cv.pct != lastPct) {
      dirty |= D_HEAD;
      lastPrice = cv.price;
      lastPct = cv.pct;
    }
  }
  if (tDay != lastDay || tPnl != lastPnl || tPosRatio != lastPos) {
    dirty |= D_STAT;
    lastDay = tDay; lastPnl = tPnl; lastPos = tPosRatio;
  }
  if (tAsset != lastAsset || strcmp(tsStr, lastTs) != 0) {
    dirty |= D_FOOT;
    lastAsset = tAsset;
    strncpy(lastTs, tsStr, sizeof(lastTs) - 1);
  }

  hasData = true;
  return true;
}

static bool isTradingTime() {
  time_t now = time(nullptr);
  struct tm ti;
  localtime_r(&now, &ti);
  if (ti.tm_wday == 0 || ti.tm_wday == 6) return false;
  int hm = ti.tm_hour * 100 + ti.tm_min;
  return (hm >= 930 && hm <= 1130) || (hm >= 1300 && hm <= 1500);
}

static bool parsePayload(char* s) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, s);
  if (err) { snprintf(lastErr, sizeof(lastErr), "%s", err.c_str()); return false; }

  JsonObject t = doc["total"];
  tAsset    = t["asset"]          | 0.0f;
  tCash     = t["cash"]           | 0.0f;
  tDay      = t["day"]            | 0.0f;
  tPnl      = t["pnl"]            | 0.0f;
  tPnlPct   = t["pnl_pct"]        | 0.0f;
  tAssetPct = t["asset_pct"]      | 0.0f;
  tPosRatio = t["position_ratio"] | 0.0f;

  const char* emo = doc["mood"]["emotion"] | "neutral";
  strncpy(emotion, emo, sizeof(emotion) - 1);
  tiltDeg = doc["mood"]["tilt"] | 0.0f;
  sway    = doc["mood"]["sway"] | 0.0f;

  // 姿态跟随：竖直舵机按 tilt 定位，水平舵机做一次短脉冲摆动
  if (s2Ok) {
    setTilt(500 + (int)(tiltDeg * 4.0f), 600);
  }
#if ENABLE_YAW
  if (s1Ok) {
    int spd = (int)(sway * 120.0f);
    if (spd > 40 || spd < -40) { setSway(spd); swayPulse = 1; swayUntil = millis() + 260; }
  }
#endif

  const char* ts = doc["ts"] | "--:--:--";
  size_t len = strlen(ts);
  if (len >= 8) strncpy(tsStr, ts + len - 8, 8);
  tsStr[8] = 0;

  int i = 0;
  JsonArray arr = doc["stocks"].as<JsonArray>();
  arrSize = arr.size();
  for (JsonVariant item : arr) {
    if (i >= 8) break;
    JsonObject s2 = item.as<JsonObject>();
    if (s2.isNull()) continue;
    StockView& v = stocks[i];
    strncpy(v.code, s2["code"] | "", sizeof(v.code) - 1);
    strncpy(v.name, s2["name"] | "", sizeof(v.name) - 1);
    v.price  = s2["price"]      | 0.0f;
    v.pct    = s2["pct"]        | 0.0f;
    v.pnl    = s2["pnl"]        | 0.0f;
    v.day    = s2["day"]        | 0.0f;
    v.prev   = s2["prev_close"] | 0.0f;
    v.weight = s2["weight"]     | 0.0f;
    v.change = s2["change"]     | 0.0f;
    v.watch  = s2["watch"]      | false;
    v.n = 0;
    for (JsonVariant p : s2["spark"].as<JsonArray>()) {
      if (v.n >= StockView::MAXP) break;
      v.spark[v.n++] = p.as<float>();
    }
    i++;
  }
  nStocks = i;
  if (cur >= nStocks) cur = 0;
  hasData = true;
  return true;
}

static void arcStrip(int cx, int cy, int r, int a0, int a1, int thick, uint16_t color) {
  for (int d = 0; d < thick; d++) {
    float px = 0, py = 0;
    bool first = true;
    for (int a = a0; a <= a1; a += 2) {
      float rad = a * 0.017453293f;
      float rr  = r + d;
      float x = cx + rr * cosf(rad);
      float y = cy + rr * sinf(rad);
      if (!first) gfx.drawLine(px, py, x, y, color);
      px = x; py = y; first = false;
    }
  }
}

static void drawFace(int x, int y, int w, int h, const char* emo) {
  int cx = x + w / 2;
  int ey = y + h * 36 / 100;
  int dx = 40, er = 23;
  bool blink = blinking;

  if (blink) {
    gfx.fillRect(cx - dx - er, ey - 4, er * 2, 8, C_WHITE);
    gfx.fillRect(cx + dx - er, ey - 4, er * 2, 8, C_WHITE);
  } else if (!strcmp(emo, "happy")) {
    arcStrip(cx - dx, ey + 8, er, 200, 340, 5, C_WHITE);
    arcStrip(cx + dx, ey + 8, er, 200, 340, 5, C_WHITE);
  } else if (!strcmp(emo, "sad")) {
    gfx.fillEllipse(cx - dx, ey + 6, er, er * 3 / 4, C_WHITE);
    gfx.fillEllipse(cx + dx, ey + 6, er, er * 3 / 4, C_WHITE);
    gfx.fillEllipse(cx - dx, ey + 6, er / 2, er / 3, C_BG);
    gfx.fillEllipse(cx + dx, ey + 6, er / 2, er / 3, C_BG);
  } else {
    gfx.fillCircle(cx - dx, ey, er, C_WHITE);
    gfx.fillCircle(cx + dx, ey, er, C_WHITE);
    gfx.fillCircle(cx - dx, ey, er / 2, C_BG);
    gfx.fillCircle(cx + dx, ey, er / 2, C_BG);
  }

  int my = y + h * 76 / 100;
  if (!strcmp(emo, "happy"))      arcStrip(cx, my - 12, 34, 25, 155, 5, C_WHITE);
  else if (!strcmp(emo, "sad"))   arcStrip(cx, my + 14, 34, 205, 335, 5, C_WHITE);
  else                            gfx.fillRect(cx - 22, my, 44, 6, C_WHITE);
}

static void drawSpark(int x0, int y0, int w, int h) {
  if (nStocks == 0) return;
  StockView& v = stocks[cur];
  if (v.n < 2) return;

  // 横向参考网格
  for (int k = 1; k < 4; k++) {
    int gy = y0 + h * k / 4;
    for (int x = x0; x < x0 + w; x += 6) gfx.drawFastHLine(x, gy, 2, C_PANEL);
  }

  float mn = v.spark[0], mx = v.spark[0];
  for (int i = 1; i < v.n; i++) {
    if (v.spark[i] < mn) mn = v.spark[i];
    if (v.spark[i] > mx) mx = v.spark[i];
  }
  if (v.prev > 0) {
    if (v.prev < mn) mn = v.prev;
    if (v.prev > mx) mx = v.prev;
  }
  if (mx - mn < 0.005f) { mn -= 0.005f; mx += 0.005f; }

  int baseY = (v.prev > 0) ? (int)(y0 + h - (v.prev - mn) / (mx - mn) * h) : (y0 + h);

  uint16_t col  = v.pct >= 0 ? C_RED : C_GREEN;
  uint16_t fill = v.pct >= 0 ? 0x3844 : 0x1A46;

  // 面积填充（到昨收基准）
  for (int i = 0; i + 1 < v.n; i++) {
    int xa = x0 + i * (w - 1) / (v.n - 1);
    int xb = x0 + (i + 1) * (w - 1) / (v.n - 1);
    float ya = y0 + h - (v.spark[i] - mn) / (mx - mn) * h;
    float yb = y0 + h - (v.spark[i + 1] - mn) / (mx - mn) * h;
    for (int x = xa; x <= xb; x++) {
      float t = (xb == xa) ? 0 : (float)(x - xa) / (xb - xa);
      int y = (int)(ya + (yb - ya) * t);
      if (y < baseY)      gfx.drawFastVLine(x, y, baseY - y, fill);
      else if (y > baseY) gfx.drawFastVLine(x, baseY, y - baseY, fill);
    }
  }

  // 昨收虚线
  if (v.prev > 0) {
    for (int x = x0; x < x0 + w; x += 6) gfx.drawFastHLine(x, baseY, 3, C_GREY);
  }

  // 折线
  float px = 0, py = 0;
  for (int i = 0; i < v.n; i++) {
    float x = x0 + (float)i / (v.n - 1) * (w - 1);
    float y = y0 + h - (v.spark[i] - mn) / (mx - mn) * h;
    if (i) { gfx.drawLine(px, py, x, y, col); gfx.drawLine(px, py + 1, x, y + 1, col); }
    px = x; py = y;
  }
  gfx.fillCircle((int)px, (int)py, 3, col);

  // 区间刻度
  char b[12];
  gfx.setFont(&fonts::Font0);
  gfx.setTextColor(C_GREY, C_CARD);
  gfx.setTextDatum(top_right);
  snprintf(b, sizeof(b), "%.2f", mx);
  gfx.drawString(b, x0 + w - 1, y0 + 1);
  gfx.setTextDatum(bottom_right);
  snprintf(b, sizeof(b), "%.2f", mn);
  gfx.drawString(b, x0 + w - 1, y0 + h - 1);
}

// 分区脏标记在上面已声明
static void render() {
  char buf[40];

  if (!hasData || nStocks == 0) {
    gfx.fillRect(0, 0, W, H, C_BG);
    gfx.fillRect(0, 0, W, 4, C_GREY);
    gfx.setTextDatum(top_right);
    gfx.setFont(&fonts::Font0);
    gfx.setTextColor(C_DIM, C_BG);
    gfx.drawString("--:--:--", W - 12, 9);

    gfx.fillRect(6, 50, W - 12, 130, C_CARD);
    gfx.drawRect(6, 50, W - 12, 130, C_PANEL);
    gfx.setTextDatum(middle_center);
    gfx.setFont(&fonts::efontCN_16);
    gfx.setTextColor(C_WHITE, C_CARD);
    gfx.drawString(apMode ? "配网模式" : "连接中", W / 2, 88);

    gfx.setFont(&fonts::efontCN_12);
    gfx.setTextColor(C_DIM, C_CARD);
    if (apMode) {
      gfx.drawString("手机连热点 StackChan-Setup", W / 2, 118);
      gfx.drawString("浏览器打开 192.168.4.1", W / 2, 138);
    } else {
      gfx.drawString(wifiSsid[0] ? wifiSsid : "尚未配置 WiFi", W / 2, 118);
      gfx.drawString(nHold == 0 && nWatch == 0 ? "请在配网页填写持仓" : "正在拉取行情…", W / 2, 138);
    }

    gfx.setFont(&fonts::Font0);
    gfx.setTextColor(C_DIM, C_CARD);
    snprintf(buf, sizeof(buf), "VM %d  S1 %d  S2 %d   %dx%d r%d",
             (int)vmOn, (int)s1Ok, (int)s2Ok, W, H, ROT);
    gfx.drawString(buf, W / 2, 162);
    dirty = 0;
    return;
  }

  StockView& v = stocks[cur];
  uint16_t pc = v.pct > 0 ? C_RED : (v.pct < 0 ? C_GREEN : C_GREY);

  if (dirty == D_ALL) gfx.fillRect(0, 0, W, H, C_BG);

  // ---- 顶部涨跌色条 ----
  if (dirty & D_STRIP) {
    gfx.fillRect(0, 0, W, 4, tDay >= 0 ? C_RED : C_GREEN);
  }

  // ---- 头部：代码 / 序号 / 价格 / 涨跌幅 ----
  if (dirty & D_HEAD) {
    gfx.fillRect(0, 4, W, 52, C_BG);

    gfx.setTextDatum(top_left);
    gfx.setFont(&fonts::efontCN_16);
    gfx.setTextColor(v.watch ? C_DIM : C_WHITE, C_BG);
    gfx.drawString(v.code, 12, 10);

    gfx.setFont(&fonts::Font0);
    gfx.setTextColor(C_DIM, C_BG);
    snprintf(buf, sizeof(buf), "%d/%d", cur + 1, nStocks);
    gfx.drawString(buf, 12, 33);

    gfx.setTextDatum(top_right);
    gfx.setFont(&fonts::Font4);
    gfx.setTextColor(pc, C_BG);
    snprintf(buf, sizeof(buf), "%.2f", v.price);
    gfx.drawString(buf, W - 12, 8);

    gfx.setFont(&fonts::Font2);
    gfx.setTextColor(pc, C_BG);
    snprintf(buf, sizeof(buf), "%+.2f%%", v.pct);
    gfx.drawString(buf, W - 12, 36);
  }

  // ---- 分时图卡片 ----
  if (dirty & D_CHART) {
    gfx.fillRect(6, 56, W - 12, 96, C_CARD);
    gfx.drawRect(6, 56, W - 12, 96, C_PANEL);
    drawSpark(13, 64, W - 26, 66);

    gfx.setFont(&fonts::Font0);
    gfx.setTextColor(C_GREY, C_CARD);
    gfx.setTextDatum(top_left);
    gfx.drawString("09:30", 13, 134);
    gfx.setTextDatum(top_center);
    gfx.drawString("11:30", 13 + (W - 26) / 2, 134);
    gfx.setTextDatum(top_right);
    gfx.drawString("15:00", W - 13, 134);
  }

  // ---- 三栏数据 ----
  if (dirty & D_STAT) {
    gfx.fillRect(0, 156, W, 50, C_BG);
    gfx.drawFastHLine(0, 156, W, C_PANEL);

    gfx.setTextDatum(top_left);
    gfx.setFont(&fonts::efontCN_12);
    gfx.setTextColor(C_DIM, C_BG);
    if (v.watch) {
      gfx.drawString("涨跌", 12, 161);
      gfx.drawString("涨幅", 118, 161);
    } else {
      gfx.drawString("当日", 12, 161);
      gfx.drawString("累计", 118, 161);
      gfx.drawString("仓位", 224, 161);
    }

    gfx.setFont(&fonts::Font4);
    if (v.watch) {
      gfx.setTextColor(v.change >= 0 ? C_RED : C_GREEN, C_BG);
      snprintf(buf, sizeof(buf), "%+.2f", v.change);
      gfx.drawString(buf, 12, 176);

      gfx.setTextColor(v.pct >= 0 ? C_RED : C_GREEN, C_BG);
      snprintf(buf, sizeof(buf), "%+.2f%%", v.pct);
      gfx.drawString(buf, 118, 176);

      gfx.setFont(&fonts::efontCN_12);
      gfx.setTextColor(C_DIM, C_BG);
      gfx.drawString("自选", 224, 180);
    } else {
      gfx.setTextColor(tDay >= 0 ? C_RED : C_GREEN, C_BG);
      snprintf(buf, sizeof(buf), "%+.0f", tDay);
      gfx.drawString(buf, 12, 176);

      gfx.setTextColor(tPnl >= 0 ? C_RED : C_GREEN, C_BG);
      snprintf(buf, sizeof(buf), "%+.0f", tPnl);
      gfx.drawString(buf, 118, 176);

      gfx.setTextColor(C_WHITE, C_BG);
      snprintf(buf, sizeof(buf), "%.0f%%", tPosRatio);
      gfx.drawString(buf, 224, 176);
    }
  }

  // ---- 底部 ----
  if (dirty & D_FOOT) {
    gfx.fillRect(0, 206, W, 34, C_BG);
    gfx.drawFastHLine(0, 206, W, C_PANEL);

    gfx.setFont(&fonts::efontCN_12);
    gfx.setTextDatum(top_left);
    gfx.setTextColor(C_DIM, C_BG);
    snprintf(buf, sizeof(buf), "总资产 %.0f   现金 %.0f", tAsset, tCash);
    gfx.drawString(buf, 12, 212);

    gfx.setFont(&fonts::Font0);
    gfx.setTextColor(vmOn && s1Ok && s2Ok ? C_GREEN : C_GREY, C_BG);
    snprintf(buf, sizeof(buf), "SRV %s", (vmOn && s1Ok && s2Ok) ? "OK" : "--");
    gfx.drawString(buf, 12, 227);

    gfx.setTextColor(C_DIM, C_BG);
    gfx.drawString(hasData ? tsStr : "--:--:--", 104, 227);

    gfx.setTextDatum(top_right);
    gfx.setTextColor(C_DIM, C_BG);
    if (!apMode && WiFi.status() == WL_CONNECTED) {
      gfx.drawString(WiFi.localIP().toString().c_str(), W - 12, 227);
    } else {
      snprintf(buf, sizeof(buf), "T%.0f S%.1f", tiltDeg, sway);
      gfx.drawString(buf, W - 12, 227);
    }
  }

  dirty = 0;
}

// ================= 配网 / 配置网页 =================
static void resetNetworkKeepHoldings();

static String cfgPage() {
  String h;
  h.reserve(7000);
  h += F("<!doctype html><html><head><meta charset='utf-8'>"
         "<meta name='viewport' content='width=device-width,initial-scale=1'>"
         "<title>StackChan 行情终端</title><style>"
         "body{font-family:-apple-system,system-ui,sans-serif;background:#0e1016;color:#e8e8ee;padding:18px;max-width:560px;margin:auto}"
         "h2{font-size:19px;margin:0 0 4px}h3{font-size:14px;color:#7f8ea8;margin:22px 0 6px;font-weight:600}"
         ".hint{color:#6b7690;font-size:12px;margin:0 0 12px;line-height:1.6}"
         "label{display:block;font-size:13px;color:#9aa6bb;margin:10px 0 5px}"
         "input{width:100%;box-sizing:border-box;padding:10px;background:#181c26;border:1px solid #2a3140;"
         "color:#e8e8ee;border-radius:8px;font-size:15px}"
         "input:focus{outline:0;border-color:#3b7ddd}"
         "table{width:100%;border-collapse:collapse}td{padding:3px 2px;vertical-align:middle}"
         "td input{padding:8px;font-size:14px}.c{width:34%}.n{width:24%}"
         "button{width:100%;padding:14px;margin:26px 0 10px;background:#2f6fdf;color:#fff;border:0;"
         "border-radius:10px;font-size:16px;font-weight:600}"
         ".st{background:#151924;border:1px solid #2a3140;border-radius:8px;padding:10px 12px;font-size:13px;color:#9aa6bb}"
         "</style></head><body>");
  h += F("<h2>StackChan 行情终端</h2>");
  h += "<div class='st'>";
  if (apMode) {
    h += F("配网模式 · 请先填写 WiFi");
  } else {
    h += F("已连接：");
    h += wifiSsid;
    h += F("  ");
    h += WiFi.localIP().toString();
  }
  h += "</div>";

  h += F("<form method='POST' action='/save'>");
  h += F("<h3>WiFi 网络</h3>");
  h += F("<label>WiFi 名称 (SSID)</label><input name='ssid' value='");
  h += wifiSsid;
  h += F("' placeholder='家里/公司 WiFi 名'>");
  h += F("<label>WiFi 密码</label><input name='pass' type='password' value='");
  h += wifiPass;
  h += F("' placeholder='留空表示开放网络'>");
  h += F("<p class='hint'>仅支持 2.4GHz 频段，ESP32 不支持 5GHz。</p>");

  h += F("<h3>账户</h3>");
  h += F("<label>可用现金（元）</label><input name='cash' inputmode='decimal' value='");
  h += String(cashAmt, 2);
  h += F("'>");

  h += F("<h3>持仓</h3><p class='hint'>股票代码填 6 位数字，如 600519。成本与数量留空则忽略该行。</p><table>");
  for (int i = 0; i < MAXS; i++) {
    bool has = i < nHold;
    h += F("<tr><td class='c'><input name='hc");  h += String(i);
    h += F("' value='");                          h += has ? String(holds[i].code) : "";
    h += F("' placeholder='代码'></td>");
    h += F("<td class='c'><input name='hcost");   h += String(i);
    h += F("' inputmode='decimal' value='");      h += has ? String(holds[i].cost, 4) : "";
    h += F("' placeholder='成本价'></td>");
    h += F("<td class='c'><input name='hq");      h += String(i);
    h += F("' inputmode='numeric' value='");      h += has ? String(holds[i].qty) : "";
    h += F("' placeholder='股数'></td></tr>");
  }
  h += F("</table>");

  h += F("<h3>自选（只看行情，不计盈亏）</h3><table>");
  for (int i = 0; i < MAXS; i++) {
    bool has = i < nWatch;
    h += F("<tr><td><input name='wc");  h += String(i);
    h += F("' value='");                h += has ? String(watchCodes[i]) : "";
    h += F("' placeholder='代码'></td></tr>");
  }
  h += F("</table>");

  h += F("<p class='hint'>持仓 + 自选合计最多 8 只。保存后设备自动重启。</p>");
  h += F("<button type='submit'>保存并重启</button></form>");

  h += F("<form method='POST' action='/resetwifi' style='margin-top:8px'>"
         "<button type='submit' style='background:#7a2626'>清除 WiFi 配置（保留持仓）</button></form>");
  h += F("<p class='hint'>清除后设备会重启并开启热点 StackChan-Setup，"
         "用手机连上它重新配网。也可以直接长按屏幕 3 秒达到同样效果。</p>");
  h += F("</body></html>");
  return h;
}

static void handleRoot() { web.send(200, "text/html; charset=utf-8", cfgPage()); }

static void handleResetWifi() {
  web.send(200, "text/html; charset=utf-8",
           "<meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
           "<body style='font-family:sans-serif;background:#0e1016;color:#e8e8ee;padding:40px;text-align:center'>"
           "<h3>WiFi 配置已清除</h3><p style='color:#6b7690'>设备重启后会开启热点 StackChan-Setup<br>"
           "用手机连上它，重新填写网络即可。</p></body>");
  delay(1500);
  resetNetworkKeepHoldings();
}

static void handleSave() {
  String ss = web.arg("ssid"); ss.trim();
  String pw = web.arg("pass");
  strncpy(wifiSsid, ss.c_str(), sizeof(wifiSsid) - 1);
  strncpy(wifiPass, pw.c_str(), sizeof(wifiPass) - 1);
  cashAmt = web.arg("cash").toFloat();

  nHold = nWatch = 0;
  for (int i = 0; i < MAXS; i++) {
    String c = web.arg("hc" + String(i)); c.trim();
    int q = web.arg("hq" + String(i)).toInt();
    if (!c.length() || q <= 0) continue;
    if (nHold + nWatch >= MAXS) break;
    strncpy(holds[nHold].code, c.c_str(), sizeof(holds[nHold].code) - 1);
    holds[nHold].cost = web.arg("hcost" + String(i)).toFloat();
    holds[nHold].qty  = q;
    nHold++;
  }
  for (int i = 0; i < MAXS; i++) {
    String c = web.arg("wc" + String(i)); c.trim();
    if (!c.length()) continue;
    if (nHold + nWatch >= MAXS) break;
    strncpy(watchCodes[nWatch], c.c_str(), sizeof(watchCodes[nWatch]) - 1);
    nWatch++;
  }
  saveCfg();

  web.send(200, "text/html; charset=utf-8",
           "<meta charset='utf-8'><body style='font-family:sans-serif;background:#0e1016;color:#e8e8ee;padding:40px;text-align:center'>"
           "<h3>配置已保存</h3><p style='color:#6b7690'>设备正在重启…</p></body>");
  delay(1200);
  ESP.restart();
}

// 清掉 WiFi 配置但保留持仓/自选/现金，然后重启进配网模式
static void resetNetworkKeepHoldings() {
  WiFi.disconnect(true);
  prefs.begin("sc", false);
  String s = prefs.getString("cfg", "");
  JsonDocument d;
  if (!deserializeJson(d, s)) {
    d["ssid"] = "";
    d["pass"] = "";
    String o;
    serializeJson(d, o);
    prefs.putString("cfg", o);
  } else {
    prefs.remove("cfg");
  }
  delay(120);
  ESP.restart();
}

static bool trySTA() {
  if (!wifiSsid[0]) return false;
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(wifiSsid, wifiPass);
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(200);
    M5.update();
    gfx.fillRect(0, 0, W, 4, C_GREY);
  }
  return WiFi.status() == WL_CONNECTED;
}

static void startAP() {
  apMode = true;
  WiFi.mode(WIFI_AP);
  WiFi.softAP("StackChan-Setup");
  dns.start(53, "*", WiFi.softAPIP());
}

void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);

  // 取"宽 > 高"的旋转角（这台机器是横装）
  int best = -1;
  for (int r = 0; r < 4; r++) {
    M5.Display.setRotation(r);
    if (M5.Display.width() > M5.Display.height()) { best = r; break; }
  }
  if (best < 0) best = 1;
  M5.Display.setRotation(best);
  ROT = best;

  W = M5.Display.width();
  H = M5.Display.height();

  M5.Display.setBrightness(90);
  M5.Display.fillScreen(TFT_BLACK);

  Serial.setRxBufferSize(8192);
  Serial.begin(115200);
  delay(50);
  Serial.println("BOOT 1 m5ok");

  Wire.begin(12, 11, 400000);                 // CoreS3 In_I2C: SDA=12, SCL=11（M5Unified 走自封装，Wire 需自行初始化）
  Wire.setTimeOut(50);
  delay(20);
  Serial.println("BOOT 1b wire ok");

  Serial1.begin(1000000, SERIAL_8N1, 7, 6);   // 注意：Arduino-ESP32 顺序是 (rxPin, txPin) → RX=G7, TX=G6
  delay(20);
  Serial.println("BOOT 2 uart1ok");

  vmOn = servoPowerOn();                       // 打开舵机供电
  Serial.printf("BOOT 3 vm=%d\n", (int)vmOn);
  delay(400);

  randomSeed(esp_random());
  nextBlink = millis() + 2000;

  if (vmOn) {
    delay(200);
    setTilt(500, 800);   // 归中位
  }

  loadCfg();
  Serial.printf("CFG hold=%d watch=%d cash=%.2f ssid='%s'\n", nHold, nWatch, cashAmt, wifiSsid);

  if (trySTA()) {
    Serial.printf("BOOT 5 wifi %s ip=%s\n", wifiSsid, WiFi.localIP().toString().c_str());
    configTime(8 * 3600, 0, "ntp.aliyun.com", "cn.pool.ntp.org");
  } else {
    Serial.println("BOOT 5 wifi fail -> AP mode");
    startAP();
    Serial.printf("AP ip=%s\n", WiFi.softAPIP().toString().c_str());
  }

  web.on("/", handleRoot);
  web.on("/save", HTTP_POST, handleSave);
  web.on("/resetwifi", HTTP_POST, handleResetWifi);
  web.onNotFound(handleRoot);
  web.begin();

  Serial.println("READY");
  Serial.println("BOOT 4 ready");
}

static unsigned long lastDraw = 0;
static unsigned long lastPing = 0;
static int           sparkIdx = 0;
static unsigned long sparkPause = 0;

void loop() {
  M5.update();

  bool needDraw = false;

  // ---- 网页服务（配网页，AP / 局域网都可访问）----
  if (apMode) dns.processNextRequest();
  web.handleClient();

  // ---- 行情：列表 3 秒一次 ----
  if (!apMode && WiFi.status() == WL_CONNECTED &&
      millis() - lastFetch > 3000 && cfgLoaded) {
    lastFetch = millis();
    if (computeAndFill()) fetchFails = 0;
    else if (++fetchFails > 3 && !hasData) dirty = D_ALL;
  }

  // ---- 分时：每次拉一只，一轮结束后停 30 秒 ----
  if (!apMode && WiFi.status() == WL_CONNECTED && nStocks > 0 && millis() > sparkPause) {
    if (sparkIdx < nStocks) {
      int si = sparkIdx;
      fetchSparkFor(stocks[si], fullCode(stocks[si].code));
      Serial.printf("SPARK %s n=%d\n", stocks[si].code, stocks[si].n);
      sparkIdx++;
      dirty |= D_CHART;
    } else {
      sparkIdx = 0;
      sparkPause = millis() + 30000;
    }
  }

  while (Serial.available()) {
    int c = Serial.read();
    if (c == '\n') {
      rxbuf[rxlen] = 0;
      if (rxlen > 20) {
        bool ok = parsePayload(rxbuf);
        if (ok) { Serial.printf("ACK n=%d s=%d\n", nStocks, (int)arrSize); needDraw = true; }
        else    Serial.printf("ERR %s\n", lastErr);
      }
      rxlen = 0;
    } else if (c != '\r') {
      if (rxlen < (int)sizeof(rxbuf) - 1) rxbuf[rxlen++] = (char)c;
      else rxlen = 0;
    }
  }

  // 眨眼动画已移除（画面上没有眼睛，只会造成无意义的整屏重绘）

  // 舵机探测（每 5 秒）
  if (millis() - lastPing > 5000) {
    bool a = scsPing(1);
    bool b = scsPing(2);
    if (a != s1Ok || b != s2Ok) { s1Ok = a; s2Ok = b; dirty |= D_FOOT; }
    lastPing = millis();
  }

  // 水平舵机脉冲收尾
  if (swayPulse && millis() > swayUntil) { setSway(0); swayPulse = 0; }

  // 触摸：短按切股票，长按 3 秒重置网络
  static bool held = false;
  static unsigned long heldAt = 0;
  static bool resetHinted = false;

  bool down = M5.Touch.getCount() > 0;
  if (down) {
    if (!held) { held = true; heldAt = millis(); resetHinted = false; }
    unsigned long ms = millis() - heldAt;
    if (ms > 3000) {
      resetNetworkKeepHoldings();          // 不返回
    } else if (ms > 1600 && !resetHinted) {
      resetHinted = true;
      gfx.fillRect(W / 2 - 96, H - 34, 192, 24, C_CARD);
      gfx.drawRect(W / 2 - 96, H - 34, 192, 24, C_RED);
      gfx.setFont(&fonts::efontCN_12);
      gfx.setTextDatum(middle_center);
      gfx.setTextColor(C_RED, C_CARD);
      gfx.drawString("继续按住 = 重置网络", W / 2, H - 22);
    }
  } else {
    if (held) {
      unsigned long ms = millis() - heldAt;
      if (ms > 60 && ms < 600 && nStocks > 1) {   // 短按
        cur = (cur + 1) % nStocks;
        dirty = D_ALL;
      }
      if (resetHinted) dirty = D_ALL;            // 抹掉提示条
    }
    held = false;
  }

  if (M5.BtnA.wasPressed() && nStocks > 1) {
    cur = (cur + 1) % nStocks;
    dirty = D_ALL;
  }

  if (needDraw) dirty = D_ALL;
  if (dirty) {
    render();
    lastDraw = millis();
  }
}
