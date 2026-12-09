/*
 * ESP32-C3 SuperMini 自动感应翻转天气摆件 + 番茄钟 + 日程待办
 * -------------------------------------------------
 * 接线：
 *   OLED  SSD1306 0.96"  VCC->3V3  GND->GND  SDA->GPIO4  SCL->GPIO5
 *   DHT22                +->3V3    OUT->GPIO6   -->GND
 *   SG90                 橙(SIG)->GPIO7  红->5V  棕->GND
 * -------------------------------------------------
 * 页面（6 页，每 6 秒切换）：
 *   时钟 -> 天气 -> 室内 -> 状态 -> 番茄钟 -> 日程待办
 *   番茄钟运行/暂停时，页面固定在番茄钟页
 * -------------------------------------------------
 * 板载 BOOT 键（GPIO9）：
 *   短按：开始 / 暂停 / 继续番茄钟
 *   长按 1.2 秒：复位番茄钟
 *   注意：上电时不要按住 BOOT，否则会进入下载模式
 * -------------------------------------------------
 * 日程待办用手机浏览器管理：
 *   与电脑同一 WiFi，访问时钟页 / 待办页底部显示的 http://IP
 * -------------------------------------------------
 * 改 4 处：WIFI_SSID / WIFI_PASS / LAT,LON / CITY
 */

#include <Wire.h>
#include <U8g2lib.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <Preferences.h>
#include <time.h>
#include <DHT.h>
#include <ESP32Servo.h>

// ---------------- 引脚 ----------------
#define PIN_SDA    4
#define PIN_SCL    5
#define PIN_DHT    6
#define PIN_SERVO  7
#define PIN_BTN    9          // 板载 BOOT 键

// ---------------- 需要修改的参数 ----------------
const char* WIFI_SSID = "你的热点名称";
const char* WIFI_PASS = "你的热点密码";

const float LAT  = 30.5728;      // 成都
const float LON  = 104.0668;
const char* CITY = "成都";

// ---------------- 舵机翻转参数 ----------------
const int   COLD_ANGLE = 150;    // 凉
const int   HOT_ANGLE  = 30;     // 热
const float FLIP_HIGH  = 26.5;   // 升到 26.5 以上 -> 热
const float FLIP_LOW   = 25.5;   // 降到 25.5 以下 -> 凉

// ---------------- 时序 ----------------
const uint32_t PAGE_MS          = 6000;    // 页面轮播
const uint32_t DHT_MS           = 2500;    // DHT22 采样
const uint32_t WEATHER_MS       = 600000;  // 天气 10 分钟
const uint32_t WEATHER_RETRY_MS = 60000;   // 失败 1 分钟重试
const uint32_t DRAW_MS          = 100;     // 刷新率

// ---------------- 番茄钟参数 ----------------
const uint32_t WORK_MS      = 25UL * 60 * 1000;   // 工作 25 分钟
const uint32_t BREAK_MS     = 5UL * 60 * 1000;    // 短休 5 分钟
const uint32_t LONG_MS      = 15UL * 60 * 1000;   // 每 4 轮长休 15 分钟
const int      POMO_PAGES   = 6;

// ---------------- 待办参数 ----------------
#define MAX_TASKS 8
#define TASK_LEN  33          // 最多 8 个汉字（24 字节）+ 结束符

// ---------------- 对象 ----------------
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);
DHT dht(PIN_DHT, DHT22);
Servo servo;
WebServer server(80);
Preferences prefs;

// ---------------- 全局状态 ----------------
int      g_page       = 0;
uint32_t g_lastPage   = 0;
uint32_t g_lastDht    = 0;
uint32_t g_lastWeather= 0;
uint32_t g_lastDraw   = 0;
uint32_t g_lastWifi   = 0;

bool  g_timeOK    = false;
float g_outTemp   = NAN;
float g_outHum    = NAN;
int   g_outCode   = -1;
int   g_weatherCnt= 0;

float g_inTemp    = NAN;
float g_inHum     = NAN;
bool  g_dhtOK     = false;

bool g_servoHot   = false;
bool g_flipReady  = false;
int  g_servoAngle = -1;

