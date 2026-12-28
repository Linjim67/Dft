// 搖桿操控測試 + 馬達參數微調 (ESP32-S3)
//
// 目的：調好參數，讓搖桿推「右 / 左 / 上 / 下」時，鯨魚真的往右 / 左 / 上 / 下直直地走。
// 兩顆馬達的轉速 (omega) 可能不一樣，所以每顆各有自己的參數。
//
// 座標 (cm)：左馬達 (0,0)、右馬達 (dist,0)，x 往右、z 往下為正。鯨魚位置 = 兩個綁點的中點。
//   s = 綁點距離 / 2
//   左線 L = sqrt((x - s)^2 + z^2)，右線 R = sqrt((dist - x - s)^2 + z^2)
// 每 20 ms：
//   搖桿 (u, v) × 最高速度 = 鯨魚速度 (vx, vz) → 20 ms 後的位置
//   → 兩條線長的變化 / 20 ms = 兩個捲線輪的線速度 (cm/s，正 = 放線)
//   → 除以那顆馬達的最高線速度 (2π r × RPM / 60) = 脈寬比例 → 脈寬
//   任何一顆超過自己的最高速度，就兩顆一起等比例放慢，方向才不會歪。
// 位置估算 (航位推算)：每次換脈寬前，把「實際送出的脈寬在模型裡的線速度 × 實際經過的時間」
//   加進兩條線長，再由線長反推位置。所以 LEDC 量化、迴圈延遲都會算進去，不會越走越偏。
//
// 接線 (和 game.ino 一樣)
//   MG996R 左 / 右 訊號 → GPIO 5 / 6   (電源直接從 5V 變壓器，GND 共地)
//   搖桿 u / v → GPIO 1 / 2，按鈕 → GPIO 42 (另一端接 GND)，搖桿 VCC → 3V3
//   磁簧開關 1~8 → GPIO 12 13 14 3 41 40 39 38 (內建上拉，和 game.ino 一樣)
//
// 參考點：鯨魚 (磁鐵) 經過磁簧開關時，用那個磁簧的實測位置修正位置估算。
//   開機時記下每個磁簧沒有磁鐵時的準位 (開機時鯨魚不要停在磁簧上)，之後準位改變 = 觸發。
//   觸發時估算位置若在磁簧的感應範圍 (ref r) 外，就拉到範圍邊上最近的點；差太多 (誤觸 / 接錯) 不修正。
//   每次都會印出估算差多少：老是往同一邊差 = 轉速或方向還沒調好。
//
// 序列埠 115200，打 h 看全部指令。
//   只按 Enter (空白行) 或按搖桿按鈕 = 馬上停止。開機時完全不送脈衝，馬達不會動。
//
// 建議調整順序
//   1. 找停止點：raw l 1500 → 改數字直到左馬達完全不轉 → mid l <那個數字>；右邊同樣。stop 結束。
//   2. pos <x> <z>：輸入鯨魚現在的位置 (用尺量)。
//   3. 校正轉速：線上靠近捲線輪的地方畫記號 → jog l 5 → 量記號實際移動幾 cm
//      (放線為正、收線為負) → meas <cm>，自動修正左馬達的轉速 (方向反了也會改)；右邊同樣。
//   4. 直線測試：line 10 0、line -10 0、line 0 10、line 0 -10，看鯨魚是不是走直線、距離對不對。
//   5. go → 用搖桿操控。方向反了 inv u / inv v；速度 vmax；中心太敏感 dz。
//   6. save 存起來 (重開機還在)，show 印出全部參數。
//   7. 開著搖桿讓鯨魚經過磁簧，看參考點修正印出的誤差 (ref 看 8 個磁簧的狀態)。

#include <Arduino.h>
#include <Preferences.h>
#include <math.h>

// 型別要放在第一個函式前面 (Arduino 會把自動產生的函式宣告插在那裡)
struct MotorCfg {
  int stopUs;    // 停止脈寬
  int dir;       // +1：脈寬 > 停止值時放線；-1：脈寬 > 停止值時收線
  float rpm;     // 脈寬 = 停止值 ± rangeUs 時的轉速
  int dbUs;      // 死區補償：一動就至少偏離停止值這麼多 µs
  int rangeUs;   // 最高速對應的脈寬偏移 (停止值 ± rangeUs)
};

struct Config {
  uint32_t magic;
  float distCm;          // 兩馬達距離
  float spanCm;          // 鯨魚兩個綁點的距離 (綁同一點就是 0)
  float spoolRadiusCm;   // 捲線輪半徑
  MotorCfg m[2];         // [0] = 左，[1] = 右
  float vmaxCms;         // 搖桿推到底的鯨魚速度
  float joyDeadzone;     // 搖桿中心死區 (0~0.5)
  bool invU;             // 推右應該往右 (x 變大)；反了就反向
  bool invV;             // 推上應該往上 (z 變小)；反了就反向
  float boxXMin, boxXMax, boxZMin, boxZMax;   // 安全區方框
};

struct Plan {
  bool move;      // 這一步有沒有動
  bool blocked;   // 被安全區擋住、完全動不了
  bool sliding;   // 正在沿著安全區邊界滑
  bool limited;   // 超過馬達最高速度，整步等比例放慢
  float nx, nz;   // 下一步位置
  float vL, vR;   // 兩條線的線速度 (cm/s，正 = 放線)
  float wx, wz;   // 鯨魚實際速度 (cm/s)
};

enum Mode { MODE_IDLE, MODE_JOY, MODE_JOG, MODE_LINE, MODE_RAW };

struct ReedRef {
  int idle;                   // 沒有磁鐵時的準位 (開機 / ref cal 時記錄)
  int lastRead;               // 最近一次讀到的 (還沒去彈跳)
  unsigned long lastChange;   // lastRead 最近一次改變的時間
  bool active;                // 去彈跳後：觸發中
  uint32_t count;             // 觸發幾次
  bool hasErr;                // 有沒有記到誤差
  float errX, errZ;           // 最近一次觸發時：估算位置 - 磁簧位置 (cm)
};

// ---------- 腳位 ----------
const int SERVO_PIN[2] = {5, 6};
const int JOY_U_PIN = 1;     // ADC1_CH0
const int JOY_V_PIN = 2;     // ADC1_CH1
const int JOY_BTN_PIN = 42;  // 按下接 GND (內建上拉)
const int RGB_LED_PIN = 48;   // 板上 RGB 燈 (WS2812)，開機時關掉
const int NUM_REEDS = 8;
const int REED_PINS[NUM_REEDS] = {12, 13, 14, 3, 41, 40, 39, 38};
// 磁簧開關的實際位置 (2026-12-28 實測，馬達間距 37 cm)
const float REED_X[NUM_REEDS] = {29.5f, 8.5f, 27.0f, 33.0f, 22.0f, 11.5f, 27.0f, 11.0f};
const float REED_Z[NUM_REEDS] = {22.5f, 20.5f, 41.5f, 14.0f, 54.0f, 44.5f, 63.0f, 64.0f};

