/*
 * ESP32-C3 SuperMini 自动感应翻转天气摆件
 * -------------------------------------------------
 * 接线：
 *   OLED  SSD1306 0.96"  VCC->3V3  GND->GND  SDA->GPIO4  SCL->GPIO5
 *   DHT22                +->3V3    OUT->GPIO6   -->GND
 *   SG90                 橙(SIG)->GPIO7  红->5V  棕->GND
 * -------------------------------------------------
 * 改 4 处：WIFI_SSID / WIFI_PASS / LAT,LON / CITY
 * 若舵机转动时板子复位，请改外部 5V 供电（代码不用改）
 */

#include <Wire.h>
#include <U8g2lib.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <time.h>
#include <DHT.h>
#include <ESP32Servo.h>

// ---------------- 引脚 ----------------
#define PIN_SDA    4
#define PIN_SCL    5
#define PIN_DHT    6
#define PIN_SERVO  7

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

// ---------------- 对象 ----------------
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);
DHT dht(PIN_DHT, DHT22);
Servo servo;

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

void drawPage() {
  u8g2.clearBuffer();
  switch (g_page) {
    case 0: drawClockPage();  break;
    case 1: drawWeatherPage();break;
    case 2: drawIndoorPage(); break;
    default: drawStatusPage();break;
  }
  u8g2.sendBuffer();
}

void pageTask(uint32_t now) {
  if (now - g_lastPage >= PAGE_MS) {
    g_lastPage = now;
    g_page = (g_page + 1) % 4;
  }
}

// ---------------- setup ----------------
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println("===== 天气摆件启动 =====");

  Wire.begin(PIN_SDA, PIN_SCL, 400000);
  u8g2.setI2CAddress(0x3C << 1);
  u8g2.begin();
  u8g2.setBusClock(400000);

  dht.begin();
  ESP32PWM::allocateTimer(0);
  servo.setPeriodHertz(50);

  splash();

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  configTime(8 * 3600, 0, "ntp.aliyun.com", "cn.pool.ntp.org", "pool.ntp.org");

  g_lastPage    = millis();
  g_lastDht     = millis();
  g_lastWeather = millis();
  g_lastWifi    = millis();
}

// ---------------- loop ----------------
void loop() {
  uint32_t now = millis();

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
