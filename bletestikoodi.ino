#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Wire.h>
#include "SSD1306Wire.h"   // Asenna ESP8266/ESP32 OLED driver for SSD1306 displays
#include <ArduinoJson.h>

// ==== UUTTA: NVS + BLE (NimBLE) ====
#include <Preferences.h>
#include <NimBLEDevice.h>

// ----------------- Moottori (DM430) -----------------
#define STEP_PIN 25
#define DIR_PIN  26
#define ENA_PIN  27

// Nopeussäätö: mitä pienempi arvo, sitä nopeammin moottori pyörii
// esim. 1000 = hidas, 200 = nopea
volatile uint32_t STEP_DELAY_US = 1000;  

// Sisäinen tila ei-blokkaavaan pulssigenerointiin
volatile bool motorRunning = false; // 
volatile bool pulHigh = false;
unsigned long motorStopAt = 0;          // millis()-pohjainen aikakatkaisu
unsigned long nextEdgeAtUs = 0;         // micros()-hetki, jolloin vaihdetaan PUL-tilaa

#define RESET_PIN 0  // BOOT-nappi monissa ESP32 devkiteissä

// --- BOOT-painike (GPIO0) ---
const uint16_t SHORT_PRESS_MIN_MS = 80;
const uint32_t LONG_PRESS_MS      = 3000;
bool btnPrevHigh = true;
unsigned long btnDownAt = 0;

#define USE_FALLBACK_WIFI 0  // 1 = käytä kovakoodattua, 0 = ei





// ---------e Eteenpäin-julistukst, jotta kutsut toimivat riippumatta sijainnista ----------
void startProvisioning();
void stopProvisioning();
void setLed(bool on);
void connectWifi();
void performFactoryReset();
void updateDisplay(const String& ipText = "");
void publishState();

// ----------------- OLED -----------------
SSD1306Wire display(0x3C, 21, 22);  // ADDRESS, SDA, SCL

// ----------------- Verkko/MQTT -----------------
// (Näitä käytetään vain jos NVS:stä ei löydy ja provisiointia ei käytetä)

#ifndef LED_BUILTIN
#define LED_BUILTIN 2
#endif
const int LED_PIN = LED_BUILTIN;
bool ledOn = false;

WiFiClientSecure net; // TLS-yhteysobjekti
PubSubClient mqtt(net); // MQTT-asiakas käyttäen yllä olevaa TLS-yhteyttä

// MQTT-viestikanavat (topicit)
String tCmd   = String("devices/") + DEVICE_ID + "/cmd";
String tState = String("devices/") + DEVICE_ID + "/state";

// ----------------- UI -----------------
void updateDisplay(const String& ipText) {
  display.clear();
  display.setTextAlignment(TEXT_ALIGN_LEFT);

  display.setFont(ArialMT_Plain_10);
  display.drawString(0, 0,  "ESP32 Controller");

  String ip = ipText.length() ? ipText : WiFi.localIP().toString();
  display.drawString(0, 12, "IP:   " + ip);

  String ssid = WiFi.SSID();
  display.drawString(0, 24, "SSID: " + ssid);

  display.drawString(0, 36, String("LED: ") + (ledOn ? "ON" : "OFF"));
  display.drawString(0, 48, String("MQTT: ") + (mqtt.connected() ? "ON" : "OFF")
                           + String("  MTR: ") + (motorRunning ? "RUN" : "OFF"));

  display.display();
}

// ----------------- LED -----------------
void setLed(bool on) {
  ledOn = on;
  digitalWrite(LED_PIN, on ? HIGH : LOW);
  updateDisplay("");
}

// ----------------- Moottori -----------------



