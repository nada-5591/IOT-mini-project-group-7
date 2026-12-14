// ===== FLOOD ALARM (ULTRASONIC + BUZZER + WIFI + DISCORD) =====
// เซนเซอร์ ultrasonic + buzzer ทำงานได้เองแม้ไม่มี WiFi
// WiFi เชื่อมต่อแบบไม่บล็อก: ถ้าหลุดจะพยายามต่อใหม่เป็นระยะ
// Discord (ค่าลับอยู่ใน secrets.h):
//   - ทุกครั้งที่ต่อ WiFi ได้: ข้อความ online / reconnect
//   - ระดับ 5 (วิกฤต): ALARM ทันที + เตือนซ้ำทุก ALARM_REPEAT_INTERVAL จนกว่าน้ำจะลด
//   - น้ำลดจากระดับ 5: ข้อความแจ้งว่าพ้นระดับวิกฤต

#include <WiFi.h>
#include <esp_system.h>
#include "secrets.h"
#include "DiscordNotify.h"

#define DEVICE_NAME "flood-alarm"

// -------- DISCORD --------
DiscordNotify discord(DISCORD_WEBHOOK_URL, DEVICE_NAME);

const unsigned long NOTIFY_RETRY_INTERVAL = 10000UL;  // ส่งไม่สำเร็จ ลองใหม่ทุก 10 วิ
const int NOTIFY_MAX_ATTEMPTS = 3;

// ข้อความ ALARM ระดับ 5
const unsigned long ALARM_REPEAT_INTERVAL = 300000UL;  // เตือนซ้ำทุก 5 นาที ขณะยังอยู่ระดับ 5 (0 = ไม่ซ้ำ)
#define ALARM_MENTION ""  // ใส่ "@everyone" หรือ "@here" ถ้าต้องการให้ Discord ping ทุกคน

bool notifyPending = false;          // ข้อความ online / reconnect
int notifyAttempts = 0;
unsigned long lastNotifyAttempt = 0;

bool alarmPending = false;           // ต้องส่ง ALARM ระดับ 5
bool alarmIsRepeat = false;
bool clearPending = false;           // ต้องส่ง "น้ำลดจากระดับ 5"
int prevLevel = -1;                  // ระดับที่ loop เห็นรอบก่อน (ใช้จับการเปลี่ยนระดับ)
unsigned long level5Since = 0;       // เวลาที่เข้าระดับ 5
unsigned long lastAlarmSent = 0;
bool level5BySensorLost = false;     // เข้าระดับ 5 เพราะเซนเซอร์อ่านไม่ได้ตอนน้ำสูง
bool bootNotified = false;           // ส่งข้อความ "online" ตอนบูตไปแล้วหรือยัง
unsigned long wifiLostAt = 0;        // เวลาที่ WiFi หลุด (ใช้บอกว่าหลุดไปนานเท่าไร)
unsigned long offlineSeconds = 0;

const unsigned long WIFI_CHECK_INTERVAL = 1000UL;     // เช็คสถานะทุก 1 วินาที
const unsigned long WIFI_RETRY_INTERVAL = 30000UL;    // หลุดนานเกิน 30 วิ สั่งต่อใหม่

unsigned long lastWifiCheck = 0;
unsigned long lastWifiAttempt = 0;
bool wifiConnected = false;

// -------- GPIO --------
#define TRIG_PIN 5
#define ECHO_PIN 18
#define BUZZER_PIN 19

// -------- WATER LEVEL --------
const float SENSOR_HEIGHT = 200.0;

const float LEVEL_2 = 40.0;
const float LEVEL_3 = 80.0;
const float LEVEL_4 = 120.0;
const float LEVEL_5 = 160.0;

// -------- TIMING --------
const unsigned long SENSOR_INTERVAL = 1000UL;  // อ่านเซนเซอร์ทุก 1 วินาที

// ระดับที่ยืนยันแล้ว (task buzzer อ่านค่านี้)
volatile int currentLevel = -1;

int candidateLevel = -1;
int stableCount = 0;
int errorCount = 0;

unsigned long lastSensorRead = 0;
float lastWater = -1;  // ความสูงน้ำล่าสุด (cm), -1 = ยังไม่มีค่า
bool sensorErrorReported = false;

// -------- READ SENSOR --------
float readDistance() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(3);

  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  unsigned long duration =
    pulseIn(ECHO_PIN, HIGH, 30000);

  if (duration == 0) return -1;

  return duration * 0.0343 / 2.0;
}

// อ่าน 5 ครั้ง แล้วเฉลี่ยค่าที่ใช้ได้
float readAverage() {
  float total = 0;
  int count = 0;

  for (int i = 0; i < 5; i++) {
    float d = readDistance();

    if (d >= 2 && d <= SENSOR_HEIGHT) {
      total += d;
      count++;
    }

    delay(60);
  }

  if (count < 3) return -1;

  return total / count;
}