// ---------- 固定參數 ----------
const int SERVO_PWM_FREQ = 50;   // 週期 20000 µs
const int SERVO_PWM_RES = 14;
const uint32_t CONFIG_MAGIC = 0x4A4F5901;   // Config 結構改了就要換，舊的存檔才不會被讀錯
const float DEFAULT_MIN_TENSION = 0.12f;  // 每條線至少承受鯨魚重量的 12%，不然會鬆 (可用 tmin 改)
const float MAX_TENSION = 2.5f;   // 每條線最多承受鯨魚重量的 2.5 倍
const float MIN_SPOOL_CMS = 0.05f;  // 比這慢就當作停止
const unsigned long CTRL_MS = 20;
const float CTRL_S = CTRL_MS / 1000.0f;   // 每一步規劃走多久
const unsigned long STATUS_MS = 250;
const unsigned long PROGRESS_MS = 500;
const unsigned long DEBOUNCE_MS = 30;
const float DEFAULT_TEST_SPEED_CMS = 3.0f;   // jog / line 沒給速度時用這個
const unsigned long REED_DEBOUNCE_MS = 20;    // 磁簧準位要穩定這麼久才算切換
const float DEFAULT_REF_RANGE_CM = 1.0f;      // 磁簧感應得到磁鐵的距離 (請實測，ref r 可改)
const float REF_MAX_ERR_CM = 8.0f;            // 估算和磁簧差超過這個就不修正 (多半是誤觸、接錯或估算已經跑掉)

const Config DEFAULT_CONFIG = {
    CONFIG_MAGIC,
    37.0f,   // distCm (2026-12-28 實測)
    12.0f,   // spanCm (沿用 game.ino，請實測)
    2.0f,    // spoolRadiusCm (20 mm)
    {
        {1500, 1, 60.0f, 0, 500},    // 左
        {1500, -1, 60.0f, 0, 500},   // 右
    },
    8.0f,    // vmaxCms
    0.10f,   // joyDeadzone
    false,   // invU
    false,   // invV
    2.0f, 35.0f, 8.0f, 70.0f,   // 安全區方框
};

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
DualOut out;
Preferences prefs;
Config cfg = DEFAULT_CONFIG;
float minTension = DEFAULT_MIN_TENSION;   // 另外存在 flash 的 "tmin"，不放進 Config (舊的存檔才讀得到)

// ---------- 狀態 ----------
Mode mode = MODE_IDLE;
bool pulsesOn = false;   // 開機時完全不送脈衝；馬達動過之後，停止時改送停止脈寬
float posX = 18.5f, posZ = 20.0f;   // 估算的鯨魚位置 (開機預設：兩馬達中間下方 20 cm，請用 pos 輸入)
float lenL = 0.0f, lenR = 0.0f;     // 估算的線長
float lastUs[2] = {0, 0};           // 實際送出的脈寬 (已經量化到 LEDC 的 1.22 µs 一格；0 = 沒送)
float vEff[2] = {0, 0};             // 目前送出的脈寬在模型裡的線速度 (cm/s)，拿來推算線長
unsigned long lastIntegrateMs = 0;

int joyCenterU = 2048, joyCenterV = 2048;
bool joyCalOk = false;

int jogMotor = -1;
float jogStartLen = 0.0f, jogTargetLen = 0.0f, jogSpeed = 0.0f;
int lastJogMotor = -1;
float lastJogStartLen = 0.0f, lastJogCmd = 0.0f;

float lineTX = 0.0f, lineTZ = 0.0f, lineSpeed = 0.0f;
float velX = 0.0f, velZ = 0.0f;   // 估算位置最近的移動速度 (cm/s)，參考點修正時拿來判斷鯨魚從哪邊來

ReedRef reeds[NUM_REEDS];
bool refOn = true;                          // 參考點修正開關 (ref on / off)
float refRangeCm = DEFAULT_REF_RANGE_CM;    // 不存進 flash

bool statusOn = true;
bool wasDeflected = false;
unsigned long lastCtrlMs = 0, lastStatusMs = 0, lastProgressMs = 0;

int btnStable = HIGH, btnLastRead = HIGH;
unsigned long btnLastChange = 0;

char lineBuf[64];
uint8_t lineLen = 0;
unsigned long lastCharMs = 0;
bool lastWasCR = false;

// ==========================================
// 幾何
// ==========================================
float halfSpan() { return cfg.spanCm * 0.5f; }

// 捲線輪最高線速度 (cm/s)
float spoolMaxCms(int i) { return cfg.m[i].rpm / 60.0f * 2.0f * PI * cfg.spoolRadiusCm; }

void lengthsAt(float x, float z, float &L, float &R) {
  float aL = x - halfSpan();                  // 左綁點到左馬達的水平距離
  float aR = cfg.distCm - x - halfSpan();     // 右綁點到右馬達的水平距離
  L = sqrtf(aL * aL + z * z);
  R = sqrtf(aR * aR + z * z);
}

// 由兩條線長反推位置 (鯨魚保持水平)。幾何上做不到 (線不夠長、交不到) 回傳 false
bool forwardKin(float L, float R, float &x, float &z) {
  float d = cfg.distCm - 2.0f * halfSpan();   // 兩個綁點各自對到馬達後，剩下的水平距離
  if (d < 1.0f) return false;
  float a = (d + (L * L - R * R) / d) * 0.5f;  // 左綁點到左馬達的水平距離
  float zz = L * L - a * a;
  if (zz < 0.01f) return false;
  z = sqrtf(zz);
  x = a + halfSpan();
  return true;
}

// 兩條線的張力 (以鯨魚重量為 1)，只看力平衡。<= 0 代表那條線會鬆。
bool tensions(float x, float z, float &tL, float &tR) {
  float aL = x - halfSpan();
  float aR = cfg.distCm - x - halfSpan();
  float L = sqrtf(aL * aL + z * z);
  float R = sqrtf(aR * aR + z * z);
  if (L < 0.01f || R < 0.01f) return false;
  float uLx = -aL / L, uLz = -z / L;   // 從綁點指向馬達的單位向量 (向上是負)
  float uRx = aR / R, uRz = -z / R;
  float det = uLx * uRz - uRx * uLz;
  if (fabsf(det) < 1e-6f) return false;
  tL = uRx / det;
  tR = -uLx / det;
  return true;
}

bool isSafe(float x, float z) {
  if (x < cfg.boxXMin || x > cfg.boxXMax || z < cfg.boxZMin || z > cfg.boxZMax) return false;
  float tL, tR;
  if (!tensions(x, z, tL, tR)) return false;
  return tL >= minTension && tR >= minTension && tL <= MAX_TENSION && tR <= MAX_TENSION;
}

// 離安全區多遠 (0 = 在安全區內)：超出方框的 cm，加上張力不足 / 過大的量 (換算成 cm 等級)
float violation(float x, float z) {
  float v = max(0.0f, cfg.boxXMin - x) + max(0.0f, x - cfg.boxXMax) + max(0.0f, cfg.boxZMin - z) +
            max(0.0f, z - cfg.boxZMax);
  float tL, tR;
  if (!tensions(x, z, tL, tR)) return 1e6f;
  v += 50.0f * (max(0.0f, minTension - tL) + max(0.0f, minTension - tR) + max(0.0f, tL - MAX_TENSION) +
                max(0.0f, tR - MAX_TENSION));
  return v;
}

// 為什麼 (x,z) 不在安全區 (給訊息用)
void whyUnsafe(float x, float z, char *buf, size_t n) {
  float tL = 0, tR = 0;
  bool ok = tensions(x, z, tL, tR);
  if (x < cfg.boxXMin || x > cfg.boxXMax) {
    snprintf(buf, n, "x %.1f 超出方框 %.1f~%.1f", x, cfg.boxXMin, cfg.boxXMax);
  } else if (z < cfg.boxZMin || z > cfg.boxZMax) {
    snprintf(buf, n, "z %.1f 超出方框 %.1f~%.1f", z, cfg.boxZMin, cfg.boxZMax);
  } else if (!ok) {
    snprintf(buf, n, "幾何上算不出張力");
  } else if (tL < minTension) {
    snprintf(buf, n, "左線張力 %.3f < %.3f，太靠近右馬達正下方，左線會鬆", tL, minTension);
  } else if (tR < minTension) {
    snprintf(buf, n, "右線張力 %.3f < %.3f，太靠近左馬達正下方，右線會鬆", tR, minTension);
  } else if (tL > MAX_TENSION || tR > MAX_TENSION) {
    snprintf(buf, n, "張力 左 %.2f 右 %.2f > %.1f，太靠近上緣，線拉太緊", tL, tR, MAX_TENSION);
  } else {
    snprintf(buf, n, "在安全區內");
  }
}

