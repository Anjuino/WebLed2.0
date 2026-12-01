#include "wifimanager.h"
#include "auth.h"
#include "esp_system.h"
#include "DeviceManager.h"
#include "mdns.h"
#include <cctype>

static const char *NAME_BASE = "webled";

static std::string mac_suffix() {
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);

  char macStr[7];
  sprintf(macStr, "%02X%02X%02X", mac[3], mac[4], mac[5]);
  return macStr;
}

static std::string getHostname() {
  return std::string(NAME_BASE) + mac_suffix();
}

static std::string serial_suffix() {
  char serial[DEVICE_META_SERIAL_MAX_LEN + 1];
  if (!device_meta_read_serial(serial, sizeof(serial))) return "";

  std::string suffix;
  for (const char *p = serial; *p; p++) {
    if (isdigit((unsigned char)*p)) suffix += *p;
  }
  if (suffix.empty()) {
    for (const char *p = serial; *p; p++) {
      if (isalnum((unsigned char)*p)) suffix += (char)tolower((unsigned char)*p);
    }
  }
  return suffix;
}

static std::string default_mdns_name() {
  std::string name = std::string(NAME_BASE) + serial_suffix();
  if (name.size() > 15) name.erase(15);  
  return name;
}

static std::string default_ap_name() {
  std::string suffix = serial_suffix();
  return suffix.empty() ? getHostname() : std::string(NAME_BASE) + suffix;
}

static bool valid_mdns_name(const std::string &name) {
  if (name.empty() || name.size() > 15) return false;
  for (char c : name) {
    if (!isalnum((unsigned char)c) && c != '-' && c != '_') return false;
  }
  return true;
}

static void apply_power_save() {
  esp_err_t err = esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  if (err != ESP_OK) ESP_LOGW("wifimanager", "esp_wifi_set_ps: %s", esp_err_to_name(err));
}

static std::string getmode(wifi_mode_t _mode) {
  char mode[10];
  if(_mode == WIFI_MODE_STA) sprintf(mode, "%s", "STA");
  else if(_mode == WIFI_MODE_AP) sprintf(mode, "%s", "AP");
  else if(_mode == WIFI_MODE_NULL) sprintf(mode, "%s", "NULL");

  return std::string(mode);
}

wifimanager::wifimanager() : settings(STORAGE_WIFI, false) {
  wifi_event_group = xEventGroupCreate();
  if (wifi_event_group == NULL) {
    ESP_LOGE(TAG, "Failed to create event group");
  }

  mutex = xSemaphoreCreateMutex();
  if (mutex == nullptr) {
    ESP_LOGE(TAG, "Не удалось создать мьютекс!");
  }

  uint8_t init_flag = settings.get<uint8_t>(KEY_INIT, 0);

  if (init_flag == 0) {
    settings.set(KEY_WIFI_MODE, (uint8_t)WIFI_MODE_AP);
    settings.set(KEY_NAME_MDNS, default_mdns_name());
    settings.set(KEY_SSID, "12345678");
    settings.set(KEY_SSID_PASSWORD, "12345678");
    settings.set(KEY_AP, default_ap_name());
    settings.set(KEY_AP_PASSWORD, "12345678");
    settings.set(KEY_INIT, (uint8_t)1, true);
  }

  mode = (wifi_mode_t)settings.get<uint8_t>(KEY_WIFI_MODE, (uint8_t)WIFI_MODE_AP);

  mdns = settings.get(KEY_NAME_MDNS, default_mdns_name());
  if (mdns == NAME_BASE && default_mdns_name() != NAME_BASE) {
    mdns = default_mdns_name();
    settings.set(KEY_NAME_MDNS, mdns, true);
  }

  ssid_name = settings.get(KEY_SSID, "12345678");
  ssid_pswd = settings.get(KEY_SSID_PASSWORD, "12345678");

  ap_name = settings.get(KEY_AP, default_ap_name());

  if (ap_name == getHostname() && ap_name != default_ap_name()) {
    ap_name = default_ap_name();
    settings.set(KEY_AP, ap_name, true);
  }
  ap_pswd = settings.get(KEY_AP_PASSWORD, "12345678");

  ESP_LOGI(TAG, "Загружено из памяти: сеть:%s, имя по mDNS:%s, ssid:%s, имя точки доступа:%s",
    getmode(mode).c_str(), mdns.c_str(), ssid_name.c_str(), ap_name.c_str());
}

