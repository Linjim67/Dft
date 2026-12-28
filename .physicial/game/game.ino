// 鯨魚遊戲 (Part 2)：搖桿控制鯨魚，走過亮著的燈就得分  —  ESP32-S3 DevKitC (非 XIAO)
//
// 座標 (cm)：左馬達 (0,0)、右馬達 (37,0)，x 往右、z 往下為正。鯨魚位置 = 兩個綁點的中點 (磁鐵裝在這)。
//
// 流程
//   1. 開機：校正搖桿 (不要碰搖桿)、讀磁簧：鯨魚停在哪顆磁簧上 (那顆讀 HIGH) → 開機就知道確切位置。
//   2. 定位：沒停在磁簧上就假設鯨魚在 START (20, 20)。3 秒後自動走到定位點 = 磁簧 5 (22, 54)，路上 8 顆燈隨機亮暗。
//      開機時就停在磁簧 5 上 → 3 秒後直接開始遊戲。
//      磁簧 5 觸發 → 知道確切位置 → 開始遊戲。
//      走到了卻沒觸發 (起始位置猜錯) → 在定位點周圍繞圈找 (最遠 SEARCH_RADIUS_CM)。
//      還是找不到 → 停下來、LED5 恆亮：用搖桿自己把鯨魚開到 LED5，碰到就開始。
//      起始位置不確定 (沒有電腦可以打 pos) → 倒數或自動定位時按搖桿按鈕，一樣改成 LED5 恆亮、自己開過去。
//   3. 遊戲：同時亮 2 顆。鯨魚走過亮著的燈 → 熄滅、+1 分，2 秒後換另一顆亮。
//      一顆燈亮了 LIT_TIMEOUT_MS 還沒被碰到 → 閃 3 下後熄滅，3 秒後換另一顆亮。
//      搖桿按鈕 = 分數歸零 (遊戲中)。分數印在序列埠 (有接 OLED 也會顯示)。
//
// 位置：航位推算 (和搖桿測試一樣，把實際送出的脈寬換成線速度 × 時間) + 經過任何磁簧就用它的實測位置修正。
// 參數：讀搖桿測試 (joystick/test) save 的參數 (停止點、方向、轉速、綁點距離、搖桿設定、安全區、tmin)。
//   要調參數：燒搖桿測試 → 調好 → save → 再燒回遊戲。沒存過就用下面 DEFAULT_CONFIG。
//
// 安全 (沒有限位開關、位置是估算的)：只在安全區內移動，碰到邊界就沿邊界滑。
//   安全區 = 搖桿測試的方框 ∩ (燈的外框再往外 PLAY_MARGIN_CM，且 z >= TOP_LIMIT_Z_CM)，
//   而且兩條線的張力都在 tmin ~ MAX_TENSION 倍鯨魚重量之間。碰不到的燈不會被選來亮。
//
// 接線
//   MG996R 左 / 右 訊號      GPIO 5 / 6        (電源直接從 5V 變壓器，GND 共地)
//   搖桿 u / v / 按鈕        GPIO 1 / 2 / 42   (搖桿 VCC → 3V3)
//   LED 1~8                 GPIO 7 16 18 17 9 8 10 11   (長腳接 3V3、短腳經電阻接 GPIO，LOW = 亮)
//   磁簧 1~8                GPIO 12 13 14 3 41 40 39 38 (內建上拉)
//   OLED (可以不接) SDA/SCK  GPIO 21 / 47      (VCC → 3V3，需要 U8g2 函式庫)
//
// 序列埠 115200 指令 (USB 口和 UART 口都可以)：
//   Enter (空白行)  停止 (馬達停、遊戲暫停)        pos <x> <z>  告訴程式鯨魚現在在哪
//   home            重新定位                        start        不定位，直接開始遊戲
//   s               狀態                            h            說明

#include <Arduino.h>
#include <Preferences.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <esp_random.h>
#include <math.h>

// 型別要放在第一個函式前面 (Arduino 會把自動產生的函式宣告插在那裡)
// MotorCfg / Config 必須和 joystick/test 一模一樣：兩個程式讀同一份存檔
struct MotorCfg {
  int stopUs;    // 停止脈寬
  int dir;       // +1：脈寬 > 停止值時放線；-1：脈寬 > 停止值時收線
  float rpm;     // 脈寬 = 停止值 ± rangeUs 時的轉速
  int dbUs;      // 死區補償
  int rangeUs;   // 最高速對應的脈寬偏移
};

struct Config {
  uint32_t magic;
  float distCm;
  float spanCm;
  float spoolRadiusCm;
  MotorCfg m[2];
  float vmaxCms;
  float joyDeadzone;
  bool invU;
  bool invV;
  float boxXMin, boxXMax, boxZMin, boxZMax;
};

struct Plan {
  float nx, nz;   // 下一步位置
  float vL, vR;   // 兩條線的線速度 (cm/s，正 = 放線)
};

struct ReedRef {
  int idle;                   // 沒有磁鐵時的準位 (= REED_ACTIVE_LEVEL 的相反)
  int lastRead;
  unsigned long lastChange;
  bool active;
  uint32_t count;
};

enum Phase {
  PH_COUNTDOWN,   // 開機後等幾秒再開始定位
  PH_HOMING,      // 自動走向定位點
  PH_SEARCH,      // 在定位點周圍繞圈找
  PH_MANUAL,      // 找不到：用搖桿自己開到定位點
  PH_PLAY,        // 遊戲中
  PH_STOPPED      // Enter 停止
};

enum SlotState { SLOT_EMPTY, SLOT_LIT, SLOT_BLINK, SLOT_WAIT };

struct Slot {
  SlotState st;
  int led;            // 亮 / 閃的那顆 (-1 = 沒有)
  int lastLed;        // 上一顆 (挑下一顆時避開)
  unsigned long t;    // LIT：亮起的時間；BLINK：開始閃的時間；WAIT：什麼時候亮下一顆
  bool armed;         // 用估算位置判斷碰到時：鯨魚要先離開燈附近
};

// ==========================================
// 1. 腳位
// ==========================================
const int SERVO_PIN[2] = {5, 6};
const int JOY_U_PIN = 1;      // ADC1_CH0
const int JOY_V_PIN = 2;      // ADC1_CH1
const int JOY_BTN_PIN = 42;   // 按下接 GND (內建上拉)
const int RGB_LED_PIN = 48;   // 板上 RGB 燈 (WS2812)，開機時關掉

const int NUM = 8;
const int LED_PINS[NUM] = {7, 16, 18, 17, 9, 8, 10, 11};   // 2026-12-28：3↔4、5↔6 對調 (照實際接線)
const int REED_PINS[NUM] = {12, 13, 14, 3, 41, 40, 39, 38};
const int LED_ON_LEVEL = LOW;   // LED 長腳接 3V3、短腳經電阻接腳位 → LOW = 亮
const int LED_OFF_LEVEL = HIGH;

// 壞掉 / 先不用的燈改 false，遊戲就不會選它 (磁簧還是會拿來修正位置)
const bool LED_USABLE[NUM] = {true, true, true, true, true, true, true, true};

