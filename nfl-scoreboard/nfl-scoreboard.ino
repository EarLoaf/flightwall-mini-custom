#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include <Adafruit_GFX.h>
// Unzips PNG logos using code already in the ESP32's ROM
#if __has_include(<rom/miniz.h>)
#include <rom/miniz.h>  // Arduino core 2.x
#else
#include <miniz.h>      // Arduino core 3.x
#endif
#include <time.h>

// ================= 1. USER CONFIGURATION =================
const char *ssid = "YOUR_WIFI_SSID";
const char *password = "YOUR_WIFI_PASSWORD";

// Add any NFL team abbreviations you want to track (e.g., KC, BUF, SF, PHI, DAL, DET, BAL, MIN)
const int NUM_TRACKED = 4;
const char *trackedTeams[NUM_TRACKED] = { "ARI", "TB", "NYJ", "PHI"};

const unsigned long SWITCH_INTERVAL_MS = 8000;  // Rotate active games every 8 seconds
const unsigned long FETCH_INTERVAL_MS = 30000;  // Refresh live game stats every 30 seconds

// Time zone for kickoff times (this is US Central)
#define TIME_ZONE "CST6CDT,M3.2.0,M11.1.0"
// =========================================================

// Huidu HD-WF2 ESP32-S3 Pinout (Port X1)
#define WF2_R1_PIN 2
#define WF2_G1_PIN 6
#define WF2_B1_PIN 10
#define WF2_R2_PIN 3
#define WF2_G2_PIN 7
#define WF2_B2_PIN 11
#define WF2_A_PIN 39
#define WF2_B_PIN 38
#define WF2_C_PIN 37
#define WF2_D_PIN 36
#define WF2_E_PIN 21
#define WF2_LAT_PIN 33
#define WF2_OE_PIN 35
#define WF2_CLK_PIN 34

#define PANEL_RES_X 64
#define PANEL_RES_Y 64
#define PANEL_CHAIN 2

#define MAX_GAMES 16
#define LOGO_SIZE 36    // on-screen logo size in pixels
#define LOGO_SOURCE 64  // size requested from ESPN, then downscaled here
#define MAX_LOGOS 12

// Types stay up here: the Arduino IDE declares functions before the first one,
// so anything a function takes or returns must already exist by then
struct Rgba {
  uint8_t r, g, b, a;
};

struct NFLGame {
  String eventId;
  String awayAbbr, homeAbbr;
  String awayId, homeId;
  String awayScore, homeScore;
  uint16_t awayColor, homeColor;
  int awayTimeouts = 3, homeTimeouts = 3;
  bool redZone = false;
  time_t kickoff = 0;
  String state;  // "pre", "in", "post"
  int period = 0;
  String clockText, possessionId, downDistance, shortDetail;
};

struct Logo {
  String abbr;
  uint16_t *px = nullptr;  // LOGO_SIZE x LOGO_SIZE, already blended onto black
};

MatrixPanel_I2S_DMA *dma_display = nullptr;
GFXcanvas16 canvas(128, 64);  // draw off-screen, then copy, so nothing flickers

// Shared between the download task (core 0) and the display loop (core 1)
SemaphoreHandle_t lock;
NFLGame shared[MAX_GAMES];
int sharedCount = 0;
uint32_t sharedVersion = 0;
int sharedHttp = 0;
String sharedErr;
Logo logos[MAX_LOGOS];
volatile bool logosChanged = false;

// Display loop only
NFLGame games[MAX_GAMES];
int gameCount = 0, currentIdx = 0, httpStatus = 0;
String fetchError;
uint32_t seenVersion = 0;
unsigned long lastSwitch = 0;

// Download task only
NFLGame staging[MAX_GAMES];
int stagingCount = 0;

// ================= HELPERS =================
uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

uint16_t teamColor(const char *hex, uint16_t fallback) {
  if (!hex || strlen(hex) < 6) return fallback;
  long v = strtol(hex, NULL, 16);
  uint8_t r = v >> 16, g = v >> 8, b = v;
  if (r + g + b < 90) return fallback;  // near-black would vanish on the panel
  return rgb(r, g, b);
}

bool isLight(uint16_t c) {
  int r = (c >> 11) << 3, g = ((c >> 5) & 0x3F) << 2, b = (c & 0x1F) << 3;
  return (r * 3 + g * 6 + b) / 10 > 140;
}

