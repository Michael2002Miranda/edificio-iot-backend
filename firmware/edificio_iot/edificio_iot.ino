/* =====================================================================
 *  EDIFICIO LOS ÁLAMOS · ESP32 DevKit (modo nube)
 * ---------------------------------------------------------------------
 *  El panel ya NO vive aquí: vive en la web (Vercel/Netlify) y habla
 *  con Supabase. Este ESP32:
 *    - Ejecuta la lógica local (RFID, alarma, luces, servo, LCD).
 *    - Escribe eventos y estados en Supabase.
 *    - Consulta la tabla comandos cada 3 s y los ejecuta.
 *    - Sigue funcionando sin internet (los eventos se encolan).
 *
 *  PINES
 *    MC-38 ......... GPIO 15 (LOW = cerrada)
 *    Buzzer ........ GPIO 25
 *    LCD ........... SDA 21 · SCL 22
 *    RC522 ......... SS 5 · SCK 18 · MISO 19 · MOSI 23 · RST 4 · 3.3 V
 *    Luces ......... 101 = 13 · 102 = 12 · 103 = 14
 *    Servo cochera . GPIO 26
 *
 *  LIBRERÍAS: MFRC522 · LiquidCrystal I2C · ESP32Servo
 *  Monitor serie: 115200
 * ===================================================================== */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <SPI.h>
#include <MFRC522.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>

// =====================================================================
//  1. CONFIGURACIÓN
// =====================================================================
const char* WIFI_SSID = "MIRANDA_2.4G";
const char* WIFI_PASS = "TU_CLAVE_WIFI";

const char* SUPABASE_URL = "https://rhaghiqzzwqhnrdkkufi.supabase.co";
const char* SUPABASE_KEY = "sb_publishable_2C-Qh87Cix4vxdzJrWHbKg_wE7gdvts";

const char* DEVICE_ID    = "esp32-casa";
const char* DEVICE_EMAIL = "dispositivo@casa.local";
const char* DEVICE_PASS  = "TU_CLAVE_DISPOSITIVO";

// Tarjetas autorizadas (funcionan sin internet)
const char* TARJETAS_OK[] = { "5BA96C06", "EDB5F006", "857B6D06" };
const int   NUM_TARJETAS  = sizeof(TARJETAS_OK) / sizeof(TARJETAS_OK[0]);

// Pines
const int PIN_REED   = 15;
const int PIN_BUZZER = 25;
const int PIN_SDA    = 21;
const int PIN_SCL    = 22;
const int PIN_SS     = 5;
const int PIN_RST    = 4;
const int PIN_SERVO  = 26;
const int PIN_LUCES[3] = { 13, 12, 14 };
const char* NOMBRES[3] = { "101", "102", "103" };

// Tiempos
const uint32_t MS_VENTANA  = 10000;
const uint32_t MS_ANTIRREB = 60;
const uint32_t MS_PITIDO   = 180;
const uint32_t MS_SILENCIO = 320;
const uint16_t ANG_CERRADO = 180;
const uint16_t ANG_ABIERTO = 90;
const bool LUCES_EN_ALARMA = true;

// =====================================================================
//  2. ESTADO
// =====================================================================
MFRC522           rfid(PIN_SS, PIN_RST);
Servo             servo;
LiquidCrystal_I2C *lcd = nullptr;
uint8_t lcdDir = 0;

bool     puertaCerrada  = true;
bool     alarmaActiva   = false;
bool     alarmaArmada   = true;
bool     ventanaActiva  = false;
uint32_t ventanaHasta   = 0;
bool     cocheraAbierta = false;
bool     luz[3]         = { false, false, false };
bool     luzPrevia[3]   = { false, false, false };

uint32_t tCambio  = 0;
uint32_t tPitido  = 0;
uint32_t tBeepFin = 0;
bool     buzzerOn = false;

String   ultimaTarjeta = "";
bool     ultimaOk = false;

char lineaAct1[17] = "";
char lineaAct2[17] = "";

