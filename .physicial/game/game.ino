// 鯨魚遊戲 (Part 2)：搖桿控制鯨魚，碰到亮著的燈就得分  —  ESP32-S3 (非 XIAO)
//
// 座標 (單位 cm)：左馬達 (0,0)、右馬達 (37,0)，x 往右為正、z 往下為正。
// 「鯨魚位置」= 兩條釣魚線綁點的中點 (磁鐵也裝在這)。
//
// 玩法
//   8 顆 LED 裡隨機亮 2 顆。鯨魚碰到其中一顆：那顆熄滅、分數 +1、
//   改亮另一顆 (不會是剛碰到的那顆，也不會是另一顆正亮著的)。
//   搖桿 u / v 是鯨魚 x / z 方向的移動速度；搖桿按鈕 = 分數歸零。
//
// 怎麼判斷「碰到」
//   還沒裝磁簧管：用估算的鯨魚位置，距離燈 HIT_RADIUS_CM 以內就算碰到。
//   裝好磁簧管後把 USE_REED_SWITCHES 改成 true：改用磁簧管判斷，
//   而且每次有磁簧管被觸發，就把估算位置校正回那顆燈的座標 (消除累積誤差)。
//
// 安全 (沒有限位開關、位置是估算的，所以這段最重要)
//   鯨魚只會在「安全區」內移動，碰到邊界就沿著邊界滑、不會穿出去：
//   1. LED 外框再往外 PLAY_MARGIN_CM 的方框內，而且不比 TOP_LIMIT_Z_CM 更靠近馬達連線
//   2. 兩條線都至少承受鯨魚重量的 MIN_TENSION 倍 (太靠近某顆馬達正下方，另一條線會鬆掉)
//   3. 兩條線都不超過鯨魚重量的 MAX_TENSION 倍 (太靠近上緣，線會被拉得非常緊)
//   開機時逐一檢查每顆燈能不能在安全區內碰到；碰不到的燈永遠不會被選來亮，序列埠會列出來。
//
// 腳位 (全部可以在下面「1. 腳位」改)
//   伺服馬達 左 / 右         GPIO 5 / 6            (沿用 Part 1)
//   搖桿 u / v / 按鈕        GPIO 1 / 2 / 42       (u、v 要接 ADC1 的腳，1~10 都可以)
//   LED 1~8                 GPIO 7 16 17 18 8 9 10 11
//   磁簧管 1~8 (預留)        GPIO 12 13 14 3 41 40 39 38   (磁簧管一端接腳位、一端接 GND)
//   OLED 計分 (I2C) SDA / SCK GPIO 21 / 47       (OLED 的 VCC 接 3V3)
//   刻意不用：GPIO 4 (Part 1 紓壓球按鈕)、15 (霧化器)、開機腳 0 45 46、
//            19 20 (USB)、43 44 (UART 序列埠)、35~37 (PSRAM)、48 (板上 RGB 燈)
//   GPIO 3 也是開機腳，但只有燒過特定 eFuse 才有作用，當磁簧管輸入是安全的
//
// OLED：128x64、I2C (4 pin：GND VCC SCK SDA)，需要 U8g2 函式庫 (arduino-cli lib install U8g2)。
//   0.96 吋多半是 SSD1306，1.3 吋多半是 SH1106：畫面往旁邊偏 2 格、或邊上有一條雜點，
//   就是晶片選錯，把下面的 OLED_SH1106 改成 1。找不到 OLED 時遊戲照跑，分數只印在序列埠。
//
// 馬達轉速還沒實測，先沿用 Part 1 的規格 (60 RPM、捲線輪直徑 36 mm、1500 ± 500 µs 線性)，之後再微調。

#include <Arduino.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <esp_random.h>
#include <math.h>

// 自訂型別放最前面：Arduino 會自動在檔案前段插入函式宣告，型別要先出現
struct Vec2 {
  float x;
  float z;
};

struct Debounced {
  int pin;
  int stable;
  int lastRead;
  unsigned long lastChange;
};

// ==========================================
// 1. 腳位
// ==========================================
const int SERVO_L_PIN = 5;
const int SERVO_R_PIN = 6;