bool isTeamTracked(const String &abbr) {
  for (int i = 0; i < NUM_TRACKED; i++) {
    if (abbr.equalsIgnoreCase(trackedTeams[i])) return true;
  }
  return false;
}

// ESPN sends kickoff as UTC, e.g. "2026-12-29T01:15Z"
time_t parseUtc(const char *s) {
  int y, m, d, h, mi;
  if (!s || sscanf(s, "%d-%d-%dT%d:%d", &y, &m, &d, &h, &mi) != 5) return 0;
  y -= m <= 2;
  long era = y / 400;
  long yoe = y - era * 400;
  long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  long days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
  return (time_t)days * 86400 + h * 3600 + mi * 60;
}

// ================= DOWNLOADING =================
// Feeds an HTTPS download to the reader, waiting through pauses while the
// connection is still open.
struct PatientReader {
  WiFiClientSecure &client;
  uint8_t buf[1024];
  size_t len = 0, pos = 0, total = 0;

  PatientReader(WiFiClientSecure &c) : client(c) {}

  int read() {
    if (pos >= len && !refill()) return -1;
    return buf[pos++];
  }

  size_t readBytes(char *out, size_t n) {
    size_t i = 0;
    for (; i < n; i++) {
      int c = read();
      if (c < 0) break;
      out[i] = (char)c;
    }
    return i;
  }

  bool refill() {
    unsigned long start = millis();
    while (millis() - start < 15000) {
      int got = client.read(buf, sizeof(buf));
      if (got > 0) {
        len = got;
        pos = 0;
        total += got;
        delay(1);  // let core 0 service Wi-Fi
        return true;
      }
      if (!client.connected() && client.available() <= 0) break;
      delay(5);
    }
    return false;
  }
};

void publish(int code, const String &err, bool replaceGames) {
  xSemaphoreTake(lock, portMAX_DELAY);
  sharedHttp = code;
  sharedErr = err;
  if (replaceGames) {
    for (int i = 0; i < stagingCount; i++) shared[i] = staging[i];
    sharedCount = stagingCount;
  }
  sharedVersion++;
  xSemaphoreGive(lock);
}

int stateRank(const NFLGame &g) {
  return g.state == "in" ? 0 : (g.state == "pre" ? 1 : 2);
}