// Nube
String   sbToken = "";
uint32_t sbExp   = 0;
uint32_t tNube   = 0;
uint32_t tSBRetry = 0;
uint32_t tPoll   = 0;
uint32_t tLatido = 0;

#define MAX_COLA 20
String colaNube[MAX_COLA];
int    colaN = 0;

// =====================================================================
//  3. LCD
// =====================================================================
uint8_t buscarLCD() {
  const uint8_t candidatas[] = { 0x27, 0x3F, 0x20, 0x38 };
  for (uint8_t i = 0; i < 4; i++) {
    Wire.beginTransmission(candidatas[i]);
    if (Wire.endTransmission() == 0) return candidatas[i];
  }
  return 0;
}

void escribirLCD(const char* l1, const char* l2) {
  char a[17], b[17];
  snprintf(a, sizeof(a), "%-16.16s", l1);
  snprintf(b, sizeof(b), "%-16.16s", l2);
  if (strcmp(a, lineaAct1) == 0 && strcmp(b, lineaAct2) == 0) return;
  strcpy(lineaAct1, a);
  strcpy(lineaAct2, b);
  if (!lcd) return;
  lcd->setCursor(0, 0); lcd->print(lineaAct1);
  lcd->setCursor(0, 1); lcd->print(lineaAct2);
}

void pantallaIdle() {
  if (alarmaActiva)        escribirLCD("ALERTA INTRUSION", "Puerta abierta");
  else if (!puertaCerrada) escribirLCD("Puerta ABIERTA", "Cierrala");
  else {
    char l2[17];
    snprintf(l2, sizeof(l2), "WiFi: %s", (WiFi.status() == WL_CONNECTED) ? "OK" : "SIN RED");
    escribirLCD("Edificio Alamos", l2);
  }
}

// =====================================================================
//  4. UTILIDADES
// =====================================================================
String uidHex(byte *buffer, byte size) {
  String s;
  for (byte i = 0; i < size; i++) {
    if (buffer[i] < 0x10) s += "0";
    s += String(buffer[i], HEX);
  }
  s.toUpperCase();
  return s;
}

bool autorizada(const String& uid) {
  for (int i = 0; i < NUM_TARJETAS; i++)
    if (uid == TARJETAS_OK[i]) return true;
  return false;
}

void beep(uint16_t ms) {
  if (alarmaActiva) return;
  digitalWrite(PIN_BUZZER, HIGH);
  tBeepFin = millis() + ms;
}

void atenderBuzzer() {
  if (alarmaActiva) {
    if (millis() - tPitido >= (buzzerOn ? MS_PITIDO : MS_SILENCIO)) {
      buzzerOn = !buzzerOn;
      digitalWrite(PIN_BUZZER, buzzerOn ? HIGH : LOW);
      tPitido = millis();
    }
    return;
  }
  if (tBeepFin && (int32_t)(millis() - tBeepFin) >= 0) {
    tBeepFin = 0;
    digitalWrite(PIN_BUZZER, LOW);
  }
}

void aplicarLuz(int i, bool on) {
  if (i < 0 || i > 2) return;
  luz[i] = on;
  digitalWrite(PIN_LUCES[i], on ? HIGH : LOW);
}

void todasLuces(bool on) {
  for (int i = 0; i < 3; i++) aplicarLuz(i, on);
}

// =====================================================================
//  5. NUBE
// =====================================================================
bool sbLogin() {
  WiFiClientSecure c; c.setInsecure();
  HTTPClient h;
  String url = String(SUPABASE_URL) + "/auth/v1/token?grant_type=password";
  if (!h.begin(c, url)) return false;
  h.setTimeout(6000);
  h.addHeader("apikey", SUPABASE_KEY);
  h.addHeader("Content-Type", "application/json");

  String body = String("{\"email\":\"") + DEVICE_EMAIL +
                "\",\"password\":\"" + DEVICE_PASS + "\"}";
  int code = h.POST(body);
  String resp = h.getString();
  h.end();
  if (code != 200) {
    Serial.printf("[SB] login %d\n", code);
    return false;
  }

  int p = resp.indexOf("\"access_token\":\"");
  if (p < 0) return false;
  p += 16;
  int f = resp.indexOf('"', p);
  sbToken = resp.substring(p, f);
  sbExp = millis() + 3000UL * 1000UL;
  Serial.println("[SB] conectado");
  return true;
}