const int OLED_SDA_PIN = 21;
const int OLED_SCL_PIN = 47;
#define OLED_SH1106 0                        // 0 = SSD1306 (0.96 吋常見)，1 = SH1106 (1.3 吋常見)
const uint32_t OLED_I2C_HZ = 400000;
const uint8_t OLED_I2C_ADDRS[] = {0x3C, 0x3D};

// ==========================================
// 2. 位置 (2026-12-28 實測)
// ==========================================
const float LAYOUT_DIST_CM = 37.0f;   // 下面的座標是在馬達間距 37 cm 量的
// 第 n 個磁簧和第 n 顆 LED 在同一個位置
const float POS_X[NUM] = {29.5f, 8.5f, 27.0f, 33.0f, 22.0f, 11.5f, 27.0f, 11.0f};
const float POS_Z[NUM] = {22.5f, 20.5f, 41.5f, 14.0f, 54.0f, 44.5f, 63.0f, 64.0f};

const float START_X_CM = 20.0f;   // 開機時假設鯨魚在這 (不對的話開機後打 pos x z)
const float START_Z_CM = 20.0f;
const int HOME_REED = 4;          // 定位點 = 磁簧 5 (22, 54)：周圍 6.5 cm 都在安全區，繞圈找也安全

// ==========================================
// 3. 遊戲與定位參數
// ==========================================
const unsigned long COUNTDOWN_MS = 3000;       // 開機後等多久才自動定位
const float HOME_SPEED_CMS = 3.0f;             // 定位時的移動速度
const float SEARCH_STEP_CM = 1.5f;             // 繞圈找：每圈半徑加多少 (要小於 2 倍磁簧感應距離)
const float SEARCH_RADIUS_CM = 6.0f;           // 繞圈找最遠到定位點多遠
const float SEARCH_SAFE_MARGIN_CM = 3.0f;      // 繞圈找的點周圍這麼遠都要在安全區 (真的鯨魚可能已經偏了幾 cm)
const unsigned long STUCK_MS = 2500;           // 這麼久沒更靠近目標 = 走不過去，換下一個目標

const unsigned long LIT_TIMEOUT_MS = 15000;    // 燈亮這麼久沒被碰到 → 閃爍後熄滅
const unsigned long NEXT_AFTER_HIT_MS = 2000;  // 碰到後隔多久亮下一顆
const unsigned long NEXT_AFTER_MISS_MS = 3000; // 閃完熄滅後隔多久亮下一顆
const int BLINK_TIMES = 3;
const unsigned long BLINK_HALF_MS = 250;       // 閃爍：亮 250 ms、滅 250 ms
const unsigned long TWINKLE_MIN_MS = 150;      // 定位時燈隨機亮暗：每顆隔 150~700 ms 換一次
const unsigned long TWINKLE_MAX_MS = 700;

const float REF_RANGE_CM = 1.0f;          // 磁簧感應得到磁鐵的距離 (請實測)
const float REF_MAX_ERR_CM = 8.0f;        // 遊戲中估算和磁簧差超過這個 → 當作誤觸，不修正
// 估算位置離亮著的燈這麼近也算碰到。0 = 只看磁簧 (建議：估算會因為轉速不準而跑掉，玩家是看著鯨魚開的)。
// 某個磁簧壞了又想讓那顆燈能玩，可以改成 0.8 (要比磁簧感應距離小，磁簧才會先觸發、順便修正位置)
const float HIT_BY_ESTIMATE_CM = 0.0f;

const float PLAY_MARGIN_CM = 2.0f;        // 燈的外框再往外留的活動空間
const float TOP_LIMIT_Z_CM = 12.0f;       // 永遠不比這更靠近馬達連線
const float MAX_TENSION = 2.5f;           // 每條線最多承受鯨魚重量的 2.5 倍

// ==========================================
// 4. 馬達 (預設值 = 2026-12-28 搖桿測試的結果；有 save 過就用存檔)
// ==========================================
const int SERVO_PWM_FREQ = 50;   // 週期 20000 µs
const int SERVO_PWM_RES = 14;
const uint32_t CONFIG_MAGIC = 0x4A4F5901;   // 和 joystick/test 一樣
const float DEFAULT_MIN_TENSION = 0.12f;
const float MIN_SPOOL_CMS = 0.05f;
const unsigned long CTRL_MS = 20;
const float CTRL_S = CTRL_MS / 1000.0f;
const unsigned long DEBOUNCE_MS = 30;
const unsigned long REED_DEBOUNCE_MS = 20;
// 這批磁簧模組：沒有磁鐵 = LOW、磁鐵靠近 = HIGH (2026-12-28：兩次開機各只有一顆讀 HIGH，就是鯨魚停著的那顆)。
// 用固定準位，不拿開機時讀到的當「沒磁鐵」：開機時鯨魚停在磁簧上也不會記反，而且開機就知道鯨魚在哪
const int REED_ACTIVE_LEVEL = HIGH;

const Config DEFAULT_CONFIG = {
    CONFIG_MAGIC,
    37.0f,   // distCm
    11.5f,   // spanCm
    2.0f,    // spoolRadiusCm (20 mm)
    {
        {1500, 1, 39.4f, 0, 500},    // 左
        {1500, -1, 29.5f, 0, 500},   // 右
    },
    8.0f,    // vmaxCms
    0.15f,   // joyDeadzone
    false,   // invU
    false,   // invV
    2.0f, 35.0f, 8.0f, 70.0f,
};

// ==========================================
// 5. 序列埠：USB 口與 UART 口同時輸出
// ==========================================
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
DualOut out;
Preferences prefs;

// ==========================================
// 6. 狀態
// ==========================================
Config cfg = DEFAULT_CONFIG;
float minTension = DEFAULT_MIN_TENSION;
float boxXMin, boxXMax, boxZMin, boxZMax;   // 遊戲用的安全區方框
bool ledReachable[NUM];

Phase phase = PH_COUNTDOWN;
unsigned long phaseStartMs = 0;
bool pulsesOn = false;   // 開機時完全不送脈衝；馬達動過之後，停止時改送停止脈寬

float posX = START_X_CM, posZ = START_Z_CM;   // 估算的鯨魚位置
float lenL = 0.0f, lenR = 0.0f;               // 估算的線長
float lastUs[2] = {0, 0};
float vEff[2] = {0, 0};                       // 目前送出的脈寬在模型裡的線速度 (cm/s)
float velX = 0.0f, velZ = 0.0f;               // 估算位置的移動速度 (cm/s)
unsigned long lastIntegrateMs = 0;

// 走向目標點 (定位用)
float tgtX = 0.0f, tgtZ = 0.0f;
float tgtBest = 1e9f;
unsigned long tgtBestMs = 0;
const int MAX_WAYPOINTS = 96;
float wpX[MAX_WAYPOINTS], wpZ[MAX_WAYPOINTS];
int wpCount = 0, wpIdx = 0;

ReedRef reeds[NUM];

Slot slots[2];
int score = 0;
int misses = 0;
bool ledOut[NUM];                // 目前送出的 LED 狀態
bool twinkleOn[NUM];
unsigned long twinkleNext[NUM];

int joyCenterU = 2048, joyCenterV = 2048;
bool joyCalOk = false;
int btnStable = HIGH, btnLastRead = HIGH;
unsigned long btnLastChange = 0;

unsigned long lastCtrlMs = 0, lastStatusMs = 0;