// 從 (cx,cz) 走到 (nx,nz) 可不可以。
// 已經在安全區外 (pos 輸入在外面、或量化讓最後一步多走了一點點) 時，只准走「離安全區更近」的方向。
bool stepAllowed(float cx, float cz, float nx, float nz) {
  if (isSafe(nx, nz)) return true;
  if (!isSafe(cx, cz)) return violation(nx, nz) < violation(cx, cz);
  return false;
}

// 從 (x0,z0) 往 (ux,uz) 方向直線走，照 stepAllowed 的規則最多能走幾 cm (最多 maxD)。
//   在安全區內：走到碰到邊界為止。
//   在安全區外：只要離安全區越來越近就能走；進到安全區之後就不能再出去。
// enterD 不是 nullptr 時，回傳走幾 cm 會進到安全區 (進不去 = -1；本來就在裡面 = 0)
float reachAlong(float x0, float z0, float ux, float uz, float maxD, float *enterD) {
  const float STEP = 0.05f;
  float d = 0.0f, cx = x0, cz = z0;
  float enter = isSafe(x0, z0) ? 0.0f : -1.0f;
  while (d < maxD) {
    float nd = min(d + STEP, maxD);
    float nx = x0 + ux * nd, nz = z0 + uz * nd;
    if (!stepAllowed(cx, cz, nx, nz)) break;
    if (enter < 0.0f && isSafe(nx, nz)) enter = nd;
    d = nd;
    cx = nx;
    cz = nz;
  }
  if (enterD) *enterD = enter;
  return d;
}

