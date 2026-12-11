// Weather station firmware.
// Step 2: a short press is reported; holding the button 5 s wipes all stored data and restarts.

#include <nvs_flash.h>

// Temperature blue, green, red, then humidity blue, green, red.
// This is also the order in which the LEDs fill up while the button is held.
const int LED_PINS[6] = {14, 12, 32, 4, 18, 16};
const int BUTTON_PIN = 27;  // other leg to GND, so pressed reads LOW

const unsigned long DEBOUNCE_MS = 30;
const unsigned long SHORT_PRESS_MAX_MS = 1000;  // longer than this is a reset attempt, not a press
const unsigned long RESET_HOLD_MS = 5000;

bool buttonDown = false;
bool lastRawState = false;
unsigned long lastRawChange = 0;
unsigned long pressStart = 0;
int warningLedsShown = 0;

void setAllLeds(bool on) {
  for (int pin : LED_PINS) digitalWrite(pin, on ? HIGH : LOW);
}

void showWarning(int count) {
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
    unsigned long held = now - pressStart;
    if (held < SHORT_PRESS_MAX_MS) {
      onShortPress();
    } else {
      Serial.println("Reset cancelled: button released before 5 s.");
      setAllLeds(false);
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
        showWarning(count);
      }
    }
  }
}

void setup() {
  Serial.begin(115200);
  for (int pin : LED_PINS) pinMode(pin, OUTPUT);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  Serial.println("\nStation started. Short press: measure. Hold 5 s: reset.");
}

void loop() {
  handleButton();
}
