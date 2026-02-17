#include "cJSON.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <stdbool.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#define WIFI_SSID "HIMEX05"
#define WIFI_PASSWORD ""
#define API_KEY "AIzaSyC0QXSueqoRyz3AXzqTzsXVOs334sDOSS0"
#define FIREBASE_PROJECT_ID "machine-cycle-time"
#define FIRESTORE_BASE_URL                                                     \
  "https://firestore.googleapis.com/v1/projects/" FIREBASE_PROJECT_ID          \
  "/databases/(default)/documents"
#define TZ_TIJUANA "PST8PDT,M3.2.0/2,M11.1.0/2"
#define WIFI_CONNECT_TIMEOUT_MS 60000 // 60 segundos
#define NTP_WAIT_TIMEOUT_MS 15000     // 15 segundos
#define WIFI_RETRY_INTERVAL_MS 5000   // 5 segundos entre reintentos
#define HTTP_TIMEOUT_MS 15000         // 15 segundos para Firebase
#define PIN_SENSOR_GPIO 33
#define TIEMPO_MINIMO 0.1f
#define TIEMPO_MAXIMO 600.0f

// Logging
static const char *TAG = "MACHINE_CYCLE";

// ===================== TIPOS =====================
typedef struct {
  float voltage;
  bool isActive;
} VoltageReading;

typedef enum { ESPERANDO_PRIMER_PALLET, MIDIENDO_CICLO } EstadoSistema;

// ===================== VARIABLES GLOBALES =====================
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT BIT1

// ADC handles
static adc_oneshot_unit_handle_t adc1_handle = NULL;
#define PIN_SENSOR_CHANNEL ADC_CHANNEL_5
#define VOLTAGE_REF 3.3f
#define VOLTAGE_MAX 5.0f
#define ADC_RESOLUTION 4095
#define SAMPLES 6
#define VOLTAGE_THRESHOLD 2.5f

static bool time_synced = false;
static int64_t tInicioCiclo = 0;
static int64_t tInicioCT = 0;
static int64_t tFinCT = 0;
static float ultimoCT = 0;
static float ultimoTT = 0;
static int32_t medicionesCiclo_Hoy = 0;
static char ultimaFechaGuardada[16] = "";
static bool palletPresente = false;
static EstadoSistema estadoActual = ESPERANDO_PRIMER_PALLET;

// ===================== PERSISTENCIA (NVS) =====================
static void save_stats(void) {
  nvs_handle_t my_handle;
  esp_err_t err = nvs_open("storage", NVS_READWRITE, &my_handle);
  if (err != ESP_OK)
    return;

  nvs_set_i32(my_handle, "mediciones", medicionesCiclo_Hoy);
  nvs_set_str(my_handle, "fecha", ultimaFechaGuardada);
  nvs_commit(my_handle);
  nvs_close(my_handle);
}

static void load_stats(void) {
  nvs_handle_t my_handle;
  esp_err_t err = nvs_open("storage", NVS_READONLY, &my_handle);
  if (err != ESP_OK)
    return;

  nvs_get_i32(my_handle, "mediciones", &medicionesCiclo_Hoy);
  size_t required_size;
  nvs_get_str(my_handle, "fecha", NULL, &required_size);
  if (required_size < sizeof(ultimaFechaGuardada)) {
    nvs_get_str(my_handle, "fecha", ultimaFechaGuardada, &required_size);
  }
  nvs_close(my_handle);
  ESP_LOGI(TAG, " Stats cargados - Fecha: %s, Mediciones: %d",
           ultimaFechaGuardada, medicionesCiclo_Hoy);
}

// Buffer para mediciones pendientes
#define MAX_PENDING_CYCLES 200
typedef struct {
  float ct;
  float tt;
  float total;
  time_t timestamp;
  bool has_valid_time;
} PendingCycle;

static PendingCycle pending_cycles[MAX_PENDING_CYCLES];
static int pending_count = 0;
static SemaphoreHandle_t pending_mutex = NULL;