const int JOY_U_PIN = 1;      // ADC1_CH0
const int JOY_V_PIN = 2;      // ADC1_CH1
const int JOY_BTN_PIN = 42;   // 按下接 GND (用內建上拉)
const int RGB_LED_PIN = 48;   // 板上 RGB 燈 (WS2812)，開機時關掉

const int NUM_LEDS = 8;
const int LED_PINS[NUM_LEDS] = {7, 16, 17, 18, 8, 9, 10, 11};
const int REED_PINS[NUM_LEDS] = {12, 13, 14, 3, 41, 40, 39, 38};

const int OLED_SDA_PIN = 21;
const int OLED_SCL_PIN = 47;   // 模組上標 SCK 或 SCL

// LED 是 active-low：腳位 LOW = 亮 (LED 正極接 3V3、經電阻接到腳位)。接法相反就把 LOW 改成 HIGH
const int LED_ON_LEVEL = LOW;
const int LED_OFF_LEVEL = (LED_ON_LEVEL == LOW) ? HIGH : LOW;

// 磁簧管：磁鐵靠近時接通 → 腳位被拉到 GND
const bool USE_REED_SWITCHES = false;   // 磁簧管裝好後改成 true
const int REED_ACTIVE_LEVEL = LOW;

// OLED
#define OLED_SH1106 0                        // 0 = SSD1306 (0.96 吋常見)，1 = SH1106 (1.3 吋常見)
const uint32_t OLED_I2C_HZ = 400000;
const uint8_t OLED_I2C_ADDRS[] = {0x3C, 0x3D};   // 模組背面的位址跳線決定是哪一個，兩個都會試

// ==========================================
// 2. 機構幾何 (單位 cm)
// ==========================================
const float MOTOR_DISTANCE_CM = 37.0f;   // 左馬達 x=0、右馬達 x=37 (2026-12-28 實測)
const float WHALE_SPAN_CM = 12.0f;       // 鯨魚兩端綁線點的距離 (沿用 Part 1 的 120 mm，請實測；綁同一點就改 0)
const float HALF_SPAN_CM = WHALE_SPAN_CM * 0.5f;

const float INIT_X_CM = MOTOR_DISTANCE_CM * 0.5f;   // 開機時鯨魚在兩馬達中間
const float INIT_Z_CM = 20.0f;   // 馬達連線下方 20 cm

const Vec2 LED_POS[NUM_LEDS] = {
    {29.5f, 22.5f},   // LED 1   (2026-12-28 實測的磁簧位置，LED 在旁邊)
    {8.5f, 20.5f},    // LED 2
    {27.0f, 41.5f},   // LED 3
    {33.0f, 14.0f},   // LED 4
    {22.0f, 54.0f},   // LED 5
    {11.5f, 44.5f},   // LED 6
    {27.0f, 63.0f},   // LED 7
    {11.0f, 64.0f},   // LED 8
};

// ==========================================
// 3. 馬達 (360° MG996R，先沿用 Part 1 規格，之後微調)
// ==========================================
const int SERVO_PWM_FREQ = 50;     // 週期 20000 µs
const int SERVO_PWM_RES = 14;      // 伺服脈寬最多 12.5% duty，不會碰到 14 bit 100% 溢位的問題
const float SPOOL_DIAMETER_CM = 3.6f;
const float MAX_SERVO_RPM = 60.0f;

// 停止中位脈寬：停止時還會偷轉就以 5 為單位微調
const int SERVO_L_STOP_US = 1500;
const int SERVO_R_STOP_US = 1500;
const int SERVO_MAX_DELTA_US = 500;   // 1500 ± 500 → 1000~2000 µs

// +1：脈寬 > 停止值時放線 (線變長)；-1：脈寬 > 停止值時收線
const int SERVO_L_DIR = 1;
const int SERVO_R_DIR = -1;

const float MAX_SPOOL_SPEED_CMS = (MAX_SERVO_RPM / 60.0f) * PI * SPOOL_DIAMETER_CM;   // ≈ 11.3 cm/s
const float MAX_WHALE_SPEED_CMS = MAX_SPOOL_SPEED_CMS * 0.85f;                         // 搖桿推到底的速度