// -------- LEVEL CALCULATION --------
int calculateLevel(float water) {
  if (water >= LEVEL_5) return 5;
  if (water >= LEVEL_4) return 4;
  if (water >= LEVEL_3) return 3;
  if (water >= LEVEL_2) return 2;

  return 1;
}

// -------- BUZZER --------
// MH-FMD แบบ Low Level Trigger
void alarmControl(int level) {
  unsigned long now = millis();

  if (level <= 1) {  // -1 = ยังไม่ได้ยืนยันระดับ, 1 = ปกติ
    digitalWrite(BUZZER_PIN, HIGH);
    return;
  }

  if (level == 5) {
    digitalWrite(BUZZER_PIN, LOW);
    return;
  }

  unsigned long onTime;
  unsigned long cycle;

  switch (level) {
    // ทุกระดับดัง 1000ms แยกระดับด้วยความถี่ (ระดับสูง = ดังถี่ขึ้น)
    case 2:
      onTime = 1000;  // ดัง 1 วิ เงียบ 4 วิ
      cycle = 5000;
      break;

    case 3:
      onTime = 1000;  // ดัง 1 วิ เงียบ 2 วิ
      cycle = 3000;
      break;

    case 4:
      onTime = 1000;  // ดัง 1 วิ เงียบ 1 วิ
      cycle = 2000;
      break;

    default:
      onTime = 1000;
      cycle = 5000;
  }

  digitalWrite(
    BUZZER_PIN,
    (now % cycle < onTime) ? LOW : HIGH
  );
}

// Task แยกสำหรับ buzzer: ทำงานทุก 10ms ไม่ถูกบล็อกโดยการอ่านเซนเซอร์
void buzzerTask(void* param) {
  for (;;) {
    alarmControl(currentLevel);
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// -------- SENSOR PROCESSING --------
void processSensor() {
  float distance = readAverage();

  // SENSOR ERROR
  if (distance < 0) {
    errorCount++;

    Serial.println("Sensor reading error");

    if (errorCount >= 3) {
      if (currentLevel >= 4) {
        // น้ำอยู่ระดับสูงอยู่แล้ว แล้วเซนเซอร์อ่านไม่ได้
        // = น้ำอาจท่วมถึงหัวเซนเซอร์ ให้ถือว่าเป็นระดับ 5
        if (currentLevel != 5) {
          currentLevel = 5;
          candidateLevel = 5;
          level5BySensorLost = true;
          Serial.println("SENSOR LOST AT HIGH WATER -> LEVEL 5");
        }
      } else if (!sensorErrorReported) {
        Serial.println("SENSOR ERROR (3 times in a row)");
        sensorErrorReported = true;
      }
    }
    return;
  }

  errorCount = 0;
  sensorErrorReported = false;

  float water = SENSOR_HEIGHT - distance;
  lastWater = water;

  int newLevel = calculateLevel(water);

  Serial.print("Distance: ");
  Serial.print(distance);
  Serial.print(" cm | Water: ");
  Serial.print(water);
  Serial.print(" cm | Level: ");
  Serial.println(newLevel);

  // ยืนยันระดับใหม่ 3 รอบก่อนเปลี่ยนสถานะ
  if (newLevel == candidateLevel) {
    stableCount++;
  } else {
    candidateLevel = newLevel;
    stableCount = 1;
  }

  if (stableCount >= 3 &&
      currentLevel != candidateLevel) {

    currentLevel = candidateLevel;
    level5BySensorLost = false;

    Serial.print("LEVEL CHANGED -> ");
    Serial.println(currentLevel);
  }
}

// -------- WIFI --------
// พิมพ์สาเหตุที่ต่อไม่ได้ (201 = ไม่เจอ SSID, 15/202/204 = รหัสผิด)
void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  static unsigned long lastPrint = 0;
  if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    uint8_t r = info.wifi_sta_disconnected.reason;
    if (r == 36) return;  // เกิดตามหลัง 201 เสมอ ไม่ใช่สาเหตุหลัก
    // auto-reconnect ทำให้ event นี้เกิดทุกไม่กี่วินาที: พิมพ์ไม่เกินทุก 10 วิ
    if (lastPrint != 0 && millis() - lastPrint < 10000UL) return;
    lastPrint = millis();
    const char* txt = "";
    switch (r) {
      case WIFI_REASON_NO_AP_FOUND:          txt = "SSID not found (ปิดอยู่ / เป็น 5GHz / อยู่ไกล)"; break;
      case WIFI_REASON_AUTH_FAIL:
      case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
      case WIFI_REASON_HANDSHAKE_TIMEOUT:    txt = "wrong password?"; break;
      case WIFI_REASON_BEACON_TIMEOUT:       txt = "signal lost"; break;
      default: break;
    }
    Serial.printf("WIFI FAIL reason %u %s\n", r, txt);
  }
}