char lineBuf[64];
uint8_t lineLen = 0;
unsigned long lastCharMs = 0;
bool lastWasCR = false;

#if OLED_SH1106
U8G2_SH1106_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE, OLED_SCL_PIN, OLED_SDA_PIN);
#else
U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE, OLED_SCL_PIN, OLED_SDA_PIN);
#endif
bool oledOk = false;
bool oledDirty = false;
int oledNextRow = 0;

// ==========================================
// 7. 幾何與安全 (和 joystick/test 一樣)
// ==========================================
float halfSpan() { return cfg.spanCm * 0.5f; }

float spoolMaxCms(int i) { return cfg.m[i].rpm / 60.0f * 2.0f * PI * cfg.spoolRadiusCm; }

void lengthsAt(float x, float z, float &L, float &R) {
  float aL = x - halfSpan();
  float aR = cfg.distCm - x - halfSpan();
  L = sqrtf(aL * aL + z * z);
  R = sqrtf(aR * aR + z * z);
}

// 由兩條線長反推位置 (鯨魚保持水平)。做不到回傳 false
bool forwardKin(float L, float R, float &x, float &z) {
  float d = cfg.distCm - 2.0f * halfSpan();
  if (d < 1.0f) return false;
  float a = (d + (L * L - R * R) / d) * 0.5f;
  float zz = L * L - a * a;
  if (zz < 0.01f) return false;
  z = sqrtf(zz);
  x = a + halfSpan();
  return true;
}

// 兩條線的張力 (以鯨魚重量為 1)，只看力平衡。<= 0 代表那條線會鬆
bool tensions(float x, float z, float &tL, float &tR) {
  float aL = x - halfSpan();
  float aR = cfg.distCm - x - halfSpan();
  float L = sqrtf(aL * aL + z * z);
  float R = sqrtf(aR * aR + z * z);
  if (L < 0.01f || R < 0.01f) return false;
  float uLx = -aL / L, uLz = -z / L;
  float uRx = aR / R, uRz = -z / R;
  float det = uLx * uRz - uRx * uLz;
  if (fabsf(det) < 1e-6f) return false;
  tL = uRx / det;
  tR = -uLx / det;
  return true;
}

bool isSafe(float x, float z) {
  if (x < boxXMin || x > boxXMax || z < boxZMin || z > boxZMax) return false;
  float tL, tR;
  if (!tensions(x, z, tL, tR)) return false;
  return tL >= minTension && tR >= minTension && tL <= MAX_TENSION && tR <= MAX_TENSION;
}

// 離安全區多遠 (0 = 在裡面)
float violation(float x, float z) {
  float v = max(0.0f, boxXMin - x) + max(0.0f, x - boxXMax) + max(0.0f, boxZMin - z) + max(0.0f, z - boxZMax);
  float tL, tR;
  if (!tensions(x, z, tL, tR)) return 1e6f;
  v += 50.0f * (max(0.0f, minTension - tL) + max(0.0f, minTension - tR) + max(0.0f, tL - MAX_TENSION) +
                max(0.0f, tR - MAX_TENSION));
  return v;
}

// 安全區外 (例如位置修正後落在邊緣) 時，只准走離安全區更近的方向
bool stepAllowed(float cx, float cz, float nx, float nz) {
  if (isSafe(nx, nz)) return true;
  if (!isSafe(cx, cz)) return violation(nx, nz) < violation(cx, cz);
  return false;
}

// 被安全區擋住時，把方向往左右轉 15° … 75° 再試 (長度乘 cos)，沿著邊界滑。-1 = 走不了
int findStep(float vx, float vz, float dt, float &nx, float &nz) {
  for (int k = 0; k <= 5; k++) {
    for (int sgn = -1; sgn <= 1; sgn += 2) {
      if (k == 0 && sgn > 0) continue;
      float ang = sgn * k * (15.0f * DEG_TO_RAD);
      float c = cosf(ang), s = sinf(ang);
      float tx = posX + (vx * c - vz * s) * c * dt;
      float tz = posZ + (vx * s + vz * c) * c * dt;
      if (stepAllowed(posX, posZ, tx, tz)) {
        nx = tx;
        nz = tz;
        return k;
      }
    }
  }
  return -1;
}

float distTo(int i) {
  float dx = posX - POS_X[i], dz = posZ - POS_Z[i];
  return sqrtf(dx * dx + dz * dz);
}

// 燈本身在安全區內，或燈周圍磁簧感應得到的範圍內 (留 10%) 有安全的點，就算碰得到
bool ledCanBeReached(int i) {
  if (isSafe(POS_X[i], POS_Z[i])) return true;
  for (int r = 1; r <= 4; r++) {
    float rad = REF_RANGE_CM * 0.9f * r / 4.0f;
    for (int a = 0; a < 24; a++) {
      float ang = a * (2.0f * PI / 24.0f);
      if (isSafe(POS_X[i] + rad * cosf(ang), POS_Z[i] + rad * sinf(ang))) return true;
    }
  }
  return false;
}

void setupSafeArea() {
  float minX = POS_X[0], maxX = POS_X[0], minZ = POS_Z[0], maxZ = POS_Z[0];
  for (int i = 1; i < NUM; i++) {
    minX = min(minX, POS_X[i]);
    maxX = max(maxX, POS_X[i]);
    minZ = min(minZ, POS_Z[i]);
    maxZ = max(maxZ, POS_Z[i]);
  }
  boxXMin = max(cfg.boxXMin, minX - PLAY_MARGIN_CM);
  boxXMax = min(cfg.boxXMax, maxX + PLAY_MARGIN_CM);
  boxZMin = max(cfg.boxZMin, max(minZ - PLAY_MARGIN_CM, TOP_LIMIT_Z_CM));
  boxZMax = min(cfg.boxZMax, maxZ + PLAY_MARGIN_CM);
  out.printf("安全區：x %.1f~%.1f、z %.1f~%.1f cm，張力 %.2f~%.1f 倍重量\n", boxXMin, boxXMax, boxZMin, boxZMax,
             minTension, MAX_TENSION);
  int n = 0;
  for (int i = 0; i < NUM; i++) {
    ledReachable[i] = ledCanBeReached(i);
    float tL = 0, tR = 0;
    bool ok = tensions(POS_X[i], POS_Z[i], tL, tR);
    const char *note = !LED_USABLE[i] ? "不使用 (LED_USABLE = false)"
                       : ledReachable[i] ? "可以碰到"
                                         : "碰不到 → 不會被選來亮 (太靠近某顆馬達正下方，線會鬆)";
    out.printf("  %d (%4.1f, %4.1f)  張力 左 %5.2f 右 %5.2f  %s%s\n", i + 1, POS_X[i], POS_Z[i], ok ? tL : 0.0f,
               ok ? tR : 0.0f, note, i == HOME_REED ? "  ← 定位點" : "");
    if (LED_USABLE[i] && ledReachable[i]) n++;
  }
  if (n < 2) out.printf("! 只有 %d 顆燈能用，沒辦法同時亮兩顆\n", n);
  if (!isSafe(POS_X[HOME_REED], POS_Z[HOME_REED])) out.println("! 定位點不在安全區內，定位會失敗");
}