wifimanager::~wifimanager() {
  if (mutex != nullptr) {
    vSemaphoreDelete(mutex);
    mutex = nullptr;
  }

  if (sta_netif != nullptr) {
    esp_netif_destroy(sta_netif);
    sta_netif = nullptr;
  }

  if (ap_netif != nullptr) {
    esp_netif_destroy(ap_netif);
    ap_netif = nullptr;
  }

  if (wifi_event_group) {
    vEventGroupDelete(wifi_event_group);
  }
}

void wifimanager::wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
  wifimanager* instance = static_cast<wifimanager*>(arg);

  if (event_base == WIFI_EVENT) {
    switch (event_id) {
      case WIFI_EVENT_STA_START:
        ESP_LOGI(instance->TAG, "WiFi STA started");
        if(!instance->is_scan) esp_wifi_connect();
        break;

      case WIFI_EVENT_STA_CONNECTED:
        ESP_LOGI(instance->TAG, "WiFi STA connected to AP");
        xEventGroupSetBits(instance->wifi_event_group, WIFI_STA_CONNECTED_BIT);
        instance->is_ready = true; 
        break;

      case WIFI_EVENT_STA_DISCONNECTED:
        ESP_LOGI(instance->TAG, "WiFi STA disconnected");
        xEventGroupClearBits(instance->wifi_event_group, WIFI_CONNECTED_BIT);
        if(!instance->is_scan) esp_wifi_connect();
        instance->is_ready = false; 
        break;

      case WIFI_EVENT_AP_START:
        ESP_LOGI(instance->TAG, "WiFi AP started");
        xEventGroupSetBits(instance->wifi_event_group, WIFI_AP_STARTED_BIT);
        instance->is_ready = true; 
        break;

      case WIFI_EVENT_AP_STOP:
        ESP_LOGI(instance->TAG, "WiFi AP stopped");
        xEventGroupClearBits(instance->wifi_event_group, WIFI_AP_STARTED_BIT);
        instance->is_ready = false; 
        break;

      default:
        break;
    }
  }
}

void wifimanager::ip_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
  wifimanager* instance = static_cast<wifimanager*>(arg);

  if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
    ESP_LOGI(instance->TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
    xEventGroupSetBits(instance->wifi_event_group, WIFI_CONNECTED_BIT);
  }
}

std::vector<wifi_ap_record_t> wifimanager::scan_wifi_networks() {
  std::vector<wifi_ap_record_t> ap_records;

  wifi_mode_t current_mode;
  if (esp_wifi_get_mode(&current_mode) != ESP_OK) {
    ESP_LOGE(TAG, "WiFi not initialized");
    return ap_records;
  }

  bool need_switch_back = false;
  is_scan = true;
  if (current_mode == WIFI_MODE_AP) {
    ESP_LOGI(TAG, "Switching to APSTA mode for scanning...");
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    need_switch_back = true;
    vTaskDelay(pdMS_TO_TICKS(1000));
  } else if (current_mode == WIFI_MODE_STA) {
    ESP_LOGI(TAG, "Scanning in STA mode...");
  } else {
    ESP_LOGE(TAG, "Invalid WiFi mode for scanning");
    return ap_records;
  }

  wifi_scan_config_t scan_config = {};

  scan_config.ssid = 0;
  scan_config.show_hidden = false;
  scan_config.scan_type =  WIFI_SCAN_TYPE_ACTIVE;
  scan_config.scan_time.active.min = 50;
  scan_config.scan_time.active.max = 150;

  ESP_ERROR_CHECK(esp_wifi_scan_start(&scan_config, true));

  uint16_t ap_count = 0;
  ESP_ERROR_CHECK(esp_wifi_scan_get_ap_num(&ap_count));

  if (ap_count > 0) {
    ap_records.resize(ap_count);
    ESP_ERROR_CHECK(esp_wifi_scan_get_ap_records(&ap_count, ap_records.data()));
    ESP_LOGI(TAG, "Found %d APs", ap_count);

    for (int i = 0; i < ap_count; i++) {
      ESP_LOGI(TAG, "SSID: %s, RSSI: %d", ap_records[i].ssid, ap_records[i].rssi);
    }
  } else {
    ESP_LOGI(TAG, "No APs found");
  }

  if (need_switch_back) {
    ESP_LOGI(TAG, "Switching back to AP mode...");
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
  }

  is_scan = false;
  return ap_records;
}

