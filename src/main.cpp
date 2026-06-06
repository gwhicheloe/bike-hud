// Bike HUD for M5StickC Plus
// BLE central that subscribes to a cycling power meter and a Polar (or any
// standard) heart-rate strap, and shows power and heart rate on the screen.
//
// Standard GATT services used:
//   Heart Rate        0x180D -> Heart Rate Measurement     0x2A37 (notify)
//   Cycling Power     0x1818 -> Cycling Power Measurement  0x2A63 (notify)
//
// Both sensors must advertise their primary service UUID (Polar straps and
// essentially all power meters do). Button A forces a reconnect.

#include <M5StickCPlus.h>
#include <NimBLEDevice.h>
#include <Preferences.h>

// ---- standard SIG UUIDs ----
static const NimBLEUUID HR_SVC((uint16_t)0x180D);
static const NimBLEUUID HR_CHR((uint16_t)0x2A37);
static const NimBLEUUID CP_SVC((uint16_t)0x1818);
static const NimBLEUUID CP_CHR((uint16_t)0x2A63);

static const uint32_t STALE_MS = 4000;  // no notify for this long -> show "--"

// ---- shared state (written from the BLE task, read from loop()) ----
volatile int      g_hr      = -1;   // bpm
volatile int      g_power   = -1;   // watts
volatile uint32_t g_hrStamp  = 0;
volatile uint32_t g_pwrStamp = 0;

NimBLEClient* g_hrClient = nullptr;
NimBLEClient* g_cpClient = nullptr;
static char   g_hrName[24] = {0};   // sensor name (or address) for the settings screen
static char   g_cpName[24] = {0};

static NimBLEAdvertisedDevice* g_pending = nullptr;
static volatile bool g_doConnect = false;

static bool hrConnected() { return g_hrClient && g_hrClient->isConnected(); }
static bool cpConnected() { return g_cpClient && g_cpClient->isConnected(); }

// ---------------------------------------------------------------- notifiers
static void onHrNotify(NimBLERemoteCharacteristic*, uint8_t* d, size_t len, bool) {
  if (len < 2) return;
  const uint8_t flags = d[0];
  // flags bit0: 0 -> HR is uint8, 1 -> HR is uint16
  int hr = (flags & 0x01) ? (d[1] | (d[2] << 8)) : d[1];
  g_hr = hr;
  g_hrStamp = millis();
}

static void onCpNotify(NimBLERemoteCharacteristic*, uint8_t* d, size_t len, bool) {
  if (len < 4) return;
  // instantaneous power: sint16 immediately after the 16-bit flags field
  g_power = (int16_t)(d[2] | (d[3] << 8));
  g_pwrStamp = millis();
}

// ---------------------------------------------------------------- callbacks
class ClientCB : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient* c) {
    if (c == g_hrClient) { g_hrClient = nullptr; g_hr = -1;    g_hrName[0] = 0; }
    if (c == g_cpClient) { g_cpClient = nullptr; g_power = -1; g_cpName[0] = 0; }
  }
};
static ClientCB g_clientCB;

class ScanCB : public NimBLEAdvertisedDeviceCallbacks {
  void onResult(NimBLEAdvertisedDevice* dev) {
    const bool wantHr = !hrConnected() && dev->isAdvertisingService(HR_SVC);
    const bool wantCp = !cpConnected() && dev->isAdvertisingService(CP_SVC);
    if (wantHr || wantCp) {
      NimBLEDevice::getScan()->stop();
      g_pending = dev;
      g_doConnect = true;
    }
  }
};
static ScanCB g_scanCB;

// ---------------------------------------------------------------- connecting
static bool subscribeIfPresent(NimBLEClient* c, const NimBLEUUID& svcU,
                               const NimBLEUUID& chrU,
                               void (*cb)(NimBLERemoteCharacteristic*, uint8_t*, size_t, bool)) {
  NimBLERemoteService* svc = c->getService(svcU);
  if (!svc) return false;
  NimBLERemoteCharacteristic* chr = svc->getCharacteristic(chrU);
  if (!chr || !chr->canNotify()) return false;
  return chr->subscribe(true, cb);
}

