// LED 測試：在序列埠決定 8 顆 LED 哪幾顆亮、哪幾顆滅
//
// 接線 (和 game.ino 一樣)：
//   LED 1~8 → GPIO 7 16 18 17 9 8 10 11
//   active-low：LED 長腳 (+) 接 3V3，短腳 (−) 經電阻 (100~330 Ω) 接 GPIO，腳位 LOW = 亮
//     長腳要接 3V3，不要接 5V：滅的時候腳位是 3.3 V，接 5V 會有電流灌進腳位
//   接成「GPIO → 電阻 → LED → GND」的話是 HIGH = 亮，打 inv 切換
//
// 序列埠 115200，USB 口和 UART 口都能下指令：
//   3              只亮 LED3，其他全滅 (印出它的 GPIO 和位置)；135 = 只亮 1、3、5；0 = 全滅
//   on 1 3 5       這幾顆亮，其他不變 (也可以寫 on 135、on 1,3,5)；on = 全亮
//   off 2          這幾顆滅，其他不變；off = 全滅
//   only 4 6       只亮這幾顆，其他全滅
//   10100000       直接給 8 顆的狀態，第一個字是 LED1，1 = 亮
//   all / none     全亮 / 全滅
//   chase [ms]     LED1 → LED8 一顆一顆輪流亮 (預設每顆 5000 ms)，打任何指令 (或 Enter) 停止
//   inv            切換「LOW = 亮」/「HIGH = 亮」
//   s (或 Enter)   列出每顆的腳位、座標、亮滅
//   h              說明

#include <Arduino.h>

// ---------- 腳位 ----------
const int NUM_LEDS = 8;
const int LED_PINS[NUM_LEDS] = {7, 16, 18, 17, 9, 8, 10, 11};   // 2026-12-28：3↔4、5↔6 對調 (照實際接線)
const int RGB_LED_PIN = 48;   // 板上 RGB 燈 (WS2812)，開機時關掉

// 燈在板子上的位置 (cm，左上角的馬達是 (0,0)、右馬達 (37,0)，z 往下；2026-12-28 實測)，只用來印出來方便對照
const float LED_X[NUM_LEDS] = {29.5f, 8.5f, 27.0f, 33.0f, 22.0f, 11.5f, 27.0f, 11.0f};
const float LED_Z[NUM_LEDS] = {22.5f, 20.5f, 41.5f, 14.0f, 54.0f, 44.5f, 63.0f, 64.0f};

// ---------- 參數 ----------
const int DEFAULT_ON_LEVEL = LOW;          // 和 game.ino 的 LED_ON_LEVEL 一樣
const uint32_t DEFAULT_CHASE_MS = 5000;
const uint32_t MIN_CHASE_MS = 20;
const uint32_t MAX_CHASE_MS = 10000;
const uint8_t ALL_MASK = (1u << NUM_LEDS) - 1;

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

static int onLevel = DEFAULT_ON_LEVEL;
static uint8_t ledMask = 0;          // bit i = LED(i+1) 亮

static bool chasing = false;
static uint32_t chaseMs = DEFAULT_CHASE_MS;
static uint32_t chaseLast = 0;
static int chaseIdx = 0;
static uint8_t maskBeforeChase = 0;

static char lineBuf[48];
static uint8_t lineLen = 0;
static uint32_t lastCharMs = 0;
static bool prevWasCr = false;

static int offLevel() {
  return onLevel == LOW ? HIGH : LOW;
}

static const char *levelName(int level) {
  return level == LOW ? "LOW" : "HIGH";
}

static bool isOn(uint8_t mask, int i) {
  return mask & (1u << i);
}

// 只改腳位，不改 ledMask (輪流亮的時候用)
static void writeLeds(uint8_t mask) {
  for (int i = 0; i < NUM_LEDS; i++) {
    digitalWrite(LED_PINS[i], isOn(mask, i) ? onLevel : offLevel());
  }
}

static void setMask(uint8_t mask) {
  ledMask = mask & ALL_MASK;
  writeLeds(ledMask);
}

