/* =========================================================
   UNO R4 WiFi — RC522 + 16x2 I2C LCD + Scan Button
   - Default screen: YYYY-MM-DD / HH:MM:SS (America/New_York, DST auto)
   - Press button -> "Scan Card..." (10s timeout)
   - Scan toggles IN/OUT; shows short confirmation (<=16 chars/line)
   - Auto-clockout after 10 hours (logs as AUTO to Serial)
   - CSV to Serial: iso8601_local,UID,Action,Seconds,AutoFlag,Name
   - Name mapping table at bottom (UID → Name)

   Wiring (UNO R4 WiFi):
   RC522: SDA->D10, RST->D9, SCK/MOSI/MISO via ICSP header, 3.3V, GND
   LCD: SDA->SDA, SCL->SCL, VCC->5V, GND->GND
   Button: D7->leg1, GND->leg2 (INPUT_PULLUP)

   NOTE: Uses NTP via ArduinoHTTP/Net functions provided by core for UNO R4 WiFi.
   ========================================================= */

#include <SPI.h>
#include <MFRC522.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <WiFiS3.h>      // UNO R4 WiFi
#include <WiFiUdp.h>     // for NTP

// ---------- CONFIG ----------
#define SS_PIN   10     // RC522 SDA/SS
#define RST_PIN   9     // RC522 RST
#define BTN_PIN   7     // Scan button (to GND), INPUT_PULLUP
const uint8_t LCD_ADDR = 0x27; // change to 0x3F if needed
const uint8_t LCD_COLS = 16;
const uint8_t LCD_ROWS = 2;

// WiFi (edit these)
const char* WIFI_SSID = "YOUR_WIFI";
const char* WIFI_PASS = "YOUR_PASSWORD";

// Timezone: America/New_York (US DST rules)
const long  TZ_STD_OFFSET = -5 * 3600; // seconds offset from UTC in Standard Time
const long  TZ_DST_OFFSET = -4 * 3600; // seconds offset from UTC in DST

// ---------- GLOBALS ----------
MFRC522 mfrc522(SS_PIN, RST_PIN);
LiquidCrystal_I2C lcd(LCD_ADDR, LCD_COLS, LCD_ROWS);

enum Mode { MODE_CLOCK, MODE_SCAN_WAIT, MODE_MESSAGE };
Mode uiMode = MODE_CLOCK;
unsigned long modeSince = 0;
unsigned long lastClockRefresh = 0;

WiFiUDP ntpUDP;
const char* NTP_SERVER = "pool.ntp.org";
const int   NTP_PORT   = 123;
unsigned long lastNtpSyncMs = 0;
time_t unixUTC = 0; // maintained by NTP sync + millis drift

struct InUser { String uid; unsigned long inMillis; };
const uint8_t MAX_IN = 24;
InUser inUsers[MAX_IN];

struct NameMap { const char* uid; const char* name; };
NameMap NAMES[] = {
  // --- EDIT: add your UID->Name mappings (uppercase, colon-separated) ---
  // {"AA:BB:CC:DD", "Alice"},
  // {"11:22:33:44", "Bob"},
};

// ---------- UTIL ----------
String uidToString(MFRC522::Uid *uid) {
  String s;
  for (byte i=0; i<uid->size; i++) {
    if (uid->uidByte[i] < 0x10) s += "0";
    s += String(uid->uidByte[i], HEX);
    if (i < uid->size - 1) s += ":";
  }
  s.toUpperCase();
  return s;
}
const char* nameForUID(const String& uid) {
  for (auto &nm : NAMES) if (nm.uid && uid == nm.uid) return nm.name;
  return "";
}
int findInUser(const String& uid) { for (int i=0;i<MAX_IN;i++) if (inUsers[i].uid==uid) return i; return -1; }
int addInUser(const String& uid){ int i=findInUser(uid); if(i>=0)return i; for(int k=0;k<MAX_IN;k++) if(inUsers[k].uid==""){ inUsers[k].uid=uid; inUsers[k].inMillis=millis(); return k;} return -1;}
void removeInUser(const String& uid){ int i=findInUser(uid); if(i>=0){ inUsers[i].uid=""; inUsers[i].inMillis=0; } }

