#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <WiFiManager.h>
#include <Wire.h>
#include <FastLED.h>
#include <SensirionI2cScd4x.h>
#include <LittleFS.h>
#include <WiFiUdp.h>
#include <NTPClient.h>
#include <time.h>
#include <ESP8266mDNS.h> //ESP8266_mDNS
#include <ArduinoOTA.h>

#define LED_PIN           D4
#define LED_COUNT         8

#define I2C_SDA_PIN       D2
#define I2C_SCL_PIN       D1

#define HISTORY_POINTS    144
#define SAMPLE_STORE_MS   600000UL
#define SENSOR_POLL_MS    10000UL
#define JSON_REFRESH_MS   10000UL

#define HISTORY_FILE      "/co2hist.csv"

unsigned long lastWifiCheck = 0;
const unsigned long WIFI_CHECK_INTERVAL = 30000; // каждые 30 секунд

CRGB leds[LED_COUNT];
SensirionI2cScd4x scd4x;
ESP8266WebServer server(80);
WiFiManager wm;
WiFiUDP ntpUDP;
const uint8_t BRIGHTNESS = 40;

enum SystemState {
  STATE_BOOTING,
  STATE_WIFI_PORTAL,
  STATE_WAITING_DATA,
  STATE_OK,
  STATE_HIGH_CO2,
  STATE_SENSOR_ERROR
};

struct HistoryPoint {
  uint32_t ts;
  uint16_t co2;
};

SystemState currentState = STATE_BOOTING;

uint16_t co2ppm = 0;
float temperature = 0;
float humidity = 0;
bool haveValidMeasurement = false;
bool sensorStarted = false;
bool timeValid = false;

HistoryPoint history[HISTORY_POINTS];
uint16_t historyCount = 0;
uint16_t historyIndex = 0;

unsigned long lastSensorPoll = 0;
unsigned long lastStoreTime = 0;
unsigned long lastAnimTick = 0;
bool blinkPhase = false;

String deviceName = "ESP8266-CO2";
String buildVersion = __DATE__ " " __TIME__;

String isoTime(uint32_t epoch) {
  if (epoch == 0) return "-";
  time_t t = epoch;
  struct tm *tmv = localtime(&t);
  if (!tmv) return "-";
  char buf[25];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
           tmv->tm_year + 1900, tmv->tm_mon + 1, tmv->tm_mday,
           tmv->tm_hour, tmv->tm_min, tmv->tm_sec);
  return String(buf);
}

String stateText(SystemState s) {
  switch (s) {
    case STATE_BOOTING: return "Загрузка";
    case STATE_WIFI_PORTAL: return "Точка доступа / портал настройки";
    case STATE_WAITING_DATA: return "Ожидание первых данных";
    case STATE_OK: return "Норма / измерение активно";
    case STATE_HIGH_CO2: return "Высокий CO2";
    case STATE_SENSOR_ERROR: return "Ошибка чтения датчика";
  }
  return "Неизвестно";
}

void pushHistory(uint32_t ts, uint16_t value) {
  history[historyIndex].ts = ts;
  history[historyIndex].co2 = value;
  historyIndex = (historyIndex + 1) % HISTORY_POINTS;
  if (historyCount < HISTORY_POINTS) historyCount++;
}

CRGB color(uint8_t r, uint8_t g, uint8_t b) {
  return CRGB(r, g, b);
}

CRGB wheel(uint8_t pos) {
  return CHSV(255 - pos, 255, 255);
}

void fillAll(uint8_t r, uint8_t g, uint8_t b) {
  fill_solid(leds, LED_COUNT, CRGB(r, g, b));
  FastLED.show();
}

void showAll() {
  FastLED.show();
}

CRGB co2ToColor(uint16_t ppm) {
  if (ppm <= 400) return CRGB(0, 255, 0);
  if (ppm >= 1999) return CRGB(255, 0, 0);

  float t = (ppm - 400) / 1599.0f;

  if (t < 0.5f) {
    float x = t / 0.5f;
    return CRGB((uint8_t)(255.0f * x), 255, 0);
  } else {
    float x = (t - 0.5f) / 0.5f;
    return CRGB(255, (uint8_t)(255.0f * (1.0f - x)), 0);
  }
}

