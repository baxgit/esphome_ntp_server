// Request policy, client table, recent-request log and status JSON.
// Pure C++17 (no ESPHome / ESP-IDF), so it is unit-tested on a normal PC.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "ntp_packet.h"

namespace ntp {

struct Now {
  int64_t sec{0};
  uint32_t usec{0};
};

enum class Result : uint8_t { REPLIED = 0, UNSYNCED = 1, RATE_LIMITED = 2, INVALID = 3 };

inline const char *result_name(Result r) {
  switch (r) {
    case Result::REPLIED: return "replied";
    case Result::UNSYNCED: return "dropped: clock not synced";
    case Result::RATE_LIMITED: return "dropped: rate limit";
    default: return "dropped: invalid packet";
  }
}

// One row of the "clients seen" table.
struct ClientEntry {
  uint32_t ip{0};  // IPv4 address exactly as held in sockaddr_in.sin_addr.s_addr
  uint32_t first_seen{0};
  uint32_t last_seen{0};
  uint32_t requests{0};
  uint32_t replies{0};
  uint32_t dropped{0};
  uint8_t version{0};
};

// One line of the recent-requests ring buffer.
struct LogEntry {
  uint32_t unix_s{0};
  uint32_t uptime_s{0};
  uint32_t ip{0};
  uint8_t version{0};
  Result result{Result::REPLIED};
};

struct Totals {
  uint32_t requests{0};
  uint32_t replied{0};
  uint32_t unsynced{0};
  uint32_t rate_limited{0};
  uint32_t invalid{0};
};

struct WifiInfo {
  std::string ssid;
  std::string ip;
  int rssi{0};
  bool connected{false};
  bool ap_active{false};
  bool rollback_pending{false};
  std::string setup_ssid;  // name of the "restore setup network" target, empty if not configured
};

struct EngineConfig {
  uint8_t stratum{3};
  uint32_t holdover_s{86400};   // stop answering this long after the last sync
  uint32_t rate_per_s{100};     // sustained requests per second, all clients combined
  size_t max_clients{64};
  size_t log_size{64};
};

inline std::string ip_to_string(uint32_t ip) {
  const uint8_t *b = reinterpret_cast<const uint8_t *>(&ip);
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
  return buf;
}

// Escape text so it can sit inside a JSON string. SSIDs come from the network, so they are untrusted.
inline std::string json_escape(const std::string &s) {
  std::string o;
  o.reserve(s.size() + 4);
  for (unsigned char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (c < 0x20) {
          char u[8];
          std::snprintf(u, sizeof(u), "\\u%04x", c);
          o += u;
        } else {
          o += static_cast<char>(c);
        }
    }
  }
  return o;
}

// All server state. The UDP task calls handle(); the web task calls status_json(). One mutex guards everything.
class Engine {
 public:
  using NowFn = Now (*)();

  explicit Engine(const EngineConfig &cfg) : cfg_(cfg) {
    log_.resize(cfg_.log_size);
    tokens_ = burst_() * TOKEN;
  }

  // Called when the upstream (SNTP) clock has just been set.
  void mark_synced(int64_t unix_sec) {
    std::lock_guard<std::mutex> g(mu_);
    synced_ = true;
    last_sync_ = static_cast<uint32_t>(unix_sec);
  }

  bool synced() const {
    std::lock_guard<std::mutex> g(mu_);
    return synced_;
  }

  void clear_log() {
    std::lock_guard<std::mutex> g(mu_);
    clients_.clear();
    log_head_ = 0;
    log_count_ = 0;
    totals_ = Totals{};
  }

