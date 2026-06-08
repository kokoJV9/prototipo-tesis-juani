// app_httpd.cpp — PetFeeder
// Puerto 80: página principal, /data, /dispense
// Puerto 81: /stream, /capture
 
#include "Arduino.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "esp_camera.h"
#include "img_converters.h"
#include "esp32-hal-ledc.h"
#include "sdkconfig.h"
#include "board_config.h"
#include "petfeeder_html.h"
 
#if defined(ARDUINO_ARCH_ESP32) && defined(CONFIG_ARDUHAL_ESP_LOG)
#include "esp32-hal-log.h"
#endif
 
// ── Variables del .ino ───────────────────────────────────
extern float   foodGrams;
extern int     wastePct;
extern int     portionsDone;
extern String  lastMeal;
extern String  nextMeal;
extern String  currentTime_;
extern const char*  PET_NAME;
extern const int    PORTIONS_TOTAL;
extern const float  FOOD_MAX_GRAMS;
 
struct MealRecord { String time; int grams; bool consumed; };
extern MealRecord history[5];
extern int        historyCount;
 
// ── LED ──────────────────────────────────────────────────
#if defined(LED_GPIO_NUM)
#define CONFIG_LED_MAX_INTENSITY 255
int  led_duty   = 0;
bool isStreaming = false;
void enable_led(bool en) {
  int duty = en ? led_duty : 0;
  if (en && isStreaming && led_duty > CONFIG_LED_MAX_INTENSITY)
    duty = CONFIG_LED_MAX_INTENSITY;
  ledcWrite(LED_GPIO_NUM, duty);
}
#endif
 
// ── MJPEG ────────────────────────────────────────────────
#define PART_BOUNDARY "123456789000000000000987654321"
static const char* _STREAM_CONTENT_TYPE =
    "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char* _STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";
static const char* _STREAM_PART =
    "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";
 
httpd_handle_t camera_httpd = NULL;
httpd_handle_t stream_httpd = NULL;
 
// ── Handler: página principal ────────────────────────────
static esp_err_t index_handler(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html");
  httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
  return httpd_resp_send(req,
      (const char*)petfeeder_html_gz, petfeeder_html_gz_len);
}
 
// ── Handler: JSON de datos ───────────────────────────────
static esp_err_t data_handler(httpd_req_t* req) {
  String histJson = "[";
  for (int i = 0; i < historyCount; i++) {
    if (i > 0) histJson += ",";
    histJson += "{\"time\":\"" + history[i].time + "\","
                "\"grams\":"  + history[i].grams + ","
                "\"consumed\":" + (history[i].consumed ? "true" : "false") + "}";
  }
  histJson += "]";
 
  String json = "{"
    "\"petName\":\""      + String(PET_NAME)          + "\","
    "\"foodGrams\":"      + String(foodGrams, 1)       + ","
    "\"foodMax\":"        + String(FOOD_MAX_GRAMS, 0)  + ","
    "\"wastePct\":"       + String(wastePct)            + ","
    "\"lastMeal\":\""     + lastMeal                    + "\","
    "\"nextMeal\":\""     + nextMeal                    + "\","
    "\"portionsTotal\":"  + String(PORTIONS_TOTAL)      + ","
    "\"portionsDone\":"   + String(portionsDone)        + ","
    "\"currentTime\":\""  + currentTime_                + "\","
    "\"history\":"        + histJson                    +
    "}";
 
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, json.c_str(), json.length());
}
 
// ── Handler: captura JPEG ────────────────────────────────
static esp_err_t capture_handler(httpd_req_t* req) {
  camera_fb_t* fb      = NULL;
  uint8_t*     jpg_buf = NULL;
  size_t       jpg_len = 0;
  bool         converted = false;
 
#if defined(LED_GPIO_NUM)
  enable_led(true);
  vTaskDelay(150 / portTICK_PERIOD_MS);
#endif
 
  fb = esp_camera_fb_get();
 
#if defined(LED_GPIO_NUM)
  enable_led(false);
#endif
 
  if (!fb) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
 
  // Si no es JPEG nativo, convertir
  if (fb->format != PIXFORMAT_JPEG) {
    bool ok = frame2jpg(fb, 80, &jpg_buf, &jpg_len);
    esp_camera_fb_return(fb);
    fb = NULL;
    if (!ok) {
      httpd_resp_send_500(req);
      return ESP_FAIL;
    }
    converted = true;
  } else {
    jpg_buf = fb->buf;
    jpg_len = fb->len;
  }
 
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
 
  esp_err_t res = httpd_resp_send(req, (const char*)jpg_buf, jpg_len);
 
  if (converted) {
    free(jpg_buf);
  } else if (fb) {
    esp_camera_fb_return(fb);
  }
 
  return res;
}
 
