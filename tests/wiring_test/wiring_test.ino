// Wiring check: lights the six LEDs one at a time and reports the button on serial.
// The button is read between LED steps too, so a press is never missed while an LED is on.

struct Led {
  int pin;
  const char *name;
};

const Led LEDS[] = {
  {14, "temperature blue"},
  {12, "temperature green"},
  {32, "temperature red"},
  {4,  "humidity blue"},
  {18, "humidity green"},
  {16, "humidity red"},
};
const int LED_COUNT = sizeof(LEDS) / sizeof(LEDS[0]);

const int BUTTON_PIN = 27;  // other leg to GND, so pressed reads LOW
const unsigned long STEP_MS = 1000;

int current = 0;
unsigned long stepStart = 0;
bool wasPressed = false;

void showLed(int index) {
  for (int i = 0; i < LED_COUNT; i++) digitalWrite(LEDS[i].pin, i == index ? HIGH : LOW);
  Serial.printf("LED on: GPIO %d (%s)\n", LEDS[index].pin, LEDS[index].name);
}

void setup() {
  Serial.begin(115200);
  for (int i = 0; i < LED_COUNT; i++) pinMode(LEDS[i].pin, OUTPUT);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  Serial.println("\nWiring test: each LED lights for 1 s in turn. Press the button to check it.");
  showLed(current);
  stepStart = millis();
}

void loop() {
  bool pressed = digitalRead(BUTTON_PIN) == LOW;
  if (pressed != wasPressed) {
    Serial.println(pressed ? "Button: pressed" : "Button: released");
    wasPressed = pressed;
  }

  if (millis() - stepStart >= STEP_MS) {
    current = (current + 1) % LED_COUNT;
    showLed(current);
    stepStart = millis();
  }
  delay(10);  // also debounces the button: contacts bounce for a few ms
}
