#include "ntp_server.h"

#ifdef USE_ESP32

#include <esp_timer.h>
#include <lwip/sockets.h>
#include <sys/time.h>

#include <cerrno>
#include <cstring>

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/components/network/ip_address.h"
#include "esphome/components/wifi/wifi_component.h"

#include "web_ui.h"

namespace esphome::ntp_server {

static const char *const TAG = "ntp_server";

static constexpr uint32_t WIFI_ROLLBACK_MS = 120000;  // revert to the previous network after this long without a link
static constexpr uint32_t WIFI_SWITCH_DELAY_MS = 1500;  // let the HTTP response leave before the radio restarts

// Current wall-clock time with microseconds, read from the system clock that ESPHome's SNTP client keeps set.
static ntp::Now clock_now() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return ntp::Now{static_cast<int64_t>(tv.tv_sec), static_cast<uint32_t>(tv.tv_usec)};
}

// ---------------------------------------------------------------- component

// Start-up: create the engine, learn when upstream syncs, register the web pages, start the UDP task.
void NTPServer::setup() {
  this->engine_ = std::make_unique<ntp::Engine>(this->cfg_);

  // The only thing that makes us "synchronised" is the upstream SNTP client reporting a real sync.
  // (A clock that merely looks plausible after a soft reboot is not good enough.)
  this->time_->add_on_time_sync_callback([this]() { this->engine_->mark_synced(static_cast<int64_t>(::time(nullptr))); });

  this->base_->add_handler(this);  // wrapped by the web server's auth + cross-origin middleware

  // Stack 4 KB, priority 5.
  BaseType_t ok = xTaskCreate(&NTPServer::task_entry_, "ntp_udp", 4096, this, 5, &this->task_);
  if (ok != pdPASS) {
    ESP_LOGE(TAG, "Could not start the NTP task");
    this->mark_failed();
  }
}

void NTPServer::dump_config() {
  ESP_LOGCONFIG(TAG,
                "NTP server:\n"
                "  UDP port: %u\n"
                "  Advertised stratum: %u\n"
                "  Stops serving %u s after the last upstream sync\n"
                "  Rate limit: %u requests/s\n"
                "  Client table: %u, request log: %u entries\n"
                "  Admin page: /ntp",
                this->port_, this->cfg_.stratum, static_cast<unsigned>(this->cfg_.holdover_s),
                static_cast<unsigned>(this->cfg_.rate_per_s), static_cast<unsigned>(this->cfg_.max_clients),
                static_cast<unsigned>(this->cfg_.log_size));
}

// Runs on ESPHome's main loop. It only samples Wi-Fi state every 2 s for the web page, because the HTTP
// handlers run in a different task and should not poke the Wi-Fi driver themselves.
void NTPServer::loop() {
  const uint32_t now = millis();
  if (now - this->last_wifi_poll_ >= 2000 || this->last_wifi_poll_ == 0) {
    this->last_wifi_poll_ = now;
    this->refresh_wifi_cache_();
  }
}

// Copy the Wi-Fi status into a mutex-protected cache that the HTTP task reads.
void NTPServer::refresh_wifi_cache_() {
  auto *w = wifi::global_wifi_component;
  ntp::WifiInfo info;
  info.connected = w->is_connected();
  info.ap_active = w->is_ap_active();
  info.rollback_pending = this->rollback_pending_;
  info.setup_ssid = this->setup_ssid_;
  if (info.connected) {
    char ssid[wifi::SSID_BUFFER_SIZE];
    info.ssid = w->wifi_ssid_to(ssid);
    info.rssi = w->wifi_rssi();
    auto addrs = w->wifi_sta_ip_addresses();
    char ip[network::IP_ADDRESS_BUFFER_SIZE];
    if (addrs[0].is_set())
      info.ip = addrs[0].str_to(ip);
  }
  LockGuard g(this->wifi_mu_);
  this->wifi_cache_ = std::move(info);
}

// ---------------------------------------------------------------- UDP service

// Task entry point: run the server forever (udp_task_ never returns in normal operation).
void NTPServer::task_entry_(void *arg) {
  static_cast<NTPServer *>(arg)->udp_task_();
  vTaskDelete(nullptr);
}

