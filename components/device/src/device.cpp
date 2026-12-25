#include "device.h"
#include "auth.h"
#include "version.h"
#include "i_button.h"
#include "i_light_sensor.h"
#include "i_schedule.h"
#include "i_motion.h"
#include "i_sequence.h"
#include <algorithm>
#include <cstring>
#include <math.h>
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "device";

// конфиги автоматики храним blob'ом: строка в NVS ограничена 4000 байт,
// а полное расписание (7 дней × 5 интервалов) выходит за 5 КБ
std::string device::load_config(const char *key) {
  std::string raw = settings.get_blob_as_string(key, "");
  if (raw.empty()) raw = settings.get(key, "");   // старые прошивки писали строкой
  return raw;
}

bool device::save_config(const char *key, cJSON *json) {
  char *str = cJSON_PrintUnformatted(json);
  if (!str) return false;
  // ключ мог остаться строкой от старой прошивки — сносим его, чтобы не было двух типов под одним именем
  bool ok = settings.erase(key) && settings.set_blob(key, str, strlen(str));
  if (!ok) ESP_LOGE(TAG, "не удалось сохранить %s (%u байт)", key, (unsigned)strlen(str));
  free(str);
  return ok;
}

template <typename T>
void device::add_automation(const char *key) {
  std::string raw = load_config(key);
  if (raw.empty()) return;
  cJSON *cfg = cJSON_Parse(raw.c_str());
  if (!cfg) {
    ESP_LOGE(TAG, "%s: невалидный JSON в NVS", key);
    return;
  }
  auto item = std::make_unique<T>(this);
  item->from_json(cfg);
  cJSON_Delete(cfg);
  item->start();
  automations.push_back(std::move(item));
}