// ==========================================
// 4. 安全區與遊戲參數
// ==========================================
const float PLAY_MARGIN_CM = 2.0f;    // LED 外框再往外留的活動空間
const float TOP_LIMIT_Z_CM = 12.0f;   // 永遠不比這更靠近馬達連線
const float MIN_TENSION = 0.12f;      // 每條線至少承受鯨魚重量的 12%
const float MAX_TENSION = 2.5f;       // 每條線最多承受鯨魚重量的 2.5 倍
const float HIT_RADIUS_CM = 2.5f;     // 沒有磁簧管時，離燈多近算碰到
const float REED_RANGE_CM = 1.0f;     // 磁簧管能感應到磁鐵的距離 (請實測)，用來判斷燈碰不碰得到

// 搖桿
const float JOY_DEADZONE = 0.10f;     // 中心 10% 內當作沒推
const bool JOY_U_INVERT = false;      // 推右應該往右 (x 變大)；反了改 true
const bool JOY_V_INVERT = false;      // 推上應該往上 (z 變小)；反了改 true

const unsigned long CTRL_INTERVAL_MS = 20;      // 每 20 ms 更新一次運動學與馬達
const unsigned long DEBOUNCE_MS = 30;
const unsigned long STATUS_INTERVAL_MS = 1000;  // 移動中每秒印一次位置

// ==========================================
// 5. 序列埠：USB 口與 UART 口同時輸出
// ==========================================
class DualOut : public Print {
 public:
  size_t write(uint8_t c) override {
    Serial.write(c);
#if ARDUINO_USB_CDC_ON_BOOT
    Serial0.write(c);
#endif
    return 1;
  }
  size_t write(const uint8_t *buf, size_t n) override {
    Serial.write(buf, n);
#if ARDUINO_USB_CDC_ON_BOOT
    Serial0.write(buf, n);
#endif
    return n;
  }
};
DualOut out;

// ==========================================
// 6. 狀態
// ==========================================
float posX = INIT_X_CM;
float posZ = INIT_Z_CM;

float safeXMin, safeXMax, safeZMin, safeZMax;
bool ledReachable[NUM_LEDS];
int reachableCount = 0;

int litLed[2] = {-1, -1};          // 目前亮著的兩顆燈 (-1 = 沒有)
bool litArmed[2] = {false, false}; // 鯨魚要先離開燈附近，這顆燈才能被碰到 (避免一亮就被算分)

int score = 0;

int joyCenterU = 2048;
int joyCenterV = 2048;

Debounced joyBtn;
Debounced reeds[NUM_LEDS];

// OLED：畫面先畫在記憶體裡，每次 loop 只送一列 (128x8 點，約 3 ms)，
// 不會一次卡住 25 ms 讓馬達控制延遲
#if OLED_SH1106
U8G2_SH1106_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE, OLED_SCL_PIN, OLED_SDA_PIN);
#else
U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE, OLED_SCL_PIN, OLED_SDA_PIN);
#endif
bool oledOk = false;
bool oledDirty = false;   // 分數或亮的燈變了，要重畫
int oledNextRow = 0;      // 下一列要送的 tile row；= 列數 表示送完了

unsigned long lastCtrlMs = 0;
unsigned long lastStatusMs = 0;
int lastUsL = SERVO_L_STOP_US;
int lastUsR = SERVO_R_STOP_US;

// ==========================================
// 7. 幾何與安全
// ==========================================
void stringLengths(float x, float z, float &lenL, float &lenR) {
  float dxL = x - HALF_SPAN_CM;                          // 左綁點到左馬達的水平距離
  float dxR = MOTOR_DISTANCE_CM - (x + HALF_SPAN_CM);    // 右綁點到右馬達的水平距離
  lenL = sqrtf(dxL * dxL + z * z);
  lenR = sqrtf(dxR * dxR + z * z);
}

// 兩條線的張力 (以鯨魚重量為 1)。把鯨魚當成掛在兩個綁點上的質點，只看力平衡。
// 張力 <= 0 代表那條線會鬆掉。幾何退化時回傳 false。
bool stringTensions(float x, float z, float &tL, float &tR) {
  float dxL = x - HALF_SPAN_CM;
  float dxR = MOTOR_DISTANCE_CM - (x + HALF_SPAN_CM);
  float lenL = sqrtf(dxL * dxL + z * z);
  float lenR = sqrtf(dxR * dxR + z * z);
  if (lenL < 0.01f || lenR < 0.01f) return false;

  // 線從綁點指向馬達的單位向量 (z 往下為正，所以向上是負)
  float uLx = -dxL / lenL, uLz = -z / lenL;
  float uRx = dxR / lenR, uRz = -z / lenR;

  // tL*uL + tR*uR + (0, 重量 1) = 0
  float det = uLx * uRz - uRx * uLz;
  if (fabsf(det) < 1e-6f) return false;
  tL = uRx / det;
  tR = -uLx / det;
  return true;
}