void showCo2Solid(uint16_t ppm) {
  CRGB c = co2ToColor(ppm);
  fill_solid(leds, LED_COUNT, c);
  FastLED.show();

  //Serial.printf("ppm=%u RGB=%u,%u,%u\n", ppm, c.r, c.g, c.b);
}

void animateWaitingData() {
  if (millis() - lastAnimTick < 400) return;
  lastAnimTick = millis();
  blinkPhase = !blinkPhase;
  fill_solid(leds, LED_COUNT, blinkPhase ? CRGB(0, 90, 0) : CRGB::Black);
  FastLED.show();
}

void animateWifiPortal() {
  if (millis() - lastAnimTick < 40) return;
  lastAnimTick = millis();
  static uint8_t hue = 0;
  fill_rainbow(leds, LED_COUNT, hue++, 7);
  FastLED.show();
}

void animateHighCo2() {
  if (millis() - lastAnimTick < 25) return;
  lastAnimTick = millis();

  float phase = (millis() % 2000) / 2000.0f;
  float bright = 0.5f * (1.0f + sinf(phase * 2.0f * 3.1415926f - 1.5707963f));
  uint8_t r = (uint8_t)(255.0f * bright);

  fill_solid(leds, LED_COUNT, CRGB(r, 0, 0));
  FastLED.show();
}

void animateSensorError() {
  if (millis() - lastAnimTick < 350) return;
  lastAnimTick = millis();
  blinkPhase = !blinkPhase;
  fill_solid(leds, LED_COUNT, blinkPhase ? CRGB(180, 120, 0) : CRGB(180, 0, 0));
  FastLED.show();
}

void updateLeds() {
  switch (currentState) {
    case STATE_BOOTING:
    case STATE_WAITING_DATA:
      animateWaitingData();
      break;
    case STATE_WIFI_PORTAL:
      animateWifiPortal();
      break;
    case STATE_OK:
      //Serial.printf("STATE_OK co2=%u\n", co2ppm);
      showCo2Solid(co2ppm);
      break;
    case STATE_HIGH_CO2:
      animateHighCo2();
      break;
    case STATE_SENSOR_ERROR:
      animateSensorError();
      break;
  }
}

bool saveHistory() {
  File f = LittleFS.open(HISTORY_FILE, "w");
  if (!f) return false;

  for (uint16_t i = 0; i < historyCount; i++) {
    uint16_t idx = (historyIndex + HISTORY_POINTS - historyCount + i) % HISTORY_POINTS;
    f.print(history[idx].ts);
    f.print(",");
    f.print(history[idx].co2);
    f.print("\n");
  }
  f.close();
  return true;
}

bool loadHistory() {
  if (!LittleFS.exists(HISTORY_FILE)) return false;

  File f = LittleFS.open(HISTORY_FILE, "r");
  if (!f) return false;

  historyCount = 0;
  historyIndex = 0;

  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (!line.length()) continue;

    int comma = line.indexOf(',');
    if (comma <= 0) continue;

    uint32_t ts = (uint32_t) line.substring(0, comma).toInt();
    uint16_t value = (uint16_t) line.substring(comma + 1).toInt();

    pushHistory(ts, value);
  }

  f.close();
  return true;
}

uint32_t nowEpoch() {
  time_t now = time(nullptr);

  if (now > 1700000000) {
    timeValid = true;
    return (uint32_t)now;
  }

  timeValid = false;
  return 0;
}

void setupTime() {
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  setenv("TZ", "UZT-5", 1);   // Узбекистан UTC+5
  tzset();

  Serial.print("Waiting for NTP time");
  time_t now = time(nullptr);
  int retry = 0;
  while (now < 1700000000 && retry < 30) {
    delay(500);
    Serial.print(".");
    now = time(nullptr);
    retry++;
  }
  Serial.println();

  if (now >= 1700000000) {
    timeValid = true;
    Serial.print("Time synced: ");
    Serial.println(ctime(&now));
  } else {
    timeValid = false;
    Serial.println("NTP sync failed");
  }
}