int sbRequest(const char* metodo, const String& ruta, const String& body) {
  if (sbToken.length() == 0) return -1;
  WiFiClientSecure c; c.setInsecure();
  HTTPClient h;
  if (!h.begin(c, String(SUPABASE_URL) + ruta)) return -1;
  h.setTimeout(5000);
  h.addHeader("apikey", SUPABASE_KEY);
  h.addHeader("Authorization", "Bearer " + sbToken);
  h.addHeader("Content-Type", "application/json");
  h.addHeader("Prefer", "return=minimal");

  int code;
  if (!strcmp(metodo, "GET")) code = h.GET();
  else if (!strcmp(metodo, "PATCH")) code = h.PATCH(body);
  else code = h.POST(body);

  h.end();
  if (code == 401) sbToken = "";
  return code;
}

void encolar(const String& tipo, const String& detalle, const String& uid) {
  if (colaN >= MAX_COLA) {
    for (int i = 1; i < MAX_COLA; i++) colaNube[i - 1] = colaNube[i];
    colaN = MAX_COLA - 1;
  }
  String j = String("{\"dispositivo_id\":\"") + DEVICE_ID + "\",\"tipo\":\"" + tipo +
             "\",\"detalle\":\"" + detalle + "\"";
  if (uid.length()) j += ",\"uid\":\"" + uid + "\"";
  j += "}";
  colaNube[colaN++] = j;
  Serial.printf("[EV] %s | %s\n", tipo.c_str(), detalle.c_str());
}

void encolar(const String& tipo, const String& detalle) {
  encolar(tipo, detalle, "");
}

void enviarEstado(const String& ruta, const String& body) {
  sbRequest("PATCH", ruta, body);
}

void latido() {
  sbRequest("POST", "/rest/v1/rpc/latido",
            String("{\"p_dispositivo\":\"") + DEVICE_ID + "\",\"p_version\":\"2.0\"}");
}

void ejecutarComando(const String& acc) {
  Serial.printf("[CMD] %s\n", acc.c_str());

  if (acc.startsWith("luz|")) {
    int p1 = acc.indexOf('|');
    int p2 = acc.indexOf('|', p1 + 1);
    String id = acc.substring(p1 + 1, p2);
    bool on = acc.substring(p2 + 1) == "1";
    int i = (id == "101") ? 0 : (id == "102") ? 1 : 2;
    aplicarLuz(i, on);
    enviarEstado("/rest/v1/iluminacion?departamento_id=eq." + id,
                 String("{\"encendido\":") + (on ? "true" : "false") + ",\"origen\":\"remoto\"}");
    encolar("LUZ", id + (on ? " encendida" : " apagada"));
    return;
  }

  if (acc.startsWith("todas|")) {
    bool on = acc.substring(6) == "1";
    todasLuces(on);
    for (int i = 0; i < 3; i++)
      enviarEstado("/rest/v1/iluminacion?departamento_id=eq." + String(NOMBRES[i]),
                   String("{\"encendido\":") + (on ? "true" : "false") + ",\"origen\":\"remoto\"}");
    encolar("LUZ", on ? "todas encendidas" : "todas apagadas");
    return;
  }

  if (acc == "cochera|abrir" || acc == "cochera|cerrar") {
    bool abrir = acc.endsWith("abrir");
    cocheraAbierta = abrir;
    servo.write(abrir ? ANG_ABIERTO : ANG_CERRADO);
    enviarEstado("/rest/v1/cochera?id=eq.1", String("{\"abierta\":") + (abrir ? "true" : "false") + "}");
    encolar("COCHERA", abrir ? "abierta" : "cerrada");
    // La LCD es de la puerta: la cochera solo se ve en el panel.
    return;
  }

  if (acc == "puerta|abrir") {
    ventanaActiva = true;
    ventanaHasta = millis() + MS_VENTANA;
    escribirLCD("REMOTO", "Puerta libre 10 s");
    encolar("REMOTO", "desbloqueo remoto 10 s");
    return;
  }

  if (acc.startsWith("alarma|")) {
    alarmaArmada = acc.substring(7) == "1";
    if (!alarmaArmada) detenerAlarma();
    enviarEstado("/rest/v1/sistema?id=eq.1",
                 String("{\"alarma_armada\":") + (alarmaArmada ? "true" : "false") + "}");
    encolar("SISTEMA", alarmaArmada ? "alarma armada" : "alarma desarmada");
    return;
  }
}

