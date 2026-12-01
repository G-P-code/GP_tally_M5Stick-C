// ============================================================================
// net.cpp — WiFi, WiFiManager setup AP / web config, OTA
//
//  * Boot never blocks. The core's auto-reconnect keeps trying the saved
//    network; the setup AP opens after WIFI_AP_AFTER_MS without one and closes
//    by itself when the network answers — not while the TallyArbiter server
//    is still unset, so both can be set on one visit. Opening the AP without
//    a network switches the station off (WiFiManager), so it is started again here.
//  * The setup AP can also be opened by hand (M5 long press on the Settings
//    screen); that one closes after SETUP_AP_MANUAL_TIMEOUT_S.
//  * Station is up when it is associated AND has an IP (WiFi.STA).
//  * A phone on the setup AP pauses station retries (the portal scan fails
//    while the station is connecting).
//  * Web config (startWebPortal) runs whenever the station is up, so the
//    portal is reachable at the device IP in normal operation. The setup AP
//    (startConfigPortal) uses the same port 80 — never together. Portal
//    states are read from the library.
//  * /paramsave: a reload or GET is ignored, a blank field keeps its value.
//    A real save restarts the device — at once when on the network, else as
//    soon as the network is up (so a first setup needs a single restart).
//  * Login: a request that comes over the network (not via the setup AP)
//    needs WEB_USER / WEB_PASSWORD. Checked by Gate, the first handler,
//    before the request reaches WiFiManager — also before a firmware upload
//    is written.
//  * Firmware upload (portal /update -> POST /u, or espota): Gate and the
//    ArduinoOTA callbacks report progress to the UI hook. For the transfer
//    WiFi modem sleep is off and the read timeout longer (WebServer gives up
//    after 5 s without data).
//  * /erase replaced: core 3.x refuses to erase before the STA has started.
// ============================================================================

#include "net.h"

#include <ArduinoOTA.h>
#include <Update.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include "config.h"
#include "log.h"
#include "settings.h"

namespace {

WiFiManager           wm;
WiFiManagerParameter *pHost = nullptr;
WiFiManagerParameter *pPort = nullptr;
String                host;
const IPAddress       apAddress(SETUP_AP_IP);

bool     staUp        = false;
bool     apUp_        = false;
bool     apManual     = false;   // opened by hand (has its own timeout)
bool     apSuppressed = false;   // closed by hand without a network: no auto-reopen
bool     noCreds      = false;   // nothing saved: AP at once
bool     retryPaused  = false;   // phone on the setup AP
bool     otaStarted   = false;
uint32_t staDownSince = 0;
uint32_t staRestartAt = 0;
uint32_t restartAt    = 0;       // pending restart after a portal save (0 = none)
bool     taSaved      = false;   // TA server saved, restart once on the network
bool     wifiSaved    = false;   // portal WiFi save connected (set inside wm.process)
uint32_t changeCount  = 0;

volatile uint8_t  discReason = 0;   // written from the WiFi event task
volatile uint32_t discCount  = 0;

net::Ota otaState;
void   (*otaHook)() = nullptr;

void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    discReason = info.wifi_sta_disconnected.reason;
    discCount  = discCount + 1;
  }
}

// ---------------------------------------------------------------------------
// Firmware update
// ---------------------------------------------------------------------------

void otaNotify() {
  if (otaHook) otaHook();
}

void otaBegin(uint32_t total) {
  otaState       = net::Ota();
  otaState.phase = net::Ota::Phase::Running;
  otaState.total = total;
  WiFi.setSleep(false);
  LOGI("Firmware update started (%u bytes)", (unsigned)total);
  otaNotify();
}

void otaProgress(uint32_t done) {
  const uint32_t before = otaState.done;
  otaState.done = done;
  const uint32_t t = otaState.total;
  if (t ? (uint64_t)done * 100 / t != (uint64_t)before * 100 / t : done / 32768 != before / 32768) otaNotify();
}

void otaEnd(bool ok, const String &error) {
  otaState.phase = ok ? net::Ota::Phase::Done : net::Ota::Phase::Failed;
  otaState.error = error;
  if (ok) {
    LOGI("Firmware update done (%u bytes), restarting", (unsigned)otaState.done);
  } else {
    LOGE("Firmware update failed after %u of %u bytes: %s",
         (unsigned)otaState.done, (unsigned)otaState.total, error.c_str());
    WiFi.setSleep(true);
  }
  otaNotify();
}