// ===================== NUEVA PERSISTENCIA NVS PARA CICLOS PENDIENTES
// =====================
static void save_pending_to_nvs(void) {
  if (pending_mutex == NULL)
    return;
  if (xSemaphoreTake(pending_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    nvs_handle_t h;
    if (nvs_open("pending", NVS_READWRITE, &h) == ESP_OK) {
      nvs_set_i32(h, "count", pending_count);
      if (pending_count > 0) {
        nvs_set_blob(h, "cycles", pending_cycles,
                     sizeof(PendingCycle) * pending_count);
      }
      nvs_commit(h);
      nvs_close(h);
    }
    xSemaphoreGive(pending_mutex);
  }
}

static void load_pending_from_nvs(void) {
  if (pending_mutex == NULL)
    pending_mutex = xSemaphoreCreateMutex();
  if (xSemaphoreTake(pending_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    nvs_handle_t h;
    if (nvs_open("pending", NVS_READONLY, &h) == ESP_OK) {
      int32_t count = 0;
      nvs_get_i32(h, "count", &count);
      if (count > 0 && count <= MAX_PENDING_CYCLES) {
        size_t size = sizeof(PendingCycle) * count;
        if (nvs_get_blob(h, "cycles", pending_cycles, &size) == ESP_OK) {
          pending_count = count;
          ESP_LOGI(TAG, " Cargados %d ciclos pendientes de NVS", pending_count);
        }
      }
      nvs_close(h);
    }
    xSemaphoreGive(pending_mutex);
  }
}

static bool timeLooksValid(void) {
  time_t now = time(NULL);
  return now > 1700000000; // ~ 2023-11
}

static void timestampLocalISO(char *buffer, size_t size) {
  struct tm timeinfo;
  time_t now = time(NULL);
  localtime_r(&now, &timeinfo);
  strftime(buffer, size, "%Y-%m-%dT%H:%M:%S", &timeinfo);
}

static void timestampUtcRFC3339(char *buffer, size_t size) {
  struct tm timeinfo;
  time_t now = time(NULL);
  gmtime_r(&now, &timeinfo);
  strftime(buffer, size, "%Y-%m-%dT%H:%M:%SZ", &timeinfo);
}

static void fechaLocalYYYYMMDD(char *buffer, size_t size) {
  struct tm timeinfo;
  time_t now = time(NULL);
  localtime_r(&now, &timeinfo);
  strftime(buffer, size, "%Y-%m-%d", &timeinfo);
}

// Extraer hora local HH:MM:SS
static void horaLocalHHMMSS(char *buffer, size_t size) {
  struct tm timeinfo;
  time_t now = time(NULL);
  localtime_r(&now, &timeinfo);
  strftime(buffer, size, "%H:%M:%S", &timeinfo);
}

// Extraer solo hora (00-23) para path jerárquico
static void horaLocal_HH(char *buffer, size_t size) {
  struct tm timeinfo;
  time_t now = time(NULL);
  localtime_r(&now, &timeinfo);
  strftime(buffer, size, "%H", &timeinfo);
}

// Generar ID único: HH:MM:SS_randomhex
static void generate_unique_id(char *buffer, size_t size) {
  char hora[16];
  horaLocalHHMMSS(hora, sizeof(hora));

  // Generar 6 caracteres hex aleatorios
  uint32_t random = esp_random();
  snprintf(buffer, size, "%s_%06x", hora, (unsigned int)(random & 0xFFFFFF));
}

// Callback cuando se sincroniza el tiempo
static void time_sync_notification_cb(struct timeval *tv) {
  ESP_LOGI(TAG, " Tiempo sincronizado vía NTP");
  time_synced = true;
}

// ===================== WIFI EVENT HANDLERS =====================
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data) {
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (event_base == WIFI_EVENT &&
             event_id == WIFI_EVENT_STA_DISCONNECTED) {
    ESP_LOGW(TAG, " WiFi desconectado, reintentando...");
    esp_wifi_connect();
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
  } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    ESP_LOGI(TAG, " WiFi conectado - IP: " IPSTR, IP2STR(&event->ip_info.ip));

    // Obtener RSSI
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
      ESP_LOGI(TAG, "   RSSI: %d dBm", ap_info.rssi);
      if (ap_info.rssi < -80) {
        ESP_LOGW(TAG, "    Señal débil - considera antena externa");
      }
    }

    xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
  }
}

