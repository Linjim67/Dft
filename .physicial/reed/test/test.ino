// 磁簧開關模組測試：KY-025（紅色板，4 pin：AO  G  +  DO）
//
// 接線（ESP32-S3）：
//   +  → 3V3    不要接 5V：模組的 AO / DO 會跟著升到 5V，ESP32 腳位最多只能 3.3V
//   G  → GND
//   DO → GPIO38 數位 (和 game.ino 第 8 個磁簧開關同腳)
//   AO → 目前不接 (GPIO1、2 給搖桿用)。要量類比就把 REED_AO_PIN 改成 GPIO1~10 其中一支
//   只有兩條線的磁簧開關 (沒有模組)：一端接 GPIO38、一端接 GND 就好，不用接電
//   不要用 GPIO35~37：晶片內的 PSRAM 在用
//
// 模組上：玻璃管是磁簧開關；藍色可變電阻是 DO 的門檻（AO 跟門檻比較後輸出 DO）；
// 板上的指示燈跟著 DO 亮滅。
//
// 序列埠 115200。USB 口和 UART 口都會輸出，兩邊都能下指令：
//   p <ms>  每隔幾 ms 印一次 DO (有接 AO 也印 AO)（0 = 只在 DO 切換時印），預設 200
//   s       統計：DO 為 LOW / HIGH 各多久 (有接 AO 時還有 AO 的最小 / 平均 / 最大)，以及切換、彈跳次數
//   c       清除統計
//   h       說明

#include <Arduino.h>

// 型別要放在第一個函式前面（Arduino 會把自動產生的函式宣告插在那裡）
struct AoStats {
  uint32_t n;
  uint32_t minMv;
  uint32_t maxMv;
  uint64_t sumMv;
};

// ---------- 腳位 ----------
const int REED_AO_PIN = -1;  // -1 = 不接類比，只測數位
const int REED_DO_PIN = 38;
const int RGB_LED_PIN = 48;   // 板上 RGB 燈 (WS2812)，開機時關掉
const bool HAS_AO = REED_AO_PIN >= 0;

// ---------- 參數 ----------
const uint32_t SAMPLE_MS = 5;           // 每 5 ms 讀一次 AO 做統計
const int ADC_AVG = 4;                  // 每次讀 AO 平均幾筆
const uint32_t DEBOUNCE_MS = 5;         // DO 要穩定這麼久才算切換
const uint32_t DEFAULT_REPORT_MS = 200; // 預設每 200 ms 印一行
const uint32_t MIN_REPORT_MS = 20;      // 再快序列埠會塞爆
const uint32_t FULL_SCALE_MV = 3300;    // 長條圖滿格 = 3.3 V
const int BAR_WIDTH = 20;

// 輸出同時送到 USB 口 (Serial) 和 UART 口 (Serial0)。USB 口沒插時寫入會直接丟掉，不會卡住。
class DualOut : public Print {
 public:
  size_t write(uint8_t c) override {
    Serial.write(c);
    Serial0.write(c);
    return 1;
  }
  size_t write(const uint8_t *buf, size_t n) override {
    Serial.write(buf, n);
    Serial0.write(buf, n);
    return n;
  }
};
static DualOut out;

static uint32_t reportMs = DEFAULT_REPORT_MS;
static uint32_t lastReport = 0;
static uint32_t lastSample = 0;

static uint16_t aoRaw = 0;  // 0..4095
static uint32_t aoMv = 0;   // 校正過的 mV

static int doStable = HIGH;
static int doLastRead = HIGH;
static uint32_t doLastChange = 0;
static uint32_t toggles = 0;

// 中斷計 DO 腳的每一個邊緣（含彈跳），去彈跳後的切換次數另外算
static volatile uint32_t rawEdges = 0;
static uint32_t edgesAtLastToggle = 0;
static uint32_t edgesAtClear = 0;
static uint32_t clearedAt = 0;

static AoStats stats[2];  // [0] = DO 為 LOW 時，[1] = DO 為 HIGH 時

static char lineBuf[32];
static uint8_t lineLen = 0;
static uint32_t lastCharMs = 0;

static void IRAM_ATTR onDoEdge() {
  rawEdges = rawEdges + 1;  // 中斷裡只有這裡寫，不需要原子操作
}

static const char *levelName(int level) {
  return level == HIGH ? "HIGH" : "LOW ";
}

