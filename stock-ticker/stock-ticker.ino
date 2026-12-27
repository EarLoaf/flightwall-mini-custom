#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>

// ================= 1. USER CONFIGURATION =================
const char* ssid = "YOUR_WIFI_SSID";
const char* password = "YOUR_WIFI_PASSWORD";
const char* finnhubApiKey = "YOUR_FINNHUB_API_KEY";

// Customize your stock watchlist
const int NUM_STOCKS = 4;
const char* tickers[NUM_STOCKS] = {"AAPL", "GOOG", "MSFT", "NVDA"};

const unsigned long SWITCH_INTERVAL_MS = 10000;  // Switch stock every 10 seconds
// =========================================================

// Huidu HD-WF2 ESP32-S3 Pinout (Port X1)
#define WF2_R1_PIN   2
#define WF2_G1_PIN   6
#define WF2_B1_PIN   10
#define WF2_R2_PIN   3
#define WF2_G2_PIN   7
#define WF2_B2_PIN   11
#define WF2_A_PIN    39
#define WF2_B_PIN    38
#define WF2_C_PIN    37
#define WF2_D_PIN    36
#define WF2_E_PIN    21
#define WF2_LAT_PIN  33
#define WF2_OE_PIN   35
#define WF2_CLK_PIN  34

#define PANEL_RES_X 64
#define PANEL_RES_Y 64
#define PANEL_CHAIN 2

MatrixPanel_I2S_DMA *dma_display = nullptr;

#define MAX_POINTS 64

struct StockData {
  float price = 0.0;
  float change = 0.0;
  float percent = 0.0;
  float points[MAX_POINTS];
  int pointCount = 0;
  bool valid = false;
  bool hasChart = false;
};

StockData stocks[NUM_STOCKS];
int currentIdx = 0;
unsigned long lastSwitch = 0;
unsigned long lastRetryCheck = 0;
bool wifiActive = false;

void drawLoadingScreen(int index, const char* statusLine) {
  dma_display->fillScreen(0);
  dma_display->setTextSize(1);
  dma_display->setTextColor(dma_display->color565(255, 255, 255));
  dma_display->setCursor(12, 18);
  dma_display->printf("Loading %s (%d/%d)", tickers[index], index + 1, NUM_STOCKS);

  dma_display->setTextColor(dma_display->color565(130, 140, 160));
  dma_display->setCursor(12, 30);
  dma_display->print(statusLine);

  int barW = ((index + 1) * 104) / NUM_STOCKS;
  dma_display->drawRect(11, 44, 106, 6, dma_display->color565(70, 70, 85));
  dma_display->fillRect(12, 45, barW, 4, dma_display->color565(0, 220, 100));
}

bool fetchSingleQuote(int idx, WiFiClientSecure &client) {
  HTTPClient http;
  http.setTimeout(5000);
  String quoteUrl = String("https://finnhub.io") + "/api/v1/quote?symbol=" + String(tickers[idx]) + "&token=" + String(finnhubApiKey);

  if (http.begin(client, quoteUrl)) {
    if (http.GET() == 200) {
      JsonDocument doc;
      if (!deserializeJson(doc, http.getString())) {
        float c = doc["c"] | 0.0f;
        if (c > 0.0f) {
          stocks[idx].price = c;
          stocks[idx].change = doc["d"] | 0.0f;
          stocks[idx].percent = doc["dp"] | 0.0f;
          stocks[idx].valid = true;
          http.end();
          return true;
        }
      }
    }
    http.end();
  }
  return false;
}

bool fetchIntradayChart(int idx, WiFiClientSecure &client) {
  HTTPClient http;
  String host = String("https://query1") + ".finance.yahoo.com";
  String path = String("/v8/finance/chart/") + String(tickers[idx]) + "?interval=5m&range=1d&includePrePost=false";
  String url = host + path;

  http.setTimeout(5000);
  http.setUserAgent("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36");
  http.addHeader("Accept", "application/json");
  http.useHTTP10(true);

  bool success = false;
  if (http.begin(client, url)) {
    int code = http.GET();
    if (code == 200) {
      JsonDocument filter;
      filter["chart"]["result"][0]["indicators"]["quote"][0]["close"] = true;

      JsonDocument doc;
      DeserializationError err = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
      if (!err) {
        JsonArray closes = doc["chart"]["result"][0]["indicators"]["quote"][0]["close"];
        float temp[150];
        int count = 0;
        for (JsonVariant v : closes) {
          if (!v.isNull() && count < 150) {
            float val = v.as<float>();
            if (val > 0.0f) temp[count++] = val;
          }
        }

        if (count >= 15) {
          if (count <= MAX_POINTS) {
            for (int i = 0; i < count; i++) stocks[idx].points[i] = temp[i];
            stocks[idx].pointCount = count;
          } else {
            for (int i = 0; i < MAX_POINTS; i++) {
              int srcIdx = (i * (count - 1)) / (MAX_POINTS - 1);
              stocks[idx].points[i] = temp[srcIdx];
            }
            stocks[idx].pointCount = MAX_POINTS;
          }
          if (stocks[idx].valid && stocks[idx].price > 0.0f) {
            stocks[idx].points[stocks[idx].pointCount - 1] = stocks[idx].price;
          }
          stocks[idx].hasChart = true;
          success = true;
        }
      }
    }
    http.end();
  }
  return success;
}

