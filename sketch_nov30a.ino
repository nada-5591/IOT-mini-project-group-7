#define TRIG_PIN    5
#define ECHO_PIN    18
#define BUZZER_PIN  19

// ความสูงจากเซนเซอร์ถึงพื้นอ้างอิง (เซนติเมตร)
const float SENSOR_HEIGHT = 200.0;

// ระดับน้ำที่ใช้แจ้งเตือน
const float WARNING_LEVEL = 100.0;
const float DANGER_LEVEL  = 150.0;
const float CRITICAL_LEVEL = 180.0;

float waterLevel = 0;
unsigned long previousMillis = 0;

void setup() {
  Serial.begin(115200);

  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  pinMode(BUZZER_PIN, OUTPUT);

  digitalWrite(BUZZER_PIN, HIGH); // ปิดเสียง
  digitalWrite(TRIG_PIN, LOW);

  Serial.println("FLOOD WARNING SYSTEM START");
}

float readDistance() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);

  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  long duration = pulseIn(ECHO_PIN, HIGH, 30000);

  if (duration == 0) return -1;

  return duration * 0.0343 / 2.0;
}

void alarmPattern(int onTime, int offTime) {
  unsigned long now = millis();
  unsigned long cycle = onTime + offTime;

  if (now % cycle < onTime) {
    digitalWrite(BUZZER_PIN, LOW);
  } else {
    digitalWrite(BUZZER_PIN, HIGH);
  }
}

void loop() {
  float distance = readDistance();

  if (distance < 0 || distance > SENSOR_HEIGHT) {
    Serial.println("SENSOR ERROR");
    alarmPattern(100, 100);
    delay(100);
    return;
  }

  waterLevel = SENSOR_HEIGHT - distance;

  Serial.print("Water Level: ");
  Serial.print(waterLevel);
  Serial.println(" cm");

  if (waterLevel >= CRITICAL_LEVEL) {
    Serial.println("CRITICAL FLOOD!");
    digitalWrite(BUZZER_PIN, LOW);
  }
  else if (waterLevel >= DANGER_LEVEL) {
    Serial.println("DANGER!");
    alarmPattern(200, 300);
  }
  else if (waterLevel >= WARNING_LEVEL) {
    Serial.println("WARNING!");
    alarmPattern(100, 1900);
  }
  else {
    Serial.println("NORMAL");
    digitalWrite(BUZZER_PIN, HIGH);
  }

  delay(300);
}

