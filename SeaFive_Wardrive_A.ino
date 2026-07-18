// SeaFive_Wardrive_A.ino - Runs on MCU A   [WiGLE edition]
//
// Scan 2.4GHz Wi-Fi and stamp each network with GPS at the moment it is seen
// Receive GPS + finished records from MCU B over the intercom
// Send stats to MCU B
// Store WiGLE-format CSV to SD Card
// Echo lines stored to SD to USB Console
//
// CHANGES FROM THE HACKERBOX EXAMPLE:
//  - Output is now WiGLE-1.4 CSV instead of free-text
//  - Every record carries its own lat/lon/time (no more "GPS header then a
//    blob of APs" - that grouping was just an artifact of the scan loop)
//  - Networks are NOT logged without a fresh GPS fix, and are NOT marked as
//    seen either, so they get logged properly the next time we pass them
//  - Seen-MAC table is a 512-entry ring buffer instead of a 200-entry array
//    that silently stopped working once full
//  - Intercom raised to 115200 (MUST match MCU B)
//
#include <Arduino.h>
#include "FS.h"
#include "SD.h"
#include "SPI.h"
#include "WiFi.h"

HardwareSerial& usb = Serial0;
HardwareSerial& intercom = Serial1;

#define INTERCOM_BAUD  115200   // must match MCU B
#define GPS_MAX_AGE_MS 5000     // a fix older than this is not trusted

// ---------------------------------------------------------------- seen table
// The example used a flat 200-entry array. Once it filled up, bssid_in_log()
// stopped adding AND kept returning false, so every already-seen network got
// re-logged on every single scan. A ring buffer forgets the OLDEST entry
// instead, which is what you want: you'll never re-log something you saw ten
// seconds ago, and re-logging something from 30 minutes ago is harmless.
#define SEENMAX 512
struct SeenTable {
  char mac[SEENMAX][18];   // "AA:BB:CC:DD:EE:FF" = 17 chars + null
  int  fill = 0;           // how many slots are in use
  int  next = 0;           // where the next new MAC goes (wraps)
  long count = 0;          // total unique ever seen (for the display)
};
SeenTable seen24;

// -------------------------------------------------- GPS cached from MCU B
// MCU B has the GPS wired to it, so A can never read it directly. B pushes a
// "$G" line every second and we hang on to the last one.
bool gpsFix = false;
char gpsLat[16]  = "0.000000";
char gpsLon[16]  = "0.000000";
char gpsAlt[12]  = "0.0";
char gpsAcc[12]  = "0.0";
char gpsTime[24] = "1970-01-01 00:00:00";
unsigned long gpsStamp = 0;

int  SDstatus = 0;                    // 1 OK, 0 FAIL
char logPath[24] = "/SeaFive_000.csv";

void setup() {
  usb.begin(115200);                  // USB Serial Console (debug)

  // setRxBufferSize() must come BEFORE begin(). The default 256-byte buffer
  // will overflow while we're stuck inside a blocking Wi-Fi scan.
  intercom.setRxBufferSize(4096);
  intercom.begin(INTERCOM_BAUD, SERIAL_8N1, 0, 1);   // Intercom to MCU B

  SPI.begin(8, 9, 10, 5);             // (sck, miso, mosi, cs)
  if (SD.begin(5)) {                  // cs
    usb.println("Card Mount Success");
    SDstatus = 1;
    newLogFile();
  } else {
    usb.println("Card Mount Failed");
  }

  WiFi.STA.begin();
}

void loop() {
  send_intercom();
  read_intercom();
  ScanWiFi24();
}

// ------------------------------------------------------------------ logging
// WiGLE wants one file per session with a version header. We find the first
// unused filename at boot rather than appending to one giant file forever.
void newLogFile() {
  for (int i = 0; i < 1000; i++) {
    sprintf(logPath, "/SeaFive_%03d.csv", i);
    if (!SD.exists(logPath)) break;
  }
  File f = SD.open(logPath, FILE_WRITE);
  if (!f) { SDstatus = 0; return; }
  f.println("WigleWifi-1.4,appRelease=SeaFive-1.0,model=SeaFive,release=1.0,"
            "device=ESP32C5,display=SSD1306,board=ESP32C5,brand=HackerBoxes");
  f.println("MAC,SSID,AuthMode,FirstSeen,Channel,Frequency,RSSI,"
            "CurrentLatitude,CurrentLongitude,AltitudeMeters,AccuracyMeters,Type");
  f.close();
  usb.printf("Logging to %s\n", logPath);
}

// Open/write/close per line is slow, but it means a yanked battery costs you
// one record instead of the whole file. On a wardrive that's the right trade.
void appendLine(const char *msg) {
  if (!SDstatus) return;
  File f = SD.open(logPath, FILE_APPEND);
  if (!f) { SDstatus = 0; return; }
  f.println(msg);
  f.close();
}

// ---------------------------------------------------------------- intercom
// The example rebuilt its line buffer index on every call, so any line that
// arrived in two chunks got mangled. 'idx' is static here so a partial line
// survives between calls.
void read_intercom() {
  static char line[256];
  static int idx = 0;
  while (intercom.available() > 0) {
    char c = intercom.read();
    if (c == '\r') continue;
    if (c == '\n') {
      line[idx] = 0;
      if (idx > 2) handleLine(line);
      idx = 0;
    } else if (idx < 254) {
      line[idx++] = c;
    }
  }
}