bool wifimanager::start_ap() {
  ESP_LOGW(TAG, "Запасная точка доступа: %s", ap_name.c_str());
  mode = WIFI_MODE_AP;
  return wifi_init_ap();
}

bool wifimanager::wifi_init_ap(void) {
  ESP_LOGI(TAG, "wifi_init_ap: Starting AP initialization");

  wifi_mode_t current_mode;
  esp_err_t err = esp_wifi_get_mode(&current_mode);
  ESP_LOGI(TAG, "wifi_init_ap: Current WiFi mode: %d, err: %d", current_mode, err);
  
  if (err == ESP_OK && current_mode != WIFI_MODE_NULL) {
    ESP_LOGI(TAG, "wifi_init_ap: WiFi already initialized, stopping first...");
    ESP_ERROR_CHECK(esp_wifi_stop());
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  
  ESP_ERROR_CHECK(esp_netif_init());

  err = esp_event_loop_create_default();
  if (err == ESP_ERR_INVALID_STATE) {
    ESP_LOGI(TAG, "wifi_init_ap: Event loop already exists, continuing...");
  } else if (err != ESP_OK) {
    ESP_LOGE(TAG, "wifi_init_ap: Event loop creation failed: %s", esp_err_to_name(err));
    return false;
  }

  if (sta_netif == nullptr) {
    ESP_LOGI(TAG, "wifi_init_ap: Creating STA netif...");
    sta_netif = esp_netif_create_default_wifi_sta();
    if (sta_netif == NULL) {
      ESP_LOGW(TAG, "wifi_init_ap: STA netif already exists or failed to create");
    }
  } else {
    ESP_LOGI(TAG, "wifi_init_ap: STA netif already exists");
  }

  if (ap_netif == nullptr) {
    ESP_LOGI(TAG, "wifi_init_ap: Creating AP netif...");
    ap_netif = esp_netif_create_default_wifi_ap();
    if (ap_netif == NULL) {
      ESP_LOGW(TAG, "wifi_init_ap: AP netif already exists or failed to create");
    }
  } else {
    ESP_LOGI(TAG, "wifi_init_ap: AP netif already exists");
  }

  if (!is_wifi_initialized) {
    ESP_LOGI(TAG, "wifi_init_ap: Initializing WiFi driver...");
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    is_wifi_initialized = true;
  } else {
    ESP_LOGI(TAG, "wifi_init_ap: WiFi driver already initialized");
  }
  
  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifimanager::wifi_event_handler, this));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifimanager::ip_event_handler, this));

  wifi_config_t wifi_config = {};

  if (!ap_name.empty()) {
    strlcpy((char*)wifi_config.ap.ssid, ap_name.c_str(), sizeof(wifi_config.ap.ssid));
  } else {
    strlcpy((char*)wifi_config.ap.ssid, "Led", sizeof(wifi_config.ap.ssid));
  }

  if (!ap_pswd.empty() && ap_pswd.length() >= 8) {
    strlcpy((char*)wifi_config.ap.password, ap_pswd.c_str(), sizeof(wifi_config.ap.password));
    wifi_config.ap.authmode = WIFI_AUTH_WPA_WPA2_PSK;
  } else {
    wifi_config.ap.password[0] = '\0';  // Пустой пароль
    wifi_config.ap.authmode = WIFI_AUTH_OPEN;
  }

  wifi_config.ap.ssid_len = 0;
  wifi_config.ap.channel = 1;
  wifi_config.ap.ssid_hidden = 0;
  wifi_config.ap.max_connection = 1;
  wifi_config.ap.beacon_interval = 100;

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
  ESP_ERROR_CHECK(esp_wifi_start());
  apply_power_save(); 

  return true;
}