String jsonEscape(String s) {
  s.replace("\\", "\\\\");
  s.replace("\"", "\\\"");
  s.replace("\n", "\\n");
  s.replace("\r", "");
  return s;
}

String buildHistoryJson() {
  String out = "[";
  for (uint16_t i = 0; i < historyCount; i++) {
    uint16_t idx = (historyIndex + HISTORY_POINTS - historyCount + i) % HISTORY_POINTS;
    if (i) out += ",";
    out += "{\"ts\":";
    out += String(history[idx].ts);
    out += ",\"time\":\"";
    out += jsonEscape(isoTime(history[idx].ts));
    out += "\",\"co2\":";
    out += String(history[idx].co2);
    out += "}";
  }
  out += "]";
  return out;
}

String buildGraphSvg() {
  const int w = 900, h = 260;
  const int ml = 50, mr = 10, mt = 10, mb = 30;

  uint16_t minV = 4000, maxV = 0;
  if (historyCount == 0) {
    minV = 400;
    maxV = 2000;
  } else {
    for (uint16_t i = 0; i < historyCount; i++) {
      uint16_t idx = (historyIndex + HISTORY_POINTS - historyCount + i) % HISTORY_POINTS;
      uint16_t v = history[idx].co2;
      if (v < minV) minV = v;
      if (v > maxV) maxV = v;
    }
    if (minV > 400) minV = 400;
    if (maxV < 2000) maxV = 2000;
  }

  if (maxV <= minV) maxV = minV + 1;

  String points;
  for (uint16_t i = 0; i < historyCount; i++) {
    uint16_t idx = (historyIndex + HISTORY_POINTS - historyCount + i) % HISTORY_POINTS;
    uint16_t v = history[idx].co2;
    float x = ml + (historyCount <= 1 ? 0 : (float)i * (w - ml - mr) / (historyCount - 1));
    float y = mt + (float)(maxV - v) * (h - mt - mb) / (maxV - minV);
    if (i) points += " ";
    points += String((int)x) + "," + String((int)y);
  }

  String svg;
  svg.reserve(6000);
  svg += "<svg viewBox='0 0 900 260' width='100%' height='260' xmlns='http://www.w3.org/2000/svg'>";
  svg += "<rect width='900' height='260' rx='12' fill='#101418'/>";
  svg += "<line x1='50' y1='230' x2='890' y2='230' stroke='#34414d'/>";
  svg += "<line x1='50' y1='10' x2='50' y2='230' stroke='#34414d'/>";

  for (int lvl = 400; lvl <= 2400; lvl += 400) {
    float y = mt + (float)(maxV - lvl) * (h - mt - mb) / (maxV - minV);
    if (y >= mt && y <= h - mb) {
      svg += "<line x1='50' y1='" + String((int)y) + "' x2='890' y2='" + String((int)y) + "' stroke='#22303c' stroke-dasharray='4 4'/>";
      svg += "<text x='5' y='" + String((int)y + 4) + "' fill='#9fb3c8' font-size='12'>" + String(lvl) + "</text>";
    }
  }

  if (historyCount > 1) {
    svg += "<polyline fill='none' stroke='#4ade80' stroke-width='3' points='" + points + "'/>";
  }

  if (2000 >= minV && 2000 <= maxV) {
    float y2000 = mt + (float)(maxV - 2000) * (h - mt - mb) / (maxV - minV);
    svg += "<line x1='50' y1='" + String((int)y2000) + "' x2='890' y2='" + String((int)y2000) + "' stroke='#ef4444' stroke-dasharray='6 4' opacity='0.8'/>";
    svg += "<text x='845' y='" + String((int)y2000 - 6) + "' fill='#ef4444' font-size='12'>2000</text>";
  }

  svg += "<text x='50' y='252' fill='#9fb3c8' font-size='12'>24ч назад</text>";
  svg += "<text x='840' y='252' fill='#9fb3c8' font-size='12'>сейчас</text>";
  svg += "</svg>";
  return svg;
}

