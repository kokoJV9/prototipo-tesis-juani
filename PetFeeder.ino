/*
 * PetFeeder — Alimentador automático de mascotas
 * ─────────────────────────────────────────────
 * Board  : AI Thinker ESP32-CAM
 * Partición: Huge APP (3MB No OTA)
 *
 * Sensores:
 *   - Sensor de peso (HX711 + celda de carga) → comida en el plato
 *   - Sensor ultrasónico (HC-SR04)            → % llenado compartimiento desecho
 *
 * Reemplazá las secciones marcadas con *** con la lectura real de tus sensores.
 */

#include <Arduino.h>
#include "esp_camera.h"
#include <WiFi.h>
#include <time.h>

#include "board_config.h"
#include "camera_pins.h"

// ─── WiFi ────────────────────────────────────────────────
const char* ssid     = "UTNFRC";
const char* password = "";

// ─── NTP ─────────────────────────────────────────────────
const char* ntpServer       = "pool.ntp.org";
const long  gmtOffset_sec   = -10800;   // UTC-3 Argentina
const int   daylightOffset_sec = 0;

// ─── Configuración del dispensador ───────────────────────
extern const char*  PET_NAME       = "Firulais";   // Nombre de la mascota
extern const int    PORTIONS_TOTAL = 3;            // Porciones por día
extern const float  FOOD_MAX_GRAMS = 500.0;        // Gramos = plato lleno
static const int    POT_FOOD_PIN   = 13;          // Potenciómetro provisional (ADC2)
// Horarios de dispense (formato "HH:MM")
const char*  MEAL_TIMES[]   = {"08:00", "13:00", "20:00"};

// ─── Variables globales (leídas por app_httpd.cpp) ───────
float   foodGrams    = 0.0;   // Peso actual en el plato (g)
int     wastePct     = 0;     // % de llenado del compartimiento de desecho
int     portionsDone = 0;     // Cuántas porciones se dieron hoy
String  lastMeal     = "--:--";
String  nextMeal     = "--:--";
String  currentTime_ = "--:--:--";

// Historial: últimas 5 comidas
struct MealRecord {
  String time;
  int    grams;
  bool   consumed;   // true = comida consumida, false = descartada
};
MealRecord history[5];
int        historyCount = 0;

// ─── Prototipo ────────────────────────────────────────────
void startPetFeederServer();
void setupLedFlash();

// ════════════════════════════════════════════════════════
// TAREA NTP — actualiza hora cada segundo
// ════════════════════════════════════════════════════════
void timeTask(void* param) {
  struct tm timeinfo;
  while (true) {
    if (getLocalTime(&timeinfo)) {
      char buf[16];
      strftime(buf, sizeof(buf), "%H:%M:%S", &timeinfo);
      currentTime_ = String(buf);

      // Calcular qué porción corresponde ahora y cuál es la próxima
      char hhmm[6];
      strftime(hhmm, sizeof(hhmm), "%H:%M", &timeinfo);
      String now = String(hhmm);

      lastMeal = "--:--";
      nextMeal = "--:--";
      portionsDone = 0;

      for (int i = 0; i < PORTIONS_TOTAL; i++) {
        if (String(MEAL_TIMES[i]) <= now) {
          portionsDone = i + 1;
          lastMeal = String(MEAL_TIMES[i]);
        }
      }
      // Próxima comida
      for (int i = 0; i < PORTIONS_TOTAL; i++) {
        if (String(MEAL_TIMES[i]) > now) {
          nextMeal = String(MEAL_TIMES[i]);
          break;
        }
      }
      // Si ya pasaron todas las comidas, la próxima es mañana a la primera hora
      if (nextMeal == "--:--") {
        nextMeal = String(MEAL_TIMES[0]) + " (mañana)";
      }
    }
    vTaskDelay(1000 / portTICK_PERIOD_MS);
  }
}

// ════════════════════════════════════════════════════════
// TAREA SENSORES — lee peso y ultrasónico cada 2 s
// ════════════════════════════════════════════════════════
void sensorTask(void* param) {
  while (true) {

    // *** REEMPLAZÁ ESTAS LÍNEAS CON TU LECTURA REAL ***

    // --- Sensor de peso HX711 (celda de carga) ---
    // Ejemplo con librería HX711:
    //   #include "HX711.h"
    //   HX711 scale;
    //   scale.begin(DOUT_PIN, CLK_PIN);
    //   foodGrams = scale.get_units(5);  // promedio de 5 lecturas
    //
    // Potenciómetro en GPIO13 → 0..500g (provisional hasta celda de carga)
    const int samples = 8;
    long adcSum = 0;
    for (int i = 0; i < samples; i++) {
      adcSum += analogRead(POT_FOOD_PIN);
    }
    int raw = adcSum / samples;
    foodGrams = (raw / 4095.0f) * FOOD_MAX_GRAMS;
    foodGrams = constrain(foodGrams, 0.0f, FOOD_MAX_GRAMS);
    Serial.printf("[Pot GPIO%d] ADC=%d  peso=%.1fg  (%.0f%%)\n",
                  POT_FOOD_PIN, raw, foodGrams, (foodGrams / FOOD_MAX_GRAMS) * 100.0f);

    // --- Sensor ultrasónico HC-SR04 (compartimiento desecho) ---
    // Ejemplo:
    //   digitalWrite(TRIG_PIN, LOW); delayMicroseconds(2);
    //   digitalWrite(TRIG_PIN, HIGH); delayMicroseconds(10);
    //   digitalWrite(TRIG_PIN, LOW);
    //   long duration = pulseIn(ECHO_PIN, HIGH);
    //   float distanceCm = duration * 0.034 / 2;
    //   float maxDepthCm = 20.0;  // profundidad total del compartimiento
    //   wastePct = (int)(((maxDepthCm - distanceCm) / maxDepthCm) * 100);
    //   wastePct = constrain(wastePct, 0, 100);
    //
    // Por ahora, valor simulado:
    wastePct = 45 + random(-2, 2);

    // *** FIN DE SECCIÓN A REEMPLAZAR ***

    vTaskDelay(2000 / portTICK_PERIOD_MS);
  }
}

