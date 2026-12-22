#include "i_sequence.h"
#include "device.h"
#include "esp_log.h"
#include <cstdlib>
#include <cstring>

static const char *TAG = "i_sequence";

i_sequence::i_sequence(device *_dev) : Automation(_dev) {
  priority = 18;          // выше датчиков/расписания, ниже кнопки
  name = "sequence";
  ctrl_lock = xSemaphoreCreateMutex();
}

i_sequence::~i_sequence() {
  // Задача завершает себя сама. Принудительно удалять её из деструктора
  // опасно: она может держать мьютексы ленты.
}

void i_sequence::from_json(cJSON *json) {
  if (!cJSON_IsObject(json)) return;

  cJSON *j_priority = cJSON_GetObjectItem(json, "priority");
  if (cJSON_IsNumber(j_priority) &&
      j_priority->valueint >= 0 && j_priority->valueint <= 255) {
    priority = (uint8_t)j_priority->valueint;
  }

  cJSON *j_active = cJSON_GetObjectItem(json, "is_active");
  if (cJSON_IsBool(j_active)) is_active = cJSON_IsTrue(j_active);

  cJSON *j_count = cJSON_GetObjectItem(json, "count_repeat");
  if (cJSON_IsNumber(j_count)) {
    int n = j_count->valueint;
    if (n < 0) n = 0;
    if (n > MAX_CYCLES) n = MAX_CYCLES;
    count_repeat = (uint8_t)n;
  }

  items.clear();

  cJSON *arr = cJSON_GetObjectItem(json, "steps");
  if (!cJSON_IsArray(arr)) return;

  cJSON *j_item = nullptr;
  cJSON_ArrayForEach(j_item, arr) {
    if (items.size() >= MAX_ITEMS) break;
    if (!cJSON_IsObject(j_item)) continue;

    item_t it;

    cJSON *mode = cJSON_GetObjectItem(j_item, "mode");
    if (cJSON_IsNumber(mode)) {
      int m = mode->valueint;
      if (m == 0) m = 255;       // 0 исторически значит «выключить»
      if (m >= 0 && m <= 255) it.mode = (uint8_t)m;
    }

    cJSON *brightness = cJSON_GetObjectItem(j_item, "brightness");
    if (cJSON_IsNumber(brightness) &&
        brightness->valueint >= 0 && brightness->valueint <= 100) {
      it.brightness = (uint8_t)brightness->valueint;
    }

    cJSON *speed = cJSON_GetObjectItem(j_item, "speed");
    if (cJSON_IsNumber(speed) &&
        speed->valueint >= 0 && speed->valueint <= 100) {
      it.speed = (uint8_t)speed->valueint;
    }

    // Цвет: можно писать r/g/b прямо в шаге или в объекте color.
    cJSON *color = cJSON_GetObjectItem(j_item, "color");
    cJSON *r = cJSON_GetObjectItem(j_item, "r");
    cJSON *g = cJSON_GetObjectItem(j_item, "g");
    cJSON *b = cJSON_GetObjectItem(j_item, "b");

    if (cJSON_IsObject(color)) {
      if (!cJSON_IsNumber(r)) r = cJSON_GetObjectItem(color, "r");
      if (!cJSON_IsNumber(g)) g = cJSON_GetObjectItem(color, "g");
      if (!cJSON_IsNumber(b)) b = cJSON_GetObjectItem(color, "b");
    }

    if (cJSON_IsNumber(r) && r->valueint >= 0 && r->valueint <= 255)
      it.r = (uint8_t)r->valueint;
    if (cJSON_IsNumber(g) && g->valueint >= 0 && g->valueint <= 255)
      it.g = (uint8_t)g->valueint;
    if (cJSON_IsNumber(b) && b->valueint >= 0 && b->valueint <= 255)
      it.b = (uint8_t)b->valueint;

    cJSON *time = cJSON_GetObjectItem(j_item, "time");
    if (cJSON_IsNumber(time) && time->valueint > 0) {
      it.time = (uint16_t)(time->valueint > MAX_STEP_SEC
                               ? MAX_STEP_SEC
                               : time->valueint);
    }

    led *wled = dev->get_led();
    if (it.mode == 253 || (wled && !wled->is_valid_mode(it.mode))) {
      ESP_LOGW(TAG, "шаг %u: режим %u не подходит, пропуск",
               (unsigned)items.size(), (unsigned)it.mode);
      continue;
    }

    items.push_back(it);
  }

  ESP_LOGI(TAG, "конфиг: шагов=%u, циклов=%u, активно=%d",
           (unsigned)items.size(), (unsigned)count_repeat, is_active);
}