String buildPage() {
  String html;
  html.reserve(26000);

  html += R"rawliteral(
<!doctype html>
<html lang="ru">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width,initial-scale=1">
  <title>ESP8266 CO2</title>
  <script src="https://cdn.jsdelivr.net/npm/chart.js"></script>
  <style>
    :root{
      --bg:#0b1220;
      --bg2:#111827;
      --card:#121a2b;
      --card2:#1b2436;
      --text:#ecf2ff;
      --muted:#9fb0c8;
      --border:#314055;
      --accent:#4ade80;
      --accentFill:rgba(74,222,128,.16);
      --danger:#ef4444;
      --btn:#243248;
      --btnHover:#2d3d58;
    }
    *{box-sizing:border-box}
    body{
      margin:0;
      font-family:Arial,Helvetica,sans-serif;
      color:var(--text);
      background:linear-gradient(180deg,var(--bg) 0%, var(--bg2) 100%);
    }
    .wrap{
      max-width:1180px;
      margin:0 auto;
      padding:20px;
    }
    h1{
      margin:0 0 18px;
      font-size:28px;
      font-weight:700;
    }
    .grid{
      display:grid;
      grid-template-columns:repeat(auto-fit,minmax(220px,1fr));
      gap:12px;
      margin-bottom:16px;
    }
    .card{
      background:rgba(18,26,43,.92);
      border:1px solid var(--border);
      border-radius:18px;
      padding:18px;
      box-shadow:0 8px 24px rgba(0,0,0,.22);
    }
    .label{
      color:var(--muted);
      font-size:13px;
      margin-bottom:10px;
    }
    .value{
      font-size:32px;
      font-weight:700;
      line-height:1.05;
      letter-spacing:.2px;
    }
    .value-sm{
      font-size:22px;
      font-weight:700;
      line-height:1.2;
    }
    .unit{
      font-size:18px;
      color:var(--muted);
      margin-left:6px;
    }
    .chartCard{
      margin-top:16px;
    }
    .chartBox{
      position:relative;
      width:100%;
      height:360px;
    }
    .row{
      display:flex;
      flex-wrap:wrap;
      gap:10px;
      align-items:center;
      margin-top:16px;
    }
    .btn, .linkbtn{
      display:inline-block;
      padding:10px 14px;
      border-radius:12px;
      border:1px solid #3a4a62;
      background:var(--btn);
      color:var(--text);
      text-decoration:none;
      font-size:14px;
      cursor:pointer;
    }
    .btn:hover, .linkbtn:hover{
      background:var(--btnHover);
    }
    .meta{
      margin-top:12px;
      color:var(--muted);
      font-size:13px;
    }
    .status-ok{color:#eafaf0}
    .status-warn{color:#ffd166}
    .status-bad{color:#ff7b7b}
    @media (max-width:700px){
      .wrap{padding:14px}
      h1{font-size:22px}
      .value{font-size:26px}
      .value-sm{font-size:19px}
      .chartBox{height:290px}
    }
  </style>
</head>
<body>
  <div class="wrap">
    <h1>CO2 монитор</h1>

    <div class="grid">
      <div class="card">
        <div class="label">CO2</div>
        <div class="value"><span id="co2">-</span><span class="unit">ppm</span></div>
      </div>

      <div class="card">
        <div class="label">Температура</div>
        <div class="value"><span id="temp">-</span><span class="unit">°C</span></div>
      </div>

      <div class="card">
        <div class="label">Влажность</div>
        <div class="value"><span id="hum">-</span><span class="unit">%</span></div>
      </div>

      <div class="card">
        <div class="label">Состояние</div>
        <div class="value-sm" id="state">-</div>
      </div>
    </div>

    <div class="card">
      <div class="label">Последнее измерение</div>
      <div class="value-sm" id="last">-</div>
    </div>

    <div class="card chartCard">
      <div class="value-sm" style="margin-bottom:12px">График за 24 часа</div>
      <div class="chartBox">
        <canvas id="co2Chart"></canvas>
      </div>

      <div class="row">
        <button class="btn" onclick="refreshData()">Обновить</button>
        <a class="linkbtn" href="/json" target="_blank" rel="noopener noreferrer">/json</a>
        <a class="linkbtn" href="/metrics" target="_blank" rel="noopener noreferrer">/metrics</a>
      </div>

      <div class="meta">
        AJAX обновление каждые )rawliteral";
  html += String(JSON_REFRESH_MS / 1000);
  html += R"rawliteral( сек, история хранится в LittleFS.
      </div>
    </div>
  </div>

  <script>
    let co2Chart = null;

    function fmtNum(v, digits) {
      const n = Number(v);
      if (!Number.isFinite(n)) return '-';
      return n.toFixed(digits);
    }

    function updateStatusView(text) {
      const el = document.getElementById('state');
      const s = String(text || '');
      el.textContent = s || '-';
      el.className = 'value-sm';
      const low = s.toLowerCase();
      if (low.includes('ошибка')) el.classList.add('status-bad');
      else if (low.includes('высок')) el.classList.add('status-warn');
      else el.classList.add('status-ok');
    }

    function buildChart(history) {
      const canvas = document.getElementById('co2Chart');
      if (!canvas) return;

      const safeHistory = Array.isArray(history) ? history : [];

      const labels = safeHistory.map(p => p.time || '-');
      const co2Data = safeHistory.map(p => {
        const n = Number(p.co2);
        return Number.isFinite(n) ? n : null;
      });

      if (co2Chart) {
        co2Chart.destroy();
        co2Chart = null;
      }

      const ctx = canvas.getContext('2d');

      co2Chart = new Chart(ctx, {
        type: 'line',
        data: {
          labels: labels,
          datasets: [
            {
              label: 'CO2',
              data: co2Data,
              borderColor: '#4ade80',
              backgroundColor: 'rgba(74,222,128,0.16)',
              borderWidth: 2,
              fill: true,
              tension: 0.25,
              pointRadius: 2.5,
              pointHoverRadius: 6,
              pointHitRadius: 16,
              spanGaps: false
            },
            {
              label: 'Порог 2000',
              data: labels.map(() => 2000),
              borderColor: 'rgba(239,68,68,0.85)',
              borderDash: [6,4],
              borderWidth: 1.5,
              fill: false,
              pointRadius: 0,
              pointHoverRadius: 0
            }
          ]
        },
        options: {
          responsive: true,
          maintainAspectRatio: false,
          animation: false,
          interaction: {
            mode: 'index',
            intersect: false
          },
          plugins: {
            legend: {
              labels: {
                color: '#cfe0f7',
                filter: function(item) {
                  return item.text !== 'Порог 2000';
                }
              }
            },
            tooltip: {
              backgroundColor: 'rgba(11,18,32,0.96)',
              titleColor: '#ecf2ff',
              bodyColor: '#ecf2ff',
              borderColor: '#314055',
              borderWidth: 1,
              displayColors: false,
              callbacks: {
                title: function(items) {
                  const i = items[0].dataIndex;
                  return labels[i] || '-';
                },
                label: function(context) {
                  if (context.datasetIndex !== 0) return null;
                  return 'CO2: ' + context.parsed.y + ' ppm';
                },
                afterLabel: function(context) {
                  if (context.datasetIndex !== 0) return null;
                  const i = context.dataIndex;
                  return 'Время: ' + (labels[i] || '-');
                }
              }
            }
          },
          scales: {
            x: {
              grid: {
                color: 'rgba(159,176,200,0.10)'
              },
              ticks: {
                color: '#9fb0c8',
                maxTicksLimit: 6,
                autoSkip: true,
                maxRotation: 0
              },
              title: {
                display: true,
                text: 'Время',
                color: '#cfe0f7'
              }
            },
            y: {
              suggestedMin: 400,
              suggestedMax: 2000,
              grid: {
                color: 'rgba(159,176,200,0.10)'
              },
              ticks: {
                color: '#9fb0c8'
              },
              title: {
                display: true,
                text: 'CO2, ppm',
                color: '#cfe0f7'
              }
            }
          }
        }
      });
    }

    async function refreshData() {
      try {
        const r = await fetch('/json', { cache: 'no-store' });
        if (!r.ok) throw new Error('HTTP ' + r.status);
        const j = await r.json();
        console.log('json', j);

        document.getElementById('co2').textContent =
          (j.co2 !== undefined && j.co2 !== null && Number.isFinite(Number(j.co2)))
            ? String(Number(j.co2))
            : '-';

        document.getElementById('temp').textContent =
          (j.temperature !== undefined && j.temperature !== null)
            ? fmtNum(j.temperature, 1)
            : '-';

        document.getElementById('hum').textContent =
          (j.humidity !== undefined && j.humidity !== null)
            ? fmtNum(j.humidity, 1)
            : '-';

        updateStatusView(j.state_text || '-');
        document.getElementById('last').textContent =
          j.last_measurement_time || j.now || '-';

        buildChart(j.history || []);
      } catch (e) {
        console.error('refreshData error', e);
      }
    }

    refreshData();
    setInterval(refreshData, )rawliteral";
  html += String(JSON_REFRESH_MS);
  html += R"rawliteral();
  </script>
</body>
</html>
)rawliteral";

  return html;
}

String buildJson() {
  uint32_t now = nowEpoch();

  String out;
  out.reserve(9000);

  out += "{";
  out += "\"device\":\"" + jsonEscape(deviceName) + "\",";
  out += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
  out += "\"wifi_ssid\":\"" + jsonEscape(WiFi.SSID()) + "\",";
  out += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  out += "\"uptime_ms\":" + String(millis()) + ",";
  out += "\"time_valid\":";
  out += (timeValid ? "true" : "false");
  out += ",";
  out += "\"now_epoch\":" + String(now) + ",";
  out += "\"now\":\"" + jsonEscape(isoTime(now)) + "\",";
  out += "\"co2\":" + String(co2ppm) + ",";
  out += "\"temperature\":" + String(temperature, 1) + ",";
  out += "\"humidity\":" + String(humidity, 1) + ",";
  out += "\"state\":" + String((int)currentState) + ",";
  out += "\"state_text\":\"" + jsonEscape(stateText(currentState)) + "\",";
  out += "\"have_valid_measurement\":";
  out += (haveValidMeasurement ? "true" : "false");
  out += ",";
  out += "\"last_measurement_time\":\"" + jsonEscape(isoTime(now)) + "\",";
  out += "\"history_count\":" + String(historyCount) + ",";
  out += "\"history\":" + buildHistoryJson();
  out += "}";

//   server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
//   server.sendHeader("Pragma", "no-cache");
//   server.sendHeader("Expires", "0");
//   server.send(200, "application/json; charset=utf-8", out);
// });
  return out;
  // server.send(200, "application/json; charset=utf-8", out);
};

String buildMetrics() {
  uint32_t nowTs = nowEpoch();
  String m;
  m.reserve(2500);

  m += "# HELP co2_ppm CO2 concentration in ppm\n";
  m += "# TYPE co2_ppm gauge\n";
  m += "co2_ppm " + String(co2ppm) + "\n";

  m += "# HELP temperature_c Temperature in celsius\n";
  m += "# TYPE temperature_c gauge\n";
  m += "temperature_c " + String(temperature, 2) + "\n";

  m += "# HELP humidity_percent Relative humidity percent\n";
  m += "# TYPE humidity_percent gauge\n";
  m += "humidity_percent " + String(humidity, 2) + "\n";

  m += "# HELP device_state Internal device state enum\n";
  m += "# TYPE device_state gauge\n";
  m += "device_state " + String((int)currentState) + "\n";

  m += "# HELP wifi_rssi_dbm WiFi signal RSSI dBm\n";
  m += "# TYPE wifi_rssi_dbm gauge\n";
  m += "wifi_rssi_dbm " + String(WiFi.RSSI()) + "\n";

  m += "# HELP history_points Number of stored history points\n";
  m += "# TYPE history_points gauge\n";
  m += "history_points " + String(historyCount) + "\n";

  m += "# HELP esp_uptime_ms Uptime in milliseconds\n";
  m += "# TYPE esp_uptime_ms counter\n";
  m += "esp_uptime_ms " + String(millis()) + "\n";

  m += "# HELP time_valid NTP/system time valid flag\n";
  m += "# TYPE time_valid gauge\n";
  m += "time_valid " + String(timeValid ? 1 : 0) + "\n";

  m += "# HELP time_epoch_seconds Current epoch time\n";
  m += "# TYPE time_epoch_seconds gauge\n";
  m += "time_epoch_seconds " + String(nowTs) + "\n";

  return m;
}

void handleRoot() {
  server.send(200, "text/html; charset=utf-8", buildPage());
}

void handleJson() {
  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
  server.send(200, "application/json; charset=utf-8", buildJson());
}

void handleMetrics() {
  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
  server.send(200, "text/plain; version=0.0.4; charset=utf-8", buildMetrics());
}

void setupWeb() {
  server.on("/", handleRoot);
  server.on("/json", handleJson);
  server.on("/metrics", handleMetrics);
  server.begin();
}

bool initSensor() {
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  scd4x.begin(Wire, 0x62);

  uint16_t error = 0;
  char errorMessage[256];

  scd4x.stopPeriodicMeasurement();
  delay(500);
  scd4x.wakeUp();
  delay(30);

  error = scd4x.startPeriodicMeasurement();
  if (error) {
    errorToString(error, errorMessage, sizeof errorMessage);
    Serial.print("startPeriodicMeasurement failed: ");
    Serial.println(errorMessage);
    return false;
  }

  sensorStarted = true;
  return true;
}

bool readSensor() {
  uint16_t error = 0;
  char errorMessage[256];
  bool dataReady = false;

  error = scd4x.getDataReadyStatus(dataReady);
  if (error) {
    errorToString(error, errorMessage, sizeof errorMessage);
    Serial.print("getDataReadyStatus failed: ");
    Serial.println(errorMessage);
    return false;
  }

  if (!dataReady) return true;

  uint16_t newCo2 = 0;
  float newTemp = 0.0f;
  float newHum = 0.0f;

  error = scd4x.readMeasurement(newCo2, newTemp, newHum);
  if (error) {
    errorToString(error, errorMessage, sizeof errorMessage);
    Serial.print("readMeasurement failed: ");
    Serial.println(errorMessage);
    return false;
  }

  if (newCo2 == 0) return false;

  co2ppm = newCo2;
  temperature = newTemp;
  humidity = newHum;
  haveValidMeasurement = true;

  uint32_t ts = nowEpoch();
  if (millis() - lastStoreTime >= SAMPLE_STORE_MS || historyCount == 0) {
    pushHistory(ts, co2ppm);
    saveHistory();
    lastStoreTime = millis();
  }

  if (co2ppm >= 2000) currentState = STATE_HIGH_CO2;
  else currentState = STATE_OK;

  Serial.printf("CO2=%u ppm, T=%.2f C, RH=%.2f %%\n", co2ppm, temperature, humidity);
  return true;
}

void setupWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.hostname("CO2Ball");
  wm.setConfigPortalBlocking(false);
  wm.setConfigPortalTimeout(180);

  wm.setConnectTimeout(15);       // попытка подключения 15 сек
  wm.setConfigPortalTimeout(60);  // AP открыта 60 сек, потом продолжаем
  wm.setConnectRetries(3);        // 3 попытки

  wm.setAPCallback([](WiFiManager *wmPtr) {
    Serial.println("WiFi portal started");
    currentState = STATE_WIFI_PORTAL;
  });

  bool ok = wm.autoConnect("CO2Ball");
  if (ok) {
    Serial.println("WiFi connected");
    Serial.println(WiFi.localIP());
  } else {
    currentState = STATE_WIFI_PORTAL;
    wm.startConfigPortal(deviceName.c_str());
  }
}