static void setSensorName(char* buf, size_t n, NimBLEAdvertisedDevice* dev) {
  std::string nm = dev->getName();                 // may be empty on a passive scan
  if (nm.empty()) nm = dev->getAddress().toString();
  strncpy(buf, nm.c_str(), n - 1);
  buf[n - 1] = 0;
}

static bool connectToDevice(NimBLEAdvertisedDevice* dev) {
  NimBLEClient* client = nullptr;
  if (NimBLEDevice::getClientListSize()) {
    client = NimBLEDevice::getClientByPeerAddress(dev->getAddress());
    if (!client) client = NimBLEDevice::getDisconnectedClient();
  }
  if (!client) {
    if (NimBLEDevice::getClientListSize() >= NIMBLE_MAX_CONNECTIONS) return false;
    client = NimBLEDevice::createClient();
    client->setClientCallbacks(&g_clientCB, false);
    // 30-60ms interval (was 15ms): far fewer radio wakeups, still ample for
    // 1-4Hz HR/power notifications
    client->setConnectionParams(24, 48, 0, 200);
    client->setConnectTimeout(5);
  }
  if (!client->connect(dev)) return false;

  bool any = false;
  if (subscribeIfPresent(client, HR_SVC, HR_CHR, onHrNotify)) {
    g_hrClient = client; setSensorName(g_hrName, sizeof g_hrName, dev); any = true;
  }
  if (subscribeIfPresent(client, CP_SVC, CP_CHR, onCpNotify)) {
    g_cpClient = client; setSensorName(g_cpName, sizeof g_cpName, dev); any = true;
  }

  if (!any) { client->disconnect(); return false; }
  return true;
}

static void ensureScanning() {
  NimBLEScan* s = NimBLEDevice::getScan();
  if (!g_doConnect && !s->isScanning() && (!hrConnected() || !cpConnected()))
    s->start(0, nullptr, false);  // 0 = scan until a match stops it
}

// ------------------------------------------------------------------- display
enum Screen { SCR_HUD, SCR_SETTINGS };
static Screen g_screen   = SCR_HUD;
static bool   g_needFull = true;   // force a full repaint (screen switch / setting change)

// ScreenBreath() takes a 0-100 percentage in this library; the bottom of the
// range barely lights the backlight, so spread the presets across it
static const uint8_t BRIGHT_LEVELS[] = {20, 40, 60, 80, 100};
static const int     N_BRIGHT = sizeof(BRIGHT_LEVELS) / sizeof(BRIGHT_LEVELS[0]);
static int           g_brightIdx = 3;   // default 80%

static Preferences   g_prefs;

static int batteryPct() {
  float v = M5.Axp.GetBatVoltage();
  int pct = (int)((v - 3.0f) / (4.07f - 3.0f) * 100.0f);
  return constrain(pct, 0, 100);
}

static void applyBrightness() { M5.Axp.ScreenBreath(BRIGHT_LEVELS[g_brightIdx]); }

// ------------------------------------------------------------------- HUD
static void drawHudStatic() {
  M5.Lcd.fillScreen(TFT_BLACK);
  M5.Lcd.setTextColor(TFT_CYAN, TFT_BLACK);
  M5.Lcd.setTextDatum(TL_DATUM);
  M5.Lcd.drawString("POWER  W",   4, 36, 2);
  M5.Lcd.drawString("HEART  BPM", 4, 130, 2);
}

static void drawBig(int y, int value, bool valid) {
  M5.Lcd.fillRect(0, y, 135, 50, TFT_BLACK);
  M5.Lcd.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Lcd.setTextDatum(TR_DATUM);
  if (valid) M5.Lcd.drawNumber(value, 132, y, 7);
  else       M5.Lcd.drawString("--", 128, y + 10, 6);
}

static void drawHudStatus() {
  M5.Lcd.fillRect(0, 0, 135, 16, TFT_BLACK);
  M5.Lcd.setTextDatum(TL_DATUM);
  M5.Lcd.setTextColor(cpConnected() ? TFT_GREEN : TFT_DARKGREY, TFT_BLACK);
  M5.Lcd.drawString("PWR", 2, 1, 2);
  M5.Lcd.setTextColor(hrConnected() ? TFT_GREEN : TFT_DARKGREY, TFT_BLACK);
  M5.Lcd.drawString("HR", 46, 1, 2);
  char b[8];
  snprintf(b, sizeof b, "%d%%", batteryPct());
  M5.Lcd.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Lcd.setTextDatum(TR_DATUM);
  M5.Lcd.drawString(b, 133, 1, 2);
}