static void patternString(uint8_t mask, char *buf) {
  for (int i = 0; i < NUM_LEDS; i++) buf[i] = isOn(mask, i) ? '1' : '0';
  buf[NUM_LEDS] = 0;
}

static void printBrief() {
  char pat[NUM_LEDS + 1];
  patternString(ledMask, pat);
  if (ledMask == 0) {
    out.printf("全滅   (%s)\n", pat);
    return;
  }
  if (ledMask == ALL_MASK) {
    out.printf("全亮   (%s)\n", pat);
    return;
  }
  int only = -1, count = 0;
  for (int i = 0; i < NUM_LEDS; i++) {
    if (isOn(ledMask, i)) {
      only = i;
      count++;
    }
  }
  if (count == 1) {
    out.printf("LED%d 亮  GPIO%d  位置 (%.1f, %.1f)   (%s)\n", only + 1, LED_PINS[only], LED_X[only], LED_Z[only],
               pat);
    return;
  }
  out.print("亮：");
  const char *sep = "";
  for (int i = 0; i < NUM_LEDS; i++) {
    if (!isOn(ledMask, i)) continue;
    out.printf("%sLED%d", sep, i + 1);
    sep = " ";
  }
  out.printf("   (%s)\n", pat);
}

static void printTable() {
  out.printf("--- %s = 亮 ---\n", levelName(onLevel));
  for (int i = 0; i < NUM_LEDS; i++) {
    bool on = isOn(ledMask, i);
    out.printf("  LED%d  GPIO%-2d  (%4.1f, %4.1f)  %s  (腳位 %s)\n", i + 1, LED_PINS[i], LED_X[i],
               LED_Z[i], on ? "亮" : "滅", levelName(on ? onLevel : offLevel()));
  }
  printBrief();
}

static void printHelp() {
  out.println("指令：3 只亮 LED3 (135 = 只亮 1、3、5，0 = 全滅)   on 1 3 加亮 / off 2 熄掉   10100000 直接給 8 顆");
  out.println("      all 全亮   none 全滅   chase [ms] 輪流亮   inv 切換 LOW/HIGH = 亮   s 狀態   h 說明");
}

// "1 3 5"、"1,3,5"、"135" → 燈的 bit mask；"" 或 "all" → 全部。看不懂回傳 false
static bool parseLeds(const char *s, uint8_t &mask) {
  mask = 0;
  if (!*s || !strcmp(s, "all")) {
    mask = ALL_MASK;
    return true;
  }
  for (; *s; s++) {
    if (*s == ' ' || *s == ',') continue;
    if (*s < '1' || *s >= '1' + NUM_LEDS) return false;
    mask |= 1u << (*s - '1');
  }
  return mask != 0;
}

// 剛好 8 個 0 / 1
static bool parsePattern(const char *s, uint8_t &mask) {
  if (strlen(s) != NUM_LEDS) return false;
  mask = 0;
  for (int i = 0; i < NUM_LEDS; i++) {
    if (s[i] == '1') {
      mask |= 1u << i;
    } else if (s[i] != '0') {
      return false;
    }
  }
  return true;
}

static void printChaseStep() {
  out.printf("輪到 LED%d  GPIO%d  (%.1f, %.1f)\n", chaseIdx + 1, LED_PINS[chaseIdx], LED_X[chaseIdx],
             LED_Z[chaseIdx]);
}

static void startChase(const char *arg) {
  uint32_t ms = DEFAULT_CHASE_MS;
  if (*arg) {
    char *end = nullptr;
    long v = strtol(arg, &end, 10);
    if (end == arg || *end || v <= 0) {
      out.printf("? chase 後面要接正整數 ms，例如 chase 300 (收到：%s)\n", arg);
      return;
    }
    ms = (uint32_t)constrain(v, (long)MIN_CHASE_MS, (long)MAX_CHASE_MS);
  }
  chaseMs = ms;
  maskBeforeChase = ledMask;
  chasing = true;
  chaseIdx = 0;
  chaseLast = millis();
  out.printf("每 %lu ms 換一顆，打任何指令 (或 Enter) 停止\n", (unsigned long)chaseMs);
  writeLeds(1u << chaseIdx);
  printChaseStep();
}