bool fetchNFLGames() {
  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setTimeout(8000);
  http.useHTTP10(true);
  http.setUserAgent("Mozilla/5.0");

  if (!http.begin(client, "https://site.api.espn.com/apis/site/v2/sports/football/nfl/scoreboard")) {
    publish(0, "", false);
    return false;
  }

  int code = http.GET();
  if (code != 200) {
    http.end();
    Serial.printf("Scoreboard HTTP %d\n", code);
    publish(code, "", false);
    return false;
  }

  JsonDocument filter;
  JsonObject ev = filter["events"][0].to<JsonObject>();
  ev["id"] = true;
  ev["date"] = true;
  ev["status"]["period"] = true;
  ev["status"]["displayClock"] = true;
  ev["status"]["type"]["state"] = true;
  ev["status"]["type"]["shortDetail"] = true;

  JsonObject comp = ev["competitions"][0].to<JsonObject>();
  JsonObject team = comp["competitors"][0].to<JsonObject>();
  team["homeAway"] = true;
  team["score"] = true;
  team["team"]["id"] = true;
  team["team"]["abbreviation"] = true;
  team["team"]["color"] = true;

  JsonObject sit = comp["situation"].to<JsonObject>();
  sit["possession"] = true;
  sit["downDistanceText"] = true;
  sit["shortDownDistanceText"] = true;
  sit["isRedZone"] = true;
  sit["homeTimeouts"] = true;
  sit["awayTimeouts"] = true;

  JsonDocument doc;
  PatientReader reader(client);
  DeserializationError err = deserializeJson(doc, reader,
                                             DeserializationOption::Filter(filter),
                                             DeserializationOption::NestingLimit(30));
  http.end();
  Serial.printf("Read %u bytes, parse: %s, free heap %u\n", (unsigned)reader.total,
                err.c_str(), (unsigned)ESP.getFreeHeap());
  if (err) {
    publish(code, err.c_str(), false);
    return false;
  }

  stagingCount = 0;
  // One entry per ESPN event, so two tracked teams playing each other show once
  for (JsonObject event : doc["events"].as<JsonArray>()) {
    if (stagingCount >= MAX_GAMES) break;

    JsonObject c = event["competitions"][0];
    JsonArray sides = c["competitors"];
    if (sides.size() < 2) continue;
    bool firstIsAway = sides[0]["homeAway"] == "away";
    JsonObject away = sides[firstIsAway ? 0 : 1];
    JsonObject home = sides[firstIsAway ? 1 : 0];

    String awayAbbr = away["team"]["abbreviation"] | "";
    String homeAbbr = home["team"]["abbreviation"] | "";
    if (!isTeamTracked(awayAbbr) && !isTeamTracked(homeAbbr)) continue;

    NFLGame g;
    g.eventId = event["id"] | "";
    g.awayAbbr = awayAbbr;
    g.homeAbbr = homeAbbr;
    g.awayId = away["team"]["id"] | "";
    g.homeId = home["team"]["id"] | "";
    g.awayScore = away["score"] | "0";
    g.homeScore = home["score"] | "0";
    g.awayColor = teamColor(away["team"]["color"], rgb(30, 70, 160));
    g.homeColor = teamColor(home["team"]["color"], rgb(160, 30, 30));
    g.kickoff = parseUtc(event["date"]);
    g.state = event["status"]["type"]["state"] | "";
    g.shortDetail = event["status"]["type"]["shortDetail"] | "";
    g.period = event["status"]["period"] | 0;
    g.clockText = event["status"]["displayClock"] | "";

    JsonObject s = c["situation"];
    g.possessionId = s["possession"] | "";
    g.downDistance = s["downDistanceText"] | (s["shortDownDistanceText"] | "");
    g.redZone = s["isRedZone"] | false;
    g.awayTimeouts = s["awayTimeouts"] | 3;
    g.homeTimeouts = s["homeTimeouts"] | 3;

    // Keep the list ordered: live, then upcoming (soonest first), then final
    int i = stagingCount++;
    while (i > 0 && (stateRank(g) < stateRank(staging[i - 1]) ||
                     (stateRank(g) == stateRank(staging[i - 1]) && g.kickoff < staging[i - 1].kickoff))) {
      staging[i] = staging[i - 1];
      i--;
    }
    staging[i] = g;
  }

  publish(code, "", true);
  return true;
}