device::device() : settings(STORAGE_DEVICE, false) 
{
  owner_mutex = xSemaphoreCreateMutex();
  startup_manual_active = settings.get<uint8_t>(KEY_MANUAL_MODE, 0) != 0;
  manual_active = startup_manual_active;
  ESP_LOGI(TAG, "Режим управления при старте: %s", manual_active ? "ручной" : "автоматика");
  wled = new led();
  xTaskCreatePinnedToCore(led::task_entry, "Led", 6 * 1024, wled, 10, NULL, 1);
  xTaskCreatePinnedToCore(memory_task, "WatchDevice", 4 * 1024, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(auto_off_task_entry, "AutoOff", 3 * 1024, this, 2, &auto_off_task, 1);

  fs = new FileSystem();
  script_engine_start(wled, fs);

  add_automation<i_button>(KEY_BUTTON_CONFIG);
  add_automation<i_light_sensor>(KEY_LIGHT_SENSOR_CONFIG);
  add_automation<i_schedule>(KEY_SCHEDULE_CONFIG);
  add_automation<i_motion>(KEY_MOTION_CONFIG);
  add_automation<i_sequence>(KEY_SEQUENCE_CONFIG);
  automations_ready = true;
}

device::~device()
{

}

// Проверка полей конфига автоматики, которые нельзя сохранять как есть.
// Сейчас это только hold: слишком большое значение переполняет период
// таймера FreeRTOS и может уронить устройство при следующей загрузке.
static const char *validate_automation_section(const char *key, cJSON *item) {
  cJSON *action = cJSON_GetObjectItem(item, "action");
  if (!cJSON_IsObject(action)) return nullptr;

  // В режиме sequence_toggle поля hold/repeat не используются: не отклоняем
  // сохранение из-за скрытого значения, которое кнопка всё равно не читает.
  cJSON *command = cJSON_GetObjectItem(action, "command");
  if (cJSON_IsString(command) && strcmp(command->valuestring, "sequence_toggle") == 0) {
    return nullptr;
  }

  cJSON *hold = cJSON_GetObjectItem(action, "hold");
  if (!cJSON_IsNumber(hold)) return nullptr;

  int min_hold = (strcmp(key, "motion") == 0) ? 1 : 0;
  int v = hold->valueint;
  if (v < min_hold || v > (int)Automation::MAX_HOLD_SEC) {
    return (min_hold == 1) ? "hold: 1..7200 sec" : "hold: 0..7200 sec";
  }
  return nullptr;
}

static esp_err_t api_device_handler_post(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;
  device *contorller = (device*)req->user_ctx;
  char *buf = nullptr;
  if(getjson(req, &buf) == ESP_OK) {

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if(!root) {
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
      return ESP_FAIL;
    }

    static const struct { const char *json_key; const char *nvs_key; } sections[] = {
      { "button",       KEY_BUTTON_CONFIG },
      { "light_sensor", KEY_LIGHT_SENSOR_CONFIG },
      { "schedule",     KEY_SCHEDULE_CONFIG },
      { "motion",       KEY_MOTION_CONFIG },
      { "sequence",     KEY_SEQUENCE_CONFIG },
    };

    // Сначала проверяем все секции, чтобы не сохранить половину конфига.
    for (const auto &s : sections) {
      cJSON *item = cJSON_GetObjectItem(root, s.json_key);
      if (!cJSON_IsObject(item)) continue;
      const char *verr = validate_automation_section(s.json_key, item);
      if (verr) {
        cJSON_Delete(root);
        return send_json_status(req, "status", false, "error", verr);
      }
    }

    const char *failed = nullptr;
    bool saved = false;
    for (const auto &s : sections) {
      cJSON *item = cJSON_GetObjectItem(root, s.json_key);
      if (cJSON_IsNull(item)) {   // "секция": null — удалить конфиг с устройства
        if (!contorller->settings.erase(s.nvs_key)) {
          failed = s.json_key;
          break;
        }
        ESP_LOGI(TAG, "конфиг %s удалён", s.json_key);
        saved = true;
        continue;
      }
      if (!cJSON_IsObject(item)) continue;
      if (!contorller->save_config(s.nvs_key, item)) {
        failed = s.json_key;
        break;
      }
      saved = true;
    }
    cJSON_Delete(root);

    if (saved) contorller->settings.commit();

    // не перезагружаемся при ошибке: иначе клиент думает, что всё сохранилось
    if (failed) {
      char msg[64];
      snprintf(msg, sizeof(msg), "nvs write failed: %s", failed);
      return send_json_status(req, "status", false, "error", msg);
    }

    ESP_LOGI(TAG, "Сохранил изменения");
    send_json_status(req, "status", true, nullptr, nullptr);

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
  }
  return send_json_status(req, "status", false, "error", "fail parse json");
}

static esp_err_t api_device_handler_get(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;
  device *contorller = (device*)req->user_ctx;
  cJSON *root = cJSON_CreateObject();
  if(!root) return send_resp_json(NULL, req);

  char value[256];
  if (get_query_param(req, "config", value, sizeof(value))) {
    cJSON *button = cJSON_Parse(contorller->load_config(KEY_BUTTON_CONFIG).c_str());
    if (button) cJSON_AddItemToObject(root, "button", button);

    cJSON *light_sensor = cJSON_Parse(contorller->load_config(KEY_LIGHT_SENSOR_CONFIG).c_str());
    if (light_sensor) cJSON_AddItemToObject(root, "light_sensor", light_sensor);

    cJSON *schedule = cJSON_Parse(contorller->load_config(KEY_SCHEDULE_CONFIG).c_str());
    if (schedule) cJSON_AddItemToObject(root, "schedule", schedule);

    cJSON *motion = cJSON_Parse(contorller->load_config(KEY_MOTION_CONFIG).c_str());
    if (motion) cJSON_AddItemToObject(root, "motion", motion);

    cJSON *sequence = cJSON_Parse(contorller->load_config(KEY_SEQUENCE_CONFIG).c_str());
    if (sequence) cJSON_AddItemToObject(root, "sequence", sequence);

    return send_resp_json(root, req);
  }

  if (get_query_param(req, "info", value, sizeof(value))) {
    memory_info memory = getstatus();
    double temperature = round(memory.temperature * 100.0) / 100.0;
    cJSON_AddNumberToObject(root, "cpu_temp", temperature);

    cJSON *_memory = cJSON_CreateObject();
    if(!_memory) {
      cJSON_Delete(root);
      return send_resp_json(NULL, req);
    }
    
    cJSON_AddNumberToObject(_memory, "iram_total", memory.total);
    cJSON_AddNumberToObject(_memory, "iram_free", memory.free);
    cJSON_AddNumberToObject(_memory, "iram_min_free", memory.min_free);
    cJSON_AddNumberToObject(_memory, "psram_total", memory.psram_total);
    cJSON_AddNumberToObject(_memory, "psram_free", memory.psram_free);
    cJSON_AddNumberToObject(_memory, "psram_min_free", memory.psram_min_free);
    cJSON_AddItemToObject(root, "memory_info", _memory);

    std::string time_str = contorller->t_time.get_str_current_time();
    cJSON_AddStringToObject(root, "time", time_str.c_str());

    cJSON_AddStringToObject(root, "version", firmware_version());

    return send_resp_json(root, req);
  }
  
  if (get_query_param(req, "state", value, sizeof(value))) {
    cJSON_AddStringToObject(root, "current_owner", contorller->get_owner_name().c_str());
    for (const auto &item : contorller->automations) {
      Automation *obj = item.get();
      obj->get_state(root);
    }

    return send_resp_json(root, req);
  }

  if (get_query_param(req, "restart", value, sizeof(value))) {
    send_json_status(req, "status", true, nullptr, nullptr);
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
  }

  cJSON_Delete(root);
  httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Query param is missing");
  return ESP_FAIL;
}

static esp_err_t api_led_info_handler(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;
  device *controller = (device*)req->user_ctx;
  led *wLed = controller->get_led();
  cJSON *root = cJSON_CreateObject();
  if(root) {
    cJSON *settings = cJSON_CreateObject();
    if(settings) {
      cJSON_AddNumberToObject(settings, "led_count", wLed->get_count_led());
      cJSON_AddBoolToObject(settings, "save_mode", wLed->get_save_mode());
      cJSON_AddBoolToObject(settings, "manual", controller->is_manual());
      cJSON_AddBoolToObject(settings, "startup_manual", controller->is_startup_manual());
      cJSON_AddStringToObject(settings, "led_model", wLed->get_model() == LED_MODEL_WS2815 ? "ws2815" : "ws2812");
      cJSON_AddStringToObject(settings, "pixel_format", wLed->get_pixel_format() == LED_PIXEL_FORMAT_RGB ? "rgb" : "grb");

      LedStartConfig start = wLed->get_start_config();
      cJSON *start_cfg = cJSON_CreateObject();
      if (start_cfg) {
        cJSON_AddBoolToObject(start_cfg, "enabled", start.enabled != 0);
        cJSON_AddNumberToObject(start_cfg, "mode", start.mode);
        cJSON_AddNumberToObject(start_cfg, "speed", start.speed);
        cJSON_AddNumberToObject(start_cfg, "brightness", start.brightness);
        cJSON *start_color = cJSON_CreateObject();
        if (start_color) {
          cJSON_AddNumberToObject(start_color, "r", start.r);
          cJSON_AddNumberToObject(start_color, "g", start.g);
          cJSON_AddNumberToObject(start_color, "b", start.b);
          cJSON_AddItemToObject(start_cfg, "color", start_color);
        } else {
          cJSON_Delete(start_cfg);
          start_cfg = nullptr;
        }
      }
      if (!start_cfg) {
        cJSON_Delete(root);
        return send_resp_json(NULL, req);
      }
      cJSON_AddItemToObject(settings, "start_mode", start_cfg);
      cJSON_AddItemToObject(root, "settings", settings);
    } else {
      cJSON_Delete(root);
      return send_resp_json(NULL, req);
    }

    cJSON *state = cJSON_CreateObject();
    if(state) {
      cJSON_AddNumberToObject(state, "speed", wLed->get_speed());
      cJSON_AddNumberToObject(state, "mode", wLed->get_mode());
      cJSON_AddNumberToObject(state, "brightness", wLed->get_brightness());

      auto [r, g, b] = wLed->get_color();
      cJSON *color = cJSON_CreateObject();
      if(color) {
        cJSON_AddNumberToObject(color, "r", r);
        cJSON_AddNumberToObject(color, "g", g);
        cJSON_AddNumberToObject(color, "b", b);
        cJSON_AddItemToObject(state, "color", color);
      } else {
        cJSON_Delete(root);
        return send_resp_json(NULL, req);
      }

      cJSON_AddItemToObject(root, "state", state);
    }

    uint32_t auto_off_minutes = 0, auto_off_remaining = 0;
    bool auto_off_active = controller->get_auto_off(auto_off_minutes, auto_off_remaining);
    cJSON *auto_off = cJSON_CreateObject();
    if (auto_off) {
      cJSON_AddBoolToObject(auto_off, "active", auto_off_active);
      cJSON_AddNumberToObject(auto_off, "minutes", auto_off_minutes);
      cJSON_AddNumberToObject(auto_off, "remaining_s", auto_off_remaining);
      cJSON_AddItemToObject(root, "auto_off", auto_off);
    } else {
      cJSON_Delete(root);
      return send_resp_json(NULL, req);
    }

    cJSON *modes = cJSON_CreateArray();
    if(modes) {
      size_t effects_count = 0;
      const LedEffect *effects = wLed->effects(&effects_count);

      std::vector<LedEffect> sorted_effects(effects, effects + effects_count);
      std::sort(sorted_effects.begin(), sorted_effects.end(), [](const LedEffect &a, const LedEffect &b) { return a.id < b.id; });

      for (const auto &fx : sorted_effects) {
        cJSON *m = cJSON_CreateObject();
        if (m) {
          cJSON_AddNumberToObject(m, "id_mode", fx.id);
          cJSON_AddStringToObject(m, "name", fx.name.c_str());
          cJSON_AddItemToArray(modes, m);
        }
      }
      cJSON_AddItemToObject(root, "modes", modes);
    } else {
      cJSON_Delete(root);
      return send_resp_json(NULL, req);
    }
  }
  return send_resp_json(root, req);
}

// Разбор settings.start_mode из POST /api/led. Отсутствующие поля
// оставляют прежние значения (cfg уже заполнен текущей настройкой).
static const char *parse_start_config(cJSON *obj, LedStartConfig &cfg) {
  cJSON *j_enabled = cJSON_GetObjectItem(obj, "enabled");
  if (cJSON_IsBool(j_enabled)) cfg.enabled = cJSON_IsTrue(j_enabled) ? 1 : 0;

  cJSON *j_mode = cJSON_GetObjectItem(obj, "mode");
  if (j_mode) {
    if (!cJSON_IsNumber(j_mode) || j_mode->valueint < 0 || j_mode->valueint > 255) {
      return "start_mode: mode 0..255";
    }
    cfg.mode = (uint8_t)j_mode->valueint;
  }

  cJSON *j_speed = cJSON_GetObjectItem(obj, "speed");
  if (j_speed) {
    if (!cJSON_IsNumber(j_speed) || j_speed->valueint < 0 || j_speed->valueint > 100) {
      return "start_mode: speed 0..100";
    }
    cfg.speed = (uint8_t)j_speed->valueint;
  }

  cJSON *j_brightness = cJSON_GetObjectItem(obj, "brightness");
  if (j_brightness) {
    if (!cJSON_IsNumber(j_brightness) || j_brightness->valueint < 0 || j_brightness->valueint > 100) {
      return "start_mode: brightness 0..100";
    }
    cfg.brightness = (uint8_t)j_brightness->valueint;
  }

  cJSON *j_color = cJSON_GetObjectItem(obj, "color");
  if (j_color) {
    if (!cJSON_IsObject(j_color)) return "start_mode: color 0..255";
    cJSON *r = cJSON_GetObjectItem(j_color, "r");
    cJSON *g = cJSON_GetObjectItem(j_color, "g");
    cJSON *b = cJSON_GetObjectItem(j_color, "b");
    if (!cJSON_IsNumber(r) || !cJSON_IsNumber(g) || !cJSON_IsNumber(b) ||
        r->valueint < 0 || r->valueint > 255 ||
        g->valueint < 0 || g->valueint > 255 ||
        b->valueint < 0 || b->valueint > 255) {
      return "start_mode: color 0..255";
    }
    cfg.r = (uint8_t)r->valueint;
    cfg.g = (uint8_t)g->valueint;
    cfg.b = (uint8_t)b->valueint;
  }
  return nullptr;
}

static esp_err_t api_led_control_handler(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;
  device *controller = (device*)req->user_ctx;
  led *wLed = controller->get_led();

  char *buf = nullptr;
  if(getjson(req, &buf) == ESP_OK) {

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if(!root) {
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
      return ESP_FAIL;
    }

    // Проверяем led_count до любых изменений: слишком большое значение
    // сохранялось бы в NVS и приводило к падению при создании ленты.
    cJSON *settings = cJSON_GetObjectItem(root, "settings");
    cJSON *led_count = settings ? cJSON_GetObjectItem(settings, "led_count") : nullptr;
    if (cJSON_IsNumber(led_count)) {
      int n = led_count->valueint;
      if (n < 1 || n > (int)led::MAX_LED_COUNT) {
        char msg[32];
        snprintf(msg, sizeof(msg), "led_count: 1..%u", (unsigned)led::MAX_LED_COUNT);
        cJSON_Delete(root);
        return send_json_status(req, "status", false, "error", msg);
      }
    }

    // settings.start_mode («Режим при старте») тоже проверяем заранее,
    // чтобы не применить остальные настройки при неверном значении.
    cJSON *j_start = settings ? cJSON_GetObjectItem(settings, "start_mode") : nullptr;
    bool has_start = j_start != nullptr;
    LedStartConfig new_start = wLed->get_start_config();
    if (has_start) {
      const char *err = nullptr;
      if (cJSON_IsNull(j_start)) {
        new_start.enabled = 0;
      } else if (cJSON_IsObject(j_start)) {
        err = parse_start_config(j_start, new_start);
      } else {
        err = "start_mode: object required";
      }
      if (!err && (new_start.speed > 100 || new_start.brightness > 100 ||
                   (new_start.enabled && (new_start.mode == 0 || new_start.mode == 253 ||
                    (new_start.mode != 255 && !wLed->is_valid_mode(new_start.mode)))))) {
        err = "start_mode: invalid mode or value";
      }
      if (err) {
        cJSON_Delete(root);
        return send_json_status(req, "status", false, "error", err);
      }
    }

    // auto_off — отложенное выключение (только ручной режим).
    // Проверяем формат заранее, чтобы не применить остальные настройки при ошибке.
    cJSON *j_auto_off = cJSON_GetObjectItem(root, "auto_off");
    bool has_auto_off = j_auto_off != nullptr;
    bool auto_off_cancel = false;
    uint32_t auto_off_minutes = 0;
    if (has_auto_off) {
      if (cJSON_IsNull(j_auto_off)) {
        auto_off_cancel = true;
      } else if (cJSON_IsObject(j_auto_off)) {
        cJSON *j_cancel = cJSON_GetObjectItem(j_auto_off, "cancel");
        cJSON *j_minutes = cJSON_GetObjectItem(j_auto_off, "minutes");
        if (cJSON_IsBool(j_cancel) && cJSON_IsTrue(j_cancel)) {
          auto_off_cancel = true;
        } else if (cJSON_IsNumber(j_minutes)) {
          int m = j_minutes->valueint;
          if (m < 1 || m > (int)device::MAX_AUTO_OFF_MINUTES) {
            cJSON_Delete(root);
            return send_json_status(req, "status", false, "error", "auto_off: minutes 1..720");
          }
          auto_off_minutes = (uint32_t)m;
        } else {
          cJSON_Delete(root);
          return send_json_status(req, "status", false, "error", "auto_off: minutes 1..720");
        }
      } else {
        cJSON_Delete(root);
        return send_json_status(req, "status", false, "error", "auto_off: object or null required");
      }
    }

    // settings.manual читаем до остальных изменений, чтобы в одном запросе
    // можно было включить ручное управление и сразу поменять ленту
    cJSON *manual = cJSON_GetObjectItem(settings, "manual");
    if(cJSON_IsBool(manual)) controller->set_manual(cJSON_IsTrue(manual));

    // settings.startup_manual — только режим для следующего старта:
    // текущий режим и владельца ленты не меняет
    cJSON *startup_manual = settings ? cJSON_GetObjectItem(settings, "startup_manual") : nullptr;
    if (cJSON_IsBool(startup_manual) &&
        !controller->set_startup_manual(cJSON_IsTrue(startup_manual))) {
      cJSON_Delete(root);
      return send_json_status(req, "status", false, "error", "startup_manual save failed");
    }

    if (has_auto_off) {
      if (auto_off_cancel) {
        controller->cancel_auto_off();
      } else if (auto_off_minutes > 0) {
        if (!controller->is_manual() || !controller->set_auto_off(auto_off_minutes)) {
          cJSON_Delete(root);
          return send_json_status(req, "status", false, "error", "автовыключение доступно только в ручном режиме");
        }
      }
    }

    // запрос меняет ленту, если пришёл state или leds_arr
    bool changes_led = cJSON_IsObject(cJSON_GetObjectItem(root, "state")) ||
                       cJSON_IsArray(cJSON_GetObjectItem(root, "leds_arr"));

    // если есть автоматика, менять ленту с панели можно только в ручном режиме
    bool blocked = changes_led && !controller->is_manual() && controller->has_automations();

    if(settings) {
      if (cJSON_IsNumber(led_count) && !wLed->update_led_count((uint16_t)led_count->valueint)) {
        cJSON_Delete(root);
        return send_json_status(req, "status", false, "error", "led_count save failed");
      }

      cJSON *save_mode = cJSON_GetObjectItem(settings, "save_mode");
      if(cJSON_IsBool(save_mode)) wLed->set_save_mode(save_mode->valueint);

      // тип ленты и порядок цветов: можно передать одно из двух, второе останется как есть
      cJSON *j_model = cJSON_GetObjectItem(settings, "led_model");
      cJSON *j_format = cJSON_GetObjectItem(settings, "pixel_format");
      if (cJSON_IsString(j_model) || cJSON_IsString(j_format)) {
        led_model_t new_model = wLed->get_model();
        led_pixel_format_t new_format = wLed->get_pixel_format();
        bool ok = true;
        if (cJSON_IsString(j_model)) {
          if (!strcmp(j_model->valuestring, "ws2812")) new_model = LED_MODEL_WS2812;
          else if (!strcmp(j_model->valuestring, "ws2815")) new_model = LED_MODEL_WS2815;
          else ok = false;
        }
        if (cJSON_IsString(j_format)) {
          if (!strcmp(j_format->valuestring, "grb")) new_format = LED_PIXEL_FORMAT_GRB;
          else if (!strcmp(j_format->valuestring, "rgb")) new_format = LED_PIXEL_FORMAT_RGB;
          else ok = false;
        }
        if (!ok || !wLed->set_strip_type(new_model, new_format)) {
          ESP_LOGW(TAG, "led: неизвестный led_model/pixel_format — игнор");
        }
      }

      if (has_start && !wLed->set_start_config(new_start)) {
        cJSON_Delete(root);
        return send_json_status(req, "status", false, "error", "start_mode save failed");
      }
    }

    cJSON *state = cJSON_GetObjectItem(root, "state");
    if(state && !blocked) {
      // начинаем с текущих значений — то, чего нет в запросе, не меняется
      uint8_t new_mode = wLed->get_mode();
      uint8_t new_speed = wLed->get_speed();
      uint8_t new_brightness = wLed->get_brightness();
      auto [new_r, new_g, new_b] = wLed->get_color();

      cJSON *mode = cJSON_GetObjectItem(state, "mode");
      if(cJSON_IsNumber(mode) && wLed->is_valid_mode((uint8_t)mode->valueint)) {
        new_mode = mode->valueint;
      }

      cJSON *speed = cJSON_GetObjectItem(state, "speed");
      if(cJSON_IsNumber(speed)) {
        new_speed = speed->valueint;
      }
      cJSON *brightness = cJSON_GetObjectItem(state, "brightness");
      if(cJSON_IsNumber(brightness)) {
        new_brightness = brightness->valueint;
      }
      cJSON *color = cJSON_GetObjectItem(state, "color");
      if(cJSON_IsObject(color)) {
        cJSON *r = cJSON_GetObjectItem(color, "r");
        cJSON *g = cJSON_GetObjectItem(color, "g");
        cJSON *b = cJSON_GetObjectItem(color, "b");
        if(cJSON_IsNumber(r) && cJSON_IsNumber(g) && cJSON_IsNumber(b)) {
          new_r = r->valueint;
          new_g = g->valueint;
          new_b = b->valueint;
        }
      }

      // один вызов: без промежуточных кадров, один лог, одна запись в NVS.
      // persist=true — это ручной путь, только он может сохранять состояние
      wLed->set_state(new_r, new_g, new_b, new_mode, new_speed, new_brightness, true);
    }

    cJSON *leds_arr = cJSON_GetObjectItem(root, "leds_arr");
    if(cJSON_IsArray(leds_arr) && !blocked) {
      // попиксельное состояние в NVS не хранится, поэтому и режим 253 не сохраняем
      if(wLed->get_mode() != 253) wLed->set_mode(253);
      cJSON *item = NULL;
      cJSON_ArrayForEach(item, leds_arr) {
        cJSON *id = cJSON_GetObjectItem(item, "id");
        if(!cJSON_IsNumber(id)) continue;

        cJSON *item_color = cJSON_GetObjectItem(item, "color");
        if(!cJSON_IsObject(item_color)) continue;

        cJSON *r = cJSON_GetObjectItem(item_color, "r");
        cJSON *g = cJSON_GetObjectItem(item_color, "g");
        cJSON *b = cJSON_GetObjectItem(item_color, "b");
        if(!cJSON_IsNumber(r) || !cJSON_IsNumber(g) || !cJSON_IsNumber(b)) continue;

        ESP_LOGI(TAG, "led id=%d color=(%d,%d,%d)", id->valueint, r->valueint, g->valueint, b->valueint);
        wLed->set_pixel(id->valueint, r->valueint, g->valueint, b->valueint);
      }
      wLed->refresh();
    }

    cJSON_Delete(root);

    if(blocked) {
      ESP_LOGI(TAG, "led: запрос отклонён, работает автоматика, ручное управление выключено");
      httpd_resp_set_status(req, "409 Conflict");
      return send_json_status(req, "status", false, "error", "работает автоматика. Включите ручное управление");
    }
    return send_json_status(req, "status", true, nullptr, nullptr);
  }

  return send_json_status(req, "status", false, "error", "fail parse json");
}

static esp_err_t f_file_get(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;
  ESP_LOGI(TAG, "Запрос пришел get");
  device *controller = (device*)req->user_ctx;
  FileSystem *fs = controller->get_fs();

  char value[256];

  // ?name=test
  if (get_query_param(req, "name", value, sizeof(value))) {
    std::string text = fs->getfile(value);
    if (text.empty()) {
      httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found");
      return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(text.c_str());
    if (!root) {
      ESP_LOGE(TAG, "Файл %s содержит невалидный JSON", value);
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Invalid JSON in file");
      return ESP_FAIL;
    }

    return send_resp_json(root, req);
  }

  // ?info=
  if (get_query_param(req, "info", value, sizeof(value))) {
    std::vector<fileinfo_t> list = fs->getfilelist();

    cJSON *root = cJSON_CreateObject();
    if (!root) {
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
      return ESP_FAIL;
    }

    // крепим к root сразу: любой cJSON_Delete(root) ниже освободит и массив
    cJSON *file_array = cJSON_CreateArray();
    cJSON_AddItemToObject(root, "files", file_array);
    uint8_t count = 0;
    for (auto item : list) {
      cJSON *file_obj = cJSON_CreateObject();
      cJSON_AddStringToObject(file_obj, "name", item.name.c_str());
      cJSON_AddNumberToObject(file_obj, "size", item.size);
      cJSON_AddItemToArray(file_array, file_obj);
      count++;
    }

    cJSON *info_fs = cJSON_CreateObject();
    if(!info_fs) {
      cJSON_Delete(root);
      return send_resp_json(NULL, req);
    }
  
    cJSON_AddNumberToObject(info_fs, "file_total", count);
    auto [total, used] = fs->get_info();
    cJSON_AddNumberToObject(info_fs, "size_total", total);
    cJSON_AddNumberToObject(info_fs, "size_used", used);
    cJSON_AddItemToObject(root, "info", info_fs);
    return send_resp_json(root, req);
  }

  httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Query param is missing");
  return ESP_FAIL;
}

static esp_err_t f_file_create(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;
  ESP_LOGI(TAG, "Запрос пришел create file");
  device *controller = (device*)req->user_ctx;
  FileSystem *fs = controller->get_fs();

  char *buf = nullptr;
  if(getjson(req, &buf) == ESP_OK) {
    cJSON *root = cJSON_Parse(buf);
    if(!root) {
      free(buf);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
      return ESP_FAIL;
    }

    cJSON *name = cJSON_GetObjectItem(root, "name");
    cJSON *text = cJSON_GetObjectItem(root, "text");
    cJSON *id = cJSON_GetObjectItem(root, "id");
    cJSON *continuous = cJSON_GetObjectItem(root, "continuous");

    const char *bad = nullptr;
    if (!cJSON_IsString(name) || !name->valuestring[0]) bad = "name: non-empty string required";
    else if (strchr(name->valuestring, '/')) bad = "name: '/' is not allowed";
    else if (!cJSON_IsString(text) || !text->valuestring[0]) bad = "text: non-empty string required";
    else if (!cJSON_IsNumber(id) || id->valueint < 0 || id->valueint > 255) bad = "id: number 0..255 required";
    else if (!cJSON_IsBool(continuous)) bad = "continuous: bool required";
    if (bad) {
      ESP_LOGW(TAG, "create file: %s", bad);
      free(buf);
      cJSON_Delete(root);
      return send_json_status(req, "status", false, "error", bad);
    }

    // сначала компилируем — на флеш попадает только рабочий скрипт. Иначе битый файл
    // грузился бы при каждом старте (а до лимита инструкций мог и повесить загрузку)
    char error[160] = {0};
    bool registered = false;
    bool ok = script_engine_compile_and_register(name->valuestring, id->valueint, cJSON_IsTrue(continuous),
                                                 text->valuestring, -1, error, sizeof(error), &registered);
    if (ok && !fs->createfile(name->valuestring, buf)) {
      ok = false;
      snprintf(error, sizeof(error), "file write failed");
      ESP_LOGE(TAG, "create file '%s': %s", name->valuestring, error);
    }
    free(buf);
    cJSON_Delete(root);

    if (!ok) return send_json_status(req, "status", false, "error", error);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "status", true);
    cJSON_AddBoolToObject(resp, "registered", registered);
    // пересохранили скрипт, чей id уже занят его старой версией: проверен, но заменится после ребута
    if (!registered) cJSON_AddStringToObject(resp, "warning", "saved, the effect will update after reboot");
    return send_resp_json(resp, req);
  }
  return send_json_status(req, "status", false, "error", "fail parse json");
}

static esp_err_t f_file_delete(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;
  ESP_LOGI(TAG, "Запрос пришел delete file");
  device *controller = (device*)req->user_ctx;
  FileSystem *fs = controller->get_fs();

  char value[256];

  // ?name=test
  if (get_query_param(req, "name", value, sizeof(value))) {
    if(fs->exsistfile(value)) {
      fs->deletefile(value);
      return send_json_status(req, "status", true, nullptr, nullptr);
    } else {
      return send_json_status(req, "status", false, "error", "file not found");
    }
  }
  httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Query param is missing");
  return ESP_FAIL;
}

static esp_err_t api_auth_handler_get(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;

  std::string user;
  if (!auth_get_user(user)) {
    return send_json_status(req, "status", false, "error", "auth unavailable");
  }

  cJSON *root = cJSON_CreateObject();
  if (!root) return send_json_status(req, "status", false, "error", "OOM");
  cJSON_AddStringToObject(root, "user", user.c_str());
  return send_resp_json(root, req);
}

static esp_err_t api_auth_handler_post(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;

  char *buf = nullptr;
  if (getjson(req, &buf) != ESP_OK) return ESP_FAIL;

  cJSON *root = cJSON_Parse(buf);
  free(buf);
  if (!root) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *j_user = cJSON_GetObjectItem(root, "user");
  cJSON *j_pass = cJSON_GetObjectItem(root, "pass");

  if (!cJSON_IsString(j_user)) {
    cJSON_Delete(root);
    return send_json_status(req, "status", false, "error", "user required");
  }

  const char *pass = cJSON_IsString(j_pass) ? j_pass->valuestring : nullptr;
  const char *err = nullptr;
  bool ok = auth_set_credentials(j_user->valuestring, pass, &err);
  cJSON_Delete(root);

  if (!ok) {
    return send_json_status(req, "status", false, "error", err ? err : "auth update failed");
  }
  return send_json_status(req, "status", true, nullptr, nullptr);
}

static esp_err_t api_time_handler_get(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;
  device *controller = (device*)req->user_ctx;

  cJSON *root = cJSON_CreateObject();
  if (!root) return send_json_status(req, "status", false, "error", "OOM");
  cJSON_AddNumberToObject(root, "offset_min", controller->t_time.get_offset_min());
  cJSON_AddStringToObject(root, "time", controller->t_time.get_str_current_time().c_str());
  return send_resp_json(root, req);
}

static esp_err_t api_time_handler_post(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;
  device *controller = (device*)req->user_ctx;

  char *buf = nullptr;
  if (getjson(req, &buf) != ESP_OK) return ESP_FAIL;

  cJSON *root = cJSON_Parse(buf);
  free(buf);
  if (!root) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *j_offset = cJSON_GetObjectItem(root, "offset_min");
  if (!cJSON_IsNumber(j_offset)) {
    cJSON_Delete(root);
    return send_json_status(req, "status", false, "error", "offset_min required");
  }

  int offset = j_offset->valueint;
  bool range_ok = offset >= -12 * 60 && offset <= 14 * 60;
  bool ok = range_ok && controller->t_time.set_offset_min((int16_t)offset);
  cJSON_Delete(root);

  if (!ok) {
    return send_json_status(req, "status", false, "error", "invalid offset_min");
  }
  return send_json_status(req, "status", true, nullptr, nullptr);
}

static i_sequence *find_sequence(device *controller) {
  if (!controller || !controller->automations_ready) return nullptr;
  for (auto &item : controller->automations) {
    if (item && item->get_name() == "sequence") {
      return static_cast<i_sequence*>(item.get());
    }
  }
  return nullptr;
}

static esp_err_t api_sequence_handler_post(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;
  device *controller = (device*)req->user_ctx;

  char *buf = nullptr;
  if (getjson(req, &buf) != ESP_OK) {
    return send_json_status(req, "status", false, "error", "fail parse json");
  }

  cJSON *root = cJSON_Parse(buf);
  free(buf);
  if (!root) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  i_sequence *seq = find_sequence(controller);
  if (!seq) {
    cJSON_Delete(root);
    return send_json_status(req, "status", false, "error", "последовательность не настроена");
  }

  cJSON *j_action = cJSON_GetObjectItem(root, "action");
  const char *action = cJSON_IsString(j_action) ? j_action->valuestring : "toggle";

  bool running = seq->is_running();
  bool want_start = strcmp(action, "start") == 0 ||
                    (strcmp(action, "toggle") == 0 && !running);
  bool want_stop = strcmp(action, "stop") == 0 ||
                   (strcmp(action, "toggle") == 0 && running);

  if (!want_start && !want_stop) {
    cJSON_Delete(root);
    return send_json_status(req, "status", false, "error", "action: start|stop|toggle");
  }

  if (want_start && controller->is_manual()) {
    cJSON_Delete(root);
    return send_json_status(req, "status", false, "error", "включён ручной режим — автоматика на паузе");
  }

  if (want_start && !seq->has_steps()) {
    cJSON_Delete(root);
    return send_json_status(req, "status", false, "error", "в последовательности нет шагов");
  }

  if (want_start) {
    seq->start_now();
    running = seq->is_running();
  } else {
    seq->stop_now();
    running = false;   // задача остановится асинхронно, для UI этого достаточно
  }

  cJSON_Delete(root);

  cJSON *resp = cJSON_CreateObject();
  if (!resp) return send_json_status(req, "status", false, "error", "OOM");
  cJSON_AddBoolToObject(resp, "status", true);
  cJSON_AddBoolToObject(resp, "running", running);
  return send_resp_json(resp, req);
}

void device::register_handlers(httpd_handle_t httpd)
{
  httpd_uri_t device_handler_post = {
    .uri = "/api/device",
    .method = HTTP_POST,
    .handler = api_device_handler_post,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &device_handler_post);

  httpd_uri_t device_handler_get = {
    .uri = "/api/device",
    .method = HTTP_GET,
    .handler = api_device_handler_get,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &device_handler_get);

  httpd_uri_t led_info_handler = {
    .uri = "/api/led",
    .method = HTTP_GET,
    .handler = api_led_info_handler,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &led_info_handler);

  httpd_uri_t led_control_handler = {
    .uri = "/api/led",
    .method = HTTP_POST,
    .handler = api_led_control_handler,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &led_control_handler);

  httpd_uri_t file_get = {
    .uri = "/api/file",
    .method = HTTP_GET,
    .handler = f_file_get,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &file_get);

  httpd_uri_t file_post = {
    .uri = "/api/file",
    .method = HTTP_POST,
    .handler = f_file_create,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &file_post);

  httpd_uri_t file_delete = {
    .uri = "/api/file",
    .method = HTTP_DELETE,
    .handler = f_file_delete,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &file_delete);

  httpd_uri_t auth_get = {
    .uri = "/api/auth",
    .method = HTTP_GET,
    .handler = api_auth_handler_get,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &auth_get);

  httpd_uri_t auth_post = {
    .uri = "/api/auth",
    .method = HTTP_POST,
    .handler = api_auth_handler_post,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &auth_post);

  httpd_uri_t time_get = {
    .uri = "/api/time",
    .method = HTTP_GET,
    .handler = api_time_handler_get,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &time_get);

  httpd_uri_t time_post = {
    .uri = "/api/time",
    .method = HTTP_POST,
    .handler = api_time_handler_post,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &time_post);

  httpd_uri_t sequence_post = {
    .uri = "/api/sequence",
    .method = HTTP_POST,
    .handler = api_sequence_handler_post,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &sequence_post);
}

bool device::is_time_synced() {
  // пока SNTP не отработал, часы показывают 1970 год
  if (!time_synced) {
    tm now = t_time.get_current_time();
    time_synced = now.tm_year >= (2024 - 1900);
  }
  return time_synced;
}

bool device::engage(Automation *who) {
  xSemaphoreTake(owner_mutex, portMAX_DELAY);
  Automation *prev = current_owner;
  bool ok = !manual_active                                  // ручное управление — отказ всем
         && (prev == nullptr                                // никого нет
         || prev == who                                     // это я же, повторно
         || who->get_priority() > prev->get_priority());    // я главнее

  if (ok && prev != who) {
    // снимок только если у источника его ещё нет. Если источник перебили, а потом
    // вернули ему ленту, на ленте уже ЕГО состояние — старый снимок сохраняем
    if (!who->has_saved) {
      auto [r, g, b] = wled->get_color();
      who->saved = { wled->get_mode(), wled->get_speed(), wled->get_brightness(), r, g, b };
      who->has_saved = true;
    }
    current_owner = who;
    // новый владелец не должен получить ленту, приглушённую переходом
    // предыдущего источника (например, последовательности)
    if (wled) wled->set_fade(255);
  }
  xSemaphoreGive(owner_mutex);

  if (!ok) {
    ESP_LOGI(TAG, "engage: %s — отказ, лентой владеет %s", who->get_name().c_str(), prev ? prev->get_name().c_str() : "ручное управление");
  } else if (prev != who) {
    ESP_LOGI(TAG, "engage: %s захватил ленту (был %s)", who->get_name().c_str(), prev ? prev->get_name().c_str() : "никто");
  }
  return ok;
}

void device::release(Automation *who) {
  xSemaphoreTake(owner_mutex, portMAX_DELAY);
  bool was_owner = current_owner == who;
  bool restored = false;
  bool handed = false;
  if (was_owner) {
    current_owner = nullptr;
    if (who->has_saved) {
      const led_state &s = who->saved;
      wled->set_state(s.r, s.g, s.b, s.mode, s.speed, s.brightness);
      who->has_saved = false;
      restored = true;
    }
  } else if (who->has_saved) {
    if (current_owner) {
      // источник сдаётся, пока лентой владеет другой. Владелец хранит снимок
      // состояния этого источника — отдаём владельцу то, что было до него
      if (current_owner->has_saved) current_owner->saved = who->saved;
      handed = true;
    } else {
      // владельца нет: верхний источник уже вернул ленту в состояние этого
      // источника — восстанавливаем то, что было до него
      const led_state &s = who->saved;
      wled->set_state(s.r, s.g, s.b, s.mode, s.speed, s.brightness);
      restored = true;
    }
    who->has_saved = false;
  }
  xSemaphoreGive(owner_mutex);

  if (restored) {
    ESP_LOGI(TAG, "release: %s отпустил ленту, состояние восстановлено", who->get_name().c_str());
  } else if (handed) {
    ESP_LOGI(TAG, "release: %s — не владелец, снимок передан владельцу", who->get_name().c_str());
  } else {
    ESP_LOGI(TAG, "release: %s — не владелец, игнор", who->get_name().c_str());
  }
}

bool device::is_owner(Automation *who) {
  xSemaphoreTake(owner_mutex, portMAX_DELAY);
  bool owner = current_owner == who;
  xSemaphoreGive(owner_mutex);
  return owner;
}

std::string device::get_owner_name() {
  xSemaphoreTake(owner_mutex, portMAX_DELAY);
  std::string owner_name = current_owner ? current_owner->get_name() : "";
  xSemaphoreGive(owner_mutex);
  return owner_name;
}

void device::set_manual(bool on) {
  xSemaphoreTake(owner_mutex, portMAX_DELAY);
  bool was_active = manual_active;
  manual_active = on;

  // при включении снимаем владельца и выбрасываем снимки у ВСЕХ источников
  // (и у перебитых тоже): при своём release никто не должен восстанавливать
  // старое поверх ручного
  Automation *prev = nullptr;
  if (on) {
    prev = current_owner;
    current_owner = nullptr;
    for (auto &a : automations) a->has_saved = false;
  }

  // при выходе из ручного режима отложенное выключение сбрасывается
  bool cancel_auto = false;
  if (!on && auto_off_active) {
    auto_off_active = false;
    auto_off_minutes = 0;
    auto_off_deadline_us = 0;
    auto_off_generation++;
    cancel_auto = true;
  }

  xSemaphoreGive(owner_mutex);

  if (cancel_auto) {
    if (auto_off_task) xTaskNotifyGive(auto_off_task);
    ESP_LOGI(TAG, "автовыключение: сброшено при включении автоматики");
  }

  // ручное управление не должно получить ленту, оставшуюся приглушённой
  // после прерванного перехода последовательности
  if (on && wled) wled->set_fade(255);

  if (on && !was_active) {
    ESP_LOGI(TAG, "manual: ручное управление ВКЛ, автоматика заблокирована (был %s)", prev ? prev->get_name().c_str() : "никто");
  } else if (!on && was_active) {
    // ничего не восстанавливаем — ручное состояние остаётся, пока автоматике не понадобится лента
    ESP_LOGI(TAG, "manual: ручное управление ВЫКЛ, автоматика снова работает");
  }
}

bool device::set_startup_manual(bool on) {
  if (!settings.set(KEY_MANUAL_MODE, (uint8_t)on, true)) {
    ESP_LOGE(TAG, "Не удалось сохранить режим управления при старте");
    return false;
  }
  startup_manual_active = on;
  ESP_LOGI(TAG, "Режим управления при старте: %s (применится после перезагрузки)", on ? "ручной" : "автоматика");
  return true;
}

bool device::set_auto_off(uint32_t minutes) {
  if (minutes < 1 || minutes > MAX_AUTO_OFF_MINUTES) return false;

  xSemaphoreTake(owner_mutex, portMAX_DELAY);
  if (!manual_active) {
    xSemaphoreGive(owner_mutex);
    return false;
  }
  auto_off_active = true;
  auto_off_minutes = minutes;
  auto_off_deadline_us = (uint64_t)esp_timer_get_time() +
                         (uint64_t)minutes * 60ULL * 1000000ULL;
  auto_off_generation++;
  TaskHandle_t task = auto_off_task;
  xSemaphoreGive(owner_mutex);

  if (task) xTaskNotifyGive(task);
  ESP_LOGI(TAG, "автовыключение: через %lu мин", (unsigned long)minutes);
  return true;
}

void device::cancel_auto_off() {
  xSemaphoreTake(owner_mutex, portMAX_DELAY);
  bool was_active = auto_off_active;
  auto_off_active = false;
  auto_off_minutes = 0;
  auto_off_deadline_us = 0;
  auto_off_generation++;
  TaskHandle_t task = auto_off_task;
  xSemaphoreGive(owner_mutex);

  if (was_active) {
    if (task) xTaskNotifyGive(task);
    ESP_LOGI(TAG, "автовыключение: отменено");
  }
}

bool device::get_auto_off(uint32_t &minutes, uint32_t &remaining_s) {
  minutes = 0;
  remaining_s = 0;
  xSemaphoreTake(owner_mutex, portMAX_DELAY);
  bool active = auto_off_active && manual_active;
  if (active) {
    minutes = auto_off_minutes;
    int64_t remain_us = (int64_t)auto_off_deadline_us - esp_timer_get_time();
    remaining_s = remain_us <= 0 ? 0 : (uint32_t)((remain_us + 999999) / 1000000);
  }
  xSemaphoreGive(owner_mutex);
  return active;
}

void device::auto_off_task_entry(void *pvParameters) {
  static_cast<device*>(pvParameters)->auto_off_loop();
}

void device::auto_off_loop() {
  for (;;) {
    uint32_t generation = 0;
    uint64_t deadline_us = 0;
    bool active = false;

    xSemaphoreTake(owner_mutex, portMAX_DELAY);
    active = auto_off_active && manual_active;
    generation = auto_off_generation;
    deadline_us = auto_off_deadline_us;
    xSemaphoreGive(owner_mutex);

    if (!active) {
      ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
      continue;
    }

    int64_t remain_us = (int64_t)deadline_us - esp_timer_get_time();
    if (remain_us <= 0) {
      bool fired = false;
      xSemaphoreTake(owner_mutex, portMAX_DELAY);
      if (auto_off_active && auto_off_generation == generation && manual_active) {
        auto_off_active = false;
        auto_off_minutes = 0;
        auto_off_deadline_us = 0;
        auto_off_generation++;
        if (wled) wled->set_mode(255, true);
        fired = true;
      }
      xSemaphoreGive(owner_mutex);
      if (fired) ESP_LOGI(TAG, "автовыключение: таймер сработал, лента выключена");
      continue;
    }

    uint64_t remain_ms = (uint64_t)((remain_us + 999) / 1000);
    uint64_t ticks64 = remain_ms * (uint64_t)configTICK_RATE_HZ / 1000ULL;
    TickType_t ticks = ticks64 >= (uint64_t)portMAX_DELAY ? portMAX_DELAY : (TickType_t)ticks64;
    if (ticks == 0) ticks = 1;
    ulTaskNotifyTake(pdTRUE, ticks);
  }
}