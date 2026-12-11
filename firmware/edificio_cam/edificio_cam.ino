/* =====================================================================
 *  EDIFICIO LOS ÁLAMOS · ESP32-CAM (versión corregida)
 * ---------------------------------------------------------------------
 *  La red (login + subida de la foto) corre en una tarea de FreeRTOS con
 *  20 KB de pila. El loop normal solo vigila el WiFi. Así el handshake
 *  TLS no desborda la pila de 8 KB del loop y la placa no se reinicia.
 *
 *  AJUSTES DEL IDE
 *    Placa: AI Thinker ESP32-CAM
 *    Partition Scheme: Huge APP (3MB No OTA/1MB SPIFFS)
 *    PSRAM: Enabled
 *    Upload Speed: 115200
 * ===================================================================== */

#include "esp_camera.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include "esp_http_server.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// ------------------------- CONFIGURACIÓN ----------------------------
const char* WIFI_SSID = "iPhone de Michael";
const char* WIFI_PASS = "michael2002";

const char* SUPABASE_URL = "https://rhaghiqzzwqhnrdkkufi.supabase.co";
const char* SUPABASE_KEY = "sb_publishable_2C-Qh87Cix4vxdzJrWHbKg_wE7gdvts";

const char* DEVICE_EMAIL = "dispositivo@casa.local";
const char* DEVICE_PASS  = "edificioiot2026";

const uint32_t SEGUNDOS_FOTO = 5;
const bool     SERVIDORES_HTTP = true;   // stream/captura en la red local

// ------------------------- PINES AI-THINKER -------------------------
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

#define CAM_VFLIP   1
#define CAM_HMIRROR 1

// ------------------------- STREAM -----------------------------------
#define PART_BOUNDARY "123456789000000000000987654321"
static const char* _STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char* _STREAM_BOUNDARY     = "\r\n--" PART_BOUNDARY "\r\n";
static const char* _STREAM_PART         = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

httpd_handle_t servidor = NULL;
httpd_handle_t servidorStream = NULL;

String   sbToken = "";
uint32_t sbExp = 0;
uint32_t tFoto = 0;
uint32_t tLatido = 0;
uint32_t tLogin = 0;
uint32_t tReconexion = 0;

// =====================================================================
bool iniciarCamara() {
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0       = Y2_GPIO_NUM;
  config.pin_d1       = Y3_GPIO_NUM;
  config.pin_d2       = Y4_GPIO_NUM;
  config.pin_d3       = Y5_GPIO_NUM;
  config.pin_d4       = Y6_GPIO_NUM;
  config.pin_d5       = Y7_GPIO_NUM;
  config.pin_d6       = Y8_GPIO_NUM;
  config.pin_d7       = Y9_GPIO_NUM;
  config.pin_xclk     = XCLK_GPIO_NUM;
  config.pin_pclk     = PCLK_GPIO_NUM;
  config.pin_vsync    = VSYNC_GPIO_NUM;
  config.pin_href     = HREF_GPIO_NUM;
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
#else
  config.pin_sscb_sda = SIOD_GPIO_NUM;
  config.pin_sscb_scl = SIOC_GPIO_NUM;
#endif
  config.pin_pwdn     = PWDN_GPIO_NUM;
  config.pin_reset    = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;

  if (psramFound()) {
    config.frame_size   = FRAMESIZE_VGA;
    config.jpeg_quality = 12;
    config.fb_count     = 2;
    config.fb_location  = CAMERA_FB_IN_PSRAM;
    config.grab_mode    = CAMERA_GRAB_LATEST;
  } else {
    config.frame_size   = FRAMESIZE_CIF;
    config.jpeg_quality = 15;
    config.fb_count     = 1;
    config.fb_location  = CAMERA_FB_IN_DRAM;
    config.grab_mode    = CAMERA_GRAB_WHEN_EMPTY;
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("[CAM] Error: 0x%x\n", err);
    return false;
  }
  sensor_t *s = esp_camera_sensor_get();
  s->set_vflip(s, CAM_VFLIP);
  s->set_hmirror(s, CAM_HMIRROR);
  return true;
}

