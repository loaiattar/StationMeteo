// Weather station firmware.
// Step 7: at boot, a saved configuration makes the station join that Wi-Fi (all LEDs blink fast
// while it tries, slowly once joined). Without one, it opens its own access point, runs a slow LED
// chaser and serves its configuration form at 192.168.4.1; the form is checked, saved, and the
// station restarts. If the Wi-Fi cannot be joined in 30 s, the form reopens with the saved values
// and the reason; with no phone on it for 3 min, the station restarts to try the Wi-Fi again.
// A short press is reported; holding the button 5 s wipes all stored data and restarts.

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <nvs_flash.h>

// Temperature blue, green, red, then humidity blue, green, red.
// This is also the order in which the LEDs fill up while the button is held.
const int LED_PINS[6] = {14, 12, 32, 4, 18, 16};
const int BUTTON_PIN = 27;  // other leg to GND, so pressed reads LOW

const unsigned long DEBOUNCE_MS = 30;
const unsigned long SHORT_PRESS_MAX_MS = 1000;  // longer than this is a reset attempt, not a press
const unsigned long RESET_HOLD_MS = 5000;
const unsigned long CHASER_STEP_MS = 300;
const unsigned long CONNECTING_BLINK_MS = 250;
const unsigned long WIFI_JOINED_BLINK_MS = 1000;
const unsigned long WIFI_JOIN_TIMEOUT_MS = 30000;
// A Wi-Fi that was only down for a while (router restarting) must not leave the station stuck on
// its setup page: with no phone connected for this long, it restarts and tries again.
const unsigned long SETUP_IDLE_RETRY_MS = 180000;
const unsigned long RESTART_AFTER_SAVE_MS = 1000;  // lets the phone receive the "saved" page first

bool buttonDown = false;
bool lastRawState = false;
unsigned long lastRawChange = 0;
unsigned long pressStart = 0;
int warningLedsShown = 0;

int chaserLed = 0;
unsigned long chaserStepStart = 0;

unsigned long restartAt = 0;  // 0 means no restart planned

enum StationState { SETUP, CONNECTING, WIFI_JOINED };
StationState state = SETUP;
unsigned long stateSince = 0;

struct Config {
  String wifiSsid;
  String wifiPassword;
  String hubHost;
  uint16_t hubPort;
  String stationName;
  String location;
};

Config savedConfig;
bool hasSavedConfig = false;
String setupNotice;  // why the setup page reopened, shown at the top of the form
uint8_t wifiFailReason = 0;      // clearest reason the Wi-Fi gave during this attempt, for the form
bool wifiReasonPrinted[256];     // reasons already printed during this attempt

WebServer server(80);
// Answers every name lookup with the station's address, so the phone opens the form by itself
// when it joins (captive portal) instead of the owner having to type 192.168.4.1.
DNSServer dns;