void motorInit() {
  pinMode(STEP_PIN, OUTPUT);
  pinMode(DIR_PIN,  OUTPUT);
  pinMode(ENA_PIN,  OUTPUT);

  // Suunta eteenpäin aluksi
  digitalWrite(DIR_PIN, LOW);

  // Enable = päällä → useimmissa DM430-kytkennöissä ENA- LOW = enable
  // (vaihda HIGH, jos sinun driverissasi logiikka on päinvastainen)
  digitalWrite(ENA_PIN, LOW);

  // Pulssi aluksi LOW
  digitalWrite(STEP_PIN, LOW);
  pulHigh = false;
  motorRunning = false;
  motorStopAt = 0;
  nextEdgeAtUs = micros();
}
void motorSetDir(bool forward) {
  digitalWrite(DIR_PIN, forward ? LOW : HIGH); // säädä tarvittaessa napaisuus
}

// Käynnistä moottori määräajaksi (ms). Jos haluat “jatkuvan” ajon, anna iso ms.
void motorStartMs(unsigned long ms) {
  motorRunning = true;
  motorStopAt = millis() + ms;
  // Aloita PUL-muutos heti
  nextEdgeAtUs = micros();
  updateDisplay("");
}
// Pysäytä heti
void motorStop() {
  motorRunning = false;
  digitalWrite(STEP_PIN, LOW);
  pulHigh = false;
  updateDisplay("");
}
// Ei-blokkaava askellus: kutsu loop():ssa
void motorLoop() {
  // Aikakatkaisu
  if (motorRunning && (long)(millis() - motorStopAt) >= 0) {
    motorStop();
    return;
  }
  if (!motorRunning) return;

  unsigned long now = micros();
  if ((long)(now - nextEdgeAtUs) >= 0) {
    // Vaihda PUL-tila
    pulHigh = !pulHigh;
    digitalWrite(STEP_PIN, pulHigh ? HIGH : LOW);

    if (pulHigh) {
      // PUL leveys: väh. ~2 µs → käytetään 5 µs
      nextEdgeAtUs = now + 5;
    } else {
      // Alataso = askelväli
      nextEdgeAtUs = now + STEP_DELAY_US;
    }
  }
}




// ----------------- Tilaviestien julkaisu (state) -----------------
void publishState() {
  StaticJsonDocument<256> doc;
  doc["online"]  = true;
  doc["ip"]      = WiFi.localIP().toString();
  doc["ssid"]    = WiFi.SSID();
  doc["led"]     = ledOn ? "on" : "off";
  doc["running"] = motorRunning;

  char buf[256];
  size_t n = serializeJson(doc, buf, sizeof(buf));

  bool ok = mqtt.publish(tState.c_str(), (const uint8_t*)buf, n, true);
  Serial.print(F("publish state -> ")); Serial.print(buf); Serial.print(" | ok="); Serial.println(ok);
}

// ----------------- MQTT: saapuvat komennot -----------------
void onMessage(char* topic, byte* payload, unsigned int len) {
  Serial.print(F("[MQTT IN] ")); Serial.write(topic); Serial.print(" : ");

  StaticJsonDocument<256> doc;
  DeserializationError err = deserializeJson(doc, payload, len);
  if (err) {
    Serial.print(F("JSON error: ")); Serial.println(err.c_str());
    return;
  }
  serializeJson(doc, Serial); Serial.println();

  if (doc.containsKey("led")) {
    const char* s = doc["led"];
    if (s) {
      if (strcmp(s, "on") == 0)  setLed(true);
      if (strcmp(s, "off") == 0) setLed(false);
    }
  }

  if (doc.containsKey("motorMs")) {
    int ms = doc["motorMs"] | 5000;
    const char* d = doc["dir"] | "fwd";
    motorSetDir(strcmp(d, "rev") == 0 ? false : true);
    motorStartMs(ms > 0 ? (unsigned)ms : 5000);
  }

  publishState();
}

// ----------------- NVS + BLE provisiointi -----------------
Preferences prefs;
static const char* NVS_NS = "wifi";

String cfgSsid, cfgPass;

void clearWifiCreds() {
  prefs.begin(NVS_NS, false);
  prefs.remove("ssid");
  prefs.remove("pass");
  prefs.end();
  cfgSsid = "";
  cfgPass = "";
}

