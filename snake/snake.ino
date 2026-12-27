#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>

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

// 1px border leaves 126x62 inside -> 2x2 cells = 63 x 31 grid flush against border
#define PLAY_X     1
#define PLAY_Y     1
#define SCALE      2
#define GRID_W     ((128 - (PLAY_X * 2)) / SCALE)
#define GRID_H     ((64  - (PLAY_Y * 2)) / SCALE)
#define MAX_SNAKE  (GRID_W * GRID_H)

MatrixPanel_I2S_DMA *dma_display = nullptr;

struct Pt { int8_t x, y; };

Pt snake[MAX_SNAKE];
int snakeLen = 4;
int dirX = 1, dirY = 0;
Pt food = {31, 15};

unsigned long lastTick = 0;
const unsigned long MOVE_MS = 75;
unsigned long crashUntil = 0;
bool isCrashed = false;

inline bool isBorder(int gx, int gy) {
  return (gx < 0 || gx >= GRID_W || gy < 0 || gy >= GRID_H);
}

void drawCell2x2(int gx, int gy, uint16_t color) {
  if (isBorder(gx, gy)) return;
  dma_display->fillRect(PLAY_X + gx * SCALE, PLAY_Y + gy * SCALE, SCALE, SCALE, color);
}

bool isOccupied(int gx, int gy, bool ignoreTail = false) {
  int limit = ignoreTail ? (snakeLen - 1) : snakeLen;
  for (int i = 0; i < limit; i++) {
    if (snake[i].x == gx && snake[i].y == gy) return true;
  }
  return false;
}

void spawnFood() {
  for (int tries = 0; tries < 500; tries++) {
    int fx = random(0, GRID_W);
    int fy = random(0, GRID_H);
    if (!isOccupied(fx, fy)) {
      food = {(int8_t)fx, (int8_t)fy};
      return;
    }
  }
}

void resetSnake() {
  snakeLen = 4;
  dirX = 1;
  dirY = 0;
  int startX = GRID_W / 2;
  int startY = GRID_H / 2;
  for (int i = 0; i < snakeLen; i++) {
    int x = constrain(startX - i, 0, GRID_W - 1);
    int y = constrain(startY, 0, GRID_H - 1);
    snake[i] = {(int8_t)x, (int8_t)y};
  }
  spawnFood();
  isCrashed = false;
}

// Simulates one step into `simBody` and returns BFS reachability + whether tail is reachable
void evalSimulatedState(
  int nx, int ny, bool willEat,
  int &reachableCount, bool &canReachTail, int &distToFood
) {
  static Pt simBody[MAX_SNAKE];
  int simLen = snakeLen;
  if (willEat && simLen < MAX_SNAKE) simLen++;

  simBody[0] = {(int8_t)nx, (int8_t)ny};
  int copyCount = min(simLen - 1, snakeLen - (willEat ? 0 : 1));
  for (int i = 0; i < copyCount; i++) {
    simBody[i + 1] = snake[i];
  }
  if (!willEat && simLen > snakeLen) simLen = snakeLen;

  static uint8_t occ[GRID_W * GRID_H];
  memset(occ, 0, sizeof(occ));
  for (int i = 0; i < simLen; i++) {
    occ[simBody[i].y * GRID_W + simBody[i].x] = 1;
  }

  Pt tail = simBody[simLen - 1];
  occ[tail.y * GRID_W + tail.x] = 0; // Tail is a valid BFS destination

  static uint8_t vis[GRID_W * GRID_H];
  memset(vis, 0, sizeof(vis));

  static Pt q[GRID_W * GRID_H];
  int head = 0, qtail = 0;
  q[qtail++] = {(int8_t)nx, (int8_t)ny};
  vis[ny * GRID_W + nx] = 1;

  reachableCount = 0;
  canReachTail = false;

  const int dx[4] = {1, -1, 0, 0};
  const int dy[4] = {0, 0, 1, -1};

  while (head < qtail) {
    Pt cur = q[head++];
    reachableCount++;
    if (cur.x == tail.x && cur.y == tail.y) canReachTail = true;

    for (int d = 0; d < 4; d++) {
      int tx = cur.x + dx[d];
      int ty = cur.y + dy[d];
      if (isBorder(tx, ty)) continue;
      int idx = ty * GRID_W + tx;
      if (occ[idx] || vis[idx]) continue;
      vis[idx] = 1;
      q[qtail++] = {(int8_t)tx, (int8_t)ty};
    }
  }

  distToFood = abs(nx - food.x) + abs(ny - food.y);
}