void procesarNube() {
  if (WiFi.status() != WL_CONNECTED) return;

  if (sbToken.length() == 0 || (int32_t)(millis() - sbExp) >= 0) {
    if (millis() - tSBRetry < 30000) return;
    tSBRetry = millis();
    if (!sbLogin()) return;
  }

  if (colaN > 0) {
    int code = sbRequest("POST", "/rest/v1/eventos", colaNube[0]);
    if (code >= 200 && code < 300) {
      for (int i = 1; i < colaN; i++) colaNube[i - 1] = colaNube[i];
      colaN--;
      tNube = millis();
    }
    return;
  }

  if (millis() - tPoll > 3000) {
    tPoll = millis();
    WiFiClientSecure c; c.setInsecure();
    HTTPClient h;
    String url = String(SUPABASE_URL) +
                 "/rest/v1/comandos?select=id,accion&dispositivo_id=eq." + DEVICE_ID +
                 "&estado=eq.pendiente&order=id.asc&limit=1";
    if (h.begin(c, url)) {
      h.setTimeout(5000);
      h.addHeader("apikey", SUPABASE_KEY);
      h.addHeader("Authorization", "Bearer " + sbToken);
      int code = h.GET();
      String resp = h.getString();
      h.end();

      if (code >= 200 && code < 300 && resp.startsWith("[")) {
        int p = resp.indexOf("\"id\":");
        int a = resp.indexOf("\"accion\":\"");
        if (p > 0 && a > 0) {
          long id = resp.substring(p + 5).toInt();
          String acc = resp.substring(a + 10, resp.indexOf('"', a + 10));
          ejecutarComando(acc);
          sbRequest("PATCH", "/rest/v1/comandos?id=eq." + String(id), "{\"estado\":\"ejecutado\"}");
        }
      }
    }
  }

  if (millis() - tLatido > 60000) {
    tLatido = millis();
    latido();
  }
}

// =====================================================================
//  6. ALARMA
// =====================================================================
void iniciarAlarma(const char* motivo) {
  if (!alarmaArmada) {
    encolar("PUERTA", "abierta (alarma desarmada)");
    return;
  }
  if (alarmaActiva) return;

  alarmaActiva = true;
  tPitido = millis();
  for (int i = 0; i < 3; i++) luzPrevia[i] = luz[i];
  if (LUCES_EN_ALARMA) todasLuces(true);

  escribirLCD("ALERTA INTRUSION", "Puerta abierta");
  encolar("ALARMA", motivo);
  sbRequest("POST", "/rest/v1/alarmas",
            String("{\"dispositivo_id\":\"") + DEVICE_ID +
            "\",\"tipo\":\"intrusion\",\"mensaje\":\"" + motivo + "\"}");
}

void detenerAlarma() {
  if (!alarmaActiva) return;
  alarmaActiva = false;
  buzzerOn = false;
  digitalWrite(PIN_BUZZER, LOW);
  if (LUCES_EN_ALARMA)
    for (int i = 0; i < 3; i++) aplicarLuz(i, luzPrevia[i]);
  encolar("SISTEMA", "alarma detenida");
  sbRequest("PATCH", "/rest/v1/alarmas?activa=eq.true", "{\"activa\":false}");
}