void startWiFi() {
  WiFi.onEvent(onWiFiEvent);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(DEVICE_NAME);  // ต้องเรียกก่อน WiFi.begin()
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWifiAttempt = millis();

  Serial.print("WIFI CONNECTING to ");
  Serial.println(WIFI_SSID);
}

// เรียกจาก loop: ไม่บล็อก จึงไม่กระทบการอ่านเซนเซอร์/buzzer
void checkWiFi() {
  unsigned long now = millis();
  bool connected = (WiFi.status() == WL_CONNECTED);

  if (connected && !wifiConnected) {
    wifiConnected = true;
    Serial.print("WIFI CONNECTED IP: ");
    Serial.print(WiFi.localIP());
    Serial.print(" RSSI: ");
    Serial.println(WiFi.RSSI());

    offlineSeconds = bootNotified ? (now - wifiLostAt) / 1000 : 0;
    notifyPending = true;
    notifyAttempts = 0;
    lastNotifyAttempt = 0;
  } else if (!connected && wifiConnected) {
    wifiConnected = false;
    lastWifiAttempt = now;
    wifiLostAt = now;
    Serial.println("WIFI DISCONNECTED");
  }

  if (!connected && now - lastWifiAttempt >= WIFI_RETRY_INTERVAL) {
    lastWifiAttempt = now;
    Serial.println("WIFI RETRY");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
}

// -------- DISCORD NOTIFY --------
const char* resetReasonText() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "power on";
    case ESP_RST_SW:       return "software reset";
    case ESP_RST_PANIC:    return "panic/crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:      return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout (ไฟตก)";
    case ESP_RST_EXT:      return "external reset";
    case ESP_RST_DEEPSLEEP:return "deep sleep wake";
    default:               return "other";
  }
}

String levelText() {
  if (currentLevel < 1) return "รอยืนยัน";
  return String(currentLevel);
}

String buildConnectMessage() {
  String msg;
  if (!bootNotified) {
    msg = "🟢 **" DEVICE_NAME "** online (เชื่อมต่อ WiFi แล้ว)\n";
    msg += "reset: " + String(resetReasonText()) + "\n";
  } else {
    msg = "🔄 **" DEVICE_NAME "** เชื่อมต่อ WiFi ใหม่ (หลุดไป ~" +
          String(offlineSeconds) + " วินาที)\n";
  }
  msg += "SSID: " WIFI_SSID ", IP: " + WiFi.localIP().toString() +
         ", RSSI " + String(WiFi.RSSI()) + " dBm\n";
  msg += "ระดับน้ำ: " + levelText();
  if (lastWater >= 0) msg += " (" + String(lastWater, 1) + " cm)";
  return msg;
}

String durationText(unsigned long ms) {
  unsigned long sec = ms / 1000;
  if (sec < 60) return String(sec) + " วินาที";
  if (sec < 3600) return String(sec / 60) + " นาที";
  return String(sec / 3600) + " ชม. " + String((sec % 3600) / 60) + " นาที";
}

String waterText() {
  if (level5BySensorLost) return "เซนเซอร์อ่านไม่ได้ (น้ำอาจท่วมถึงหัวเซนเซอร์)";
  if (lastWater < 0) return "-";
  return String(lastWater, 1) + " cm";
}

String buildAlarmMessage() {
  unsigned long now = millis();
  String msg;
  if (strlen(ALARM_MENTION)) msg = String(ALARM_MENTION) + "\n";
  if (!alarmIsRepeat) {
    msg += "🚨 **ALARM ระดับ 5 วิกฤต** 🚨\n";
  } else {
    msg += "🚨 **ยังอยู่ระดับ 5 วิกฤต** (นาน " + durationText(now - level5Since) + ")\n";
  }
  msg += "ระดับน้ำ: " + waterText() + "\n";
  if (!alarmIsRepeat && now - level5Since > 15000UL) {
    // ส่งช้ากว่าเหตุการณ์จริง (เช่น WiFi หลุดตอนนั้น)
    msg += "เกิดเมื่อ " + durationText(now - level5Since) + " ที่แล้ว\n";
  }
  msg += "อุปกรณ์: " DEVICE_NAME;
  return msg;
}

String buildClearMessage() {
  String msg = "✅ **น้ำลดจากระดับ 5 แล้ว** ตอนนี้ระดับ " + levelText();
  if (lastWater >= 0) msg += " (" + String(lastWater, 1) + " cm)";
  return msg;
}