static void readAo() {
  if (!HAS_AO) return;
  uint32_t rawSum = 0;
  uint32_t mvSum = 0;
  for (int i = 0; i < ADC_AVG; i++) {
    rawSum += analogRead(REED_AO_PIN);
    mvSum += analogReadMilliVolts(REED_AO_PIN);
  }
  aoRaw = (uint16_t)(rawSum / ADC_AVG);
  aoMv = mvSum / ADC_AVG;
}

static void addSample() {
  AoStats &s = stats[doStable == HIGH ? 1 : 0];
  if (s.n == 0 || aoMv < s.minMv) s.minMv = aoMv;
  if (s.n == 0 || aoMv > s.maxMv) s.maxMv = aoMv;
  s.sumMv += aoMv;
  s.n++;
}

static void clearStats() {
  memset(stats, 0, sizeof(stats));
  toggles = 0;
  uint32_t e = rawEdges;
  edgesAtClear = e;
  edgesAtLastToggle = e;
  clearedAt = millis();
}

static void printHelp() {
  out.println("指令：p <ms> 印出間隔（0 = 只印 DO 切換）  s 統計  c 清除統計  h 說明");
}

static void printReport() {
  if (!HAS_AO) {
    out.printf("t=%7.1f s   DO=%s\n", millis() / 1000.0f, levelName(doStable));
    return;
  }
  char bar[BAR_WIDTH + 1];
  int filled = (int)((aoMv * BAR_WIDTH + FULL_SCALE_MV / 2) / FULL_SCALE_MV);
  if (filled > BAR_WIDTH) filled = BAR_WIDTH;
  for (int i = 0; i < BAR_WIDTH; i++) bar[i] = i < filled ? '#' : '-';
  bar[BAR_WIDTH] = 0;
  out.printf("t=%7.1f s   AO %4u  %4lu mV  [%s]   DO=%s\n",
             millis() / 1000.0f, (unsigned)aoRaw, (unsigned long)aoMv, bar,
             levelName(doStable));
}

static void printStatsLine(int level) {
  const AoStats &s = stats[level == HIGH ? 1 : 0];
  if (s.n == 0) {
    out.printf("  DO=%s 時：還沒出現過\n", levelName(level));
    return;
  }
  if (!HAS_AO) {
    out.printf("  DO=%s：共 %.1f s\n", levelName(level), s.n * SAMPLE_MS / 1000.0f);
    return;
  }
  out.printf("  DO=%s 時：%6lu 筆   AO 最小 %4lu / 平均 %4lu / 最大 %4lu mV\n",
             levelName(level), (unsigned long)s.n, (unsigned long)s.minMv,
             (unsigned long)(s.sumMv / s.n), (unsigned long)s.maxMv);
}

static void printStats() {
  uint32_t edges = rawEdges - edgesAtClear;
  out.printf("--- 統計（清除後 %.1f s）---\n", (millis() - clearedAt) / 1000.0f);
  printStatsLine(LOW);
  printStatsLine(HIGH);
  out.printf("  DO 切換 %lu 次，DO 腳邊緣 %lu 個", (unsigned long)toggles, (unsigned long)edges);
  if (edges > toggles) {
    out.printf("（多出 %lu 個 = 彈跳或雜訊）\n", (unsigned long)(edges - toggles));
  } else {
    out.println("（沒有彈跳）");
  }
}

static void serviceDo() {
  int r = digitalRead(REED_DO_PIN);
  uint32_t now = millis();
  if (r != doLastRead) {
    doLastRead = r;
    doLastChange = now;
  }
  if (r == doStable || now - doLastChange < DEBOUNCE_MS) return;

  int prev = doStable;
  doStable = r;
  toggles++;
  readAo();
  uint32_t e = rawEdges;
  uint32_t edges = e - edgesAtLastToggle;
  edgesAtLastToggle = e;
  if (HAS_AO) {
    out.printf("[%8.3f s] DO %s -> %s   AO %4u (%4lu mV)   第 %lu 次切換   邊緣 %lu 個%s\n",
               now / 1000.0f, levelName(prev), levelName(doStable), (unsigned)aoRaw,
               (unsigned long)aoMv, (unsigned long)toggles, (unsigned long)edges,
               edges > 1 ? "（有彈跳）" : "");
  } else {
    out.printf("[%8.3f s] DO %s -> %s   第 %lu 次切換   邊緣 %lu 個%s\n", now / 1000.0f,
               levelName(prev), levelName(doStable), (unsigned long)toggles, (unsigned long)edges,
               edges > 1 ? "（有彈跳）" : "");
  }
}

