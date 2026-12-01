#include <WiFi.h>
#include <Wire.h>
#include <time.h>
#include <Preferences.h>
#include <U8g2lib.h>

// ---------------- USER CONFIG ----------------
const char* WIFI_SSID = "Bhupesh Deco X60";
const char* WIFI_PASS = "9888918883";

// IST = UTC +5:30 (19800 seconds)
const long GMT_OFFSET_SEC = 19800;
const int  DAYLIGHT_OFFSET_SEC = 0;

// Flip to LOW if you have a 3-pin active-LOW buzzer module
#define BUZZER_ACTIVE_LEVEL HIGH

// Auto-stop alarm after 5 minutes
const unsigned long ALARM_TIMEOUT_MS = 5UL * 60UL * 1000UL;

// Night auto-dim window (24h format)
const int NIGHT_START_HOUR = 23;
const int NIGHT_END_HOUR   = 7;
const uint8_t BRIGHTNESS_DAY   = 150; // 0-255
const uint8_t BRIGHTNESS_NIGHT = 10;  // Very dim for dark rooms

// ---------------- PINOUT ----------------
#define I2C_SDA    11
#define I2C_SCL    12
#define BTN_BOOT   0
#define PIN_BUZZER 13

// 1.3" I2C OLED (SH1106). Swap SH1106 -> SSD1306 if pixels look shifted
U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);
Preferences prefs;

// ---------------- STATE ----------------
enum ClockState { STATE_CLOCK, STATE_SET_HOUR, STATE_SET_MIN, STATE_RINGING };
ClockState state = STATE_CLOCK;

uint8_t currentContrast = BRIGHTNESS_DAY;

int alarmHour = 7;
int alarmMin = 0;
bool alarmEnabled = false;
int lastTriggeredMin = -1;
unsigned long ringStartMs = 0;

// ---------------- MULTI-ACTION BOOT BUTTON ----------------
enum BtnEvent { BTN_NONE, BTN_SHORT, BTN_DOUBLE, BTN_LONG };

struct MultiButton {
  uint8_t pin;
  bool lastReading = HIGH;
  bool stableState = HIGH;
  unsigned long lastDebounceMs = 0;
  unsigned long pressStartMs = 0;
  unsigned long lastReleaseMs = 0;
  bool longHandled = false;
  int clickCount = 0;

  void begin() { pinMode(pin, INPUT_PULLUP); }

  BtnEvent update() {
    bool reading = digitalRead(pin);
    unsigned long now = millis();

    if (reading != lastReading) {
      lastDebounceMs = now;
      lastReading = reading;
    }

    if ((now - lastDebounceMs) > 30) {
      if (reading != stableState) {
        stableState = reading;
        if (stableState == LOW) {
          pressStartMs = now;
          longHandled = false;
        } else {
          if (!longHandled) {
            clickCount++;
            lastReleaseMs = now;
          }
        }
      }
    }

    // Trigger long press while held (>= 700ms)
    if (stableState == LOW && !longHandled && (now - pressStartMs >= 700)) {
      longHandled = true;
      clickCount = 0;
      return BTN_LONG;
    }

    // Resolve single vs double click after 280ms window
    if (clickCount > 0 && stableState == HIGH && (now - lastReleaseMs >= 280)) {
      int clicks = clickCount;
      clickCount = 0;
      return (clicks >= 2) ? BTN_DOUBLE : BTN_SHORT;
    }

    return BTN_NONE;
  }
};

MultiButton bootBtn = { BTN_BOOT };

// ---------------- HELPERS ----------------
void setBuzzer(bool on) {
  digitalWrite(PIN_BUZZER, on ? BUZZER_ACTIVE_LEVEL : !BUZZER_ACTIVE_LEVEL);
}

void saveAlarm() {
  prefs.begin("alarmclk", false);
  prefs.putInt("hour", alarmHour);
  prefs.putInt("min", alarmMin);
  prefs.putBool("en", alarmEnabled);
  prefs.end();
}

void loadAlarm() {
  prefs.begin("alarmclk", true);
  alarmHour    = prefs.getInt("hour", 7);
  alarmMin     = prefs.getInt("min", 0);
  alarmEnabled = prefs.getBool("en", false);
  prefs.end();
}

void updateBrightness(int hour) {
  bool isNight = (hour >= NIGHT_START_HOUR || hour < NIGHT_END_HOUR);
  uint8_t target = (state == STATE_RINGING || !isNight) ? BRIGHTNESS_DAY : BRIGHTNESS_NIGHT;

  if (target != currentContrast) {
    u8g2.setContrast(target);
    currentContrast = target;
  }
}

void drawStatusMessage(const char* line1, const char* line2 = "") {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_ncenB10_tr);
  u8g2.drawStr(4, 28, line1);
  if (line2[0] != '\0') {
    u8g2.setFont(u8g2_font_6x12_tr);
    u8g2.drawStr(4, 48, line2);
  }
  u8g2.sendBuffer();
}

void connectWiFiAndSync() {
  drawStatusMessage("Connecting WiFi", WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 10000) {
    delay(200);
  }

  if (WiFi.status() == WL_CONNECTED) {
    drawStatusMessage("Syncing NTP...");
    configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, "pool.ntp.org", "time.google.com");
    struct tm timeinfo;
    if (getLocalTime(&timeinfo, 5000)) {
      drawStatusMessage("Time Synced");
      delay(800);
      return;
    }
  }

  drawStatusMessage("WiFi/NTP Failed", "Retrying in BG");
  delay(1200);
}