// ================= TEAM LOGOS =================
uint32_t be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// Small PNG reader for logos (8 bits per channel or less, not interlaced).
// Returns a malloc'd RGBA image, or nullptr. Reuses `file` as scratch space.
// No piece of memory it asks for is larger than about 17 KB.
Rgba *decodePng(uint8_t *file, size_t n, int &w, int &h) {
  if (n < 33 || memcmp(file, "\x89PNG\r\n\x1a\n", 8) != 0 || memcmp(file + 12, "IHDR", 4) != 0) return nullptr;
  uint32_t width = be32(file + 16), height = be32(file + 20);
  int depth = file[24], type = file[25];
  if (width < 1 || height < 1 || width > LOGO_SOURCE || height > LOGO_SOURCE || file[28] != 0) return nullptr;
  if (depth != 1 && depth != 2 && depth != 4 && depth != 8) return nullptr;
  int channels = type == 6 ? 4 : type == 2 ? 3 : type == 4 ? 2 : (type == 0 || type == 3) ? 1 : 0;
  if (!channels || (channels > 1 && depth != 8)) return nullptr;
  w = width;
  h = height;

  Rgba palette[256];
  for (int i = 0; i < 256; i++) palette[i] = { 0, 0, 0, 255 };

  // Collect the palette, and pack the compressed data to the front of the buffer
  size_t packed = 0;
  for (size_t at = 8; at + 12 <= n;) {
    uint32_t len = be32(file + at);
    if (len > n - at - 12) return nullptr;
    const uint8_t *name = file + at + 4, *data = file + at + 8;
    if (!memcmp(name, "PLTE", 4)) {
      for (uint32_t i = 0; i < len / 3 && i < 256; i++) {
        palette[i].r = data[i * 3];
        palette[i].g = data[i * 3 + 1];
        palette[i].b = data[i * 3 + 2];
      }
    } else if (!memcmp(name, "tRNS", 4) && type == 3) {
      for (uint32_t i = 0; i < len && i < 256; i++) palette[i].a = data[i];
    } else if (!memcmp(name, "IDAT", 4)) {
      memmove(file + packed, data, len);
      packed += len;
    }
    at += len + 12;
  }

  size_t stride = (w * channels * depth + 7) / 8;  // bytes per row, plus 1 filter byte
  size_t rawSize = (stride + 1) * h;
  uint8_t *raw = (uint8_t *)malloc(rawSize);
  tinfl_decompressor *unzip = (tinfl_decompressor *)malloc(sizeof(tinfl_decompressor));
  bool ok = false;
  if (raw && unzip) {
    tinfl_init(unzip);
    size_t inSize = packed, outSize = rawSize;
    ok = tinfl_decompress(unzip, file, &inSize, raw, raw, &outSize,
                          TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF)
           == TINFL_STATUS_DONE
         && outSize == rawSize;
  }
  free(unzip);

  Rgba *out = ok ? (Rgba *)malloc(w * h * sizeof(Rgba)) : nullptr;
  int step = channels * depth / 8;
  if (step < 1) step = 1;
  for (int y = 0; out && y < h; y++) {
    uint8_t *row = raw + y * (stride + 1) + 1;
    const uint8_t *up = y ? row - (stride + 1) : nullptr;
    int filter = row[-1];
    for (size_t i = 0; i < stride; i++) {  // undo the PNG row filter
      int a = i >= (size_t)step ? row[i - step] : 0;
      int b = up ? up[i] : 0;
      int c = (up && i >= (size_t)step) ? up[i - step] : 0;
      if (filter == 1) row[i] += a;
      else if (filter == 2) row[i] += b;
      else if (filter == 3) row[i] += (a + b) / 2;
      else if (filter == 4) {
        int pa = abs(b - c), pb = abs(a - c), pc = abs(a + b - 2 * c);
        row[i] += (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
      }
    }
    for (int x = 0; x < w; x++) {
      Rgba p;
      const uint8_t *s = row + x * channels;
      if (type == 6) p = { s[0], s[1], s[2], s[3] };
      else if (type == 2) p = { s[0], s[1], s[2], 255 };
      else if (type == 4) p = { s[0], s[0], s[0], s[1] };
      else {  // palette or grayscale, possibly several pixels per byte
        int bit = x * depth;
        int v = (row[bit / 8] >> (8 - depth - bit % 8)) & ((1 << depth) - 1);
        if (type == 3) p = palette[v];
        else {
          uint8_t gray = v * 255 / ((1 << depth) - 1);
          p = { gray, gray, gray, 255 };
        }
      }
      out[y * w + x] = p;
    }
  }
  free(raw);
  return out;
}

// Crop the empty border, then average blocks of source pixels into each LED
void shrinkLogo(const Rgba *src, int w, int h, uint16_t *dst) {
  int x0 = w, y0 = h, x1 = -1, y1 = -1;
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      if (src[y * w + x].a > 16) {
        x0 = min(x0, x);
        x1 = max(x1, x);
        y0 = min(y0, y);
        y1 = max(y1, y);
      }
    }
  }
  memset(dst, 0, LOGO_SIZE * LOGO_SIZE * 2);
  if (x1 < 0) return;

  int cw = x1 - x0 + 1, ch = y1 - y0 + 1;
  int longest = max(cw, ch);
  int outW = max(1, cw * LOGO_SIZE / longest), outH = max(1, ch * LOGO_SIZE / longest);
  int offX = (LOGO_SIZE - outW) / 2, offY = (LOGO_SIZE - outH) / 2;

  for (int y = 0; y < outH; y++) {
    int sy0 = y0 + y * ch / outH, sy1 = max(sy0 + 1, y0 + (y + 1) * ch / outH);
    for (int x = 0; x < outW; x++) {
      int sx0 = x0 + x * cw / outW, sx1 = max(sx0 + 1, x0 + (x + 1) * cw / outW);
      uint32_t r = 0, g = 0, b = 0, n = 0;
      for (int sy = sy0; sy < sy1; sy++) {
        for (int sx = sx0; sx < sx1; sx++) {
          Rgba c = src[sy * w + sx];
          r += c.r * c.a / 255;
          g += c.g * c.a / 255;
          b += c.b * c.a / 255;
          n++;
        }
      }
      dst[(y + offY) * LOGO_SIZE + x + offX] = rgb(r / n, g / n, b / n);
    }
  }
}