// ==========================================
// 8. 馬達 (和 joystick/test 一樣)
// ==========================================
float pulseFor(int i, float vCms) {
  const MotorCfg &m = cfg.m[i];
  if (fabsf(vCms) < MIN_SPOOL_CMS) return (float)m.stopUs;
  float frac = min(fabsf(vCms) / spoolMaxCms(i), 1.0f);
  float off = m.dbUs + frac * (m.rangeUs - m.dbUs);
  int sgn = (vCms > 0.0f ? 1 : -1) * m.dir;
  return m.stopUs + sgn * off;
}

float modelSpeed(int i, float us) {
  const MotorCfg &m = cfg.m[i];
  float off = (us - m.stopUs) * m.dir;
  float a = fabsf(off);
  if (a <= m.dbUs) return 0.0f;
  float frac = min((a - m.dbUs) / (float)(m.rangeUs - m.dbUs), 1.0f);
  return (off > 0.0f ? 1.0f : -1.0f) * frac * spoolMaxCms(i);
}

// us <= 0：不送脈衝。回傳實際送出的脈寬 (四捨五入到 LEDC 最接近的一格)
float writeUs(int i, float us) {
  if (us <= 0.0f) {
    ledcWrite(SERVO_PIN[i], 0);
    lastUs[i] = 0.0f;
    return 0.0f;
  }
  us = constrain(us, 500.0f, 2500.0f);
  uint32_t duty = (uint32_t)lroundf(us * (float)(1UL << SERVO_PWM_RES) / 20000.0f);
  ledcWrite(SERVO_PIN[i], duty);
  lastUs[i] = duty * 20000.0f / (float)(1UL << SERVO_PWM_RES);
  return lastUs[i];
}

// 航位推算：把上一段 (目前的 vEff × 經過的時間) 加進線長，再反推位置
void integrateNow() {
  unsigned long now = millis();
  float dt = (now - lastIntegrateMs) / 1000.0f;
  lastIntegrateMs = now;
  if (dt <= 0.0f) return;
  if (vEff[0] == 0.0f && vEff[1] == 0.0f) {
    velX = velZ = 0.0f;
    return;
  }
  lenL += vEff[0] * dt;
  lenR += vEff[1] * dt;
  float x, z;
  if (forwardKin(lenL, lenR, x, z)) {
    velX = (x - posX) / dt;
    velZ = (z - posZ) / dt;
    posX = x;
    posZ = z;
  }
}

void setMotors(float usL, float usR) {
  integrateNow();
  float req[2] = {usL, usR};
  for (int i = 0; i < 2; i++) {
    float sent = writeUs(i, req[i]);
    bool still = req[i] <= 0.0f || req[i] == (float)cfg.m[i].stopUs;
    vEff[i] = still ? 0.0f : modelSpeed(i, sent);
  }
}

void driveSpools(float vL, float vR) {
  pulsesOn = true;
  setMotors(pulseFor(0, vL), pulseFor(1, vR));
}

void holdStill() {
  setMotors(pulsesOn ? (float)cfg.m[0].stopUs : 0.0f, pulsesOn ? (float)cfg.m[1].stopUs : 0.0f);
}

bool moving() { return vEff[0] != 0.0f || vEff[1] != 0.0f; }

// 走到 (nx,nz) 這一步要的兩條線速度；任何一顆超過最高速度就整步等比例縮短
void planTo(float nx, float nz, float dt, Plan &p) {
  float tL, tR;
  lengthsAt(nx, nz, tL, tR);
  float vL = (tL - lenL) / dt;
  float vR = (tR - lenR) / dt;
  float k = max(fabsf(vL) / spoolMaxCms(0), fabsf(vR) / spoolMaxCms(1));
  if (k > 1.0f) {
    nx = posX + (nx - posX) / k;
    nz = posZ + (nz - posZ) / k;
    lengthsAt(nx, nz, tL, tR);
    vL = (tL - lenL) / dt;
    vR = (tR - lenR) / dt;
  }
  p.nx = nx;
  p.nz = nz;
  p.vL = vL;
  p.vR = vR;
}

// 以速度 (vx,vz) 走一步 (會沿安全區邊界滑)。走不了回傳 false
bool moveWithVelocity(float vx, float vz) {
  float nx, nz;
  if (findStep(vx, vz, CTRL_S, nx, nz) < 0) {
    holdStill();
    return false;
  }
  Plan p;
  planTo(nx, nz, CTRL_S, p);
  driveSpools(p.vL, p.vR);
  return true;
}

void setPosition(float x, float z) {
  integrateNow();
  posX = x;
  posZ = z;
  lengthsAt(posX, posZ, lenL, lenR);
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
  joyCalOk = joyCenterU >= 1000 && joyCenterU <= 3100 && joyCenterV >= 1000 && joyCenterV <= 3100;
  out.printf("搖桿中心 u=%d v=%d%s\n", joyCenterU, joyCenterV,
             joyCalOk ? "  OK" : "\n! 中心值不合理 (沒接好或開機時有人推著)：搖桿先不能用，重開機再試");
}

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

// 搖桿 → (u, v)：圓形死區，死區外線性放大；剛好停在死區邊緣的小晃動當作沒推
void readJoystick(float &u, float &v) {
  u = 0.0f;
  v = 0.0f;
  if (!joyCalOk) return;
  float ru = readAxis(JOY_U_PIN, joyCenterU, cfg.invU);
  float rv = readAxis(JOY_V_PIN, joyCenterV, cfg.invV);
  float mag = sqrtf(ru * ru + rv * rv);
  if (mag < cfg.joyDeadzone) return;
  float outMag = (min(mag, 1.0f) - cfg.joyDeadzone) / (1.0f - cfg.joyDeadzone);
  if (outMag < 0.03f) return;
  u = ru * outMag / mag;
  v = rv * outMag / mag;
}

// 搖桿操控一步 (v 為正 → z 變大 → 往下)
void tickJoystick() {
  float u, v;
  readJoystick(u, v);
  if (u == 0.0f && v == 0.0f) {
    holdStill();
    return;
  }
  moveWithVelocity(u * cfg.vmaxCms, v * cfg.vmaxCms);
}

void resetScore();
void skipHoming();

// 按鈕：遊戲中 = 分數歸零；倒數 / 自動定位中 = 跳過自動定位，改成用搖桿自己開到定位點
void serviceButton() {
  int r = digitalRead(JOY_BTN_PIN);
  unsigned long now = millis();
  if (r != btnLastRead) {
    btnLastRead = r;
    btnLastChange = now;
  }
  if (r == btnStable || now - btnLastChange < DEBOUNCE_MS) return;
  btnStable = r;
  if (r != LOW) return;
  if (phase == PH_PLAY) {
    resetScore();
    out.println("按鈕 → 分數歸零");
  } else if (phase == PH_COUNTDOWN || phase == PH_HOMING || phase == PH_SEARCH) {
    skipHoming();
  }
}

// ==========================================
// 10. OLED 與分數 (沒接 OLED 也能玩，分數印在序列埠)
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
    out.println("沒有 OLED：分數只印在序列埠");
    return;
  }
  oled.setI2CAddress(addr << 1);
  oled.setBusClock(OLED_I2C_HZ);
  oled.begin();
  oledOk = true;
  oledDirty = true;
  out.printf("OLED 在 I2C 0x%02X (%s)\n", addr, OLED_SH1106 ? "SH1106" : "SSD1306");
}

