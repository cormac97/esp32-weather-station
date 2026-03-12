/*
 * ESP32 Weather Station v5
 * 0.96" Yellow/Blue OLED (128x64) + Thermistor + Open-Meteo + NTP
 *
 * SCREENS (10s each, slide-left transition):
 *   1. Indoor      — thermometer icon + calibrated temp
 *   2. Now Outside — animated weather graphic (left) + temp + condition (right)
 *   3. Today       — animated rain cloud + hourly bar chart
 *   4. Tomorrow    — animated weather graphic (left) + day/hi/lo/rain (right)
 *
 * ANIMATED GRAPHICS (procedurally drawn, no bitmaps needed for outside/tomorrow):
 *   Clear    — sun with rotating rays
 *   Cloud    — cloud shape bobbing up/down
 *   Rain     — diagonal streaks scrolling down
 *   Snow     — dots drifting down and sideways
 *   Thunder  — cloud + lightning bolt flashing
 *   Fog      — horizontal lines scrolling right
 *
 * LIBRARIES:
 *   Adafruit SSD1306, Adafruit GFX, ArduinoJson, NTPClient
 *
 * PARTITION SCHEME: Huge APP (3MB No OTA/1MB SPIFFS)
 *
 * WIRING:
 *   OLED SDA → GPIO 21 | SCL → GPIO 22 | VCC → 3.3V | GND → GND
 *   Thermistor: one leg → 3.3V, other → GPIO 34, 10K to GND
 */

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <NTPClient.h>
#include <WiFiUDP.h>
#include <BluetoothSerial.h>
#include <math.h>

// ===================================================
//   CONFIGURATION
// ===================================================

// WiFi
const char* ssid = "your_network_name";
const char* password = "your_network_password";

// Location
#define LATITUDE  your_latitude
#define LONGITUDE your_longitude


// ===================================================
//   HARDWARE
// ===================================================
#define SCREEN_WIDTH       128
#define SCREEN_HEIGHT       64
#define OLED_RESET          -1
#define THERMISTOR_PIN      34
#define THERMISTOR_NOMINAL  10000
#define THERMISTOR_BCOEFF   3950
#define SERIES_RESISTOR     10000
#define TEMP_OFFSET         -2.7
#define SCREEN_COUNT         4
#define SCREEN_DELAY     10000UL

// ===================================================
//   16x16 THERMOMETER BITMAP (indoor screen only)
// ===================================================
static const unsigned char PROGMEM icon_thermometer[] = {
  0x18,0x00, 0x24,0x00, 0x24,0x00, 0x24,0x00,
  0x24,0x00, 0x24,0x00, 0x34,0x00, 0x34,0x00,
  0x34,0x00, 0x34,0x00, 0x7E,0x00, 0xFF,0x00,
  0xFF,0x00, 0xFF,0x00, 0x7E,0x00, 0x00,0x00,
};

// ===================================================
//   OBJECTS
// ===================================================
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);
WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP, "pool.ntp.org", 0, 60000);
BluetoothSerial SerialBT;

// ===================================================
//   WEATHER DATA
// ===================================================
struct WeatherData {
  float currentTemp;
  float currentHumidity;
  int   currentWeatherCode;
  float tomorrowHigh;
  float tomorrowLow;
  int   tomorrowWeatherCode;
  float tomorrowRainChance;
  int   tomorrowDayOfWeek;
  int   hourlyHour[6];
  float hourlyRain[6];
  int   hourlyCount;
  bool  valid = false;
};

WeatherData weather;
float indoorTemp = 0;
int   animFrame  = 0;   // 0-11, advances every ANIM_FRAME_INTERVAL ms

// ===================================================
//   TIMING
// ===================================================
unsigned long lastScreenChange  = 0;
unsigned long lastWeatherUpdate = 0;
unsigned long lastSensorUpdate  = 0;
unsigned long lastNTPSync       = 0;
unsigned long lastDSTCheck      = 0;
unsigned long lastAnimFrame     = 0;
long currentUTCOffset           = 0;
int currentScreen               = 0;

