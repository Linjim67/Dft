// 鯨魚遊戲 Demo：開機位置已知 (22, 54)，搖桿開鯨魚，按按鈕吃掉點  —  ESP32-S3 DevKitC (非 XIAO)
//
// 座標 (cm)：左馬達 (0,0)、右馬達 (37,0)，x 往右、z 往下為正。鯨魚位置 = 兩個綁點的中點。
//
// 流程
//   1. 插電 (電腦或充電器都可以)：8 顆燈全亮，插電後 INTRO_MS (5 秒) 開始遊戲。
//      前 2 秒在校正搖桿：不要碰搖桿。
//      插電前鯨魚要停在 START (22, 54) = LED5 的位置：程式不定位，直接相信這個位置。
//   2. 遊戲：同時亮 2 個點，用搖桿開鯨魚。
//   3. 按搖桿按鈕 → 離鯨魚最近的亮點馬上熄滅 (被吃掉，+1 分)
//      → SECOND_DELAY_MS (1 秒) 後另一個點開始閃：每秒 BLINKS_PER_SEC (3) 下，閃 VANISH_MS (3 秒) 後熄滅；
//        閃的時候再按一次按鈕 → 馬上熄滅 (不加分)。
//      還有點在閃的時候不亮新的點；場上沒有點了就馬上亮新的。其他情況熄滅的點 NEXT_POINT_MS (2 秒) 後換新的。
//      分數印在序列埠。
//   不用磁簧 (接線還沒對好)：點只會因為按鈕消失，位置全靠航位推算 (和 game.ino 一樣的算法)。
//
// 參數：讀搖桿測試 (joystick/test) save 的參數；馬達間距一律用 37 cm。沒存過就用 DEFAULT_CONFIG。
// 安全：和 game.ino 一樣，只在安全區內移動 (燈的外框往外 PLAY_MARGIN_CM、z >= TOP_LIMIT_Z_CM、
//       兩條線張力 tmin ~ MAX_TENSION 倍鯨魚重量)，碰到邊界就沿邊界滑。碰不到的燈 (LED4) 不會被選來亮。
//
// 接線 (和 game.ino 一樣；磁簧接著也沒關係，這個程式不讀)
//   MG996R 左 / 右 訊號      GPIO 5 / 6        (電源直接從 5V 變壓器，GND 共地)
//   搖桿 u / v / 按鈕        GPIO 1 / 2 / 42   (搖桿 VCC → 3V3)
//   LED 1~8                 GPIO 7 16 18 17 9 8 10 11   (長腳接 3V3、短腳經電阻接 GPIO，LOW = 亮)
//
// 序列埠 115200 指令 (USB 口和 UART 口都可以，沒接電腦也能玩)：
//   Enter (空白行)  停住馬達、搖桿不動作；再按一次恢復      b   和按按鈕一樣
//   pos <x> <z>     告訴程式鯨魚現在在哪                    s   狀態      h   說明

#include <Arduino.h>
#include <Preferences.h>
#include <esp_random.h>
#include <math.h>

// 型別要放在第一個函式前面 (Arduino 會把自動產生的函式宣告插在那裡)
// MotorCfg / Config 必須和 joystick/test 一模一樣：讀同一份存檔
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

enum Phase {
  PH_INTRO,   // 插電後燈全亮，等 INTRO_MS
  PH_PLAY,    // 遊戲中
  PH_HOLD     // Enter：馬達停住，燈照常
};

enum PointState {
  PT_EMPTY,
  PT_LIT,      // 亮著
  PT_DOOMED,   // 亮著，t 時開始閃 (按鈕吃掉另一個點之後)
  PT_VANISH,   // 閃爍中，VANISH_MS 後 (或再按一次按鈕) 熄滅
  PT_WAIT      // 熄滅了，t 時亮新的點 (有點在閃就等它消失；場上沒有點就馬上亮)
};