// =====================================================================
//  7. SENSOR Y ACCESO
// =====================================================================
void vigilarPuerta() {
  bool cerrada = (digitalRead(PIN_REED) == LOW);

  if (!cerrada && puertaCerrada) {
    if (tCambio == 0) tCambio = millis();
    if (millis() - tCambio < MS_ANTIRREB) return;
    tCambio = 0;
    puertaCerrada = false;

    bool dentro = ventanaActiva && (int32_t)(millis() - ventanaHasta) < 0;
    if (dentro) {
      ventanaActiva = false;
      encolar("PUERTA", "abierta autorizada");
      escribirLCD("BIENVENIDO", "Puerta abierta");
    } else {
      iniciarAlarma("apertura sin tarjeta");
    }
    enviarEstado("/rest/v1/puerta?id=eq.1", "{\"abierta\":true}");
    pantallaIdle();
  } else if (cerrada && !puertaCerrada) {
    if (tCambio == 0) tCambio = millis();
    if (millis() - tCambio < MS_ANTIRREB) return;
    tCambio = 0;
    puertaCerrada = true;
    ventanaActiva = false;
    detenerAlarma();
    encolar("PUERTA", "cerrada");
    enviarEstado("/rest/v1/puerta?id=eq.1", "{\"abierta\":false}");
    pantallaIdle();
  } else {
    tCambio = 0;
  }
}

void leerTarjeta() {
  if (!rfid.PICC_IsNewCardPresent()) return;
  if (!rfid.PICC_ReadCardSerial())   return;

  String uid = uidHex(rfid.uid.uidByte, rfid.uid.size);
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();

  static String ultimoUid = "";
  static uint32_t ultimoMs = 0;
  if (uid == ultimoUid && millis() - ultimoMs < 2500) return;
  ultimoUid = uid;
  ultimoMs = millis();

  bool ok = autorizada(uid);
  ultimaTarjeta = uid;
  ultimaOk = ok;

  if (ok) {
    ventanaActiva = true;
    ventanaHasta = millis() + MS_VENTANA;
    escribirLCD("ACCESO PERMITIDO", uid.c_str());
    beep(90);
    encolar("ACCESO OK", "tarjeta autorizada", uid);
  } else {
    ventanaActiva = false;
    escribirLCD("ACCESO DENEGADO", uid.c_str());
    beep(150);
    encolar("ACCESO DENEG", "tarjeta no registrada", uid);
  }
}

// =====================================================================
//  8. SETUP Y LOOP
// =====================================================================
void setup() {
  Serial.begin(115200);
  delay(300);

  pinMode(PIN_REED, INPUT_PULLUP);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  for (int i = 0; i < 3; i++) {
    pinMode(PIN_LUCES[i], OUTPUT);
    digitalWrite(PIN_LUCES[i], LOW);
  }

  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  servo.attach(PIN_SERVO, 500, 2400);
  servo.write(ANG_CERRADO);

  Wire.begin(PIN_SDA, PIN_SCL);
  lcdDir = buscarLCD();
  if (lcdDir) {
    lcd = new LiquidCrystal_I2C(lcdDir, 16, 2);
    lcd->init();
    lcd->backlight();
    lcd->clear();
  }

  SPI.begin();
  rfid.PCD_Init();
  puertaCerrada = (digitalRead(PIN_REED) == LOW);

  Serial.println();
  Serial.println("=== EDIFICIO LOS ALAMOS · NODO ===");
  Serial.printf("RC522 0x%02X\n", rfid.PCD_ReadRegister(MFRC522::VersionReg));

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  pantallaIdle();
  encolar("SISTEMA", "nodo iniciado");
}

void loop() {
  static uint32_t tWifi = 0;
  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - tWifi > 10000) { tWifi = millis(); WiFi.reconnect(); }
  }

  leerTarjeta();
  vigilarPuerta();
  atenderBuzzer();

  if (ventanaActiva && (int32_t)(millis() - ventanaHasta) >= 0) {
    ventanaActiva = false;
    encolar("SISTEMA", "ventana de acceso vencida");
  }

  if (millis() - tNube > 900) {
    tNube = millis();
    procesarNube();
  }

  static uint32_t tPantalla = 0;
  if (millis() - tPantalla > 2500) {
    tPantalla = millis();
    pantallaIdle();
  }

  delay(2);
}