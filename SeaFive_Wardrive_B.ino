// SeaFive_Wardrive_B.ino - Runs on MCU B   [WiGLE edition]
//
// Scan 5GHz Wi-Fi
// Scan BLE                     <-- was "TBD" in the example
// Read GPS
// Receive Stats from MCU A
// Send GPS + finished WiGLE records to MCU A
// Display Stats to OLED
//
// WHY THE WORK IS SPLIT THIS WAY:
//  MCU B has the GPS wired to it and MCU A has the SD card wired to it. So B
//  stamps its own records with the fix it already holds, and pushes both the
//  fix (for A to use) and the finished rows (for A to write) down the
//  intercom. Nothing is geotagged after the fact - every record gets its
//  position at the instant of detection.
//
// CHANGES FROM THE HACKERBOX EXAMPLE:
//  - BLE scanning implemented; the OLED's BLE counter is real now
//  - Records are WiGLE-1.4 CSV rows, stamped with lat/lon/time
//  - Fixed a stack overflow: char latitude[10] cannot hold "-85.888999"
//  - GPS RX buffer enlarged and read_gps() interleaved between blocking scans
//  - Intercom raised to 115200 (MUST match MCU A)
//
// NOTE: B's intercom shares UART0 with the USB console. While the intercom is
// live you have NO serial debug on this chip. Watch MCU A's console instead -
// it echoes everything that reaches the card.
//
#include <Arduino.h>
#include "WiFi.h"
#include <Wire.h>
#include <Adafruit_SSD1306.h>
#include <MicroNMEA.h>
#include <BLEDevice.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

Adafruit_SSD1306 OLED(128, 32, &Wire, -1);
HardwareSerial& out = Serial0;
HardwareSerial& gps = Serial1;

#define INTERCOM_BAUD   115200   // must match MCU A
#define GPS_MAX_AGE_MS  5000
#define BLE_SCAN_SECS   2

// ---------------------------------------------------------------- seen table
#define SEENMAX 512
struct SeenTable {
  char mac[SEENMAX][18];
  int  fill = 0;
  int  next = 0;
  long count = 0;
};
SeenTable seen5;    // 5GHz Wi-Fi
SeenTable seenBLE;  // BLE

// --------------------------------------------------------------------- GPS
char nmeaBuffer[100];
MicroNMEA nmea(nmeaBuffer, sizeof(nmeaBuffer));

bool gpsFix = false;
int  sats = 0;
char clk[10]     = "00:00:00";
char gpsLat[16]  = "0.000000";   // example used [10] - "-85.888999" is 11 with
char gpsLon[16]  = "0.000000";   // the null. That overflowed on every fix.
char gpsAlt[12]  = "0.0";
char gpsAcc[12]  = "0.0";
char gpsTime[24] = "1970-01-01 00:00:00";
unsigned long gpsStamp = 0;

char SDstatus[8] = "----";
long wifi_from_A = 0;
unsigned long lastOLEDupdate = 0;

BLEScan* pBLEScan;

void setup() {
  // Configure OLED I2C: SDA=10, SCK=6
  Wire.begin(10, 6);

  // Configure GPS serial interface. The default 256-byte RX buffer overflows
  // while we sit inside a blocking scan, which is why the example lost fixes.
  gps.setRxBufferSize(2048);
  gps.begin(9600, SERIAL_8N1, 5, 4);

  // Select output to USB (debug) or Intercom to MCU A
  // Select ONLY ONE of the next two lines...
  out.setRxBufferSize(1024);
  out.begin(INTERCOM_BAUD, SERIAL_8N1, 0, 1);   // Intercom to MCU A
  //out.begin(115200);                          // USB Serial Console (debug)

  if (!OLED.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    while (1);   // OLED setup failed. HALT.
  }

  WiFi.STA.begin();

  BLEDevice::init("");
  pBLEScan = BLEDevice::getScan();
  pBLEScan->setActiveScan(false);   // passive: listen only, never probe
  pBLEScan->setInterval(100);
  pBLEScan->setWindow(99);

  while (gps.available()) gps.read();   // clear GPS serial buffer
  delay(1000);

  OLED.setRotation(2);
  OLED.clearDisplay();
  OLED.setTextSize(1);
  OLED.setTextColor(SSD1306_WHITE, 0);
  OLED.setCursor(0, 0);
  OLED.println(F("----- SEA FIVE ----"));
  OLED.println(F("WiFi:      5G:"));
  OLED.println(F("BLE:       SD:"));
  OLED.println(F("GPS:"));
  OLED.display();
}