// Returns the number of bytes downloaded into buf, or 0 on failure
size_t downloadFile(const String &url, uint8_t *buf, size_t cap) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(8000);
  http.useHTTP10(true);
  http.setUserAgent("Mozilla/5.0");
  if (!http.begin(client, url)) return 0;

  size_t n = 0;
  int code = http.GET();
  if (code != 200) Serial.printf("Logo download HTTP %d\n", code);  // negative = couldn't connect
  if (code == 200) {
    int expected = http.getSize();
    PatientReader reader(client);
    int c;
    while (n < cap && (expected < 0 || n < (size_t)expected) && (c = reader.read()) >= 0) buf[n++] = c;
    if (expected >= 0 && n != (size_t)expected) n = 0;  // cut off or too big
  }
  http.end();
  return n;
}

uint16_t *loadLogo(const String &abbr, const char *folder) {
  String name = abbr;
  name.toLowerCase();
  String url = String("https://a.espncdn.com/combiner/i?img=/i/teamlogos/nfl/") + folder + "/" + name + ".png&w=" + LOGO_SOURCE + "&h=" + LOGO_SOURCE + "&transparent=true";

  const size_t CAP = 20 * 1024;
  uint8_t *file = (uint8_t *)malloc(CAP);
  if (!file) return nullptr;
  size_t n = downloadFile(url, file, CAP);  // connection is closed before decoding

  uint16_t *result = nullptr;
  int w = 0, h = 0;
  Rgba *full = decodePng(file, n, w, h);
  if (full) {
    result = (uint16_t *)malloc(LOGO_SIZE * LOGO_SIZE * 2);
    if (result) shrinkLogo(full, w, h, result);
    free(full);
  }
  Serial.printf("Logo %s (%s): %u bytes, %s, free heap %u, largest block %u\n", abbr.c_str(), folder,
                (unsigned)n, result ? "ok" : "failed", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  free(file);
  return result;
}

int findLogo(const String &abbr) {
  for (int i = 0; i < MAX_LOGOS; i++) {
    if (logos[i].px && logos[i].abbr == abbr) return i;
  }
  return -1;
}

bool isShowing(const String &abbr) {
  for (int i = 0; i < stagingCount; i++) {
    if (staging[i].awayAbbr == abbr || staging[i].homeAbbr == abbr) return true;
  }
  return false;
}

void fetchMissingLogos() {
  for (int i = 0; i < stagingCount * 2; i++) {
    String abbr = (i % 2) ? staging[i / 2].homeAbbr : staging[i / 2].awayAbbr;
    if (findLogo(abbr) >= 0) continue;

    // Use an empty slot, or one for a team no longer on the schedule
    int slot = -1;
    for (int s = 0; s < MAX_LOGOS && slot < 0; s++) {
      if (!logos[s].px) slot = s;
    }
    for (int s = 0; s < MAX_LOGOS && slot < 0; s++) {
      if (!isShowing(logos[s].abbr)) slot = s;
    }
    if (slot < 0) return;

    uint16_t *px = loadLogo(abbr, "500-dark");  // version made for black backgrounds
    if (!px) px = loadLogo(abbr, "500");
    if (!px) continue;  // tried again after the next refresh

    xSemaphoreTake(lock, portMAX_DELAY);
    free(logos[slot].px);
    logos[slot].abbr = abbr;
    logos[slot].px = px;
    logosChanged = true;
    xSemaphoreGive(lock);
  }
}

// Runs on core 0, so downloads never freeze the screen
void downloadTask(void *) {
  for (;;) {
    bool ok = false;
    if (WiFi.status() == WL_CONNECTED) {
      ok = fetchNFLGames();
      if (ok) fetchMissingLogos();
    } else {
      WiFi.reconnect();
    }
    vTaskDelay(pdMS_TO_TICKS(ok ? FETCH_INTERVAL_MS : 5000));
  }
}

// ================= DRAWING =================
void textCentered(const String &s, int cx, int y, uint16_t color, int size = 1) {
  canvas.setTextSize(size);
  canvas.setTextColor(color);
  canvas.setCursor(cx - ((int)s.length() * 6 * size - size) / 2, y);
  canvas.print(s);
}

void drawLogo(int x, const String &abbr, uint16_t color) {
  int i = findLogo(abbr);
  if (i >= 0) {
    canvas.drawRGBBitmap(x, 1, logos[i].px, LOGO_SIZE, LOGO_SIZE);
  } else {  // placeholder until the logo arrives
    canvas.fillCircle(x + 18, 19, 16, color);
    textCentered(abbr, x + 18, 16, isLight(color) ? 0 : 0xFFFF);
  }
}

void drawTimeouts(int x, int remaining) {
  for (int t = 0; t < 3; t++) {
    canvas.fillRect(x + t * 8, 48, 6, 2, t < remaining ? rgb(255, 200, 0) : rgb(45, 45, 55));
  }
}

void drawFootball(int cx, int y) {
  canvas.fillRoundRect(cx - 4, y, 9, 5, 2, rgb(190, 100, 30));
  canvas.drawFastHLine(cx - 2, y + 2, 5, 0xFFFF);
}

void drawBanner(const String &s, uint16_t background, uint16_t textColor) {
  canvas.fillRect(0, 52, 128, 11, background);
  textCentered(s.substring(0, 21), 64, 54, textColor);
}

void drawGame(const NFLGame &g) {
  const uint16_t white = 0xFFFF, gray = rgb(140, 145, 155), dim = rgb(80, 82, 92);
  const uint16_t green = rgb(0, 220, 110), panel = rgb(30, 32, 42);
  const int MID = 64;
  bool live = g.state == "in", pre = g.state == "pre";
  bool off = g.shortDetail.indexOf("Postponed") >= 0 || g.shortDetail.indexOf("Canceled") >= 0;

  drawLogo(1, g.awayAbbr, g.awayColor);
  drawLogo(91, g.homeAbbr, g.homeColor);
  textCentered(g.awayAbbr, 19, 39, white);
  textCentered(g.homeAbbr, 109, 39, white);

  if (off) {
    textCentered("PPD", MID, 18, gray, 2);
    drawBanner(g.shortDetail, panel, white);
    return;
  }

  if (pre) {
    struct tm t;
    localtime_r(&g.kickoff, &t);
    char day[4], date[8], clock[10];
    strftime(day, sizeof(day), "%a", &t);
    strftime(date, sizeof(date), "%b %d", &t);
    snprintf(clock, sizeof(clock), "%d:%02d%s", (t.tm_hour + 11) % 12 + 1, t.tm_min, t.tm_hour < 12 ? "AM" : "PM");
    String d = day, md = date;
    d.toUpperCase();
    md.toUpperCase();
    textCentered(d, MID, 7, gray);
    textCentered(clock, MID, 19, white);
    drawBanner(String("KICKOFF ") + md, panel, white);
    return;
  }

  int away = g.awayScore.toInt(), home = g.homeScore.toInt();
  bool final = g.state == "post";
  // Same gap on both sides of the dash, and the whole score centered,
  // so 24-0 looks as balanced as 24-17
  const int GAP = 3, DASH = 2;
  int awayW = g.awayScore.length() * 12 - 2, homeW = g.homeScore.length() * 12 - 2;
  int awayX = MID - (awayW + GAP + DASH + GAP + homeW) / 2;
  int dashX = awayX + awayW + GAP;
  int homeX = dashX + DASH + GAP;
  int awayMid = awayX + awayW / 2, homeMid = homeX + homeW / 2;
  textCentered(g.awayScore, awayMid, 4, (final && away < home) ? dim : white, 2);
  textCentered(g.homeScore, homeMid, 4, (final && home < away) ? dim : white, 2);
  canvas.fillRect(dashX, 10, DASH, 2, dim);

  if (final) {
    textCentered(g.shortDetail.indexOf("OT") >= 0 ? "FINAL/OT" : "FINAL", MID, 30, white);
    if (away == home) drawBanner("TIE GAME", panel, white);
    else {
      uint16_t c = away > home ? g.awayColor : g.homeColor;
      drawBanner((away > home ? g.awayAbbr : g.homeAbbr) + " WINS", c, isLight(c) ? 0 : white);
    }
    return;
  }

  // Live game
  bool half = g.shortDetail.indexOf("Halftime") >= 0;
  bool delayed = g.shortDetail.indexOf("Delay") >= 0;
  const char *quarters[] = { "", "1ST", "2ND", "3RD", "4TH" };
  textCentered(half ? "HALF" : (g.period > 4 ? "OT" : quarters[constrain(g.period, 0, 4)]), MID, 29, green);
  if (!half) textCentered(g.clockText, MID, 40, white);

  drawTimeouts(8, g.awayTimeouts);
  drawTimeouts(98, g.homeTimeouts);

  bool awayBall = !half && g.possessionId == g.awayId;
  bool homeBall = !half && g.possessionId == g.homeId;
  if (awayBall) drawFootball(awayMid, 21);
  if (homeBall) drawFootball(homeMid, 21);

  if (delayed) drawBanner("DELAYED", rgb(150, 110, 0), white);
  else if (half) drawBanner("HALFTIME", panel, white);
  else if (g.downDistance.length() > 0) {
    uint16_t c = g.redZone ? rgb(200, 0, 0) : (awayBall ? g.awayColor : (homeBall ? g.homeColor : panel));
    drawBanner(g.downDistance, c, isLight(c) ? 0 : white);
  } else drawBanner("LIVE", panel, green);
}

void drawScreen() {
  canvas.fillScreen(0);
  xSemaphoreTake(lock, portMAX_DELAY);  // logos must not change while drawing
  if (gameCount > 0) {
    drawGame(games[currentIdx]);
    if (gameCount > 1 && gameCount <= 6) {
      int x = 64 - (gameCount * 5 - 2) / 2;
      for (int i = 0; i < gameCount; i++) {
        canvas.fillRect(x + i * 5, 49, 3, 2, i == currentIdx ? 0xFFFF : rgb(60, 62, 72));
      }
    }
  } else if (seenVersion == 0) {
    textCentered("LOADING NFL", 64, 28, 0xFFFF);
  } else if (httpStatus != 200 || fetchError.length() > 0) {
    textCentered("NFL DATA ERROR", 64, 22, rgb(255, 80, 80));
    textCentered(fetchError.length() ? fetchError : String("HTTP ") + httpStatus, 64, 36, 0xFFFF);
  } else {
    textCentered("NO TRACKED GAMES", 64, 28, 0xFFFF);
  }
  xSemaphoreGive(lock);
  dma_display->drawRGBBitmap(0, 0, canvas.getBuffer(), 128, 64);
}

// Copy new data from the download task, staying on the game being shown
void takeUpdates() {
  xSemaphoreTake(lock, portMAX_DELAY);
  String showing = gameCount > 0 ? games[currentIdx].eventId : String("");
  for (int i = 0; i < sharedCount; i++) games[i] = shared[i];
  gameCount = sharedCount;
  httpStatus = sharedHttp;
  fetchError = sharedErr;
  seenVersion = sharedVersion;
  xSemaphoreGive(lock);

  if (currentIdx >= gameCount) currentIdx = 0;
  for (int i = 0; i < gameCount; i++) {
    if (games[i].eventId == showing) currentIdx = i;
  }
}

void setup() {
  Serial.begin(115200);
  setenv("TZ", TIME_ZONE, 1);
  tzset();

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

  dma_display->setTextColor(0xFFFF);
  dma_display->setCursor(10, 28);
  dma_display->print("Connecting WiFi...");

  WiFi.begin(ssid, password);
  WiFi.setSleep(false);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
  }

  lock = xSemaphoreCreateMutex();
  drawScreen();
  xTaskCreatePinnedToCore(downloadTask, "download", 12288, nullptr, 1, nullptr, 0);
  lastSwitch = millis();
}

void loop() {
  unsigned long now = millis();
  bool redraw = false;

  if (sharedVersion != seenVersion) {
    takeUpdates();
    redraw = true;
  }
  if (logosChanged) {
    logosChanged = false;
    redraw = true;
  }
  if (gameCount > 1 && now - lastSwitch >= SWITCH_INTERVAL_MS) {
    currentIdx = (currentIdx + 1) % gameCount;
    lastSwitch = now;
    redraw = true;
  }
  if (redraw) drawScreen();

  if (gameCount > 1) {  // thin countdown to the next game
    int w = constrain((int)((millis() - lastSwitch) * 128 / SWITCH_INTERVAL_MS), 0, 128);
    dma_display->drawFastHLine(0, 63, w, rgb(90, 140, 255));
    dma_display->drawFastHLine(w, 63, 128 - w, 0);
  }
  delay(40);
}