void drawOled() {
  char buf[32];
  oled.clearBuffer();
  oled.setFont(u8g2_font_6x10_tr);
  oled.drawStr(0, 10, phase == PH_PLAY ? "SCORE" : (phase == PH_MANUAL ? "GO TO LED5" : "HOMING"));
  int a = slots[0].st == SLOT_LIT ? slots[0].led : -1;
  int b = slots[1].st == SLOT_LIT ? slots[1].led : -1;
  if (phase != PH_PLAY || (a < 0 && b < 0)) {
    buf[0] = 0;
  } else if (a < 0 || b < 0) {
    snprintf(buf, sizeof(buf), "LED %d", (a >= 0 ? a : b) + 1);
  } else {
    snprintf(buf, sizeof(buf), "LED %d %d", a + 1, b + 1);
  }
  oled.drawStr(oled.getDisplayWidth() - oled.getStrWidth(buf), 10, buf);
  oled.setFont(u8g2_font_logisoso42_tn);
  snprintf(buf, sizeof(buf), "%03d", score % 1000);
  oled.drawStr((oled.getDisplayWidth() - oled.getStrWidth(buf)) / 2, 63, buf);
  oledNextRow = 0;
}

// 畫面先畫在記憶體裡，每次 loop 只送一列 (約 3 ms)，不會卡住馬達控制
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
  misses = 0;
  oledDirty = true;
}

// ==========================================
// 11. 燈
// ==========================================
// 這顆燈現在應該亮嗎
bool ledWanted(int i, unsigned long now) {
  switch (phase) {
    case PH_COUNTDOWN:
    case PH_HOMING:
    case PH_SEARCH:
      return twinkleOn[i];
    case PH_MANUAL:
      return i == HOME_REED;   // 定位點的燈恆亮：把鯨魚開過去
    case PH_PLAY:
      for (int s = 0; s < 2; s++) {
        const Slot &sl = slots[s];
        if (sl.led != i) continue;
        if (sl.st == SLOT_LIT) return true;
        if (sl.st == SLOT_BLINK) return ((now - sl.t) / BLINK_HALF_MS) % 2 == 1;   // 先滅再亮，才看得出閃 3 下
      }
      return false;
    default:
      return false;
  }
}

void serviceLeds(unsigned long now) {
  bool tw = phase == PH_COUNTDOWN || phase == PH_HOMING || phase == PH_SEARCH;
  for (int i = 0; i < NUM; i++) {
    if (tw && (long)(now - twinkleNext[i]) >= 0) {
      twinkleOn[i] = !twinkleOn[i];
      twinkleNext[i] = now + TWINKLE_MIN_MS + (unsigned long)random(TWINKLE_MAX_MS - TWINKLE_MIN_MS);
    }
    bool want = ledWanted(i, now);
    if (want != ledOut[i]) {
      ledOut[i] = want;
      digitalWrite(LED_PINS[i], want ? LED_ON_LEVEL : LED_OFF_LEVEL);
    }
  }
}

// 從能用的燈裡挑一顆，避開 a、b；優先挑離鯨魚遠一點的
int pickLed(int a, int b) {
  int cand[NUM];
  int n = 0;
  for (int pass = 0; pass < 2 && n == 0; pass++) {
    for (int i = 0; i < NUM; i++) {
      if (!LED_USABLE[i] || !ledReachable[i] || i == a || i == b) continue;
      if (pass == 0 && distTo(i) < 3.0f * REF_RANGE_CM + HIT_BY_ESTIMATE_CM) continue;
      cand[n++] = i;
    }
  }
  return n ? cand[random(n)] : -1;
}

// 另一個 slot 正在用 (亮著或閃著) 的燈
int ledInUse(int s) {
  const Slot &o = slots[1 - s];
  return (o.st == SLOT_LIT || o.st == SLOT_BLINK) ? o.led : -1;
}

void lightSlot(int s, unsigned long now) {
  Slot &sl = slots[s];
  int led = pickLed(ledInUse(s), sl.lastLed);
  if (led < 0) led = pickLed(ledInUse(s), -1);   // 能用的燈太少，只好再亮同一顆
  if (led < 0) {
    sl.st = SLOT_WAIT;
    sl.t = now + 1000;   // 沒燈可亮，1 秒後再試
    return;
  }
  sl.st = SLOT_LIT;
  sl.led = led;
  sl.t = now;
  sl.armed = distTo(led) > 2.0f * HIT_BY_ESTIMATE_CM;
  oledDirty = true;
  out.printf("→ LED%d 亮\n", led + 1);
}

void onHit(int s, const char *how) {
  Slot &sl = slots[s];
  unsigned long now = millis();
  score++;
  out.printf("碰到 LED%d (%s)！分數 %d   (%.1f 秒)\n", sl.led + 1, how, score, (now - sl.t) / 1000.0f);
  sl.lastLed = sl.led;
  sl.led = -1;
  sl.st = SLOT_WAIT;
  sl.t = now + NEXT_AFTER_HIT_MS;
  oledDirty = true;
}

void onTimeout(int s, unsigned long now) {
  Slot &sl = slots[s];
  misses++;
  out.printf("LED%d 亮了 %lu 秒沒碰到 → 閃 %d 下熄滅 (錯過 %d 次)\n", sl.led + 1, LIT_TIMEOUT_MS / 1000, BLINK_TIMES,
             misses);
  sl.st = SLOT_BLINK;
  sl.t = now;
  oledDirty = true;
}

void serviceSlots(unsigned long now) {
  if (phase != PH_PLAY) return;
  for (int s = 0; s < 2; s++) {
    Slot &sl = slots[s];
    if (sl.st == SLOT_LIT && now - sl.t >= LIT_TIMEOUT_MS) {
      onTimeout(s, now);
    } else if (sl.st == SLOT_BLINK && now - sl.t >= (unsigned long)BLINK_TIMES * 2 * BLINK_HALF_MS) {
      sl.lastLed = sl.led;
      sl.led = -1;
      sl.st = SLOT_WAIT;
      sl.t = now + NEXT_AFTER_MISS_MS;
    } else if (sl.st == SLOT_WAIT && (long)(now - sl.t) >= 0) {
      lightSlot(s, now);
    }
  }
}

// 用估算位置判斷碰到 (磁簧之外的備援)
void checkEstimateHits() {
  if (phase != PH_PLAY || HIT_BY_ESTIMATE_CM <= 0.0f) return;
  for (int s = 0; s < 2; s++) {
    Slot &sl = slots[s];
    if (sl.st != SLOT_LIT) continue;
    float d = distTo(sl.led);
    if (!sl.armed) {
      if (d > 2.0f * HIT_BY_ESTIMATE_CM) sl.armed = true;
      continue;
    }
    if (d <= HIT_BY_ESTIMATE_CM) onHit(s, "估算位置");
  }
}

void startGame(const char *why) {
  holdStill();
  phase = PH_PLAY;
  phaseStartMs = millis();
  resetScore();
  unsigned long now = millis();
  for (int s = 0; s < 2; s++) slots[s] = Slot{SLOT_EMPTY, -1, -1, 0, false};
  out.printf("%s，位置 (%.1f, %.1f)。遊戲開始！\n", why, posX, posZ);
  lightSlot(0, now);
  lightSlot(1, now);
}