#define WEATHER_UPDATE_INTERVAL   900000UL
#define SENSOR_UPDATE_INTERVAL      5000UL
#define NTP_SYNC_INTERVAL        3600000UL
#define DST_CHECK_INTERVAL         60000UL
#define ANIM_FRAME_INTERVAL         150UL   // ~6fps animation

// ===================================================
//   LOGGING
// ===================================================
void log(String msg) {
  Serial.println(msg);
  SerialBT.println(msg);
}

// ===================================================
//   DST — Ireland / EU
// ===================================================
bool isDaylightSaving(time_t utcTime) {
  struct tm* t = gmtime(&utcTime);
  int month = t->tm_mon + 1, day = t->tm_mday, wday = t->tm_wday, hour = t->tm_hour;
  if (month < 3 || month > 10) return false;
  if (month > 3 && month < 10) return true;
  int lastSunday = 31 - (wday + (31 - day)) % 7;
  if (month == 3) { if (day < lastSunday) return false; if (day > lastSunday) return true; return (hour >= 1); }
  if (day < lastSunday) return true; if (day > lastSunday) return false; return (hour < 1);
}

void updateDSTOffset() {
  time_t utcEstimate = (time_t)(timeClient.getEpochTime() - currentUTCOffset);
  bool dst = isDaylightSaving(utcEstimate);
  currentUTCOffset = dst ? 3600 : 0;
  timeClient.setTimeOffset(currentUTCOffset);
  log("DST: " + String(dst ? "IST (UTC+1)" : "GMT (UTC+0)"));
}

// ===================================================
//   WEATHER CODE HELPERS
// ===================================================
String weatherDesc(int code) {
  if (code == 0)  return "Clear";
  if (code <= 2)  return "Pt Cloudy";
  if (code == 3)  return "Overcast";
  if (code <= 49) return "Foggy";
  if (code <= 55) return "Drizzle";
  if (code <= 65) return "Rain";
  if (code <= 77) return "Snow";
  if (code <= 82) return "Showers";
  if (code <= 86) return "Snow Shwrs";
  if (code <= 99) return "Thunder";
  return "Unknown";
}

// Weather type categories for animation selection
#define WX_CLEAR   0
#define WX_CLOUD   1
#define WX_FOG     2
#define WX_RAIN    3
#define WX_SNOW    4
#define WX_THUNDER 5

int weatherType(int code) {
  if (code == 0)  return WX_CLEAR;
  if (code <= 3)  return WX_CLOUD;
  if (code <= 49) return WX_FOG;
  if (code <= 65) return WX_RAIN;
  if (code <= 77) return WX_SNOW;
  if (code <= 82) return WX_RAIN;
  if (code <= 86) return WX_SNOW;
  if (code <= 99) return WX_THUNDER;
  return WX_CLOUD;
}