bool isSafe(float x, float z) {
  if (x < safeXMin || x > safeXMax || z < safeZMin || z > safeZMax) return false;
  float tL, tR;
  if (!stringTensions(x, z, tL, tR)) return false;
  return tL >= MIN_TENSION && tR >= MIN_TENSION && tL <= MAX_TENSION && tR <= MAX_TENSION;
}

// 從 (cx,cz) 走到 (nx,nz) 可不可以
bool stepAllowed(float cx, float cz, float nx, float nz) {
  if (isSafe(nx, nz)) return true;
  if (!isSafe(cx, cz)) {
    // 已經在安全區外 (例如磁簧管校正後落在邊緣)：只允許往開機位置 (中心) 移動
    float toCx = INIT_X_CM - cx;
    float toCz = INIT_Z_CM - cz;
    return (nx - cx) * toCx + (nz - cz) * toCz > 0.0f;
  }
  return false;
}

// 燈本身在安全區內，或燈周圍「碰到的距離」內 (留 10% 餘裕) 有安全的點，就算碰得到。
// 碰到的距離：用估算位置時是 HIT_RADIUS_CM，用磁簧管時是 REED_RANGE_CM
bool ledCanBeReached(int i) {
  float px = LED_POS[i].x;
  float pz = LED_POS[i].z;
  if (isSafe(px, pz)) return true;
  float range = USE_REED_SWITCHES ? REED_RANGE_CM : HIT_RADIUS_CM;
  for (int r = 1; r <= 4; r++) {
    float rad = range * 0.9f * r / 4.0f;
    for (int a = 0; a < 24; a++) {
      float ang = a * (2.0f * PI / 24.0f);
      if (isSafe(px + rad * cosf(ang), pz + rad * sinf(ang))) return true;
    }
  }
  return false;
}

// 這一步 (速度 vx, vz 走 dt 秒) 被安全區擋住時，把方向往左右轉 15°、30° … 75° 再試
// (長度乘上 cos 轉的角度)，取第一個可以走的。斜的邊界上鯨魚就會沿著邊界滑，不會卡死。
// 找不到就回傳 false (原地不動)。
bool findStep(float vx, float vz, float dt, float &nx, float &nz) {
  for (int k = 0; k <= 5; k++) {
    for (int sgn = -1; sgn <= 1; sgn += 2) {
      if (k == 0 && sgn > 0) continue;   // 0° 只試一次
      float ang = sgn * k * (15.0f * DEG_TO_RAD);
      float c = cosf(ang), s = sinf(ang);
      float rx = (vx * c - vz * s) * c;
      float rz = (vx * s + vz * c) * c;
      float tx = posX + rx * dt;
      float tz = posZ + rz * dt;
      if (stepAllowed(posX, posZ, tx, tz)) {
        nx = tx;
        nz = tz;
        return true;
      }
    }
  }
  return false;
}

float distToLed(int i) {
  float dx = posX - LED_POS[i].x;
  float dz = posZ - LED_POS[i].z;
  return sqrtf(dx * dx + dz * dz);
}