struct Point {
  PointState st;
  int led;            // 亮 / 閃的那顆 (-1 = 沒有)
  int lastLed;        // 上一顆 (挑下一顆時避開)
  unsigned long t;    // LIT：亮起的時間；DOOMED：什麼時候開始閃；VANISH：開始閃的時間；WAIT：什麼時候亮下一顆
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
const int LED_PINS[NUM] = {7, 16, 18, 17, 9, 8, 10, 11};   // 和 game.ino 一樣
const int LED_ON_LEVEL = LOW;   // LED 長腳接 3V3、短腳經電阻接腳位 → LOW = 亮
const int LED_OFF_LEVEL = HIGH;

// 壞掉 / 先不用的燈改 false，就不會被選來亮
const bool LED_USABLE[NUM] = {true, true, true, true, true, true, true, true};

// ==========================================
// 2. 位置 (2026-12-28 實測)
// ==========================================
const float LAYOUT_DIST_CM = 37.0f;   // 下面的座標是在馬達間距 37 cm 量的
const float POS_X[NUM] = {29.5f, 8.5f, 27.0f, 33.0f, 22.0f, 11.5f, 27.0f, 11.0f};
const float POS_Z[NUM] = {22.5f, 20.5f, 41.5f, 14.0f, 54.0f, 44.5f, 63.0f, 64.0f};

const float START_X_CM = 22.0f;   // 插電時鯨魚在這 (= LED5)。不對的話打 pos x z
const float START_Z_CM = 54.0f;

// ==========================================
// 3. Demo 參數
// ==========================================
const unsigned long INTRO_MS = 5000;         // 插電後燈全亮多久才開始遊戲 (從插電算)
const int NUM_POINTS = 2;                    // 同時亮幾個點
const unsigned long SECOND_DELAY_MS = 1000;  // 按按鈕吃掉一個點後，隔多久另一個點開始閃
const unsigned long VANISH_MS = 3000;        // 閃多久就熄滅 (閃的時候按按鈕會提早熄滅)
const int BLINKS_PER_SEC = 3;                // 每秒閃幾下 (每下 = 滅 + 亮)
const unsigned long NEXT_POINT_MS = 2000;    // 熄滅後隔多久亮新的點 (場上沒有點就不等；有點在閃就等它消失)
const float PICK_MIN_DIST_CM = 3.0f;         // 新的點不要亮在鯨魚旁邊
const float REACH_RADIUS_CM = 1.0f;          // 開到燈周圍這麼近就算到了 (只用來判斷哪些燈碰得到)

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
float boxXMin, boxXMax, boxZMin, boxZMax;   // 安全區方框
bool ledReachable[NUM];

Phase phase = PH_INTRO;
bool pulsesOn = false;   // 開機時完全不送脈衝；馬達動過之後，停止時改送停止脈寬

float posX = START_X_CM, posZ = START_Z_CM;   // 估算的鯨魚位置
float lenL = 0.0f, lenR = 0.0f;               // 估算的線長
float lastUs[2] = {0, 0};
float vEff[2] = {0, 0};                       // 目前送出的脈寬在模型裡的線速度 (cm/s)
float velX = 0.0f, velZ = 0.0f;               // 估算位置的移動速度 (cm/s)
unsigned long lastIntegrateMs = 0;

Point pts[NUM_POINTS];
int score = 0;
bool ledOut[NUM];   // 目前送出的 LED 狀態

int joyCenterU = 2048, joyCenterV = 2048;
bool joyCalOk = false;
int btnStable = HIGH, btnLastRead = HIGH;
unsigned long btnLastChange = 0;

unsigned long lastCtrlMs = 0, lastStatusMs = 0;

char lineBuf[64];
uint8_t lineLen = 0;
unsigned long lastCharMs = 0;
bool lastWasCR = false;

// ==========================================
// 7. 幾何與安全 (和 game.ino / joystick/test 一樣)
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

// 燈本身在安全區內，或燈周圍 REACH_RADIUS_CM 內 (留 10%) 有安全的點，就算碰得到
bool ledCanBeReached(int i) {
  if (isSafe(POS_X[i], POS_Z[i])) return true;
  for (int r = 1; r <= 4; r++) {
    float rad = REACH_RADIUS_CM * 0.9f * r / 4.0f;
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
    bool atStart = fabsf(POS_X[i] - START_X_CM) < 0.5f && fabsf(POS_Z[i] - START_Z_CM) < 0.5f;
    out.printf("  %d (%4.1f, %4.1f)  張力 左 %5.2f 右 %5.2f  %s%s\n", i + 1, POS_X[i], POS_Z[i], ok ? tL : 0.0f,
               ok ? tR : 0.0f, note, atStart ? "  ← 開機位置" : "");
    if (LED_USABLE[i] && ledReachable[i]) n++;
  }
  if (n < NUM_POINTS) out.printf("! 只有 %d 顆燈能用，沒辦法同時亮 %d 個點\n", n, NUM_POINTS);
  if (!isSafe(START_X_CM, START_Z_CM)) out.println("! 開機位置不在安全區內：只能往安全區裡面開");
}

// ==========================================
// 8. 馬達 (和 game.ino / joystick/test 一樣)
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

void pressButton(const char *how);

void serviceButton() {
  int r = digitalRead(JOY_BTN_PIN);
  unsigned long now = millis();
  if (r != btnLastRead) {
    btnLastRead = r;
    btnLastChange = now;
  }
  if (r == btnStable || now - btnLastChange < DEBOUNCE_MS) return;
  btnStable = r;
  if (r == LOW) pressButton("按鈕");
}

// ==========================================
// 10. 點與燈
// ==========================================
bool onField(const Point &pt) { return pt.st == PT_LIT || pt.st == PT_DOOMED || pt.st == PT_VANISH; }

// 另一個點正在用 (亮著或閃著) 的燈
bool ledInUse(int i, int self) {
  for (int p = 0; p < NUM_POINTS; p++) {
    if (p != self && onField(pts[p]) && pts[p].led == i) return true;
  }
  return false;
}

// 剛消失的燈 (任何一個點的上一顆)：兩個點一起換新的時候，不要馬上又亮在剛熄掉的地方
bool justGone(int i) {
  for (int p = 0; p < NUM_POINTS; p++) {
    if (pts[p].lastLed == i) return true;
  }
  return false;
}

// 挑新的點：能用、碰得到、沒有別的點在用、不是剛消失的、不在鯨魚旁邊 (都不行就放寬後兩個條件)
int pickLed(int self) {
  int cand[NUM];
  int n = 0;
  for (int pass = 0; pass < 3 && n == 0; pass++) {
    for (int i = 0; i < NUM; i++) {
      if (!LED_USABLE[i] || !ledReachable[i] || ledInUse(i, self)) continue;
      if (pass < 2 && distTo(i) < PICK_MIN_DIST_CM) continue;
      if (pass < 1 && justGone(i)) continue;
      cand[n++] = i;
    }
  }
  return n ? cand[random(n)] : -1;
}

void lightPoint(int p, unsigned long now) {
  Point &pt = pts[p];
  int led = pickLed(p);
  if (led < 0) {   // 沒有能亮的燈：等一下再試
    pt.st = PT_WAIT;
    pt.t = now + NEXT_POINT_MS;
    return;
  }
  pt.st = PT_LIT;
  pt.led = led;
  pt.t = now;
  out.printf("→ LED%d 亮 (%.1f, %.1f)\n", led + 1, POS_X[led], POS_Z[led]);
}

// 熄滅：NEXT_POINT_MS 後換新的點 (場上沒有點的話 servicePoints 會馬上亮)
void putOut(Point &pt, unsigned long now) {
  pt.lastLed = pt.led;
  pt.led = -1;
  pt.st = PT_WAIT;
  pt.t = now + NEXT_POINT_MS;
}

void startGame() {
  phase = PH_PLAY;
  unsigned long now = millis();
  out.printf("遊戲開始！鯨魚在 (%.1f, %.1f)。按按鈕 = 吃掉離鯨魚最近的點\n", posX, posZ);
  for (int p = 0; p < NUM_POINTS; p++) pts[p] = Point{PT_EMPTY, -1, -1, 0};
  for (int p = 0; p < NUM_POINTS; p++) lightPoint(p, now);
}

// 按鈕 (或序列埠 b)：有點在閃 → 它馬上熄滅；不然離鯨魚最近的亮點被吃掉，SECOND_DELAY_MS 後其他亮著的點開始閃
void pressButton(const char *how) {
  if (phase == PH_INTRO) {
    out.printf("%s：還在開場，%lu 秒後才開始\n", how, (INTRO_MS - min(millis(), INTRO_MS) + 999) / 1000);
    return;
  }
  unsigned long now = millis();
  bool dismissed = false;   // 有點在閃：這次按鈕讓它馬上熄滅
  for (int p = 0; p < NUM_POINTS; p++) {
    if (pts[p].st != PT_VANISH) continue;
    out.printf("%s → LED%d 提早熄滅 (不加分)\n", how, pts[p].led + 1);
    putOut(pts[p], now);
    dismissed = true;
  }
  if (dismissed) return;
  int best = -1;
  float bestD = 1e9f;
  for (int p = 0; p < NUM_POINTS; p++) {
    if (pts[p].st != PT_LIT && pts[p].st != PT_DOOMED) continue;
    float d = distTo(pts[p].led);
    if (d < bestD) {
      bestD = d;
      best = p;
    }
  }
  if (best < 0) {
    out.printf("%s：現在沒有亮著的點\n", how);
    return;
  }
  score++;
  out.printf("%s → 吃掉 LED%d (離鯨魚 %.1f cm)。分數 %d\n", how, pts[best].led + 1, bestD, score);
  putOut(pts[best], now);
  for (int p = 0; p < NUM_POINTS; p++) {
    if (pts[p].st != PT_LIT) continue;
    pts[p].st = PT_DOOMED;
    pts[p].t = now + SECOND_DELAY_MS;
    out.printf("  LED%d %lu 秒後開始閃\n", pts[p].led + 1, SECOND_DELAY_MS / 1000);
  }
}

void servicePoints(unsigned long now) {
  if (phase == PH_INTRO) return;
  for (int p = 0; p < NUM_POINTS; p++) {
    Point &pt = pts[p];
    if (pt.st == PT_DOOMED && (long)(now - pt.t) >= 0) {
      pt.st = PT_VANISH;
      pt.t = now;
    } else if (pt.st == PT_VANISH && now - pt.t >= VANISH_MS) {
      out.printf("LED%d 閃完熄滅\n", pt.led + 1);
      putOut(pt, now);
    }
  }
  bool empty = true, blinking = false;
  for (int p = 0; p < NUM_POINTS; p++) {
    empty = empty && !onField(pts[p]);
    blinking = blinking || pts[p].st == PT_DOOMED || pts[p].st == PT_VANISH;
  }
  for (int p = 0; p < NUM_POINTS; p++) {
    Point &pt = pts[p];
    if (pt.st != PT_WAIT && pt.st != PT_EMPTY) continue;
    bool due = pt.st == PT_EMPTY || (long)(now - pt.t) >= 0;
    if (empty || (due && !blinking)) lightPoint(p, now);   // 場上沒有點 = 不用等；有點要閃 / 在閃 = 等它消失
  }
}

bool ledWanted(int i, unsigned long now) {
  if (phase == PH_INTRO) return true;
  for (int p = 0; p < NUM_POINTS; p++) {
    const Point &pt = pts[p];
    if (pt.led != i) continue;
    if (pt.st == PT_LIT || pt.st == PT_DOOMED) return true;
    if (pt.st == PT_VANISH) return ((now - pt.t) * 2 * BLINKS_PER_SEC / 1000) % 2 == 1;   // 先滅再亮：一開始閃就看得出來
  }
  return false;
}

void setLed(int i, bool on) {
  digitalWrite(LED_PINS[i], on ? LED_ON_LEVEL : LED_OFF_LEVEL);
  ledOut[i] = on;
}

void serviceLeds(unsigned long now) {
  for (int i = 0; i < NUM; i++) {
    bool w = ledWanted(i, now);
    if (w != ledOut[i]) setLed(i, w);
  }
}

// ==========================================
// 11. 序列埠
// ==========================================
const char *phaseName() {
  switch (phase) {
    case PH_INTRO: return "開場 (燈全亮)";
    case PH_PLAY: return "遊戲中";
    default: return "停住 (Enter 恢復)";
  }
}

void printHelp() {
  out.println("指令：Enter 停住 / 恢復   b 和按鈕一樣   pos <x> <z> 輸入位置   s 狀態   h 說明");
}

void printStatus() {
  out.printf("--- %s ---\n", phaseName());
  float tL = 0, tR = 0;
  bool ok = tensions(posX, posZ, tL, tR);
  out.printf("位置 (%.1f, %.1f)、張力 左 %.2f 右 %.2f%s、脈寬 左 %.0f 右 %.0f us\n", posX, posZ, ok ? tL : 0.0f,
             ok ? tR : 0.0f, isSafe(posX, posZ) ? "" : " (不在安全區)", lastUs[0], lastUs[1]);
  out.printf("分數 %d", score);
  unsigned long now = millis();
  for (int p = 0; p < NUM_POINTS && phase != PH_INTRO; p++) {
    const Point &pt = pts[p];
    if (pt.st == PT_LIT) out.printf("、LED%d 亮 (%.0f 秒)", pt.led + 1, (now - pt.t) / 1000.0f);
    if (pt.st == PT_DOOMED) out.printf("、LED%d 亮 (快要閃了)", pt.led + 1);
    if (pt.st == PT_VANISH) out.printf("、LED%d 閃", pt.led + 1);
    if (pt.st == PT_WAIT) out.print("、等新的點");
  }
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
    if (phase == PH_PLAY) {
      holdStill();
      phase = PH_HOLD;
      out.println("停住：馬達停、搖桿不動作 (燈照常)。再按 Enter 恢復");
    } else if (phase == PH_HOLD) {
      phase = PH_PLAY;
      out.println("恢復：搖桿可以動了");
    } else {
      out.println("還在開場");
    }
  } else if (!strcmp(tok[0], "b") && n == 1) {
    pressButton("b");
  } else if (!strcmp(tok[0], "pos") && n == 3 && numArg(tok[1], a) && numArg(tok[2], b) && a > 0 &&
             a < cfg.distCm && b > 0 && b < 120) {
    setPosition(a, b);
    out.printf("位置設成 (%.1f, %.1f)%s\n", posX, posZ, isSafe(posX, posZ) ? "" : "  ! 不在安全區：只能往裡面走");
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
// 12. 主程式
// ==========================================
void loadConfig() {
  Config saved;
  prefs.begin("joytune", true);   // 唯讀：demo 不改存檔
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
  for (int i = 0; i < NUM; i++) {      // 一插電燈就全亮
    pinMode(LED_PINS[i], OUTPUT);
    setLed(i, true);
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
  out.println("鯨魚遊戲 Demo");
  randomSeed(esp_random());
  loadConfig();
  setupSafeArea();
  out.println("校正搖桿中心，不要碰搖桿...");
  calibrateJoystick();
  btnStable = btnLastRead = digitalRead(JOY_BTN_PIN);
  btnLastChange = millis();

  posX = START_X_CM;
  posZ = START_Z_CM;
  lengthsAt(posX, posZ, lenL, lenR);
  lastIntegrateMs = millis();
  for (int p = 0; p < NUM_POINTS; p++) pts[p] = Point{PT_EMPTY, -1, -1, 0};
  phase = PH_INTRO;
  out.printf("鯨魚在 (%.1f, %.1f)。燈全亮，插電後 %lu 秒開始遊戲\n", posX, posZ, INTRO_MS / 1000);
  printHelp();
  lastCtrlMs = lastStatusMs = millis();
}

void loop() {
  readSerial();
  serviceButton();
  unsigned long now = millis();
  if (phase == PH_INTRO && now >= INTRO_MS) startGame();
  servicePoints(now);
  serviceLeds(now);

  if (now - lastCtrlMs < CTRL_MS) return;
  lastCtrlMs = now;
  integrateNow();   // 先把上一段實際的移動算進位置，再規劃下一步
  if (phase == PH_PLAY) {
    tickJoystick();
  } else {
    holdStill();
  }

  if (phase == PH_PLAY && moving() && now - lastStatusMs >= 2000) {
    lastStatusMs = now;
    out.printf("  位置 (%.1f, %.1f)  分數 %d\n", posX, posZ, score);
  }
}
