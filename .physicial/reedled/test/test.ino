// 磁簧開關 ↔ LED 對齊測試：磁鐵移到第 n 個磁簧開關，第 n 顆 LED 亮，序列埠印出編號
//
// 接線 (和 game.ino 一樣)
//   磁簧開關 1~8 → GPIO 12 13 14 3 41 40 39 38   (內建上拉)
//     只有兩條線的磁簧開關：一端接 GPIO、一端接 GND
//     模組 (KY-025 等)：DO 接 GPIO、+ 接 3V3 (不要接 5V)、G 接 GND
//   LED 1~8      → GPIO 7 16 18 17 9 8 10 11     (長腳接 3V3、短腳經電阻接 GPIO，LOW = 亮)
//
// 開機時「不要」把磁鐵放在磁簧開關旁邊：程式會記下每支腳沒有磁鐵時的準位，之後和這個準位不一樣 = 觸發。
// 所以兩條線的磁簧開關和模組 (碰到時變 LOW 或 HIGH 都可以) 混著接也能用，
// 而且會印出碰到時是 LOW 還是 HIGH (game.ino 的 REED_ACTIVE_LEVEL 要和它一樣)。
//
// 序列埠 115200，USB 口和 UART 口都能下指令：
//   s       每個磁簧開關的腳位、沒磁鐵時的準位、現在狀態、觸發次數，以及測過哪幾個
//   latch   切換「磁鐵離開就滅」/「亮了就一直亮」(一個一個測完，最後 8 顆應該全亮)
//   c       清除：LED 全滅、次數和「測過」歸零
//   cal     重新記錄沒有磁鐵時的準位 (先把磁鐵拿遠)
//   inv     LED 改成 HIGH = 亮 (LED 接法相反時)
//   h       說明

#include <Arduino.h>

// 型別要放在第一個函式前面 (Arduino 會把自動產生的函式宣告插在那裡)
struct Reed {
  int idle;             // 沒有磁鐵時的準位
  int lastRead;         // 最近一次讀到的 (還沒去彈跳)
  uint32_t lastChange;  // lastRead 最近一次改變的時間
  bool active;          // 去彈跳後：觸發中
  uint32_t since;       // 這次觸發 / 離開開始的時間
  uint32_t count;       // 觸發幾次
  bool lit;             // LED 亮不亮 (latch 時可能和 active 不一樣)
};

// ---------- 腳位 ----------
const int NUM = 8;
const int REED_PINS[NUM] = {12, 13, 14, 3, 41, 40, 39, 38};
const int LED_PINS[NUM] = {7, 16, 18, 17, 9, 8, 10, 11};   // 2026-12-28：3↔4、5↔6 對調 (照實際接線)
const int RGB_LED_PIN = 48;   // 板上 RGB 燈 (WS2812)，開機時關掉

// 燈的位置 (cm，左上角的馬達是 (0,0)、右馬達 (37,0)，z 往下；2026-12-28 實測)，印出來方便對照
const float POS_X[NUM] = {29.5f, 8.5f, 27.0f, 33.0f, 22.0f, 11.5f, 27.0f, 11.0f};
const float POS_Z[NUM] = {22.5f, 20.5f, 41.5f, 14.0f, 54.0f, 44.5f, 63.0f, 64.0f};

// ---------- 參數 ----------
const uint32_t DEBOUNCE_MS = 20;   // 準位要穩定這麼久才算切換 (磁簧開關會彈跳幾 ms)
const int CAL_SAMPLES = 20;        // 記錄沒磁鐵的準位：讀 20 次、每次隔 5 ms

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

static Reed reeds[NUM];
static bool tested[NUM];            // 觸發過至少一次
static int activeLevelSeen[NUM];    // 觸發時的準位 (-1 = 還沒觸發過)
static int ledOnLevel = LOW;
static bool latchMode = false;

static char lineBuf[32];
static uint8_t lineLen = 0;
static uint32_t lastCharMs = 0;
static bool prevWasCr = false;

static const char *levelName(int level) {
  return level == LOW ? "LOW" : "HIGH";
}

static float secs(uint32_t ms) {
  return ms / 1000.0f;
}

static void setLed(int i, bool on) {
  reeds[i].lit = on;
  digitalWrite(LED_PINS[i], on ? ledOnLevel : (ledOnLevel == LOW ? HIGH : LOW));
}

static void allLedsOff() {
  for (int i = 0; i < NUM; i++) setLed(i, false);
}

static int testedCount() {
  int n = 0;
  for (int i = 0; i < NUM; i++) n += tested[i];
  return n;
}

static void printTested() {
  out.printf("  已測過 %d/%d 個：", testedCount(), NUM);
  bool any = false;
  for (int i = 0; i < NUM; i++) {
    if (!tested[i]) continue;
    out.printf("%s%d", any ? " " : "", i + 1);
    any = true;
  }
  if (!any) out.print("(還沒有)");
  if (testedCount() < NUM) {
    out.print("   還沒：");
    any = false;
    for (int i = 0; i < NUM; i++) {
      if (tested[i]) continue;
      out.printf("%s%d", any ? " " : "", i + 1);
      any = true;
    }
  }
  out.println();
}

