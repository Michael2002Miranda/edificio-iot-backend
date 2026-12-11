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
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>

// =====================================================================
//  1. CONFIGURACIÓN
// =====================================================================
const char* WIFI_SSID = "iPhone de Michael";
const char* WIFI_PASS = "michael2002";

const char* SUPABASE_URL = "https://rhaghiqzzwqhnrdkkufi.supabase.co";
const char* SUPABASE_KEY = "sb_publishable_2C-Qh87Cix4vxdzJrWHbKg_wE7gdvts";

const char* DEVICE_ID    = "esp32-casa";
const char* DEVICE_EMAIL = "dispositivo@casa.local";
const char* DEVICE_PASS  = "edificioiot2026";

// Llaveros autorizados: cada uno pertenece a un piso (funcionan sin internet)
struct Tarjeta { const char* uid; const char* piso; };
const Tarjeta TARJETAS_OK[] = {
  { "5BA96C06", "101" },
  { "EDB5F006", "102" },
  { "857B6D06", "103" },
};
const int NUM_TARJETAS = sizeof(TARJETAS_OK) / sizeof(TARJETAS_OK[0]);

// Pines
const int PIN_REED   = 15;
const int PIN_BUZZER = 25;
const int PIN_SDA    = 21;
const int PIN_SCL    = 22;
const int PIN_SS     = 5;
const int PIN_RST    = 4;
const int PIN_SERVO  = 26;

// 9 LED independientes: 3 por piso. Cada uno con su transistor 2N2222.
const int PIN_LED[3][3] = {
  { 13, 12, 14 },   // 101
  { 27, 32, 33 },   // 102
  { 16, 17,  2 }    // 103
};
const char* NOMBRES[3] = { "101", "102", "103" };

// Tiempos
const uint32_t MS_VENTANA  = 10000;
const uint32_t MS_ANTIRREB = 60;
const uint32_t MS_PITIDO   = 180;
const uint32_t MS_SILENCIO = 320;
const uint16_t ANG_CERRADO = 90;
const uint16_t ANG_ABIERTO = 180;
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
int16_t  angActual      = ANG_CERRADO;   // posición real del servo
int16_t  angObjetivo    = ANG_CERRADO;   // a dónde debe llegar
uint32_t tServo         = 0;
bool     led[3][3]      = { { false, false, false },
                            { false, false, false },
                            { false, false, false } };
bool     ledPrevio[3][3] = { { false, false, false },
                             { false, false, false },
                             { false, false, false } };

uint32_t tCambio  = 0;
uint32_t tMensaje = 0;   // hasta cuándo se respeta el mensaje en pantalla
uint32_t tPitido  = 0;
uint32_t tBeepFin = 0;
bool     buzzerOn = false;

String   ultimaTarjeta = "";
bool     ultimaOk = false;

char lineaAct1[17] = "";
char lineaAct2[17] = "";

// Nube (todo esto vive en la tarea del núcleo 0)
String   sbToken = "";
uint32_t sbExp   = 0;
WiFiClientSecure sbClient;
uint32_t tSBRetry = 0;
uint32_t tPoll   = 0;
uint32_t tLatido = 0;
bool     estadoInicialEnviado = false;

// Colas entre el loop (núcleo 1) y la tarea de red (núcleo 0)
struct Evento  { char json[220]; };
struct Comando { char accion[28]; };
QueueHandle_t colaEventos;
QueueHandle_t colaComandos;

// Avisos de estado: el loop solo los marca, la tarea los envía
volatile int8_t repPuerta  = -1;   // -1 nada, 0 cerrada, 1 abierta
volatile int8_t repCochera = -1;   // -1 nada, 0 cerrada, 1 abierta
volatile bool   repLuz[3]  = { false, false, false };
volatile int8_t repSistema = -1;   // -1 nada, 0 desarmada, 1 armada
volatile bool   repAlarmaOn  = false;
volatile bool   repAlarmaOff = false;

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

// Muestra un mensaje y lo mantiene visible el tiempo indicado
void mensajeLCD(const char* l1, const char* l2, uint32_t ms) {
  escribirLCD(l1, l2);
  tMensaje = millis() + ms;
}

