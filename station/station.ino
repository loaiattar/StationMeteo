// Weather station firmware, weather network protocol 1.0.
// Without a configuration, the station opens its access point "station-xxxxxx" and serves its
// setup form. With one, it joins the Wi-Fi, then the hub's MQTT broker, announces itself online
// and asks to join, repeating the request every 30 s until the hub decides. If the Wi-Fi (30 s) or
// a hub never reached since boot (60 s) cannot be joined, the setup form reopens with the saved
// values and the reason.
// It reads the DHT22 every interval_s, lights one temperature and one humidity range LED, and
// publishes the reading only when accepted and when the time (NTP) is known. The hub can change
// name, location and interval, and order "identify" or "reset".
// Once on the Wi-Fi, the station serves a live page of its readings at its own address.
// Short press: measure now. Hold 5 s: wipe everything and restart as a new station.

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <DHTesp.h>
#include <esp_mac.h>
#include <time.h>
#include <nvs_flash.h>

// Temperature blue, green, red, then humidity blue, green, red.
// This is also the order in which the LEDs fill up while the button is held.
const int LED_PINS[6] = {14, 12, 32, 4, 18, 16};
const int BUTTON_PIN = 27;  // other leg to GND, so pressed reads LOW
// The TP names a DHT11; this station has a DHT22, which the same library reads.
const int DHT_PIN = 25;

const unsigned long DEBOUNCE_MS = 30;
const unsigned long SHORT_PRESS_MAX_MS = 1000;  // longer than this is a reset attempt, not a press
const unsigned long RESET_HOLD_MS = 5000;
const unsigned long CHASER_STEP_MS = 300;
const unsigned long CONNECTING_BLINK_MS = 250;
const unsigned long HUB_CONNECTING_BLINK_MS = 1000;
const unsigned long PENDING_BLINK_MS = 1000;
const unsigned long BLOCKED_FLASH_PERIOD_MS = 2000;  // refused or suspended: a short flash
const unsigned long BLOCKED_FLASH_ON_MS = 200;
const unsigned long FAILED_FLASH_PERIOD_MS = 1000;   // failed reading: all six flash
const unsigned long FAILED_FLASH_ON_MS = 100;
const unsigned long IDENTIFY_MS = 10000;
const unsigned long IDENTIFY_BLINK_MS = 200;
const unsigned long SENSOR_MIN_GAP_MS = 2000;  // the DHT22 fails when read more often than this
const unsigned long FIRST_READING_AFTER_MS = 2500;  // the DHT22 needs about 2 s after power-on
const uint16_t DEFAULT_INTERVAL_S = 60;  // until the hub sends a config
const uint16_t MIN_INTERVAL_S = 5;
const uint16_t MAX_INTERVAL_S = 3600;
// 2026-01-01T00:00:00Z. Without NTP the clock starts in 1970, so anything earlier means "unknown".
const time_t EARLIEST_VALID_TIME = 1767225600;
const unsigned long WIFI_JOIN_TIMEOUT_MS = 30000;
// A hub that was never reached since boot is probably a wrong address: after this long, the setup
// form reopens. A hub that was reached once and is lost is retried forever (it may be restarting).
const unsigned long HUB_FIRST_CONTACT_TIMEOUT_MS = 60000;
const unsigned long HUB_RETRY_MS = 5000;
const unsigned long REQUEST_REPEAT_MS = 30000;
const uint16_t MQTT_KEEPALIVE_S = 15;
const size_t MAX_TEXT_BYTES = 32;  // name and location, protocol 1.0
const char *PROTOCOL_VERSION = "1.0";
const char *ONLINE_MESSAGE = "{\"state\":\"online\"}";
const char *OFFLINE_MESSAGE = "{\"state\":\"offline\"}";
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

// The admission decision is never saved: the hub's retained message brings it back at each connection.
enum StationState { SETUP, CONNECTING, PENDING, ACCEPTED, REFUSED, SUSPENDED };
StationState state = SETUP;
unsigned long stateSince = 0;

struct Config {
  String wifiSsid;
  String wifiPassword;
  String hubHost;
  uint16_t hubPort;
  String stationName;
  String location;
  uint16_t intervalS;
};

Config savedConfig;
bool hasSavedConfig = false;
String setupNotice;  // why the setup page reopened, shown at the top of the form
uint8_t wifiFailReason = 0;      // clearest reason the Wi-Fi gave during this attempt, for the form
bool wifiReasonPrinted[256];     // reasons already printed during this attempt