// 觸發時是 LOW 還是 HIGH (測過的那些)。和 game.ino 的 REED_ACTIVE_LEVEL 比較
static void printActiveLevelSummary() {
  int nLow = 0, nHigh = 0;
  for (int i = 0; i < NUM; i++) {
    if (activeLevelSeen[i] == LOW) nLow++;
    if (activeLevelSeen[i] == HIGH) nHigh++;
  }
  if (nLow + nHigh == 0) return;
  if (nHigh == 0) {
    out.println("  測過的都是「碰到 = LOW」：game.ino 的 REED_ACTIVE_LEVEL = LOW，不用改");
  } else if (nLow == 0) {
    out.println("  測過的都是「碰到 = HIGH」：game.ino 的 REED_ACTIVE_LEVEL 要改成 HIGH");
  } else {
    out.printf("  ! 有 %d 個碰到 = LOW、%d 個碰到 = HIGH (兩線磁簧和模組混著接？)：game.ino 目前只能設一種，"
               "跟我說，改成每個磁簧各自設定\n",
               nLow, nHigh);
  }
}

// 記錄每支腳沒有磁鐵時的準位 (多數決)，讀的時候有變動就提醒
static void calibrate() {
  int lowCount[NUM] = {0};
  for (int k = 0; k < CAL_SAMPLES; k++) {
    for (int i = 0; i < NUM; i++) lowCount[i] += digitalRead(REED_PINS[i]) == LOW;
    delay(5);
  }
  uint32_t now = millis();
  bool warned = false;
  for (int i = 0; i < NUM; i++) {
    Reed &r = reeds[i];
    r.idle = lowCount[i] * 2 > CAL_SAMPLES ? LOW : HIGH;
    r.lastRead = digitalRead(REED_PINS[i]);
    r.lastChange = now;
    r.active = r.lastRead != r.idle;
    r.since = now;
    if (lowCount[i] != 0 && lowCount[i] != CAL_SAMPLES) {
      out.printf("  ! 磁簧 %d (GPIO%d) 記錄時準位一直在跳：線鬆了、或磁鐵在旁邊。拿開磁鐵後打 cal\n", i + 1,
                 REED_PINS[i]);
      warned = true;
    } else if (r.idle == LOW) {
      out.printf("  磁簧 %d (GPIO%d) 沒磁鐵時是 LOW：兩條線的磁簧開關應該是 HIGH，"
                 "是的話代表磁鐵在旁邊或短路到 GND (拿開後打 cal)；模組可以是 LOW\n",
                 i + 1, REED_PINS[i]);
      warned = true;
    }
  }
  out.print("沒有磁鐵時：");
  for (int i = 0; i < NUM; i++) out.printf("%s%d=%s", i ? "  " : "", i + 1, levelName(reeds[i].idle));
  out.println(warned ? "   (上面有提醒)" : "");
}

static void printTable() {
  out.printf("--- 磁簧 ↔ LED (%s，LED %s = 亮) ---\n", latchMode ? "latch：亮了就一直亮" : "磁鐵離開就滅",
             levelName(ledOnLevel));
  for (int i = 0; i < NUM; i++) {
    const Reed &r = reeds[i];
    out.printf("  %d  磁簧 GPIO%-2d 沒磁鐵 %-4s 現在 %-4s %s  觸發 %3lu 次 %s | LED GPIO%-2d %s  (%.1f, %.1f)\n",
               i + 1, REED_PINS[i], levelName(r.idle), levelName(digitalRead(REED_PINS[i])),
               r.active ? "觸發中" : "      ", (unsigned long)r.count,
               activeLevelSeen[i] < 0 ? "           " : (activeLevelSeen[i] == LOW ? "(碰到=LOW) " : "(碰到=HIGH)"),
               LED_PINS[i], r.lit ? "亮" : "滅", POS_X[i], POS_Z[i]);
  }
  printTested();
  printActiveLevelSummary();
}

static void printHelp() {
  out.println("指令：s 狀態   latch 切換亮了就一直亮   c 清除   cal 重新記錄沒磁鐵的準位   inv LED HIGH/LOW = 亮   h 說明");
}

// 其他也正在觸發的磁簧 (除了 self)
static void warnOthersActive(int self) {
  bool any = false;
  for (int i = 0; i < NUM; i++) {
    if (i == self || !reeds[i].active) continue;
    if (!any) out.print("  ! 同時觸發中的還有：磁簧");
    out.printf(" %d", i + 1);
    any = true;
  }
  if (any) out.println("。磁鐵太強 / 同時靠近兩個，或兩條線接到同一區");
}

static void onTrigger(int i, uint32_t now) {
  Reed &r = reeds[i];
  r.count++;
  bool first = !tested[i];
  tested[i] = true;
  activeLevelSeen[i] = r.idle == LOW ? HIGH : LOW;   // 觸發 = 和沒磁鐵時相反
  setLed(i, true);
  out.printf("[%8.3f s] 磁簧 %d 觸發 (GPIO%d %s→%s) → LED%d 亮 (GPIO%d)，燈在 (%.1f, %.1f)\n", secs(now), i + 1,
             REED_PINS[i], levelName(r.idle), levelName(activeLevelSeen[i]), i + 1, LED_PINS[i], POS_X[i], POS_Z[i]);
  warnOthersActive(i);
  if (first) {
    printTested();
    if (testedCount() == NUM) {
      out.println("  8 個都測過了！");
      printActiveLevelSummary();
    }
  }
}