bool allStocksComplete() {
  for (int i = 0; i < NUM_STOCKS; i++) {
    if (!stocks[i].valid || !stocks[i].hasChart) return false;
  }
  return true;
}

void fetchAllStocksInitial() {
  if (WiFi.status() != WL_CONNECTED) return;

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(5000);

  for (int i = 0; i < NUM_STOCKS; i++) {
    drawLoadingScreen(i, "Fetching quote...");
    fetchSingleQuote(i, client);

    drawLoadingScreen(i, "Fetching chart...");
    fetchIntradayChart(i, client);

    if (i < NUM_STOCKS - 1) {
      delay(2000);
    }
  }
}

void retryMissingStocksInBackground() {
  if (allStocksComplete()) {
    if (wifiActive) {
      WiFi.disconnect(true);
      wifiActive = false;
    }
    return;
  }

  if (WiFi.status() != WL_CONNECTED) {
    WiFi.reconnect();
    return;
  }

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(5000);

  // Retry one missing stock per cycle so the UI stays responsive
  for (int i = 0; i < NUM_STOCKS; i++) {
    if (!stocks[i].valid || !stocks[i].hasChart) {
      if (!stocks[i].valid) {
        fetchSingleQuote(i, client);
      }
      if (!stocks[i].hasChart) {
        if (fetchIntradayChart(i, client) && i == currentIdx) {
          drawConcept1(currentIdx);
        }
      }
      break; // Wait until next 6-second cycle before trying another ticker
    }
  }

  // Turn off Wi-Fi once every stock has both its quote and full chart
  if (allStocksComplete() && wifiActive) {
    WiFi.disconnect(true);
    wifiActive = false;
  }
}

void drawConcept1(int idx) {
  dma_display->fillScreen(0);
  StockData &s = stocks[idx];

  uint16_t white     = dma_display->color565(255, 255, 255);
  uint16_t dimGray   = dma_display->color565(65, 65, 75);
  uint16_t midGray   = dma_display->color565(130, 130, 140);
  uint16_t green     = dma_display->color565(0, 235, 95);
  uint16_t darkGreen = dma_display->color565(0, 42, 16);
  uint16_t red       = dma_display->color565(255, 50, 50);
  uint16_t darkRed   = dma_display->color565(48, 8, 8);

  if (!s.valid) {
    dma_display->setTextSize(1);
    dma_display->setTextColor(midGray);
    dma_display->setCursor(12, 28);
    dma_display->printf("Retrying %s...", tickers[idx]);
    return;
  }

  bool isUp = (s.change >= 0.0f);
  uint16_t trendColor = isUp ? green : red;
  uint16_t fillColor  = isUp ? darkGreen : darkRed;

  // ================= TOP HEADER BANNER (y = 0..16) =================
  dma_display->setTextSize(1);
  dma_display->setTextColor(white);
  dma_display->setCursor(2, 1);
  dma_display->print(tickers[idx]);

  // Watchlist dots under ticker
  for (int i = 0; i < NUM_STOCKS; i++) {
    uint16_t dotCol = (i == idx) ? white : dimGray;
    dma_display->fillCircle(3 + (i * 5), 12, 1, dotCol);
  }

  // Live Share Price (Top-Center)
  char priceBuf[16];
  if (s.price >= 1000.0f) {
    snprintf(priceBuf, sizeof(priceBuf), "$%.0f", s.price);
  } else {
    snprintf(priceBuf, sizeof(priceBuf), "$%.2f", s.price);
  }
  dma_display->setTextSize(1);
  dma_display->setTextColor(white);
  dma_display->setCursor(38, 5);
  dma_display->print(priceBuf);

  // Dollar & Percent Change stacked neatly (Top-Right)
  char amtBuf[16], pctBuf[16];
  snprintf(amtBuf, sizeof(amtBuf), "%s%.2f", isUp ? "+" : "", s.change);
  snprintf(pctBuf, sizeof(pctBuf), "%s%.2f%%", isUp ? "+" : "", s.percent);

  int amtX = 127 - (strlen(amtBuf) * 6);
  int pctX = 127 - (strlen(pctBuf) * 6);
  dma_display->setTextColor(trendColor);
  dma_display->setCursor(amtX, 1);
  dma_display->print(amtBuf);
  dma_display->setCursor(pctX, 9);
  dma_display->print(pctBuf);

  // Divider line below header
  dma_display->drawFastHLine(0, 17, 128, dma_display->color565(35, 35, 45));

  // ================= FULL-BLEED GRAPH CENTERPIECE (x = 0..127, y = 17..61) =================
  int chartTop = 18;
  int chartBottom = 61;
  int chartHeight = chartBottom - chartTop;
  int chartLeft = 0;
  int chartRight = 127;
  int chartWidth = chartRight - chartLeft;

  if (s.hasChart && s.pointCount >= 15) {
    float minVal = s.points[0];
    float maxVal = s.points[0];
    for (int i = 1; i < s.pointCount; i++) {
      if (s.points[i] < minVal) minVal = s.points[i];
      if (s.points[i] > maxVal) maxVal = s.points[i];
    }
    float span = maxVal - minVal;
    if (span < 0.02f) span = 0.02f;

    minVal -= span * 0.06f;
    maxVal += span * 0.06f;
    span = maxVal - minVal;

    // 1. Shaded area fill under the trend line
    for (int i = 0; i < s.pointCount - 1; i++) {
      int x1 = chartLeft + (i * chartWidth) / (s.pointCount - 1);
      int y1 = chartBottom - (int)(((s.points[i] - minVal) / span) * chartHeight);
      int x2 = chartLeft + ((i + 1) * chartWidth) / (s.pointCount - 1);
      int y2 = chartBottom - (int)(((s.points[i + 1] - minVal) / span) * chartHeight);

      for (int x = x1; x <= x2; x++) {
        float t = (x2 == x1) ? 0.0f : (float)(x - x1) / (float)(x2 - x1);
        int yInterp = y1 + (int)(t * (y2 - y1));
        if (yInterp < chartBottom) {
          dma_display->drawFastVLine(x, yInterp + 1, chartBottom - yInterp, fillColor);
        }
      }
    }

    // 2. Crisp Price Trend Line
    for (int i = 0; i < s.pointCount - 1; i++) {
      int x1 = chartLeft + (i * chartWidth) / (s.pointCount - 1);
      int y1 = chartBottom - (int)(((s.points[i] - minVal) / span) * chartHeight);
      int x2 = chartLeft + ((i + 1) * chartWidth) / (s.pointCount - 1);
      int y2 = chartBottom - (int)(((s.points[i + 1] - minVal) / span) * chartHeight);
      dma_display->drawLine(x1, y1, x2, y2, trendColor);
      }
  } else {
    dma_display->setTextSize(1);
    dma_display->setTextColor(dimGray);
    dma_display->setCursor(22, 35);
    dma_display->print("Loading chart...");
    }
  }