bool g_weatherOK  = false;   // 最近一次天气是否成功（决定重试间隔）

// 待办
struct Task {
  char text[TASK_LEN];
  bool done;
};
Task g_tasks[MAX_TASKS];
int  g_taskCount = 0;

// 番茄钟
enum PomoState { POMO_IDLE, POMO_WORK, POMO_BREAK, POMO_PAUSED };
PomoState g_pomoState = POMO_IDLE;
bool      g_pomoIsWork = true;      // 暂停前处于工作段
uint32_t  g_pomoEnd    = 0;         // 当前阶段结束时刻
uint32_t  g_pomoRemain = WORK_MS;   // 暂停/空闲时的剩余
int       g_pomoCycle  = 0;         // 已完成的工作轮数
uint32_t  g_flashUntil = 0;         // “时间到”提示

// 按键
bool     g_btnPrev    = HIGH;
uint32_t g_btnDownAt  = 0;
bool     g_btnLongFired = false;

#define F_CN    u8g2_font_wqy12_t_gb2312
#define F_BIG   u8g2_font_fub20_tf
#define F_HUGE  u8g2_font_fub25_tf
#define F_SMALL u8g2_font_6x10_tf

// ---------------- 工具 ----------------
void drawCenter(int baseline, const char* s) {
  int w = u8g2.getUTF8Width(s);
  u8g2.drawUTF8((128 - w) / 2, baseline, s);
}

const char* weatherText(int code) {
  if (code == 0) return "晴";
  if (code == 1) return "基本晴";
  if (code == 2) return "多云";
  if (code == 3) return "阴";
  if (code == 45 || code == 48) return "雾";
  if (code >= 51 && code <= 57) return "毛毛雨";
  if (code >= 61 && code <= 67) return "雨";
  if (code >= 71 && code <= 77) return "雪";
  if (code >= 80 && code <= 82) return "阵雨";
  if (code >= 85 && code <= 86) return "阵雪";
  if (code >= 95) return "雷阵雨";
  return "未知";
}

String ipText() {
  if (WiFi.status() == WL_CONNECTED) return WiFi.localIP().toString();
  return String("未连接");
}

// ---------------- 待办存取 ----------------
void tasksLoad() {
  g_taskCount = 0;
  String s = prefs.getString("tasks", "");
  int start = 0;
  while (start < (int)s.length() && g_taskCount < MAX_TASKS) {
    int nl = s.indexOf('\n', start);
    if (nl < 0) nl = s.length();
    String line = s.substring(start, nl);
    int bar = line.indexOf('|');
    if (bar > 0) {
      g_tasks[g_taskCount].done = (line[0] == '1');
      String t = line.substring(bar + 1);
      strncpy(g_tasks[g_taskCount].text, t.c_str(), TASK_LEN - 1);
      g_tasks[g_taskCount].text[TASK_LEN - 1] = '\0';
      g_taskCount++;
    }
    start = nl + 1;
  }
}

void tasksSave() {
  String s;
  for (int i = 0; i < g_taskCount; i++) {
    s += g_tasks[i].done ? '1' : '0';
    s += '|';
    s += g_tasks[i].text;
    s += '\n';
  }
  prefs.putString("tasks", s);
}

void tasksAdd(const String& t) {
  if (g_taskCount >= MAX_TASKS) return;
  strncpy(g_tasks[g_taskCount].text, t.c_str(), TASK_LEN - 1);
  g_tasks[g_taskCount].text[TASK_LEN - 1] = '\0';
  g_tasks[g_taskCount].done = false;
  g_taskCount++;
  tasksSave();
}

void tasksToggle(int i) {
  if (i < 0 || i >= g_taskCount) return;
  g_tasks[i].done = !g_tasks[i].done;
  tasksSave();
}

void tasksDelete(int i) {
  if (i < 0 || i >= g_taskCount) return;
  for (int k = i; k < g_taskCount - 1; k++) g_tasks[k] = g_tasks[k + 1];
  g_taskCount--;
  tasksSave();
}