// ===================================================
//   DAY NAME
// ===================================================
String dayName(int dow) {
  const char* days[] = {"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};
  return String(days[dow % 7]);
}

// ===================================================
//   DRAW HEADER
// ===================================================
void drawHeader(String title, bool leftAlign = false) {
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  if (leftAlign) {
    display.setCursor(2, 3);
  } else {
    int16_t x1, y1; uint16_t w, h;
    display.getTextBounds(title, 0, 0, &x1, &y1, &w, &h);
    display.setCursor((SCREEN_WIDTH - w) / 2, 3);
  }
  display.print(title);
  display.drawLine(0, 15, SCREEN_WIDTH - 1, 15, SSD1306_WHITE);
}

// ===================================================
//   ANIMATED WEATHER GRAPHICS
//
//   Each draws into a bounding box:
//     cx, cy = centre point
//     sz     = size (radius/half-size), typically 14 for outside, 12 for tomorrow
//     frame  = current animation frame (0-11)
//
//   All use only display.drawPixel / drawLine / drawCircle etc.
// ===================================================

// --- Helper: draw a filled cloud shape centred at cx,cy with given radius ---
void drawCloud(int cx, int cy, int r) {
  // Three overlapping circles make a convincing cloud
  display.fillCircle(cx,     cy,     r,     SSD1306_WHITE);
  display.fillCircle(cx - r, cy + 2, r - 2, SSD1306_WHITE);
  display.fillCircle(cx + r, cy + 2, r - 2, SSD1306_WHITE);
  // Flat bottom
  display.fillRect(cx - r * 2 + 1, cy + 2, r * 4 - 1, r, SSD1306_WHITE);
}

// --- SUN: circle + 8 rotating rays ---
void drawAnimSun(int cx, int cy, int sz, int frame) {
  int innerR = sz / 2;
  int outerR = sz;
  display.drawCircle(cx, cy, innerR, SSD1306_WHITE);
  display.fillCircle(cx, cy, innerR - 1, SSD1306_WHITE);
  // 8 rays, rotated by frame * ~3.75 degrees per frame (one full rotation = ~96 frames but looks good at 12)
  float angleOffset = frame * (2.0 * M_PI / 12.0);  // rotates one full turn per 12 frames... faster but smooth
  for (int i = 0; i < 8; i++) {
    float angle = angleOffset + i * (2.0 * M_PI / 8.0);
    int x1 = cx + (int)((innerR + 2) * cos(angle));
    int y1 = cy + (int)((innerR + 2) * sin(angle));
    int x2 = cx + (int)(outerR * cos(angle));
    int y2 = cy + (int)(outerR * sin(angle));
    display.drawLine(x1, y1, x2, y2, SSD1306_WHITE);
  }
}

// --- CLOUD: bobbing up and down ---
void drawAnimCloud(int cx, int cy, int sz, int frame) {
  int bob = (frame % 6 < 3) ? 0 : 1;  // bob 1px up/down every 3 frames
  drawCloud(cx, cy - bob, sz / 2);
}

// --- RAIN: diagonal streaks scrolling downward ---
// Draws within a box: left=cx-sz, right=cx+sz, top=cy-sz, bottom=cy+sz
void drawAnimRain(int cx, int cy, int sz, int frame) {
  // Small cloud at top
  int cloudR = sz / 3;
  drawCloud(cx - 2, cy - sz + cloudR + 1, cloudR);
  // Rain streaks — 5 columns, each offset by frame for scrolling
  int boxTop    = cy - sz + cloudR * 2 + 2;
  int boxBottom = cy + sz;
  int boxLeft   = cx - sz;
  int boxRight  = cx + sz;
  for (int col = 0; col < 5; col++) {
    int x = boxLeft + col * (sz * 2 / 4);
    // Each streak is 3px tall, gaps of 4px, scrolling at 1px per frame
    for (int streak = 0; streak < 3; streak++) {
      int y = boxTop + ((col * 3 + streak * 7 + frame * 2) % (boxBottom - boxTop));
      if (y + 2 < boxBottom) {
        display.drawLine(x, y, x - 1, y + 2, SSD1306_WHITE);
      }
    }
  }
}

// --- SNOW: dots drifting downward and swaying ---
void drawAnimSnow(int cx, int cy, int sz, int frame) {
  // Small cloud at top
  int cloudR = sz / 3;
  drawCloud(cx - 2, cy - sz + cloudR + 1, cloudR);
  int boxTop    = cy - sz + cloudR * 2 + 2;
  int boxBottom = cy + sz;
  int boxLeft   = cx - sz;
  // 6 snowflakes at different phases
  for (int i = 0; i < 6; i++) {
    // Each flake has a fixed column offset and drifts at slightly different speeds
    int progress = (frame * (i % 3 + 1) + i * 11) % (boxBottom - boxTop);
    int x = boxLeft + (i * 6) + (int)(2 * sin((frame + i * 3) * 0.5));
    int y = boxTop + progress;
    if (y < boxBottom) {
      // Draw a small 3-pixel cross for snowflake
      display.drawPixel(x,     y,     SSD1306_WHITE);
      display.drawPixel(x - 1, y,     SSD1306_WHITE);
      display.drawPixel(x + 1, y,     SSD1306_WHITE);
      display.drawPixel(x,     y - 1, SSD1306_WHITE);
      display.drawPixel(x,     y + 1, SSD1306_WHITE);
    }
  }
}

// --- THUNDER: cloud + flashing lightning bolt ---
void drawAnimThunder(int cx, int cy, int sz, int frame) {
  int cloudR = sz / 3 + 1;
  drawCloud(cx, cy - sz / 2, cloudR);
  // Lightning bolt flashes on every other 2-frame window
  bool boltOn = (frame % 4) < 2;
  if (boltOn) {
    int bx = cx;
    int by = cy - sz / 2 + cloudR + 1;
    // Zigzag bolt: 3 segments
    display.drawLine(bx,     by,     bx - 3, by + 5,  SSD1306_WHITE);
    display.drawLine(bx - 3, by + 5, bx + 2, by + 5,  SSD1306_WHITE);
    display.drawLine(bx + 2, by + 5, bx - 2, by + 11, SSD1306_WHITE);
  }
}

// --- FOG: horizontal lines scrolling right ---
void drawAnimFog(int cx, int cy, int sz, int frame) {
  int boxLeft  = cx - sz;
  int boxRight = cx + sz;
  int lineSpacing = 4;
  int numLines = (sz * 2) / lineSpacing;
  for (int i = 0; i < numLines; i++) {
    int y = cy - sz + i * lineSpacing;
    // Each line is slightly different width and scrolls at different rate
    int lineLen = sz + (i % 3) * 4;
    int offset  = (frame * (i % 2 + 1)) % (sz * 2);
    int x1 = boxLeft + offset;
    int x2 = x1 + lineLen;
    // Clamp to box
    if (x1 < boxLeft) x1 = boxLeft;
    if (x2 > boxRight) x2 = boxRight;
    if (x2 > x1) display.drawLine(x1, y, x2, y, SSD1306_WHITE);
    // Wrap-around second segment
    int wx2 = boxLeft + (x1 + lineLen - boxRight);
    if (wx2 > boxLeft) display.drawLine(boxLeft, y, min(wx2, x2), y, SSD1306_WHITE);
  }
}

// --- DISPATCHER: draw correct animation for weather code ---
// cx, cy = centre of drawing area. sz = half-size of area.
void drawWeatherAnim(int code, int cx, int cy, int sz, int frame) {
  switch (weatherType(code)) {
    case WX_CLEAR:   drawAnimSun    (cx, cy, sz, frame); break;
    case WX_CLOUD:   drawAnimCloud  (cx, cy, sz, frame); break;
    case WX_FOG:     drawAnimFog    (cx, cy, sz, frame); break;
    case WX_RAIN:    drawAnimRain   (cx, cy, sz, frame); break;
    case WX_SNOW:    drawAnimSnow   (cx, cy, sz, frame); break;
    case WX_THUNDER: drawAnimThunder(cx, cy, sz, frame); break;
  }
}

// ===================================================
//   SCREEN 1: INDOOR
// ===================================================
void drawIndoorScreen() {
  display.clearDisplay();
  drawHeader("INDOOR");
  display.drawBitmap(4, 22, icon_thermometer, 16, 16, SSD1306_WHITE);
  display.setTextSize(3);
  String tempStr = String(indoorTemp, 1);
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds(tempStr, 0, 0, &x1, &y1, &w, &h);
  display.setCursor(28, 20);
  display.print(tempStr);
  display.setTextSize(2);
  display.setCursor(28 + w + 1, 20);
  display.print((char)247);
  display.print("C");
  display.display();
}

// ===================================================
//   SCREEN 2: NOW OUTSIDE
//   Animated graphic left (32px wide), text right
// ===================================================
void drawOutsideScreen() {
  display.clearDisplay();
  drawHeader("NOW OUTSIDE");
  if (!weather.valid) {
    display.setTextSize(1); display.setCursor(15, 30); display.print("Fetching...");
    display.display(); return;
  }

  // Animated graphic — centred in left 32px of blue zone
  // cx=16, cy=39 (centre of blue zone height), sz=13
  drawWeatherAnim(weather.currentWeatherCode, 16, 39, 13, animFrame);

  // Condition text — top right
  display.setTextSize(1);
  String desc = weatherDesc(weather.currentWeatherCode);
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds(desc, 0, 0, &x1, &y1, &w, &h);
  display.setCursor(SCREEN_WIDTH - w - 2, 18);
  display.print(desc);

  // Large temp — right side
  display.setTextSize(2);
  String tempStr = String(weather.currentTemp, 1) + (char)247 + "C";
  display.getTextBounds(tempStr, 0, 0, &x1, &y1, &w, &h);
  display.setCursor(SCREEN_WIDTH - w - 2, 34);
  display.print(tempStr);

  display.display();
}

// ===================================================
//   SCREEN 3: TODAY RAIN
// ===================================================
void drawTodayScreen() {
  display.clearDisplay();
  // Centre aligned header to avoid cloud overlap
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  drawHeader("TODAY - RAIN");

  if (!weather.valid || weather.hourlyCount == 0) {
    display.setTextSize(1); display.setCursor(10, 30);
    display.print(weather.valid ? "No hours left" : "Fetching...");
    display.display(); return;
  }

  // Mini animated rain cloud
  display.fillRoundRect(96, 17, 28, 9, 3, SSD1306_WHITE);
  for (int col = 0; col < 3; col++) {
    int dropX = 100 + col * 8;
    for (int drop = 0; drop < 3; drop++) {
      int dropY = 28 + ((drop * 6 + animFrame * 3) % 18);
      display.drawPixel(dropX, dropY, SSD1306_WHITE);
      display.drawPixel(dropX, dropY + 1, SSD1306_WHITE);
    }
  }

  // Up to 4 hourly rows
  int rowsToShow = min(weather.hourlyCount, 4);
  for (int i = 0; i < rowsToShow; i++) {
    int y = 18 + i * 11;
    char hourStr[8];
    sprintf(hourStr, "%02d:00", weather.hourlyHour[i]);
    display.setTextSize(1);
    display.setCursor(0, y);
    display.print(hourStr);
    int barWidth = (int)(weather.hourlyRain[i] / 100.0 * 40);
    display.drawRect(34, y + 1, 40, 7, SSD1306_WHITE);
    if (barWidth > 0) display.fillRect(34, y + 1, barWidth, 7, SSD1306_WHITE);
    display.setCursor(77, y);
    display.print(String((int)weather.hourlyRain[i]) + "%");
  }
  display.display();
}

// ===================================================
//   SCREEN 4: TOMORROW
//   Animated graphic left (32px), text right
// ===================================================
void drawTomorrowScreen() {
  display.clearDisplay();
  String tomorrowName = dayName(weather.tomorrowDayOfWeek);
  tomorrowName.toUpperCase();
  drawHeader(tomorrowName);

  if (!weather.valid) {
    display.setTextSize(1); display.setCursor(15, 30); display.print("Fetching...");
    display.display(); return;
  }

  // Animated graphic — left 32px, slightly smaller sz=11 to leave text room
  drawWeatherAnim(weather.tomorrowWeatherCode, 16, 39, 11, animFrame);

  // Condition
  display.setTextSize(1);
  String desc = weatherDesc(weather.tomorrowWeatherCode);
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds(desc, 0, 0, &x1, &y1, &w, &h);
  display.setCursor(SCREEN_WIDTH - w - 2, 18);
  display.print(desc);

  // Hi
  display.setTextSize(1); display.setCursor(38, 28); display.print("Hi:");
  display.setTextSize(2); display.setCursor(56, 25);
  display.print(String(weather.tomorrowHigh, 0) + (char)247);

  // Lo
  display.setTextSize(1); display.setCursor(38, 42); display.print("Lo:");
  display.setTextSize(2); display.setCursor(56, 39);
  display.print(String(weather.tomorrowLow, 0) + (char)247);

  // Rain
  display.setTextSize(1);
  String rainStr = "Rain: " + String((int)weather.tomorrowRainChance) + "%";
  display.getTextBounds(rainStr, 0, 0, &x1, &y1, &w, &h);
  display.setCursor(SCREEN_WIDTH - w - 2, 55);
  display.print(rainStr);

  display.display();
}

// ===================================================
//   DRAW CURRENT SCREEN
// ===================================================
void drawCurrentScreen() {
  switch (currentScreen) {
    case 0: drawIndoorScreen();   break;
    case 1: drawOutsideScreen();  break;
    case 2: drawTodayScreen();    break;
    case 3: drawTomorrowScreen(); break;
  }
}

// ===================================================
//   SLIDE LEFT TRANSITION
//   Renders next screen into GFXcanvas1, then sweeps
//   it in from the right while pushing current off left
// ===================================================
void slideTransition(int nextScreen) {
  // Render incoming screen into canvas
  GFXcanvas1 canvasNew(SCREEN_WIDTH, SCREEN_HEIGHT);
  canvasNew.fillScreen(SSD1306_BLACK);
  canvasNew.setTextColor(SSD1306_WHITE);

  // Save current screen index, render next into canvas
  int savedScreen = currentScreen;
  currentScreen = nextScreen;

  // We re-implement each screen draw into the canvas
  // to avoid depending on display.* calls for offscreen rendering
  auto headerToCanvas = [&](String title, bool leftAlign = false) {
    canvasNew.setTextSize(1);
    if (leftAlign) {
      canvasNew.setCursor(2, 3);
    } else {
      int16_t x1,y1; uint16_t w,h;
      canvasNew.getTextBounds(title, 0, 0, &x1, &y1, &w, &h);
      canvasNew.setCursor((SCREEN_WIDTH-w)/2, 3);
    }
    canvasNew.print(title);
    canvasNew.drawLine(0, 15, SCREEN_WIDTH-1, 15, SSD1306_WHITE);
  };

  switch (nextScreen) {
    case 0: {
      headerToCanvas("INDOOR");
      canvasNew.drawBitmap(4, 22, icon_thermometer, 16, 16, SSD1306_WHITE);
      canvasNew.setTextSize(3);
      String tempStr = String(indoorTemp, 1);
      int16_t x1,y1; uint16_t w,h;
      canvasNew.getTextBounds(tempStr, 0, 0, &x1, &y1, &w, &h);
      canvasNew.setCursor(28, 20); canvasNew.print(tempStr);
      canvasNew.setTextSize(2);
      canvasNew.setCursor(28+w+1, 20); canvasNew.print((char)247); canvasNew.print("C");
      break;
    }
    case 1: {
      headerToCanvas("NOW OUTSIDE");
      if (weather.valid) {
        canvasNew.setTextSize(1);
        String desc = weatherDesc(weather.currentWeatherCode);
        int16_t x1,y1; uint16_t w,h;
        canvasNew.getTextBounds(desc, 0, 0, &x1, &y1, &w, &h);
        canvasNew.setCursor(SCREEN_WIDTH-w-2, 18); canvasNew.print(desc);
        canvasNew.setTextSize(2);
        String tempStr = String(weather.currentTemp, 1)+(char)247+"C";
        canvasNew.getTextBounds(tempStr, 0, 0, &x1, &y1, &w, &h);
        canvasNew.setCursor(SCREEN_WIDTH-w-2, 34); canvasNew.print(tempStr);
        // Note: animated graphic not in slide preview — drawn live after transition
      }
      break;
    }
    case 2: {
      canvasNew.setTextSize(1);
      canvasNew.setCursor(2, 3); canvasNew.print("TODAY - RAIN");
      canvasNew.drawLine(0, 15, SCREEN_WIDTH-1, 15, SSD1306_WHITE);
      canvasNew.fillRoundRect(96, 2, 28, 9, 3, SSD1306_WHITE);
      if (weather.valid) {
        int rowsToShow = min(weather.hourlyCount, 4);
        for (int i = 0; i < rowsToShow; i++) {
          int y = 18 + i*11;
          char hourStr[8]; sprintf(hourStr, "%02d:00", weather.hourlyHour[i]);
          canvasNew.setTextSize(1); canvasNew.setCursor(0, y); canvasNew.print(hourStr);
          int barWidth = (int)(weather.hourlyRain[i]/100.0*40);
          canvasNew.drawRect(34, y+1, 40, 7, SSD1306_WHITE);
          if (barWidth > 0) canvasNew.fillRect(34, y+1, barWidth, 7, SSD1306_WHITE);
          canvasNew.setCursor(77, y); canvasNew.print(String((int)weather.hourlyRain[i])+"%");
        }
      }
      break;
    }
    case 3: {
      String tomorrowName = dayName(weather.tomorrowDayOfWeek);
      tomorrowName.toUpperCase();
      headerToCanvas(tomorrowName);
      if (weather.valid) {
        canvasNew.setTextSize(1);
        String desc = weatherDesc(weather.tomorrowWeatherCode);
        int16_t x1,y1; uint16_t w,h;
        canvasNew.getTextBounds(desc, 0, 0, &x1, &y1, &w, &h);
        canvasNew.setCursor(SCREEN_WIDTH-w-2, 18); canvasNew.print(desc);
        canvasNew.setTextSize(1); canvasNew.setCursor(38, 28); canvasNew.print("Hi:");
        canvasNew.setTextSize(2); canvasNew.setCursor(56, 25);
        canvasNew.print(String(weather.tomorrowHigh, 0)+(char)247);
        canvasNew.setTextSize(1); canvasNew.setCursor(38, 42); canvasNew.print("Lo:");
        canvasNew.setTextSize(2); canvasNew.setCursor(56, 39);
        canvasNew.print(String(weather.tomorrowLow, 0)+(char)247);
        canvasNew.setTextSize(1);
        String rainStr = "Rain: "+String((int)weather.tomorrowRainChance)+"%";
        canvasNew.getTextBounds(rainStr, 0, 0, &x1, &y1, &w, &h);
        canvasNew.setCursor(SCREEN_WIDTH-w-2, 55); canvasNew.print(rainStr);
      }
      break;
    }
  }

  // Slide in 16 steps of 8px each
  const int STEPS   = 16;
  const int STEP_PX = SCREEN_WIDTH / STEPS;

  for (int step = 1; step <= STEPS; step++) {
    int offset = step * STEP_PX;
    display.clearDisplay();
    for (int x = 0; x < SCREEN_WIDTH; x++) {
      int srcX = x - (SCREEN_WIDTH - offset);
      if (srcX >= 0 && srcX < SCREEN_WIDTH) {
        for (int y = 0; y < SCREEN_HEIGHT; y++) {
          if (canvasNew.getPixel(srcX, y)) {
            display.drawPixel(x, y, SSD1306_WHITE);
          }
        }
      }
    }
    display.display();
    delay(18);
  }
}

// ===================================================
//   READ THERMISTOR
// ===================================================
void readIndoorSensor() {
  float average = 0;
  for (int i = 0; i < 5; i++) { average += analogRead(THERMISTOR_PIN); delay(10); }
  average /= 5;
  float voltage   = average * (3.3 / 4095.0);
  float resistance = (SERIES_RESISTOR * voltage) / (3.3 - voltage);
  float s = log(resistance / THERMISTOR_NOMINAL);
  s /= THERMISTOR_BCOEFF;
  s += 1.0 / (25.0 + 273.15);
  s = 1.0 / s - 273.15;
  indoorTemp = s + TEMP_OFFSET;
  log("Thermistor — " + String(indoorTemp, 1) + "C");
}

// ===================================================
//   FETCH WEATHER
// ===================================================
void fetchWeather() {
  if (WiFi.status() != WL_CONNECTED) { log("WiFi not connected"); return; }
  log("Fetching weather...");
  time_t now = (time_t)timeClient.getEpochTime();
  struct tm* tInfo = localtime(&now);
  int currentHour = tInfo->tm_hour;
  int tomorrowDOW = (tInfo->tm_wday + 1) % 7;

  HTTPClient http;
  String url = "http://api.open-meteo.com/v1/forecast?";
  url += "latitude=" + String(LATITUDE, 4) + "&longitude=" + String(LONGITUDE, 4);
  url += "&current=temperature_2m,relative_humidity_2m,weather_code";
  url += "&hourly=precipitation_probability";
  url += "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max";
  url += "&forecast_days=2&timezone=Europe%2FDublin";
  http.begin(url);
  http.setTimeout(10000);
  int httpCode = http.GET();
  if (httpCode != 200) { log("HTTP " + String(httpCode)); http.end(); return; }
  String payload = http.getString();
  http.end();

  DynamicJsonDocument doc(8192);
  if (deserializeJson(doc, payload)) { log("JSON error"); return; }

  weather.currentTemp        = doc["current"]["temperature_2m"];
  weather.currentHumidity    = doc["current"]["relative_humidity_2m"];
  weather.currentWeatherCode = doc["current"]["weather_code"];
  weather.tomorrowHigh        = doc["daily"]["temperature_2m_max"][1];
  weather.tomorrowLow         = doc["daily"]["temperature_2m_min"][1];
  weather.tomorrowWeatherCode = doc["daily"]["weather_code"][1];
  weather.tomorrowRainChance  = doc["daily"]["precipitation_probability_max"][1];
  weather.tomorrowDayOfWeek   = tomorrowDOW;

  weather.hourlyCount = 0;
  for (int h = currentHour + 1; h < 24 && weather.hourlyCount < 6; h++) {
    weather.hourlyHour[weather.hourlyCount] = h;
    weather.hourlyRain[weather.hourlyCount] = doc["hourly"]["precipitation_probability"][h];
    weather.hourlyCount++;
  }
  weather.valid = true;
  log("Weather OK — " + String(weather.currentTemp) + "C, " + weatherDesc(weather.currentWeatherCode));
}

// ===================================================
//   LOADING SCREEN
// ===================================================
void showLoadingScreen(String line1, String line2 = "") {
  display.clearDisplay();
  display.setTextSize(1); display.setTextColor(SSD1306_WHITE);
  int16_t x1,y1; uint16_t w,h;
  String title = "WEATHER STATION";
  display.getTextBounds(title, 0, 0, &x1, &y1, &w, &h);
  display.setCursor((SCREEN_WIDTH-w)/2, 3); display.print(title);
  display.drawLine(0, 15, SCREEN_WIDTH-1, 15, SSD1306_WHITE);
  display.setCursor(0, 22); display.print(line1);
  if (line2.length() > 0) { display.setCursor(0, 36); display.print(line2); }
  display.display();
}

// ===================================================
//   SETUP
// ===================================================
void setup() {
  Serial.begin(115200);
  SerialBT.begin("WeatherStation");
  log("\n--- ESP32 Weather Station v5 ---");

  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3D)) {
      log("OLED not found!"); while (true) delay(1000);
    }
  }
  log("OLED ready");
  display.clearDisplay(); display.display();

  showLoadingScreen("Connecting to WiFi...");
  WiFi.begin(ssid, password);
  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) { delay(500); Serial.print("."); attempts++; }

  if (WiFi.status() != WL_CONNECTED) {
    log("WiFi failed"); showLoadingScreen("WiFi failed.", "Local only."); delay(2000);
  } else {
    log("WiFi: " + WiFi.localIP().toString());
    delay(3000);
    showLoadingScreen("WiFi connected!", "Syncing time...");
    timeClient.begin(); timeClient.update(); updateDSTOffset(); timeClient.update();
    log("Time: " + timeClient.getFormattedTime());
    showLoadingScreen("Getting weather...");
    fetchWeather();
  }

  readIndoorSensor();
  lastScreenChange = lastWeatherUpdate = lastSensorUpdate =
  lastNTPSync = lastDSTCheck = lastAnimFrame = millis();
  drawCurrentScreen();
  log("Ready!");
}