void pantallaIdle() {
  if (millis() < tMensaje) return;   // respeta el mensaje reciente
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

// Devuelve el índice del llavero o -1 si no está registrado
int indiceTarjeta(const String& uid) {
  for (int i = 0; i < NUM_TARJETAS; i++)
    if (uid == TARJETAS_OK[i].uid) return i;
  return -1;
}

bool autorizada(const String& uid) {
  return indiceTarjeta(uid) >= 0;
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

void aplicarLed(int piso, int n, bool on) {
  if (piso < 0 || piso > 2 || n < 0 || n > 2) return;
  led[piso][n] = on;
  digitalWrite(PIN_LED[piso][n], on ? HIGH : LOW);
}

void aplicarPiso(int piso, bool on) {
  for (int n = 0; n < 3; n++) aplicarLed(piso, n, on);
}

bool pisoEncendido(int piso) {
  return led[piso][0] || led[piso][1] || led[piso][2];
}

void todasLuces(bool on) {
  for (int i = 0; i < 3; i++) aplicarPiso(i, on);
}

// Movimiento suave: avanza 1° cada 14 ms (~1.3 s de recorrido)
void moverCochera(bool abrir) {
  cocheraAbierta = abrir;
  angObjetivo = abrir ? ANG_ABIERTO : ANG_CERRADO;
  repCochera = abrir ? 1 : 0;
  encolar("COCHERA", abrir ? "abierta" : "cerrada");
}

void atenderServo() {
  if (angActual == angObjetivo) return;
  if (millis() - tServo < 14) return;
  tServo = millis();
  angActual += (angActual < angObjetivo) ? 1 : -1;
  servo.write(angActual);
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
  HTTPClient h;
  if (!h.begin(sbClient, String(SUPABASE_URL) + ruta)) return -1;
  h.setReuse(true);
  h.setTimeout(3000);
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
  String j = String("{\"dispositivo_id\":\"") + DEVICE_ID + "\",\"tipo\":\"" + tipo +
             "\",\"detalle\":\"" + detalle + "\"";
  if (uid.length()) j += ",\"uid\":\"" + uid + "\"";
  j += "}";

  Evento ev;
  if (j.length() >= sizeof(ev.json)) return;
  j.toCharArray(ev.json, sizeof(ev.json));

  if (colaEventos && xQueueSend(colaEventos, &ev, 0) != pdTRUE) {
    Serial.println("[EV] cola llena, evento descartado");
  }
  Serial.printf("[EV] %s | %s\n", tipo.c_str(), detalle.c_str());
}

void encolar(const String& tipo, const String& detalle) {
  encolar(tipo, detalle, "");
}

int enviarEstado(const String& ruta, const String& body) {
  return sbRequest("PATCH", ruta, body);
}

int latido() {
  return sbRequest("POST", "/rest/v1/rpc/latido",
                   String("{\"p_dispositivo\":\"") + DEVICE_ID + "\",\"p_version\":\"2.0\"}");
}

void ejecutarComando(const String& acc) {
  Serial.printf("[CMD] %s\n", acc.c_str());

  // led|101|2|1  -> piso 101, LED 2 (1..3), encender
  if (acc.startsWith("led|")) {
    int p1 = acc.indexOf('|');
    int p2 = acc.indexOf('|', p1 + 1);
    int p3 = acc.indexOf('|', p2 + 1);
    if (p2 < 0 || p3 < 0) return;
    String id = acc.substring(p1 + 1, p2);
    int n = acc.substring(p2 + 1, p3).toInt() - 1;
    bool on = acc.substring(p3 + 1) == "1";
    int i = (id == "101") ? 0 : (id == "102") ? 1 : 2;
    aplicarLed(i, n, on);
    repLuz[i] = true;
    return;
  }

  // luz|101|1 -> todo el piso (se conserva por compatibilidad)
  if (acc.startsWith("luz|")) {
    int p1 = acc.indexOf('|');
    int p2 = acc.indexOf('|', p1 + 1);
    String id = acc.substring(p1 + 1, p2);
    bool on = acc.substring(p2 + 1) == "1";
    int i = (id == "101") ? 0 : (id == "102") ? 1 : 2;
    aplicarPiso(i, on);
    repLuz[i] = true;
    return;
  }

  if (acc == "cochera|abrir" || acc == "cochera|cerrar") {
    bool abrir = acc.endsWith("abrir");
    moverCochera(abrir);
    // La LCD es de la puerta: la cochera solo se ve en el panel.
    return;
  }

  if (acc == "puerta|abrir") {
    ventanaActiva = true;
    ventanaHasta = millis() + MS_VENTANA;
    mensajeLCD("REMOTO", "Puerta libre 10 s", 3000);
    encolar("REMOTO", "desbloqueo remoto 10 s");
    return;
  }

  if (acc.startsWith("alarma|")) {
    alarmaArmada = acc.substring(7) == "1";
    if (!alarmaArmada) detenerAlarma();
    repSistema = alarmaArmada ? 1 : 0;
    encolar("SISTEMA", alarmaArmada ? "alarma armada" : "alarma desarmada");
    return;
  }
}

void procesarNube() {
  if (WiFi.status() != WL_CONNECTED) return;

  if (sbToken.length() == 0 || (int32_t)(millis() - sbExp) >= 0) {
    if (millis() - tSBRetry < 3000) return;
    tSBRetry = millis();
    if (!sbLogin()) return;
    Serial.printf("[WIFI] IP %s\n", WiFi.localIP().toString().c_str());
  }

  // Primera sincronización: sube el estado real de la maqueta al panel
  if (!estadoInicialEnviado) {
    estadoInicialEnviado = true;
    enviarEstado("/rest/v1/puerta?id=eq.1",
                 String("{\"abierta\":") + (puertaCerrada ? "false" : "true") + "}");
    enviarEstado("/rest/v1/cochera?id=eq.1",
                 String("{\"abierta\":") + (cocheraAbierta ? "true" : "false") + "}");
    for (int i = 0; i < 3; i++)
      enviarEstado("/rest/v1/iluminacion?departamento_id=eq." + String(NOMBRES[i]),
                   String("{\"encendido\":") + (pisoEncendido(i) ? "true" : "false") +
                   ",\"led1\":" + (led[i][0] ? "true" : "false") +
                   ",\"led2\":" + (led[i][1] ? "true" : "false") +
                   ",\"led3\":" + (led[i][2] ? "true" : "false") + "}");
    enviarEstado("/rest/v1/sistema?id=eq.1",
                 String("{\"alarma_armada\":") + (alarmaArmada ? "true" : "false") + "}");

    // Descarta comandos viejos que quedaron pendientes de una sesión anterior
    sbRequest("PATCH", "/rest/v1/comandos?dispositivo_id=eq." + String(DEVICE_ID) + "&estado=eq.pendiente",
              "{\"estado\":\"descartado\"}");

    // Avisa de inmediato que el nodo está en línea
    latido();
    tLatido = millis();
  }

  // 1) Comandos primero: la orden del usuario manda
  if (millis() - tPoll > 250) {
    tPoll = millis();
    HTTPClient h;
    String url = String(SUPABASE_URL) +
                 "/rest/v1/comandos?select=id,accion&dispositivo_id=eq." + DEVICE_ID +
                 "&estado=eq.pendiente&order=id.asc&limit=1";
    if (h.begin(sbClient, url)) {
      h.setReuse(true);
      h.setTimeout(3000);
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
          // Ejecuta primero y marca después: la acción no espera otra petición.
          Comando c;
          strncpy(c.accion, acc.c_str(), sizeof(c.accion) - 1);
          c.accion[sizeof(c.accion) - 1] = 0;
          if (xQueueSend(colaComandos, &c, 0) == pdTRUE) {
            sbRequest("PATCH", "/rest/v1/comandos?id=eq." + String(id),
                      "{\"estado\":\"ejecutado\"}");
          }
        }
      }
    }
  }

  // 2) Reportes de estado que dejó el loop principal (se reintentan si fallan)
  if (repPuerta >= 0) {
    int v = repPuerta;
    if (enviarEstado("/rest/v1/puerta?id=eq.1",
                     String("{\"abierta\":") + (v ? "true" : "false") + "}") >= 200) repPuerta = -1;
  }
  if (repCochera >= 0) {
    int v = repCochera;
    if (enviarEstado("/rest/v1/cochera?id=eq.1",
                     String("{\"abierta\":") + (v ? "true" : "false") + "}") >= 200) repCochera = -1;
  }
  for (int i = 0; i < 3; i++) {
    if (repLuz[i]) {
      int code = enviarEstado("/rest/v1/iluminacion?departamento_id=eq." + String(NOMBRES[i]),
                              String("{\"encendido\":") + (pisoEncendido(i) ? "true" : "false") +
                              ",\"led1\":" + (led[i][0] ? "true" : "false") +
                              ",\"led2\":" + (led[i][1] ? "true" : "false") +
                              ",\"led3\":" + (led[i][2] ? "true" : "false") +
                              ",\"origen\":\"remoto\"}");
      if (code >= 200) repLuz[i] = false;
      else Serial.printf("[SB] luz %s fallo %d\n", NOMBRES[i], code);
    }
  }
  if (repSistema >= 0) {
    int v = repSistema;
    if (enviarEstado("/rest/v1/sistema?id=eq.1",
                     String("{\"alarma_armada\":") + (v ? "true" : "false") + "}") >= 200) repSistema = -1;
  }
  if (repAlarmaOn) {
    int code = sbRequest("POST", "/rest/v1/alarmas",
                         String("{\"dispositivo_id\":\"") + DEVICE_ID +
                         "\",\"tipo\":\"intrusion\",\"mensaje\":\"apertura sin tarjeta\"}");
    if (code >= 200 && code < 300) repAlarmaOn = false;
  }
  if (repAlarmaOff) {
    int code = sbRequest("PATCH", "/rest/v1/alarmas?activa=eq.true", "{\"activa\":false}");
    if (code >= 200 && code < 300) repAlarmaOff = false;
  }

  // 3) Eventos: uno por vuelta
  Evento ev;
  if (xQueuePeek(colaEventos, &ev, 0) == pdTRUE) {
    int code = sbRequest("POST", "/rest/v1/eventos", String(ev.json));
    if (code >= 200 && code < 300) xQueueReceive(colaEventos, &ev, 0);
  }

  if (millis() - tLatido > 20000) {
    tLatido = millis();
    int c = latido();
    if (c < 200) Serial.printf("[SB] latido %d\n", c);
  }
}