// ---------------- 番茄钟 ----------------
uint32_t pomoRemainMs() {
  if (g_pomoState == POMO_WORK || g_pomoState == POMO_BREAK) {
    int32_t d = (int32_t)(g_pomoEnd - millis());
    return d > 0 ? (uint32_t)d : 0;
  }
  if (g_pomoState == POMO_PAUSED) return g_pomoRemain;
  return WORK_MS;
}

const char* pomoStateText() {
  switch (g_pomoState) {
    case POMO_WORK:   return "工作中";
    case POMO_BREAK:  return "休息中";
    case POMO_PAUSED: return "已暂停";
    default:          return "待开始";
  }
}

void pomoStartWork() {
  g_pomoState = POMO_WORK;
  g_pomoEnd   = millis() + WORK_MS;
  g_pomoIsWork = true;
}

void pomoToggle() {
  if (g_pomoState == POMO_IDLE) {
    pomoStartWork();
  } else if (g_pomoState == POMO_WORK || g_pomoState == POMO_BREAK) {
    g_pomoRemain = pomoRemainMs();
    g_pomoIsWork = (g_pomoState == POMO_WORK);
    g_pomoState  = POMO_PAUSED;
  } else {   // PAUSED
    g_pomoEnd  = millis() + g_pomoRemain;
    g_pomoState = g_pomoIsWork ? POMO_WORK : POMO_BREAK;
  }
}

void pomoReset() {
  g_pomoState  = POMO_IDLE;
  g_pomoRemain = WORK_MS;
  g_pomoCycle  = 0;
  g_flashUntil = 0;
}

void pomoTick() {
  if (g_pomoState != POMO_WORK && g_pomoState != POMO_BREAK) return;
  if ((int32_t)(millis() - g_pomoEnd) < 0) return;

  g_flashUntil = millis() + 3000;
  if (g_pomoState == POMO_WORK) {
    g_pomoCycle++;
    uint32_t dur = (g_pomoCycle % 4 == 0) ? LONG_MS : BREAK_MS;
    g_pomoState = POMO_BREAK;
    g_pomoEnd   = millis() + dur;
  } else {
    g_pomoState = POMO_WORK;
    g_pomoEnd   = millis() + WORK_MS;
  }
}

// ---------------- 按键 ----------------
void buttonTask() {
  bool v = digitalRead(PIN_BTN);

  if (g_btnPrev == HIGH && v == LOW) {        // 按下
    g_btnDownAt    = millis();
    g_btnLongFired = false;
  }
  if (v == LOW && !g_btnLongFired && millis() - g_btnDownAt > 1200) {
    g_btnLongFired = true;
    pomoReset();
    Serial.println("[番茄钟] 复位");
  }
  if (g_btnPrev == LOW && v == HIGH) {        // 松开
    if (!g_btnLongFired) {
      pomoToggle();
      Serial.printf("[番茄钟] %s\n", pomoStateText());
    }
  }
  g_btnPrev = v;
}

// ---------------- 网页 ----------------
String esc(const String& s) {
  String o;
  for (int i = 0; i < (int)s.length(); i++) {
    char c = s[i];
    if (c == '&')      o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else               o += c;
  }
  return o;
}

