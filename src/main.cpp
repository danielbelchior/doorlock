#include <Arduino.h>
#include <time.h>

#include "buzzer.h"
#include "config.h"
#include "display.h"
#include "game.h"
#include "led.h"
#include "settings.h"
#include "users.h"
#include "util.h"
#include "web_ui.h"
#include "wifi_service.h"

// Keypad.h defines generic macros (OPEN, CLOSED, ...); including it last
// keeps them out of every other header.
#include <Keypad.h>

namespace {

char keymap[KEYPAD_ROWS][KEYPAD_COLS] = {
    {'1', '2', '3', 'A'},
    {'4', '5', '6', 'B'},
    {'7', '8', '9', 'C'},
    {'*', '0', '#', 'D'},
};
byte rowPins[KEYPAD_ROWS] = {PIN_KEYPAD_ROW_1, PIN_KEYPAD_ROW_2, PIN_KEYPAD_ROW_3, PIN_KEYPAD_ROW_4};
byte colPins[KEYPAD_COLS] = {PIN_KEYPAD_COL_1, PIN_KEYPAD_COL_2, PIN_KEYPAD_COL_3, PIN_KEYPAD_COL_4};

Keypad keypad(makeKeymap(keymap), rowPins, colPins, KEYPAD_ROWS, KEYPAD_COLS);
Display display;
StatusLed led;
Buzzer buzzer;
UserStore users;
Settings settings;
WifiService wifi(settings);
Game game(display, led, buzzer, users);
WebUi web(users, settings, wifi);

bool restartPending = false;
uint32_t restartAtMs = 0;
uint32_t nextClockCheckMs = 0;

void showNetworkInfo(uint32_t durationMs) {
  if (wifi.connected()) {
    game.showNotice(messageScreen("Rede WiFi", wifi.ip(), String(WIFI_HOSTNAME) + ".local"),
                    durationMs);
  } else if (!settings.hasWifi()) {
    game.showNotice(messageScreen("Rede WiFi", "Sem WiFi", "Nao configurado", Icon::Error),
                    durationMs);
  } else {
    game.showNotice(messageScreen("Rede WiFi", "Sem WiFi", "Conectando..."), durationMs);
  }
}

void handleMenuAction(MenuAction action) {
  switch (action) {
    case MenuAction::Hotspot:
      wifi.startHotspot();
      game.showNotice(messageScreen("Hotspot", wifi.apSsid(), wifi.apIp()), HOTSPOT_INFO_MS);
      buzzer.play(Sound::Hotspot);
      break;
    case MenuAction::ShowIp:
      showNetworkInfo(MENU_INFO_MS);
      buzzer.play(Sound::ShowIp);
      break;
    case MenuAction::Restart:
      game.showBusy(messageScreen("Sistema", "Reiniciando..."));
      buzzer.play(Sound::Restart);
      restartPending = true;
      restartAtMs = millis() + 1000;
      break;
  }
}

void handleWifiEvents() {
  WifiService::Event event;
  while ((event = wifi.takeEvent()) != WifiService::Event::None) {
    if (event == WifiService::Event::Connected && game.isIdle()) {
      // A router reboot at night must not wake the house.
      if (!display.asleep()) buzzer.play(Sound::WifiConnected);
      showNetworkInfo(NOTICE_MS);
    }
  }
}

Sound soundFor(WebEvent event) {
  switch (event) {
    case WebEvent::UserAdded:
      return Sound::UserAdded;
    case WebEvent::UserUpdated:
      return Sound::UserUpdated;
    case WebEvent::UserRemoved:
      return Sound::UserRemoved;
    case WebEvent::WifiSaved:
      return Sound::WifiSaved;
    case WebEvent::Rejected:
      return Sound::Rejected;
    case WebEvent::Reboot:
      return Sound::Restart;
  }
  return Sound::Rejected;
}

bool inQuietHours(int hour) {
  if (DISPLAY_OFF_HOUR == DISPLAY_ON_HOUR) return false;
  if (DISPLAY_OFF_HOUR < DISPLAY_ON_HOUR) return hour >= DISPLAY_OFF_HOUR && hour < DISPLAY_ON_HOUR;
  return hour >= DISPLAY_OFF_HOUR || hour < DISPLAY_ON_HOUR;  // window crosses midnight
}

// Once a second: header clock, network icon and the night screen-off.
void updateDisplayStatus() {
  if (!timeReached(nextClockCheckMs)) return;
  nextClockCheckMs = millis() + 1000;

  display.setNetwork(wifi.apActive()    ? NetStatus::Hotspot
                     : wifi.connected() ? NetStatus::Online
                                        : NetStatus::Offline);

  // Before the first NTP sync the clock counts from 1970.
  const time_t now = time(nullptr);
  if (now < 1700000000) {
    display.setClock("");
    display.setAsleep(false);
    return;
  }
  struct tm local;
  localtime_r(&now, &local);
  char hhmm[6];
  snprintf(hhmm, sizeof(hhmm), "%02d:%02d", local.tm_hour, local.tm_min);
  display.setClock(hhmm);
  display.setAsleep(inQuietHours(local.tm_hour) && game.restingFor(DISPLAY_NIGHT_WAKE_MS));
}

// --- Keypad debug (KEYPAD_DEBUG in config.h) ------------------------------
// Line 1, per pin: '1' = free (follows the pull-up and the pull-down),
// 'L' = stuck LOW (short to GND, LED, bridge), 'H' = stuck HIGH (short to 3V3).
// Line 2: each pin driven LOW in turn; lists the other pins that follow it.
// Row-column pair = key closed. Row-row or column-column pair = short.
const char* const kDebugNames[] = {"R1", "R2", "R3", "R4", "C1", "C2", "C3", "C4", "G2"};
const uint8_t kDebugPins[] = {PIN_KEYPAD_ROW_1, PIN_KEYPAD_ROW_2, PIN_KEYPAD_ROW_3,
                              PIN_KEYPAD_ROW_4, PIN_KEYPAD_COL_1, PIN_KEYPAD_COL_2,
                              PIN_KEYPAD_COL_3, PIN_KEYPAD_COL_4, PIN_KEYPAD_DEBUG_EXTRA};
constexpr uint8_t kDebugCount = sizeof(kDebugPins);
uint32_t nextKeypadDebugMs = 0;

char pinState(uint8_t pin) {
  pinMode(pin, INPUT_PULLUP);
  delayMicroseconds(100);
  const int up = digitalRead(pin);
  pinMode(pin, INPUT_PULLDOWN);
  delayMicroseconds(100);
  const int down = digitalRead(pin);
  pinMode(pin, INPUT);
  if (up == HIGH && down == LOW) return '1';
  return up == LOW ? 'L' : 'H';
}

char keyFor(uint8_t a, uint8_t b) {  // indexes into kDebugPins
  if (a < 4 && b >= 4 && b < 8) return keymap[a][b - 4];
  if (b < 4 && a >= 4 && a < 8) return keymap[b][a - 4];
  return 0;
}

void printKeypadDebug() {
  if (!timeReached(nextKeypadDebugMs)) return;
  nextKeypadDebugMs = millis() + 500;

  String line = "[kp] estado:";
  char state[kDebugCount];
  for (uint8_t i = 0; i < kDebugCount; i++) {
    state[i] = pinState(kDebugPins[i]);
    line += ' ';
    line += kDebugNames[i];
    line += '=';
    line += state[i];
  }
  Serial.println(line);

  line = "[kp] ligacoes:";
  bool any = false;
  for (uint8_t i = 0; i < kDebugCount; i++) pinMode(kDebugPins[i], INPUT_PULLUP);
  // Pins stuck LOW or HIGH would look linked to everything; they are skipped.
  for (uint8_t i = 0; i < kDebugCount; i++) {
    if (state[i] != '1') continue;
    pinMode(kDebugPins[i], OUTPUT);
    digitalWrite(kDebugPins[i], LOW);
    delayMicroseconds(100);
    for (uint8_t j = i + 1; j < kDebugCount; j++) {
      if (state[j] != '1' || digitalRead(kDebugPins[j]) != LOW) continue;
      any = true;
      line += ' ';
      line += kDebugNames[i];
      line += '-';
      line += kDebugNames[j];
      const char key = keyFor(i, j);
      if (key) {
        line += "(tecla ";
        line += key;
        line += ')';
      } else {
        line += "(CURTO)";
      }
    }
    pinMode(kDebugPins[i], INPUT_PULLUP);
  }
  if (!any) line += " nenhuma";
  Serial.println(line);
  // Keypad::getKey() sets the pin modes it needs again on every scan.
}

}  // namespace