void setupSafeArea() {
  float minX = LED_POS[0].x, maxX = LED_POS[0].x;
  float minZ = LED_POS[0].z, maxZ = LED_POS[0].z;
  for (int i = 1; i < NUM_LEDS; i++) {
    minX = min(minX, LED_POS[i].x);
    maxX = max(maxX, LED_POS[i].x);
    minZ = min(minZ, LED_POS[i].z);
    maxZ = max(maxZ, LED_POS[i].z);
  }
  safeXMin = minX - PLAY_MARGIN_CM;
  safeXMax = maxX + PLAY_MARGIN_CM;
  safeZMin = max(minZ - PLAY_MARGIN_CM, TOP_LIMIT_Z_CM);
  safeZMax = maxZ + PLAY_MARGIN_CM;

  out.printf("安全區方框: x %.1f ~ %.1f cm, z %.1f ~ %.1f cm (另外還要滿足線的張力條件)\n",
             safeXMin, safeXMax, safeZMin, safeZMax);

  reachableCount = 0;
  for (int i = 0; i < NUM_LEDS; i++) {
    ledReachable[i] = ledCanBeReached(i);
    if (ledReachable[i]) reachableCount++;
    float tL = 0, tR = 0;
    bool ok = stringTensions(LED_POS[i].x, LED_POS[i].z, tL, tR);
    out.printf("  LED%d (%.1f, %.1f)  張力 左 %.2f 右 %.2f  %s\n", i + 1, LED_POS[i].x, LED_POS[i].z,
               ok ? tL : 0.0f, ok ? tR : 0.0f,
               ledReachable[i] ? "可以碰到" : "碰不到 → 不會被選來亮 (太靠近某顆馬達正下方，線會鬆)");
  }
  if (reachableCount < 2) {
    out.printf("! 只有 %d 顆燈碰得到，遊戲沒辦法同時亮兩顆。檢查 WHALE_SPAN_CM 與 LED 座標\n", reachableCount);
  }
  if (!isSafe(INIT_X_CM, INIT_Z_CM)) {
    out.println("! 開機位置不在安全區內，鯨魚只能往中心方向移動");
  }
}

// ==========================================
// 8. 馬達
// ==========================================
void writeServoMicroseconds(int pin, int us) {
  us = constrain(us, 500, 2500);
  // 20000 µs 週期對應 2^14
  uint32_t duty = (uint32_t)us * (1UL << SERVO_PWM_RES) / 20000UL;
  ledcWrite(pin, duty);
}

// 輸入兩條線的變化速度 (cm/s，正 = 線變長)
void driveSpoolMotors(float vL_cms, float vR_cms) {
  int usL = SERVO_L_STOP_US;
  int usR = SERVO_R_STOP_US;
  if (fabsf(vL_cms) >= 0.05f) {
    float normL = constrain(vL_cms / MAX_SPOOL_SPEED_CMS, -1.0f, 1.0f);
    usL = SERVO_L_STOP_US + (int)(normL * SERVO_MAX_DELTA_US * SERVO_L_DIR);
  }
  if (fabsf(vR_cms) >= 0.05f) {
    float normR = constrain(vR_cms / MAX_SPOOL_SPEED_CMS, -1.0f, 1.0f);
    usR = SERVO_R_STOP_US + (int)(normR * SERVO_MAX_DELTA_US * SERVO_R_DIR);
  }
  writeServoMicroseconds(SERVO_L_PIN, usL);
  writeServoMicroseconds(SERVO_R_PIN, usR);
  lastUsL = usL;
  lastUsR = usR;
}

// ==========================================
// 9. 搖桿與按鈕
// ==========================================
void calibrateJoystick() {
  const int N = 64;
  long su = 0, sv = 0;
  for (int i = 0; i < N; i++) {
    su += analogRead(JOY_U_PIN);
    sv += analogRead(JOY_V_PIN);
    delay(5);
  }
  joyCenterU = (int)(su / N);
  joyCenterV = (int)(sv / N);
  // 中心值離 2048 太遠，多半是開機時有人推著搖桿或沒接
  if (joyCenterU < 1000 || joyCenterU > 3100) {
    out.printf("! 搖桿 u 中心值 %d 不合理，改用 2048 (開機時不要碰搖桿)\n", joyCenterU);
    joyCenterU = 2048;
  }
  if (joyCenterV < 1000 || joyCenterV > 3100) {
    out.printf("! 搖桿 v 中心值 %d 不合理，改用 2048 (開機時不要碰搖桿)\n", joyCenterV);
    joyCenterV = 2048;
  }
  out.printf("搖桿中心 u=%d v=%d\n", joyCenterU, joyCenterV);
}

// 回傳 -1 ~ 1 (還沒扣死區；死區在 readJoystick 用圓形的方式扣，才不會吃掉斜推的小分量)
float readAxis(int pin, int center, bool invert) {
  int raw = analogRead(pin);
  float n;
  if (raw >= center) {
    n = (float)(raw - center) / (float)max(1, 4095 - center);
  } else {
    n = (float)(raw - center) / (float)max(1, center);
  }
  n = constrain(n, -1.0f, 1.0f);
  return invert ? -n : n;
}

