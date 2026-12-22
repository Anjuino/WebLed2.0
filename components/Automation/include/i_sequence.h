#ifndef I_SEQUENCE_H
#define I_SEQUENCE_H

#include "automation.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <atomic>
#include <vector>

class i_sequence : public Automation {
  private:
    static constexpr size_t MAX_ITEMS = 10;
    static constexpr uint16_t MAX_STEP_SEC = 3600;
    static constexpr uint8_t MAX_CYCLES = 100;
    static constexpr uint16_t FADE_MS = 1000;   // длительность затухания/нарастания при смене шага

    struct item_t {
      uint8_t mode = 254;
      uint8_t brightness = 50;
      uint8_t speed = 50;
      uint8_t r = 255;
      uint8_t g = 255;
      uint8_t b = 255;
      uint16_t time = 10;
    };

    std::vector<item_t> items;
    uint8_t count_repeat = 1;   // 0 — бесконечно, 1 — один раз, 2..100 — циклов

    TaskHandle_t task_handle = nullptr;
    std::atomic<bool> task_active{false};
    std::atomic<bool> running{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<size_t> current{0};
    std::atomic<uint16_t> cycles_done{0};
    std::atomic<TickType_t> deadline{0};
    SemaphoreHandle_t ctrl_lock = nullptr;   // старт/стоп из задачи кнопки и завершение задачи

    static void task_entry(void *arg) { static_cast<i_sequence*>(arg)->task(); }
    void task();
    void apply_step();
    void finish_success();
    void stop_task(const char *why);
    void mark_task_finished();
    bool wait_step(TickType_t ticks);
    bool fade_to(uint8_t target, uint16_t ms);
    bool persist_active(bool active);

  public:
    i_sequence(device *_dev);
    ~i_sequence();

    void from_json(cJSON *json) override;
    void get_state(cJSON *json) override;
    void start() override;

    // Управление последовательностью по нажатию кнопки. Старт/стоп меняют
    // только RAM-состояние: NVS не трогается, чтобы не изнашивать флеш.
    bool is_running() const { return task_active.load(); }
    bool has_steps() const { return !items.empty(); }
    void start_now();
    void stop_now();
    void toggle_now();
};

#endif // I_SEQUENCE_H