void pickBotMove() {
  const int dx[4] = {1, -1, 0, 0};
  const int dy[4] = {0, 0, 1, -1};

  long bestMoveScore = -1000000000L;
  int bestDx = dirX, bestDy = dirY;
  bool foundAny = false;

  for (int d = 0; d < 4; d++) {
    int ndx = dx[d];
    int ndy = dy[d];
    if (ndx == -dirX && ndy == -dirY && snakeLen > 1) continue;

    int nx = snake[0].x + ndx;
    int ny = snake[0].y + ndy;
    if (isBorder(nx, ny)) continue;

    bool willEat = (nx == food.x && ny == food.y);
    if (isOccupied(nx, ny, !willEat)) continue;

    int reach = 0, distFood = 0;
    bool tailOk = false;
    evalSimulatedState(nx, ny, willEat, reach, tailOk, distFood);

    int tightWalls = 0;
    const int kdx[4] = {1, -1, 0, 0};
    const int kdy[4] = {0, 0, 1, -1};
    for (int k = 0; k < 4; k++) {
      int bx = nx + kdx[k], by = ny + kdy[k];
      if (isBorder(bx, by) || isOccupied(bx, by, !willEat)) tightWalls++;
    }

    long s = 0;
    if (tailOk) {
      s += 1000000L;
      s -= (long)distFood * 260L;
      s += (long)min(reach, 400) * 15L;
      s -= (long)tightWalls * 90L;
      s += random(-80, 81);
    } else {
      s += (long)reach * 100L;
      s -= (long)tightWalls * 140L;
    }

    if (ndx == dirX && ndy == dirY) s += 15;

    if (!foundAny || s > bestMoveScore) {
      foundAny = true;
      bestMoveScore = s;
      bestDx = ndx;
      bestDy = ndy;
    }
  }

  if (foundAny) {
    dirX = bestDx;
    dirY = bestDy;
  }
}

void drawScene() {
  dma_display->fillScreen(0);

  uint16_t borderCol = dma_display->color565(28, 34, 48);
  uint16_t foodCol   = dma_display->color565(255, 55, 80);
  uint16_t headCol   = dma_display->color565(180, 255, 210);

  // 1px physical border frame around the 128x64 matrix
  dma_display->drawRect(0, 0, 128, 64, borderCol);

  // Food (2x2, flush with border when on outer grid cells)
  drawCell2x2(food.x, food.y, foodCol);

  // Body gradient
  for (int i = snakeLen - 1; i >= 1; i--) {
    float t = (float)i / (float)max(1, snakeLen);
    uint8_t g = (uint8_t)(235 * (1.0f - t) + 70 * t);
    uint8_t b = (uint8_t)(110 * (1.0f - t) + 95 * t);
    drawCell2x2(snake[i].x, snake[i].y, dma_display->color565(0, g, b));
  }

  // Head (2x2)
  drawCell2x2(
    snake[0].x, snake[0].y,
    isCrashed ? dma_display->color565(255, 240, 60) : headCol
  );

  dma_display->flipDMABuffer();
}

void setup() {
  Serial.begin(115200);
  randomSeed(esp_random());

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
  mxconfig.double_buff = true;

  dma_display = new MatrixPanel_I2S_DMA(mxconfig);
  dma_display->begin();
  dma_display->setBrightness8(65);
  dma_display->clearScreen();
  dma_display->flipDMABuffer();
  dma_display->clearScreen();

  resetSnake();
  drawScene();
}

void loop() {
  unsigned long now = millis();

  if (isCrashed) {
    if (now >= crashUntil) {
      resetSnake();
      drawScene();
    }
    return;
  }

  if (now - lastTick >= MOVE_MS) {
    lastTick = now;
    pickBotMove();

    int nx = snake[0].x + dirX;
    int ny = snake[0].y + dirY;

    bool willEat = (!isBorder(nx, ny) && nx == food.x && ny == food.y);
    bool hitWall = isBorder(nx, ny);
    bool hitSelf = (!hitWall && isOccupied(nx, ny, !willEat));

    if (hitWall || hitSelf) {
      isCrashed = true;
      crashUntil = now + 1200;
      drawScene();
      return;
    }

    int prevLen = snakeLen;
    if (willEat && snakeLen < MAX_SNAKE) snakeLen++;

    for (int i = snakeLen - 1; i > 0; i--) {
      snake[i] = snake[i - 1];
    }
    snake[0] = {(int8_t)nx, (int8_t)ny};

    if (willEat) {
      spawnFood();
    } else if (snakeLen < prevLen) {
      snakeLen = prevLen;
    }

    drawScene();
  }
}