// ===================================================
//   LOOP
// ===================================================
void loop() {
  unsigned long now = millis();

  if (now - lastSensorUpdate >= SENSOR_UPDATE_INTERVAL) {
    readIndoorSensor(); lastSensorUpdate = now;
  }
  if (now - lastWeatherUpdate >= WEATHER_UPDATE_INTERVAL) {
    fetchWeather(); lastWeatherUpdate = now;
  }
  if (now - lastNTPSync >= NTP_SYNC_INTERVAL) {
    timeClient.update(); lastNTPSync = now;
  }
  if (now - lastDSTCheck >= DST_CHECK_INTERVAL) {
    updateDSTOffset(); lastDSTCheck = now;
  }

  // Animation tick — redraw animated screens
  if (now - lastAnimFrame >= ANIM_FRAME_INTERVAL) {
    animFrame = (animFrame + 1) % 12;
    lastAnimFrame = now;
    // Redraw if on an animated screen
    if (currentScreen == 1 || currentScreen == 2 || currentScreen == 3) {
      drawCurrentScreen();
    }
  }

  // Screen transition
  if (now - lastScreenChange >= SCREEN_DELAY) {
    int nextScreen = (currentScreen + 1) % SCREEN_COUNT;
    slideTransition(nextScreen);
    lastScreenChange = now;
    drawCurrentScreen();
  }

  delay(50);   // Short delay — animation timing controlled by lastAnimFrame
}