String pageHtml() {
  String h;
  h += F("<!DOCTYPE html><html lang='zh-CN'><head><meta charset='utf-8'>");
  h += F("<meta name='viewport' content='width=device-width,initial-scale=1'>");
  h += F("<title>天气摆件</title><style>");
  h += F("body{font-family:sans-serif;max-width:520px;margin:16px auto;padding:0 12px;color:#222}");
  h += F("h2{font-size:17px;margin:22px 0 10px}ul{padding:0;margin:0}");
  h += F("li{list-style:none}.t{display:flex;justify-content:space-between;align-items:center;");
  h += F("border:1px solid #ddd;border-radius:8px;padding:10px 12px;margin:8px 0}");
  h += F("a{color:#0b5cad;text-decoration:none;margin-left:12px}");
  h += F("input[type=text]{padding:9px;width:62%;border:1px solid #ccc;border-radius:8px}");
  h += F("button{padding:9px 14px;border:0;background:#0b5cad;color:#fff;border-radius:8px}");
  h += F(".done{color:#999;text-decoration:line-through}.m{color:#666;font-size:14px}");
  h += F("</style></head><body>");
  h += F("<h1 style='font-size:20px'>天气摆件</h1>");

  // 番茄钟
  h += F("<h2>番茄钟</h2><p class='m'>状态：");
  h += pomoStateText();
  uint32_t rem = pomoRemainMs();
  char buf[16];
  snprintf(buf, sizeof(buf), " %02lu:%02lu", (unsigned long)(rem / 60000), (unsigned long)((rem / 1000) % 60));
  h += buf;
  snprintf(buf, sizeof(buf), "（第 %d 轮）", g_pomoCycle + 1);
  h += buf;
  h += F("</p><p><a href='/pomo?do=start'>开始/继续</a><a href='/pomo?do=pause'>暂停</a>");
  h += F("<a href='/pomo?do=reset'>复位</a><a href='/'>刷新</a></p>");

  // 待办
  h += F("<h2>日程待办</h2>");
  h += F("<form action='/add' method='post'><input type='text' name='t' maxlength='8' ");
  h += F("placeholder='输入待办（最多 8 字）'><button>添加</button></form><ul>");
  if (g_taskCount == 0) {
    h += F("<li class='m'>还没有待办，先添加一条。</li>");
  }
  for (int i = 0; i < g_taskCount; i++) {
    h += F("<li><div class='t'><span");
    if (g_tasks[i].done) h += F(" class='done'");
    h += ">";
    h += esc(String(g_tasks[i].text));
    h += F("</span><span><a href='/toggle?i=");
    h += i;
    h += F("'>");
    h += g_tasks[i].done ? "撤销" : "完成";
    h += F("</a><a href='/del?i=");
    h += i;
    h += F("'>删除</a></span></div></li>");
  }
  h += F("</ul><p class='m'>最多 8 条，重启后保留。</p></body></html>");
  return h;
}

void handleRoot() {
  server.send(200, "text/html; charset=utf-8", pageHtml());
}