bool wifimanager::wifi_init_sta(void) {
  ESP_LOGI(TAG, "wifi_init_sta: Starting STA initialization");

  wifi_mode_t current_mode;
  esp_err_t err = esp_wifi_get_mode(&current_mode);
  ESP_LOGI(TAG, "wifi_init_sta: Current WiFi mode: %d, err: %d", current_mode, err);
  
  if (err == ESP_OK && current_mode != WIFI_MODE_NULL) {
    ESP_LOGI(TAG, "wifi_init_sta: WiFi already initialized, stopping first...");
    ESP_ERROR_CHECK(esp_wifi_stop());
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  
  ESP_ERROR_CHECK(esp_netif_init());

  err = esp_event_loop_create_default();
  if (err == ESP_ERR_INVALID_STATE) {
    ESP_LOGI(TAG, "wifi_init_sta: Event loop already exists, continuing...");
  } else if (err != ESP_OK) {
    ESP_LOGE(TAG, "wifi_init_sta: Event loop creation failed: %s", esp_err_to_name(err));
    return false;
  }

  if (sta_netif == nullptr) {
    ESP_LOGI(TAG, "wifi_init_sta: Creating STA netif...");
    sta_netif = esp_netif_create_default_wifi_sta();
    if (sta_netif == NULL) {
      ESP_LOGW(TAG, "wifi_init_sta: STA netif already exists or failed to create");
    }
  } else {
    ESP_LOGI(TAG, "wifi_init_sta: STA netif already exists");
  }

  if (!is_wifi_initialized) {
    ESP_LOGI(TAG, "wifi_init_sta: Initializing WiFi driver...");
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    is_wifi_initialized = true;
  } else {
    ESP_LOGI(TAG, "wifi_init_sta: WiFi driver already initialized");
  }

  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifimanager::wifi_event_handler, this));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifimanager::ip_event_handler, this));

  wifi_config_t wifi_config = {};

  if (!ssid_name.empty()) {
    strlcpy((char*)wifi_config.sta.ssid, ssid_name.c_str(), sizeof(wifi_config.sta.ssid));
  } else {
    ESP_LOGE(TAG, "SSID is empty!");
    return false;
  }

  if (!ssid_pswd.empty()) {
    strlcpy((char*)wifi_config.sta.password, ssid_pswd.c_str(), sizeof(wifi_config.sta.password));
  } else {
    wifi_config.sta.password[0] = '\0';
    ESP_LOGW(TAG, "Password is empty - connecting to open network");
  }

  wifi_config.sta.scan_method = WIFI_FAST_SCAN;
  wifi_config.sta.sort_method = WIFI_CONNECT_AP_BY_SECURITY;
  wifi_config.sta.threshold.rssi = -127;
  wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
  
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
  ESP_ERROR_CHECK(esp_wifi_start());
  apply_power_save();

  ESP_LOGI(TAG, "WiFi STA started, connecting to SSID: %s", wifi_config.sta.ssid);
  
  return true;
}

bool wifimanager::init(void)
{
  if (mode == WIFI_MODE_AP) {
    return wifi_init_ap();
  } else if (mode == WIFI_MODE_STA) {
    return wifi_init_sta();
  }

  return false;
}

std::string wifimanager::get_ip(bool ap) {
  esp_netif_t *netif = ap ? ap_netif : sta_netif;
  esp_netif_ip_info_t info = {};
  if (!netif || esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0) return "";

  char buf[16];
  snprintf(buf, sizeof(buf), IPSTR, IP2STR(&info.ip));
  return buf;
}