  // Handle one datagram. Returns PACKET_LEN and fills `out` if a reply should be
  // sent, otherwise 0. `rx` must be taken the instant the datagram arrived;
  // `now_fn` is called once more just before the reply is built (transmit time).
  size_t handle(const uint8_t *req, size_t len, uint32_t src_ip, const Now &rx, uint64_t mono_us,
                uint32_t uptime_s, NowFn now_fn, uint8_t out[PACKET_LEN]) {
    std::lock_guard<std::mutex> g(mu_);
    totals_.requests++;

    Request r;
    if (parse_request(req, len, &r) != ParseResult::OK) {
      totals_.invalid++;
      record_(src_ip, 0, Result::INVALID, rx, uptime_s, false);
      return 0;
    }
    if (!take_token_(mono_us)) {
      totals_.rate_limited++;
      record_(src_ip, r.version, Result::RATE_LIMITED, rx, uptime_s, false);
      return 0;
    }
    uint32_t age = 0;
    if (!clock_ok_(rx, &age)) {
      totals_.unsynced++;
      record_(src_ip, r.version, Result::UNSYNCED, rx, uptime_s, true);
      return 0;
    }

    const Now tx = now_fn();
    ResponseParams p;
    p.stratum = cfg_.stratum;
    p.root_delay = ROOT_DELAY_Q16;
    p.root_dispersion = root_dispersion_q16(age);
    p.reference = make_timestamp(static_cast<int64_t>(last_sync_), 0);
    p.receive = make_timestamp(rx.sec, rx.usec);
    p.transmit = make_timestamp(tx.sec, tx.usec);
    build_response(r, p, out);

    totals_.replied++;
    record_(src_ip, r.version, Result::REPLIED, rx, uptime_s, true);
    return PACKET_LEN;
  }

  Totals totals() const {
    std::lock_guard<std::mutex> g(mu_);
    return totals_;
  }

  std::string status_json(const std::string &name, const Now &now, uint32_t uptime_s, const WifiInfo &w) const {
    std::vector<ClientEntry> clients;
    std::vector<LogEntry> log;
    Totals t;
    bool synced;
    uint32_t last_sync;
    {
      std::lock_guard<std::mutex> g(mu_);
      clients = clients_;
      t = totals_;
      synced = synced_;
      last_sync = last_sync_;
      for (size_t i = 0; i < log_count_; i++) {  // newest first
        size_t idx = (log_head_ + log_.size() - 1 - i) % log_.size();
        log.push_back(log_[idx]);
      }
    }
    std::sort(clients.begin(), clients.end(),
              [](const ClientEntry &a, const ClientEntry &b) { return a.last_seen > b.last_seen; });

    uint32_t age = 0;
    bool serving = false;
    if (synced) {
      age = now.sec > static_cast<int64_t>(last_sync) ? static_cast<uint32_t>(now.sec - last_sync) : 0;
      serving = now.sec > MIN_SANE_EPOCH && age <= cfg_.holdover_s;
    }

    std::string j;
    j.reserve(1024 + clients.size() * 110 + log.size() * 90);
    char b[160];
    j += "{\"name\":\"" + json_escape(name) + "\"";
    std::snprintf(b, sizeof(b),
                  ",\"unix\":%lld,\"uptime_s\":%u,\"synced\":%s,\"serving\":%s,\"last_sync_age_s\":%u,"
                  "\"stratum\":%u,\"holdover_s\":%u",
                  static_cast<long long>(now.sec), static_cast<unsigned>(uptime_s), synced ? "true" : "false",
                  serving ? "true" : "false", static_cast<unsigned>(age), static_cast<unsigned>(cfg_.stratum),
                  static_cast<unsigned>(cfg_.holdover_s));
    j += b;
    std::snprintf(b, sizeof(b),
                  ",\"totals\":{\"requests\":%u,\"replied\":%u,\"unsynced\":%u,\"rate_limited\":%u,\"invalid\":%u}",
                  static_cast<unsigned>(t.requests), static_cast<unsigned>(t.replied),
                  static_cast<unsigned>(t.unsynced), static_cast<unsigned>(t.rate_limited),
                  static_cast<unsigned>(t.invalid));
    j += b;
    j += ",\"wifi\":{\"ssid\":\"" + json_escape(w.ssid) + "\",\"ip\":\"" + json_escape(w.ip) + "\"";
    std::snprintf(b, sizeof(b), ",\"rssi\":%d,\"connected\":%s,\"ap_active\":%s,\"rollback_pending\":%s", w.rssi,
                  w.connected ? "true" : "false", w.ap_active ? "true" : "false",
                  w.rollback_pending ? "true" : "false");
    j += b;
    j += ",\"setup_ssid\":\"" + json_escape(w.setup_ssid) + "\"}";
    j += ",\"clients\":[";
    for (size_t i = 0; i < clients.size(); i++) {
      const auto &c = clients[i];
      std::snprintf(b, sizeof(b), "%s{\"ip\":\"%s\",\"first\":%u,\"last\":%u,\"req\":%u,\"rep\":%u,\"drop\":%u,\"ver\":%u}",
                    i ? "," : "", ip_to_string(c.ip).c_str(), static_cast<unsigned>(c.first_seen),
                    static_cast<unsigned>(c.last_seen), static_cast<unsigned>(c.requests),
                    static_cast<unsigned>(c.replies), static_cast<unsigned>(c.dropped),
                    static_cast<unsigned>(c.version));
      j += b;
    }
    j += "],\"log\":[";
    for (size_t i = 0; i < log.size(); i++) {
      const auto &e = log[i];
      std::snprintf(b, sizeof(b), "%s{\"t\":%u,\"up\":%u,\"ip\":\"%s\",\"ver\":%u,\"r\":\"%s\"}", i ? "," : "",
                    static_cast<unsigned>(e.unix_s), static_cast<unsigned>(e.uptime_s), ip_to_string(e.ip).c_str(),
                    static_cast<unsigned>(e.version), result_name(e.result));
      j += b;
    }
    j += "]}";
    return j;
  }

