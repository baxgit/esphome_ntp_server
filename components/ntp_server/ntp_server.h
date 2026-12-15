#pragma once

#include "esphome/core/defines.h"

#ifdef USE_ESP32

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <memory>
#include <string>

#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "esphome/components/time/real_time_clock.h"
#include "esphome/components/web_server_base/web_server_base.h"

#include "ntp_engine.h"

namespace esphome::ntp_server {

// One object, two roles: a Component (ESPHome calls setup() and loop() on it) and an AsyncWebHandler
// (so it can serve the /ntp pages on ESPHome's shared web server).
class NTPServer : public Component, public AsyncWebHandler {
 public:
  explicit NTPServer(web_server_base::WebServerBase *base) : base_(base) {}

  // --- configuration (called from generated code)
  void set_time(time::RealTimeClock *t) { this->time_ = t; }
  void set_port(uint16_t port) { this->port_ = port; }
  void set_stratum(uint8_t stratum) { this->cfg_.stratum = stratum; }
  void set_holdover(uint32_t seconds) { this->cfg_.holdover_s = seconds; }
  void set_rate_limit(uint32_t per_second) { this->cfg_.rate_per_s = per_second; }
  void set_max_clients(uint16_t n) { this->cfg_.max_clients = n; }
  void set_log_size(uint16_t n) { this->cfg_.log_size = n; }
  void set_setup_network(const std::string &ssid, const std::string &password) {
    this->setup_ssid_ = ssid;
    this->setup_psk_ = password;
  }

  // --- Component
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }
  void setup() override;
  void loop() override;
  void dump_config() override;

  /// Re-join the "setup_network" from the YAML (also bound to the BOOT button in the example config).
  void restore_setup_network();

  // --- AsyncWebHandler
  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;

 protected:
  // FreeRTOS wants a plain function as a task entry point; it simply calls udp_task_().
  static void task_entry_(void *arg);
  void udp_task_();

  void refresh_wifi_cache_();
  void apply_wifi_(const std::string &ssid, const std::string &psk, bool arm_rollback);
  void handle_status_(AsyncWebServerRequest *request);
  void handle_wifi_(AsyncWebServerRequest *request);

  web_server_base::WebServerBase *base_;
  time::RealTimeClock *time_{nullptr};
  uint16_t port_{123};
  ntp::EngineConfig cfg_;
  // All protocol decisions, the client table and the log live in the engine (plain C++, unit-tested on a PC).
  std::unique_ptr<ntp::Engine> engine_;
  // The UDP service task (see udp_task_).
  TaskHandle_t task_{nullptr};

  std::string setup_ssid_;
  std::string setup_psk_;

  // Wi-Fi details are sampled on the main loop and read by the HTTP task.
  Mutex wifi_mu_;
  ntp::WifiInfo wifi_cache_;
  uint32_t last_wifi_poll_{0};
  // True while a Wi-Fi change is being tried; prev_ssid_/prev_psk_ are the network to fall back to.
  bool rollback_pending_{false};
  std::string prev_ssid_;
  std::string prev_psk_;
};

}  // namespace esphome::ntp_server

#endif  // USE_ESP32