void loop() {
  read_gps();
  read_intercom();

  ScanWiFi5();
  read_gps();      // scans block for seconds - drain the GPS between them

  ScanBLE();
  read_gps();

  send_gps();

  if (millis() > lastOLEDupdate + 1000) {
    OLEDout();
    lastOLEDupdate = millis();
  }
}

// --------------------------------------------------------------------- GPS
void read_gps(void) {
  while (gps.available()) nmea.process(gps.read());

  if (nmea.isValid() && nmea.getYear() > 2024) {
    sprintf(clk, "%02d:%02d:%02d", nmea.getHour(), nmea.getMinute(), nmea.getSecond());
    sprintf(gpsTime, "%04d-%02d-%02d %s", nmea.getYear(),
            int(nmea.getMonth()), int(nmea.getDay()), clk);
    sats = nmea.getNumSatellites();

    // width 0 = "as long as it needs to be", no padding, no overflow
    dtostrf((double)nmea.getLatitude()  / 1000000.0, 0, 6, gpsLat);
    dtostrf((double)nmea.getLongitude() / 1000000.0, 0, 6, gpsLon);

    long alt_mm = 0;
    if (nmea.getAltitude(alt_mm)) dtostrf(alt_mm / 1000.0, 0, 1, gpsAlt);

    // WiGLE wants AccuracyMeters. We don't have a real accuracy figure, so
    // estimate from HDOP. Rough, but honest and in the right ballpark.
    float hdop = nmea.getHDOP() / 10.0;
    dtostrf(hdop * 2.5, 0, 1, gpsAcc);

    gpsFix = true;
    gpsStamp = millis();
  }

  if (millis() - gpsStamp > GPS_MAX_AGE_MS) gpsFix = false;
}

bool gpsGood() {
  return gpsFix && (millis() - gpsStamp < GPS_MAX_AGE_MS);
}

// MCU A can't see the GPS, so we push it. Once a second keeps A's cached fix
// within ~1s of truth, which at 45mph is about 20 metres of slop - fine for
// WiGLE, and a world away from the 15-second-stale grouping in the example.
void send_gps() {
  static unsigned long last = 0;
  if (millis() - last < 1000) return;
  last = millis();
  out.printf("$G,%d,%s,%s,%s,%s,%s,%d\n",
             gpsGood() ? 1 : 0, gpsLat, gpsLon, gpsAlt, gpsAcc, gpsTime, sats);
}

// ---------------------------------------------------------------- intercom
void read_intercom() {
  // message format: <XNNNN>
  // X is 1 or 0 for SD Card status, NNNN is the 2.4GHz net count
  const byte numChars = 32;
  static char receivedChars[numChars];
  static boolean recvInProgress = false;
  static byte ndx = 0;
  char c;

  while (out.available() > 0) {
    c = out.read();
    if (recvInProgress) {
      if (c != '>') {
        receivedChars[ndx] = c;
        ndx++;
        if (ndx >= numChars) ndx = numChars - 1;
      } else {
        receivedChars[ndx] = '\0';
        recvInProgress = false;
        ndx = 0;
        if (receivedChars[0] == '1') strcpy(SDstatus, "OK  ");
        if (receivedChars[0] == '0') strcpy(SDstatus, "FAIL");
        wifi_from_A = atol(receivedChars + 1);
      }
    } else if (c == '<') {
      recvInProgress = true;
    }
  }
}

// ------------------------------------------------------------------ helpers
int chanToFreq(int ch, bool is5g) {
  if (is5g) return 5000 + (ch * 5);
  if (ch == 14) return 2484;
  return 2407 + (ch * 5);
}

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