const char *otaErrorName(ota_error_t e) {
  switch (e) {
    case OTA_AUTH_ERROR:    return "wrong OTA password";
    case OTA_BEGIN_ERROR:   return "begin failed";
    case OTA_CONNECT_ERROR: return "connect failed";
    case OTA_RECEIVE_ERROR: return "receive failed";
    case OTA_END_ERROR:     return "end failed";
    default:                return "unknown error";
  }
}

// WiFiManager's firmware upload target (R_updatedone)
const char *const UPDATE_URI = "/u";

// First handler on the portal's server: every request passes here first and
// goes on to the handler that would have served it. A request from the
// network needs a login: without one the upload is dropped and the browser
// asked to log in. A firmware upload is reported to the UI.
class Gate : public RequestHandler {
public:
  bool canHandle(WebServer &s, HTTPMethod m, const String &uri) override {
    target_ = nullptr;
    for (RequestHandler *h = next(); h; h = h->next())
      if (h->canHandle(s, m, uri)) { target_ = h; break; }
    return true;
  }
  bool canUpload(WebServer &s, const String &uri) override {
    return target_ && allowed(s) && target_->canUpload(s, uri);
  }
  void upload(WebServer &s, const String &uri, HTTPUpload &u) override {
    const bool fw = uri == UPDATE_URI;
    if (fw && u.status == UPLOAD_FILE_START) {
      s.client().setTimeout(OTA_READ_TIMEOUT_MS);
      otaBegin(s.clientContentLength() > 0 ? s.clientContentLength() : 0);
    }
    target_->upload(s, uri, u);
    if (!fw) return;
    switch (u.status) {
      case UPLOAD_FILE_WRITE:   otaProgress(u.totalSize + u.currentSize); break;
      case UPLOAD_FILE_END:     otaState.done = u.totalSize;
                                otaEnd(!Update.hasError(), Update.errorString()); break;
      case UPLOAD_FILE_ABORTED: otaEnd(false, "upload stopped"); break;
      default: break;
    }
  }
  bool handle(WebServer &s, HTTPMethod m, const String &uri) override {
    if (!allowed(s)) {
      s.requestAuthentication(BASIC_AUTH, "GP Tally");
      return true;
    }
    return target_ && target_->process(s, m, uri);   // false: WebServer's not-found
  }

private:
  static bool allowed(WebServer &s) {
    return s.client().localIP() == apAddress || s.authenticate(WEB_USER, WEB_PASSWORD);
  }
  RequestHandler *target_ = nullptr;
};

void refreshForm() {
  const Settings &s = settings::get();
  pHost->setValue(s.taHost, sizeof(s.taHost) - 1);
  pPort->setValue(s.taPort, sizeof(s.taPort) - 1);
}

String arg(const char *name) {
  return (wm.server && wm.server->hasArg(name)) ? wm.server->arg(name) : String();
}

void onParamsSaved() {
  if (wm.server && (wm.server->method() != HTTP_POST || wm.server->args() == 0)) {
    LOGI("Ignoring /paramsave without form data (page reload)");
    refreshForm();
    return;
  }
  const Settings &s = settings::get();
  String newHost = arg("taHostIP");
  String newPort = arg("taHostPort");
  newHost.trim();
  newPort.trim();
  if (newHost.isEmpty()) newHost = s.taHost;
  if (newPort.isEmpty()) newPort = s.taPort;
  const long port = newPort.toInt();
  if (port < 1 || port > 65535) {
    LOGE("Invalid TallyArbiter port '%s', keeping %s", newPort.c_str(), s.taPort);
    newPort = s.taPort;
  }
  settings::saveTaServer(newHost, newPort);
  refreshForm();
  taSaved = true;   // loop() restarts once the network is up
  LOGI("TallyArbiter server saved: %s:%s, %s", newHost.c_str(), newPort.c_str(),
       staUp ? "restarting" : "restart when the network is up");
}

bool taServerSet() { return strcmp(settings::get().taHost, TA_DEFAULT_HOST) != 0; }

void onWifiSaved() {
  noCreds   = false;
  wifiSaved = true;
}

void handleErase() {
  const bool ok = net::eraseWifi();
  wm.server->send(200, "text/html",
    String("<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width'>"
           "<title>Erase WiFi</title></head><body style='font-family:sans-serif'><h3>") +
    (ok ? "WiFi config erased. Restarting..." : "Erasing WiFi config failed.") +
    "</h3></body></html>");
  if (ok) {
    delay(1000);
    ESP.restart();
  }
}