void loadWifiCreds() {
  prefs.begin(NVS_NS, true);
  cfgSsid = prefs.getString("ssid", "");
  cfgPass = prefs.getString("pass", "");
  prefs.end();
}

void saveWifiCreds(const String& ssid, const String& pass) {
  prefs.begin(NVS_NS, false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
  cfgSsid = ssid; cfgPass = pass;
}

// BLE UUID:t (määritelty omiksi, vapaat käyttää)
#define PROV_SERVICE_UUID "cb0f3a50-5b7d-11ee-8c99-0242ac120002"
#define PROV_RX_UUID      "cb0f3d56-5b7d-11ee-8c99-0242ac120002" // write
#define PROV_TX_UUID      "cb0f3f7a-5b7d-11ee-8c99-0242ac120002" // notify

NimBLEServer* bleServer = nullptr;
NimBLECharacteristic* chRx = nullptr;
NimBLECharacteristic* chTx = nullptr;

volatile bool provPending = false;
String provSsid, provPass;
bool provisioningMode = false;

// Lisätyt BLE-tilamuuttujat:
bool bleInited = false;
NimBLEAdvertising* adv = nullptr;

void notifyProvisionResult(bool ok, const String& msg) {
  if (!chTx) return;
  StaticJsonDocument<160> d;
  d["ok"] = ok;
  if (ok) d["ip"] = WiFi.localIP().toString();
  else    d["error"] = msg;
  char buf[160];
  size_t n = serializeJson(d, buf, sizeof(buf));
  chTx->setValue((uint8_t*)buf, n);
  chTx->notify();
}

class ProvCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo& /*connInfo*/) override {
    auto v = c->getValue();           // NimBLEAttValue (std::string-yhteensopiva)
    if (v.length() == 0) return;

    StaticJsonDocument<256> doc;
    DeserializationError err = deserializeJson(doc, v.data(), v.length());
    Serial.printf("Prov write len=%u\n", (unsigned)v.length());
    if (err) {
      Serial.printf("Prov JSON error: %s\n", err.c_str());
      return;
    }
    const char* ssid = doc["ssid"] | "";
    const char* pass = doc["pass"] | "";
    const char* code = doc["code"] | "";

    if (!ssid[0]) { notifyProvisionResult(false, "ssid missing"); return; }
    if (!code[0]) { notifyProvisionResult(false, "deviceCode missing"); return; }

    // Kovennus: varmista että koodi vastaa tätä laitetta
    if (strcmp(code, DEVICE_ID) != 0) {
      notifyProvisionResult(false, "deviceCode mismatch");
      return; // älä tallenna/älä yhdistä
    }

    provSsid = String(ssid);
    provPass = String(pass);
    provPending = true;  // käsitellään loop():ssa
  }
};