// ==========================================
// 12. 定位 (走到定位點，靠磁簧得到確切位置)
// ==========================================
void setTarget(float x, float z) {
  tgtX = x;
  tgtZ = z;
  tgtBest = 1e9f;
  tgtBestMs = millis();
}

// 往目標走一步。回傳 0 = 還在走、1 = 到了、2 = 卡住 (一直沒更靠近)
int stepToward(float speed) {
  float dx = tgtX - posX, dz = tgtZ - posZ;
  float d = sqrtf(dx * dx + dz * dz);
  unsigned long now = millis();
  if (d < tgtBest - 0.1f) {
    tgtBest = d;
    tgtBestMs = now;
  }
  if (d < 0.05f) {
    holdStill();
    return 1;
  }
  if (now - tgtBestMs > STUCK_MS) {
    holdStill();
    return 2;
  }
  float v = min(speed, d / CTRL_S);
  if (!moveWithVelocity(dx / d * v, dz / d * v)) return 0;   // 這一步走不了：等卡住判斷
  if (!moving()) {   // 剩下的距離太短，馬達已經動不了 = 到了
    return 1;
  }
  return 0;
}

void startHoming(const char *why) {
  if (reeds[HOME_REED].active) {   // 鯨魚已經停在定位點的磁簧上
    holdStill();
    setPosition(POS_X[HOME_REED], POS_Z[HOME_REED]);
    startGame("鯨魚已經在定位點");
    return;
  }
  phase = PH_HOMING;
  phaseStartMs = millis();
  setTarget(POS_X[HOME_REED], POS_Z[HOME_REED]);
  out.printf("%s：從估算位置 (%.1f, %.1f) 走到定位點 = 磁簧 %d (%.1f, %.1f)\n", why, posX, posZ, HOME_REED + 1,
             POS_X[HOME_REED], POS_Z[HOME_REED]);
}

// (x,z) 周圍半徑 m 以內都在安全區
bool safeWithMargin(float x, float z, float m) {
  if (!isSafe(x, z)) return false;
  for (int a = 0; a < 16; a++) {
    float ang = a * (2.0f * PI / 16.0f);
    if (!isSafe(x + m * cosf(ang), z + m * sinf(ang))) return false;
  }
  return true;
}

// 繞圈找：定位點周圍半徑 1.5、3、4.5、6 cm 的圈，每圈的點間隔 SEARCH_STEP_CM。
// 只留周圍 SEARCH_SAFE_MARGIN_CM 都安全的點：估算和真的差了幾 cm 時，真的鯨魚也不會被帶到線會鬆的地方
void buildSearch() {
  wpCount = 0;
  float cx = POS_X[HOME_REED], cz = POS_Z[HOME_REED];
  for (float r = SEARCH_STEP_CM; r <= SEARCH_RADIUS_CM + 0.001f; r += SEARCH_STEP_CM) {
    int n = (int)ceilf(2.0f * PI * r / SEARCH_STEP_CM);
    for (int k = 0; k <= n && wpCount < MAX_WAYPOINTS; k++) {   // k = n 回到這圈起點，圈才完整
      float a = 2.0f * PI * k / n;
      float x = cx + r * cosf(a), z = cz + r * sinf(a);
      if (!safeWithMargin(x, z, SEARCH_SAFE_MARGIN_CM)) continue;
      wpX[wpCount] = x;
      wpZ[wpCount] = z;
      wpCount++;
    }
  }
}

void enterManual() {
  holdStill();
  phase = PH_MANUAL;
  phaseStartMs = millis();
}

// 起始位置不確定 (沒有電腦可以打 pos) 時按搖桿按鈕：不自動走，直接讓玩家自己開
void skipHoming() {
  if (reeds[HOME_REED].active) {
    holdStill();
    setPosition(POS_X[HOME_REED], POS_Z[HOME_REED]);
    startGame("按鈕：鯨魚已經在定位點");
    return;
  }
  enterManual();
  out.printf("按鈕 → 跳過自動定位：用搖桿把鯨魚開到 LED%d (恆亮) 那裡，碰到就開始遊戲\n", HOME_REED + 1);
  out.printf("  估算位置還是 (%.1f, %.1f)：推不動的方向是程式以為到邊界了，換個方向繞，或先經過任何一顆燈 (磁簧會修正位置)\n",
             posX, posZ);
}

void homingFailed() {
  enterManual();
  out.printf("! 找不到定位點 (磁簧 %d 一直沒觸發)：起始位置可能差太多，或磁簧 %d 沒接好。\n", HOME_REED + 1,
             HOME_REED + 1);
  out.printf("  用搖桿把鯨魚開到 LED%d (恆亮) 那裡，碰到就開始遊戲。或打 pos <x> <z> 輸入位置後 home 重新定位\n",
             HOME_REED + 1);
}

void tickHoming() {
  if (phase == PH_HOMING) {
    int r = stepToward(HOME_SPEED_CMS);
    if (r == 0) return;
    buildSearch();
    wpIdx = 0;
    out.printf("%s定位點，磁簧 %d 沒有觸發 → 在周圍繞圈找 (%d 個點，最遠 %.1f cm)\n", r == 1 ? "到了" : "走不到",
               HOME_REED + 1, wpCount, SEARCH_RADIUS_CM);
    phase = PH_SEARCH;
    if (wpCount == 0) {
      homingFailed();
      return;
    }
    setTarget(wpX[0], wpZ[0]);
  } else if (phase == PH_SEARCH) {
    if (stepToward(HOME_SPEED_CMS) == 0) return;
    if (++wpIdx >= wpCount) {
      homingFailed();
      return;
    }
    setTarget(wpX[wpIdx], wpZ[wpIdx]);
  }
}

// ==========================================
// 13. 磁簧：參考點修正 + 定位 + 碰燈
// ==========================================
// 開機讀磁簧 (不用記準位：HIGH = 有磁鐵)。有一顆有磁鐵 = 鯨魚停在那顆上 → 回傳它的編號；沒有或不只一顆 → -1
int readReedsAtBoot() {
  int actCount[NUM] = {0};
  for (int k = 0; k < 20; k++) {
    for (int i = 0; i < NUM; i++) actCount[i] += digitalRead(REED_PINS[i]) == REED_ACTIVE_LEVEL;
    delay(5);
  }
  unsigned long now = millis();
  int found = -1, n = 0;
  out.printf("磁簧 (%s = 有磁鐵)：", REED_ACTIVE_LEVEL == HIGH ? "HIGH" : "LOW");
  for (int i = 0; i < NUM; i++) {
    ReedRef &r = reeds[i];
    bool act = actCount[i] > 10;
    r.idle = REED_ACTIVE_LEVEL == HIGH ? LOW : HIGH;
    r.lastRead = act ? REED_ACTIVE_LEVEL : r.idle;
    r.lastChange = now;
    r.active = act;   // 開機時就有磁鐵：不算一次觸發
    r.count = 0;
    if (act) {
      found = i;
      n++;
    }
    out.printf("%s%d=%s%s", i ? "  " : "", i + 1, r.lastRead == LOW ? "LOW" : "HIGH",
               (actCount[i] != 0 && actCount[i] != 20) ? "(在跳!)" : "");
  }
  out.println();
  if (n == 1) {
    out.printf("鯨魚停在磁簧 %d 上 → 位置 = (%.1f, %.1f)\n", found + 1, POS_X[found], POS_Z[found]);
    return found;
  }
  if (n > 1) out.println("! 不只一顆磁簧有磁鐵：不知道鯨魚停在哪顆上");
  return -1;
}