static void wifi_init_sta(void) {
  s_wifi_event_group = xEventGroupCreate();

  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  cfg.static_rx_buf_num = 16;  // Más buffers RX (default: 10)
  cfg.dynamic_rx_buf_num = 32; // Más buffers RX dinámicos
  // Quitar rx_ba_win manual para evitar conflictos (ADDBA/DELBA errors)
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  esp_event_handler_instance_t instance_any_id;
  esp_event_handler_instance_t instance_got_ip;
  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL,
      &instance_any_id));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL,
      &instance_got_ip));

  wifi_config_t wifi_config = {
      .sta =
          {
              .ssid = WIFI_SSID,
              .password = WIFI_PASSWORD,
              .threshold.authmode = WIFI_AUTH_OPEN,
              .scan_method =
                  WIFI_ALL_CHANNEL_SCAN, // Escanear TODOS los canales
              .sort_method =
                  WIFI_CONNECT_AP_BY_SIGNAL, // Conectar al más fuerte
              .threshold.rssi =
                  -127, // Aceptar señal muy débil (-127 = mínimo posible)
              .failure_retry_cnt = 10, // Reintentar 10 veces antes de fallar
          },
  };

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

  wifi_country_t country = {
      .cc = "MX",         // México (permite 20 dBm)
      .schan = 1,         // Canal inicial
      .nchan = 13,        // 13 canales disponibles
      .max_tx_power = 84, // 20 dBm (máximo)
      .policy = WIFI_COUNTRY_POLICY_MANUAL,
  };
  ESP_ERROR_CHECK(esp_wifi_set_country(&country));
  ESP_LOGI(TAG, " País configurado: MX (máx 20 dBm, 13 canales)");

  ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
  ESP_LOGI(TAG, " Power save DESACTIVADO (máximo rendimiento)");

  ESP_ERROR_CHECK(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20));
  ESP_LOGI(TAG, " Bandwidth: 20 MHz (mejor alcance)");

  ESP_ERROR_CHECK(esp_wifi_start());

  // Aumentar agresividad de reconexión y potencia
  esp_wifi_set_max_tx_power(84); // 20dBm

  // Forzar 802.11b para máximo alcance si la señal es crítica
  // WIFI_PROTOCOL_11B tiene mejor sensibilidad que N
  ESP_ERROR_CHECK(esp_wifi_set_protocol(
      WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N));
  ESP_LOGI(TAG, " Protocolo: 802.11b/g/n (compatible con routers)");

  ESP_LOGI(TAG, "\n╔═══════════════════════════════════════════════════════╗");
  ESP_LOGI(TAG, "║  WiFi ULTRA-OPTIMIZADO para señal débil              ║");
  ESP_LOGI(TAG, "╚═══════════════════════════════════════════════════════╝");
  ESP_LOGI(TAG, " Conectando a: %s ...", WIFI_SSID);
}

static void initialize_sntp(void) {
  ESP_LOGI(TAG, " Inicializando SNTP...");

  esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
  esp_sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);     // Sincronización INMEDIATA
  esp_sntp_setservername(0, "time.google.com");     // Rápido y confiable
  esp_sntp_setservername(1, "time.cloudflare.com"); // Fallback rápido
  esp_sntp_setservername(2, "pool.ntp.org");        // Fallback global
  esp_sntp_set_time_sync_notification_cb(time_sync_notification_cb);
  esp_sntp_init();

  // Configurar zona horaria
  setenv("TZ", TZ_TIJUANA, 1);
  tzset();
}

static void init_adc(void) {
  // Configurar ADC oneshot
  adc_oneshot_unit_init_cfg_t init_config = {
      .unit_id = ADC_UNIT_1,
  };
  ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_config, &adc1_handle));

  // Configurar canal
  adc_oneshot_chan_cfg_t config = {
      .bitwidth = ADC_BITWIDTH_12,
      .atten = ADC_ATTEN_DB_12,
  };
  ESP_ERROR_CHECK(
      adc_oneshot_config_channel(adc1_handle, PIN_SENSOR_CHANNEL, &config));

  ESP_LOGI(TAG, " ADC configurado en GPIO%d (ESP32 WROVER)", PIN_SENSOR_GPIO);
}

static float readVoltageFast(void) {
  if (adc1_handle == NULL) {
    return 0.0f;
  }

  long sum = 0;
  int adc_raw;

  for (int i = 0; i < SAMPLES; i++) {
    if (adc_oneshot_read(adc1_handle, PIN_SENSOR_CHANNEL, &adc_raw) == ESP_OK) {
      sum += adc_raw;
    }
    esp_rom_delay_us(300);
  }

  float avg = (float)sum / SAMPLES;
  float divider = VOLTAGE_MAX / VOLTAGE_REF;
  return (avg * VOLTAGE_REF / ADC_RESOLUTION) * divider;
}