void lcdCenter(uint8_t row, const String& msg){
  String m = msg; if (m.length()>LCD_COLS) m.remove(LCD_COLS);
  int start = max(0, (LCD_COLS - (int)m.length())/2);
  lcd.setCursor(start, row); lcd.print(m);
}
void toMode(Mode m){ uiMode=m; modeSince=millis(); }

bool isDST_US(time_t t) {
  // Compute US DST: 2nd Sunday in March 02:00 -> 1st Sunday in November 02:00
  tm tm_utc; gmtime_r(&t, &tm_utc);
  // approximate local assumption using STD offset (we only need date to determine Sundays)
  time_t local = t + TZ_STD_OFFSET; // treat as standard time for rule calc
  tm tm_local; gmtime_r(&local, &tm_local);
  int y = tm_local.tm_year + 1900;
  // find second Sunday in March
  tm marchFirst = {0,0,0,1,2,y-1900}; // Mar 1, 00:00
  time_t m1 = timegm(&marchFirst);
  int dow_m1 = ( (m1/86400) + 4 ) % 7; // 1970-01-01 was Thursday(4)
  int firstSundayOffset = (7 - dow_m1) % 7;
  int secondSundayDay = 1 + firstSundayOffset + 7; // day in March
  tm dstStart = {0,0,2, secondSundayDay, 2, y-1900}; // 2:00
  time_t start = timegm(&dstStart) - TZ_STD_OFFSET; // back to UTC

  // first Sunday in November
  tm novFirst = {0,0,0,1,10,y-1900}; // Nov 1
  time_t n1 = timegm(&novFirst);
  int dow_n1 = ( (n1/86400) + 4 ) % 7;
  int firstSunNovDay = 1 + (7 - dow_n1) % 7;
  tm dstEnd = {0,0,2, firstSunNovDay, 10, y-1900}; // 2:00
  time_t end = timegm(&dstEnd) - TZ_DST_OFFSET; // back to UTC (end moment is in DST)

  return (t >= start && t < end);
}
time_t localNow() {
  time_t t = unixUTC + (long)((millis() - lastNtpSyncMs)/1000);
  return t + (isDST_US(t) ? TZ_DST_OFFSET : TZ_STD_OFFSET);
}
void showClock() {
  time_t t = localNow();
  tm tmL; gmtime_r(&t, &tmL);
  char d[17], hh[17];
  snprintf(d, sizeof(d), "%04d-%02d-%02d", tmL.tm_year+1900, tmL.tm_mon+1, tmL.tm_mday);
  snprintf(hh, sizeof(hh), "%02d:%02d:%02d", tmL.tm_hour, tmL.tm_min, tmL.tm_sec);
  lcd.clear(); lcdCenter(0, d); lcdCenter(1, hh);
}
void showMsg(const String& l1, const String& l2, unsigned long holdMs=3000){
  lcd.clear(); lcdCenter(0,l1); lcdCenter(1,l2);
  toMode(MODE_MESSAGE); modeSince = millis() - (3000 - holdMs);
}

void syncNTP() {
  // Simple NTP (SNTP) query
  const int NTP_PACKET_SIZE = 48;
  byte packetBuffer[NTP_PACKET_SIZE]{0};
  packetBuffer[0] = 0b11100011;
  ntpUDP.begin(0);
  ntpUDP.beginPacket(NTP_SERVER, NTP_PORT);
  ntpUDP.write(packetBuffer, NTP_PACKET_SIZE);
  ntpUDP.endPacket();
  delay(800);
  if (ntpUDP.parsePacket()) {
    ntpUDP.read(packetBuffer, NTP_PACKET_SIZE);
    unsigned long highWord = word(packetBuffer[40], packetBuffer[41]);
    unsigned long lowWord  = word(packetBuffer[42], packetBuffer[43]);
    unsigned long secsSince1900 = (highWord << 16) | lowWord;
    unixUTC = secsSince1900 - 2208988800UL; // seconds between 1900 and 1970
    lastNtpSyncMs = millis();
  }
}