// 磁簧剛觸發 = 磁鐵剛進到半徑 REF_RANGE_CM 的感應圓。猜真的位置在圓上哪一點：
//   有在動：照估算的移動方向和側向位置，取這條路線「進圓」的那一點
//   沒在動：圓上離估算最近的點；估算已經在圓裡面就不用改
void refPoint(int i, float &nx, float &nz) {
  float r = REF_RANGE_CM;
  float ex = posX - POS_X[i], ez = posZ - POS_Z[i];
  float sp = sqrtf(velX * velX + velZ * velZ);
  float d = sqrtf(ex * ex + ez * ez);
  if (sp > 0.2f) {
    float ux = velX / sp, uz = velZ / sp;
    float tx = -uz, tz = ux;
    // 估算差很多 (定位前、或轉速不準跑掉了) 時，估算的側向位置沒有意義：當作路線穿過磁簧中心
    float lat = d > 2.0f * r ? 0.0f : ex * tx + ez * tz;
    if (fabsf(lat) < r) {
      float back = sqrtf(r * r - lat * lat);
      nx = POS_X[i] + lat * tx - back * ux;
      nz = POS_Z[i] + lat * tz - back * uz;
    } else {
      float sg = lat > 0.0f ? 1.0f : -1.0f;
      nx = POS_X[i] + sg * r * tx;
      nz = POS_Z[i] + sg * r * tz;
    }
    return;
  }
  if (d <= r || d < 1e-4f) {
    nx = posX;
    nz = posZ;
    return;
  }
  nx = POS_X[i] + ex / d * r;
  nz = POS_Z[i] + ez / d * r;
}

void onReedTrigger(int i) {
  reeds[i].count++;
  integrateNow();
  bool locating = phase == PH_HOMING || phase == PH_SEARCH || phase == PH_MANUAL || phase == PH_COUNTDOWN;
  float dc = distTo(i);
  out.printf("[磁簧 %d (%.1f, %.1f)] 估算 (%.1f, %.1f)", i + 1, POS_X[i], POS_Z[i], posX, posZ);
  // 定位中估算本來就不準，差多少都相信磁簧；遊戲中差太多多半是誤觸
  if (!locating && dc > REF_MAX_ERR_CM) {
    out.printf(" 離磁簧 %.1f cm，太遠，當作誤觸 (不修正)\n", dc);
    return;
  }
  float nx, nz;
  refPoint(i, nx, nz);
  float ex = posX - nx, ez = posZ - nz;
  if (sqrtf(ex * ex + ez * ez) < 0.1f) {
    out.println("，不用修正");
  } else {
    setPosition(nx, nz);
    out.printf(" → 修正成 (%.1f, %.1f)，估算差 x %+.1f、z %+.1f cm\n", posX, posZ, ex, ez);
  }

  if (locating && phase != PH_COUNTDOWN) {
    if (i == HOME_REED) {
      startGame("到達定位點");
    } else if (phase != PH_MANUAL) {
      startHoming("位置修正了，重新走向定位點");
    }
    return;
  }
  if (phase == PH_PLAY) {
    for (int s = 0; s < 2; s++) {
      if (slots[s].st == SLOT_LIT && slots[s].led == i) {
        onHit(s, "磁簧");
        break;
      }
    }
  }
}

void serviceReeds() {
  unsigned long now = millis();
  for (int i = 0; i < NUM; i++) {
    ReedRef &r = reeds[i];
    int v = digitalRead(REED_PINS[i]);
    if (v != r.lastRead) {
      r.lastRead = v;
      r.lastChange = now;
    }
    bool act = r.lastRead != r.idle;
    if (act == r.active || now - r.lastChange < REED_DEBOUNCE_MS) continue;
    r.active = act;
    if (act) onReedTrigger(i);
  }
}

// ==========================================
// 14. 序列埠
// ==========================================
const char *phaseName() {
  switch (phase) {
    case PH_COUNTDOWN: return "等待開始定位";
    case PH_HOMING: return "定位中 (走向定位點)";
    case PH_SEARCH: return "定位中 (繞圈找)";
    case PH_MANUAL: return "等你用搖桿開到定位點";
    case PH_PLAY: return "遊戲中";
    default: return "停止";
  }
}

void printHelp() {
  out.println("指令：Enter 停止   pos <x> <z> 輸入位置   home 重新定位   start 直接開始遊戲   s 狀態   h 說明");
}

void printStatus() {
  out.printf("--- %s ---\n", phaseName());
  float tL = 0, tR = 0;
  bool ok = tensions(posX, posZ, tL, tR);
  out.printf("位置 (%.1f, %.1f)、張力 左 %.2f 右 %.2f%s、脈寬 左 %.0f 右 %.0f us\n", posX, posZ, ok ? tL : 0.0f,
             ok ? tR : 0.0f, isSafe(posX, posZ) ? "" : " (不在安全區)", lastUs[0], lastUs[1]);
  out.printf("分數 %d、錯過 %d", score, misses);
  for (int s = 0; s < 2; s++) {
    const Slot &sl = slots[s];
    if (phase != PH_PLAY) break;
    if (sl.st == SLOT_LIT) out.printf("、LED%d 亮 (%.0f 秒)", sl.led + 1, (millis() - sl.t) / 1000.0f);
    if (sl.st == SLOT_BLINK) out.printf("、LED%d 閃", sl.led + 1);
    if (sl.st == SLOT_WAIT) out.print("、等下一顆");
  }
  out.println();
  out.print("磁簧觸發次數：");
  for (int i = 0; i < NUM; i++) out.printf("%s%d:%lu", i ? " " : "", i + 1, (unsigned long)reeds[i].count);
  out.println();
}

bool numArg(const char *t, float &v) {
  char *end = nullptr;
  v = strtof(t, &end);
  return end != t && *end == 0 && isfinite(v);
}

void handleLine(char *s) {
  char *tok[4];
  int n = 0;
  for (char *p = strtok(s, " \t,"); p && n < 4; p = strtok(nullptr, " \t,")) tok[n++] = p;
  float a = 0, b = 0;
  if (n == 0) {
    holdStill();
    phase = PH_STOPPED;
    out.println("停止。home 重新定位、start 直接開始遊戲");
  } else if (!strcmp(tok[0], "pos") && n == 3 && numArg(tok[1], a) && numArg(tok[2], b) && a > 0 &&
             a < cfg.distCm && b > 0 && b < 120) {
    setPosition(a, b);
    out.printf("位置設成 (%.1f, %.1f)%s\n", posX, posZ, isSafe(posX, posZ) ? "" : "  ! 不在安全區：只能往裡面走");
    if (phase == PH_HOMING || phase == PH_SEARCH) startHoming("重新定位");
  } else if (!strcmp(tok[0], "home") && n == 1) {
    startHoming("重新定位");
  } else if (!strcmp(tok[0], "start") && n == 1) {
    startGame("不定位直接開始 (位置是估算的)");
  } else if (!strcmp(tok[0], "s") && n == 1) {
    printStatus();
  } else if ((!strcmp(tok[0], "h") || !strcmp(tok[0], "?")) && n == 1) {
    printHelp();
  } else {
    out.printf("? 看不懂：%s", tok[0]);
    for (int i = 1; i < n; i++) out.printf(" %s", tok[i]);
    out.println();
    printHelp();
  }
}