static void setReportMs(const char *arg) {
  char *end = nullptr;
  long v = strtol(arg, &end, 10);
  while (end && *end == ' ') end++;
  if (end == arg || (end && *end) || v < 0) {
    out.printf("? p 後面要接 0 以上的整數 ms，例如 p 100（收到：%s）\n", arg);
    return;
  }
  if (v > 60000) v = 60000;
  if (v > 0 && v < (long)MIN_REPORT_MS) v = MIN_REPORT_MS;
  reportMs = (uint32_t)v;
  if (reportMs == 0) {
    out.println("只在 DO 切換時印");
  } else {
    out.printf("每 %lu ms 印一次\n", (unsigned long)reportMs);
  }
}

static void handleLine(char *s) {
  while (*s == ' ') s++;
  size_t len = strlen(s);
  while (len && s[len - 1] == ' ') s[--len] = 0;
  if (!*s) return;

  if (s[0] == 'p' && (s[1] == 0 || s[1] == ' ')) {
    if (s[1] == 0) {
      out.printf("目前每 %lu ms 印一次（0 = 只印 DO 切換）\n", (unsigned long)reportMs);
    } else {
      setReportMs(s + 2);
    }
  } else if (!strcmp(s, "s")) {
    printStats();
  } else if (!strcmp(s, "c")) {
    clearStats();
    out.println("統計已清除");
  } else if (!strcmp(s, "h") || !strcmp(s, "?")) {
    printHelp();
  } else {
    out.printf("? 看不懂: %s\n", s);
    printHelp();
  }
}

static void readSerial() {
  while (Serial.available() || Serial0.available()) {
    char c = (char)(Serial.available() ? Serial.read() : Serial0.read());
    lastCharMs = millis();
    if (c == '\n' || c == '\r') {
      lineBuf[lineLen] = 0;
      handleLine(lineBuf);
      lineLen = 0;
    } else if (lineLen < sizeof(lineBuf) - 1) {
      lineBuf[lineLen++] = (char)tolower((unsigned char)c);
    }
  }
  // 序列埠監控視窗選「沒有行結尾」時，停 80 ms 就當一行結束
  if (lineLen && millis() - lastCharMs > 80) {
    lineBuf[lineLen] = 0;
    handleLine(lineBuf);
    lineLen = 0;
  }
}

void setup() {
  rgbLedWrite(RGB_LED_PIN, 0, 0, 0);   // 沒控制時 GPIO48 浮空，RGB 燈可能吃到雜訊自己亮；送一次全黑並讓這條線保持 LOW
  pinMode(REED_DO_PIN, INPUT_PULLUP);  // 模組沒接時 DO 讀 HIGH，不會亂跳
  if (HAS_AO) {
    analogReadResolution(12);
    analogSetPinAttenuation(REED_AO_PIN, ADC_11db);  // 量測範圍到約 3.1 V
  }

  Serial.begin(115200);
  Serial0.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1500) delay(10);

  doStable = doLastRead = digitalRead(REED_DO_PIN);
  doLastChange = millis();
  attachInterrupt(digitalPinToInterrupt(REED_DO_PIN), onDoEdge, CHANGE);
  readAo();
  clearStats();

  out.println();
  if (HAS_AO) {
    out.println("磁簧開關模組測試（KY-025）");
    out.printf("  AO → GPIO%d   DO → GPIO%d   + → 3V3   G → GND\n", REED_AO_PIN, REED_DO_PIN);
    out.println("  拿磁鐵靠近玻璃管，看 DO 怎麼切換、AO 怎麼變。");
    out.println("  AO 有變但 DO 不切換：轉藍色可變電阻調門檻。");
    out.printf("  開機時 DO=%s，AO %u (%lu mV)\n", levelName(doStable), (unsigned)aoRaw,
               (unsigned long)aoMv);
  } else {
    out.println("磁簧開關測試（只測數位）");
    out.printf("  模組：DO → GPIO%d、+ → 3V3、G → GND；只有兩條線的磁簧開關：GPIO%d 和 GND\n", REED_DO_PIN,
               REED_DO_PIN);
    out.println("  拿磁鐵靠近玻璃管，看 DO 什麼時候切換、離多遠會切回來。");
    out.printf("  開機時 DO=%s\n", levelName(doStable));
  }
  printHelp();
}

void loop() {
  readSerial();
  serviceDo();

  uint32_t now = millis();
  if (now - lastSample >= SAMPLE_MS) {
    lastSample = now;
    readAo();
    addSample();
  }
  if (reportMs && now - lastReport >= reportMs) {
    lastReport = now;
    printReport();
  }
}
