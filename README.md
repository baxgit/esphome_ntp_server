# ESPHome NTP server

An ESPHome external component that turns an ESP32 into a small local NTP server. It takes its time from
ESPHome's SNTP client (public NTP pools), serves it to your network, keeps a log of which devices asked,
and provides an admin page where the Wi-Fi network can be changed.

Typical use: a dedicated, isolated ESP32 that other devices on your network get their time from, for example
via a router NAT rule that redirects all outbound UDP 123 to it.

> **Status:** written from scratch and tested on a PC (protocol, rate limiter, client log, admin page), but
> not yet run on real hardware. Expect rough edges and please open an issue if something fails.

## Features

* SNTPv4 server (RFC 5905) on UDP 123 (configurable), answering version 1 to 4 client requests.
* Runs in its own FreeRTOS task, so requests are time-stamped within a fraction of a millisecond, with
  sub-second timestamps.
* Only answers while its clock has been set by a successful upstream sync, and stops answering if the last
  sync is older than `holdover`. It advertises a conservative stratum and a growing error bound.
* Global rate limit, so one noisy or malicious client cannot swamp the device.
* Admin page at `/ntp`: clock and sync status, request counters, **clients seen**, **recent requests log**
  (including dropped requests and why), and a **Wi-Fi network switch** with automatic rollback.

## Requirements

* ESP32 (any variant), ESPHome 2026.11 or newer, `esp-idf` framework (the one it was written against).
* `wifi`, a `time` source (use `sntp`), and `web_server` **with `auth:`**. The component refuses to build
  without authentication because the page can change the Wi-Fi network.

## Installation

```yaml
external_components:
  - source: github://baxgit/esphome_ntp_server
    components: [ntp_server]
```

To avoid pulling whatever is on `main` at every build, pin a commit or tag:
`github://baxgit/esphome_ntp_server@<commit-or-tag>`.

## Example

```yaml
wifi:
  ssid: !secret wifi_ssid
  password: !secret wifi_password
  power_save_mode: none        # steadier reply latency
  ap:                          # recovery access point if no network can be joined
    ssid: "NTP Server Fallback"
    password: !secret ap_password

captive_portal:

web_server:
  port: 80
  auth:
    type: digest
    username: admin
    password: !secret web_password

time:
  - platform: sntp
    id: sntp_time
    servers: [0.pool.ntp.org, 1.pool.ntp.org, 2.pool.ntp.org]
    update_interval: 15min

ntp_server:
  id: ntp                      # only needed for the BOOT-button lambda below
  time_id: sntp_time           # required
  # --- Everything below is optional. Uncomment to change from the default. ---
  # port: 123                  # UDP port to listen on (default 123)
  # stratum: 3                 # stratum advertised to clients, 2-15 (default 3)
  # holdover: 24h              # stop answering this long after the last upstream sync (default 24h)
  # rate_limit: 100            # requests per second, all clients combined (default 100)
  # max_clients: 32            # clients remembered in the "clients seen" table (default 32)
  # log_size: 50               # recent requests remembered in the log (default 50)
  setup_network:               # optional: target of "Restore setup network" (no default)
    ssid: !secret wifi_ssid
    password: !secret wifi_password

# Optional recovery: hold the BOOT button for 5 seconds to rejoin setup_network.
binary_sensor:
  - platform: gpio
    internal: true
    pin: {number: GPIO0, mode: INPUT_PULLUP, inverted: true}
    on_click:
      min_length: 5s
      max_length: 30s
      then:
        - lambda: id(ntp).restore_setup_network();
```

## Options

| Option | Default | Meaning |
|---|---|---|
| `time_id` | required | The `time` component to serve (use `sntp`) |
| `port` | `123` | UDP port to listen on |
| `stratum` | `3` | Stratum advertised to clients (2-15). ESP32 SNTP does not report its upstream's stratum |
| `holdover` | `24h` | Stop answering this long after the last upstream sync |
| `rate_limit` | `100` | Requests per second, all clients combined |
| `max_clients` | `32` | Clients remembered in the table (least recently seen is evicted) |
| `log_size` | `50` | Recent requests remembered |
| `setup_network` | none | `ssid` / `password` used by "Restore setup network" and `restore_setup_network()` |

## Admin page

Browse to `http://<device>/ntp` and log in with the `web_server` credentials.

* **Clients seen** and **Recent requests** are kept in RAM and reset on reboot; nothing is written to flash
  per request. Only well-formed requests create client rows.
* **Change Wi-Fi network** saves the new credentials to flash and reconnects without a reboot. If the new
  network cannot be joined within two minutes the previous one is restored. Make sure the new network still
  allows the device to reach NTP servers (UDP 123 and DNS) and your admin machine to reach TCP 80, or the page
  becomes unreachable. "Joined" only means the Wi-Fi link came up.
* If a device is on the same subnet as the NTP server and a router redirects its NTP traffic to it, its replies
  come from the wrong address and are discarded. Put the server on a different network from the clients.

## Security notes

* The page is behind the `web_server` login. State-changing requests also need a custom header, so another
  website cannot trigger them from your browser.
* Plain HTTP: a Wi-Fi password typed into the page crosses the network unencrypted. Use it from a trusted segment.
* Text from the network (such as SSIDs) is shown as text, never as HTML.

## Limits

Plain NTP only: no NTS, authentication, symmetric or broadcast modes. IPv4 only. Wi-Fi only as written. Accuracy
is that of the upstream pool plus a few milliseconds, which is fine for logs, cameras and schedules but not a
lab reference (there is no GPS/PPS).

## Licence

MIT, see `LICENSE`.