static void stopChase() {
  chasing = false;
  setMask(maskBeforeChase);
  out.println("停止輪流，回到原本的狀態");
}

static void serviceChase() {
  if (!chasing) return;
  uint32_t now = millis();
  if (now - chaseLast < chaseMs) return;
  chaseLast = now;
  chaseIdx = (chaseIdx + 1) % NUM_LEDS;
  if (chaseIdx == 0) out.println("--- 再一輪 ---");
  writeLeds(1u << chaseIdx);
  printChaseStep();
}

static void handleLine(char *s) {
  while (*s == ' ') s++;
  size_t len = strlen(s);
  while (len && s[len - 1] == ' ') s[--len] = 0;

  if (chasing) {
    stopChase();
    if (!*s) {
      printBrief();
      return;
    }
  }
  if (!*s || !strcmp(s, "s")) {
    printTable();
    return;
  }

  // 指令字 + 參數
  char *cut = strchr(s, ' ');
  char *arg = s + len;
  if (cut) {
    *cut = 0;
    arg = cut + 1;
    while (*arg == ' ') arg++;
  }

  uint8_t m = 0;
  if (!*arg && parsePattern(s, m)) {
    setMask(m);
    printBrief();
  } else if (!strcmp(s, "on") || !strcmp(s, "off") || !strcmp(s, "only")) {
    if (!parseLeds(arg, m)) {
      out.printf("? %s 後面要接燈號 1~%d，例如 %s 1 3 (收到：%s)\n", s, NUM_LEDS, s, arg);
      return;
    }
    if (!strcmp(s, "on")) {
      setMask(ledMask | m);
    } else if (!strcmp(s, "off")) {
      setMask(ledMask & ~m);
    } else {
      setMask(m);
    }
    printBrief();
  } else if (!strcmp(s, "all") && !*arg) {
    setMask(ALL_MASK);
    printBrief();
  } else if (!strcmp(s, "none") && !*arg) {
    setMask(0);
    printBrief();
  } else if (!strcmp(s, "chase")) {
    startChase(arg);
  } else if (!strcmp(s, "inv") && !*arg) {
    onLevel = offLevel();
    setMask(ledMask);
    out.printf("現在 %s = 亮。這樣才對的話，game.ino 的 LED_ON_LEVEL 也要改成 %s\n", levelName(onLevel),
               levelName(onLevel));
    printBrief();
  } else if ((!strcmp(s, "h") || !strcmp(s, "?")) && !*arg) {
    printHelp();
  } else {
    // 一串燈號 = 只亮這幾顆。剛剛為了拆指令字把空白改成結尾，接回去再解析整行
    if (cut) *cut = ' ';
    if (!strcmp(s, "0")) {
      setMask(0);
      printBrief();
    } else if (parseLeds(s, m)) {
      setMask(m);
      printBrief();
    } else {
      out.printf("? 看不懂：%s\n", s);
      printHelp();
    }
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
  for (int i = 0; i < NUM_LEDS; i++) pinMode(LED_PINS[i], OUTPUT);
  setMask(0);

  Serial.begin(115200);
  Serial0.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1500) delay(10);

  out.println();
  out.println("LED 測試：8 顆 LED");
  out.print("  LED 1~8 → GPIO");
  for (int i = 0; i < NUM_LEDS; i++) out.printf(" %d", LED_PINS[i]);
  out.println();
  out.printf("  目前 %s = 亮 (長腳接 3V3、短腳經電阻接 GPIO)。打 on 卻全滅、打 none 卻全亮：打 inv\n",
             levelName(onLevel));
  printHelp();
  out.println("輸入號碼 (1~8) 按 Enter，那顆 LED 亮、其他滅；0 = 全滅");
}

void loop() {
  readSerial();
  serviceChase();
}