void setupOTA() {
  if (!MDNS.begin("co2ball")) {
    Serial.println("Error starting mDNS");
  } else {
    Serial.println("mDNS started");
  }
  ArduinoOTA.setHostname("co2ball");
  ArduinoOTA.setPassword("12345678");   // лучше потом поменять

  ArduinoOTA.onStart([]() {
    Serial.println("OTA Start");
    fill_solid(leds, LED_COUNT, CRGB(0, 0, 80));//fillAll(color(0, 0, 80));
    showAll();
  });

  ArduinoOTA.onEnd([]() {
    Serial.println("\nOTA End");
    fill_solid(leds, LED_COUNT, CRGB(0, 80, 0));//fillAll(color(0, 80, 0));
    showAll();
  });

  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    uint8_t b = map(progress, 0, total, 5, 80);
    fill_solid(leds, LED_COUNT, CRGB(0, 0, b));//fillAll(color(0, 0, b));
    showAll();
    Serial.printf("OTA Progress: %u%%\r", (progress * 100) / total);
  });

  ArduinoOTA.onError([](ota_error_t error) {
    Serial.printf("OTA Error[%u]\n", error);
    fill_solid(leds, LED_COUNT, CRGB(80, 0, 0));//fillAll(color(80, 0, 0));
    showAll();
  });

  ArduinoOTA.begin();
  Serial.println("OTA ready");
}

