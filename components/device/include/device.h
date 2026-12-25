#ifndef DEVICE_H
#define DEVICE_H

#define STORAGE_DEVICE "device"
#define KEY_VERSION "ver_cfg"
#define KEY_BUTTON_CONFIG "btn_cfg"
#define KEY_LIGHT_SENSOR_CONFIG "light_cfg"
#define KEY_SCHEDULE_CONFIG "schedule_cfg"
#define KEY_MOTION_CONFIG "motion_cfg"
#define KEY_SEQUENCE_CONFIG "seq_cfg"
#define KEY_OTA_SERVER "ota_srv"
#define KEY_OTA_TOKEN "ota_tok"
#define KEY_MANUAL_MODE "manual_mode"   // режим управления при старте: 0 — автоматика, 1 — ручной

#include <memory>
#include "nvs_proxy.h"
#include "sntp_time.h"
#include "server.h"
#include "cJSON.h"
#include "DeviceManager.h"
#include "led.h"
#include "script_engine.h"
#include "filesystem.h"
#include "automation.h"

class device {
  private:
    led *wled = nullptr;
    FileSystem *fs = nullptr;
    Automation *current_owner = nullptr;                    // кто держит ленту
    SemaphoreHandle_t owner_mutex;                          // engage зовут из разных задач

    bool time_synced = false;                               // время получено (SNTP)

    bool manual_active = false;                             // ручное управление — всем engage отказ
    bool startup_manual_active = false;                     // режим управления при старте (NVS)

    bool auto_off_active = false;                           // отложенное выключение (только ручной режим)
    uint32_t auto_off_minutes = 0;
    uint64_t auto_off_deadline_us = 0;
    uint32_t auto_off_generation = 0;                       // защита от устаревшего срабатывания
    TaskHandle_t auto_off_task = nullptr;

  public:
    std::vector<std::unique_ptr<Automation>> automations;   // пул
    bool automations_ready = false;                         // конструктор закончил наполнять пул
    NVSProxy settings;
    sntp_time t_time;
    device();
    ~device();

    led *get_led() { return (wled !=0) ?  wled : nullptr; };
    FileSystem *get_fs() { return (fs !=0) ?  fs : nullptr; };
    void register_handlers(httpd_handle_t httpd);

    bool engage(Automation *who);
    void release(Automation *who);
    bool is_owner(Automation *who);   // лентой владеет именно этот источник
    void set_manual(bool on);   // вкл — автоматика заблокирована, пока пользователь не выключит
    bool is_manual() { return manual_active; };
    bool set_startup_manual(bool on);   // только сохранить режим для следующего старта
    bool is_startup_manual() { return startup_manual_active; };
    static constexpr uint32_t MAX_AUTO_OFF_MINUTES = 720;   // 12 часов
    bool set_auto_off(uint32_t minutes);        // запустить/перезапустить отложенное выключение
    void cancel_auto_off();                     // сбросить таймер
    bool get_auto_off(uint32_t &minutes, uint32_t &remaining_s);
    std::string get_owner_name();   // "" — лентой никто из автоматики не владеет
    bool has_automations() { return !automations.empty(); };

    bool is_time_synced();

    std::string load_config(const char *key);         // JSON конфига автоматики из NVS ("" — нет)
    bool save_config(const char *key, cJSON *json);   // пишет blob'ом, без commit

  private:
    template <typename T> void add_automation(const char *key);
    static void auto_off_task_entry(void *pvParameters);
    void auto_off_loop();
};



#endif // DEVICE_H