void handleLine(char *line) {
  if (line[0] != '$') return;
  if (line[1] == 'G') {
    parseGPS(line);                 // GPS update from B
  } else if (line[1] == 'N') {
    appendLine(line + 3);           // finished CSV row from B, skip "$N,"
    usb.printf("SD: %s\n", line + 3);
  }
}

static void copyField(char *dst, const char *src, size_t dstsize) {
  strncpy(dst, src, dstsize - 1);
  dst[dstsize - 1] = 0;
}

// format: $G,fix,lat,lon,alt,acc,YYYY-MM-DD HH:MM:SS,sats
// (the timestamp has a space in it but no comma, so strtok is safe here)
void parseGPS(char *line) {
  char *t = strtok(line, ",");                        // "$G"
  t = strtok(NULL, ","); if (!t) return; gpsFix = (t[0] == '1');
  t = strtok(NULL, ","); if (!t) return; copyField(gpsLat,  t, sizeof(gpsLat));
  t = strtok(NULL, ","); if (!t) return; copyField(gpsLon,  t, sizeof(gpsLon));
  t = strtok(NULL, ","); if (!t) return; copyField(gpsAlt,  t, sizeof(gpsAlt));
  t = strtok(NULL, ","); if (!t) return; copyField(gpsAcc,  t, sizeof(gpsAcc));
  t = strtok(NULL, ","); if (!t) return; copyField(gpsTime, t, sizeof(gpsTime));
  gpsStamp = millis();
}

bool gpsGood() {
  return gpsFix && (millis() - gpsStamp < GPS_MAX_AGE_MS);
}

void send_intercom() {
  // message format: <XNNNN>
  // X is 1 or 0 for SD Card status, NNNN is the 2.4GHz net count
  // Once per second is plenty - the example sent this every loop.
  static unsigned long last = 0;
  if (millis() - last < 1000) return;
  last = millis();
  intercom.printf("<%d%ld>", SDstatus, seen24.count);
}

// ------------------------------------------------------------------ helpers
int chanToFreq(int ch, bool is5g) {
  if (is5g) return 5000 + (ch * 5);
  if (ch == 14) return 2484;
  return 2407 + (ch * 5);
}

// WiGLE's AuthMode field uses Android's bracket syntax, not friendly names.
// "WPA2" will get you a rejected or mis-parsed upload.
const char* authString(wifi_auth_mode_t m) {
  switch (m) {
    case WIFI_AUTH_OPEN:            return "[ESS]";
    case WIFI_AUTH_WEP:             return "[WEP][ESS]";
    case WIFI_AUTH_WPA_PSK:         return "[WPA-PSK-CCMP+TKIP][ESS]";
    case WIFI_AUTH_WPA2_PSK:        return "[WPA2-PSK-CCMP][ESS]";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "[WPA-PSK-CCMP+TKIP][WPA2-PSK-CCMP][ESS]";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "[WPA2-EAP-CCMP][ESS]";
    case WIFI_AUTH_WPA3_PSK:        return "[WPA3-SAE-CCMP][ESS]";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "[WPA2-PSK-CCMP][WPA3-SAE-CCMP][ESS]";
    case WIFI_AUTH_WAPI_PSK:        return "[WAPI-PSK][ESS]";
    default:                        return "[ESS]";
  }
}

// An SSID is attacker-controlled text. A stray quote breaks the CSV field and
// a stray newline breaks our intercom protocol. Commas are fine - the field
// is quoted, and MCU A copies the row verbatim rather than re-parsing it.
void sanitize(char *dst, const char *src, int maxlen) {
  int j = 0;
  for (int i = 0; src[i] && j < maxlen; i++) {
    char c = src[i];
    if (c == '"' || c < 32 || c > 126) c = '_';
    dst[j++] = c;
  }
  dst[j] = 0;
}

// Search, and insert if absent. Returns true if we'd already seen it.
bool macSeen(SeenTable &t, const char *mac) {
  for (int i = 0; i < t.fill; i++) {          // note: < fill, not < count+1
    if (strcmp(t.mac[i], mac) == 0) return true;
  }
  strcpy(t.mac[t.next], mac);
  t.next = (t.next + 1) % SEENMAX;
  if (t.fill < SEENMAX) t.fill++;
  t.count++;
  return false;
}

// -------------------------------------------------------------------- scan
void ScanWiFi24() {
  WiFi.setBandMode(WIFI_BAND_MODE_2G_ONLY);
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n; ++i) {

    // Check GPS BEFORE the dedup check. If we marked a network as "seen"
    // while we had no fix, we'd never log it again - it would be lost for
    // the whole session.
    if (!gpsGood()) break;

    char bssid[18];
    copyField(bssid, WiFi.BSSIDstr(i).c_str(), sizeof(bssid));
    if (macSeen(seen24, bssid)) continue;

    char ssid[40];
    sanitize(ssid, WiFi.SSID(i).c_str(), 38);

    int ch = WiFi.channel(i);
    char row[256];
    sprintf(row, "\"%s\",\"%s\",\"%s\",\"%s\",%d,%d,%d,%s,%s,%s,%s,WIFI",
            bssid, ssid, authString(WiFi.encryptionType(i)), gpsTime,
            ch, chanToFreq(ch, false), WiFi.RSSI(i),
            gpsLat, gpsLon, gpsAlt, gpsAcc);

    appendLine(row);
    usb.printf("SD: %s\n", row);
  }
  WiFi.scanDelete();   // clear scan result
}