 private:
  static constexpr int64_t MIN_SANE_EPOCH = 1700000000;  // Nov 2023; anything earlier means "never synced"
  static constexpr uint64_t TOKEN = 1000000ULL;          // micro-tokens per request

  uint64_t burst_() const { return static_cast<uint64_t>(cfg_.rate_per_s) * 2; }

  // Token bucket rate limiter: tokens refill at rate_per_s and each request costs one; an empty bucket means drop.
  // Fixed-point micro-tokens avoid floating point.
  bool take_token_(uint64_t mono_us) {
    if (last_mono_us_ != 0 && mono_us > last_mono_us_) {
      tokens_ += static_cast<uint64_t>(cfg_.rate_per_s) * (mono_us - last_mono_us_);  // tokens/s * us = micro-tokens
      const uint64_t cap = burst_() * TOKEN;
      if (tokens_ > cap)
        tokens_ = cap;
    }
    last_mono_us_ = mono_us;
    if (tokens_ < TOKEN)
      return false;
    tokens_ -= TOKEN;
    return true;
  }

  // Only answer if upstream has synced since boot, the clock looks real, and the last sync is within holdover.
  bool clock_ok_(const Now &rx, uint32_t *age) const {
    if (!synced_ || rx.sec < MIN_SANE_EPOCH)
      return false;
    *age = rx.sec > static_cast<int64_t>(last_sync_) ? static_cast<uint32_t>(rx.sec - last_sync_) : 0;
    return *age <= cfg_.holdover_s;
  }

  // Append to the ring-buffer log. For requests we answered (or would have, but the clock was unsynced) also update
  // that client's row, evicting the least recently seen client when the table is full.
  void record_(uint32_t ip, uint8_t version, Result res, const Now &rx, uint32_t uptime_s, bool track_client) {
    if (!log_.empty()) {
      log_[log_head_] = LogEntry{static_cast<uint32_t>(rx.sec), uptime_s, ip, version, res};
      log_head_ = (log_head_ + 1) % log_.size();
      if (log_count_ < log_.size())
        log_count_++;
    }
    if (!track_client)
      return;  // malformed or rate-limited packets (possibly spoofed) never occupy client slots
    const uint32_t now_s = static_cast<uint32_t>(rx.sec);
    ClientEntry *e = nullptr;
    for (auto &c : clients_) {
      if (c.ip == ip) {
        e = &c;
        break;
      }
    }
    if (e == nullptr) {
      if (clients_.size() >= cfg_.max_clients) {
        auto oldest = std::min_element(clients_.begin(), clients_.end(),
                                       [](const ClientEntry &a, const ClientEntry &b) { return a.last_seen < b.last_seen; });
        *oldest = ClientEntry{};
        e = &*oldest;
      } else {
        clients_.emplace_back();
        e = &clients_.back();
      }
      e->ip = ip;
      e->first_seen = now_s;
    }
    e->last_seen = now_s;
    e->version = version;
    e->requests++;
    if (res == Result::REPLIED)
      e->replies++;
    else
      e->dropped++;
  }

  EngineConfig cfg_;
  mutable std::mutex mu_;
  bool synced_{false};
  uint32_t last_sync_{0};
  Totals totals_;
  std::vector<ClientEntry> clients_;
  std::vector<LogEntry> log_;
  size_t log_head_{0};
  size_t log_count_{0};
  uint64_t tokens_{0};
  uint64_t last_mono_us_{0};
};

}  // namespace ntp