void handleAdd() {
  String t = server.arg("t");
  t.trim();
  if (t.length() > 0) tasksAdd(t);
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleToggle() {
  tasksToggle(server.arg("i").toInt());
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleDel() {
  tasksDelete(server.arg("i").toInt());
  server.sendHeader("Location", "/");
  server.send(303);
}

void handlePomo() {
  String d = server.arg("do");
  if (d == "pause" && (g_pomoState == POMO_WORK || g_pomoState == POMO_BREAK)) {
    pomoToggle();
  } else if (d == "reset") {
    pomoReset();
  } else {   // start / 继续
    if (g_pomoState == POMO_IDLE || g_pomoState == POMO_PAUSED) pomoToggle();
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

// ---------------- 启动自检 ----------------
void splash() {
  u8g2.clearBuffer();
  u8g2.setFont(F_CN);
  drawCenter(16, "天气摆件");
  drawCenter(34, "湿气钟状态已连接失败");   // 中文字库自检
  u8g2.setFont(F_SMALL);
  drawCenter(52, "ESP32-C3  FontOK");
  u8g2.sendBuffer();
  delay(1800);
}

// ---------------- 天气 ----------------
float readField(const String& p, const String& key) {
  int i = p.lastIndexOf(key);          // 关键：lastIndexOf 跳过 current_units
  if (i < 0) return NAN;
  int c = p.indexOf(':', i + key.length());
  if (c < 0) return NAN;
  int e = c + 1;
  while (e < (int)p.length()) {
    char ch = p[e];
    if ((ch >= '0' && ch <= '9') || ch == '-' || ch == '+' || ch == '.') e++;
    else break;
  }
  if (e == c + 1) return NAN;
  return p.substring(c + 1, e).toFloat();
}

bool fetchWeather() {
  String url = "http://api.open-meteo.com/v1/forecast?latitude=";
  url += String(LAT, 4);
  url += "&longitude=";
  url += String(LON, 4);
  url += "&current=temperature_2m,relative_humidity_2m,weather_code";
  url += "&timezone=Asia%2FShanghai";

  HTTPClient http;
  http.setConnectTimeout(6000);
  http.setTimeout(6000);

  if (!http.begin(url)) {
    Serial.println("[天气] begin 失败");
    return false;
  }
  int code = http.GET();
  if (code != 200) {
    Serial.printf("[天气] HTTP %d\n", code);
    http.end();
    return false;
  }
  String payload = http.getString();
  http.end();

  float t  = readField(payload, "\"temperature_2m\"");
  float h  = readField(payload, "\"relative_humidity_2m\"");
  float wc = readField(payload, "\"weather_code\"");

  if (isnan(t) || isnan(h) || isnan(wc)) {
    Serial.println("[天气] 解析失败");
    Serial.println(payload);
    return false;
  }

  g_outTemp = t;
  g_outHum  = h;
  g_outCode = (int)wc;
  g_weatherCnt++;
  Serial.printf("[天气] %.1fC, %.0f%%, code=%d\n", t, h, g_outCode);
  return true;
}

void weatherTask(uint32_t now) {
  static bool first = true;
  if (WiFi.status() != WL_CONNECTED) return;

  uint32_t interval = first ? 3000
                     : (g_weatherOK ? WEATHER_MS : WEATHER_RETRY_MS);
  if (now - g_lastWeather < interval) return;

  g_lastWeather = now;
  g_weatherOK = fetchWeather();
  first = false;
}

// ---------------- DHT22 ----------------
void dhtTask(uint32_t now) {
  if (now - g_lastDht < DHT_MS) return;
  g_lastDht = now;

  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (isnan(t) || isnan(h)) {
    g_dhtOK = false;
    Serial.println("[DHT] 读取失败");
  } else {
    g_dhtOK  = true;
    g_inTemp = t;
    g_inHum  = h;
    Serial.printf("[DHT] %.1fC, %.0f%%\n", t, h);
  }
}

// ---------------- 时间 ----------------
void timeTask(uint32_t now) {
  (void)now;
  struct tm t;
  if (getLocalTime(&t, 0) && t.tm_year >= 124) g_timeOK = true;
}

// ---------------- WiFi ----------------
void wifiTask(uint32_t now) {
  if (now - g_lastWifi < 10000) return;
  g_lastWifi = now;

  if (WiFi.status() == WL_CONNECTED) return;

  Serial.println("[WiFi] 未连接，重试...");
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  if (!g_timeOK) {
    configTime(8 * 3600, 0, "ntp.aliyun.com", "cn.pool.ntp.org", "pool.ntp.org");
  }
}

// ---------------- 舵机 ----------------
void moveServoTo(int angle) {
  if (angle == g_servoAngle) return;
  servo.setPeriodHertz(50);
  servo.attach(PIN_SERVO, 500, 2400);
  servo.write(angle);
  delay(600);
  servo.detach();
  g_servoAngle = angle;
  Serial.printf("[舵机] 转到 %d 度\n", angle);
}

void flipTask(uint32_t now) {
  static uint32_t last = 0;
  if (now - last < 1000) return;
  last = now;

  // 优先用室外天气温度；想让室内温度控制翻转，改成 g_inTemp
  float t = !isnan(g_outTemp) ? g_outTemp : g_inTemp;
  if (isnan(t)) return;

  if (!g_flipReady) {
    g_flipReady = true;
    g_servoHot  = (t >= FLIP_HIGH);
    moveServoTo(g_servoHot ? HOT_ANGLE : COLD_ANGLE);
    return;
  }
  if (!g_servoHot && t >= FLIP_HIGH) {
    g_servoHot = true;
    moveServoTo(HOT_ANGLE);
  } else if (g_servoHot && t <= FLIP_LOW) {
    g_servoHot = false;
    moveServoTo(COLD_ANGLE);
  }
}

// ---------------- 页面绘制 ----------------
void drawClockPage() {
  struct tm t;
  u8g2.setFont(F_CN);

  if (!getLocalTime(&t, 5) || t.tm_year < 124) {
    drawCenter(24, "正在对时");
    drawCenter(44, "请连接 WiFi");
    return;
  }

  char b[32];
  strftime(b, sizeof(b), "%Y-%m-%d", &t);
  u8g2.drawUTF8(2, 12, b);

  static const char* W[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
  int w = u8g2.getUTF8Width(W[t.tm_wday]);
  u8g2.drawUTF8(126 - w, 12, W[t.tm_wday]);

  strftime(b, sizeof(b), "%H:%M", &t);
  u8g2.setFont(F_HUGE);
  w = u8g2.getUTF8Width(b);
  u8g2.drawUTF8((128 - w) / 2, 46, b);

  u8g2.setFont(F_SMALL);
  if (WiFi.status() == WL_CONNECTED) {
    String s = "IP " + WiFi.localIP().toString();
    drawCenter(62, s.c_str());
  } else {
    u8g2.setFont(F_CN);
    drawCenter(62, "WiFi 未连接");
  }
}

void drawWeatherPage() {
  u8g2.setFont(F_CN);
  u8g2.drawUTF8(2, 12, "成都天气");

  if (isnan(g_outTemp)) {
    drawCenter(40, "获取中...");
    return;
  }

  char b[32];
  snprintf(b, sizeof(b), "%.1fC", g_outTemp);
  u8g2.setFont(F_BIG);
  int w = u8g2.getUTF8Width(b);
  u8g2.drawUTF8((128 - w) / 2, 38, b);

  u8g2.setFont(F_CN);
  snprintf(b, sizeof(b), "湿度 %.0f%%", g_outHum);
  w = u8g2.getUTF8Width(b);
  u8g2.drawUTF8((128 - w) / 2, 52, b);

  drawCenter(63, weatherText(g_outCode));
}

void drawIndoorPage() {
  u8g2.setFont(F_CN);
  u8g2.drawUTF8(2, 12, "室内温湿度");

  if (!g_dhtOK) {
    drawCenter(34, "读取失败");
    drawCenter(50, "检查 GPIO6");
    return;
  }

  char b[32];
  snprintf(b, sizeof(b), "%.1fC", g_inTemp);
  u8g2.setFont(F_BIG);
  int w = u8g2.getUTF8Width(b);
  u8g2.drawUTF8((128 - w) / 2, 38, b);

  u8g2.setFont(F_CN);
  snprintf(b, sizeof(b), "湿度 %.0f%%", g_inHum);
  w = u8g2.getUTF8Width(b);
  u8g2.drawUTF8((128 - w) / 2, 52, b);

  drawCenter(63, "正常");
}

void drawStatusPage() {
  u8g2.setFont(F_CN);
  u8g2.drawUTF8(2, 12, "系统状态");

  bool wifiOK = (WiFi.status() == WL_CONNECTED);
  u8g2.drawUTF8(2, 26, wifiOK ? "WiFi 已连接" : "WiFi 未连接");

  u8g2.setFont(F_SMALL);
  u8g2.drawUTF8(2, 38, wifiOK ? WiFi.localIP().toString().c_str() : "--");

  u8g2.setFont(F_CN);
  u8g2.drawUTF8(2, 50, g_dhtOK ? "DHT 正常" : "DHT 失败");

  if (!g_flipReady) {
    u8g2.drawUTF8(2, 62, "舵机 等待");
  } else {
    char b[24];
    snprintf(b, sizeof(b), "舵机 %s", g_servoHot ? "热" : "凉");
    u8g2.drawUTF8(2, 62, b);
  }
}

void drawPomoPage() {
  u8g2.setFont(F_CN);
  u8g2.drawUTF8(2, 12, "番茄钟");

  const char* st = pomoStateText();
  int w = u8g2.getUTF8Width(st);
  u8g2.drawUTF8(126 - w, 12, st);

  uint32_t rem = pomoRemainMs();
  char b[16];
  snprintf(b, sizeof(b), "%02lu:%02lu",
           (unsigned long)(rem / 60000), (unsigned long)((rem / 1000) % 60));
  u8g2.setFont(F_HUGE);
  w = u8g2.getUTF8Width(b);
  u8g2.drawUTF8((128 - w) / 2, 44, b);

  u8g2.setFont(F_CN);
  if (millis() < g_flashUntil) {
    drawCenter(62, "时间到");
  } else if (g_pomoState == POMO_IDLE) {
    drawCenter(62, "按 BOOT 开始");
  } else if (g_pomoState == POMO_PAUSED) {
    drawCenter(62, "按 BOOT 继续");
  } else {
    snprintf(b, sizeof(b), "第 %d 轮", g_pomoCycle + 1);
    u8g2.drawUTF8(2, 62, b);
    u8g2.setFont(F_SMALL);
    const char* tip = "BOOT 暂停";
    w = u8g2.getUTF8Width(tip);
    u8g2.drawUTF8(126 - w, 62, tip);
  }
}

void drawTasksPage() {
  u8g2.setFont(F_CN);
  u8g2.drawUTF8(2, 12, "日程待办");

  // 右上方显示进度
  char cnt[16];
  snprintf(cnt, sizeof(cnt), "%d/%d", g_taskCount, MAX_TASKS);
  int w = u8g2.getUTF8Width(cnt);
  u8g2.drawUTF8(126 - w, 12, cnt);

  if (g_taskCount == 0) {
    u8g2.setFont(F_SMALL);
    drawCenter(34, "手机浏览器打开");
    drawCenter(48, ipText().c_str());
    u8g2.setFont(F_CN);
    drawCenter(62, "添加待办");
    return;
  }

  // 每 4 秒滚动一条
  static uint32_t lastScroll = 0;
  static int scroll = 0;
  if (g_taskCount > 3 && millis() - lastScroll > 4000) {
    lastScroll = millis();
    scroll = (scroll + 1) % g_taskCount;
  }
  if (scroll >= g_taskCount) scroll = 0;

  for (int row = 0; row < 3; row++) {
    int i = (scroll + row) % g_taskCount;
    int y = 27 + row * 14;
    if (g_tasks[i].done) {
      u8g2.drawUTF8(2, y, "[x]");
    } else {
      u8g2.drawUTF8(2, y, "[ ]");
    }
    u8g2.drawUTF8(30, y, g_tasks[i].text);
  }

  u8g2.setFont(F_SMALL);
  String s = "http://" + ipText();
  w = u8g2.getUTF8Width(s.c_str());
  u8g2.drawUTF8(126 - w, 63, s.c_str());
}

void drawPage() {
  u8g2.clearBuffer();
  switch (g_page) {
    case 0: drawClockPage();   break;
    case 1: drawWeatherPage(); break;
    case 2: drawIndoorPage();  break;
    case 3: drawStatusPage();  break;
    case 4: drawPomoPage();    break;
    default: drawTasksPage();  break;
  }
  u8g2.sendBuffer();
}

void pageTask(uint32_t now) {
  // 番茄钟运行/暂停时固定在番茄钟页
  if (g_pomoState != POMO_IDLE) {
    g_page = 4;
    g_lastPage = now;
    return;
  }
  if (now - g_lastPage >= PAGE_MS) {
    g_lastPage = now;
    g_page = (g_page + 1) % POMO_PAGES;
  }
}

// ---------------- setup ----------------
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println("===== 天气摆件启动 =====");

  pinMode(PIN_BTN, INPUT_PULLUP);

  Wire.begin(PIN_SDA, PIN_SCL, 400000);
  u8g2.setI2CAddress(0x3C << 1);
  u8g2.begin();
  u8g2.setBusClock(400000);

  dht.begin();
  ESP32PWM::allocateTimer(0);
  servo.setPeriodHertz(50);

  prefs.begin("ornament", false);
  tasksLoad();

  splash();

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  configTime(8 * 3600, 0, "ntp.aliyun.com", "cn.pool.ntp.org", "pool.ntp.org");

  server.on("/", handleRoot);
  server.on("/add", HTTP_POST, handleAdd);
  server.on("/toggle", handleToggle);
  server.on("/del", handleDel);
  server.on("/pomo", handlePomo);
  server.begin();

  g_lastPage    = millis();
  g_lastDht     = millis();
  g_lastWeather = millis();
  g_lastWifi    = millis();
}

// ---------------- loop ----------------
void loop() {
  uint32_t now = millis();

  server.handleClient();
  buttonTask();
  pomoTick();

  wifiTask(now);
  timeTask(now);
  dhtTask(now);
  weatherTask(now);
  flipTask(now);
  pageTask(now);

  if (now - g_lastDraw >= DRAW_MS) {
    g_lastDraw = now;
    drawPage();
  }
}