// 搖桿 → (u, v)，長度 0~1，方向保持原本推的方向
void readJoystick(float &u, float &v) {
  u = readAxis(JOY_U_PIN, joyCenterU, JOY_U_INVERT);
  v = readAxis(JOY_V_PIN, joyCenterV, JOY_V_INVERT);
  float mag = sqrtf(u * u + v * v);
  if (mag < JOY_DEADZONE) {
    u = 0.0f;
    v = 0.0f;
    return;
  }
  // 推到底 (含斜推超過 1) 時長度 = 1；死區外線性放大
  float k = (min(mag, 1.0f) - JOY_DEADZONE) / (1.0f - JOY_DEADZONE) / mag;
  u *= k;
  v *= k;
}

void initDebounced(Debounced &d, int pin) {
  d.pin = pin;
  d.stable = digitalRead(pin);
  d.lastRead = d.stable;
  d.lastChange = millis();
}

// 穩定狀態剛改變時回傳 true
bool updateDebounced(Debounced &d, unsigned long now) {
  int r = digitalRead(d.pin);
  if (r != d.lastRead) {
    d.lastRead = r;
    d.lastChange = now;
  }
  if (r != d.stable && now - d.lastChange >= DEBOUNCE_MS) {
    d.stable = r;
    return true;
  }
  return false;
}

// ==========================================
// 10. OLED 與分數
// ==========================================
void setupOled() {
  Wire.begin(OLED_SDA_PIN, OLED_SCL_PIN, OLED_I2C_HZ);
  uint8_t addr = 0;
  for (uint8_t a : OLED_I2C_ADDRS) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) {
      addr = a;
      break;
    }
  }
  if (addr == 0) {
    out.printf("找不到 OLED (I2C 0x3C / 0x3D)：檢查 SDA→GPIO%d、SCK→GPIO%d、VCC→3V3、GND。分數只印在序列埠\n",
               OLED_SDA_PIN, OLED_SCL_PIN);
    return;
  }
  oled.setI2CAddress(addr << 1);   // U8g2 要的是 8-bit 位址
  oled.setBusClock(OLED_I2C_HZ);
  oled.begin();                    // 會清空螢幕 (setup 裡卡一下沒關係)
  oledOk = true;
  oledDirty = true;
  out.printf("OLED 在 I2C 0x%02X (%s)\n", addr, OLED_SH1106 ? "SH1106" : "SSD1306");
}

// 在記憶體裡畫好整個畫面：左上 SCORE、右上目前亮的燈、中間大大的三位數分數
void drawOled() {
  char buf[32];
  oled.clearBuffer();

  oled.setFont(u8g2_font_6x10_tr);
  oled.drawStr(0, 10, "SCORE");
  if (litLed[0] < 0 && litLed[1] < 0) {
    snprintf(buf, sizeof(buf), "NO LED");
  } else if (litLed[0] < 0 || litLed[1] < 0) {
    snprintf(buf, sizeof(buf), "LED %d", (litLed[0] >= 0 ? litLed[0] : litLed[1]) + 1);
  } else {
    snprintf(buf, sizeof(buf), "LED %d %d", litLed[0] + 1, litLed[1] + 1);
  }
  oled.drawStr(oled.getDisplayWidth() - oled.getStrWidth(buf), 10, buf);

  oled.setFont(u8g2_font_logisoso42_tn);
  snprintf(buf, sizeof(buf), "%03d", score);
  oled.drawStr((oled.getDisplayWidth() - oled.getStrWidth(buf)) / 2, 63, buf);

  oledNextRow = 0;   // 從第一列開始重送
}

// 每次 loop 呼叫：要重畫就先畫進記憶體，然後一次只送一列到螢幕
void serviceOled() {
  if (!oledOk) return;
  if (oledDirty) {
    oledDirty = false;
    drawOled();
  }
  if (oledNextRow < oled.getBufferTileHeight()) {
    oled.updateDisplayArea(0, oledNextRow, oled.getBufferTileWidth(), 1);
    oledNextRow++;
  }
}

void resetScore() {
  score = 0;
  oledDirty = true;
}

void addPoint() {
  score = (score + 1) % 1000;   // 只顯示三位數，999 之後回到 000
  oledDirty = true;
}