static void drawHudFrame() {
  static int  lp = -2, lh = -2;
  static bool lpc = false, lhc = false;
  static uint32_t statusAt = 0;

  if (g_needFull) {
    drawHudStatic();
    lp = lh = -2;
    lpc = !cpConnected();       // force the status bar to repaint this pass
    statusAt = 0;
    g_needFull = false;
  }

  const uint32_t now = millis();
  const bool pFresh = (g_power >= 0) && (now - g_pwrStamp < STALE_MS);
  const bool hFresh = (g_hr    >= 0) && (now - g_hrStamp  < STALE_MS);
  const int  pShow = pFresh ? g_power : -1;
  const int  hShow = hFresh ? g_hr    : -1;

  if (pShow != lp) { drawBig(56,  pShow, pFresh); lp = pShow; }
  if (hShow != lh) { drawBig(150, hShow, hFresh); lh = hShow; }

  if (cpConnected() != lpc || hrConnected() != lhc || now - statusAt > 5000) {
    drawHudStatus();
    lpc = cpConnected();
    lhc = hrConnected();
    statusAt = now;
  }
}

// ------------------------------------------------------------------- Settings
// Row layout (portrait, 240 tall). Each dynamic region clears itself before
// drawing so a repaint can never clip a neighbour.
static const int ROW_PWR = 92, ROW_HR = 134, ROW_H = 38;
static const int BAR_Y = 66, BAR_H = 16;
static const int BATT_Y = 184;

static void drawSettingsStatic() {
  M5.Lcd.fillScreen(TFT_BLACK);
  M5.Lcd.setTextDatum(TL_DATUM);
  M5.Lcd.setTextColor(TFT_CYAN, TFT_BLACK);
  M5.Lcd.drawString("SETTINGS", 6, 6, 4);
  M5.Lcd.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Lcd.drawString("Brightness", 6, 44, 2);
  M5.Lcd.setTextColor(TFT_DARKGREY, TFT_BLACK);
  M5.Lcd.drawString("A: brightness   B: back", 6, 222, 1);
}

static void drawBrightBar() {
  M5.Lcd.fillRect(0, BAR_Y, 135, BAR_H, TFT_BLACK);
  const int bx = 6, bw = 22;
  for (int i = 0; i < N_BRIGHT; i++) {
    int x = bx + i * (bw + 2);
    if (i <= g_brightIdx) M5.Lcd.fillRect(x, BAR_Y, bw, BAR_H, TFT_YELLOW);
    else                  M5.Lcd.drawRect(x, BAR_Y, bw, BAR_H, TFT_DARKGREY);
  }
}

static void drawSensorRow(int y, const char* label, bool conn, const char* name) {
  M5.Lcd.fillRect(0, y, 135, ROW_H, TFT_BLACK);
  M5.Lcd.setTextDatum(TL_DATUM);
  M5.Lcd.setTextColor(conn ? TFT_GREEN : TFT_DARKGREY, TFT_BLACK);
  M5.Lcd.drawString(label, 6, y, 2);
  M5.Lcd.setTextColor(TFT_WHITE, TFT_BLACK);
  if (conn && name[0]) M5.Lcd.drawString(name, 6, y + 18, 1);            // name/addr: small
  else M5.Lcd.drawString(conn ? "connected" : "searching", 6, y + 17, 2); // status: readable
}

static void drawBattery(int pct) {
  M5.Lcd.fillRect(0, BATT_Y, 135, 18, TFT_BLACK);
  M5.Lcd.setTextDatum(TL_DATUM);
  M5.Lcd.setTextColor(TFT_WHITE, TFT_BLACK);
  char b[24];
  snprintf(b, sizeof b, "Battery  %d%%", pct);
  M5.Lcd.drawString(b, 6, BATT_Y, 2);
}