bool conectarWiFi(uint32_t timeoutMs) {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  uint32_t inicio = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - inicio < timeoutMs) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("[WIFI] IP: %s\n", WiFi.localIP().toString().c_str());
    return true;
  }
  Serial.println("[WIFI] no conecto");
  return false;
}

bool sbLogin() {
  WiFiClientSecure c; c.setInsecure();
  HTTPClient h;
  String url = String(SUPABASE_URL) + "/auth/v1/token?grant_type=password";
  if (!h.begin(c, url)) return false;
  h.setTimeout(10000);
  h.addHeader("apikey", SUPABASE_KEY);
  h.addHeader("Content-Type", "application/json");

  String body = String("{\"email\":\"") + DEVICE_EMAIL +
                "\",\"password\":\"" + DEVICE_PASS + "\"}";
  int code = h.POST(body);
  String resp = h.getString();
  h.end();

  if (code != 200) {
    Serial.printf("[SB] login %d (%s) rssi=%d heap=%u\n",
                  code, h.errorToString(code).c_str(), WiFi.RSSI(), ESP.getFreeHeap());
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

bool subirFoto() {
  if (sbToken.length() == 0 || (int32_t)(millis() - sbExp) >= 0) {
    if (!sbLogin()) return false;
  }

  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) {
    Serial.println("[CAM] sin frame");
    return false;
  }

  WiFiClientSecure c; c.setInsecure();
  HTTPClient h;
  String url = String(SUPABASE_URL) + "/storage/v1/object/camara/ultima.jpg";

  bool ok = false;
  if (h.begin(c, url)) {
    h.setTimeout(20000);
    h.addHeader("apikey", SUPABASE_KEY);
    h.addHeader("Authorization", "Bearer " + sbToken);
    h.addHeader("Content-Type", "image/jpeg");
    h.addHeader("x-upsert", "true");
    h.addHeader("cache-control", "no-store");

    int code = h.POST(fb->buf, fb->len);
    String resp = h.getString();
    Serial.printf("[CAM] subida %d (%u bytes)\n", code, fb->len);
    if (code < 200 || code >= 300) {
      Serial.print("[CAM] respuesta: ");
      Serial.println(resp);
    }
    ok = (code >= 200 && code < 300);
    if (code == 401 || code < 0) sbToken = "";
    h.end();
  }

  esp_camera_fb_return(fb);
  return ok;
}

void latido() {
  if (sbToken.length() == 0) return;
  WiFiClientSecure c; c.setInsecure();
  HTTPClient h;
  if (!h.begin(c, String(SUPABASE_URL) + "/rest/v1/rpc/latido")) return;
  h.setTimeout(8000);
  h.addHeader("apikey", SUPABASE_KEY);
  h.addHeader("Authorization", "Bearer " + sbToken);
  h.addHeader("Content-Type", "application/json");
  int code = h.POST(String("{\"p_dispositivo\":\"esp32-cam\",\"p_version\":\"2.0\"}"));
  if (code < 200) Serial.printf("[SB] latido %d\n", code);
  h.end();
}

// ---------------- tarea de red (pila grande) ------------------------
void tareaNube(void *param) {
  for (;;) {
    if (WiFi.status() == WL_CONNECTED) {
      if (sbToken.length() == 0 && millis() - tLogin > 5000) {
        tLogin = millis();
        sbLogin();
      }
      if (sbToken.length() > 0) {
        if (millis() - tFoto > SEGUNDOS_FOTO * 1000UL) {
          tFoto = millis();
          if (!subirFoto()) tFoto = millis() - 7000;
        }
        if (millis() - tLatido > 60000) {
          tLatido = millis();
          latido();
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// =====================================================================
static esp_err_t index_handler(httpd_req_t *req) {
  const char* html =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Camara</title>"
    "<style>body{margin:0;background:#0b1020;color:#e8ecff;font-family:system-ui;"
    "display:flex;flex-direction:column;align-items:center;gap:14px;padding:20px}"
    "img{max-width:100%;border-radius:12px;border:1px solid #2a355c}"
    "h1{font-size:17px;margin:0}a{color:#f2b544}</style></head><body>"
    "<h1>Camara de acceso</h1><img id='v'>"
    "<script>document.getElementById('v').src='http://'+location.hostname+':81/stream';</script>"
    "<p><a href='/capture'>Tomar foto</a></p></body></html>";
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, html, strlen(html));
}

static esp_err_t stream_handler(httpd_req_t *req) {
  camera_fb_t *fb = NULL;
  esp_err_t res = ESP_OK;
  char part_buf[64];

  res = httpd_resp_set_type(req, _STREAM_CONTENT_TYPE);
  if (res != ESP_OK) return res;
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  while (true) {
    fb = esp_camera_fb_get();
    if (!fb) { res = ESP_FAIL; break; }
    size_t hlen = snprintf(part_buf, sizeof(part_buf), _STREAM_PART, fb->len);
    res = httpd_resp_send_chunk(req, _STREAM_BOUNDARY, strlen(_STREAM_BOUNDARY));
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, part_buf, hlen);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char*)fb->buf, fb->len);
    esp_camera_fb_return(fb);
    if (res != ESP_OK) break;
  }
  return res;
}

static esp_err_t capture_handler(httpd_req_t *req) {
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) { httpd_resp_send_500(req); return ESP_FAIL; }
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t res = httpd_resp_send(req, (const char*)fb->buf, fb->len);
  esp_camera_fb_return(fb);
  return res;
}

// =====================================================================
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println();
  Serial.println("=== ESP32-CAM · EDIFICIO LOS ALAMOS ===");
  Serial.println("CAM 3.0 · red en tarea aparte");

  if (!iniciarCamara()) {
    Serial.println("[CAM] revisar la cinta y la alimentacion");
  }

  conectarWiFi(20000);
  Serial.printf("[MEM] heap=%u psram=%u\n", ESP.getFreeHeap(), ESP.getFreePsram());

  if (WiFi.status() == WL_CONNECTED && MDNS.begin("camara")) {
    Serial.println("[MDNS] http://camara.local");
  }

  if (SERVIDORES_HTTP) {
    httpd_config_t cfg1 = HTTPD_DEFAULT_CONFIG();
    cfg1.server_port = 80;
    cfg1.ctrl_port   = 32768;
    cfg1.max_open_sockets = 2;
    cfg1.lru_purge_enable = true;
    httpd_uri_t uri_index   = { "/",        HTTP_GET, index_handler,   NULL };
    httpd_uri_t uri_capture = { "/capture", HTTP_GET, capture_handler, NULL };
    if (httpd_start(&servidor, &cfg1) == ESP_OK) {
      httpd_register_uri_handler(servidor, &uri_index);
      httpd_register_uri_handler(servidor, &uri_capture);
    }

    httpd_config_t cfg2 = HTTPD_DEFAULT_CONFIG();
    cfg2.server_port = 81;
    cfg2.ctrl_port   = 32769;
    cfg2.max_open_sockets = 2;
    cfg2.lru_purge_enable = true;
    httpd_uri_t uri_stream = { "/stream", HTTP_GET, stream_handler, NULL };
    if (httpd_start(&servidorStream, &cfg2) == ESP_OK) {
      httpd_register_uri_handler(servidorStream, &uri_stream);
    }
  }

  xTaskCreatePinnedToCore(tareaNube, "nube", 20480, NULL, 1, NULL, 0);
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - tReconexion > 10000) {
      tReconexion = millis();
      Serial.println("[WIFI] reconectando...");
      WiFi.reconnect();
    }
  }
  delay(200);
}