// font-size 16px on inputs stops iPhones from zooming in when a field gets focus.
const char CONFIG_PAGE[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Station setup</title>
<style>
  body { font-family: system-ui, sans-serif; margin: 0; padding: 1rem; color: #111; background: #fff; }
  main { max-width: 26rem; margin: 0 auto; }
  h1 { font-size: 1.25rem; margin: 0 0 0.25rem; }
  p { margin: 0 0 1.25rem; color: #444; }
  .error { color: #a00; font-weight: 600; border-left: 4px solid #a00; padding-left: 0.6rem; }
  .hint { display: block; color: #444; font-size: 0.9rem; margin-top: 0.3rem; }
  .show { display: flex; align-items: center; gap: 0.5rem; font-weight: 400; margin-top: 0.5rem; }
  .show input { width: auto; }
  label { display: block; font-weight: 600; margin: 1rem 0 0.3rem; }
  input { box-sizing: border-box; width: 100%; font-size: 16px; padding: 0.7rem; border: 1px solid #888; border-radius: 4px; }
  button { width: 100%; margin-top: 1.5rem; padding: 0.9rem; font-size: 1rem; font-weight: 600; color: #fff; background: #111; border: 0; border-radius: 4px; }
</style>
</head>
<body>
<main>
<h1>%NAME%</h1>
<p>Enter the Wi-Fi network and the hub that this station should join. After saving, the station restarts and connects.</p>
%ERROR%
<form method="POST" action="/save">
  <label for="wifi_ssid">Wi-Fi name</label>
  <input id="wifi_ssid" name="wifi_ssid" value="%WIFI_SSID%" autocapitalize="off" autocorrect="off" required>
  <label for="wifi_password">Wi-Fi password</label>
  <input id="wifi_password" name="wifi_password" type="password" value="%WIFI_PASSWORD%">
  %PASSWORD_HINT%
  <label class="show"><input type="checkbox" onclick="wifi_password.type = this.checked ? 'text' : 'password'">Show password</label>
  <label for="hub_host">Hub address</label>
  <input id="hub_host" name="hub_host" value="%HUB_HOST%" autocapitalize="off" autocorrect="off" required>
  <label for="hub_port">Hub port</label>
  <input id="hub_port" name="hub_port" inputmode="numeric" value="%HUB_PORT%" required>
  <label for="station_name">Station name</label>
  <input id="station_name" name="station_name" value="%STATION_NAME%" required>
  <label for="location">Location</label>
  <input id="location" name="location" value="%LOCATION%" required>
  <button type="submit">Save and restart</button>
</form>
</main>
</body>
</html>
)HTML";

const char SAVED_PAGE[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Station setup</title>
<style>body { font-family: system-ui, sans-serif; padding: 1rem; color: #111; }</style>
</head>
<body>
<p>Saved. The station is restarting and will join "%WIFI_SSID%". You can reconnect your phone to your usual Wi-Fi.</p>
</body>
</html>
)HTML";

void setAllLeds(bool on) {
  for (int pin : LED_PINS) digitalWrite(pin, on ? HIGH : LOW);
}

void showFirstLeds(int count) {
  for (int i = 0; i < 6; i++) digitalWrite(LED_PINS[i], i < count ? HIGH : LOW);
}

void factoryReset() {
  Serial.println("Reset: erasing all stored data and restarting.");
  // Erases the whole NVS partition, so Wi-Fi settings saved by any library go too, not only ours.
  nvs_flash_erase();
  nvs_flash_init();
  delay(200);  // lets the serial line finish before the restart cuts it
  ESP.restart();
}

void onShortPress() {
  Serial.println("Short press: measure now (measuring comes in a later step).");
}

void handleButton() {
  unsigned long now = millis();
  bool raw = digitalRead(BUTTON_PIN) == LOW;
  if (raw != lastRawState) {
    lastRawState = raw;
    lastRawChange = now;
  }
  // The contacts bounce for a few ms; only a state that holds for DEBOUNCE_MS counts.
  bool stable = now - lastRawChange >= DEBOUNCE_MS;

  if (stable && raw && !buttonDown) {
    buttonDown = true;
    pressStart = now;
    warningLedsShown = 0;
  } else if (stable && !raw && buttonDown) {
    buttonDown = false;
    if (now - pressStart < SHORT_PRESS_MAX_MS) {
      onShortPress();
    } else {
      Serial.println("Reset cancelled: button released before 5 s.");
      warningLedsShown = 0;
    }
  }

  if (buttonDown) {
    unsigned long held = now - pressStart;
    if (held >= RESET_HOLD_MS) {
      setAllLeds(true);
      factoryReset();
    }
    if (held >= SHORT_PRESS_MAX_MS) {
      // One more LED per 5/6 s: the sixth would light at the reset itself.
      int count = held * 6 / RESET_HOLD_MS;
      if (count != warningLedsShown) {
        if (warningLedsShown == 0) Serial.println("Holding: keep pressing to reset, release to cancel.");
        warningLedsShown = count;
      }
    }
  }
}

// The reset warning takes over the LEDs while it runs; otherwise they show the station state.
void updateLeds() {
  if (warningLedsShown > 0) {
    showFirstLeds(warningLedsShown);
    return;
  }
  unsigned long now = millis();
  switch (state) {
    case SETUP:
      if (now - chaserStepStart >= CHASER_STEP_MS) {
        chaserStepStart = now;
        chaserLed = (chaserLed + 1) % 6;
      }
      for (int i = 0; i < 6; i++) digitalWrite(LED_PINS[i], i == chaserLed ? HIGH : LOW);
      break;
    case CONNECTING:
      setAllLeds((now / CONNECTING_BLINK_MS) % 2 == 0);
      break;
    case WIFI_JOINED:
      // Still connecting in the TP's sense: the hub is joined in a later step.
      setAllLeds((now / WIFI_JOINED_BLINK_MS) % 2 == 0);
      break;
  }
}

// The last 3 bytes of the factory MAC address make the name unique to this board.
String accessPointName() {
  uint64_t mac = ESP.getEfuseMac();
  // getEfuseMac() returns the bytes in reverse order: byte 0 of the MAC is the lowest.
  char name[32];
  snprintf(name, sizeof(name), "meteo-station-%02X%02X%02X",
           (uint8_t)(mac >> 24), (uint8_t)(mac >> 32), (uint8_t)(mac >> 40));
  return String(name);
}

// Values typed by the user go back into the page; escaping stops a quote or "<" from breaking the
// HTML, and "%" from being taken for one of our placeholders.
String htmlEscape(const String &text) {
  String out;
  for (char c : text) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '%': out += "&#37;"; break;
      default: out += c;
    }
  }
  return out;
}

void sendConfigPage(const Config &values, const String &error, int status) {
  String page = FPSTR(CONFIG_PAGE);
  page.replace("%NAME%", accessPointName());
  page.replace("%ERROR%", error.isEmpty() ? "" : "<p class=\"error\">" + htmlEscape(error) + "</p>");
  page.replace("%PASSWORD_HINT%", hasSavedConfig ? "<small class=\"hint\">Leave empty to keep the saved password.</small>" : "");
  page.replace("%WIFI_SSID%", htmlEscape(values.wifiSsid));
  page.replace("%WIFI_PASSWORD%", htmlEscape(values.wifiPassword));
  page.replace("%HUB_HOST%", htmlEscape(values.hubHost));
  page.replace("%HUB_PORT%", values.hubPort ? String(values.hubPort) : htmlEscape(server.arg("hub_port")));
  page.replace("%STATION_NAME%", htmlEscape(values.stationName));
  page.replace("%LOCATION%", htmlEscape(values.location));
  server.send(status, "text/html", page);
}

// The access point is open, so the saved Wi-Fi password is never sent back to the page: anyone
// nearby could read it. Leaving the field empty keeps it.
void handleConfigPage() {
  Config values = {"", "", "", 1883, "", ""};
  if (hasSavedConfig) {
    values = savedConfig;
    values.wifiPassword = "";
  }
  sendConfigPage(values, setupNotice, 200);
}

// Returns 0 when the text is not a whole number from 1 to 65535.
uint16_t parsePort(const String &text) {
  if (text.isEmpty() || text.length() > 5) return 0;
  for (char c : text) {
    if (c < '0' || c > '9') return 0;
  }
  long port = text.toInt();
  return (port >= 1 && port <= 65535) ? port : 0;
}

// Returns an empty string when the form is valid, otherwise what is wrong and how to fix it.
String validate(const Config &values) {
  if (values.wifiSsid.isEmpty()) return "Wi-Fi name is empty: type the name of the network to join.";
  if (values.wifiSsid.length() > 32) return "Wi-Fi name is too long: a Wi-Fi name has at most 32 characters.";
  int passwordLength = values.wifiPassword.length();
  if (passwordLength > 0 && (passwordLength < 8 || passwordLength > 63)) {
    return "Wi-Fi password must be 8 to 63 characters, or empty for an open network.";
  }
  if (values.hubHost.isEmpty()) return "Hub address is empty: type the address shown by the hub team.";
  if (values.hubPort == 0) return "Hub port must be a whole number from 1 to 65535, for example 1883.";
  if (values.stationName.isEmpty()) return "Station name is empty: give this station a name.";
  if (values.location.isEmpty()) return "Location is empty: say where the station is, for example room-2.";
  return "";
}

void saveConfig(const Config &values) {
  Preferences storage;
  storage.begin("config", false);
  // "complete" is cleared first and written last: if the power is cut in between, the next boot
  // sees no complete configuration and opens the form again instead of using half of one.
  storage.remove("complete");
  storage.putString("wifi_ssid", values.wifiSsid);
  storage.putString("wifi_pass", values.wifiPassword);
  storage.putString("hub_host", values.hubHost);
  storage.putUShort("hub_port", values.hubPort);
  storage.putString("name", values.stationName);
  storage.putString("location", values.location);
  storage.putBool("complete", true);
  storage.end();
}

// Spaces typed by mistake around a value would make the Wi-Fi name or address wrong without
// anyone seeing why. The password is kept as typed: spaces can be part of it.
void handleSave() {
  Config values;
  values.wifiSsid = server.arg("wifi_ssid");
  values.wifiSsid.trim();
  String typedPassword = server.arg("wifi_password");
  values.wifiPassword = (typedPassword.isEmpty() && hasSavedConfig) ? savedConfig.wifiPassword : typedPassword;
  values.hubHost = server.arg("hub_host");
  values.hubHost.trim();
  String portText = server.arg("hub_port");
  portText.trim();
  values.hubPort = parsePort(portText);
  values.stationName = server.arg("station_name");
  values.stationName.trim();
  values.location = server.arg("location");
  values.location.trim();

  String error = validate(values);
  if (!error.isEmpty()) {
    Serial.printf("Form refused: %s\n", error.c_str());
    values.wifiPassword = typedPassword;
    sendConfigPage(values, error, 400);
    return;
  }

  saveConfig(values);
  Serial.printf("Configuration saved for Wi-Fi \"%s\", hub %s:%u. Restarting.\n",
                values.wifiSsid.c_str(), values.hubHost.c_str(), values.hubPort);
  String page = FPSTR(SAVED_PAGE);
  page.replace("%WIFI_SSID%", htmlEscape(values.wifiSsid));
  server.send(200, "text/html", page);
  restartAt = millis() + RESTART_AFTER_SAVE_MS;
}

// Returns false when no complete configuration is stored (new station, or a save cut short).
bool loadConfig(Config &config) {
  Preferences storage;
  storage.begin("config", true);
  bool complete = storage.getBool("complete", false);
  if (complete) {
    config.wifiSsid = storage.getString("wifi_ssid");
    config.wifiPassword = storage.getString("wifi_pass");
    config.hubHost = storage.getString("hub_host");
    config.hubPort = storage.getUShort("hub_port");
    config.stationName = storage.getString("name");
    config.location = storage.getString("location");
  }
  storage.end();
  return complete;
}

bool isClearWifiReason(uint8_t reason) {
  return reason == WIFI_REASON_NO_AP_FOUND || reason == WIFI_REASON_AUTH_FAIL ||
         reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT;
}

String wifiReasonText(uint8_t reason) {
  if (reason == WIFI_REASON_NO_AP_FOUND) return "network not found: check its name, and that it works on 2.4 GHz";
  if (reason == WIFI_REASON_AUTH_FAIL || reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT) return "wrong password";
  return "Wi-Fi error " + String(reason);
}

// The Wi-Fi driver retries on its own and alternates between the same few reasons; printing each
// one once per attempt keeps the serial monitor readable. Codes such as 36 come along with the
// real cause, so they never replace a clear reason in the message shown on the form.
void onWifiDisconnected(WiFiEvent_t, WiFiEventInfo_t info) {
  uint8_t reason = info.wifi_sta_disconnected.reason;
  if (isClearWifiReason(reason) || wifiFailReason == 0) wifiFailReason = reason;
  if (wifiReasonPrinted[reason]) return;
  wifiReasonPrinted[reason] = true;
  Serial.printf("Wi-Fi refused, reason %u (%s)\n", reason, wifiReasonText(reason).c_str());
}

void startWifiAttempt() {
  wifiFailReason = 0;
  memset(wifiReasonPrinted, 0, sizeof(wifiReasonPrinted));
  state = CONNECTING;
  stateSince = millis();
}

void startWifi(const Config &config) {
  // The configuration lives in our own storage; this stops the Wi-Fi library keeping a second
  // copy of the password that a reset would also have to find.
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.onEvent(onWifiDisconnected, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.begin(config.wifiSsid.c_str(), config.wifiPassword.c_str());
  Serial.printf("Joining Wi-Fi \"%s\"...\n", config.wifiSsid.c_str());
  startWifiAttempt();
}

void startAccessPoint();

void reopenSetup() {
  String reason = wifiFailReason ? wifiReasonText(wifiFailReason) : "no answer from the network";
  setupNotice = "Could not join \"" + savedConfig.wifiSsid + "\" (" + reason + "). Correct the settings and save.";
  Serial.printf("Wi-Fi not joined in %lu s: reopening the setup page.\n", WIFI_JOIN_TIMEOUT_MS / 1000);
  WiFi.disconnect(true);
  startAccessPoint();
}

void followWifi() {
  bool connected = WiFi.status() == WL_CONNECTED;
  if (state == CONNECTING && connected) {
    Serial.printf("Wi-Fi joined, station address %s\n", WiFi.localIP().toString().c_str());
    state = WIFI_JOINED;
  } else if (state == CONNECTING && millis() - stateSince >= WIFI_JOIN_TIMEOUT_MS) {
    reopenSetup();
  } else if (state == WIFI_JOINED && !connected) {
    Serial.println("Wi-Fi lost, trying to join again.");
    startWifiAttempt();
  }
}

void followSetup() {
  dns.processNextRequest();
  server.handleClient();
  // Only a setup page opened after a failure retries: a new station has nothing to retry.
  if (!hasSavedConfig) return;
  if (WiFi.softAPgetStationNum() > 0) {
    stateSince = millis();
  } else if (millis() - stateSince >= SETUP_IDLE_RETRY_MS) {
    Serial.println("No phone on the setup page for 3 min: restarting to try the saved Wi-Fi again.");
    ESP.restart();
  }
}

// Phones test the connection by loading their own check pages; sending them to the form makes
// the phone show "sign in to network" and open it.
void redirectToConfigPage() {
  server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/");
  server.send(302, "text/plain", "");
}

void startAccessPoint() {
  String name = accessPointName();
  WiFi.mode(WIFI_AP);
  // Open network: a new owner must join from a phone with nothing written on the box.
  WiFi.softAP(name.c_str());
  Serial.printf("Access point \"%s\" open, station address %s\n",
                name.c_str(), WiFi.softAPIP().toString().c_str());

  dns.start(53, "*", WiFi.softAPIP());
  server.on("/", HTTP_GET, handleConfigPage);
  server.on("/save", HTTP_POST, handleSave);
  server.onNotFound(redirectToConfigPage);
  server.begin();
  state = SETUP;
  stateSince = millis();
}

void setup() {
  Serial.begin(115200);
  for (int pin : LED_PINS) pinMode(pin, OUTPUT);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  Serial.println("\nStation started. Short press: measure. Hold 5 s: reset.");
  hasSavedConfig = loadConfig(savedConfig);
  if (hasSavedConfig) {
    Serial.printf("Configuration: Wi-Fi \"%s\", hub %s:%u, name \"%s\", location \"%s\"\n",
                  savedConfig.wifiSsid.c_str(), savedConfig.hubHost.c_str(), savedConfig.hubPort,
                  savedConfig.stationName.c_str(), savedConfig.location.c_str());
    startWifi(savedConfig);
  } else {
    Serial.println("No configuration saved: opening the setup access point.");
    startAccessPoint();
  }
}

void loop() {
  handleButton();
  updateLeds();
  if (state == SETUP) {
    followSetup();
  } else {
    followWifi();
  }
  if (restartAt && (long)(millis() - restartAt) >= 0) ESP.restart();
}