static void drawSettingsFrame() {
  static int  lBright = -1, lPct = -1;
  static bool lCp = false, lHr = false;
  static char lCpName[24] = {0}, lHrName[24] = {0};

  if (g_needFull) {                       // entered the screen: paint everything once
    drawSettingsStatic();
    drawBrightBar();                                              lBright = g_brightIdx;
    drawSensorRow(ROW_PWR, "POWER", cpConnected(), g_cpName);     lCp = cpConnected();
    drawSensorRow(ROW_HR,  "HEART", hrConnected(), g_hrName);     lHr = hrConnected();
    strncpy(lCpName, g_cpName, sizeof lCpName);
    strncpy(lHrName, g_hrName, sizeof lHrName);
    lPct = batteryPct(); drawBattery(lPct);
    g_needFull = false;
    return;
  }

  // incremental: redraw only the region whose value changed
  if (g_brightIdx != lBright) { drawBrightBar(); lBright = g_brightIdx; }

  if (cpConnected() != lCp || strncmp(lCpName, g_cpName, sizeof lCpName)) {
    drawSensorRow(ROW_PWR, "POWER", cpConnected(), g_cpName);
    lCp = cpConnected();
    strncpy(lCpName, g_cpName, sizeof lCpName);
  }
  if (hrConnected() != lHr || strncmp(lHrName, g_hrName, sizeof lHrName)) {
    drawSensorRow(ROW_HR, "HEART", hrConnected(), g_hrName);
    lHr = hrConnected();
    strncpy(lHrName, g_hrName, sizeof lHrName);
  }

  int pct = batteryPct();
  if (pct != lPct) { drawBattery(pct); lPct = pct; }
}

// All BLE scan/connect work lives on its own task so the blocking connect()
// call never freezes the UI. loop() only reads buttons and draws.
static void bleTask(void*) {
  for (;;) {
    if (g_doConnect) {
      g_doConnect = false;
      NimBLEAdvertisedDevice* dev = g_pending;
      g_pending = nullptr;
      if (dev) connectToDevice(dev);          // may block up to the connect timeout
      NimBLEDevice::getScan()->clearResults();
    }
    ensureScanning();
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// ----------------------------------------------------------------- lifecycle
void setup() {
  M5.begin();
  M5.Lcd.setRotation(0);

  g_prefs.begin("bikehud", false);
  g_brightIdx = g_prefs.getInt("bidx", 3);
  if (g_brightIdx < 0 || g_brightIdx >= N_BRIGHT) g_brightIdx = 3;
  applyBrightness();

  NimBLEDevice::init("bike-hud");
  NimBLEDevice::setPower(ESP_PWR_LVL_N0);   // sensors are inches away; max TX is wasted
  NimBLEScan* s = NimBLEDevice::getScan();
  s->setAdvertisedDeviceCallbacks(&g_scanCB, false);
  s->setActiveScan(false);  // passive scan: still sees the service UUIDs, draws less
  s->setInterval(160);
  s->setWindow(48);         // ~30% duty cycle while searching, vs 50% before
  s->start(0, nullptr, false);

  // pin BLE work to core 0; the Arduino loop runs on core 1
  xTaskCreatePinnedToCore(bleTask, "ble", 8192, nullptr, 1, nullptr, 0);
}

void loop() {
  M5.update();

  // ---- input ----
  if (g_screen == SCR_HUD) {
    if (M5.BtnA.wasPressed()) {          // force a full reconnect
      if (g_hrClient) g_hrClient->disconnect();
      if (g_cpClient) g_cpClient->disconnect();
      g_hr = g_power = -1;
    }
    if (M5.BtnB.wasPressed()) { g_screen = SCR_SETTINGS; g_needFull = true; }
  } else {  // SCR_SETTINGS
    if (M5.BtnA.wasPressed()) {          // cycle brightness, persist it
      g_brightIdx = (g_brightIdx + 1) % N_BRIGHT;
      applyBrightness();
      g_prefs.putInt("bidx", g_brightIdx);
      g_needFull = true;
    }
    if (M5.BtnB.wasPressed()) { g_screen = SCR_HUD; g_needFull = true; }
  }

  // ---- render the (possibly just-switched) screen, so the full-repaint flag
  // is always consumed by the screen that's now showing ----
  if (g_screen == SCR_HUD) drawHudFrame();
  else                     drawSettingsFrame();

  delay(40);
}