static void copyField(char *dst, const char *src, size_t dstsize) {
  strncpy(dst, src, dstsize - 1);
  dst[dstsize - 1] = 0;
}

void sanitize(char *dst, const char *src, int maxlen) {
  int j = 0;
  for (int i = 0; src[i] && j < maxlen; i++) {
    char c = src[i];
    if (c == '"' || c < 32 || c > 126) c = '_';
    dst[j++] = c;
  }
  dst[j] = 0;
}

bool macSeen(SeenTable &t, const char *mac) {
  for (int i = 0; i < t.fill; i++) {
    if (strcmp(t.mac[i], mac) == 0) return true;
  }
  strcpy(t.mac[t.next], mac);
  t.next = (t.next + 1) % SEENMAX;
  if (t.fill < SEENMAX) t.fill++;
  t.count++;
  return false;
}

// Hand a finished CSV row to MCU A for writing.
void sendRecord(const char *row) {
  out.printf("$N,%s\n", row);
}

// -------------------------------------------------------------------- scans
void ScanWiFi5() {
  WiFi.setBandMode(WIFI_BAND_MODE_5G_ONLY);
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n; ++i) {
    if (!gpsGood()) break;   // no fix: don't log, and don't mark as seen

    char bssid[18];
    copyField(bssid, WiFi.BSSIDstr(i).c_str(), sizeof(bssid));
    if (macSeen(seen5, bssid)) continue;

    char ssid[40];
    sanitize(ssid, WiFi.SSID(i).c_str(), 38);

    int ch = WiFi.channel(i);
    char row[256];
    sprintf(row, "\"%s\",\"%s\",\"%s\",\"%s\",%d,%d,%d,%s,%s,%s,%s,WIFI",
            bssid, ssid, authString(WiFi.encryptionType(i)), gpsTime,
            ch, chanToFreq(ch, true), WiFi.RSSI(i),
            gpsLat, gpsLon, gpsAlt, gpsAcc);
    sendRecord(row);
  }
  WiFi.scanDelete();
}

void ScanBLE() {
  if (!gpsGood()) return;

  BLEScanResults *results = pBLEScan->start(BLE_SCAN_SECS, false);
  int n = results->getCount();
  for (int i = 0; i < n; i++) {
    if (!gpsGood()) break;

    BLEAdvertisedDevice d = results->getDevice(i);

    char mac[18];
    copyField(mac, d.getAddress().toString().c_str(), sizeof(mac));
    for (int k = 0; mac[k]; k++) mac[k] = toupper(mac[k]);
    if (macSeen(seenBLE, mac)) continue;

    char name[40];
    sanitize(name, d.haveName() ? d.getName().c_str() : "", 38);

    // BLE has no channel or frequency in the Wi-Fi sense, so those are 0.
    char row[256];
    sprintf(row, "\"%s\",\"%s\",\"[BLE]\",\"%s\",0,0,%d,%s,%s,%s,%s,BLE",
            mac, name, gpsTime, d.getRSSI(),
            gpsLat, gpsLon, gpsAlt, gpsAcc);
    sendRecord(row);
  }
  pBLEScan->clearResults();
}

// --------------------------------------------------------------------- OLED
void OLEDout() {
  // Wi-Fi 2.4GHz nets seen (reported by MCU A)
  OLED.setCursor(32, 8);
  OLED.printf("%04ld", wifi_from_A);

  // Wi-Fi 5GHz nets seen (ours)
  OLED.setCursor(87, 8);
  OLED.printf("%04ld", seen5.count);

  // BLE devices seen (ours) - a real number at last
  OLED.setCursor(32, 16);
  OLED.printf("%04ld", seenBLE.count);

  // SD Card status (reported by MCU A)
  OLED.setCursor(87, 16);
  OLED.print(SDstatus);

  // Satellites locked - shows -- when we have no usable fix, because that is
  // the moment nothing is being logged and you want to know about it
  OLED.setCursor(32, 24);
  if (gpsGood()) OLED.printf("%02d", sats);
  else           OLED.print("--");

  // Time
  OLED.setCursor(66, 24);
  OLED.print(clk);

  OLED.display();
}