void updateBottomProgress() {
  unsigned long now = millis();
  float progress = (float)(now - lastSwitch) / (float)SWITCH_INTERVAL_MS;
  int barW = constrain((int)(progress * 128.0f), 0, 128);
  dma_display->drawFastHLine(0, 63, barW, dma_display->color565(90, 140, 255));
  }

void setup() {
  Serial.begin(115200);

  HUB75_I2S_CFG::i2s_pins _pins = {
    WF2_R1_PIN, WF2_G1_PIN, WF2_B1_PIN,
    WF2_R2_PIN, WF2_G2_PIN, WF2_B2_PIN,
    WF2_A_PIN, WF2_B_PIN, WF2_C_PIN, WF2_D_PIN, WF2_E_PIN,
    WF2_LAT_PIN, WF2_OE_PIN, WF2_CLK_PIN
  };

  HUB75_I2S_CFG mxconfig(PANEL_RES_X, PANEL_RES_Y, PANEL_CHAIN, _pins);
  mxconfig.clkphase = false;
  mxconfig.i2sspeed = HUB75_I2S_CFG::HZ_8M;
  mxconfig.latch_blanking = 2;

  dma_display = new MatrixPanel_I2S_DMA(mxconfig);
  dma_display->begin();
  dma_display->setBrightness8(65);
  dma_display->clearScreen();

  dma_display->setTextColor(dma_display->color565(255, 255, 255));
  dma_display->setCursor(10, 28);
  dma_display->print("Connecting WiFi...");

  WiFi.begin(ssid, password);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
  }
  wifiActive = true;

  fetchAllStocksInitial();

  // Only turn off Wi-Fi right away if all stocks succeeded on the first pass
  if (allStocksComplete()) {
    WiFi.disconnect(true);
    wifiActive = false;
  }

  lastSwitch = millis();
  lastRetryCheck = millis();
  drawConcept1(currentIdx);
  }

void loop() {
  unsigned long now = millis();

  // Keep retrying any missing chart every 6 seconds until all stocks are complete
  if (!allStocksComplete() && (now - lastRetryCheck >= 6000)) {
    retryMissingStocksInBackground();
    lastRetryCheck = millis();
    // Reset switch timer after a network retry so the bottom bar stays smooth
    lastSwitch = millis();
    }
    
  if (now - lastSwitch >= SWITCH_INTERVAL_MS) {
    currentIdx = (currentIdx + 1) % NUM_STOCKS;
    lastSwitch = now;
    drawConcept1(currentIdx);
    }
  updateBottomProgress();
  delay(40);
  }