void bleInitOnce() {
  if (bleInited) return;

  // 1) Nimi muotoa "ESP32-Setup dev-001"
  std::string devName = std::string("ESP32-Setup ") + DEVICE_ID;
  NimBLEDevice::init(devName.c_str());
  NimBLEDevice::setDeviceName(devName.c_str());

  // 2) Serveri + service + karakteristikat
  bleServer = NimBLEDevice::createServer();
  NimBLEService* svc = bleServer->createService(PROV_SERVICE_UUID);

  chRx = svc->createCharacteristic(PROV_RX_UUID,
           NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  chTx = svc->createCharacteristic(PROV_TX_UUID,
           NIMBLE_PROPERTY::NOTIFY);
  chRx->setCallbacks(new ProvCallbacks());
  svc->start();

  // 3) Mainostus + service UUID
  adv = NimBLEDevice::getAdvertising();
  adv->addServiceUUID(svc->getUUID());

  // 4) Työnnä nimi SCAN RESPONSE -pakettiin tämän kirjastoversion tavalla
  //    (setScanResponse(true) puuttuu, joten käytetään "AdvertisementData" -olioita)
  NimBLEAdvertisementData advData;
  // Liput: yleinen löydettävyys, ei BR/EDR
  advData.setFlags(0x06);

  NimBLEAdvertisementData scanData;
  scanData.setName(devName);                  // <- Nimi menee scan responseen

  adv->setAdvertisementData(advData);
  adv->setScanResponseData(scanData);

  // (valinnainen) nosta tehoa:
  // NimBLEDevice::setPower(ESP_PWR_LVL_P9);

  bleInited = true;
}


void startProvisioning() {
  bleInitOnce();
  provisioningMode = true;
  if (adv) adv->start();                        // (re)start advertising
  Serial.println("BLE provisioning started");
  display.clear();
  display.drawString(0, 12, "BLE setup mode");
  display.drawString(0, 24, String("Name: ESP32-Setup ") + DEVICE_ID);
  display.display();
}

void stopProvisioning() {
  if (!bleInited) return;
  provisioningMode = false;
  NimBLEDevice::stopAdvertising();     // ei deinit
  Serial.println("BLE provisioning stopped");
}

// ----------------- WiFi -----------------
void wifiStopAndBegin(const String& ssid, const String& pass) {
  // pysäytä radio kunnolla ennen uutta begin()
  WiFi.disconnect(true, true);
  WiFi.mode(WIFI_OFF);
  delay(300);
  WiFi.mode(WIFI_STA);
  // WiFi.persistent(false); // jos et halua Arduino-ytimen kirjoittavan omaan NVS:ään

  WiFi.begin(ssid.c_str(), pass.c_str());

  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries++ < 120) { // ~60s
    delay(500);
  }
}

// ----------------- WiFi/MQTT connect -----------------
void connectWifi(const String& ssid, const String& pass) {
  if (WiFi.status() == WL_CONNECTED) return;

  Serial.print(F("Connecting WiFi to ")); Serial.println(ssid);
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());

  int tries = 0;
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
    if (++tries > 120) { Serial.println(F("\nWiFi timeout")); break; }
  }
  Serial.println();
  Serial.print(F("WiFi status=")); Serial.println(WiFi.status());
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print(F("WiFi OK, IP=")); Serial.println(WiFi.localIP());
    updateDisplay(WiFi.localIP().toString());
  }
}

void connectWifi() {
  if (cfgSsid.length()) {
    connectWifi(cfgSsid, cfgPass);   // vain NVS-tunnukset
  }
  // EI kovakoodattua fallbackia tähän
}

// ----------------- MQTT-yhteyden pystytys -----------------
bool setupMqttOnce() {
  net.setInsecure(); // Kehitykseen OK. Tuotannossa käytä brokerin juuriserttiä: setCACert(ROOT_CA)
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMessage);

  StaticJsonDocument<64> lwt;
  lwt["online"] = false;
  char lwtBuf[64]; size_t lwtLen = serializeJson(lwt, lwtBuf, sizeof(lwtBuf));

  String clientId = String("esp32-") + DEVICE_ID;

  bool ok = mqtt.connect(clientId.c_str(),
                         MQTT_USER, MQTT_PASS,
                         tState.c_str(), 1, true, lwtBuf);
  if (ok) {
    Serial.println(F("MQTT connected ✅"));
    mqtt.subscribe(tCmd.c_str(), 1);
    publishState();
    updateDisplay("");
  } else {
    Serial.print(F("MQTT connect FAILED, state=")); Serial.println(mqtt.state());
  }
  return ok;
}

unsigned long nextMqttTry = 0;
unsigned long backoffMs = 1000;

// ----------------- Tehdasnollaus + lyhyt painallus -----------------
void performFactoryReset() {
  display.clear();
  display.drawString(0, 12, "Factory reset...");
  display.drawString(0, 24, "Wi-Fi cleared");
  display.drawString(0, 36, "BLE setup starting");
  display.display();

  clearWifiCreds();
  WiFi.disconnect(true, true);       // irti verkosta ja unohda credut
  WiFi.mode(WIFI_OFF);
  delay(300);

  if (mqtt.connected()) mqtt.disconnect();

  startProvisioning();               // BLE-setup päälle
  setLed(true); delay(120); setLed(false);
}