static VoltageReading checkSensor(void) {
  VoltageReading r;
  r.voltage = readVoltageFast();
  r.isActive = (r.voltage < VOLTAGE_THRESHOLD);
  return r;
}

// ===================== FIREBASE HTTP CLIENT =====================
static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
  switch (evt->event_id) {
  case HTTP_EVENT_ERROR:
    ESP_LOGD(TAG, "HTTP_EVENT_ERROR");
    break;
  case HTTP_EVENT_ON_DATA:
    if (!esp_http_client_is_chunked_response(evt->client)) {
      ESP_LOGD(TAG, "HTTP Response: %.*s", evt->data_len, (char *)evt->data);
    }
    break;
  default:
    break;
  }
  return ESP_OK;
}

// Crear documento en Firebase con path jerárquico opcional
// Si documentId es NULL, Firebase genera ID automático
// Si documentId se proporciona, se usa ese ID específico
static bool firebase_create_document(const char *collection_path,
                                     const char *documentId, cJSON *fields) {
  char url[512];

  if (documentId != NULL) {
    // POST con parámetro documentId para crear con ID específico
    snprintf(url, sizeof(url), "%s/%s?documentId=%s&key=%s", FIRESTORE_BASE_URL,
             collection_path, documentId, API_KEY);
  } else {
    // Path sin ID, Firebase genera automático
    snprintf(url, sizeof(url), "%s/%s?key=%s", FIRESTORE_BASE_URL,
             collection_path, API_KEY);
  }

  cJSON *root = cJSON_CreateObject();
  cJSON_AddItemToObject(root, "fields", fields);
  char *json_str = cJSON_PrintUnformatted(root);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .event_handler = http_event_handler,
      .timeout_ms = HTTP_TIMEOUT_MS,
      .skip_cert_common_name_check = true,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };

  esp_http_client_handle_t client = esp_http_client_init(&config);
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, json_str, strlen(json_str));

  esp_err_t err = esp_http_client_perform(client);
  int status_code = esp_http_client_get_status_code(client);

  esp_http_client_cleanup(client);
  cJSON_Delete(root);
  free(json_str);

  if (err == ESP_OK && (status_code == 200 || status_code == 201)) {
    return true;
  } else {
    ESP_LOGE(TAG, " Firebase error: %s, status: %d", esp_err_to_name(err),
             status_code);
    return false;
  }
}

// Helper para crear campos Firestore
static cJSON *create_firestore_string(const char *value) {
  cJSON *obj = cJSON_CreateObject();
  cJSON_AddStringToObject(obj, "stringValue", value);
  return obj;
}

static cJSON *create_firestore_double(double value) {
  cJSON *obj = cJSON_CreateObject();
  cJSON_AddNumberToObject(obj, "doubleValue", value);
  return obj;
}

static cJSON *create_firestore_int(int value) {
  cJSON *obj = cJSON_CreateObject();
  cJSON_AddNumberToObject(obj, "integerValue", value);
  return obj;
}

static cJSON *create_firestore_timestamp(const char *value) {
  cJSON *obj = cJSON_CreateObject();
  cJSON_AddStringToObject(obj, "timestampValue", value);
  return obj;
}