static void onRelease(int i, uint32_t now, uint32_t heldMs) {
  if (!latchMode) setLed(i, false);
  out.printf("[%8.3f s] 磁簧 %d 離開 (觸發了 %.2f s) → LED%d %s\n", secs(now), i + 1, secs(heldMs), i + 1,
             latchMode ? "保持亮 (latch)" : "滅");
}

static void serviceReeds() {
  uint32_t now = millis();
  for (int i = 0; i < NUM; i++) {
    Reed &r = reeds[i];
    int v = digitalRead(REED_PINS[i]);
    if (v != r.lastRead) {
      r.lastRead = v;
      r.lastChange = now;
    }
    bool act = r.lastRead != r.idle;
    if (act == r.active || now - r.lastChange < DEBOUNCE_MS) continue;
    uint32_t held = now - r.since;
    r.active = act;
    r.since = now;
    if (act) {
      onTrigger(i, now);
    } else {
      onRelease(i, now, held);
    }
  }
}

static void clearAll() {
  for (int i = 0; i < NUM; i++) {
    reeds[i].count = 0;
    tested[i] = false;
    activeLevelSeen[i] = -1;
  }
  allLedsOff();
  // 現在還在觸發的，LED 跟著亮
  for (int i = 0; i < NUM; i++) {
    if (reeds[i].active) setLed(i, true);
  }
}

static void handleLine(char *s) {
  while (*s == ' ') s++;
  size_t len = strlen(s);
  while (len && s[len - 1] == ' ') s[--len] = 0;

  if (!*s || !strcmp(s, "s")) {
    printTable();
  } else if (!strcmp(s, "latch")) {
    latchMode = !latchMode;
    if (!latchMode) {
      for (int i = 0; i < NUM; i++) setLed(i, reeds[i].active);
    }
    out.println(latchMode ? "latch：LED 亮了就一直亮 (c 清除)。一個一個測完，最後 8 顆應該全亮"
                          : "磁鐵離開就滅");
  } else if (!strcmp(s, "c")) {
    clearAll();
    out.println("已清除：LED 全滅、次數和「測過」歸零");
  } else if (!strcmp(s, "cal")) {
    out.println("重新記錄沒有磁鐵時的準位 (磁鐵要拿遠)...");
    calibrate();
    clearAll();
  } else if (!strcmp(s, "inv")) {
    ledOnLevel = ledOnLevel == LOW ? HIGH : LOW;
    for (int i = 0; i < NUM; i++) setLed(i, reeds[i].lit);
    out.printf("LED 改成 %s = 亮。這樣才對的話，game.ino 的 LED_ON_LEVEL 也要改成 %s\n", levelName(ledOnLevel),
               levelName(ledOnLevel));
  } else if (!strcmp(s, "h") || !strcmp(s, "?")) {
    printHelp();
  } else {
    out.printf("? 看不懂：%s\n", s);
    printHelp();
  }
}

static void readSerial() {
  while (Serial.available() || Serial0.available()) {
    char c = (char)(Serial.available() ? Serial.read() : Serial0.read());
    lastCharMs = millis();
    if (c == '\r' || c == '\n') {
      bool crlf = c == '\n' && prevWasCr;   // CR LF 只算一次 Enter
      prevWasCr = c == '\r';
      if (crlf) continue;
      lineBuf[lineLen] = 0;
      handleLine(lineBuf);
      lineLen = 0;
    } else {
      prevWasCr = false;
      if (lineLen < sizeof(lineBuf) - 1) lineBuf[lineLen++] = (char)tolower((unsigned char)c);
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
  for (int i = 0; i < NUM; i++) {
    pinMode(LED_PINS[i], OUTPUT);
    pinMode(REED_PINS[i], INPUT_PULLUP);
    activeLevelSeen[i] = -1;
  }
  allLedsOff();

  Serial.begin(115200);
  Serial0.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1500) delay(10);

  out.println();
  out.println("磁簧開關 ↔ LED 對齊測試：磁鐵移到第 n 個磁簧開關，第 n 顆 LED 應該就在旁邊亮起來");
  out.print("  磁簧 1~8 → GPIO");
  for (int i = 0; i < NUM; i++) out.printf(" %d", REED_PINS[i]);
  out.print("\n  LED  1~8 → GPIO");
  for (int i = 0; i < NUM; i++) out.printf(" %d", LED_PINS[i]);
  out.println();
  calibrate();
  for (int i = 0; i < NUM; i++) {
    if (reeds[i].active) setLed(i, true);
  }
  out.println("  亮的燈不在磁鐵旁邊 = 那一組的磁簧或 LED 線接錯 (印出來的 GPIO 就是要檢查的線)");
  printHelp();
}

void loop() {
  readSerial();
  serviceReeds();
}