void webPortal(bool on) {
  const bool running = wm.getWebPortalActive();
  if (on && !running && !wm.getConfigPortalActive()) wm.startWebPortal();
  if (!on && running) wm.stopWebPortal();
}

void openAp(bool manual) {
  if (wm.getConfigPortalActive()) return;
  webPortal(false);                                    // both use port 80
  wm.setConfigPortalTimeout(manual ? SETUP_AP_MANUAL_TIMEOUT_S : 0);
  wm.startConfigPortal(host.c_str());                  // non-blocking
  apManual = manual;
  LOGI("Setup AP %s at http://%s/ (%s)", host.c_str(), apAddress.toString().c_str(),
       manual ? "manual" : "no network");
}

void setupOta() {
  ArduinoOTA.setHostname(host.c_str());
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() { otaBegin(0); });
  ArduinoOTA.onProgress([](unsigned int done, unsigned int total) {
    otaState.total = total;
    otaProgress(done);
  });
  ArduinoOTA.onEnd([]() { otaEnd(true, ""); });
  ArduinoOTA.onError([](ota_error_t e) { otaEnd(false, otaErrorName(e)); });
}

// Lower TX power on a strong signal, with hysteresis; checked every 10 s.
int  lastRssi = 0;
bool txLow    = false;

void tuneTxPower(uint32_t now) {
  static uint32_t checkedAt = 0;
  if (now - checkedAt < 10000) return;
  checkedAt = now;
  const int rssi = WiFi.RSSI();
  lastRssi = rssi;
  if (!txLow && rssi > WIFI_POWER_SAVE_RSSI) {
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    txLow = true;
    LOGI("RSSI %d dBm: TX power 8.5 dBm", rssi);
  } else if (txLow && rssi < WIFI_POWER_SAVE_RSSI - WIFI_POWER_HYSTERESIS) {
    WiFi.setTxPower(WIFI_POWER_19_5dBm);
    txLow = false;
    LOGI("RSSI %d dBm: TX power 19.5 dBm", rssi);
  }
}

void logDisconnects() {
  static uint32_t seen = 0;
  static uint8_t  logged = 0;
  if (discCount != seen) {
    seen = discCount;
    const uint8_t r = discReason;
    if (r != logged) {
      logged = r;
      LOGI("WiFi dropped / failed at %lu s: reason %u (%s), last RSSI %d dBm, TX %s",
           (unsigned long)(millis() / 1000), r, WiFi.disconnectReasonName((wifi_err_reason_t)r),
           lastRssi, txLow ? "8.5 dBm" : "full");
    }
  }
  if (staUp) logged = 0;
}

}  // namespace

namespace net {

void begin(const String &hostname) {
  host = hostname;
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(host.c_str());
  WiFi.setAutoReconnect(true);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);          // several APs, one SSID: strongest wins
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  WiFi.onEvent(onWifiEvent);

  const Settings &s = settings::get();
  pHost = new WiFiManagerParameter("taHostIP",   "Tally Arbiter Server", s.taHost, sizeof(s.taHost) - 1);
  pPort = new WiFiManagerParameter("taHostPort", "Port",                 s.taPort, sizeof(s.taPort) - 1);
  wm.addParameter(pHost);
  wm.addParameter(pPort);
  wm.setSaveParamsCallback(onParamsSaved);
  wm.setSaveConfigCallback(onWifiSaved);
  std::vector<const char *> menu = { "wifi", "param", "info", "update", "sep", "restart", "exit" };
  wm.setMenu(menu);
  wm.setClass("invert");
  wm.setTitle("GP Tally v" FW_VERSION);
  wm.setHostname(host.c_str());
  wm.setAPStaticIPConfig(apAddress, apAddress, IPAddress(255, 255, 255, 0));
  wm.setConnectTimeout(15);
  wm.setConfigPortalBlocking(false);
  wm.setDisableConfigPortal(false);                    // loop() decides when the AP closes
  wm.setWebServerCallback([]() {                       // before WM's own handlers
    wm.server->addHandler(new Gate());
    wm.server->on("/erase", handleErase);
  });

  setupOta();

