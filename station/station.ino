// Weather station firmware.
// Step 4: with no configuration, the station opens its own Wi-Fi access point, runs a slow
// LED chaser and serves its configuration form at 192.168.4.1.
// A short press is reported; holding the button 5 s wipes all stored data and restarts.

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <nvs_flash.h>

// Temperature blue, green, red, then humidity blue, green, red.
// This is also the order in which the LEDs fill up while the button is held.
const int LED_PINS[6] = {14, 12, 32, 4, 18, 16};
const int BUTTON_PIN = 27;  // other leg to GND, so pressed reads LOW

const unsigned long DEBOUNCE_MS = 30;
const unsigned long SHORT_PRESS_MAX_MS = 1000;  // longer than this is a reset attempt, not a press
const unsigned long RESET_HOLD_MS = 5000;
const unsigned long CHASER_STEP_MS = 300;

bool buttonDown = false;
bool lastRawState = false;
unsigned long lastRawChange = 0;
unsigned long pressStart = 0;
int warningLedsShown = 0;

int chaserLed = 0;
unsigned long chaserStepStart = 0;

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
  label { display: block; font-weight: 600; margin: 1rem 0 0.3rem; }
  input { box-sizing: border-box; width: 100%; font-size: 16px; padding: 0.7rem; border: 1px solid #888; border-radius: 4px; }
  button { width: 100%; margin-top: 1.5rem; padding: 0.9rem; font-size: 1rem; font-weight: 600; color: #fff; background: #111; border: 0; border-radius: 4px; }
</style>
</head>
<body>
<main>
<h1>%NAME%</h1>
<p>Enter the Wi-Fi network and the hub that this station should join. After saving, the station restarts and connects.</p>
<form method="POST" action="/save">
  <label for="wifi_ssid">Wi-Fi name</label>
  <input id="wifi_ssid" name="wifi_ssid" autocapitalize="off" autocorrect="off" required>
  <label for="wifi_password">Wi-Fi password</label>
  <input id="wifi_password" name="wifi_password" type="password">
  <label for="hub_host">Hub address</label>
  <input id="hub_host" name="hub_host" autocapitalize="off" autocorrect="off" required>
  <label for="hub_port">Hub port</label>
  <input id="hub_port" name="hub_port" inputmode="numeric" value="1883" required>
  <label for="station_name">Station name</label>
  <input id="station_name" name="station_name" required>
  <label for="location">Location</label>
  <input id="location" name="location" required>
  <button type="submit">Save and restart</button>
</form>
</main>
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
  if (now - chaserStepStart >= CHASER_STEP_MS) {
    chaserStepStart = now;
    chaserLed = (chaserLed + 1) % 6;
  }
  for (int i = 0; i < 6; i++) digitalWrite(LED_PINS[i], i == chaserLed ? HIGH : LOW);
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

void handleConfigPage() {
  String page = FPSTR(CONFIG_PAGE);
  page.replace("%NAME%", accessPointName());
  server.send(200, "text/html", page);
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
  server.onNotFound(redirectToConfigPage);
  server.begin();
}

void setup() {
  Serial.begin(115200);
  for (int pin : LED_PINS) pinMode(pin, OUTPUT);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  Serial.println("\nStation started. Short press: measure. Hold 5 s: reset.");
  startAccessPoint();
}

void loop() {
  handleButton();
  updateLeds();
  dns.processNextRequest();
  server.handleClient();
}