void enterProvisioningShort() {
  // Stop MQTT attempts and WiFi cleanly, sitten BLE-mainostus päälle
  if (mqtt.connected()) mqtt.disconnect();
  WiFi.disconnect(true, true);
  WiFi.mode(WIFI_OFF);
  delay(300);
  startProvisioning();                 // voi lähettää uudet credut
  setLed(true); delay(120); setLed(false);
}

// ----------------- setup / loop -----------------
void setup() {
  Serial.begin(115200);

  display.init();
  display.clear();
  display.setTextAlignment(TEXT_ALIGN_LEFT);
  display.drawString(0, 0,  "Booting...");
  display.drawString(0, 12, "Connecting WiFi...");
  display.display();

  pinMode(LED_PIN, OUTPUT);
  setLed(false);

  pinMode(RESET_PIN, INPUT_PULLUP);   // BOOT luetaan ajon aikana

  Serial.println(F("\nBooting..."));

  // 1) Lataa aiemmat Wi-Fi-tiedot (NVS) ja yritä niillä
  loadWifiCreds();
  connectWifi();                      // wrapper: vain NVS, EI kovakoodia

  // 2) Jos ei kytkeydy nopeasti → käynnistä BLE-provisiointi
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 3000) {
    delay(10);
  }
  if (WiFi.status() != WL_CONNECTED) {
    startProvisioning();
  } else {
    updateDisplay(WiFi.localIP().toString());
  }

  motorInit();
}

void loop() {
  // ---- BOOT: lyhyt/pitkä painallus edge-tunnistuksella ----
  int b = digitalRead(RESET_PIN);             // LOW = painettu
  bool isHigh = (b == HIGH);

  if (!isHigh && btnPrevHigh) {
    // painalluksen aloitus
    btnDownAt = millis();
  }
  if (isHigh && !btnPrevHigh) {
    // vapautus -> päättele kesto
    unsigned long held = millis() - btnDownAt;
    if (held >= LONG_PRESS_MS) {
      performFactoryReset();                  // pyyhkii NVS + käynnistää BLE
    } else if (held >= SHORT_PRESS_MIN_MS) {
      enterProvisioningShort();               // ei pyyhi NVS:ää, BLE päälle
    }
  }
  btnPrevHigh = isHigh;

  // ---- Käsittele BLE-provision pyyntö (RN lähetti ssid/pass) ----
  if (provPending) {
    provPending = false;

    // Kokeile yhteyttä ensin tallentamatta
    wifiStopAndBegin(provSsid, provPass);

    if (WiFi.status() == WL_CONNECTED) {
      saveWifiCreds(provSsid, provPass);  // persistoi vain jos toimii
      notifyProvisionResult(true, "");
      stopProvisioning();                 // BLE pois
      publishState();
      updateDisplay("");
    } else {
      notifyProvisionResult(false, "WiFi connect failed");
      // jätetään BLE päälle -> voi yrittää uudelleen
    }
  }

  // ---- Ylläpidä yhteyksiä ----
  if (WiFi.status() == WL_CONNECTED) {
    // MQTT backoff
    if (!mqtt.connected()) {
      if (millis() >= nextMqttTry) {
        if (setupMqttOnce()) backoffMs = 1000;
        else                 backoffMs = min(backoffMs * 2, 30000UL);
        nextMqttTry = millis() + backoffMs;
        updateDisplay("");
      }
    } else {
      mqtt.loop();
    }
  } else {
    // Ei WiFiä: anna BLE:n jatkaa, pidä loop hengissä
    delay(10);
  }

  // ---- Moottorin aikakatkaisu ----
  motorLoop();
}