// Runs in its own task so a request is time-stamped within a fraction of a millisecond of arriving,
// rather than whenever the 16 ms main loop next gets round to it.
void NTPServer::udp_task_() {
  // fd < 0 means "socket not open". The loop below (re)opens it, so a failure retries instead of killing the server.
  int fd = -1;
  for (;;) {
    if (fd < 0) {
      fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
      if (fd >= 0) {
        struct sockaddr_in addr;
        std::memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(this->port_);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        struct timeval tv = {1, 0};  // wake once a second so a dead socket is noticed
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        if (::bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
          ESP_LOGE(TAG, "bind(UDP %u) failed: errno %d", this->port_, errno);
          ::close(fd);
          fd = -1;
        } else {
          ESP_LOGI(TAG, "Listening on UDP port %u", this->port_);
        }
      } else {
        ESP_LOGE(TAG, "socket() failed: errno %d", errno);
      }
      if (fd < 0) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        continue;
      }
    }

    // A request is 48 bytes; the extra room tolerates extension fields, which are ignored.
    uint8_t buf[128];
    struct sockaddr_in src;
    socklen_t src_len = sizeof(src);
    const int n = ::recvfrom(fd, buf, sizeof(buf), 0, reinterpret_cast<struct sockaddr *>(&src), &src_len);
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT)
        continue;  // receive timeout, nothing arrived
      ESP_LOGW(TAG, "recvfrom failed: errno %d, reopening socket", errno);
      ::close(fd);
      fd = -1;
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }

    const ntp::Now rx = clock_now();  // timestamp first, everything else afterwards
    const uint64_t mono_us = static_cast<uint64_t>(esp_timer_get_time());
    uint8_t reply[ntp::PACKET_LEN];
    const size_t len = this->engine_->handle(buf, static_cast<size_t>(n), src.sin_addr.s_addr, rx, mono_us,
                                             static_cast<uint32_t>(mono_us / 1000000ULL), &clock_now, reply);
    // len == 0 means the engine chose to stay silent: invalid packet, rate-limited, or clock not synced.
    if (len > 0)
      ::sendto(fd, reply, len, 0, reinterpret_cast<struct sockaddr *>(&src), src_len);
  }
}

// ---------------------------------------------------------------- web UI

// The URLs this component answers; anything else is left to the other web handlers.
enum class Route : uint8_t { NONE, PAGE, STATUS, WIFI, WIFI_RESTORE, CLEAR };

static Route route_for(AsyncWebServerRequest *request) {
  char buf[AsyncWebServerRequest::URL_BUF_SIZE];
  const char *u = request->url_to(buf).c_str();
  if (request->method() == HTTP_GET) {
    if (!std::strcmp(u, "/ntp") || !std::strcmp(u, "/ntp/"))
      return Route::PAGE;
    if (!std::strcmp(u, "/ntp/api/status"))
      return Route::STATUS;
  } else if (request->method() == HTTP_POST) {
    if (!std::strcmp(u, "/ntp/api/wifi"))
      return Route::WIFI;
    if (!std::strcmp(u, "/ntp/api/wifi-restore"))
      return Route::WIFI_RESTORE;
    if (!std::strcmp(u, "/ntp/api/clear"))
      return Route::CLEAR;
  }
  return Route::NONE;
}

// The web server asks every handler "is this request yours?" before dispatching it.
bool NTPServer::canHandle(AsyncWebServerRequest *request) const { return route_for(request) != Route::NONE; }

// Serves the page and the small JSON/POST API under /ntp.
void NTPServer::handleRequest(AsyncWebServerRequest *request) {
  const Route route = route_for(request);
  if (route == Route::PAGE) {
    auto *res = request->beginResponse(200, "text/html", reinterpret_cast<const uint8_t *>(INDEX_HTML),
                                       sizeof(INDEX_HTML) - 1);
    res->addHeader("Cache-Control", "no-store");
    res->addHeader("X-Frame-Options", "DENY");
    res->addHeader("Content-Security-Policy", "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'");
    request->send(res);
    return;
  }
  if (route == Route::STATUS) {
    this->handle_status_(request);
    return;
  }

  // Every state-changing request must carry a custom header. A browser only lets a cross-site page add one
  // after a CORS preflight, which this server never approves, so another website cannot trigger these.
  if (!request->hasHeader("X-Requested-With")) {
    request->send(400, "text/plain", "Missing X-Requested-With header");
    return;
  }
  if (route == Route::CLEAR) {
    this->engine_->clear_log();
    request->send(200, "text/plain", "Log and counters cleared.");
  } else if (route == Route::WIFI) {
    this->handle_wifi_(request);
  } else if (route == Route::WIFI_RESTORE) {
    if (this->setup_ssid_.empty()) {
      request->send(404, "text/plain", "No setup network is configured in the YAML.");
      return;
    }
    this->defer([this]() { this->restore_setup_network(); });
    request->send(200, "text/plain", "Restoring the setup network. This page will disconnect.");
  }
}