// ==========================================
// 11. 燈
// ==========================================
// 從碰得到的燈裡隨機挑一顆，避開 avoidA / avoidB；優先挑離鯨魚遠一點的
int pickNewLed(int avoidA, int avoidB) {
  int cand[NUM_LEDS];
  int n = 0;
  for (int i = 0; i < NUM_LEDS; i++) {
    if (ledReachable[i] && i != avoidA && i != avoidB && distToLed(i) > 2.0f * HIT_RADIUS_CM) cand[n++] = i;
  }
  if (n == 0) {
    for (int i = 0; i < NUM_LEDS; i++) {
      if (ledReachable[i] && i != avoidA && i != avoidB) cand[n++] = i;
    }
  }
  if (n == 0) return -1;
  return cand[random(n)];
}

void lightSlot(int slot, int led) {
  litLed[slot] = led;
  oledDirty = true;   // OLED 右上角顯示目前亮的燈
  if (led < 0) {
    litArmed[slot] = false;
    return;
  }
  digitalWrite(LED_PINS[led], LED_ON_LEVEL);
  litArmed[slot] = distToLed(led) > 1.5f * HIT_RADIUS_CM;
}

void startGame() {
  for (int i = 0; i < NUM_LEDS; i++) digitalWrite(LED_PINS[i], LED_OFF_LEVEL);
  lightSlot(0, pickNewLed(-1, -1));
  lightSlot(1, pickNewLed(litLed[0], -1));
  out.print("遊戲開始，亮");
  for (int slot = 0; slot < 2; slot++) {
    if (litLed[slot] >= 0) out.printf(" LED%d", litLed[slot] + 1);
  }
  out.println();
}

void onHit(int slot) {
  int hit = litLed[slot];
  int other = litLed[1 - slot];
  digitalWrite(LED_PINS[hit], LED_OFF_LEVEL);
  addPoint();

  int next = pickNewLed(hit, other);
  if (next < 0) next = pickNewLed(other, -1);   // 只有兩顆燈碰得到時，只能再亮剛碰到的那顆
  lightSlot(slot, next);
  if (next >= 0) {
    out.printf("碰到 LED%d！分數 %03d → 改亮 LED%d\n", hit + 1, score, next + 1);
  } else {
    out.printf("碰到 LED%d！分數 %03d (沒有其他碰得到的燈可以亮)\n", hit + 1, score);
  }
}

// ==========================================
// 12. 主程式
// ==========================================
void setup() {
  rgbLedWrite(RGB_LED_PIN, 0, 0, 0);   // 沒控制時 GPIO48 浮空，RGB 燈可能吃到雜訊自己亮；送一次全黑並讓這條線保持 LOW
  // 先把所有輸出設成安全的狀態
  for (int i = 0; i < NUM_LEDS; i++) {
    pinMode(LED_PINS[i], OUTPUT);
    digitalWrite(LED_PINS[i], LED_OFF_LEVEL);
  }

  ledcAttach(SERVO_L_PIN, SERVO_PWM_FREQ, SERVO_PWM_RES);
  ledcAttach(SERVO_R_PIN, SERVO_PWM_FREQ, SERVO_PWM_RES);
  driveSpoolMotors(0.0f, 0.0f);

  pinMode(JOY_BTN_PIN, INPUT_PULLUP);
  for (int i = 0; i < NUM_LEDS; i++) pinMode(REED_PINS[i], INPUT_PULLUP);

  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  Serial0.begin(115200);
#endif
  unsigned long t0 = millis();
  while (!Serial && millis() - t0 < 1500) delay(10);

  out.println();
  out.println("鯨魚遊戲 Part 2");
  out.printf("最高移動速度 %.1f cm/s，捲線最高 %.1f cm/s\n", MAX_WHALE_SPEED_CMS, MAX_SPOOL_SPEED_CMS);
  out.println(USE_REED_SWITCHES ? "碰燈判斷：磁簧管" : "碰燈判斷：估算位置 (磁簧管未啟用)");
  setupOled();

  randomSeed(esp_random());
  analogReadResolution(12);
  out.println("校正搖桿中心，請不要碰搖桿...");
  calibrateJoystick();

  initDebounced(joyBtn, JOY_BTN_PIN);
  for (int i = 0; i < NUM_LEDS; i++) initDebounced(reeds[i], REED_PINS[i]);

  setupSafeArea();
  resetScore();
  startGame();

  lastCtrlMs = millis();
  lastStatusMs = millis();
}