// 印出往右 / 左 / 下 / 上最多能走多遠。不在安全區時，另外說走幾 cm 會進到安全區
void printReach() {
  static const float DIRS[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
  static const char *NAMES[4] = {"右", "左", "下", "上"};
  bool safe = isSafe(posX, posZ);
  out.print(safe ? "從目前位置直線最多能走：" : "不在安全區，只能往安全區裡面走。各方向最多能走：");
  for (int i = 0; i < 4; i++) {
    float enter = 0.0f;
    float d = reachAlong(posX, posZ, DIRS[i][0], DIRS[i][1], 100.0f, &enter);
    out.printf("%s%s %.1f", i ? "、" : "", NAMES[i], d);
    if (!safe && enter > 0.0f) out.printf(" (走 %.1f 進安全區)", enter);
  }
  out.println(" cm");
}

// 被安全區擋住時，把方向往左右轉 15° … 75° 再試 (長度乘 cos)，鯨魚就會沿著邊界滑。
// 回傳轉了幾格 (0 = 直接走)，-1 = 怎樣都走不了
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

// ==========================================
// 馬達
// ==========================================
// 線速度 (cm/s) → 脈寬 (µs，不取整數；量化在 writeUs 做)
float pulseFor(int i, float vCms) {
  const MotorCfg &m = cfg.m[i];
  if (fabsf(vCms) < MIN_SPOOL_CMS) return (float)m.stopUs;
  float frac = min(fabsf(vCms) / spoolMaxCms(i), 1.0f);
  float off = m.dbUs + frac * (m.rangeUs - m.dbUs);
  int sgn = (vCms > 0.0f ? 1 : -1) * m.dir;
  return m.stopUs + sgn * off;
}

// pulseFor 的反函數：這個脈寬在模型裡的線速度
float modelSpeed(int i, float us) {
  const MotorCfg &m = cfg.m[i];
  float off = (us - m.stopUs) * m.dir;   // 正 = 放線方向
  float a = fabsf(off);
  if (a <= m.dbUs) return 0.0f;
  float frac = min((a - m.dbUs) / (float)(m.rangeUs - m.dbUs), 1.0f);
  return (off > 0.0f ? 1.0f : -1.0f) * frac * spoolMaxCms(i);
}

// us <= 0：不送脈衝。回傳實際送出的脈寬 (四捨五入到 LEDC 最接近的一格，不會整批偏同一邊)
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

// 換脈寬。要求的是停止脈寬 (或不送) 時，模型速度就是 0 (量化差的零點幾 µs 在伺服的死區內)
void setMotors(float usL, float usR) {
  integrateNow();
  float req[2] = {usL, usR};
  for (int i = 0; i < 2; i++) {
    float sent = writeUs(i, req[i]);
    bool still = req[i] <= 0.0f || req[i] == (float)cfg.m[i].stopUs || mode == MODE_RAW;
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

// 從目前位置走到 (nx,nz) 這一步要的兩條線速度。
// 任何一顆超過自己的最高線速度，就把這一步等比例縮短 (方向不變)。
void planTo(float nx, float nz, float dt, Plan &p) {
  float tL, tR;
  lengthsAt(nx, nz, tL, tR);
  float vL = (tL - lenL) / dt;
  float vR = (tR - lenR) / dt;
  float k = max(fabsf(vL) / spoolMaxCms(0), fabsf(vR) / spoolMaxCms(1));
  p.limited = k > 1.0f;
  if (p.limited) {
    nx = posX + (nx - posX) / k;
    nz = posZ + (nz - posZ) / k;
    lengthsAt(nx, nz, tL, tR);
    vL = (tL - lenL) / dt;
    vR = (tR - lenR) / dt;
  }
  p.move = true;
  p.nx = nx;
  p.nz = nz;
  p.vL = vL;
  p.vR = vR;
  p.wx = (nx - posX) / dt;
  p.wz = (nz - posZ) / dt;
}

// 送出這一步的速度。位置不在這裡改：馬達接下來真的轉多久，integrateNow 就加多少
void applyPlan(const Plan &p) {
  driveSpools(p.vL, p.vR);
}

// ==========================================
// 搖桿與按鈕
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
  out.printf("搖桿中心 u=%d v=%d", joyCenterU, joyCenterV);
  if (joyCalOk) {
    out.println("  OK");
  } else {
    out.println("\n! 中心值離 2048 太遠：搖桿沒接好，或校正時有人推著。接好、放開後打 cal。在這之前不能 go");
  }
}

// 回傳 -1 ~ 1 (死區在 readJoystick 用圓形的方式扣，才不會吃掉斜推的小分量)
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

void readJoystick(float &u, float &v) {
  u = readAxis(JOY_U_PIN, joyCenterU, cfg.invU);
  v = readAxis(JOY_V_PIN, joyCenterV, cfg.invV);
  float mag = sqrtf(u * u + v * v);
  if (mag < cfg.joyDeadzone) {
    u = 0.0f;
    v = 0.0f;
    return;
  }
  // 推到底 (含斜推超過 1) 時長度 = 1；死區外線性放大
  float outMag = (min(mag, 1.0f) - cfg.joyDeadzone) / (1.0f - cfg.joyDeadzone);
  if (outMag < 0.03f) {   // 剛好停在死區邊緣的小晃動當作沒推，不然放開搖桿也會偷轉
    u = 0.0f;
    v = 0.0f;
    return;
  }
  u *= outMag / mag;
  v *= outMag / mag;
}

// 搖桿 → 這一步。沒有副作用 (停止時也拿來試算)
void planJoy(float u, float v, float dt, Plan &p) {
  p = Plan{};
  float vx = u * cfg.vmaxCms;
  float vz = v * cfg.vmaxCms;   // v 為正 → z 變大 → 往下 (和 game.ino 一樣)
  if (vx == 0.0f && vz == 0.0f) return;
  float nx, nz;
  int k = findStep(vx, vz, dt, nx, nz);
  if (k < 0) {
    p.blocked = true;
    return;
  }
  planTo(nx, nz, dt, p);
  p.sliding = k > 0;
}

// ==========================================
// 輸出
// ==========================================
void printHelp() {
  out.println("--- 指令 (空白行 Enter 或搖桿按鈕 = 停止) ---");
  out.println(" pos <x> <z>          輸入鯨魚目前位置 (cm)");
  out.println(" go / stop            搖桿操控開始 / 停止       off   完全不送脈衝");
  out.println(" raw <l|r> <us|off>   直接送脈寬 (找停止點用，不會更新位置估算)");
  out.println(" jog <l|r> <cm> [cm/s]  單顆放線(+)/收線(-) 指定長度");
  out.println(" meas <cm>            上一次 jog 實際量到的變化 → 自動修正那顆的轉速與方向");
  out.println(" line <dx> <dz> [cm/s]  鯨魚走直線 (兩顆一起動)");
  out.println(" mid <l|r> <us>       停止脈寬       dir <l|r> <1|-1>  方向");
  out.println(" rpm <l|r> <rpm>      最高轉速       db <l|r> <us>      死區補償");
  out.println(" range <l|r> <us>     最高速對應的脈寬偏移 (預設 500)");
  out.println(" vmax <cm/s>  dz <0~0.5>  inv <u|v>  cal   搖桿：最高速度 / 死區 / 反向 / 重新校正中心");
  out.println(" spool <cm> 捲線輪半徑   span <cm> 綁點距離   dist <cm> 馬達距離");
  out.println(" box <xmin> <xmax> <zmin> <zmax>   安全區方框      tmin <0.03~0.5>  每條線最少承受的重量比例");
  out.println(" ref  參考點 (磁簧) 狀態   ref on|off  開關   ref r <cm>  感應範圍   ref cal  重新記錄沒磁鐵的準位");
  out.println(" j  狀態列開關   show  全部參數   save  存到 flash   defaults  回到預設   h  說明");
}

void printConfig() {
  float circ = 2.0f * PI * cfg.spoolRadiusCm;
  out.println("--- 參數 ---");
  out.printf("幾何：馬達距離 %.1f cm、綁點距離 %.1f cm、捲線輪半徑 %.2f cm (一圈 %.2f cm)\n",
             cfg.distCm, cfg.spanCm, cfg.spoolRadiusCm, circ);
  for (int i = 0; i < 2; i++) {
    const MotorCfg &m = cfg.m[i];
    out.printf("%s馬達：停止 %d us、方向 %+d、%.1f RPM (線速 %.2f cm/s，在停止 ±%d us)、死區補償 %d us\n",
               i == 0 ? "左" : "右", m.stopUs, m.dir, m.rpm, spoolMaxCms(i), m.rangeUs, m.dbUs);
  }
  out.printf("搖桿：最高 %.1f cm/s、死區 %.2f、u %s、v %s、中心 u=%d v=%d%s\n", cfg.vmaxCms, cfg.joyDeadzone,
             cfg.invU ? "反向" : "正常", cfg.invV ? "反向" : "正常", joyCenterU, joyCenterV,
             joyCalOk ? "" : " (不合理，不能 go)");
  out.printf("安全區：x %.1f~%.1f、z %.1f~%.1f cm，張力 %.2f~%.2f 倍重量 (tmin 可改下限)\n", cfg.boxXMin,
             cfg.boxXMax, cfg.boxZMin, cfg.boxZMax, minTension, MAX_TENSION);
  float tL = 0, tR = 0;
  bool ok = tensions(posX, posZ, tL, tR);
  out.printf("位置 (%.1f, %.1f) cm、線長 左 %.1f 右 %.1f cm、張力 左 %.2f 右 %.2f%s\n", posX, posZ, lenL, lenR,
             ok ? tL : 0.0f, ok ? tR : 0.0f, isSafe(posX, posZ) ? "" : "  ! 不在安全區");
  printReach();
  out.printf("參考點 (磁簧 %d 個)：%s，感應範圍 %.1f cm，差超過 %.0f cm 不修正。打 ref 看每個磁簧\n", NUM_REEDS,
             refOn ? "開" : "關", refRangeCm, REF_MAX_ERR_CM);
}

void printJoyStatus(bool dry, float u, float v, const Plan &p) {
  const char *pre = dry ? "(停止中，試算) " : "";
  if (!p.move) {
    out.printf("%s搖桿 u%+.2f v%+.2f | %s\n", pre, u, v, p.blocked ? "被安全區擋住，不動" : "不動");
    return;
  }
  out.printf("%s搖桿 u%+.2f v%+.2f | 鯨魚 (%+.1f, %+.1f) cm/s | 線 左%+.2f 右%+.2f cm/s | 脈寬 左%.0f 右%.0f | 位置 (%.1f, %.1f)%s%s\n",
             pre, u, v, p.wx, p.wz, p.vL, p.vR, pulseFor(0, p.vL), pulseFor(1, p.vR), posX, posZ,
             p.sliding ? " [沿邊界滑]" : "", p.limited ? " [超過馬達最高速，整體放慢]" : "");
}

void printProgress() {
  out.printf("  位置 (%.1f, %.1f)  線長 左 %.2f 右 %.2f  脈寬 左%.0f 右%.0f\n", posX, posZ, lenL, lenR, lastUs[0],
             lastUs[1]);
}

// ==========================================
// 動作
// ==========================================
void finishJog(const char *why) {
  lastJogMotor = jogMotor;
  lastJogStartLen = jogStartLen;
  lastJogCmd = (jogMotor == 0 ? lenL : lenR) - jogStartLen;
  out.printf("jog %s：%s線指令變化 %+.2f cm (%+.2f 圈)。量實際變化後輸入 meas <cm>\n", why,
             jogMotor == 0 ? "左" : "右", lastJogCmd, lastJogCmd / (2.0f * PI * cfg.spoolRadiusCm));
  jogMotor = -1;
}

void stopMotion(const char *msg) {
  holdStill();   // 先把到現在為止的移動算進估算
  if (mode == MODE_JOG) finishJog("中斷");
  mode = MODE_IDLE;
  out.println(msg);
}

void endJog(const char *why) {
  holdStill();
  finishJog(why);
  mode = MODE_IDLE;
}

void tickJog() {
  float cur = jogMotor == 0 ? lenL : lenR;
  float rem = jogTargetLen - cur;
  if (fabsf(rem) < 0.01f) {
    endJog("完成");
    return;
  }
  float v = (rem > 0.0f ? 1.0f : -1.0f) * min(jogSpeed, spoolMaxCms(jogMotor));
  if (fabsf(v) * CTRL_S > fabsf(rem)) v = rem / CTRL_S;   // 最後一小段
  float nL = lenL + (jogMotor == 0 ? v * CTRL_S : 0.0f);
  float nR = lenR + (jogMotor == 1 ? v * CTRL_S : 0.0f);
  float x, z;
  if (!forwardKin(nL, nR, x, z) || !stepAllowed(posX, posZ, x, z)) {
    char why[112] = "線長在幾何上做不到";
    if (forwardKin(nL, nR, x, z)) whyUnsafe(x, z, why, sizeof why);
    out.printf("! 再走會離開安全區 (%s)，jog 停在這裡\n", why);
    endJog("提早結束");
    return;
  }
  driveSpools(jogMotor == 0 ? v : 0.0f, jogMotor == 1 ? v : 0.0f);
  if (vEff[jogMotor] == 0.0f) endJog("完成");   // 剩下的太短，馬達已經動不了
}

void endLine(const char *msg) {
  holdStill();
  mode = MODE_IDLE;
  out.printf("%s，位置 (%.2f, %.2f)。量鯨魚實際走到哪裡，和指令比較\n", msg, posX, posZ);
}

void tickLine() {
  float dx = lineTX - posX, dz = lineTZ - posZ;
  float d = sqrtf(dx * dx + dz * dz);
  if (d < 0.01f) {
    endLine("line 完成");
    return;
  }
  float step = lineSpeed * CTRL_S;
  float nx = step >= d ? lineTX : posX + dx / d * step;
  float nz = step >= d ? lineTZ : posZ + dz / d * step;
  if (!stepAllowed(posX, posZ, nx, nz)) {
    char why[112], msg[176];
    whyUnsafe(nx, nz, why, sizeof why);
    snprintf(msg, sizeof msg,
             isSafe(posX, posZ) ? "! line 中途碰到安全區邊界 (%s)，停止" : "! line 再走會離安全區更遠 (%s)，停止",
             why);
    endLine(msg);
    return;
  }
  Plan p{};
  planTo(nx, nz, CTRL_S, p);
  applyPlan(p);
  if (vEff[0] == 0.0f && vEff[1] == 0.0f) endLine("line 完成");   // 剩下的太短，馬達已經動不了
}

// ==========================================
// 指令
// ==========================================
int motorArg(const char *t) {
  if (!strcmp(t, "l") || !strcmp(t, "left")) return 0;
  if (!strcmp(t, "r") || !strcmp(t, "right")) return 1;
  return -1;
}

bool numArg(const char *t, float &v) {
  char *end = nullptr;
  v = strtof(t, &end);
  return end != t && *end == 0 && isfinite(v);
}

bool needIdle() {
  if (mode == MODE_JOG || mode == MODE_LINE) {
    out.println("? 先等 jog / line 做完，或 Enter 停止");
    return false;
  }
  return true;
}

void startMode(Mode m) {
  mode = m;
  lastCtrlMs = millis();
  lastProgressMs = millis();
}

void cmdPos(float x, float z) {
  if (mode == MODE_JOG || mode == MODE_LINE) stopMotion("停止");
  integrateNow();
  posX = x;
  posZ = z;
  lengthsAt(posX, posZ, lenL, lenR);
  lastJogMotor = -1;
  float tL = 0, tR = 0;
  bool ok = tensions(posX, posZ, tL, tR);
  out.printf("位置 (%.1f, %.1f) cm、線長 左 %.2f 右 %.2f cm、張力 左 %.2f 右 %.2f\n", posX, posZ, lenL, lenR,
             ok ? tL : 0.0f, ok ? tR : 0.0f);
  if (!isSafe(posX, posZ)) {
    char why[112];
    whyUnsafe(posX, posZ, why, sizeof why);
    out.printf("! 不在安全區 (%s)\n", why);
    printReach();
  }
}

void cmdJog(int i, float cm, float speed) {
  if (!needIdle()) return;
  if (fabsf(cm) < 0.1f || fabsf(cm) > 30.0f) {
    out.println("? jog 長度要在 0.1 ~ 30 cm 之間");
    return;
  }
  if (speed <= 0.0f) {
    out.println("? 速度要大於 0");
    return;
  }
  // 每 0.05 cm 線長檢查一次：和走的時候一樣用 stepAllowed (安全區外只准越走越近)
  int n = (int)ceilf(fabsf(cm) / 0.05f);
  float cx = posX, cz = posZ, x = posX, z = posZ;
  for (int k = 1; k <= n; k++) {
    float d = cm * k / n;
    if (!forwardKin(lenL + (i == 0 ? d : 0.0f), lenR + (i == 1 ? d : 0.0f), x, z)) {
      out.println("? 這樣 jog 完線長在幾何上做不到，換小一點或反方向");
      return;
    }
    if (!stepAllowed(cx, cz, x, z)) {
      char why[112];
      if (isSafe(cx, cz)) {
        whyUnsafe(x, z, why, sizeof why);
        out.printf("? jog 到 %+.1f cm 時鯨魚在 (%.1f, %.1f)，離開安全區：%s。換小一點或反方向\n", d, x, z, why);
      } else {
        whyUnsafe(posX, posZ, why, sizeof why);
        out.printf("? 目前不在安全區 (%s)，jog 只能讓鯨魚越來越靠近安全區；這樣 jog 到 %+.1f cm 時就沒有更靠近。"
                   "換小一點或反方向\n", why, d);
      }
      return;
    }
    cx = x;
    cz = z;
  }
  jogMotor = i;
  jogStartLen = i == 0 ? lenL : lenR;
  jogTargetLen = jogStartLen + cm;
  jogSpeed = speed;
  out.printf("jog %s線 %+.2f cm (%+.2f 圈)，線速 %.1f cm/s。預計鯨魚到 (%.1f, %.1f)\n", i == 0 ? "左" : "右", cm,
             cm / (2.0f * PI * cfg.spoolRadiusCm), min(speed, spoolMaxCms(i)), x, z);
  startMode(MODE_JOG);
}

void cmdMeas(float actual) {
  if (lastJogMotor < 0) {
    out.println("? 先 jog 一次 (pos 之後要重新 jog)");
    return;
  }
  if (fabsf(lastJogCmd) < 0.5f) {
    out.println("? 上一次 jog 太短 (< 0.5 cm)，量不準。jog 長一點再量");
    return;
  }
  float ratio = actual / lastJogCmd;
  if (fabsf(ratio) < 0.2f || fabsf(ratio) > 5.0f) {
    out.printf("? 實際 / 指令 = %.2f，差太多，先確認量的是對的那條線 (沒有修改)\n", ratio);
    return;
  }
  MotorCfg &m = cfg.m[lastJogMotor];
  const char *name = lastJogMotor == 0 ? "左" : "右";
  if (ratio < 0.0f) {
    m.dir = -m.dir;
    ratio = -ratio;
    out.printf("%s馬達方向相反 → dir 改成 %+d\n", name, m.dir);
  }
  float oldRpm = m.rpm;
  m.rpm = constrain(oldRpm * ratio, 1.0f, 300.0f);
  out.printf("%s馬達：實際 / 指令 = %.3f → 轉速 %.1f → %.1f RPM\n", name, ratio, oldRpm, m.rpm);

  // 位置估算也改成實際量到的
  float nL = lenL, nR = lenR;
  if (lastJogMotor == 0) nL = lastJogStartLen + actual;
  else nR = lastJogStartLen + actual;
  float x, z;
  if (forwardKin(nL, nR, x, z)) {
    lenL = nL;
    lenR = nR;
    posX = x;
    posZ = z;
    out.printf("位置估算改成 (%.1f, %.1f)。再 jog 一次確認，應該很接近了\n", posX, posZ);
  } else {
    out.println("! 用量到的線長算不出位置，請用 pos 重新輸入");
  }
  lastJogMotor = -1;
}

void cmdLine(float dx, float dz, float speed) {
  if (!needIdle()) return;
  if (speed <= 0.0f) {
    out.println("? 速度要大於 0");
    return;
  }
  float len = sqrtf(dx * dx + dz * dz);
  if (len < 0.01f) {
    out.println("? line 的距離太短");
    return;
  }
  float tx = posX + dx, tz = posZ + dz;
  float ux = dx / len, uz = dz / len;
  float enter = 0.0f;
  float reach = reachAlong(posX, posZ, ux, uz, len, &enter);
  if (reach < len) {
    char why[112];
    if (enter >= 0.0f) {
      // 本來在裡面、或走進去了，再走會出來。說是哪一點、為什麼
      float d = min(reach + 0.05f, len);
      float x = posX + ux * d, z = posZ + uz * d;
      whyUnsafe(x, z, why, sizeof why);
      out.printf("? 走到 (%.1f, %.1f) 會離開安全區：%s。這個方向最多走 %.1f cm\n", x, z, why, reach);
    } else {
      whyUnsafe(posX, posZ, why, sizeof why);
      out.printf("? 目前不在安全區 (%s)，只能往更靠近安全區的方向走。這個方向走 %.1f cm 之後就沒有更靠近\n", why,
                 reach);
      printReach();
    }
    return;
  }
  lineTX = tx;
  lineTZ = tz;
  lineSpeed = speed;
  out.printf("line (%.1f, %.1f) → (%.1f, %.1f)，%.1f cm/s\n", posX, posZ, tx, tz, speed);
  startMode(MODE_LINE);
}

void cmdRaw(int i, const char *arg) {
  if (!needIdle()) return;
  int us = 0;
  if (strcmp(arg, "off")) {
    float v;
    if (!numArg(arg, v) || v < 500 || v > 2500) {
      out.println("? raw 的脈寬要在 500 ~ 2500 us (或 off)");
      return;
    }
    us = (int)lroundf(v);
  }
  if (mode != MODE_RAW) {
    // 進 raw 時另一顆先停住
    holdStill();
    out.println("raw 模式：不會更新位置估算，結束後請用 pos 重新輸入位置");
  }
  mode = MODE_RAW;
  if (us > 0) pulsesOn = true;
  setMotors(i == 0 ? (float)us : lastUs[0], i == 1 ? (float)us : lastUs[1]);
  out.printf("raw：左 %.0f us、右 %.0f us (0 = 沒送)\n", lastUs[0], lastUs[1]);
}

// 幾何改了：位置不變，重算線長
void geometryChanged() {
  integrateNow();
  lengthsAt(posX, posZ, lenL, lenR);
  lastJogMotor = -1;
}

// ==========================================
// 參考點 (磁簧開關)
// ==========================================
const char *levelName(int level) { return level == LOW ? "LOW" : "HIGH"; }

// 記錄每個磁簧沒有磁鐵時的準位 (讀 20 次、多數決)。讀的時候有變動就提醒
void calibrateReeds() {
  int lowCount[NUM_REEDS] = {0};
  for (int k = 0; k < 20; k++) {
    for (int i = 0; i < NUM_REEDS; i++) lowCount[i] += digitalRead(REED_PINS[i]) == LOW;
    delay(5);
  }
  unsigned long now = millis();
  out.print("磁簧沒有磁鐵時：");
  for (int i = 0; i < NUM_REEDS; i++) {
    ReedRef &r = reeds[i];
    r.idle = lowCount[i] > 10 ? LOW : HIGH;
    r.lastRead = r.idle;
    r.lastChange = now;
    r.active = false;
    out.printf("%s%d=%s%s", i ? "  " : "", i + 1, levelName(r.idle),
               (lowCount[i] != 0 && lowCount[i] != 20) ? "(在跳!)" : "");
  }
  out.println();
}

// 磁簧 i 剛觸發 = 磁鐵剛進到半徑 refRangeCm 的感應圓。猜鯨魚真的在圓上哪一點：
//   有在動：照估算的移動方向和側向位置，取這條路線「進圓」的那一點
//           (轉速不準時，誤差大多在前進方向上，估算可能已經在圓裡面或還沒到)
//   沒在動：圓上離估算最近的點；估算已經在圓裡面就不用改
void refPoint(int i, float &nx, float &nz) {
  float r = refRangeCm;
  float ex = posX - REED_X[i], ez = posZ - REED_Z[i];
  float sp = sqrtf(velX * velX + velZ * velZ);
  if (sp > 0.2f) {
    float ux = velX / sp, uz = velZ / sp;   // 前進方向
    float tx = -uz, tz = ux;                // 側向
    float lat = ex * tx + ez * tz;
    if (fabsf(lat) < r) {
      float back = sqrtf(r * r - lat * lat);
      nx = REED_X[i] + lat * tx - back * ux;
      nz = REED_Z[i] + lat * tz - back * uz;
    } else {   // 照估算的路線根本碰不到圓：取側邊的切點
      float sg = lat > 0.0f ? 1.0f : -1.0f;
      nx = REED_X[i] + sg * r * tx;
      nz = REED_Z[i] + sg * r * tz;
    }
    return;
  }
  float d = sqrtf(ex * ex + ez * ez);
  if (d <= r || d < 1e-4f) {
    nx = posX;
    nz = posZ;
    return;
  }
  nx = REED_X[i] + ex / d * r;
  nz = REED_Z[i] + ez / d * r;
}

// 磁簧 i 觸發：用它的位置修正估算
void onReedTrigger(int i) {
  ReedRef &r = reeds[i];
  r.count++;
  integrateNow();   // 先把到現在為止的移動算進估算
  float dc = sqrtf((posX - REED_X[i]) * (posX - REED_X[i]) + (posZ - REED_Z[i]) * (posZ - REED_Z[i]));
  out.printf("[磁簧 %d (%.1f, %.1f)] 估算 (%.1f, %.1f)", i + 1, REED_X[i], REED_Z[i], posX, posZ);
  if (dc > REF_MAX_ERR_CM) {
    out.printf(" 離磁簧 %.1f cm，超過 %.0f cm，不修正 (誤觸、接錯，或估算已經跑掉；確定鯨魚在這裡就打 pos %.1f %.1f)\n",
               dc, REF_MAX_ERR_CM, REED_X[i], REED_Z[i]);
    return;
  }
  float nx, nz;
  refPoint(i, nx, nz);
  float ex = posX - nx, ez = posZ - nz;   // 估算差多少 (估算 - 猜的真位置)
  r.hasErr = true;
  r.errX = ex;
  r.errZ = ez;
  if (sqrtf(ex * ex + ez * ez) < 0.1f) {
    out.println("，差不到 0.1 cm，不用修正");
  } else if (!refOn) {
    out.printf("，估算差 x %+.1f、z %+.1f cm。參考點關閉，不修正\n", ex, ez);
  } else if (mode == MODE_JOG) {
    out.printf("，估算差 x %+.1f、z %+.1f cm。jog 中不修正 (會讓 meas 算錯)\n", ex, ez);
  } else {
    posX = nx;
    posZ = nz;
    lengthsAt(posX, posZ, lenL, lenR);
    lastJogMotor = -1;   // 線長改了，上一次 jog 的 meas 不能再用
    out.printf(" → 修正成 (%.1f, %.1f)，估算差 x %+.1f、z %+.1f cm\n", posX, posZ, ex, ez);
  }
}

void serviceReeds() {
  unsigned long now = millis();
  for (int i = 0; i < NUM_REEDS; i++) {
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

void printRefStatus() {
  out.printf("--- 參考點：%s，感應範圍 %.1f cm，差超過 %.0f cm 不修正 ---\n", refOn ? "開" : "關", refRangeCm,
             REF_MAX_ERR_CM);
  for (int i = 0; i < NUM_REEDS; i++) {
    const ReedRef &r = reeds[i];
    out.printf("  磁簧 %d  GPIO%-2d (%4.1f, %4.1f)  沒磁鐵 %-4s 現在 %-4s %s 觸發 %3lu 次", i + 1, REED_PINS[i],
               REED_X[i], REED_Z[i], levelName(r.idle), levelName(digitalRead(REED_PINS[i])),
               r.active ? "觸發中" : "      ", (unsigned long)r.count);
    if (r.hasErr) out.printf("  上次差 x %+.1f z %+.1f", r.errX, r.errZ);
    if (!isSafe(REED_X[i], REED_Z[i])) {
      char why[112];
      whyUnsafe(REED_X[i], REED_Z[i], why, sizeof why);
      out.printf("  ! 不在安全區：%s", why);
    }
    out.println();
  }
}

void cmdRef(int n, char **tok) {
  float a = 0;
  if (n == 1) {
    printRefStatus();
  } else if (n == 2 && !strcmp(tok[1], "on")) {
    refOn = true;
    out.println("參考點修正：開");
  } else if (n == 2 && !strcmp(tok[1], "off")) {
    refOn = false;
    out.println("參考點修正：關 (觸發時只印誤差)");
  } else if (n == 3 && !strcmp(tok[1], "r") && numArg(tok[2], a) && a >= 0.0f && a <= 5.0f) {
    refRangeCm = a;
    out.printf("磁簧感應範圍 %.1f cm\n", a);
  } else if (n == 2 && !strcmp(tok[1], "cal")) {
    calibrateReeds();
  } else {
    out.println("? ref / ref on / ref off / ref r <0~5 cm> / ref cal");
  }
}

void handleLine(char *s) {
  char *tok[6];
  int n = 0;
  for (char *p = strtok(s, " \t,"); p && n < 6; p = strtok(nullptr, " \t,")) tok[n++] = p;
  if (n == 0) {
    if (mode != MODE_IDLE) stopMotion("停止");
    else holdStill();
    return;
  }
  const char *c = tok[0];
  float a = 0, b = 0, d = 0, e = 0;
  int mi = n >= 2 ? motorArg(tok[1]) : -1;

  if (!strcmp(c, "h") || !strcmp(c, "?") || !strcmp(c, "help")) {
    printHelp();
  } else if (!strcmp(c, "show")) {
    printConfig();
  } else if (!strcmp(c, "stop") || !strcmp(c, "s")) {
    stopMotion("停止");
  } else if (!strcmp(c, "off")) {
    holdStill();
    if (mode == MODE_JOG) finishJog("中斷");
    mode = MODE_IDLE;
    pulsesOn = false;
    holdStill();
    out.println("完全不送脈衝 (馬達沒有訊號)");
  } else if (!strcmp(c, "go")) {
    if (!needIdle()) return;
    if (!joyCalOk) {
      out.println("? 搖桿中心不合理，先接好搖桿、放開，再打 cal");
      return;
    }
    holdStill();
    startMode(MODE_JOY);
    out.printf("搖桿操控開始，位置 (%.1f, %.1f)。Enter 或按搖桿按鈕停止\n", posX, posZ);
  } else if (!strcmp(c, "pos") && n == 3 && numArg(tok[1], a) && numArg(tok[2], b)) {
    cmdPos(a, b);
  } else if (!strcmp(c, "jog") && (n == 3 || n == 4) && mi >= 0 && numArg(tok[2], a)) {
    if (n == 4 && !numArg(tok[3], b)) {
      out.println("? 速度要是數字");
      return;
    }
    cmdJog(mi, a, n == 4 ? b : DEFAULT_TEST_SPEED_CMS);
  } else if (!strcmp(c, "meas") && n == 2 && numArg(tok[1], a)) {
    cmdMeas(a);
  } else if (!strcmp(c, "line") && (n == 3 || n == 4) && numArg(tok[1], a) && numArg(tok[2], b)) {
    if (n == 4 && !numArg(tok[3], d)) {
      out.println("? 速度要是數字");
      return;
    }
    cmdLine(a, b, n == 4 ? d : DEFAULT_TEST_SPEED_CMS);
  } else if (!strcmp(c, "raw") && n == 3 && mi >= 0) {
    cmdRaw(mi, tok[2]);
  } else if (!strcmp(c, "mid") && n == 3 && mi >= 0 && numArg(tok[2], a) && a >= 1000 && a <= 2000) {
    cfg.m[mi].stopUs = (int)lroundf(a);
    if (mode == MODE_IDLE) holdStill();
    out.printf("%s馬達停止脈寬 = %d us\n", mi == 0 ? "左" : "右", cfg.m[mi].stopUs);
  } else if (!strcmp(c, "dir") && n == 3 && mi >= 0 && numArg(tok[2], a) && (a == 1 || a == -1)) {
    cfg.m[mi].dir = (int)a;
    out.printf("%s馬達方向 = %+d\n", mi == 0 ? "左" : "右", cfg.m[mi].dir);
  } else if (!strcmp(c, "rpm") && n == 3 && mi >= 0 && numArg(tok[2], a) && a >= 1 && a <= 300) {
    cfg.m[mi].rpm = a;
    out.printf("%s馬達 %.1f RPM (線速 %.2f cm/s)\n", mi == 0 ? "左" : "右", a, spoolMaxCms(mi));
  } else if (!strcmp(c, "db") && n == 3 && mi >= 0 && numArg(tok[2], a) && a >= 0 && a < cfg.m[mi].rangeUs) {
    cfg.m[mi].dbUs = (int)lroundf(a);
    out.printf("%s馬達死區補償 = %d us\n", mi == 0 ? "左" : "右", cfg.m[mi].dbUs);
  } else if (!strcmp(c, "range") && n == 3 && mi >= 0 && numArg(tok[2], a) && a > cfg.m[mi].dbUs && a <= 1000) {
    cfg.m[mi].rangeUs = (int)lroundf(a);
    out.printf("%s馬達最高速在停止 ±%d us\n", mi == 0 ? "左" : "右", cfg.m[mi].rangeUs);
  } else if (!strcmp(c, "vmax") && n == 2 && numArg(tok[1], a) && a >= 0.5f && a <= 50) {
    cfg.vmaxCms = a;
    out.printf("搖桿推到底 = %.1f cm/s\n", a);
  } else if (!strcmp(c, "dz") && n == 2 && numArg(tok[1], a) && a >= 0 && a <= 0.5f) {
    cfg.joyDeadzone = a;
    out.printf("搖桿死區 = %.2f\n", a);
  } else if (!strcmp(c, "inv") && n == 2 && (!strcmp(tok[1], "u") || !strcmp(tok[1], "v"))) {
    bool &f = tok[1][0] == 'u' ? cfg.invU : cfg.invV;
    f = !f;
    out.printf("搖桿 %s %s\n", tok[1], f ? "反向" : "正常");
  } else if (!strcmp(c, "cal")) {
    if (mode != MODE_IDLE && mode != MODE_RAW) {
      out.println("? 停止後再校正");
      return;
    }
    out.println("校正搖桿中心，不要碰搖桿...");
    calibrateJoystick();
  } else if (!strcmp(c, "spool") && n == 2 && numArg(tok[1], a) && a >= 0.3f && a <= 10) {
    cfg.spoolRadiusCm = a;
    out.printf("捲線輪半徑 %.2f cm (一圈 %.2f cm)\n", a, 2.0f * PI * a);
  } else if (!strcmp(c, "span") && n == 2 && numArg(tok[1], a) && a >= 0 && a <= cfg.distCm - 5) {
    if (!needIdle()) return;
    cfg.spanCm = a;
    geometryChanged();
    out.printf("綁點距離 %.1f cm，位置不變、線長改成 左 %.2f 右 %.2f\n", a, lenL, lenR);
  } else if (!strcmp(c, "dist") && n == 2 && numArg(tok[1], a) && a >= cfg.spanCm + 5 && a <= 300) {
    if (!needIdle()) return;
    cfg.distCm = a;
    geometryChanged();
    out.printf("馬達距離 %.1f cm，位置不變、線長改成 左 %.2f 右 %.2f\n", a, lenL, lenR);
  } else if (!strcmp(c, "box") && n == 5 && numArg(tok[1], a) && numArg(tok[2], b) && numArg(tok[3], d) &&
             numArg(tok[4], e) && a < b && d < e && d > 0) {
    cfg.boxXMin = a;
    cfg.boxXMax = b;
    cfg.boxZMin = d;
    cfg.boxZMax = e;
    out.printf("安全區 x %.1f~%.1f、z %.1f~%.1f cm%s\n", a, b, d, e,
               isSafe(posX, posZ) ? "" : "  ! 目前位置不在裡面");
  } else if (!strcmp(c, "tmin") && n == 2 && numArg(tok[1], a) && a >= 0.03f && a <= 0.5f) {
    minTension = a;
    out.printf("每條線至少承受鯨魚重量的 %.2f 倍。目前位置%s\n", a, isSafe(posX, posZ) ? "在安全區內" : "不在安全區內");
  } else if (!strcmp(c, "ref")) {
    cmdRef(n, tok);
  } else if (!strcmp(c, "j")) {
    statusOn = !statusOn;
    out.printf("狀態列 %s\n", statusOn ? "開" : "關");
  } else if (!strcmp(c, "save")) {
    prefs.begin("joytune", false);
    size_t w = prefs.putBytes("cfg", &cfg, sizeof(cfg));
    prefs.putFloat("tmin", minTension);
    prefs.end();
    out.println(w == sizeof(cfg) ? "已存到 flash，重開機會自動載入" : "! 存檔失敗");
  } else if (!strcmp(c, "defaults")) {
    if (!needIdle()) return;
    cfg = DEFAULT_CONFIG;
    minTension = DEFAULT_MIN_TENSION;
    geometryChanged();
    holdStill();
    out.println("回到預設參數 (還沒存；要保留請 save)");
    printConfig();
  } else {
    out.printf("? 看不懂或數值超出範圍: %s", c);
    for (int i = 1; i < n; i++) out.printf(" %s", tok[i]);
    out.println("   (打 h 看指令)");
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
  // 序列埠監控視窗選「沒有行結尾」時，停 80 ms 就當一行結束
  if (lineLen && millis() - lastCharMs > 80) {
    lineBuf[lineLen] = 0;
    handleLine(lineBuf);
    lineLen = 0;
  }
}

void serviceButton() {
  int r = digitalRead(JOY_BTN_PIN);
  unsigned long now = millis();
  if (r != btnLastRead) {
    btnLastRead = r;
    btnLastChange = now;
  }
  if (r == btnStable || now - btnLastChange < DEBOUNCE_MS) return;
  btnStable = r;
  if (r != LOW) return;   // 只在按下時動作
  if (mode == MODE_IDLE) {
    if (!joyCalOk) {
      out.println("按鈕：搖桿中心不合理，不能開始 (先 cal)");
      return;
    }
    holdStill();
    startMode(MODE_JOY);
    out.println("按鈕 → 搖桿操控開始");
  } else {
    stopMotion("按鈕 → 停止");
  }
}

// ==========================================
// 主程式
// ==========================================
void setup() {
  rgbLedWrite(RGB_LED_PIN, 0, 0, 0);   // 沒控制時 GPIO48 浮空，RGB 燈可能吃到雜訊自己亮；送一次全黑並讓這條線保持 LOW
  // 開機時完全不送脈衝 (duty 0)，馬達不會動
  ledcAttach(SERVO_PIN[0], SERVO_PWM_FREQ, SERVO_PWM_RES);
  ledcAttach(SERVO_PIN[1], SERVO_PWM_FREQ, SERVO_PWM_RES);
  writeUs(0, 0);
  writeUs(1, 0);
  pinMode(JOY_BTN_PIN, INPUT_PULLUP);
  for (int i = 0; i < NUM_REEDS; i++) pinMode(REED_PINS[i], INPUT_PULLUP);
  analogReadResolution(12);

  Serial.begin(115200);
  Serial0.begin(115200);
  unsigned long t0 = millis();
  while (!Serial && millis() - t0 < 1500) delay(10);

  out.println();
  out.println("搖桿操控測試 + 馬達參數微調");
  Config saved;
  prefs.begin("joytune", false);
  size_t got = prefs.getBytes("cfg", &saved, sizeof(saved));
  float savedTmin = prefs.getFloat("tmin", DEFAULT_MIN_TENSION);
  prefs.end();
  if (savedTmin >= 0.03f && savedTmin <= 0.5f) minTension = savedTmin;
  if (got == sizeof(saved) && saved.magic == CONFIG_MAGIC) {
    cfg = saved;
    out.println("已載入上次 save 的參數");
  } else {
    out.println("使用預設參數");
  }

  btnStable = btnLastRead = digitalRead(JOY_BTN_PIN);
  btnLastChange = millis();
  out.println("校正搖桿中心，不要碰搖桿...");
  calibrateJoystick();
  calibrateReeds();
  lengthsAt(posX, posZ, lenL, lenR);
  lastIntegrateMs = millis();
  printConfig();
  out.println("先用 pos <x> <z> 輸入鯨魚現在的位置。打 h 看指令。");
  lastCtrlMs = millis();
}

void loop() {
  readSerial();
  serviceButton();
  serviceReeds();

  unsigned long now = millis();
  if (now - lastCtrlMs < CTRL_MS) return;
  lastCtrlMs = now;
  integrateNow();   // 先把上一段實際的移動算進位置，再規劃下一步

  float u, v;
  readJoystick(u, v);
  bool deflected = (u != 0.0f || v != 0.0f);

  if (mode == MODE_JOY || mode == MODE_IDLE) {
    Plan p{};
    if (mode == MODE_JOY) {
      planJoy(u, v, CTRL_S, p);
      if (p.move) applyPlan(p);
      else holdStill();
    } else if (statusOn && deflected) {
      planJoy(u, v, CTRL_S, p);   // 停止中：只試算，不動馬達
    }
    if (statusOn) {
      if (deflected && now - lastStatusMs >= STATUS_MS) {
        lastStatusMs = now;
        printJoyStatus(mode == MODE_IDLE, u, v, p);
      } else if (!deflected && wasDeflected && mode == MODE_JOY) {
        out.printf("搖桿放開 → 停，位置 (%.1f, %.1f)\n", posX, posZ);
      }
    }
    wasDeflected = deflected;
  } else if (mode == MODE_JOG || mode == MODE_LINE) {
    if (mode == MODE_JOG) tickJog();
    else tickLine();
    if (mode != MODE_IDLE && statusOn && now - lastProgressMs >= PROGRESS_MS) {
      lastProgressMs = now;
      printProgress();
    }
  }
}