// JSON snapshot (status, counters, clients, log) that the page polls every 5 seconds.
void NTPServer::handle_status_(AsyncWebServerRequest *request) {
  ntp::WifiInfo wifi;
  {
    LockGuard g(this->wifi_mu_);
    wifi = this->wifi_cache_;
  }
  const std::string json = this->engine_->status_json(std::string(App.get_name().c_str()), clock_now(),
                                                      static_cast<uint32_t>(esp_timer_get_time() / 1000000ULL), wifi);
  auto *res = request->beginResponseStream("application/json");
  res->addHeader("Cache-Control", "no-store");
  res->print(json);
  request->send(res);
}

// Check the form values, then pass the actual switch to the main loop.
void NTPServer::handle_wifi_(AsyncWebServerRequest *request) {
  const std::string ssid = request->arg("ssid");
  const std::string psk = request->arg("psk");
  if (ssid.empty() || ssid.size() > 32) {
    request->send(400, "text/plain", "The network name must be 1 to 32 characters.");
    return;
  }
  if (!psk.empty() && (psk.size() < 8 || psk.size() > 63)) {
    request->send(400, "text/plain", "A Wi-Fi password must be 8 to 63 characters (or empty for an open network).");
    return;
  }
  if (this->rollback_pending_) {
    request->send(409, "text/plain", "A network change is already in progress. Wait for it to finish.");
    return;
  }
  // Applied on the main loop, after the response has left, because switching networks drops this connection.
  this->defer([this, ssid, psk]() { this->apply_wifi_(ssid, psk, true); });
  request->send(200, "text/plain",
                "Accepted. The device will now leave this network and try the new one. If it cannot connect within "
                "two minutes the previous network is restored.");
}

// ---------------------------------------------------------------- Wi-Fi switching

// Switch networks: remember where we were (for rollback), then after a short delay save the new credentials
// and restart the Wi-Fi radio so it loads them. If the new network is not connected after two minutes,
// go back to the previous one.
void NTPServer::apply_wifi_(const std::string &ssid, const std::string &psk, bool arm_rollback) {
  auto *w = wifi::global_wifi_component;
  if (arm_rollback) {
    const auto prev = w->get_sta();
    this->prev_ssid_.assign(prev.get_ssid().c_str(), prev.get_ssid().size());
    this->prev_psk_.assign(prev.get_password().c_str(), prev.get_password().size());
    this->rollback_pending_ = true;
  }
  ESP_LOGW(TAG, "Switching Wi-Fi network to '%s'", ssid.c_str());

  this->set_timeout("ntp_wifi_switch", WIFI_SWITCH_DELAY_MS, [this, ssid, psk]() {
    auto *wc = wifi::global_wifi_component;
    wc->save_wifi_sta(ssid, psk);  // persisted, and loaded again by start() below
    wc->disable();
    wc->enable();
  });

  if (arm_rollback) {
    this->set_timeout("ntp_wifi_rollback", WIFI_ROLLBACK_MS + WIFI_SWITCH_DELAY_MS, [this]() {
      auto *wc = wifi::global_wifi_component;
      this->rollback_pending_ = false;
      if (wc->is_connected())
        return;
      ESP_LOGW(TAG, "New network did not connect, restoring '%s'", this->prev_ssid_.c_str());
      wc->save_wifi_sta(this->prev_ssid_, this->prev_psk_);
      wc->disable();
      wc->enable();
    });
  }
}

// Rejoin the network named in the YAML's setup_network. Used by the page's button and the BOOT-button recovery.
void NTPServer::restore_setup_network() {
  if (this->setup_ssid_.empty()) {
    ESP_LOGW(TAG, "restore_setup_network called but no setup_network is configured");
    return;
  }
  this->cancel_timeout("ntp_wifi_rollback");
  this->rollback_pending_ = false;
  this->apply_wifi_(this->setup_ssid_, this->setup_psk_, false);
}

}  // namespace esphome::ntp_server

#endif  // USE_ESP32
