// 腳位偵測：找出按鈕 (或任何開關) 實際接在哪一支 GPIO
//
// 能安全當輸入的腳全部設成「輸入 + 內建上拉」，哪一支的準位改變就印出來，並記下次數。
// 按鈕一端接 GND：沒按 = HIGH、按下 = LOW。按幾下，看哪一支一直在變，就是它。
//
// 不碰的腳：5、6 (馬達訊號，保持 LOW 不送脈衝)、1、2 (搖桿類比，推搖桿會亂跳)、19、20 (原生 USB)、
//           43、44 (UART 口)、26~37 (flash / PSRAM)、48 (板上 RGB 燈)
// LED 腳改成輸入後 LED 都會滅 (正常)。
//
// 序列埠 115200 (USB 口和 UART 口都可以)：
//   s (或 Enter)  列出每支腳：程式原本拿它做什麼、開機時的準位、現在的準位、變了幾次
//   c             次數歸零

#include <Arduino.h>

const int RGB_LED_PIN = 48;
const int SERVO_PINS[] = {5, 6};
const int PINS[] = {0, 3, 4, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 21, 38, 39, 40, 41, 42, 45, 46, 47};
const int N = sizeof(PINS) / sizeof(PINS[0]);
const uint32_t DEBOUNCE_MS = 15;

// 遊戲 / demo 原本拿這支腳做什麼
const char *roleOf(int pin) {
  switch (pin) {
    case 0: return "板上 BOOT 鍵";
    case 7: return "LED1";
    case 16: return "LED2";
    case 18: return "LED3";
    case 17: return "LED4";
    case 9: return "LED5";
    case 8: return "LED6";
    case 10: return "LED7";
    case 11: return "LED8";
    case 12: return "磁簧1";
    case 13: return "磁簧2";
    case 14: return "磁簧3";
    case 3: return "磁簧4";
    case 41: return "磁簧5";
    case 40: return "磁簧6";
    case 39: return "磁簧7";
    case 38: return "磁簧8";
    case 42: return "搖桿按鈕 (程式設定)";
    case 21: return "OLED SDA";
    case 47: return "OLED SCK";
    default: return "沒用到";
  }
}

class DualOut : public Print {
 public:
  size_t write(uint8_t c) override {
    Serial.write(c);
    Serial0.write(c);
    return 1;
  }
  size_t write(const uint8_t *b, size_t n) override {
    Serial.write(b, n);
    Serial0.write(b, n);
    return n;
  }
};
DualOut out;

int bootLevel[N], stable[N], lastRead[N];
uint32_t lastChange[N], changes[N], lowCount[N];

void printTable() {
  out.println("--- GPIO  原本用途              開機   現在   變了幾次 (按下 = 變 LOW 的次數) ---");
  for (int i = 0; i < N; i++) {
    out.printf("  %2d  %-20s  %-4s   %-4s   %lu (%lu)%s\n", PINS[i], roleOf(PINS[i]), bootLevel[i] ? "HIGH" : "LOW",
               stable[i] ? "HIGH" : "LOW", (unsigned long)changes[i], (unsigned long)lowCount[i],
               changes[i] ? "   ←" : "");
  }
}

void setup() {
  rgbLedWrite(RGB_LED_PIN, 0, 0, 0);
  for (int p : SERVO_PINS) {   // 馬達訊號保持 LOW：不送脈衝，馬達不動
    pinMode(p, OUTPUT);
    digitalWrite(p, LOW);
  }
  for (int i = 0; i < N; i++) pinMode(PINS[i], INPUT_PULLUP);
  Serial.begin(115200);
  Serial0.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1500) delay(10);
  delay(50);
  uint32_t now = millis();
  for (int i = 0; i < N; i++) {
    bootLevel[i] = stable[i] = lastRead[i] = digitalRead(PINS[i]);
    lastChange[i] = now;
    changes[i] = lowCount[i] = 0;
  }
  out.println();
  out.println("腳位偵測：按按鈕幾下，看哪一支 GPIO 在變 (按下應該變 LOW)。s 列表、c 歸零");
  out.print("開機時讀 LOW 的腳：");
  for (int i = 0; i < N; i++) {
    if (!bootLevel[i]) out.printf(" %d(%s)", PINS[i], roleOf(PINS[i]));
  }
  out.println();
}

void loop() {
  uint32_t now = millis();
  for (int i = 0; i < N; i++) {
    int v = digitalRead(PINS[i]);
    if (v != lastRead[i]) {
      lastRead[i] = v;
      lastChange[i] = now;
    }
    if (v == stable[i] || now - lastChange[i] < DEBOUNCE_MS) continue;
    stable[i] = v;
    changes[i]++;
    if (!v) lowCount[i]++;
    out.printf("[%8.3f s] GPIO%-2d %s → %s   (%s，第 %lu 次)\n", now / 1000.0f, PINS[i], v ? "LOW" : "HIGH",
               v ? "HIGH" : "LOW", roleOf(PINS[i]), (unsigned long)changes[i]);
  }
  while (Serial.available() || Serial0.available()) {
    char ch = (char)(Serial.available() ? Serial.read() : Serial0.read());
    if (ch == 'c' || ch == 'C') {
      for (int i = 0; i < N; i++) changes[i] = lowCount[i] = 0;
      out.println("次數歸零");
    } else if (ch == 's' || ch == 'S' || ch == '\r') {
      printTable();
    }
  }
}