void i_sequence::get_state(cJSON *json) {
  cJSON *s = cJSON_CreateObject();
  cJSON_AddBoolToObject(s, "active", is_active);
  cJSON_AddBoolToObject(s, "running", running.load());
  cJSON_AddNumberToObject(s, "count_repeat", count_repeat);
  cJSON_AddNumberToObject(s, "cycles_done", cycles_done.load());
  cJSON_AddNumberToObject(s, "steps", items.size());
  cJSON_AddNumberToObject(s, "step", running.load() ? current.load() + 1 : 0);
  if (count_repeat > 0) {
    uint16_t left = count_repeat > cycles_done.load()
                        ? (uint16_t)(count_repeat - cycles_done.load())
                        : 0;
    cJSON_AddNumberToObject(s, "remaining_cycles", left);
  }

  TickType_t now = xTaskGetTickCount();
  TickType_t dl = deadline.load();

  if (running.load() && dl > now) {
    cJSON_AddNumberToObject(
        s, "remaining_sec",
        ((uint32_t)(dl - now) + configTICK_RATE_HZ - 1) / configTICK_RATE_HZ);
  } else {
    cJSON_AddNumberToObject(s, "remaining_sec", 0);
  }

  cJSON_AddItemToObject(json, "sequence", s);
}

void i_sequence::start() {
  xSemaphoreTake(ctrl_lock, portMAX_DELAY);
  if (task_active.load()) {
    xSemaphoreGive(ctrl_lock);
    return;
  }

  ESP_LOGI(TAG, "старт: шагов=%u, циклов=%u, активно=%d",
           (unsigned)items.size(), (unsigned)count_repeat, is_active);

  if (!is_active || items.empty()) {
    ESP_LOGI(TAG, "не запускаю: выключено или пустой список");
    xSemaphoreGive(ctrl_lock);
    return;
  }

  stop_requested = false;
  cycles_done = 0;
  task_active = true;
  BaseType_t ok = xTaskCreate(
      task_entry, "sequence", 6 * 1024, this, 5, &task_handle);

  if (ok != pdPASS) {
    task_active = false;
    task_handle = nullptr;
    ESP_LOGE(TAG, "не удалось создать задачу");
  }
  xSemaphoreGive(ctrl_lock);
}

void i_sequence::start_now() {
  if (items.empty()) {
    ESP_LOGW(TAG, "старт по кнопке: нет шагов, игнор");
    return;
  }

  xSemaphoreTake(ctrl_lock, portMAX_DELAY);
  if (task_active.load()) {
    xSemaphoreGive(ctrl_lock);
    return;
  }

  // Включаем в RAM только на этот запуск. В NVS не пишем: кнопка может
  // нажиматься часто, а после перезагрузки должно остаться сохранённое значение.
  is_active = true;
  stop_requested = false;
  cycles_done = 0;
  current = 0;
  deadline = 0;
  running = false;
  task_active = true;

  BaseType_t ok = xTaskCreate(
      task_entry, "sequence", 6 * 1024, this, 5, &task_handle);
  if (ok != pdPASS) {
    task_active = false;
    task_handle = nullptr;
    ESP_LOGE(TAG, "старт по кнопке: не удалось создать задачу");
  } else {
    ESP_LOGI(TAG, "старт по кнопке");
  }
  xSemaphoreGive(ctrl_lock);
}

void i_sequence::stop_now() {
  xSemaphoreTake(ctrl_lock, portMAX_DELAY);
  if (!task_active.load() || !task_handle) {
    xSemaphoreGive(ctrl_lock);
    ESP_LOGI(TAG, "стоп по кнопке: уже не работает");
    return;
  }

  stop_requested = true;
  xTaskNotifyGive(task_handle);   // разбудить задачу, если она спит в шаге
  xSemaphoreGive(ctrl_lock);
  ESP_LOGI(TAG, "стоп по кнопке");
}

void i_sequence::toggle_now() {
  if (task_active.load()) stop_now();
  else start_now();
}

void i_sequence::mark_task_finished() {
  xSemaphoreTake(ctrl_lock, portMAX_DELAY);
  task_active = false;
  task_handle = nullptr;
  stop_requested = false;
  xSemaphoreGive(ctrl_lock);
}

bool i_sequence::wait_step(TickType_t ticks) {
  if (ticks == 0) ticks = 1;
  // Уведомление от stop_now() будит задачу до истечения шага.
  // pdTRUE сбрасывает счётчик: повторные уведомления не «копятся».
  return ulTaskNotifyTake(pdTRUE, ticks) != 0;
}

// Плавно меняет глобальный множитель яркости ленты. Возвращает false,
// если последовательность попросили остановить во время перехода.
bool i_sequence::fade_to(uint8_t target, uint16_t ms) {
  if (stop_requested.load() || !is_active) return false;

  led *wled = dev->get_led();
  if (!wled) return true;

  uint8_t start = wled->get_fade();
  if (start == target || ms == 0) {
    wled->set_fade(target);
    return true;
  }

  const uint16_t step_ms = 20;
  uint16_t steps = ms / step_ms;
  if (steps == 0) steps = 1;

  for (uint16_t k = 1; k <= steps; ++k) {
    if (stop_requested.load() || !is_active) return false;

    int32_t v = (int32_t)start +
                ((int32_t)target - (int32_t)start) * (int32_t)k / (int32_t)steps;
    wled->set_fade((uint8_t)v);

    if (wait_step(pdMS_TO_TICKS(step_ms))) return false;
  }

  wled->set_fade(target);
  return true;
}