void readSerial() {
  while (Serial.available() || Serial0.available()) {
    char ch = (char)(Serial.available() ? Serial.read() : Serial0.read());
    lastCharMs = millis();
    if (ch == '\n' && lastWasCR) {   // \r\n 只算一次換行
      lastWasCR = false;
      continue;
    }
    lastWasCR = (ch == '\r');
    if (ch == '\n' || ch == '\r') {
      lineBuf[lineLen] = 0;
      handleLine(lineBuf);
      lineLen = 0;
    } else if (lineLen < sizeof(lineBuf) - 1) {
      lineBuf[lineLen++] = (char)tolower((unsigned char)ch);
    }
  }
  if (lineLen && millis() - lastCharMs > 80) {   // 「沒有行結尾」：停 80 ms 就當一行結束
    lineBuf[lineLen] = 0;
    handleLine(lineBuf);
    lineLen = 0;
  }
}

// ==========================================
// 15. 主程式
// ==========================================
void loadConfig() {
  Config saved;
  prefs.begin("joytune", true);   // 唯讀：遊戲不改存檔
  size_t got = prefs.getBytes("cfg", &saved, sizeof(saved));
  float savedTmin = prefs.getFloat("tmin", DEFAULT_MIN_TENSION);
  prefs.end();
  if (savedTmin >= 0.03f && savedTmin <= 0.5f) minTension = savedTmin;
  if (got == sizeof(saved) && saved.magic == CONFIG_MAGIC) {
    cfg = saved;
    out.println("馬達參數：讀搖桿測試 save 的存檔");
  } else {
    out.println("馬達參數：沒有存檔，用預設值");
  }
  if (fabsf(cfg.distCm - LAYOUT_DIST_CM) > 0.05f) {
    out.printf("! 存檔的馬達距離是 %.1f cm，燈的座標是在 %.1f cm 量的 → 改用 %.1f cm\n", cfg.distCm,
               LAYOUT_DIST_CM, LAYOUT_DIST_CM);
    cfg.distCm = LAYOUT_DIST_CM;
  }
  for (int i = 0; i < 2; i++) {
    const MotorCfg &m = cfg.m[i];
    out.printf("  %s：停止 %d us、方向 %+d、%.1f RPM (%.2f cm/s)\n", i ? "右" : "左", m.stopUs, m.dir, m.rpm,
               spoolMaxCms(i));
  }
  out.printf("  綁點距離 %.1f cm、捲線輪半徑 %.2f cm、搖桿最高 %.1f cm/s 死區 %.2f\n", cfg.spanCm, cfg.spoolRadiusCm,
             cfg.vmaxCms, cfg.joyDeadzone);
}

void setup() {
  rgbLedWrite(RGB_LED_PIN, 0, 0, 0);   // 沒控制時 GPIO48 浮空，RGB 燈可能吃到雜訊自己亮
  for (int i = 0; i < NUM; i++) {
    pinMode(LED_PINS[i], OUTPUT);
    digitalWrite(LED_PINS[i], LED_OFF_LEVEL);
    ledOut[i] = false;
    pinMode(REED_PINS[i], INPUT_PULLUP);
  }
  // 開機時完全不送脈衝 (duty 0)，馬達不會動
  ledcAttach(SERVO_PIN[0], SERVO_PWM_FREQ, SERVO_PWM_RES);
  ledcAttach(SERVO_PIN[1], SERVO_PWM_FREQ, SERVO_PWM_RES);
  writeUs(0, 0);
  writeUs(1, 0);
  pinMode(JOY_BTN_PIN, INPUT_PULLUP);
  analogReadResolution(12);

  Serial.begin(115200);
  Serial0.begin(115200);
  unsigned long t0 = millis();
  while (!Serial && millis() - t0 < 1500) delay(10);

  out.println();
  out.println("鯨魚遊戲 Part 2");
  randomSeed(esp_random());
  loadConfig();
  setupSafeArea();
  setupOled();
  out.println("校正搖桿中心，不要碰搖桿...");
  calibrateJoystick();
  int bootReed = readReedsAtBoot();
  if (bootReed >= 0) {
    posX = POS_X[bootReed];
    posZ = POS_Z[bootReed];
  }
  btnStable = btnLastRead = digitalRead(JOY_BTN_PIN);
  btnLastChange = millis();

  lengthsAt(posX, posZ, lenL, lenR);
  lastIntegrateMs = millis();
  for (int s = 0; s < 2; s++) slots[s] = Slot{SLOT_EMPTY, -1, -1, 0, false};
  unsigned long now = millis();
  for (int i = 0; i < NUM; i++) {
    twinkleOn[i] = false;
    twinkleNext[i] = now + (unsigned long)random(TWINKLE_MAX_MS);
  }
  phase = PH_COUNTDOWN;
  phaseStartMs = now;
  if (bootReed == HOME_REED) {
    out.printf("鯨魚已經在定位點：%lu 秒後開始遊戲 (Enter 取消)\n", COUNTDOWN_MS / 1000);
  } else {
    out.printf("%s鯨魚在 (%.1f, %.1f)。%lu 秒後自動走到定位點 (Enter 取消；位置不對先打 pos <x> <z>；"
               "按搖桿按鈕 = 不自動走，自己開到 LED%d)\n",
               bootReed >= 0 ? "" : "假設", posX, posZ, COUNTDOWN_MS / 1000, HOME_REED + 1);
  }
  printHelp();
  lastCtrlMs = lastStatusMs = millis();
}

void loop() {
  readSerial();
  serviceButton();
  serviceReeds();
  serviceOled();
  unsigned long now = millis();
  serviceSlots(now);
  serviceLeds(now);

  if (now - lastCtrlMs < CTRL_MS) return;
  lastCtrlMs = now;
  integrateNow();   // 先把上一段實際的移動算進位置，再規劃下一步

  switch (phase) {
    case PH_COUNTDOWN:
      if (now - phaseStartMs >= COUNTDOWN_MS) startHoming("開始定位");
      break;
    case PH_HOMING:
    case PH_SEARCH:
      tickHoming();
      break;
    case PH_MANUAL:
    case PH_PLAY:
      tickJoystick();
      checkEstimateHits();
      break;
    default:
      holdStill();
      break;
  }

  bool locating = phase == PH_HOMING || phase == PH_SEARCH;
  unsigned long every = locating ? 1000 : 2000;
  if ((locating || (phase == PH_PLAY && moving())) && now - lastStatusMs >= every) {
    lastStatusMs = now;
    if (locating) {
      out.printf("  %s 估算 (%.1f, %.1f)，離目標 %.1f cm\n", phase == PH_HOMING ? "走向定位點" : "繞圈找",
                 posX, posZ, sqrtf((tgtX - posX) * (tgtX - posX) + (tgtZ - posZ) * (tgtZ - posZ)));
    } else {
      out.printf("  位置 (%.1f, %.1f)  分數 %d\n", posX, posZ, score);
    }
  }
}