void loop() {
  unsigned long now = millis();

  serviceOled();

  // 搖桿按鈕：按下 (變 LOW) 就分數歸零
  if (updateDebounced(joyBtn, now) && joyBtn.stable == LOW) {
    resetScore();
    out.println("分數歸零");
  }

  // 磁簧管
  for (int i = 0; i < NUM_LEDS; i++) {
    if (!updateDebounced(reeds[i], now) || reeds[i].stable != REED_ACTIVE_LEVEL) continue;
    if (!USE_REED_SWITCHES) {
      out.printf("磁簧管 %d 有訊號 (USE_REED_SWITCHES 是 false，先不使用)\n", i + 1);
      continue;
    }
    // 磁簧管觸發 = 磁鐵在這顆燈 REED_RANGE_CM 以內。估算位置若在這個圓外，就拉到圓上最近的點。
    // (不要直接設成燈的中心：邊緣的燈中心可能在安全區外)
    float dx = posX - LED_POS[i].x;
    float dz = posZ - LED_POS[i].z;
    float d = sqrtf(dx * dx + dz * dz);
    if (d > REED_RANGE_CM) {
      posX = LED_POS[i].x + dx / d * REED_RANGE_CM;
      posZ = LED_POS[i].z + dz / d * REED_RANGE_CM;
    }
    for (int slot = 0; slot < 2; slot++) {
      if (litLed[slot] == i) {
        onHit(slot);
        break;
      }
    }
  }

  if (now - lastCtrlMs < CTRL_INTERVAL_MS) return;
  float dt = (now - lastCtrlMs) / 1000.0f;
  lastCtrlMs = now;
  if (dt > 0.1f) dt = 0.1f;   // 迴圈被卡住過，就不要一次走太遠

  float u, v;
  readJoystick(u, v);
  float vx = u * MAX_WHALE_SPEED_CMS;
  float vz = v * MAX_WHALE_SPEED_CMS;

  float nx = posX, nz = posZ;
  if (vx != 0.0f || vz != 0.0f) {
    if (!findStep(vx, vz, dt, nx, nz)) {
      nx = posX;
      nz = posZ;
    }
  }

  bool moving = (nx != posX || nz != posZ);
  if (moving) {
    float curL, curR, nxtL, nxtR;
    stringLengths(posX, posZ, curL, curR);
    stringLengths(nx, nz, nxtL, nxtR);
    float vL = (nxtL - curL) / dt;
    float vR = (nxtR - curR) / dt;

    // 任何一條線超過捲線輪最高速度，就整步等比例縮小
    float maxV = max(fabsf(vL), fabsf(vR));
    if (maxV > MAX_SPOOL_SPEED_CMS) {
      float k = MAX_SPOOL_SPEED_CMS / maxV;
      vL *= k;
      vR *= k;
      nx = posX + (nx - posX) * k;
      nz = posZ + (nz - posZ) * k;
    }
    posX = nx;
    posZ = nz;
    driveSpoolMotors(vL, vR);
  } else {
    driveSpoolMotors(0.0f, 0.0f);
  }

  // 沒有磁簧管時：用估算位置判斷有沒有碰到亮著的燈
  if (!USE_REED_SWITCHES) {
    for (int slot = 0; slot < 2; slot++) {
      int led = litLed[slot];
      if (led < 0) continue;
      float d = distToLed(led);
      if (!litArmed[slot]) {
        if (d > 1.5f * HIT_RADIUS_CM) litArmed[slot] = true;
        continue;
      }
      if (d <= HIT_RADIUS_CM) onHit(slot);
    }
  }

  if (moving && now - lastStatusMs >= STATUS_INTERVAL_MS) {
    lastStatusMs = now;
    float lenL, lenR;
    stringLengths(posX, posZ, lenL, lenR);
    out.printf("位置 (%.1f, %.1f) cm  線長 左 %.1f 右 %.1f cm  伺服 左 %d 右 %d us  分數 %03d\n",
               posX, posZ, lenL, lenR, lastUsL, lastUsR, score);
  }
}
