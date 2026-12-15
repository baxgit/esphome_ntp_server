// Pure NTP (RFC 5905) wire-format helpers. No ESPHome / ESP-IDF dependencies,
// so this file is unit-tested on a normal PC (see tests/).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ntp {

constexpr size_t PACKET_LEN = 48;
constexpr int64_t UNIX_TO_NTP = 2208988800LL;  // seconds from 1900-01-01 to 1970-01-01

struct Timestamp {
  uint32_t sec{0};
  uint32_t frac{0};
};

// Convert a Unix time (seconds + microseconds) to a 32.32 NTP timestamp.
// The seconds field wraps in 2036 exactly as the NTP era rules intend.
inline Timestamp make_timestamp(int64_t unix_sec, uint32_t usec) {
  Timestamp t;
  t.sec = static_cast<uint32_t>(unix_sec + UNIX_TO_NTP);
  t.frac = static_cast<uint32_t>((static_cast<uint64_t>(usec) << 32) / 1000000ULL);
  return t;
}

inline void put32(uint8_t *p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

inline uint32_t get32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline void put_ts(uint8_t *p, const Timestamp &t) {
  put32(p, t.sec);
  put32(p + 4, t.frac);
}

// The parts of a client's packet that we need.
struct Request {
  uint8_t version{4};
  uint8_t poll{6};
  uint8_t xmit[8]{};  // client's transmit timestamp, echoed back as our "origin" timestamp
};

enum class ParseResult : uint8_t { OK, TOO_SHORT, NOT_CLIENT_MODE, BAD_VERSION };

// Accepts only plain client requests (mode 3, version 1-4). Anything after the
// first 48 bytes (extension fields, MACs) is ignored.
inline ParseResult parse_request(const uint8_t *buf, size_t len, Request *out) {
  if (len < PACKET_LEN)
    return ParseResult::TOO_SHORT;
  const uint8_t mode = buf[0] & 0x07;
  const uint8_t vn = (buf[0] >> 3) & 0x07;
  if (mode != 3)
    return ParseResult::NOT_CLIENT_MODE;
  if (vn < 1 || vn > 4)
    return ParseResult::BAD_VERSION;
  out->version = vn;
  out->poll = buf[2];
  std::memcpy(out->xmit, buf + 40, 8);
  return ParseResult::OK;
}

// Everything in our reply that is not simply copied from the request.
struct ResponseParams {
  uint8_t stratum{3};
  int8_t precision{-10};          // log2 seconds; -10 is ~1 ms, which is what we can honestly promise
  uint32_t root_delay{0};         // NTP "short format" (16.16 seconds)
  uint32_t root_dispersion{0};    // NTP "short format" (16.16 seconds)
  uint32_t ref_id{0};
  Timestamp reference;            // time we last synchronised
  Timestamp receive;              // when the request arrived
  Timestamp transmit;             // when the reply leaves
};

// Lay out the 48-byte server reply. Byte offsets (RFC 5905): 0 flags, 1 stratum, 2 poll, 3 precision,
// 4 root delay, 8 root dispersion, 12 reference ID, 16 reference time, 24 origin, 32 receive, 40 transmit.
inline void build_response(const Request &req, const ResponseParams &p, uint8_t out[PACKET_LEN]) {
  std::memset(out, 0, PACKET_LEN);
  out[0] = static_cast<uint8_t>((0u << 6) | (req.version << 3) | 4u);  // LI=0, VN echoed, mode=4 (server)
  out[1] = p.stratum;
  out[2] = (req.poll >= 4 && req.poll <= 17) ? req.poll : 6;
  out[3] = static_cast<uint8_t>(p.precision);
  put32(out + 4, p.root_delay);
  put32(out + 8, p.root_dispersion);
  put32(out + 12, p.ref_id);
  put_ts(out + 16, p.reference);
  std::memcpy(out + 24, req.xmit, 8);  // origin timestamp = client's transmit timestamp
  put_ts(out + 32, p.receive);
  put_ts(out + 40, p.transmit);
}

// Advertised error bound: 20 ms of upstream uncertainty plus 20 ppm of oscillator
// drift for every second since the last successful sync. Capped at 16 s (RFC maximum).
inline uint32_t root_dispersion_q16(uint32_t age_s) {
  const uint64_t base = 1311;  // 20 ms in 16.16 fixed point
  uint64_t v = base + static_cast<uint64_t>(age_s) * 1311ULL / 1000ULL;
  const uint64_t cap = 16ULL * 65536ULL;
  return static_cast<uint32_t>(v > cap ? cap : v);
}

constexpr uint32_t ROOT_DELAY_Q16 = 1966;  // ~30 ms assumed round trip to the upstream pool

}  // namespace ntp