void i_sequence::task() {
  if (!is_active || items.empty()) {
    running = false;
    mark_task_finished();
    vTaskDelete(nullptr);
    return;
  }

  // стартуем всегда с полной яркости, чтобы не унаследовать чужое затухание
  led *wled = dev->get_led();
  if (wled) wled->set_fade(255);

  running = true;

  for (;;) {
    for (size_t i = 0; i < items.size(); ++i) {
      if (!is_active) {
        stop_task("выключено");
        return;
      }
      if (stop_requested.load()) {
        stop_task("остановлено кнопкой");
        return;
      }

      if (!dev->engage(this)) {
        stop_task("лента занята другим источником или ручным режимом");
        return;
      }

      if (stop_requested.load()) {
        stop_task("остановлено кнопкой");
        return;
      }

      // плавно погасить текущий эффект, чтобы смена режима не била в глаза
      if (!fade_to(0, FADE_MS)) {
        stop_task("остановлено во время затухания");
        return;
      }

      current = i;
      apply_step();

      // плавно разжечь новый эффект
      if (!fade_to(255, FADE_MS)) {
        stop_task("остановлено во время нарастания");
        return;
      }

      TickType_t ticks = pdMS_TO_TICKS((uint32_t)items[i].time * 1000);
      if (ticks == 0) ticks = 1;

      deadline = xTaskGetTickCount() + ticks;
      if (wait_step(ticks)) {
        stop_task("остановлено кнопкой");
        return;
      }
    }

    cycles_done++;
    if (count_repeat != 0 && cycles_done.load() >= count_repeat) {
      finish_success();
      return;
    }
  }
}

void i_sequence::apply_step() {
  const item_t &it = items[current.load()];
  led *wled = dev->get_led();

  if (wled) {
    // persist=false по умолчанию: цвет шага не сохраняется в NVS.
    wled->set_state(it.r, it.g, it.b, it.mode, it.speed, it.brightness);
  }

  running = true;

  ESP_LOGI(TAG, "шаг %u/%u: mode=%u, brightness=%u, speed=%u, rgb=%u,%u,%u, %u сек",
           (unsigned)(current.load() + 1), (unsigned)items.size(),
           (unsigned)it.mode, (unsigned)it.brightness,
           (unsigned)it.speed, (unsigned)it.r, (unsigned)it.g,
           (unsigned)it.b, (unsigned)it.time);
}

void i_sequence::finish_success() {
  ESP_LOGI(TAG, "последовательность завершена");

  set_active(false);       // RAM
  led *wled = dev->get_led();
  if (wled) wled->set_fade(255);   // не оставлять ленту приглушённой
  dev->release(this);      // вернуть состояние до запуска
  persist_active(false);   // NVS

  running = false;
  deadline = 0;
  mark_task_finished();
  vTaskDelete(nullptr);
}

void i_sequence::stop_task(const char *why) {
  ESP_LOGI(TAG, "стоп: %s", why ? why : "");

  led *wled = dev->get_led();
  if (wled) wled->set_fade(255);   // не оставлять ленту приглушённой
  dev->release(this);

  running = false;
  deadline = 0;
  mark_task_finished();
  vTaskDelete(nullptr);
}

bool i_sequence::persist_active(bool active) {
  std::string raw = dev->load_config(KEY_SEQUENCE_CONFIG);
  if (raw.empty()) {
    ESP_LOGW(TAG, "конфиг sequence не найден, is_active не сохранён");
    return false;
  }

  cJSON *cfg = cJSON_Parse(raw.c_str());
  if (!cfg) {
    ESP_LOGE(TAG, "не удалось разобрать sequence config");
    return false;
  }

  cJSON_DeleteItemFromObject(cfg, "is_active");
  cJSON_AddBoolToObject(cfg, "is_active", active);

  // Не используем save_config(): он сначала стирает ключ. Здесь пишем blob
  // поверх старого, чтобы при сбое записи не потерять сам список шагов.
  char *str = cJSON_PrintUnformatted(cfg);
  if (!str) {
    cJSON_Delete(cfg);
    ESP_LOGE(TAG, "не удалось сериализовать sequence config");
    return false;
  }

  bool ok = dev->settings.set_blob(KEY_SEQUENCE_CONFIG, str, strlen(str));
  if (ok) ok = dev->settings.commit();

  free(str);
  cJSON_Delete(cfg);

  if (!ok) ESP_LOGE(TAG, "не удалось сохранить is_active=%d", active);
  return ok;
}