// ════════════════════════════════════════════════════════
// SETUP
// ════════════════════════════════════════════════════════
void setup() {
  Serial.begin(115200);
  Serial.setDebugOutput(true);
  Serial.println();

  // ── Cámara ───────────────────────────────────────────
  camera_config_t config;
  config.ledc_channel  = LEDC_CHANNEL_0;
  config.ledc_timer    = LEDC_TIMER_0;
  config.pin_d0        = Y2_GPIO_NUM;
  config.pin_d1        = Y3_GPIO_NUM;
  config.pin_d2        = Y4_GPIO_NUM;
  config.pin_d3        = Y5_GPIO_NUM;
  config.pin_d4        = Y6_GPIO_NUM;
  config.pin_d5        = Y7_GPIO_NUM;
  config.pin_d6        = Y8_GPIO_NUM;
  config.pin_d7        = Y9_GPIO_NUM;
  config.pin_xclk      = XCLK_GPIO_NUM;
  config.pin_pclk      = PCLK_GPIO_NUM;
  config.pin_vsync     = VSYNC_GPIO_NUM;
  config.pin_href      = HREF_GPIO_NUM;
  config.pin_sccb_sda  = SIOD_GPIO_NUM;
  config.pin_sccb_scl  = SIOC_GPIO_NUM;
  config.pin_pwdn      = PWDN_GPIO_NUM;
  config.pin_reset     = RESET_GPIO_NUM;
  config.xclk_freq_hz  = 20000000;
  config.frame_size    = FRAMESIZE_UXGA;
  config.pixel_format  = PIXFORMAT_JPEG;
  config.grab_mode     = CAMERA_GRAB_WHEN_EMPTY;
  config.fb_location   = CAMERA_FB_IN_PSRAM;
  config.jpeg_quality  = 12;
  config.fb_count      = 1;

  if (psramFound()) {
    config.jpeg_quality = 10;
    config.fb_count     = 2;
    config.grab_mode    = CAMERA_GRAB_LATEST;
  } else {
    config.frame_size  = FRAMESIZE_SVGA;
    config.fb_location = CAMERA_FB_IN_DRAM;
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Error cámara: 0x%x\n", err);
    return;
  }

  sensor_t* s = esp_camera_sensor_get();
  if (s->id.PID == OV3660_PID) {
    s->set_vflip(s, 1);
    s->set_brightness(s, 1);
    s->set_saturation(s, -2);
  }
  // Resolución más alta
  s->set_framesize(s, FRAMESIZE_VGA);       // 640x480 — buen balance calidad/fluidez
                                           // Opciones: FRAMESIZE_SVGA (800x600)
                                           //           FRAMESIZE_XGA  (1024x768)
                                           //           FRAMESIZE_SXGA (1280x1024) — lento

  // Calidad JPEG (0=mejor calidad, 63=peor)
  s->set_quality(s, 6);                     // 4-10 es buena calidad, default es 10-12

  // Brillo, contraste, saturación (-2 a +2)
  s->set_brightness(s, 1);
  s->set_contrast(s, 1);
  s->set_saturation(s, 1);

  // Reducir ruido en poca luz
  s->set_denoise(s, 1);

  // Balance de blancos automático
  s->set_whitebal(s, 1);
  s->set_awb_gain(s, 1);
  s->set_wb_mode(s, 0);                     // 0=auto, 1=soleado, 2=nublado, 3=oficina, 4=casa

  // Exposición automática
  s->set_exposure_ctrl(s, 1);
  s->set_aec2(s, 1);                        // AEC mejorado
  s->set_ae_level(s, 0);                    // -2 a +2

  // Ganancia automática
  s->set_gain_ctrl(s, 1);
  s->set_agc_gain(s, 0);

#if defined(LED_GPIO_NUM)
  setupLedFlash();
#endif

  // ── WiFi ────────────────────────────────────────────
  WiFi.begin(ssid, password);
  WiFi.setSleep(false);
  Serial.print("Conectando a WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500); Serial.print(".");
  }
  Serial.println("\nWiFi OK — IP: " + WiFi.localIP().toString());

  // ── NTP ─────────────────────────────────────────────
  configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);

  // ── Historial de ejemplo (eliminar en producción) ──
  history[0] = {"08:02", 250, true};
  history[1] = {"13:01", 200, true};
  history[2] = {"20:05", 180, false};
  historyCount = 3;

  // ── ADC potenciómetro (rango 0–3.3V) ───────────────
  analogSetAttenuation(ADC_11db);

  // ── Tareas ──────────────────────────────────────────
  xTaskCreate(timeTask,   "timeTask",   4096, NULL, 1, NULL);
  xTaskCreate(sensorTask, "sensorTask", 4096, NULL, 1, NULL);

  // ── Servidor ────────────────────────────────────────
  startPetFeederServer();

  Serial.println("PetFeeder listo en: http://" + WiFi.localIP().toString());
}

void loop() {
  delay(10000);
}