bool wifimanager::get_info_sta(std::string& ssid, std::string& password) {
  if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    ssid = ssid_name;
    password = ssid_pswd;
    xSemaphoreGive(mutex);
    return !ssid.empty();
  }
  return false;
}

bool wifimanager::set_sta(const std::string& ssid, const std::string& password, bool need_save) {
  if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    ssid_name = ssid;
    ssid_pswd = password;
    mode = WIFI_MODE_STA;

    if (need_save) {
      settings.set(KEY_SSID, ssid);
      settings.set(KEY_SSID_PASSWORD, password);
      settings.set(KEY_WIFI_MODE, (uint8_t)WIFI_MODE_STA, true);
    }

    xSemaphoreGive(mutex);
    ESP_LOGI(TAG, "Установка параметров подключения %s", ssid.c_str());
    return true;
  }
  return false;
}

bool wifimanager::get_info_ap(std::string& ap, std::string& password) {
  if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    ap = ap_name;
    password = ap_pswd;
    xSemaphoreGive(mutex);
    return !ap.empty();
  }
  return false;
}

bool wifimanager::set_ap(const std::string& ap, const std::string& password, bool need_save) {
  if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    ap_name = ap;
    ap_pswd = password;
    mode = WIFI_MODE_AP;

    ESP_LOGI(TAG, "set_ap: Setting AP mode to WIFI_MODE_AP, AP name: %s", ap.c_str());
    
    if (need_save) {
      settings.set(KEY_AP, ap);
      settings.set(KEY_AP_PASSWORD, password);
      settings.set(KEY_WIFI_MODE, (uint8_t)WIFI_MODE_AP, true);
    }

    xSemaphoreGive(mutex);
    ESP_LOGI(TAG, "set_ap: AP name set to %s", ap_name.c_str());
    return true;
  }
  return false;
}

bool wifimanager::set_mode(wifi_mode_t _mode, bool need_save) {
  if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    mode = _mode;

    settings.set(KEY_WIFI_MODE, (uint8_t)mode, need_save);

    xSemaphoreGive(mutex);
    ESP_LOGI(TAG, "Установка режима работы %s",  getmode(_mode).c_str());
    return true;
  }
  return false;
}

bool wifimanager::set_mdns(const std::string& _mdns, bool need_save) {
  if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    if(_mdns.length() < 16) {
      mdns = _mdns;

      settings.set(KEY_NAME_MDNS, _mdns, need_save);

      xSemaphoreGive(mutex);
      return true;
    }
  }
  return false;
}

void wifimanager::get_wifi_state_json(char* json_out, size_t max_len) {
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "type", "wifi_state");

  const char* mode_str = (mode == WIFI_MODE_AP) ? "ap" : "sta";
  cJSON_AddStringToObject(root, "mode", mode_str);

  cJSON *sta = cJSON_CreateObject();
  cJSON_AddStringToObject(sta, "ssid", ssid_name.c_str());
  cJSON_AddStringToObject(sta, "password", ssid_pswd.c_str());
  cJSON_AddItemToObject(root, "sta", sta);

  cJSON *ap = cJSON_CreateObject();
  cJSON_AddStringToObject(ap, "ssid", ap_name.c_str());
  cJSON_AddStringToObject(ap, "password", ap_pswd.c_str());
  cJSON_AddItemToObject(root, "ap", ap);

  char *json_str = cJSON_PrintUnformatted(root);
  if (json_str) {
    strlcpy(json_out, json_str, max_len);
    free(json_str);
  } else {
    json_out[0] = '\0';
  }
  cJSON_Delete(root);
}