// จับการเปลี่ยนระดับเพื่อตั้งคิวข้อความ (เรียกจาก loop ทุกรอบ)
void trackLevel() {
  int lvl = currentLevel;
  unsigned long now = millis();

  if (lvl != prevLevel) {
    if (lvl == 5) {
      level5Since = now;
      alarmPending = true;
      alarmIsRepeat = false;
      clearPending = false;  // ขึ้นมาใหม่ก่อนส่ง "น้ำลด" ทัน: ไม่ต้องส่ง
      Serial.println("[notify] queue ALARM level 5");
    } else if (prevLevel == 5 && lvl >= 1) {
      if (alarmPending && !alarmIsRepeat) {
        // ALARM ยังไม่ได้ส่งเลย (เช่น WiFi หลุด) ก็ยังต้องส่ง แล้วตามด้วย "น้ำลด"
      } else {
        alarmPending = false;
      }
      clearPending = true;
      Serial.println("[notify] queue level-5 cleared");
    }
    prevLevel = lvl;
  }

  // เตือนซ้ำขณะยังอยู่ระดับ 5
  if (lvl == 5 && ALARM_REPEAT_INTERVAL > 0 && !alarmPending &&
      lastAlarmSent != 0 && now - lastAlarmSent >= ALARM_REPEAT_INTERVAL) {
    alarmPending = true;
    alarmIsRepeat = true;
  }
}

// ส่งจาก loop (บล็อกราว 1-3 วิระหว่างต่อ HTTPS แต่ buzzer อยู่คนละ task จึงไม่สะดุด)
// ลำดับความสำคัญ: ALARM > น้ำลด > online/reconnect
void handleNotify() {
  if (!alarmPending && !clearPending && !notifyPending) return;
  if (WiFi.status() != WL_CONNECTED) return;  // ALARM ยังค้างคิวไว้ ส่งเมื่อต่อ WiFi ได้

  unsigned long now = millis();
  if (lastNotifyAttempt != 0 && now - lastNotifyAttempt < NOTIFY_RETRY_INTERVAL) return;
  lastNotifyAttempt = now;

  if (!discord.configured()) {
    Serial.println("[discord] webhook URL not set in secrets.h -> skip notify");
    alarmPending = clearPending = notifyPending = false;
    return;
  }

  int kind;  // 0 = alarm, 1 = clear, 2 = connect
  String msg;
  if (alarmPending)      { kind = 0; msg = buildAlarmMessage(); }
  else if (clearPending) { kind = 1; msg = buildClearMessage(); }
  else                   { kind = 2; msg = buildConnectMessage(); }

  Serial.println("[notify] " + msg);
  int code = discord.send(msg);
  bool ok = (code == 204 || code == 200);
  bool fatal = (code == 400 || code == 401 || code == 404);  // ค่าผิด ลองซ้ำก็ไม่ผ่าน

  if (ok) lastNotifyAttempt = 0;  // ข้อความถัดไปในคิวส่งต่อได้เลย

  if (kind == 0) {
    // ALARM: ลองใหม่ทุก 10 วิไปเรื่อยๆ จนกว่าจะสำเร็จ
    if (ok || fatal) {
      alarmPending = false;
      lastAlarmSent = now;
    }
  } else if (kind == 1) {
    if (ok || fatal) clearPending = false;
  } else {
    if (ok) {
      notifyPending = false;
      bootNotified = true;
    } else if (fatal || ++notifyAttempts >= NOTIFY_MAX_ATTEMPTS) {
      Serial.println("[discord] give up this notify");
      notifyPending = false;
      bootNotified = true;
    }
  }
}

// -------- SETUP --------
void setup() {
  Serial.begin(115200);

  // ตั้ง HIGH ก่อนเป็น OUTPUT เพื่อไม่ให้ buzzer ดังตอนบูต
  digitalWrite(BUZZER_PIN, HIGH);
  pinMode(BUZZER_PIN, OUTPUT);

  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);

  xTaskCreatePinnedToCore(buzzerTask, "buzzer", 2048, NULL, 1, NULL, 1);

  startWiFi();

  Serial.println("FLOOD WARNING SYSTEM READY");
}

// -------- MAIN LOOP --------
void loop() {
  unsigned long now = millis();

  if (now - lastSensorRead >= SENSOR_INTERVAL) {
    lastSensorRead = now;
    processSensor();
  }

  if (now - lastWifiCheck >= WIFI_CHECK_INTERVAL) {
    lastWifiCheck = now;
    checkWiFi();
  }

  trackLevel();
  handleNotify();

  delay(10);
}