DHTesp dht;

// Values are kept rounded to a tenth: the protocol publishes them that way and the range LEDs are
// computed on the rounded value.
struct Reading {
  bool valid;
  float temperature;
  float humidity;
};
Reading lastReading = {false, 0, 0};
bool hasReading = false;
unsigned long lastSensorRead = 0;
time_t lastReadingTime = 0;  // 0 while the clock is not set
unsigned long lastScheduledMeasure = 0;
unsigned long identifyUntil = 0;  // 0 means not identifying
unsigned long shortPresses = 0;   // since the last restart, shown on the live page
bool timeAnnounced = false;

char stationId[13];  // Wi-Fi station MAC in lowercase hex: the station's permanent identity

WiFiClient network;
PubSubClient mqtt(network);
bool wifiWasUp = false;
bool hubEverReached = false;
unsigned long hubSearchSince = 0;
unsigned long lastHubAttempt = 0;
unsigned long lastRequestAt = 0;

String topic(const char *leaf) {
  return String("weather/stations/") + stationId + "/" + leaf;
}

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

// The page is the station's LEDs on a screen: each half takes the colour of its range, and the
// small square next to the state blinks like the LEDs do. It arrives with the current values
// inside it, then asks /data every second (a button press shows at once), never sending a new
// request before the last one answered, so a slow Wi-Fi cannot pile requests up on the station.
const char STATUS_PAGE[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="theme-color" content="#111111">
<title>Weather station</title>
<style>
  :root {
    --ink: #f3efe6;
    --ink-soft: rgba(243, 239, 230, 0.62);
    --line: rgba(243, 239, 230, 0.28);
    --cold: #123a63;
    --mild: #1d4a36;
    --hot: #7d2617;
    --none: #262626;
  }
  * { box-sizing: border-box; }
  html, body { margin: 0; height: 100%; background: #111; color: var(--ink);
    font-family: system-ui, -apple-system, "Segoe UI", Roboto, sans-serif; }
  body { display: grid; grid-template-rows: auto 1fr auto; min-height: 100dvh; }
  .strip { display: flex; flex-wrap: wrap; align-items: baseline; gap: 0.4rem 1.5rem;
    padding: 0.9rem clamp(1rem, 3vw, 2.5rem); font-size: 0.85rem; letter-spacing: 0.02em; }
  .strip .grow { flex: 1; }
  .strip span { white-space: nowrap; }
  #name { font-weight: 600; font-size: 1rem; }
  #location { color: var(--ink-soft); }
  .lights { display: inline-flex; gap: 1rem; }
  .light { display: inline-flex; align-items: center; gap: 0.45rem; color: var(--ink-soft); }
  .light i { width: 0.7rem; height: 0.7rem; border-radius: 50%; border: 1px solid var(--line); }
  .light.on { color: var(--ink); }
  .light.on i { border-color: transparent; }
  #light_hub.on i { background: #f2b134; box-shadow: 0 0 0.6rem #f2b134; }
  #light_accepted.on i { background: #3fb950; box-shadow: 0 0 0.6rem #3fb950; }
  #light_offline.on i { background: #e5484d; box-shadow: 0 0 0.6rem #e5484d; }
  .meta { color: var(--ink-soft); font-variant-numeric: tabular-nums; }
  main { display: grid; grid-template-columns: 1fr 1fr; }
  .panel { position: relative; display: flex; flex-direction: column; justify-content: flex-end;
    padding: clamp(1.25rem, 4vw, 3.5rem); background: var(--none); }
  /* Only after the first display, so a fresh page does not fade in from grey. */
  body.ready .panel { transition: background-color 1.2s ease, opacity 0.6s; }
  .panel.cold { background: var(--cold); } .panel.mild { background: var(--mild); } .panel.hot { background: var(--hot); }
  .panel + .panel { border-left: 1px solid rgba(0, 0, 0, 0.35); }
  body.lost .panel { opacity: 0.45; }
  .kind { position: absolute; top: clamp(1.25rem, 4vw, 3.5rem); font-size: 0.8rem;
    text-transform: uppercase; letter-spacing: 0.16em; color: var(--ink-soft); }
  .value { display: flex; align-items: flex-start; line-height: 0.85; margin-bottom: 1.2rem; }
  .num { font-size: clamp(5.5rem, 13vw, 13rem); font-weight: 200; letter-spacing: -0.04em;
    font-variant-numeric: tabular-nums; }
  .unit { font-size: clamp(1.4rem, 2.6vw, 2.6rem); font-weight: 300; margin: 0.35em 0 0 0.3em; color: var(--ink-soft); }
  .range { font-size: 1rem; min-height: 1.4em; margin-bottom: 1.6rem; }
  .scale { position: relative; height: 2.6rem; }
  .track { position: absolute; left: 0; right: 0; top: 0.9rem; height: 1px; background: var(--line); }
  .tick { position: absolute; top: 0.5rem; width: 1px; height: 0.8rem; background: var(--ink-soft); }
  .tick span { position: absolute; top: 1.05rem; transform: translateX(-50%); font-size: 0.75rem;
    color: var(--ink-soft); font-variant-numeric: tabular-nums; }
  .tick.end span { transform: none; } .tick.end:last-child span { transform: translateX(-100%); }
  .needle { position: absolute; top: 0; width: 3px; height: 1.8rem; margin-left: -1px; background: var(--ink); }
  body.ready .needle { transition: left 1.2s cubic-bezier(0.2, 0.8, 0.2, 1); }
  .needle.hidden { display: none; }
  @media (max-width: 44rem) {
    main { grid-template-columns: 1fr; }
    .panel { min-height: 42dvh; }
    .panel + .panel { border-left: 0; border-top: 1px solid rgba(0, 0, 0, 0.35); }
    .num { font-size: clamp(5rem, 27vw, 9rem); }
  }
  @media (prefers-reduced-motion: reduce) {
    body.ready .panel, body.ready .needle { transition: none; }
  }
</style>
</head>
<body>
<header class="strip">
  <span id="name"></span>
  <span id="location" class="grow"></span>
  <span id="state"></span>
  <span class="lights">
    <span class="light" id="light_hub"><i aria-hidden="true"></i>Hub</span>
    <span class="light" id="light_accepted"><i aria-hidden="true"></i>Accepted</span>
    <span class="light" id="light_offline"><i aria-hidden="true"></i>Offline</span>
  </span>
</header>
<main>
  <section class="panel" id="temperature">
    <div class="kind">Temperature</div>
    <div class="value"><span class="num" id="temperature_num">--</span><span class="unit">°C</span></div>
    <div class="range" id="temperature_range"></div>
    <div class="scale" id="temperature_scale"></div>
  </section>
  <section class="panel" id="humidity">
    <div class="kind">Humidity</div>
    <div class="value"><span class="num" id="humidity_num">--</span><span class="unit">%</span></div>
    <div class="range" id="humidity_range"></div>
    <div class="scale" id="humidity_scale"></div>
  </section>
</main>
<footer class="strip meta">
  <span id="reading" class="grow"></span>
  <span id="presses"></span>
  <span id="interval"></span>
  <span id="station_id"></span>
</footer>
<script>
const PANEL_CLASS = ["cold", "mild", "hot"];
// The scale shows the useful part of the range; values outside it pin the needle to the edge.
const SCALES = {
  temperature: { min: 0, max: 40, ticks: [0, 15, 25, 40], unit: "°C",
    ranges: ["Below 15 °C", "15 to 25 °C", "25 °C and above"] },
  humidity: { min: 0, max: 100, ticks: [0, 40, 60, 100], unit: "%",
    ranges: ["Below 40 %", "40 to 60 %", "60 % and above"] },
};
const STATES = {
  connecting: "Connecting to the hub",
  pending: "Waiting for the hub to accept it",
  accepted: "Readings sent to the hub",
  refused: "Refused by the hub, nothing sent",
  suspended: "Suspended by the hub, nothing sent",
};
const reduceMotion = matchMedia("(prefers-reduced-motion: reduce)").matches;
const $ = (id) => document.getElementById(id);
const shown = { temperature: null, humidity: null };
let reading = null;  // last data, and when it was received, for the live "s ago"

function position(scale, value) {
  return Math.min(100, Math.max(0, (value - scale.min) / (scale.max - scale.min) * 100));
}

function buildScale(kind) {
  const scale = SCALES[kind];
  const box = $(kind + "_scale");
  box.innerHTML = '<div class="track"></div><i class="needle hidden" id="' + kind + '_needle"></i>';
  scale.ticks.forEach((tick, index) => {
    const mark = document.createElement("div");
    mark.className = "tick" + (index === 0 || index === scale.ticks.length - 1 ? " end" : "");
    mark.style.left = position(scale, tick) + "%";
    mark.innerHTML = "<span>" + tick + "</span>";
    box.appendChild(mark);
  });
}

// Rolls the number from the value on screen to the new one, so a change is seen, not just swapped.
function rollNumber(kind, target) {
  const element = $(kind + "_num");
  const from = shown[kind];
  shown[kind] = target;
  if (target === null) { element.textContent = "--"; return; }
  if (from === null || reduceMotion) { element.textContent = target.toFixed(1); return; }
  const start = performance.now();
  const step = (now) => {
    const t = Math.min(1, (now - start) / 700);
    const eased = 1 - Math.pow(1 - t, 3);
    element.textContent = (from + (target - from) * eased).toFixed(1);
    if (t < 1) requestAnimationFrame(step);
  };
  requestAnimationFrame(step);
}

function showMeasure(kind, value, range, failed) {
  const scale = SCALES[kind];
  $(kind).className = "panel" + (range === null ? "" : " " + PANEL_CLASS[range]);
  rollNumber(kind, value);
  $(kind + "_range").textContent = failed ? "Sensor read failed: check the wires on GPIO 25"
                                          : (range === null ? "" : scale.ranges[range]);
  const needle = $(kind + "_needle");
  needle.classList.toggle("hidden", value === null);
  if (value !== null) needle.style.left = position(scale, value) + "%";
}

function showAge() {
  if (!reading) return;
  const element = $("reading");
  if (reading.data.reading_age_s === null) { element.textContent = "No reading yet"; return; }
  const age = reading.data.reading_age_s + Math.floor((Date.now() - reading.at) / 1000);
  const clock = reading.data.reading_time ? " · " + reading.data.reading_time + " UTC" : " · time not known yet";
  element.textContent = (reading.data.reading_ok ? "Read " : "Failed read ") + age + " s ago" + clock;
}

function setLights(hub, accepted) {
  $("light_hub").classList.toggle("on", hub);
  $("light_accepted").classList.toggle("on", hub && accepted);
  $("light_offline").classList.toggle("on", !hub);
}

function render(data) {
  reading = { data, at: Date.now() };
  document.body.classList.remove("lost");
  $("name").textContent = data.name;
  $("location").textContent = data.location;
  $("state").textContent = STATES[data.state];
  setLights(data.hub_connected, data.state === "accepted");
  $("presses").textContent = "Button pressed " + data.button_presses + (data.button_presses === 1 ? " time" : " times");
  $("interval").textContent = "Every " + data.interval_s + " s";
  $("station_id").textContent = data.station_id;
  const failed = !data.reading_ok;
  showMeasure("temperature", data.temperature_c, data.temperature_range, failed);
  showMeasure("humidity", data.humidity_pct, data.humidity_range, failed);
  showAge();
}

async function refresh() {
  try {
    render(await (await fetch("/data")).json());
  } catch (error) {
    document.body.classList.add("lost");
    setLights(false, false);
    $("state").textContent = "Station not answering, retrying";
  }
  setTimeout(refresh, 1000);
}

buildScale("temperature");
buildScale("humidity");
render(%INITIAL_DATA%);
requestAnimationFrame(() => requestAnimationFrame(() => document.body.classList.add("ready")));
setTimeout(refresh, 1000);
setInterval(showAge, 1000);
</script>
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
  // Said explicitly: the Last Will only fires when the hub notices the silence, up to 1.5 keepalives later.
  if (mqtt.connected()) {
    mqtt.publish(topic("availability").c_str(), OFFLINE_MESSAGE, true);
    mqtt.disconnect();
  }
  // Erases the whole NVS partition, so Wi-Fi settings saved by any library go too, not only ours.
  nvs_flash_erase();
  nvs_flash_init();
  delay(200);  // lets the serial line finish before the restart cuts it
  ESP.restart();
}