void wifimanager::parse_command(char* json, size_t len) {
  json[len] = '\0';

  cJSON *root = cJSON_Parse(json);
  if (!root) return;

  cJSON *cmd = cJSON_GetObjectItem(root, "wifi_cmd");
  if (cmd && cJSON_IsString(cmd)) {
    const char* mode = cmd->valuestring;
    cJSON *ssid = cJSON_GetObjectItem(root, "ssid");
    cJSON *password = cJSON_GetObjectItem(root, "password");

    if (ssid && cJSON_IsString(ssid) && password && cJSON_IsString(password)) {
      ESP_LOGI(TAG, "wifi_cmd: mode=%s, ssid=%s", mode, ssid->valuestring);

      if (strcmp(mode, "sta") == 0) {
        set_sta(ssid->valuestring, password->valuestring, true);
      } else if (strcmp(mode, "ap") == 0) {
        set_ap(ssid->valuestring, password->valuestring, true);
      }
    }
  }

  cJSON_Delete(root);
  esp_restart();
}

static esp_err_t api_network_handler_get(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;
  wifimanager *wifi = (wifimanager*)req->user_ctx;
  cJSON *root = cJSON_CreateObject();
  if(!root) return send_resp_json(NULL, req);


  char value[128];
  // ?info=
  if (get_query_param(req, "info", value, sizeof(value))) {
    std::string ssid;
    std::string pswd;
    if(wifi->get_info_sta(ssid, pswd)) {
      cJSON_AddStringToObject(root, "sta_ssid", ssid.c_str());
      cJSON_AddStringToObject(root, "sta_password", pswd.c_str());
    }
    if(wifi->get_info_ap(ssid, pswd)) {
      cJSON_AddStringToObject(root, "ap_ssid", ssid.c_str());
      cJSON_AddStringToObject(root, "ap_password", pswd.c_str());
    }

    cJSON_AddStringToObject(root, "mdns", wifi->get_mdns_name().c_str());

    // адрес, по которому устройство сейчас доступно: в сети роутера, иначе своей точки доступа
    std::string ip = wifi->get_ip(false);
    if (ip.empty()) ip = wifi->get_ip(true);
    cJSON_AddStringToObject(root, "ip", ip.c_str());

    wifi_mode_t mode = wifi->get_mode();
    std::string mode_str = "Null";
    if(mode == WIFI_MODE_STA) mode_str = "STA";
    else if(mode == WIFI_MODE_AP) mode_str = "AP";
    else if(mode == WIFI_MODE_APSTA) mode_str = "AP+STA";

    cJSON_AddStringToObject(root, "mode", mode_str.c_str());

    return send_resp_json(root, req);
  }
  // ?scanwifi=
  if (get_query_param(req, "scanwifi", value, sizeof(value))) {
    cJSON *wifi_array = cJSON_CreateArray();
    if(!wifi_array) {
      cJSON_Delete(root);
      return send_resp_json(NULL, req);
    }

    std::vector<wifi_ap_record_t> wifi_networks = wifi->scan_wifi_networks();

    for (size_t i = 0; i < wifi_networks.size(); i++) {
      wifi_ap_record_t ap = wifi_networks[i];
      cJSON *ap_obj = cJSON_CreateObject();
      if(!ap_obj) {
        cJSON_Delete(wifi_array);
        cJSON_Delete(root);
        return send_resp_json(NULL, req);
      }

      cJSON_AddStringToObject(ap_obj, "ssid", (const char*)ap.ssid);
      cJSON_AddNumberToObject(ap_obj, "rssi", ap.rssi);

      char mac_str[18];
      snprintf(mac_str, sizeof(mac_str), "%02x:%02x:%02x:%02x:%02x:%02x",
              ap.bssid[0], ap.bssid[1], ap.bssid[2],
              ap.bssid[3], ap.bssid[4], ap.bssid[5]);
      cJSON_AddStringToObject(ap_obj, "bssid", mac_str);

      cJSON_AddItemToArray(wifi_array, ap_obj);
    }

    cJSON_AddItemToObject(root, "wifi_networks", wifi_array);
    return send_resp_json(root, req);
  }

  cJSON_Delete(root);
  httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Query param is missing");
  return ESP_FAIL;
}

