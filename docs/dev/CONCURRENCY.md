# Concurrency: contexts, shared state, protection

This page lists which execution context runs which code in this library. It also lists the state that crosses
between contexts, how that state is protected, and where the receive, transmit and PPS time stamps are taken.

Only three things run outside ESPHome's main loop: the receive path (lwIP's tcpip thread on ESP-IDF), the PPS
interrupt, and code that reads the published clock models. Everything else runs in the main loop, ntp_info
included, and needs no lock. State that does cross between contexts is handed over without locks
(single-producer / single-consumer rings, a seqlock, atomics) or under lwIP's core lock. The time stamps are
taken where main-loop latency can't reach them. Two narrow races were found and fixed (findings 1 and 2). The
other findings are listed below.

The scope is the transports (lwIP raw API and BSD sockets), ntp_server, ntp_info, gps_pps, the platform glue
(`ntp_client.cpp`, `gps_pps_time.cpp`, `ntp_server.cpp`, `ntp_info.cpp`) and the system clock code
(`system_clock.*`, `seqlock.h`, `clock.h`). The client core (source, selection, discipline, sample filter,
`client_core`, server names) runs in the main loop. This page only describes what it shares.

## The contexts

| Context | Where | Priority / core (ESP-IDF defaults) | What of ours runs there |
| --- | --- | --- | --- |
| **Main loop** | ESPHome's `loopTask` | priority 1, pinned to core 1 on dual-core chips (`esp32/core.cpp`) | every `setup()`, `loop()`, `update()`; actions and automations; the ntp core; ntp_info; gps_pps's `on_update()` (the gps component's loop calls it); the host transports, which are polled; the OTA state listeners of the ntp client and ntp_server (ESPHome's OTA components notify from the main loop; the web_server OTA, which runs in the HTTP server's task, defers its notifications there) |
| **tcpip thread** | lwIP's `tcpip_thread` | priority 18, no core affinity; holds the lwIP core lock while it handles a message | the client transport's `recv_cb_` and `dns_cb_` (`transport_lwip.cpp`); ntp_server's whole request path, `recv_cb_` → `Responder::handle()` → `stamp_transmit()` → `udp_sendto*` (`server_transport_lwip.cpp`, `server_core.cpp`); `renew_dhcp_leases()` (queued with `tcpip_callback()`) |
| **GPIO ISR** | ESP-IDF's GPIO ISR service, installed by ESPHome's first `attach_interrupt()` from the main loop, so on the loop's core | level 3, not `ESP_INTR_FLAG_IRAM` | `GpsPpsTime::pps_isr()`: one `esp_timer_get_time()` and a ring store |
| **Any task** | consumers of the precise API (e.g. synced audio), and the two above | any | `PreciseClock` reads: `ModelClock` / `PpsPreciseClock` (seqlock), `ntp_server::SystemClock` (`gettimeofday()`) |
| **Kernel** (host only) | the host's network stack | | `SO_TIMESTAMPNS` receive stamps, on `CLOCK_REALTIME` |

On the host there is one thread. The main loop polls the sockets, and the kernel stamps the packets.

The library starts no timers or tasks. The work that happens once a second (`tick_()`, `second_tick_()`,
ntp_server's publish) is scheduled from `loop()` by comparing raw times.

## Shared state

| State | Writer (context) | Readers (context) | Protection |
| --- | --- | --- | --- |
| Client receive ring `rx_` (`SpscRing<RxPacket, 8>`, `spsc_ring.h`; used in `transport_lwip.cpp`) | tcpip thread (`recv_cb_`, through the `SpscProducer` end its pcb's argument points to: slots and head) and main loop (`receive()`, the `SpscConsumer` end: tail) | main loop (`receive()`) and tcpip thread (the tail, for the room check) | SPSC ring: the slot is written before `head_` (release), read after `head_` (acquire); `tail_` released after the copy. The `RxPacket` (about 136 bytes: the 96-byte data buffer, the sender's address and port, the slot, `raw_rx` and the length) is copied whole by the consumer, so no torn 64-bit `raw_rx`. |
| the ring's dropped count | tcpip thread | main loop (logged) | atomic counter |
| Client pcbs `slots_[i].pcb` | main loop (`pcb_for_()`, `release()`), under `LwIPLock` | tcpip thread (lwIP delivers to them) | lwIP core lock: `udp_remove()` under the lock, so no callback runs during or after it; the callback's `arg` (`&slots_[i]`) lives as long as the transport, which is never freed |
| `DnsSlot` (`name`, `order`, `addr`, `state`) | main loop (`resolve()`, `resolve_result()`), tcpip thread (`dns_cb_` → `finish()`) | both | one lookup at a time (the client starts the next only when `resolve_result()` is no longer PENDING); `addr` is written before `state` (release) and read after it (acquire); `dns_gethostbyname_addrtype()` under the core lock |
| `SeqLock<ModelSnapshot>` of the ntp core (`ClientCore::published()`) and of gps_pps (`PpsClock::published()`) | main loop (one writer each) | any task: `ModelClock`, `PpsPreciseClock`, ntp_server in the tcpip thread, `NTPClient::raw_to_utc_us()` and friends | double-buffered seqlock of atomic 32-bit words (`seqlock.h`): a reader never waits for a preempted writer and never sees a torn 64-bit field; clean under TSan (`tests/run.py --sanitize thread`) |
| `SeqLock<SourceInfo>` (`Responder::info_`) | main loop (`NTPServer::loop()`, once a second) | tcpip thread (`handle()`) | seqlock |
| `ServerTransport::paused_` (no replies during an OTA; with `ota:` only) | main loop (`NTPServer::on_ota_global_state()` → `set_paused()`) | tcpip thread (`recv_cb_`, before `handle()`) | `std::atomic<bool>`, relaxed: a lone flag, nothing is published with it; a request already past the check when the OTA starts is still answered |
| `ServerStats` counters | tcpip thread | main loop (log, sensors) | `std::atomic<uint32_t>`, relaxed |
| When the flash was last written or erased (`flash_ops.cpp`; ESP32 without flash auto-suspend, finding 3) | whichever task runs the flash operation, in the flash driver's `end` hook, before the cache is turned back on | main loop (the client's `receive_()`), tcpip thread (ntp_server's `recv_cb_`) | a 64-bit time as two 32-bit atomics and a count that is odd while they are written. One writer at a time: the driver runs one operation on the main flash at a time, and `end` is still inside it. A reader never waits; a half-written time reads as "now" |
| `RateLimiter::table_` | tcpip thread only (`check()`) | — | one thread |
| `RateLimiter::seen_s_[]` | tcpip thread | main loop (`active()`) | atomics |
| `Responder::last_clock_`, `last_generation_`, `last_action_` | tcpip thread (`handle()`, `stamp_transmit()`, `reply_not_sent()`) | same | one thread; on the host, the main loop |
| `SystemRandom` (`random_bytes()`, `ntp_server.h`) | tcpip thread (`RateLimiter::take_token_()`) | — | no shared state: `random_bytes()` is thread safe (`esp_fill_random` on ESP32, `urandom` on the host) |
| `Responder::clocks_`, `cfg_`; `RateLimiter::cfg_`, `rng_` | main loop, `setup()` only | tcpip thread | written before `udp_recv()` registers the callback under the core lock (happens-before) |
| gps_pps PPS ring `ring_` (`PpsRing`, `pps_ring.h`: 8 64-bit stamps and the head) | GPIO ISR (`pps_isr`, given only the `PpsRingProducer` end) | main loop (`drain_pulses_()`, the `PpsRingConsumer` end) | `ring_head_` released after the slot store; the main loop copies the slots out with interrupts masked on its core (`InterruptLock`), which is the ISR's core (see finding 5) |
| the PPS ring's tail, `ring_overruns_` | main loop | main loop | one context |
| System clock (`settimeofday` / `adjtime`) and `step_count` (`system_clock.cpp`) | main loop (the one follower: ntp's or gps_pps's `set_system_time`) | tcpip thread (ntp_server's `SystemClock`, the local clock), any task (`gettimeofday`) | `step_count` is atomic; the step and its count are taken under the lwIP core lock on ESP32 (finding 2, fixed) |
| `NTPClient::clock_` (the `unique_ptr<ModelClock>`) | main loop, `setup()` | any task (precise API) | none: valid only after `setup()` (finding 6) |
| Everything else in `NTPClient`, `ClientCore`, `Source`, selection, discipline, sample filter, refclocks, `PpsClock`, `Labeler`, ntp_info, `NTPServer` | main loop | main loop | one context |

The client core shares only two things with other contexts. One is the published model
(`SeqLock<ModelSnapshot>`), which the main loop writes once per update. The other is the `DnsSlot`, which it
shares through the transport while a name is being resolved. Its sources get their packets as copies out of the
ring, in the main loop. Reference clocks hand over their samples in the main loop (`PpsClock::take_samples()`).
`ClientCore::status()`, `model()`, `state()` and the per-source data may only be used from the main loop.

### ntp_info

ntp_info runs entirely in the main loop. It runs in `update()`, at its polling interval, and in the client's
state callback. The client only fires that callback from `loop()` (`fire_events_()`, after the core has
returned) and from its actions (`pause()`, `resume()`). Automations run those actions in the main loop too.
ntp_info reads the client through const accessors in the same task as the writer, so it needs no mutex, and a
mutex would not help, because nothing writes the client's state at the same time. It touches no cross-context
data at all. Even the estimated error comes from `ClientCore::status()`, in the main loop.

### Checked by the compiler

Part of this is checked at build time. `components/ntp/thread_safety.h` names the contexts as capabilities for
clang's thread-safety analysis: `main_loop`, `lwip_core` (the core lock, which the tcpip thread's callbacks
hold) and `irq_mask` (`InterruptLock`).

- ntp_server's `handle()` and `stamp_transmit()` need `lwip_core`, and its `publish()` needs the main loop.
- The system clock's step count only changes under `lwip_core`.
- The PPS ring is only drained under `irq_mask`.

The host build with clang (`tests/lint.py`) makes a breach an error, and `tests/thread_safety/must_fail.cpp`
checks that it does. The hand-overs are typed too. The seqlock's writer is a `SeqLockWriter` that its owner
keeps, and everyone else gets a read-only `const SeqLock &`. Each ring has a producer end and a consumer end,
and the tcpip thread's callback and the ISR only get the producer end. All of this is attributes and empty base
classes, so none of it adds code or RAM to the ESP32 build (GCC).

The files that take the lwIP core lock, mask the interrupts or assert the main loop on the device (the lwIP
transports, `ntp_client.cpp`, `system_clock.cpp`, `ntp_server.cpp` and `gps_pps_time.cpp`) are compiled by GCC
for the ESP32, where the attributes do nothing. `tests/lint.py` therefore also builds an ESP32-C3 image with
ESPHome and runs clang over every C++ file of our components, with the flags and include paths of that build
(`tests/thread_safety_device.py`). The image is built three times. With IPv6 (dual stack), the ntp client has a
gps_pps reference clock, ntp_server serves the client, and the client has the DHCP scan. Without IPv6 (IPv4
only), ntp_server serves the gps_pps directly, and the client has the DHCP scan. With `-DNTP_DISABLE_IPV4` (IPv6
only, as in the compile test `test-ipv6-only`), the client has the reference clock and no DHCP scan, which needs
IPv4. All three have OTA. Before clang runs, the check fails when the compile commands of a build do not carry
`-DNTP_DISABLE_IPV4` exactly as its entry says, or when `defines.h` of the build has another IPv6 setting or
DHCP scan than the entry. So the dual-stack, IPv4-only and IPv6-only branches, the OTA listeners, the DHCP scan
and the reference clock code are analysed. The host transports compile to nothing in it. The host build contains
`transport_bsd.cpp` (`tests/platform/`), and nothing analyses `server_transport_bsd.cpp`. In four cases the
check removes one statement from a copy of a file and expects the violation: the `CoreLock` in `send_locked_`,
the `IrqLock` in `drain_pulses_`, the `assert_lwip_core()` in `recv_cb_` and the `assert_main_loop()` in
`on_ota_global_state`. It sees only calls to functions that carry an attribute: a lwIP call under `CoreLock` is
not checked, and the `LwIPLock` of ESPHome carries no attribute at all. It is taken in `scan_dhcp_`
(`ntp_client.cpp`) and in `open()` and `close()` of `server_transport_lwip.cpp`, and clang sees nothing there.

## Where the timestamps are taken

| Stamp | ESP-IDF | Host |
| --- | --- | --- |
| Client T1 (transmit) | main loop, `esp_timer_get_time()` right before `udp_sendto()`, with the core lock held (`transport_lwip.cpp` `send()`) | main loop, `CLOCK_MONOTONIC_RAW` right before `sendto()` |
| Client T4 (receive) | tcpip thread, first statement of `recv_cb_` | the kernel (`SO_TIMESTAMPNS`), moved onto the raw clock at the read (`RxStampMapper`) |
| Server t2 (receive) | tcpip thread, first statement of `recv_cb_` | the kernel, as above |
| Server t3 (transmit) | tcpip thread, `stamp_transmit()` right before `udp_sendto_if_src()` | main loop, right before `sendmsg()` |
| PPS edge | GPIO ISR, `esp_timer_get_time()` | (no host PPS) |

None of the receive or PPS stamps waits for the main loop. So a blocked main loop adds nothing to them, whether
it is blocked by an LVGL redraw, a slow component, or the logger waiting on the UART at VERBOSE:

- The tcpip thread (priority 18) preempts the loop task (priority 1) on the loop task's core. On a dual-core
  chip it runs on the other core anyway.
- The loop only holds the core lock for a few lwIP calls: a send, a pcb, a DNS request, the scan of the DHCP
  table. Each takes well under a millisecond, so the loop can't hold the tcpip thread up for long. The same is
  true for the other code in ESPHome that takes `LwIPLock`.
- The GPIO interrupt preempts any task.

A blocked main loop does delay these things:

- the processing of replies. The ring holds 8, which is the most servers there can be, and a ninth packet is
  dropped and counted;
- gps_pps's drain. The ring holds 8 edges, so a loop that is blocked for more than 8 s loses the oldest, which
  are counted as ring overruns;
- the system clock follower, which runs once a second;
- ntp_server's `SourceInfo`, which can be older than one second by up to the length of the block.

On the host, `t3 - t2` grows by the loop's latency, and the client subtracts that as the server's processing
time.

This was measured on the host (WSL2, loopback). The `ntp_server` host build of `tests/host/ntp-server-host.yaml`
served its local clock, and 120 requests came from 127.0.0.1 about 2 s apart, out of step with the loop.
`t3 - t2` is the time a request waits for the main loop plus the time to build the reply. It was min 4 µs,
median 8.7 ms, p95 14.8 ms, p99 15.3 ms and max 15.8 ms. That is up to one 16 ms loop interval, spread evenly.
The kernel stamp keeps that latency out of the measurement. Without it, the host's stamps would carry it. On a
device the tcpip-thread stamps do the same. The latency stays in `t3 - t2` only, which the client subtracts.

On a device, these things do reach the stamps:

- tasks and interrupts with a higher priority: Wi-Fi at 23, `esp_timer` at 22, and the Ethernet or ESP-Hosted
  driver tasks;
- the path from the driver to the tcpip thread's mailbox;
- flash operations (finding 3). Network packets that an operation can have touched are dropped. A PPS edge is
  left to gps_pps's glitch test, and then to its outlier test, or to the client's trimmed mean when gps_pps is
  a reference clock of the client.

## Checked against ESPHome's and lwIP's rules

- **The raw API is only used from another thread under the core lock.** ESPHome turns on
  `CONFIG_LWIP_TCPIP_CORE_LOCKING`, and the client transport refuses to build without it. Every raw-API call
  from the main loop is inside `LwIPLock`: `udp_new_ip_type`, `udp_bind`, `udp_recv`, `udp_remove`,
  `udp_sendto`, `pcb->local_port`, `dns_gethostbyname_addrtype`, `netif_list` and `netif_default`, and the SNTP
  server table. ESPHome's `LwIPLock` checks whether the thread already holds the lock, so the nesting in
  `resolve()` is safe.
- **Inside a callback, the lock is already held.** ntp_server sends its reply from `recv_cb_` with
  `udp_sendto_if_src()`, which is lwIP's echo-server pattern. It uses `ip_current_dest_addr()` and
  `ip_current_input_netif()`, which are only valid there. `renew_dhcp_leases()` goes through `tcpip_callback()`.
- **The code has the same shape as ESPHome's.** ESPHome's UDP OTA (`esphome/ota/ota_esphome_udp.cpp`) creates its
  pcb under `LwIPLock` and handles datagrams in the tcpip thread. ESPHome's `LockFreeQueue` is the same SPSC
  ring with atomics as ours. There is one difference. ESPHome's producers call `App.wake_loop_threadsafe()` so
  that the loop handles the item at once, and ours don't (finding 8).
- **ISR rules.** `pps_isr` is `IRAM_ATTR`. It only calls `esp_timer_get_time()`, which is in IRAM, and stores to
  DRAM. It does no logging and makes no FreeRTOS calls.

## Findings, by severity

### 1. Medium (host): a system clock step moved kernel receive stamps. Fixed.

`transport_bsd.cpp` and `server_transport_bsd.cpp` moved the kernel's `CLOCK_REALTIME` stamp onto the raw clock
by its age, which is realtime at the read minus the stamp. The main loop that reads the sockets also steps the
system clock (`SystemClockFollower`), at the first sync and when the clock is more than 128 ms off. So a packet
that arrived before a step and was read after it was off by the size of the step, up to the 1 s age limit.

`RxStampMapper` (`components/ntp/rx_stamp.h`) fixes this. Each read is bracketed by the two clocks and the step
counter. After a step, the packets still queued get the read time, until a read finds the queue empty. It sees
steps made by anyone, not only ours. Under WSL2, the host's time daemon (following Hyper-V's PHC) moved the
system clock by tens of ms during the host tests. The unit tests are in `tests/transport/`.

### 2. Low (ESP32): a system clock step and its count were not atomic for the tcpip thread. Fixed.

ntp_server's local clock (`SystemClock`, `local_stratum`) uses `system_step_count()` as its generation.
`handle()` reads it before the receive stamp, and `stamp_transmit()` reads it after the transmit stamp. The
reply is dropped if it moved. `system_step_to()` counted the step after `settimeofday()`. A request that the
tcpip thread handled between the two calls could preempt the loop task. It then read the same generation
before and after, with its two stamps on either side of the step, and one reply was off by the step. Now the
step and the count are taken together under the lwIP core lock, which the tcpip thread holds while it handles a
request. This can't be tested on the host, which has one thread. It is compile-tested for ESP32.

### 3. Medium (device): flash operations delay the receive and PPS stamps. Network stamps: fixed. PPS: open.

While the SPI flash is written, the cache is off on both cores. That happens for NVS (ESPHome's preferences
flush and the ntp client's saved frequency) and for an OTA. Tasks that run from flash stall, and interrupts not
marked `ESP_INTR_FLAG_IRAM` are held off. The tcpip thread runs from flash, so a packet that arrives meanwhile is
stamped late by the rest of the operation. Measured: a 4 KB sector erase takes 17.6 ms, and all 18 samples that
one erase touched were 8.3 to 11.0 ms off. NVS page writes were too short to show. The client's delay test drops
most such samples. But a late stamp on a request with a normal delay passes, because the server's t2 and t3 are
both late.

For the network stamps, this is fixed by dropping what an operation can have touched
(`components/ntp/flash_ops.*`). ESP-IDF calls the `start` and `end` functions of the main flash chip's
`esp_flash_os_functions_t` around every flash operation. Those are where it turns the cache off and on. The
chip's `os_func` pointer to that table is a public field of `esp_flash_t`. ESP-IDF sets it up with
`esp_flash_init_os_functions()` and has no call to hook it, so we replace it, once, with a copy of the table. Our
functions call the driver's functions. For writes and erases (`ESP_FLASH_START_FLAG_NO_READ`), `end` notes the
raw clock before the cache comes back on, so whoever was held up finds the time already there. Our functions are
in IRAM and only touch DRAM.

- The client keeps each server's T1, and doesn't use a reply's sample when an operation ended at or after T1.
  In that case the request left late or the reply was stamped late. The reply still sets the reach bit (SPEC
  2.1 test 11a). An operation that ended between the reply's stamp and the loop pass that reads it also counts.
  That rarely loses a sample for nothing.
- ntp_server drops a request stamped less than 5 ms after an operation ended, or before it ended. A request that
  waited is stamped once the flash is free and the packet has come up from the driver. 5 ms leaves room to
  spare for that, and is not a measured figure. A request that really arrived in those 5 ms is dropped too.
  One case is not covered. An operation that starts between the reply's transmit stamp and its send, which is
  microseconds in the tcpip thread, makes the reply go out late. The client sees a longer delay, and its delay
  tests weigh it.

ESP-IDF has other hooks, but they don't fit. Its operation counters (`CONFIG_SPI_FLASH_ENABLE_COUNTERS`, a build
option) count a whole `esp_flash_erase_region()` once, when it is done. So the sectors of a long erase, each a
separate stall, go unseen while it runs. The counters also give no time, which the server needs. And the guard
functions of `spi_flash_guard_set()` are not what the `esp_flash` API's operations go through.

The hook is not built with `CONFIG_SPI_FLASH_AUTO_SUSPEND`, because nothing stalls then. It is built again with
`CONFIG_SPI_FLASH_DISABLE_SCHEDULER_IN_SUSPEND`, which stops the tasks of a single-core chip for the operation.
"Flash writes" in [Design in brief](design.md#design-in-brief) explains when to use auto-suspend, and code in
PSRAM as an alternative.

The hook is not built with ESP-IDF before 5.5.6 either. `ESP_FLASH_START_FLAG_NO_READ`, the flag that `start`
gets for a write or erase, came with 5.5.6. Before that, a read calls `start` the same way, so a hook could not
tell them apart. Such a build drops nothing.

The PPS edge is still open. ESPHome installs the GPIO ISR service with `ESP_INTR_FLAG_LEVEL3` and without
`ESP_INTR_FLAG_IRAM`, so an edge during a flash operation is stamped late too. gps_pps's handler is already in
IRAM, but the interrupt can't be made IRAM-safe from here. ESP-IDF has one GPIO interrupt for all pins. The
flag is given when the ISR service is installed (`gpio_install_isr_service()`), and ESPHome's
`attach_interrupt()` installs it once, without the flag. The alternatives all fail:

- Installing the service first with the flag makes ESPHome's install fail, and ESPHome then attaches no handler
  for any component.
- Uninstalling and reinstalling drops the handlers that are already attached.
- With the flag, every GPIO handler in the firmware runs with the cache off, whether it is IRAM-safe or not.

The labeler refuses a late edge as a glitch when it is more than 500 µs late. Below that, it depends on who uses
the edge. The gps_pps clock drops it with its fit's outlier test (20 µs or 5 sigma), so it costs one edge. As a
reference clock of the ntp client (`ntp_id`), the edges are queued for the client before that test, and only
the client's trimmed mean protects it. A fifth of the poll's edges is cut from each end, rounded down. That is
3 of the default 16, and none when a poll has fewer than 5 edges (`filter` under 5, or `poll` 0 to 2). In that
case a late edge goes into the sample. Flash auto-suspend would remove the problem. So would hardware capture
(MCPWM capture or ETM, on the chips that have it), which is a separate feature in TODO.md.

### 4. Low: the reply's stamps come from separate snapshots of the model. Open.

`Responder::handle()` reads the generation, the receive time, the error bound and the reference time with
separate seqlock loads. A model update in between can mix two versions. The generation check catches a step. A
slew or a frequency update between the loads moves the values by well under a microsecond. Taking one
`ModelSnapshot` per request would fix it, but `PreciseClock` has no snapshot call. Only `ModelClock` has one.

### 5. Low (gps_pps): the PPS drain relies on the ISR being on the loop's core. Open.

`drain_pulses_()` masks interrupts on the core it runs on (`InterruptLock`) while it copies the 64-bit stamps. That
only keeps the ISR out because ESPHome installs the GPIO ISR service from `attach_interrupt()`, in `setup()`, on
the loop task's core. If another driver installed the service first, ESPHome's `gpio_install_isr_service()`
fails. ESPHome then logs an error and attaches nothing, and gps_pps stays in NO_PPS without saying why. Without
the mask, a torn read would need an edge to arrive during the copy, which takes a few µs, of a ring that has
overrun. A lock-free drain would remove both the assumption and the interrupt masking. It would re-read the
head after the copy and drop the slots that may have been overwritten. It is not needed today.

### 6. Low: which parts of `NTPClient` are safe from other tasks is not documented. Open.

`precise_clock()` and the methods built on `clock_` read the seqlock and are safe from any task. They are
`now_utc_us()`, `raw_to_utc_us()`, `utc_to_raw_us()`, `estimated_error_us()`, `step_generation()` and
`timestamp_now()`. But they are only safe once `setup()` has set `clock_`, because a task started earlier reads
the pointer while it is being written.

`is_synchronized()`, `sync_state()`, `state_str()`, `status()`, `selected_address()`, `reference_id()`,
`last_update_raw()` and the ntp_info accessors read the core directly, so they may only be used from the main
loop. The header calls the first group "the precise API", and lists `is_synchronized()` in it. The suggested
fix: state for each method whether it is safe from any task, and publish the sync state in the snapshot if
another task needs it.

### 7. ESP32: `esp_sntp_servermode_dhcp(true)` runs without the core lock. Closed: not a bug.

`NTPClient::setup()` calls it from the main loop without `LwIPLock`, and then queues `renew_dhcp_leases()` with
`tcpip_callback()`. In ESP-IDF 5.5.6 (`lwip/apps/sntp/sntp.c`) the wrapper doesn't touch lwIP's state itself. It
posts the change through `tcpip_callback()`, so the change runs in the tcpip thread under the core lock. The
read side (`esp_sntp_getserver()` in `scan_dhcp_()`) runs under `LwIPLock`. Nothing needs to change.

### 8. Info: received packets wait for the next loop pass.

The client's `recv_cb_` doesn't wake the loop (`App.wake_loop_threadsafe()`). So a reply is processed at the
next pass, which comes within the loop interval (16 ms by default), or later while the loop is blocked. The
stamp is already taken, so the measurement doesn't change. Only the time until the model update does. It is not
worth a change.

### 9. Info: stale packets in the client ring after a socket is released.

When a server changes address, or a DHCP server goes away (`release()`), packets from the old socket may still be
in the ring. They are tagged with that slot, which a new server can take over. `receive_()` drops them, because
the address and port must be those of the slot's server. The origin nonce would drop them too.

### 10. Info (host): name resolution blocks the main loop.

The host transport resolves names with a blocking `getaddrinfo()`, which is documented as fine on a host. With a
slow or missing DNS server, it stalls the loop for seconds. That delays ntp_server's host replies (t3 only, the
kernel receive stamp is not affected) and everything else in the loop. On ESP-IDF the lookup is asynchronous.

### Checked and found sound

- The seqlock (`seqlock.h`). A reader can't spin on a writer that it preempted, because there are two copies
  and the writer only rewrites the one that isn't current. The acquire/release pairs make sure that a reader
  that sees a new word also sees the odd sequence number before it.
- No use-after-free of pcbs or buffers. pcbs are removed under the core lock, and every `pbuf` is freed on every
  path. The source address that the server callback reads after freeing its `pbuf` is in lwIP's `ip_data`, not
  in the pbuf. No transport, responder or client is ever freed.
- No 64-bit value is read across contexts without protection. The model goes through the seqlock, the receive
  stamps are inside copied ring slots, the PPS stamps are read under the interrupt mask, and the counters are
  32-bit atomics.
- No logging from the tcpip thread or the ISR.
- No logging while the main loop holds the core lock. With `logger: task_log_buffer_size: 0` and an API log
  client, a line is written to the API socket at once, through lwIP, which takes the core lock again. ESP-IDF's
  lock is not recursive, so a line logged under it would deadlock the loop. With the default task log buffer the
  line is only queued. The client transport's `send()` does its lwIP work under the lock, and logs what happened
  after it releases the lock: a new source port, a failed send, or lwIP's port as the fallback.