// Tarea de red en el núcleo 0: el loop principal (sensores, buzzer) nunca espera
void tareaNube(void *param) {
  for (;;) {
    procesarNube();
    vTaskDelay(pdMS_TO_TICKS(50));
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
  for (int i = 0; i < 3; i++)
    for (int n = 0; n < 3; n++) ledPrevio[i][n] = led[i][n];
  if (LUCES_EN_ALARMA) todasLuces(true);
  for (int i = 0; i < 3; i++) repLuz[i] = true;

  escribirLCD("ALERTA INTRUSION", "Puerta abierta");
  encolar("ALARMA", motivo);
  repAlarmaOn = true;
}

void detenerAlarma() {
  if (!alarmaActiva) return;
  alarmaActiva = false;
  buzzerOn = false;
  digitalWrite(PIN_BUZZER, LOW);
  if (LUCES_EN_ALARMA) {
    for (int i = 0; i < 3; i++)
      for (int n = 0; n < 3; n++) aplicarLed(i, n, ledPrevio[i][n]);
    for (int i = 0; i < 3; i++) repLuz[i] = true;
  }
  encolar("SISTEMA", "alarma detenida");
  repAlarmaOff = true;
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
      mensajeLCD("ACCESO PERMITIDO", "Puerta abierta", 4000);
    } else {
      iniciarAlarma("apertura sin tarjeta");
    }
    repPuerta = 1;
    pantallaIdle();
  } else if (cerrada && !puertaCerrada) {
    if (tCambio == 0) tCambio = millis();
    if (millis() - tCambio < MS_ANTIRREB) return;
    tCambio = 0;
    puertaCerrada = true;
    ventanaActiva = false;
    detenerAlarma();
    encolar("PUERTA", "cerrada");
    repPuerta = 0;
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

  int idx = indiceTarjeta(uid);
  bool ok = idx >= 0;
  ultimaTarjeta = uid;
  ultimaOk = ok;

  if (ok) {
    ventanaActiva = true;
    ventanaHasta = millis() + MS_VENTANA;
    char l1[17];
    snprintf(l1, sizeof(l1), "ACCESO %s", TARJETAS_OK[idx].piso);
    mensajeLCD(l1, "Bienvenido", 4000);
    beep(90);
    encolar("ACCESO OK",
            String("llavero del piso ") + TARJETAS_OK[idx].piso, uid);
  } else {
    ventanaActiva = false;
    mensajeLCD("ACCESO DENEGADO", "No autorizado", 4000);
    beep(150);
    encolar("ACCESO DENEG", "llavero no registrado", uid);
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
  for (int i = 0; i < 3; i++)
    for (int n = 0; n < 3; n++) {
      pinMode(PIN_LED[i][n], OUTPUT);
      digitalWrite(PIN_LED[i][n], LOW);
    }

  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  servo.attach(PIN_SERVO, 500, 2400);
  servo.write(ANG_CERRADO);
  angActual = ANG_CERRADO;
  angObjetivo = ANG_CERRADO;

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
  Serial.println("FW 3.0 · nube en nucleo 0");
  Serial.printf("RC522 0x%02X\n", rfid.PCD_ReadRegister(MFRC522::VersionReg));

  colaEventos  = xQueueCreate(20, sizeof(Evento));
  colaComandos = xQueueCreate(6, sizeof(Comando));

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  sbClient.setInsecure();

  xTaskCreatePinnedToCore(tareaNube, "nube", 40960, NULL, 1, NULL, 0);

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
  atenderServo();

  if (ventanaActiva && (int32_t)(millis() - ventanaHasta) >= 0) {
    ventanaActiva = false;
    encolar("SISTEMA", "ventana de acceso vencida");
  }

  Comando c;
  while (xQueueReceive(colaComandos, &c, 0) == pdTRUE) {
    ejecutarComando(String(c.accion));
  }

  static uint32_t tPantalla = 0;
  if (millis() - tPantalla > 2500) {
    tPantalla = millis();
    pantallaIdle();
  }

  delay(2);
}