static esp_err_t api_network_handler_post(httpd_req_t *req) {
  if (!auth_check(req)) return ESP_OK;
  wifimanager *wifi = (wifimanager*)req->user_ctx;
  char *buf = nullptr;
  if(getjson(req, &buf) == ESP_OK) {
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if(!root) {
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
      return ESP_FAIL;
    }

    cJSON *mdns = cJSON_GetObjectItem(root, "mdns");
    if (mdns && cJSON_IsString(mdns)) {
      std::string name = mdns->valuestring;
      if (name.size() > 6 && name.substr(name.size() - 6) == ".local") {
        name = name.substr(0, name.size() - 6);
      }
      if (!valid_mdns_name(name)) {
        cJSON_Delete(root);
        return send_json_status(req, "status", false, "error", "mdns: 1..15 chars, a-z 0-9 - _");
      }
      if (!wifi->set_mdns(name, true)) {
        cJSON_Delete(root);
        return send_json_status(req, "status", false, "error", "mdns save failed");
      }
      // имя применяем сразу, без перезагрузки
      mdns_hostname_set(name.c_str());
      mdns_instance_name_set(name.c_str());
      ESP_LOGI("wifimanager", "mDNS: новое имя %s.local", name.c_str());
    }

    cJSON *mode = cJSON_GetObjectItem(root, "mode");

    // пришло только имя — это не ошибка, режим Wi-Fi не трогаем
    if (!mode && mdns) {
      cJSON_Delete(root);
      return send_json_status(req, "status", true, "success", "mdns set");
    }

    if(mode) {
      if(cJSON_IsString(mode)) {
        std::string mode_str = mode->valuestring;
        if(mode_str == "sta") {
          cJSON *sta = cJSON_GetObjectItem(root, "sta");
          cJSON *sta_name = cJSON_GetObjectItem(sta, "sta_ssid");
          cJSON *sta_pswd = cJSON_GetObjectItem(sta, "sta_password");

          if(cJSON_IsString(sta_name) && cJSON_IsString(sta_pswd)) {
            if(wifi->set_sta(sta_name->valuestring, sta_pswd->valuestring, true)) {
              send_json_status(req, "status", true, "success", "sta mode set");
              vTaskDelay(pdMS_TO_TICKS(1000));
              esp_restart();
            }
          }
        }
        else if(mode_str == "ap") {
          cJSON *ap = cJSON_GetObjectItem(root, "ap");
          cJSON *ap_name = cJSON_GetObjectItem(ap, "ap_ssid");
          cJSON *ap_pswd = cJSON_GetObjectItem(ap, "ap_password");

          if(cJSON_IsString(ap_name) && cJSON_IsString(ap_pswd)) {
            if(wifi->set_ap(ap_name->valuestring, ap_pswd->valuestring, true)) {
              send_json_status(req, "status", true, "success", "ap mode set");
              vTaskDelay(pdMS_TO_TICKS(1000));
              esp_restart();
            }
          }
        }
        else {
          cJSON_Delete(root);
          return send_json_status(req, "status", false, "error", "invalid mode");
        }
      }
    }
    cJSON_Delete(root);
  }
  return send_json_status(req, "status", false, "error", "fail parse json");
}

static esp_err_t api_isled_handler_get(httpd_req_t *req) {
  wifimanager *wifi = (wifimanager*)req->user_ctx;

  cJSON *root = cJSON_CreateObject();
  if (!root) return send_json_status(req, "status", false, "error", "OOM");
  cJSON_AddBoolToObject(root, "led_controller", true);
  cJSON_AddStringToObject(root, "mdns_name", wifi->get_mdns_name().c_str());
  return send_resp_json(root, req);
}


void wifimanager::register_handlers(httpd_handle_t httpd)
{
  httpd_uri_t wifi_handler_post = {
    .uri = "/api/network",
    .method = HTTP_POST,
    .handler = api_network_handler_post,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &wifi_handler_post);

  httpd_uri_t wifi_handler_get = {
    .uri = "/api/network",
    .method = HTTP_GET,
    .handler = api_network_handler_get,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &wifi_handler_get);

  httpd_uri_t isled_get = {
    .uri = "/api/isled",
    .method = HTTP_GET,
    .handler = api_isled_handler_get,
    .user_ctx = this
  };
  httpd_register_uri_handler(httpd, &isled_get);
}