  staDownSince = millis();
  if (wm.getWiFiIsSaved()) {
    LOGI("Connecting to saved WiFi");
    WiFi.begin();
  } else {
    LOGI("No saved WiFi");
    noCreds = true;
    openAp(false);
  }
}

void loop() {
  const uint32_t now = millis();
  logDisconnects();

  if (restartAt && (int32_t)(now - restartAt) >= 0) ESP.restart();
  // Not right away: WiFiManager may still be saving WiFi credentials, and the
  // browser should get its "saved" page.
  if (taSaved && staUp && !restartAt) restartAt = now + RESTART_AFTER_SAVE_MS;

  // Setup AP — the library may close it by itself (save, Exit, timeout)
  const bool apNow = wm.getConfigPortalActive();
  if (apNow != apUp_) {
    apUp_ = apNow;
    changeCount++;
    LOGI("Setup AP %s", apNow ? "up" : "closed");
    if (!apNow) {
      if (!staUp) apSuppressed = true;   // closed without a network: stay closed
      apManual = false;
    }
  }

  // Station
  const bool up = WiFi.STA.connected() && WiFi.STA.hasIP();
  if (up != staUp) {
    staUp = up;
    changeCount++;
    if (up) {
      noCreds = apSuppressed = false;
      LOGI("Network connected: %s %s", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
      if (!otaStarted) { ArduinoOTA.begin(); otaStarted = true; }
      if (apUp_ && !apManual && taServerSet()) {
        wm.stopConfigPortal();
        LOGI("Network is back, closing setup AP");
      } else if (apUp_ && !taServerSet()) {
        LOGI("Network is up, setup AP stays open: TallyArbiter server not set");
      }
    } else {
      staDownSince = now;
      LOGI("Network connection lost");
    }
  }

  // WiFi saved in the portal and connected: done with the AP, unless the
  // TallyArbiter server is still to be set on it
  if (wifiSaved) {
    wifiSaved = false;
    if (apUp_ && staUp && taServerSet()) {
      wm.stopConfigPortal();
      LOGI("WiFi saved, closing setup AP");
    }
  }

  // Phone on the setup AP: leave the radio to the portal
  const bool pause = !staUp && apUp_ && WiFi.softAPgetStationNum() > 0;
  if (pause != retryPaused) {
    retryPaused = pause;
    WiFi.setAutoReconnect(!pause);
    if (pause) WiFi.disconnect();
    staRestartAt = 0;
    LOGI("%s", pause ? "Phone on setup AP: WiFi retries paused" : "Setup AP free: WiFi retries resumed");
  }

  if (!staUp) {
    const bool staOn = WiFi.getMode() & WIFI_MODE_STA;
    if (!noCreds && !retryPaused && !staOn && (staRestartAt == 0 || now - staRestartAt > WIFI_STA_RESTART_MS)) {
      staRestartAt = now;
      LOGI("Station was off, starting it again");
      WiFi.begin();
    }
    if (!apUp_ && !apSuppressed && (noCreds || now - staDownSince > WIFI_AP_AFTER_MS)) openAp(false);
  } else {
    tuneTxPower(now);
    ArduinoOTA.handle();
  }

  // Web config on the station IP whenever we are on the network
  webPortal(staUp && !apUp_);

  if (apUp_ || wm.getWebPortalActive()) wm.process();

  // A transfer that ended without reaching the end of the file
  if (otaState.phase == Ota::Phase::Running) otaEnd(false, "upload stopped");
}

bool     up()      { return staUp; }
bool     apUp()    { return apUp_; }
String   ssid()    { return WiFi.SSID(); }
String   ip()      { return WiFi.localIP().toString(); }
String   apIp()    { return apAddress.toString(); }
uint32_t changes() { return changeCount; }

void openSetupAp() {
  apSuppressed = false;
  openAp(true);
}

void closeSetupAp() {
  if (!wm.getConfigPortalActive()) return;
  LOGI("Setup AP closed by user");
  wm.stopConfigPortal();
}

const Ota &ota()           { return otaState; }
void       onOta(void (*hook)()) { otaHook = hook; }
void       otaClear()      { otaState = Ota(); }

bool eraseWifi() {
  WiFi.enableSTA(true);
  const uint32_t t = millis();
  while (!WiFi.STA.started() && millis() - t < 2000) delay(10);
  const bool ok = WiFi.eraseAP();
  if (ok) LOGI("WiFi config erased");
  else    LOGE("WiFi config erase failed");
  return ok;
}

}  // namespace net