// ── Handler: dispensar ahora ─────────────────────────────
static esp_err_t dispense_handler(httpd_req_t* req) {
  // *** REEMPLAZÁ CON EL CÓDIGO REAL DE TU MOTOR/SERVO ***
  log_i("Dispensando comida manualmente...");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, "ok", 2);
}
 
// ── Handler: MJPEG stream (puerto 81) ────────────────────
static esp_err_t stream_handler(httpd_req_t* req) {
  camera_fb_t* fb      = NULL;
  esp_err_t    res     = ESP_OK;
  size_t       jpg_len = 0;
  uint8_t*     jpg_buf = NULL;
  char         part[64];
 
  httpd_resp_set_type(req, _STREAM_CONTENT_TYPE);
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "X-Framerate", "60");
 
#if defined(LED_GPIO_NUM)
  isStreaming = true;
  enable_led(true);
#endif
 
  while (true) {
    fb = esp_camera_fb_get();
    if (!fb) {
      res = ESP_FAIL;
    } else {
      if (fb->format != PIXFORMAT_JPEG) {
        bool ok = frame2jpg(fb, 80, &jpg_buf, &jpg_len);
        esp_camera_fb_return(fb); fb = NULL;
        if (!ok) res = ESP_FAIL;
      } else {
        jpg_len = fb->len;
        jpg_buf = fb->buf;
      }
    }
    if (res == ESP_OK)
      res = httpd_resp_send_chunk(req, _STREAM_BOUNDARY, strlen(_STREAM_BOUNDARY));
    if (res == ESP_OK) {
      size_t hlen = snprintf(part, sizeof(part), _STREAM_PART, jpg_len);
      res = httpd_resp_send_chunk(req, part, hlen);
    }
    if (res == ESP_OK)
      res = httpd_resp_send_chunk(req, (const char*)jpg_buf, jpg_len);
 
    if (fb)           { esp_camera_fb_return(fb); fb = NULL; jpg_buf = NULL; }
    else if (jpg_buf) { free(jpg_buf); jpg_buf = NULL; }
 
    if (res != ESP_OK) break;
  }
 
#if defined(LED_GPIO_NUM)
  isStreaming = false;
  enable_led(false);
#endif
  return res;
}
 
// ── startPetFeederServer ─────────────────────────────────
void startPetFeederServer() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.max_uri_handlers = 8;
  config.max_open_sockets = 7;
  config.lru_purge_enable = true;
 
  httpd_uri_t index_uri    = { "/",         HTTP_GET, index_handler,    NULL };
  httpd_uri_t data_uri     = { "/data",     HTTP_GET, data_handler,     NULL };
  httpd_uri_t dispense_uri = { "/dispense", HTTP_GET, dispense_handler, NULL };
  httpd_uri_t capture_uri  = { "/capture",  HTTP_GET, capture_handler,  NULL };
  httpd_uri_t stream_uri   = { "/stream",   HTTP_GET, stream_handler,   NULL };
 
  // Puerto 80: página, datos, dispense
  log_i("Servidor HTTP en puerto %u", config.server_port);
  if (httpd_start(&camera_httpd, &config) == ESP_OK) {
    httpd_register_uri_handler(camera_httpd, &index_uri);
    httpd_register_uri_handler(camera_httpd, &data_uri);
    httpd_register_uri_handler(camera_httpd, &dispense_uri);
  }
 
  // Puerto 81: stream + capture (todo lo de cámara junto)
  config.server_port += 1;
  config.ctrl_port   += 1;
  log_i("Servidor stream en puerto %u", config.server_port);
  if (httpd_start(&stream_httpd, &config) == ESP_OK) {
    httpd_register_uri_handler(stream_httpd, &stream_uri);
    httpd_register_uri_handler(stream_httpd, &capture_uri);
  }
}
 
void setupLedFlash() {
#if defined(LED_GPIO_NUM)
  ledcAttach(LED_GPIO_NUM, 5000, 8);
#else
  log_i("LED flash deshabilitado");
#endif
}
 