// ===================== BUFFER DE CICLOS =====================
static void enqueueCycle(float ct, float tt, float total) {
  if (pending_mutex == NULL) {
    pending_mutex = xSemaphoreCreateMutex();
  }

  if (xSemaphoreTake(pending_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    if (pending_count < MAX_PENDING_CYCLES) {
      pending_cycles[pending_count].ct = ct;
      pending_cycles[pending_count].tt = tt;
      pending_cycles[pending_count].total = total;
      pending_cycles[pending_count].timestamp = time(NULL);
      pending_cycles[pending_count].has_valid_time = timeLooksValid();
      pending_count++;
      ESP_LOGI(TAG, " Ciclo encolado (%d pendientes)", pending_count);
      save_pending_to_nvs(); // Guardar en flash de inmediato
    } else {
      ESP_LOGW(TAG, " Buffer lleno - descartando ciclo antiguo");
      // Descartar el más antiguo (circular buffer)
      memmove(&pending_cycles[0], &pending_cycles[1],
              sizeof(PendingCycle) * (MAX_PENDING_CYCLES - 1));
      pending_cycles[MAX_PENDING_CYCLES - 1].ct = ct;
      pending_cycles[MAX_PENDING_CYCLES - 1].tt = tt;
      pending_cycles[MAX_PENDING_CYCLES - 1].total = total;
      pending_cycles[MAX_PENDING_CYCLES - 1].timestamp = time(NULL);
      pending_cycles[MAX_PENDING_CYCLES - 1].has_valid_time = timeLooksValid();
      save_pending_to_nvs();
    }
    xSemaphoreGive(pending_mutex);
  }
}

// ===================== GUARDAR CICLO CON ESTRUCTURA JERÁRQUICA
// =====================
static void guardarCicloCompleto(float ct, float tt, float total) {
  // Validar tiempos
  if (total < TIEMPO_MINIMO || total > TIEMPO_MAXIMO) {
    ESP_LOGW(TAG, " Ciclo descartado: %.2fs fuera de rango", total);
    return;
  }

  char fecha_actual[16];
  fechaLocalYYYYMMDD(fecha_actual, sizeof(fecha_actual));

  // Lógica de reseteo diario
  if (strcmp(fecha_actual, ultimaFechaGuardada) != 0) {
    ESP_LOGI(TAG, " Nuevo día detectado (%s). Reseteando contador.",
             fecha_actual);
    medicionesCiclo_Hoy = 1;
    strcpy(ultimaFechaGuardada, fecha_actual);
  } else {
    medicionesCiclo_Hoy++;
  }

  // Guardar en NVS de inmediato
  save_stats();

  // Verificar WiFi
  EventBits_t bits = xEventGroupGetBits(s_wifi_event_group);
  if (!(bits & WIFI_CONNECTED_BIT)) {
    ESP_LOGW(TAG, " Ciclo #%d encolado (sin WiFi)", medicionesCiclo_Hoy);
    enqueueCycle(ct, tt, total);
    return;
  }

  // Si no hay NTP, encolar también
  if (!time_synced) {
    ESP_LOGW(TAG, " Ciclo #%d encolado (sin NTP)", medicionesCiclo_Hoy);
    enqueueCycle(ct, tt, total);
    return;
  }

  // Generar timestamps
  char timestamp_utc[32];
  char timestamp_local[32];
  char fecha[16];     // YYYY-MM-DD
  char hora[4];       // HH (00-23)
  char unique_id[32]; // HH:MM:SS_abc123

  timestampUtcRFC3339(timestamp_utc, sizeof(timestamp_utc));
  timestampLocalISO(timestamp_local, sizeof(timestamp_local));
  fechaLocalYYYYMMDD(fecha, sizeof(fecha));
  horaLocal_HH(hora, sizeof(hora));
  generate_unique_id(unique_id, sizeof(unique_id));

  // Construir path jerárquico completo con subcollections:
  // maquinas/maquina_001/fechas/2026-02-12/horas/13/lecturas
  char collection_path[256];
  snprintf(collection_path, sizeof(collection_path),
           "maquinas/maquina_001/fechas/%s/horas/%s/lecturas", fecha, hora);

  // Crear documento con campos (incluye fecha y hora para consultas)
  cJSON *fields = cJSON_CreateObject();
  cJSON_AddItemToObject(fields, "fecha", create_firestore_string(fecha));
  cJSON_AddItemToObject(fields, "hora", create_firestore_string(hora));
  cJSON_AddItemToObject(fields, "timestamp",
                        create_firestore_timestamp(timestamp_utc));
  cJSON_AddItemToObject(fields, "timestampLocal",
                        create_firestore_string(timestamp_local));
  cJSON_AddItemToObject(fields, "CT", create_firestore_double(ct));
  cJSON_AddItemToObject(fields, "TT", create_firestore_double(tt));
  cJSON_AddItemToObject(fields, "tiempoTotal", create_firestore_double(total));
  cJSON_AddItemToObject(fields, "numeroMedicion",
                        create_firestore_int(medicionesCiclo_Hoy));

  // Guardar con ID único (HH:MM:SS_abc123)
  if (firebase_create_document(collection_path, unique_id, fields)) {
    ESP_LOGI(TAG, " [%s] Ciclo #%d: %.2fs (CT:%.2f TT:%.2f)", fecha,
             medicionesCiclo_Hoy, total, ct, tt);
  } else {
    ESP_LOGW(TAG, " Error subiendo - encolando ciclo #%d", medicionesCiclo_Hoy);
    enqueueCycle(ct, tt, total);
  }
}

// ===================== TAREA DE SUBIDA EN SEGUNDO PLANO =====================
static void uploadTask(void *pvParameters) {
  // Registrar esta tarea en el Task Watchdog
  esp_task_wdt_add(NULL);

  while (1) {
    esp_task_wdt_reset();            // Resetear watchdog en cada iteración
    vTaskDelay(pdMS_TO_TICKS(5000)); // Intentar cada 5 segundos

    EventBits_t bits = xEventGroupGetBits(s_wifi_event_group);
    if (!(bits & WIFI_CONNECTED_BIT)) {
      continue; // Sin WiFi, esperar
    }

    if (pending_mutex != NULL &&
        xSemaphoreTake(pending_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      while (pending_count > 0) {
        PendingCycle *cycle = &pending_cycles[0];

        // Preparar timestamps y fecha
        char timestamp_utc[32];
        char timestamp_local[32];
        char fecha[16]; // YYYY-MM-DD
        char hora[4];   // HH (00-23)
        char unique_id[32];

        if (cycle->has_valid_time) {
          struct tm timeinfo;
          gmtime_r(&cycle->timestamp, &timeinfo);
          strftime(timestamp_utc, sizeof(timestamp_utc), "%Y-%m-%dT%H:%M:%SZ",
                   &timeinfo);
          localtime_r(&cycle->timestamp, &timeinfo);
          strftime(timestamp_local, sizeof(timestamp_local),
                   "%Y-%m-%dT%H:%M:%S", &timeinfo);
          strftime(fecha, sizeof(fecha), "%Y-%m-%d", &timeinfo);
          strftime(hora, sizeof(hora), "%H", &timeinfo);
          strftime(unique_id, sizeof(unique_id), "%H:%M:%S", &timeinfo);
          // Añadir random al ID
          uint32_t random = esp_random();
          char temp[48];
          snprintf(temp, sizeof(temp), "%s_%06x", unique_id,
                   (unsigned int)(random & 0xFFFFFF));
          strcpy(unique_id, temp);
        } else {
          strcpy(timestamp_utc, "1970-01-01T00:00:00Z");
          strcpy(timestamp_local, "NO_SYNC");
          strcpy(fecha, "1970-01-01");
          strcpy(hora, "00");
          snprintf(unique_id, sizeof(unique_id), "nosync_%06x",
                   (unsigned int)(esp_random() & 0xFFFFFF));
        }

        // Construir path jerárquico completo con subcollections
        char collection_path[256];
        snprintf(collection_path, sizeof(collection_path),
                 "maquinas/maquina_001/fechas/%s/horas/%s/lecturas", fecha,
                 hora);

        cJSON *fields = cJSON_CreateObject();
        cJSON_AddItemToObject(fields, "fecha", create_firestore_string(fecha));
        cJSON_AddItemToObject(fields, "hora", create_firestore_string(hora));
        cJSON_AddItemToObject(fields, "timestamp",
                              create_firestore_timestamp(timestamp_utc));
        cJSON_AddItemToObject(fields, "timestampLocal",
                              create_firestore_string(timestamp_local));
        cJSON_AddItemToObject(fields, "CT", create_firestore_double(cycle->ct));
        cJSON_AddItemToObject(fields, "TT", create_firestore_double(cycle->tt));
        cJSON_AddItemToObject(fields, "tiempoTotal",
                              create_firestore_double(cycle->total));

        if (firebase_create_document(collection_path, unique_id, fields)) {
          ESP_LOGI(TAG, " [%s] Ciclo pendiente subido (quedan %d)", fecha,
                   pending_count - 1);
          // Remover del buffer
          memmove(&pending_cycles[0], &pending_cycles[1],
                  sizeof(PendingCycle) * (pending_count - 1));
          pending_count--;
          save_pending_to_nvs(); // Actualizar NVS después de cada subida
                                 // exitosa

          // Pausa corta entre subidas para no saturar si hay muchos
          vTaskDelay(pdMS_TO_TICKS(100));
        } else {
          ESP_LOGW(TAG, " Error subiendo - reintentando en 5s");
          break; // Salir del while, reintentar después
        }
      }
      xSemaphoreGive(pending_mutex);
    }
  }
}

// ===================== MEASUREMENT TASK (CORE 0) =====================
static void measurementTask(void *pvParameters) {
  int64_t last_debug = 0;
  bool sensorDebounced = false; // Estado filtrado del sensor
  int64_t lastStateChange = 0;
  const int64_t DEBOUNCE_MS = 50;

  ESP_LOGI(TAG, " Tarea de medición iniciada en Core 0 (10ms + debouncing)");

  while (1) {
    VoltageReading sensor = checkSensor();
    int64_t now_ms = esp_timer_get_time() / 1000;

    // --- FILTRADO / DEBOUNCING ---
    if (sensor.isActive != sensorDebounced) {
      if ((now_ms - lastStateChange) > DEBOUNCE_MS) {
        sensorDebounced = sensor.isActive;
        lastStateChange = now_ms;

        // Ejecutar lógica solo cuando el estado debounced cambie
        if (estadoActual == ESPERANDO_PRIMER_PALLET) {
          if (sensorDebounced) {
            ESP_LOGI(TAG, "\n🟢 PRIMER PALLET DETECTADO\n");
            tInicioCiclo = now_ms;
            tInicioCT = now_ms;
            palletPresente = true;
            estadoActual = MIDIENDO_CICLO;
          }
        } else if (estadoActual == MIDIENDO_CICLO) {
          if (sensorDebounced && !palletPresente) {
            // NUEVO PALLET (El ciclo anterior terminó)
            int64_t tFinCiclo = now_ms;
            ultimoTT = (tFinCiclo - tFinCT) / 1000.0f;
            float total = (tFinCiclo - tInicioCiclo) / 1000.0f;

            ESP_LOGI(TAG, "\n🔵 NUEVO PALLET DETECTADO");
            ESP_LOGI(TAG, "   └─ Ciclo anterior completado (TT: %.2f)\n",
                     ultimoTT);

            guardarCicloCompleto(ultimoCT, ultimoTT, total);

            tInicioCiclo = now_ms;
            tInicioCT = now_ms;
            palletPresente = true;
          } else if (!sensorDebounced && palletPresente) {
            // PALLET SALIÓ (Tiempo de transporte inicia ahora)
            tFinCT = now_ms;
            ultimoCT = (tFinCT - tInicioCT) / 1000.0f;

            ESP_LOGI(TAG, "\n🟡 PALLET SALIÓ (Operación terminada)");
            ESP_LOGI(TAG, "   ├─ CT: %.2f segundos", ultimoCT);
            ESP_LOGI(TAG, "   └─ Esperando siguiente pallet...\n");

            palletPresente = false;
          }
        }
      }
    }

    // Debug periódico
    if ((now_ms - last_debug) > 8000) {
      EventBits_t bits = xEventGroupGetBits(s_wifi_event_group);
      bool wifi_ok = (bits & WIFI_CONNECTED_BIT) != 0;

      if (estadoActual == ESPERANDO_PRIMER_PALLET) {
        ESP_LOGI(TAG,
                 "[DEBUG] Esperando | Sensor: %.2fV (%s) | WiFi: %s | NTP: %s",
                 sensor.voltage, sensorDebounced ? "ON" : "OFF",
                 wifi_ok ? "✓" : "✗", time_synced ? "✓" : "✗");
      } else {
        float ciclo_actual = (now_ms - tInicioCiclo) / 1000.0f;
        ESP_LOGI(TAG,
                 "[DEBUG] Ciclo: %.1fs | Pallet: %s | Sensor: %.2fV | WiFi: %s",
                 ciclo_actual, palletPresente ? "PRESENTE" : "AUSENTE",
                 sensor.voltage, wifi_ok ? "✓" : "✗");
      }
      last_debug = now_ms;
    }

    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// ===================== MONITORING TASK (CORE 0) =====================
static void monitorTask(void *pvParameters) {
  ESP_LOGI(TAG, " Tarea de monitoreo iniciada en Core 0");

  while (1) {
    vTaskDelay(pdMS_TO_TICKS(60000)); // Cada minuto

    // Memoria
    size_t free_heap = esp_get_free_heap_size();
    size_t min_heap = esp_get_minimum_free_heap_size();

    // WiFi
    wifi_ap_record_t ap_info;
    int8_t rssi = 0;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
      rssi = ap_info.rssi;
    }

    // Buffer
    int buffer_usage = 0;
    if (pending_mutex != NULL &&
        xSemaphoreTake(pending_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      buffer_usage = (pending_count * 100) / MAX_PENDING_CYCLES;
      xSemaphoreGive(pending_mutex);
    }

    ESP_LOGI(TAG,
             " STATS | Heap: %d KB | Min: %d KB | RSSI: %d dBm | Buffer: %d%%",
             free_heap / 1024, min_heap / 1024, rssi, buffer_usage);

    // Alertas
    if (free_heap < 50000) {
      ESP_LOGW(TAG, " Memoria baja!");
    }
    if (rssi < -80 && rssi != 0) {
      ESP_LOGW(TAG, " Señal WiFi débil!");
    }
    if (buffer_usage > 80) {
      ESP_LOGW(TAG, " Buffer casi lleno (%d%%)!", buffer_usage);
    }
  }
}

// ===================== MAIN =====================
void app_main(void) {
  // Inicializar NVS
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  // Cargar estadísticas guardadas y ciclos pendientes
  load_stats();
  load_pending_from_nvs();

  ESP_LOGI(TAG, "\n╔═══════════════════════════════════════════════════════╗");
  ESP_LOGI(TAG, "║  MEDICIÓN DE CICLOS - ESP32 WROVER KIT (Dual-Core)   ║");
  ESP_LOGI(TAG, "╚═══════════════════════════════════════════════════════╝\n");

  ESP_LOGI(TAG, " Sistema optimizado para ESP32 WROVER Kit");
  ESP_LOGI(TAG, "   Sensor conectado a GPIO%d", PIN_SENSOR_GPIO);

  // Configurar ADC
  init_adc();

  // Inicializar WiFi
  wifi_init_sta();

  // Esperar conexión WiFi
  ESP_LOGI(TAG, "Esperando conexión WiFi...");
  EventBits_t bits = xEventGroupWaitBits(
      s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE,
      pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));

  if (bits & WIFI_CONNECTED_BIT) {
    // Inicializar SNTP
    initialize_sntp();

    // Esperar sincronización de tiempo (máximo 15 segundos para señal débil)
    ESP_LOGI(TAG, " Esperando sincronización NTP (máx 15s)...");
    int retry = 0;
    while (!time_synced && retry < 30) { // 30 x 500ms = 15 segundos
      vTaskDelay(pdMS_TO_TICKS(500));
      retry++;
      if (retry % 6 == 0) { // Cada 3 segundos
        ESP_LOGI(TAG, "   NTP: intento %d/30...", retry);
      }
    }

    if (time_synced) {
      char time_buf[32];
      timestampLocalISO(time_buf, sizeof(time_buf));
      ESP_LOGI(TAG, "   Hora Tijuana: %s", time_buf);
    } else {
      ESP_LOGW(TAG, " NTP no sincronizó - continuando sin timestamp preciso");
      ESP_LOGW(TAG, "   Los ciclos se encolarán hasta que NTP sincronice");
    }
  } else {
    ESP_LOGW(TAG, " WiFi no conectó, continuando sin conexión");
  }

  ESP_LOGI(TAG, "\n Sistema listo - Iniciando tareas...\n");

  // Crear mutex para buffer si no existe
  if (pending_mutex == NULL) {
    pending_mutex = xSemaphoreCreateMutex();
  }

  // Inicializar Task Watchdog
  esp_task_wdt_config_t twdt_config = {
      .timeout_ms = 30000, // 30 segundos
      .trigger_panic = true,
  };
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
  esp_task_wdt_reconfigure(&twdt_config);
#else
  esp_task_wdt_init(twdt_config.timeout_ms, true);
#endif

  // CORE 0: Medición (PRIORIDAD ALTA - tiempo crítico)
  xTaskCreatePinnedToCore(measurementTask, "measurement", 4096, NULL,
                          10, // Prioridad ALTA
                          NULL,
                          0 // Core 0 (PRO_CPU)
  );

  // CORE 1: Upload (PRIORIDAD MEDIA)
  xTaskCreatePinnedToCore(uploadTask, "upload", 8192, NULL, 5, NULL,
                          1 // Core 1 (APP_CPU)
  );

  // CORE 1: Monitoreo (PRIORIDAD BAJA)
  xTaskCreatePinnedToCore(monitorTask, "monitor", 3072, NULL, 3, NULL,
                          1 // Core 1
  );

  ESP_LOGI(TAG, " Arquitectura dual-core iniciada:");
  ESP_LOGI(TAG, "   Core 0: Medición (prioridad 10)");
  ESP_LOGI(TAG, "   Core 1: Upload (prioridad 5) + Monitor (prioridad 3)\n");
}
