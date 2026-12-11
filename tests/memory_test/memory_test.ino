// Memory check: proves that flash storage (NVS) survives a restart and a power cut.
// First boot: no text stored, so it saves one and restarts by itself.
// Every later boot: it reads the text back and counts the boots.
// Unplug and plug the board back in: the text and the count must still be there.

#include <Preferences.h>

Preferences storage;

void setup() {
  Serial.begin(115200);
  delay(500);  // gives the serial monitor time to reconnect after the restart

  storage.begin("memtest", false);
  String text = storage.getString("text", "");
  uint32_t boots = storage.getUInt("boots", 0) + 1;
  storage.putUInt("boots", boots);

  Serial.printf("\nBoot number %u\n", boots);
  if (text.isEmpty()) {
    storage.putString("text", "written before the restart");
    storage.end();
    Serial.println("No text in memory: saved one. Restarting in 3 s to read it back.");
    delay(3000);
    ESP.restart();
  }

  Serial.printf("Text read from memory: \"%s\"\n", text.c_str());
  storage.end();
}

void loop() {
}