void logEvent(const String& uid, const char* action, unsigned long durSec, bool autoFlag){
  time_t t = localNow();
  tm tmL; gmtime_r(&t, &tmL);
  char iso[25];
  snprintf(iso, sizeof(iso), "%04d-%02d-%02dT%02d:%02d:%02d",
           tmL.tm_year+1900, tmL.tm_mon+1, tmL.tm_mday, tmL.tm_hour, tmL.tm_min, tmL.tm_sec);
  const char* nm = nameForUID(uid);
  Serial.print(iso); Serial.print(",");
  Serial.print(uid); Serial.print(",");
  Serial.print(action); Serial.print(",");
  Serial.print(durSec); Serial.print(",");
  Serial.print(autoFlag ? "AUTO" : ""); Serial.print(",");
  Serial.println(nm);
}

void setup(){
  pinMode(BTN_PIN, INPUT_PULLUP);
  Serial.begin(115200);
  lcd.init(); lcd.backlight(); lcdCenter(0,"WiFi connect...");

  // WiFi
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  unsigned long t0=millis();
  while (WiFi.status()!=WL_CONNECTED && millis()-t0<15000) { delay(200); }

  // NTP
  syncNTP();
  lcdCenter(1, WiFi.status()==WL_CONNECTED ? "Time synced" : "Time pending");
  delay(800);

  // RC522
  SPI.begin();
  mfrc522.PCD_Init();

  showClock();
  uiMode = MODE_CLOCK;
}

void handleAutoClockout(){
  for(int i=0;i<MAX_IN;i++){
    if(inUsers[i].uid!=""){
      unsigned long el = (millis() - inUsers[i].inMillis)/1000UL;
      if(el >= 10UL*3600UL){ // 10 hours
        String uid = inUsers[i].uid;
        removeInUser(uid);
        logEvent(uid, "OUT", el, true);
        showMsg("Auto OUT:", uid.substring(max(0,(int)uid.length()-8)));
      }
    }
  }
}

void loop(){
  // periodic time sync (every 15 min)
  static unsigned long lastSync = 0;
  if (millis()-lastSync > 15UL*60UL*1000UL) { lastSync=millis(); if (WiFi.status()==WL_CONNECTED) syncNTP(); }

  // default clock refresh
  if (uiMode==MODE_CLOCK && millis()-lastClockRefresh>1000){ lastClockRefresh=millis(); showClock(); }

  // button edge
  static bool prev = true;
  bool pressed = (digitalRead(BTN_PIN)==LOW);
  if (pressed && !prev){
    lcd.clear(); lcdCenter(0,"Scan Card..."); lcdCenter(1,"(10s timeout)");
    toMode(MODE_SCAN_WAIT);
  }
  prev = pressed;

  // scan timeout
  if (uiMode==MODE_SCAN_WAIT && millis()-modeSince > 10000){ showClock(); toMode(MODE_CLOCK); }

  // card scan
  if (uiMode==MODE_SCAN_WAIT){
    if (mfrc522.PICC_IsNewCardPresent() && mfrc522.PICC_ReadCardSerial()){
      String uid = uidToString(&mfrc522.uid);
      int idx = findInUser(uid);
      if (idx<0){
        addInUser(uid);
        logEvent(uid, "IN", 0, false);
        const char* nm = nameForUID(uid);
        showMsg("Clocked IN:", strlen(nm)? String(nm): uid.substring(max(0,(int)uid.length()-8)));
      } else {
        unsigned long dur = (millis() - inUsers[idx].inMillis)/1000UL;
        removeInUser(uid);
        logEvent(uid, "OUT", dur, false);
        const char* nm = nameForUID(uid);
        showMsg("Clocked OUT:", strlen(nm)? String(nm): uid.substring(max(0,(int)uid.length()-8)));
      }
      mfrc522.PICC_HaltA(); mfrc522.PCD_StopCrypto1();
    }
  }

  // message hold
  if (uiMode==MODE_MESSAGE && millis()-modeSince > 3000){ showClock(); toMode(MODE_CLOCK); }

  // auto clockout sweep
  handleAutoClockout();
}