// ---------------- UI RENDERING ----------------
void drawUI(const struct tm& t) {
  char buf[32];
  u8g2.clearBuffer();

  if (state == STATE_RINGING) {
    if ((millis() / 400) % 2 == 0) {
      u8g2.setFont(u8g2_font_ncenB14_tr);
      u8g2.drawStr(24, 24, "ALARM!");
    }
    snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
    u8g2.setFont(u8g2_font_ncenB14_tr);
    u8g2.drawStr(38, 44, buf);

    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.drawStr(14, 62, "PRESS BOOT: STOP");
  }
  else if (state == STATE_SET_HOUR || state == STATE_SET_MIN) {
    u8g2.setFont(u8g2_font_6x12_tr);
    u8g2.drawStr(18, 14, state == STATE_SET_HOUR ? "SET ALARM HOUR" : "SET ALARM MIN");

    snprintf(buf, sizeof(buf), "%02d:%02d", alarmHour, alarmMin);
    u8g2.setFont(u8g2_font_logisoso24_tn);
    u8g2.drawStr(26, 46, buf);

    if (state == STATE_SET_HOUR) {
      u8g2.drawBox(26, 49, 32, 2);
    } else {
      u8g2.drawBox(68, 49, 32, 2);
    }

    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.drawStr(2, 63, "1x:+1  2x:+5  Hold:OK");
  }
  else {
    // Burn-in mitigation: shift display subtly every minute
    int shiftX = t.tm_min % 5;
    int shiftY = (t.tm_min / 5) % 3;

    snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
    u8g2.setFont(u8g2_font_logisoso28_tn);
    u8g2.drawStr(4 + shiftX, 34 + shiftY, buf);

    snprintf(buf, sizeof(buf), ":%02d", t.tm_sec);
    u8g2.setFont(u8g2_font_ncenB12_tr);
    u8g2.drawStr(96 + shiftX, 34 + shiftY, buf);

    strftime(buf, sizeof(buf), "%a, %d %b", &t);
    u8g2.setFont(u8g2_font_6x12_tr);
    u8g2.drawStr(4 + shiftX, 49 + shiftY, buf);

    if (alarmEnabled) {
      snprintf(buf, sizeof(buf), "ALM %02d:%02d [ON]", alarmHour, alarmMin);
    } else {
      snprintf(buf, sizeof(buf), "ALM %02d:%02d [OFF]", alarmHour, alarmMin);
    }
    u8g2.drawStr(4 + shiftX, 61 + shiftY, buf);
  }

  u8g2.sendBuffer();
}

// ---------------- SETUP & LOOP ----------------
void setup() {
  pinMode(PIN_BUZZER, OUTPUT);
  gpio_set_drive_capability((gpio_num_t)PIN_BUZZER, GPIO_DRIVE_CAP_3);
  setBuzzer(false);

  bootBtn.begin();

  Wire.begin(I2C_SDA, I2C_SCL);
  u8g2.begin();
  u8g2.setContrast(BRIGHTNESS_DAY);

  loadAlarm();
  connectWiFiAndSync();
}

void loop() {
  BtnEvent ev = bootBtn.update();

  struct tm t;
  bool timeValid = getLocalTime(&t, 10);

  if (timeValid) {
    updateBrightness(t.tm_hour);
  }

  // Trigger alarm check
  if (timeValid && state == STATE_CLOCK) {
    int currentMinOfDay = t.tm_hour * 60 + t.tm_min;
    if (alarmEnabled && t.tm_hour == alarmHour && t.tm_min == alarmMin && currentMinOfDay != lastTriggeredMin) {
      lastTriggeredMin = currentMinOfDay;
      ringStartMs = millis();
      state = STATE_RINGING;
    }
  }

  // Handle single-button actions
  switch (state) {
    case STATE_CLOCK:
      if (ev == BTN_SHORT) {
        alarmEnabled = !alarmEnabled;
        saveAlarm();
      } else if (ev == BTN_LONG) {
        state = STATE_SET_HOUR;
      }
      break;

    case STATE_SET_HOUR:
      if (ev == BTN_SHORT)  alarmHour = (alarmHour + 1) % 24;
      if (ev == BTN_DOUBLE) alarmHour = (alarmHour + 5) % 24;
      if (ev == BTN_LONG)   state = STATE_SET_MIN;
      break;

    case STATE_SET_MIN:
      if (ev == BTN_SHORT)  alarmMin = (alarmMin + 1) % 60;
      if (ev == BTN_DOUBLE) alarmMin = (alarmMin + 5) % 60;
      if (ev == BTN_LONG) {
        alarmEnabled = true;
        lastTriggeredMin = -1;
        saveAlarm();
        state = STATE_CLOCK;
      }
      break;

    case STATE_RINGING: {
      bool beep = (millis() % 200) < 100;
      setBuzzer(beep);

      if (ev != BTN_NONE || (millis() - ringStartMs >= ALARM_TIMEOUT_MS)) {
        setBuzzer(false);
        state = STATE_CLOCK;
      }
      break;
    }
  }

  static unsigned long lastDrawMs = 0;
  if (timeValid && (millis() - lastDrawMs >= 200)) {
    lastDrawMs = millis();
    drawUI(t);
  }
}