// Returns 0, 1 or 2 for the blue, green or red LED.
int rangeIndex(float value, float greenFrom, float redFrom) {
  if (value < greenFrom) return 0;
  if (value < redFrom) return 1;
  return 2;
}

void publishMeasurement() {
  if (!lastReading.valid) {
    Serial.println("  not published: failed reading");
    return;
  }
  time_t now = time(nullptr);
  if (now < EARLIEST_VALID_TIME) {
    Serial.println("  not published: time not received from NTP yet");
    return;
  }
  char timestamp[21];
  strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
  // Written by hand rather than with ArduinoJson, which would print 23.5 as 23.5000000001.
  char body[200];
  int length = snprintf(body, sizeof(body), "{\"temperature_c\":%.1f,\"humidity_pct\":%.1f,\"timestamp\":\"%s\"}",
                        lastReading.temperature, lastReading.humidity, timestamp);
  mqtt.publish(topic("measurements").c_str(), (const uint8_t *)body, length, false);
  Serial.printf("  published: %s\n", body);
}

void measure() {
  unsigned long now = millis();
  // A short press right after a reading reuses it: reading again so soon would fail.
  if (!hasReading || now - lastSensorRead >= SENSOR_MIN_GAP_MS) {
    TempAndHumidity raw = dht.getTempAndHumidity();
    lastSensorRead = now;
    hasReading = true;
    float temperature = roundf(raw.temperature * 10) / 10;
    float humidity = roundf(raw.humidity * 10) / 10;
    bool valid = dht.getStatus() == DHTesp::ERROR_NONE && !isnan(temperature) && !isnan(humidity) &&
                 temperature >= -20 && temperature <= 60 && humidity >= 0 && humidity <= 100;
    lastReading = {valid, temperature, humidity};
    time_t clock = time(nullptr);
    lastReadingTime = clock >= EARLIEST_VALID_TIME ? clock : 0;
    if (valid) {
      Serial.printf("Reading: %.1f C, %.1f %%\n", temperature, humidity);
    } else {
      Serial.printf("Reading failed (%s): check the sensor wires on GPIO %d.\n", dht.getStatusString(), DHT_PIN);
    }
  }
  if (state == ACCEPTED) publishMeasurement();
}