void setup() {
  Serial.begin(115200);
  Serial.println();
  Serial.println("[boot] Teclado v" FIRMWARE_VERSION);

  display.begin();  // also starts the I2C bus
  display.show(messageScreen("Teclado", "v" FIRMWARE_VERSION, "Iniciando..."));
  led.begin();
  buzzer.begin();
  randomSeed(esp_random());

  settings.begin();
  users.begin();
  wifi.begin();  // must run before web.begin(): it starts the TCP/IP stack
  configTzTime(TIME_ZONE, NTP_SERVER_1, NTP_SERVER_2);  // syncs in the background once online

  web.onOtaStart([]() {
    buzzer.stop();  // loop() stalls during the upload, so a note would never end
    display.setAsleep(false);
    game.showBusy(messageScreen("Firmware", "Atualizando...", "Nao desligue!"));
  });
  web.onOtaEnd([](bool success) {
    if (success) {
      game.showBusy(messageScreen("Firmware", "Atualizado!", "Reiniciando...", Icon::Ok));
      led.blink(LED_GREEN);
      buzzer.play(Sound::UpdateDone);
    } else {
      game.endBusy();
      led.blink(LED_RED);
      buzzer.play(Sound::UpdateFailed);
    }
  });
  web.onEvent([](WebEvent event) { buzzer.play(soundFor(event)); });
  web.begin();

  game.onMenuAction(handleMenuAction);
  game.begin();
  if (!settings.hasWifi()) showNetworkInfo(NOTICE_MS);
  buzzer.play(Sound::Ready);
}

void loop() {
  wifi.update();
  web.update();
  led.update();
  buzzer.update();
  game.update();
  handleWifiEvents();
  updateDisplayStatus();

  if (restartPending && timeReached(restartAtMs)) ESP.restart();

  if (KEYPAD_DEBUG) printKeypadDebug();

  const char key = keypad.getKey();
  if (KEYPAD_DEBUG && key != NO_KEY) Serial.printf("[kp] getKey: %c\n", key);
  if (key == NO_KEY) return;

  display.setAsleep(false);
  led.keyFlash();
  buzzer.play(Sound::Key);
  game.handleKey(key);
}