void setup() {
  Serial.begin(74880);
  delay(200);

  FastLED.addLeds<WS2812B, LED_PIN, GRB>(leds, LED_COUNT);
  FastLED.setBrightness(BRIGHTNESS);
  FastLED.clear(true);

  currentState = STATE_BOOTING;

  if (!LittleFS.begin()) {
    Serial.println("LittleFS mount failed");
  } else {
    loadHistory();
  }

  setupWifi();
  setupWeb();

  if (WiFi.status() == WL_CONNECTED) {
    setupTime();
    setupOTA();
  }

  if (initSensor()) {
    currentState = STATE_WAITING_DATA;
  } else {
    currentState = STATE_SENSOR_ERROR;
  }
}



void loop() {
  wm.process();
  server.handleClient();
  updateLeds();
  ArduinoOTA.handle();
  MDNS.update();
  static unsigned long lastNtpSync = 0;
  if (WiFi.status() == WL_CONNECTED && millis() - lastNtpSync > 3600000UL) {
    setupTime();
    lastNtpSync = millis();
  }

  if (sensorStarted && millis() - lastSensorPoll >= SENSOR_POLL_MS) {
    lastSensorPoll = millis();
    bool ok = readSensor();

    if (!ok) {
      if (!haveValidMeasurement) currentState = STATE_WAITING_DATA;
      else currentState = STATE_SENSOR_ERROR;
    } else if (!haveValidMeasurement) {
      currentState = STATE_WAITING_DATA;
    }
  }

  // if (millis() - lastWifiCheck > WIFI_CHECK_INTERVAL) {
  //   lastWifiCheck = millis();
    
  //   if (WiFi.status() != WL_CONNECTED) {
  //     Serial.println("WiFi потерян, переподключаюсь...");
  //     WiFi.disconnect();
  //     delay(1000);
  //     WiFi.begin(); // использует сохранённые SSID/пароль из flash
      
  //     int attempts = 0;
  //     while (WiFi.status() != WL_CONNECTED && attempts < 20) {
  //       delay(5000);
  //       Serial.print(".");
  //       attempts++;
  //     }
      
  //     if (WiFi.status() == WL_CONNECTED) {
  //       Serial.println("\nПодключено: " + WiFi.localIP().toString());
  //     } else {
  //       Serial.println("\nНе удалось переподключиться");
  //     }
  //   }
  // }
}