void onShortPress() {
  shortPresses++;
  if (state == SETUP) {
    Serial.println("Short press: no measurement while the setup page is open.");
    return;
  }
  Serial.println("Short press: measuring now.");
  measure();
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

// Once connected, the two range LEDs show the last reading, and how they are lit shows the state:
// steady = accepted, slow blink = pending, short flash = refused or suspended.
void showRanges(unsigned long now) {
  if (!hasReading) {
    setAllLeds(false);
    return;
  }
  if (!lastReading.valid) {
    setAllLeds(now % FAILED_FLASH_PERIOD_MS < FAILED_FLASH_ON_MS);
    return;
  }
  bool on;
  if (state == ACCEPTED) on = true;
  else if (state == PENDING) on = (now / PENDING_BLINK_MS) % 2 == 0;
  else on = now % BLOCKED_FLASH_PERIOD_MS < BLOCKED_FLASH_ON_MS;
  int temperatureLed = rangeIndex(lastReading.temperature, 15, 25);
  int humidityLed = 3 + rangeIndex(lastReading.humidity, 40, 60);
  for (int i = 0; i < 6; i++) {
    digitalWrite(LED_PINS[i], (on && (i == temperatureLed || i == humidityLed)) ? HIGH : LOW);
  }
}

// Priority: reset warning, then identify, then the station state.
void updateLeds() {
  unsigned long now = millis();
  if (warningLedsShown > 0) {
    showFirstLeds(warningLedsShown);
    return;
  }
  if (identifyUntil) {
    if ((long)(identifyUntil - now) > 0) {
      setAllLeds((now / IDENTIFY_BLINK_MS) % 2 == 0);
      return;
    }
    identifyUntil = 0;
  }
  switch (state) {
    case SETUP:
      if (now - chaserStepStart >= CHASER_STEP_MS) {
        chaserStepStart = now;
        chaserLed = (chaserLed + 1) % 6;
      }
      for (int i = 0; i < 6; i++) digitalWrite(LED_PINS[i], i == chaserLed ? HIGH : LOW);
      break;
    case CONNECTING: {
      // Fast while looking for the Wi-Fi, slow once on it and looking for the hub.
      unsigned long period = WiFi.status() == WL_CONNECTED ? HUB_CONNECTING_BLINK_MS : CONNECTING_BLINK_MS;
      setAllLeds((now / period) % 2 == 0);
      break;
    }
    case PENDING:
    case ACCEPTED:
    case REFUSED:
    case SUSPENDED:
      showRanges(now);
      break;
  }
}

// The spec takes the Wi-Fi station MAC, not the access point one (which differs by its last byte).
void readStationId() {
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(stationId, sizeof(stationId), "%02x%02x%02x%02x%02x%02x",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

String accessPointName() {
  return String("station-") + (stationId + 6);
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
  // length() counts bytes, which is what the protocol limits.
  if (values.stationName.length() > MAX_TEXT_BYTES) {
    return "Station name is too long: at most 32 bytes, and an accented letter counts as 2.";
  }
  if (values.location.isEmpty()) return "Location is empty: say where the station is, for example room-2.";
  if (values.location.length() > MAX_TEXT_BYTES) {
    return "Location is too long: at most 32 bytes, and an accented letter counts as 2.";
  }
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
  if (state != SETUP) {
    server.send(404, "text/plain", "The setup form is only open in setup mode.");
    return;
  }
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
    config.intervalS = storage.getUShort("interval_s", DEFAULT_INTERVAL_S);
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

void startWebServer();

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
  startWebServer();
}

void startAccessPoint();

void reopenSetup(const String &notice) {
  setupNotice = notice;
  Serial.printf("%s Reopening the setup page.\n", notice.c_str());
  mqtt.disconnect();
  WiFi.disconnect(true);
  startAccessPoint();
}

void sendRequest();

void ignoreMessage(const char *leaf, const char *why) {
  Serial.printf("Ignored message on %s: %s\n", leaf, why);
}

void handleAdmission(JsonDocument &message) {
  // Spec: a message has all its fields and only them; anything else is ignored.
  if (!message.is<JsonObject>() || message.size() != 1 || !message["status"].is<const char *>()) {
    ignoreMessage("admission", "expected exactly one text field \"status\"");
    return;
  }
  String status = message["status"].as<const char *>();
  if (status == "accepted") {
    state = ACCEPTED;
  } else if (status == "refused") {
    state = REFUSED;
  } else if (status == "suspended") {
    state = SUSPENDED;
  } else if (status == "deleted") {
    Serial.println("Admission: deleted. Forgetting the decision and asking again.");
    state = PENDING;
    sendRequest();
    return;
  } else {
    ignoreMessage("admission", "unknown status");
    return;
  }
  Serial.printf("Admission: %s\n", status.c_str());
}

// Protocol 1.0: 1 to 32 bytes, no line break.
bool isValidText(const String &text) {
  return text.length() >= 1 && text.length() <= MAX_TEXT_BYTES && text.indexOf('\n') < 0 && text.indexOf('\r') < 0;
}

void handleConfig(JsonDocument &message) {
  if (!message.is<JsonObject>() || message.size() != 3 || !message["name"].is<const char *>() ||
      !message["location"].is<const char *>() || !message["interval_s"].is<int>()) {
    ignoreMessage("config", "expected exactly \"name\", \"location\" (text) and \"interval_s\" (whole number)");
    return;
  }
  String name = message["name"].as<const char *>();
  String location = message["location"].as<const char *>();
  int interval = message["interval_s"];
  if (!isValidText(name) || !isValidText(location)) {
    ignoreMessage("config", "name and location must be 1 to 32 bytes without line breaks");
    return;
  }
  if (interval < MIN_INTERVAL_S || interval > MAX_INTERVAL_S) {
    ignoreMessage("config", "interval_s must be from 5 to 3600");
    return;
  }
  // The hub sends its retained config at every connection: flash is only written on a real change.
  if (name == savedConfig.stationName && location == savedConfig.location && interval == savedConfig.intervalS) return;
  savedConfig.stationName = name;
  savedConfig.location = location;
  savedConfig.intervalS = interval;
  Preferences storage;
  storage.begin("config", false);
  storage.putString("name", name);
  storage.putString("location", location);
  storage.putUShort("interval_s", interval);
  storage.end();
  Serial.printf("Config applied and saved: name \"%s\", location \"%s\", every %d s\n",
                name.c_str(), location.c_str(), interval);
}

void handleCommand(JsonDocument &message) {
  if (!message.is<JsonObject>() || message.size() != 1 || !message["command"].is<const char *>()) {
    ignoreMessage("command", "expected exactly one text field \"command\"");
    return;
  }
  String command = message["command"].as<const char *>();
  if (command == "identify") {
    Serial.println("Command: identify, all LEDs blink for 10 s.");
    identifyUntil = millis() + IDENTIFY_MS;
  } else if (command == "reset") {
    Serial.println("Command: reset.");
    factoryReset();
  } else {
    ignoreMessage("command", "unknown command");
  }
}

void onHubMessage(char *topicName, byte *payload, unsigned int length) {
  String leaf = String(topicName).substring(topic("").length());
  Serial.printf("From hub on %s: %.*s\n", leaf.c_str(), length, (const char *)payload);
  // An empty message is how the hub clears a retained one: nothing to do.
  if (length == 0) return;
  JsonDocument message;
  if (deserializeJson(message, payload, length) != DeserializationError::Ok) {
    ignoreMessage(leaf.c_str(), "not valid JSON");
    return;
  }
  if (leaf == "admission") handleAdmission(message);
  else if (leaf == "config") handleConfig(message);
  else if (leaf == "command") handleCommand(message);
}

void sendRequest() {
  JsonDocument request;
  request["protocol"] = PROTOCOL_VERSION;
  request["name"] = savedConfig.stationName;
  request["location"] = savedConfig.location;
  char body[200];
  size_t length = serializeJson(request, body, sizeof(body));
  mqtt.publish(topic("request").c_str(), (const uint8_t *)body, length, false);
  lastRequestAt = millis();
  Serial.printf("Join request sent: %s\n", body);
}

// Order fixed by the spec: subscriptions before "online", and config before admission, so that a
// retained config is already applied when the retained decision arrives.
void connectToHub() {
  Serial.printf("Connecting to hub %s:%u as %s...\n", savedConfig.hubHost.c_str(), savedConfig.hubPort, stationId);
  String availability = topic("availability");
  if (!mqtt.connect(stationId, nullptr, nullptr, availability.c_str(), 0, true, OFFLINE_MESSAGE, true)) {
    Serial.printf("Hub not reached (MQTT state %d), retrying in %lu s.\n", mqtt.state(), HUB_RETRY_MS / 1000);
    return;
  }
  hubEverReached = true;
  mqtt.subscribe(topic("config").c_str(), 1);
  mqtt.subscribe(topic("admission").c_str(), 1);
  mqtt.subscribe(topic("command").c_str(), 1);
  mqtt.publish(availability.c_str(), ONLINE_MESSAGE, true);
  Serial.println("Hub connected, station online.");
  state = PENDING;
  sendRequest();
}

void followNetwork() {
  unsigned long now = millis();
  if (WiFi.status() != WL_CONNECTED) {
    if (wifiWasUp) {
      Serial.println("Wi-Fi lost, trying to join again.");
      wifiWasUp = false;
      startWifiAttempt();
    } else if (now - stateSince >= WIFI_JOIN_TIMEOUT_MS) {
      String reason = wifiFailReason ? wifiReasonText(wifiFailReason) : "no answer from the network";
      reopenSetup("Could not join \"" + savedConfig.wifiSsid + "\" (" + reason + "). Correct the settings and save.");
    }
    return;
  }
  if (!wifiWasUp) {
    Serial.printf("Wi-Fi joined, station address %s\n", WiFi.localIP().toString().c_str());
    // The hub comes first: WIFI_Events blocks NTP to the Internet (protocol 1.0).
    configTime(0, 0, savedConfig.hubHost.c_str(), "pool.ntp.org");
    wifiWasUp = true;
    hubSearchSince = now;
    lastHubAttempt = now - HUB_RETRY_MS;  // first attempt right away
  }

  if (mqtt.connected()) {
    mqtt.loop();
    if (state == PENDING && now - lastRequestAt >= REQUEST_REPEAT_MS) sendRequest();
    return;
  }
  if (state != CONNECTING) {
    Serial.println("Hub lost, retrying every 5 s.");
    state = CONNECTING;
  }
  if (!hubEverReached && now - hubSearchSince >= HUB_FIRST_CONTACT_TIMEOUT_MS) {
    reopenSetup("Could not reach the hub at " + savedConfig.hubHost + ":" + String(savedConfig.hubPort) +
                ". Check the hub address and port, then save.");
    return;
  }
  if (now - lastHubAttempt >= HUB_RETRY_MS) {
    lastHubAttempt = now;
    connectToHub();
  }
}

void followSetup() {
  dns.processNextRequest();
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
  state = SETUP;
  startWebServer();
  stateSince = millis();
}

const char *stateName() {
  switch (state) {
    case PENDING: return "pending";
    case ACCEPTED: return "accepted";
    case REFUSED: return "refused";
    case SUSPENDED: return "suspended";
    default: return "connecting";
  }
}

String stationData() {
  JsonDocument data;
  data["station_id"] = stationId;
  data["name"] = savedConfig.stationName;
  data["location"] = savedConfig.location;
  data["state"] = stateName();
  data["interval_s"] = savedConfig.intervalS;
  data["hub_connected"] = mqtt.connected();
  data["button_presses"] = shortPresses;
  bool showValues = hasReading && lastReading.valid;
  if (showValues) {
    // Rounded to a tenth already; serialized() keeps 23.5 from being written as 23.5000001.
    data["temperature_c"] = serialized(String(lastReading.temperature, 1));
    data["humidity_pct"] = serialized(String(lastReading.humidity, 1));
    data["temperature_range"] = rangeIndex(lastReading.temperature, 15, 25);
    data["humidity_range"] = rangeIndex(lastReading.humidity, 40, 60);
  } else {
    data["temperature_c"] = nullptr;
    data["humidity_pct"] = nullptr;
    data["temperature_range"] = nullptr;
    data["humidity_range"] = nullptr;
  }
  data["reading_ok"] = !hasReading || lastReading.valid;
  if (hasReading) data["reading_age_s"] = (millis() - lastSensorRead) / 1000;
  else data["reading_age_s"] = nullptr;
  if (lastReadingTime) {
    char clock[9];
    strftime(clock, sizeof(clock), "%H:%M:%S", gmtime(&lastReadingTime));
    data["reading_time"] = clock;
  } else {
    data["reading_time"] = nullptr;
  }
  String body;
  serializeJson(data, body);
  return body;
}

void handleData() {
  server.send(200, "application/json", stationData());
}

// One server for both modes: "/" is the setup form in setup mode and the live page otherwise.
void handleRoot() {
  if (state == SETUP) {
    handleConfigPage();
  } else {
    String page = FPSTR(STATUS_PAGE);
    String data = stationData();
    // A name containing "</script>" would otherwise end the script early.
    data.replace("</", "<\\/");
    page.replace("%INITIAL_DATA%", data);
    server.send(200, "text/html", page);
  }
}

void handleNotFound() {
  if (state == SETUP) {
    redirectToConfigPage();
  } else {
    server.send(404, "text/plain", "Not found. The station page is at /.");
  }
}

// Started once, after the Wi-Fi is up: the server needs the network stack running.
void startWebServer() {
  static bool started = false;
  if (started) return;
  started = true;
  server.on("/", HTTP_GET, handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/data", HTTP_GET, handleData);
  server.onNotFound(handleNotFound);
  server.begin();
}

void announceTimeOnce() {
  time_t now = time(nullptr);
  if (timeAnnounced || now < EARLIEST_VALID_TIME) return;
  timeAnnounced = true;
  char timestamp[21];
  strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
  Serial.printf("Time from NTP: %s\n", timestamp);
}

// A short press measures in between without moving this schedule.
void followMeasurements() {
  unsigned long now = millis();
  if (!hasReading) {
    if (now < FIRST_READING_AFTER_MS) return;
  } else if (now - lastScheduledMeasure < (unsigned long)savedConfig.intervalS * 1000) {
    return;
  }
  lastScheduledMeasure = now;
  measure();
}

void setup() {
  Serial.begin(115200);
  for (int pin : LED_PINS) pinMode(pin, OUTPUT);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  dht.setup(DHT_PIN, DHTesp::DHT22);
  readStationId();
  Serial.printf("\nStation %s started. Short press: measure. Hold 5 s: reset.\n", stationId);
  hasSavedConfig = loadConfig(savedConfig);
  if (hasSavedConfig) {
    Serial.printf("Configuration: Wi-Fi \"%s\", hub %s:%u, name \"%s\", location \"%s\", every %u s\n",
                  savedConfig.wifiSsid.c_str(), savedConfig.hubHost.c_str(), savedConfig.hubPort,
                  savedConfig.stationName.c_str(), savedConfig.location.c_str(), savedConfig.intervalS);
    mqtt.setServer(savedConfig.hubHost.c_str(), savedConfig.hubPort);
    mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
    mqtt.setBufferSize(300);  // topic + 200-byte message + MQTT header; the default 256 is too small
    mqtt.setSocketTimeout(2);  // keeps the LEDs and button alive while an absent hub is tried
    mqtt.setCallback(onHubMessage);
    startWifi(savedConfig);
  } else {
    Serial.println("No configuration saved: opening the setup access point.");
    startAccessPoint();
  }
}

void loop() {
  handleButton();
  updateLeds();
  server.handleClient();
  if (state == SETUP) {
    followSetup();
  } else {
    followNetwork();
    followMeasurements();
    announceTimeOnce();
  }
  if (restartAt && (long)(millis() - restartAt) >= 0) ESP.restart();
}
