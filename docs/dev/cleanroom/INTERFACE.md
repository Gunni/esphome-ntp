# NTP client core: the boundary

Which files are the core (written anew from `SPEC.md`), which stay as they are, what the core must provide to the
code that stays, what it may call, and in which execution context everything runs. Paths are relative to the
repository root; all C++ is in `namespace esphome::ntp::core` unless stated.

## 1. Files

### 1.1 Replaced (the core)

Deleted before the new core is written, and written anew:

| file | responsibility |
| --- | --- |
| `components/ntp/client_core.h`, `client_core.cpp` | the engine: sources, reference clocks, selection, discipline, states, status, report, leap seconds |
| `components/ntp/source.h`, `source.cpp` | per-server polling, reply tests, spike test, NTP median filter use, the estimator (SPEC 1-3) |
| `components/ntp/selection.h`, `selection.cpp` | agreement, choice, hysteresis, combining (SPEC 5) |
| `components/ntp/discipline.h`, `discipline.cpp` | step/slew, frequency update, correction limit (SPEC 6) |
| `components/ntp/sample_filter.h`, `sample_filter.cpp` | the NTP median filter and the reference-clock filter (SPEC 2.5, 4) |
| `components/ntp/refclock.h`, `refclock.cpp` | a reference clock as a source (SPEC 4), and the driver interface (2.6 below) |
| `tests/core/test_filter_source.cpp`, `test_selection_discipline.cpp`, `test_sample_filter.cpp`, `test_refclock.cpp` | unit tests of the old internals: deleted; new unit tests are written from SPEC.md |

The header names above must exist afterwards (kept code includes them, 2.x lists what each must declare); how the
code is split behind them is free, and new files may be added under `components/ntp/` (add every new `.cpp` to
`tests/CMakeLists.txt`'s core library list, and keep the core free of ESPHome and ESP-IDF includes).

### 1.2 New

| what | where |
| --- | --- |
| server-name handling (SPEC 7): which name to look up when, which address to take, when to replace or refresh | new core files under `components/ntp/` (names free), driven by the glue (section 4) |

### 1.3 Kept (read them; change them only where this document says)

| file | what it is |
| --- | --- |
| `components/ntp/build_time.h` | `firmware_build_time_unix_s()`: the build time of ntp and ntp_server; the simulator builds pin it |
| `components/ntp/clock.h` | `RawClock`, `PreciseClock`, `ModelClock` |
| `components/ntp/clock_model.h` | `ModelSnapshot` (the published model) and `ClockModel` (its writer operations) |
| `components/ntp/seqlock.h` | `SeqLock<T>` (the read side) and `SeqLockWriter<T>` (its one writer): lock-free publication |
| `components/ntp/units.h` | `UtcUs`, `UnixNs`, `NtpTimestamp`, `Ppm`: the time bases and units that cross boundaries (the raw clock stays `int64_t`) |
| `components/ntp/thread_safety.h`, `spsc_ring.h` | clang thread-safety capabilities; the receive ring's producer / consumer ends |
| `components/ntp/sample.h` | `Sample` and `sample_offset_us()` |
| `components/ntp/random_source.h` | `RandomSource`, `pick_ephemeral_port()` |
| `components/ntp/ntp_packet.h`, `.cpp` | the packet, its codec, timestamp conversions, constants |
| `components/ntp/ip_address.h`, `.cpp` | `IpAddress` |
| `components/ntp/transport.h`, `transport_lwip.cpp`, `transport_bsd.cpp` | UDP and name lookups, receive and transmit stamps |
| `components/ntp/system_clock.h`, `.cpp` | the system clock following the model |
| `components/ntp/ntp_client.h`, `.cpp` | the ESPHome component (glue); its name handling is cut out before step 2 (section 4) |
| `components/ntp/*_format.h`, `*_format.cpp` | the log tables' formatting; reads `SourceReport` and `SelectionOutcome` |
| `components/ntp/__init__.py`, `time.py` | codegen; calls the setters of section 3 |
| `components/ntp_info/`, `components/ntp_server/`, `components/gps_pps/` | the other components; read the core through section 2 |
| `tests/core/` (the files left after 1.1), `tests/sim/`, `tests/glue/`, `tests/gps_pps/`, `tests/ntp_info/`, `tests/ntp_server/`, `tests/host/`, `tests/clknetsim/`, `tests/components/`, `tests/lint.py`, `tests/run.py`, `tests/CMakeLists.txt` | the test suites (section 6) |

## 2. What the core must provide

Signatures as the kept code uses them. Members not listed are free (add, rename or drop them). Default member
values given here are part of the interface (kept code and tests rely on them). Field order matters where a note
says so (aggregate initialisation by position).

### 2.1 `client_core.h`

```cpp
#ifndef NTP_MAX_SOURCES
#define NTP_MAX_SOURCES 4   // a define (core_config.h); the glue may set up to 8
#endif
constexpr int MAX_SOURCES = NTP_MAX_SOURCES;
#ifndef NTP_MAX_REFCLOCKS
#define NTP_MAX_REFCLOCKS 4 // a define (core_config.h), 0 to 4; 0: no slots, and no add_refclock / refclock / refclock_estimate
#endif
constexpr int MAX_REFCLOCKS = NTP_MAX_REFCLOCKS;  // MAX_SOURCES + MAX_REFCLOCKS <= 12

enum class SyncState : uint8_t { SYNC_STATE_UNSYNCED, SYNC_STATE_SYNCING, SYNC_STATE_SYNCED, SYNC_STATE_HOLDOVER };
const char *sync_state_str(SyncState s);  // "unsynced", "syncing", "synced", "holdover"

struct ClientConfig {
  DisciplineConfig discipline{};
  SourceContext source{};
  int min_sources{1};
  int64_t holdover_us{3600LL * 1000000};
  double max_error_us{100000.0};
  int64_t build_time_unix_s{0};      // 0: unknown
  double initial_freq{0.0};          // dimensionless
  Ppm initial_freq_skew{1e6};
};

enum class SelectState : uint8_t {
  SELECT_STATE_NOT_CANDIDATE,
  SELECT_STATE_WAITS_STATS,
  SELECT_STATE_FALSETICKER,
  SELECT_STATE_UNTRUSTED,
  SELECT_STATE_NONPREFERRED,
  SELECT_STATE_DISTANT,
  SELECT_STATE_CANDIDATE,
  SELECT_STATE_SELECTED,
};
enum class SelectionOutcome : uint8_t {
  SELECTION_OUTCOME_NONE,
  SELECTION_OUTCOME_NO_CANDIDATES,
  SELECTION_OUTCOME_WAITS_STATS,
  SELECTION_OUTCOME_NO_MAJORITY,
  SELECTION_OUTCOME_NO_REQUIRED,
  SELECTION_OUTCOME_TOO_FEW_SOURCES,
  SELECTION_OUTCOME_WAITS_UPDATE,
  SELECTION_OUTCOME_SELECTED,
};
enum class ClockAction : uint8_t {
  CLOCK_ACTION_NONE,
  CLOCK_ACTION_NO_NEW_SAMPLE,
  CLOCK_ACTION_REFUSED_BUILD_TIME,
  CLOCK_ACTION_REFUSED_STEP,
  CLOCK_ACTION_STEPPED,
  CLOCK_ACTION_SLEWED,
};
enum SelectOption : uint8_t {
  SELECT_OPTION_NOSELECT = 1,
  SELECT_OPTION_PREFER = 2,
  SELECT_OPTION_TRUST = 4,
  SELECT_OPTION_REQUIRE = 8
};

struct SourceReport {
  bool active{false};
  uint8_t options{0};                       // SelectOption bits
  SourceStatus status{SourceStatus::SOURCE_STATUS_BAD_STATS};
  SelectState state{SelectState::SELECT_STATE_NOT_CANDIDATE};
  double offset_us{0.0};
  double distance_us{0.0};
  double jitter_us{0.0};
  double score{1.0};                        // SPEC 5.9: exp of the switch score
};
struct SelectionReport {
  uint32_t count{0};
  SelectionOutcome outcome{SelectionOutcome::SELECTION_OUTCOME_NONE};
  ClockAction action{ClockAction::CLOCK_ACTION_NONE};
  int candidates{0};                        // the majority's "of"
  int agree{0};                             // ... and its "agreeing"
  bool trusted{false};
  int updated{-1};                          // selection index (below) of the source whose sample started it
  int selected{-1};
  double offset_us{0.0};
  int update{0};
  SourceReport sources[MAX_SOURCES + MAX_REFCLOCKS]{};
};
// Selection index: 0 .. MAX_SOURCES-1 are NTP source indexes, MAX_SOURCES + r is reference clock r.

class ClientListener {
 public:
  virtual ~ClientListener() = default;
  virtual void on_state(SyncState from, SyncState to) {}
  virtual void on_step(double step_us) {}
  virtual void on_refused_step(double offset_us) {}
  virtual void on_discipline_restart() {}
  virtual void on_leap(double step_us) {}      // -1e6 inserted, +1e6 deleted; on_step not called for it
  virtual void on_refused_time(UtcUs utc) {}
};

struct ClientStatus {                          // SPEC 6.8
  SyncState state{SyncState::SYNC_STATE_UNSYNCED};
  int selected{-1};                            // NTP source index, -1: none or a reference clock
  int selected_refclock{-1};
  double offset_us{0.0};
  double offset_sd_us{0.0};
  double error_us{0.0};
  double jitter_us{0.0};
  double delay_us{0.0};
  double freq_ppm{0.0};                        // the model's frequency, ppm
  double skew_ppm{0.0};
  uint8_t stratum{16};
  uint32_t reference_id{0};
  double root_delay_us{0.0};
  double root_dispersion_us{0.0};
  int8_t poll{0};
  uint8_t leap{LEAP_NONE};
  bool leap_armed{false};
  int updates{0};
  uint32_t refused_times{0};
  int truechimers{0};
  uint32_t generation{0};
  int64_t last_update_raw{0};
  double rms_offset_us{0.0};
  double residual_freq_ppm{0.0};
  int64_t update_interval_us{0};
};

// Only with NTP_HAS_SERVED (an ntp_server serves this client, SPEC 2.3):
struct ServedInfo {                            // what our own server published about this clock
  bool valid{false};                           // it serves this clock
  uint8_t stratum{0};
  uint32_t reference_id{0};
  int64_t reference_raw{0};                    // the raw time whose UTC is the reference timestamp (0: none)
  uint32_t root_delay_us{0};
};
constexpr int64_t SERVED_OVERLAP_US = 1000000; // the publication before stays known this long after a newer one

class ClientCore {
 public:
  static constexpr int64_t LEAP_GUARD_US = 5000000;
  ClientCore(const ClientConfig &cfg, RandomSource &rng, int64_t now);
  int add_source(const SourceConfig &cfg, int64_t now);          // index, or -1 when full
  void remove_source(int i, int64_t now);
  void restart_source(int i, int64_t now);                       // SPEC 7.1
  int add_refclock(Refclock *clock, const RefclockConfig &cfg, int64_t now);   // index, or -1
  void set_online(int i, bool online, int64_t now);
  int next_due(int64_t now) const;                               // a due source, or -1
  void make_request(int i, int64_t now, uint8_t *out);          // NTP_PACKET_SIZE bytes
  void set_transmit_raw(int i, int64_t raw_t1);
  RxStatus on_response(int i, const uint8_t *buf, size_t len, int64_t raw_rx);
  void tick(int64_t now);                                        // about every second
  int64_t leap_raw() const;                                          // INT64_MAX: none armed
  void resume_polling(int64_t now);
  void set_local_refids(const uint32_t *ids, int n);
  void set_serving(bool on);
  void note_served(const ServedInfo &info, int64_t now);   // each publication of our own server (SPEC 2.3)
  void set_source_refid(int i, uint32_t refid);    // what a server synchronised to source i shows (SPEC 2.3)
  void set_listener(ClientListener *l);
  SyncState state() const;
  const SeqLock<ModelSnapshot> &published() const;
  const ModelSnapshot &model() const;
  const Source &source(int i) const;
  SourceEstimate source_estimate(int i, int64_t now) const;
  const RefclockSource &refclock(int r) const;
  SourceEstimate refclock_estimate(int r, int64_t now) const;
  const Discipline &discipline() const;
  int64_t epoch() const;
  const SelectionReport &selection_report() const;
  ClientStatus status(int64_t now) const;
};
```

The glue's call pattern: `tick()` about once a second and as soon as `raw >= leap_raw()`; `next_due()` /
`make_request()` / transport send / `set_transmit_raw()` for each due source; `on_response()` for each received
reply with its receive stamp; `set_online()` every loop for every source.

### 2.2 `source.h`

```cpp
constexpr int DEFAULT_POLL_TARGET = 8;
constexpr int DEFAULT_MIN_SAMPLES = 6;

struct SourceConfig {                 // the glue sets every field; tests use SourceConfig{}
  int8_t min_poll{NTP_MINPOLL};       // SPEC P_lo
  int8_t max_poll{6};                 // P_hi
  bool iburst{true};                  // the start-up burst, SPEC 1.3
  bool prefer{false};
  int poll_target{DEFAULT_POLL_TARGET};   // N_t
  int filter{0};                      // F
  int min_samples{DEFAULT_MIN_SAMPLES};   // W_floor
  int max_samples{0};                 // W_cap (0: 64)
};

enum class RxStatus : uint8_t {
  RX_STATUS_SAMPLE_NEW,
  RX_STATUS_SAMPLE_STORED,
  RX_STATUS_SAMPLE_SPIKE,
  RX_STATUS_BAD_LENGTH,
  RX_STATUS_BAD_MODE,
  RX_STATUS_BAD_VERSION,
  RX_STATUS_BAD_ORIGIN,
  RX_STATUS_NOT_SYNCHRONIZED,
  RX_STATUS_BAD_TIMESTAMPS,
  RX_STATUS_BAD_DISTANCE,
  RX_STATUS_KOD_RATE,
  RX_STATUS_KOD_DENY,
  RX_STATUS_KOD_OTHER,
  RX_STATUS_SYNC_LOOP,
  RX_STATUS_STAMPS_LATE,
  RX_STATUS_NOT_ACTIVE,
};
const char *rx_status_str(RxStatus s);
enum class SourceStatus : uint8_t {
  SOURCE_STATUS_BAD_STATS,
  SOURCE_STATUS_BAD_DISTANCE,
  SOURCE_STATUS_JITTERY,
  SOURCE_STATUS_UNREACHABLE,
  SOURCE_STATUS_OK,
};

struct SourceEstimate {               // SPEC 3.6; kept code reads `usable` and `status`
  bool usable{false};
  SourceStatus status{SourceStatus::SOURCE_STATUS_BAD_STATS};
  // ... the rest of SPEC 3.6 as the implementation needs
};

struct SourceContext {                // constants shared by a client's sources
  double local_precision_us{1.0};     // rho
  double max_distance_us{3e6};        // D_max
  double max_jitter_us{1e6};          // J_max
  double phi{15e-6};                  // PHI
  double max_clock_error_ppm{1.0};    // omega
  bool serving{false};
  static constexpr int MAX_LOCAL_REFIDS = 12;
  // ... storage for the local reference IDs
  struct OwnReply { bool valid; uint8_t stratum; uint32_t reference_id; NtpTimestamp reference_ts;
                    uint32_t root_delay; };   // what our own server's reply carries (root delay: short format)
  OwnReply own[2];                    // [0] from its last publication, [1] from the one before (SPEC 2.3)
};

class Source {
 public:
  static constexpr int MIN_SAMPLES = 3;
  bool active() const;
  const SourceConfig &config() const;
  uint8_t reach() const;
  int8_t poll() const;
  bool has_stats() const;             // SPEC 3.7 test 1
  bool has_sample() const;            // a valid reply's sample was seen (reports)
  const Sample &last_sample() const;  // SPEC 2.2, last valid reply
  double last_measured_offset_us() const;
  bool sync_loop() const;             // SPEC 2.3
  uint8_t leap() const;               // latest accepted reply's leap indicator
  uint32_t sent() const;
  uint32_t received() const;
  const Regression &regression() const;
  bool truechimer{false};             // set by each selection
  bool selected{false};
};
```

`Regression` is `BasicRegression<64>` (2.3); the simulator reads `size()`, `newest_raw()`, `oldest_raw()` and
`runs_drops()` (samples dropped by trimming, SPEC 3.4) from it. Before preparation the glue also read
`reach_known()`, `reach_size()` and the reach of reference clocks for its name handling and its log; the new name
handling (section 4) gets what it needs through its own interface.

### 2.3 The estimator template (in `source.h` or a header it includes)

gps_pps keeps its own 16-pulse fit with it, without trimming:

```cpp
template<int N> class BasicRegression {
 public:
  static constexpr int MAX = N;
  void add(int64_t raw, double y_us, double distance_us);   // more optional parameters are fine
  void expire(int64_t raw_min);     // drop fit samples older than raw_min (the newest one stays) and look-back ones
  void fit(double prior_slope_ppm, double precision_us, int min_samples);   // SPEC 3.2-3.5; min_samples == MAX: no trimming
  void clear();
  bool fitted() const;
  int size() const;
  double predict(int64_t raw) const;      // y at raw
  double slope_ppm() const;
  bool slope_valid() const;
  double freq_sd_ppm() const;             // sd_b
  double skew_ppm() const;                // SPEC 3.5
  double sd_us() const;                   // jitter
  int64_t newest_raw() const;
  int64_t oldest_raw() const;
  uint32_t runs_drops() const;
};
```

`BasicRegression<16>` must be instantiated (gps_pps links against it).

### 2.4 `selection.h`

gps_pps fills a combined estimate by hand and passes it to its own `Discipline`:

```cpp
struct Combined {          // fields gps_pps sets; any further ones need defaults
  bool ok{false};
  double offset_us{0.0};
  double freq{0.0};        // dimensionless
  bool freq_valid{false};
  double freq_sd_ppm{0.0};
  double skew_ppm{0.0};
  double distance_us{0.0};
  int selected{-1};
  int used{0};
  double offset_sd_us{0.0};   // gps_pps leaves it 0
};
```

### 2.5 `discipline.h`

```cpp
struct DisciplineConfig {     // the first six fields, in this order, are initialised by position (gps_pps)
  double step_threshold_us{1e6};   // S_thr
  int step_limit{3};               // S_lim
  double max_step_us{0.0};         // X
  double max_slew_rate{1.0 / 12.0};   // R_slew
  double max_frequency{500e-6};    // F_max (dimensionless)
  double wander_ppm{1.0};          // omega for the error growth
  // further fields free, with defaults: B_upd, X_start, X_ign, K_corr (SPEC 10)
};
enum class UpdateResult : uint8_t {
  UPDATE_RESULT_STEPPED,
  UPDATE_RESULT_SLEWED,
  UPDATE_RESULT_REFUSED_STEP,
  UPDATE_RESULT_REFUSED_STEP_RESTART,
};
class Discipline {
 public:
  void init(const DisciplineConfig &cfg, int64_t now, UtcUs guess_utc, double freq, Ppm freq_skew);
  UpdateResult update(int64_t now, const Combined &c, double *step_us = nullptr);
  const ModelSnapshot &model() const;
  int updates() const;
  double freq_skew_ppm() const;
};
```

gps_pps calls `update()` once a second with `step_limit = -1`, a 1 ms step threshold and `offset_sd_us = 0`, so the
slew rule (SPEC 6.4) gives it the shortest slew; keep that working.

### 2.6 `refclock.h` and `sample_filter.h`

```cpp
struct RefclockConfig {
  bool prefer{false};
  bool trust{false};
  bool require{false};
  bool noselect{false};
  uint32_t reference_id{0};
  uint8_t stratum{0};
  int8_t poll{4};
  int filter{64};                  // SampleFilter::MAX_SAMPLES
};
struct RefclockSample {
  int64_t raw{0};
  UtcUs utc{};
  double dispersion_us{0.0};
  uint32_t generation{0};          // a change: the clock's time scale jumped (SPEC 4)
};
class Refclock {                    // implemented by gps_pps's clock; the driver interface
 public:
  virtual ~Refclock() = default;
  // The final samples taken since the last call, oldest first, at most max; called again while it returns max.
  virtual int take_samples(int64_t now, RefclockSample *out, int max) = 0;
};
class RefclockSource {
 public:
  const RefclockConfig &config() const;
  uint8_t reach() const;
  int reach_size() const;
  bool has_filtered() const;
  const Sample &last_filtered() const;
  uint32_t samples() const;        // taken from the clock
  uint32_t dropped() const;        // of which not used
  bool truechimer{false};
  bool selected{false};
};
```

`sample_filter.h` must declare `SampleFilter` with `static constexpr int MAX_SAMPLES = 64;` (the glue's default
argument). `time.py` keeps its own copy of the NTP filter limit, 16.

## 3. Configuration: symbols of SPEC.md and who sets them

| SPEC symbol | field | set by |
| --- | --- | --- |
| `P_lo`, `P_hi` | `SourceConfig::min_poll`, `max_poll` | glue `add_server()` (per server, or the platform's) |
| burst | `SourceConfig::iburst` | glue |
| prefer | `SourceConfig::prefer`, `RefclockConfig::prefer` | glue |
| `N_t` | `SourceConfig::poll_target` | glue |
| `F` | `SourceConfig::filter` | glue |
| `W_floor`, `W_cap` | `SourceConfig::min_samples`, `max_samples` | glue |
| `D_max`, `J_max` | `SourceContext::max_distance_us`, `max_jitter_us` | default (the glue reads them for its log) |
| `rho`, `PHI`, `omega` | `SourceContext::local_precision_us`, `phi`, `max_clock_error_ppm` | defaults |
| `M` | `ClientConfig::min_sources` | glue |
| `S_thr`, `S_lim` | `DisciplineConfig::step_threshold_us`, `step_limit` | glue |
| `X` | `DisciplineConfig::max_step_us` | glue |
| `R_slew`, `F_max` | `DisciplineConfig::max_slew_rate`, `max_frequency` | glue |
| `H`, `E_max` | `ClientConfig::holdover_us`, `max_error_us` | glue |
| saved frequency | `ClientConfig::initial_freq`, `initial_freq_skew` | glue (from the saved file) |
| build time | `ClientConfig::build_time_unix_s` | glue |
| reference clock options | `RefclockConfig` | glue `add_refclock()` |

## 4. Server-name handling (new core unit, wired into the glue)

### 4.1 Preparation (before step 2, by someone who is not the implementer)

So that the implementer never sees the old name handling, it is cut out of the glue first:

- `ntp_client.h`/`.cpp`: remove `needs_resolving_`, `resolve_sources_`, `next_resolving_`, `process_resolved_`,
  `handle_bad_source_`, `maybe_refresh_source_`, the lookup and bad-source parts of `poll_resolution_`, their
  constants, the `Server` fields for replacement, refresh, family alternation, last lookup time and reach checking,
  and the client members for the lookup round, its timer, interval, next replacement and last refresh. Leave each
  call site as a one-line comment `// name handling: <what was called here>`.
- `log_selection_messages_()`: remove the per-source count of bad selections and the call it made; keep the log
  messages (their wording is a separate decision) driven by `reported_` only.
- Delete the files of 1.1, keep the build broken until step 2 fills them in.
- Remove the comments in kept files that quote or name the previous reference implementation (the audit's
  item 16, and the files named in its open items), and rename the kept files and tests whose names carry it.

### 4.2 What the new unit must do

SPEC 7, as a plain C++ unit (no ESPHome includes) that the glue drives from its main loop. The glue keeps the
transport, the `Server` slots (configured name or DHCP address, port, `Endpoint`, core index), logging and the
socket release; the unit owns the decisions. It needs from the glue, at least:

- the slots: configured name (hostname or literal; none for DHCP), whether it has an address, its address;
- whether the network is connected, the raw time, random numbers (`RandomSource`);
- the lookup results (`ResolveState`, `ResolvedAddresses` from `transport.h`);
- per poll of a slot's source: its known reach register and its size (from the core);
- per selection: the report (`SelectionReport`) and the source index whose sample started it;
- each received reply (for the refresh check).

It tells the glue: which name to look up now and with which family first; the address a slot takes (or none); and
whether the slot's source must be restarted (`ClientCore::restart_source()`) and its port released
(`Transport::release()`). Its interface and names are the implementer's; the glue is rewired to it in step 2.

## 5. Execution contexts (threading)

Keep everything on the ESPHome main loop unless timing needs otherwise. The facts as the kept code has them:

| context | what runs there |
| --- | --- |
| ESPHome main loop (one task) | all of the core: every `ClientCore` call, all of the name handling, the glue's `loop()` (draining received packets, online state, sending due requests, the 1 s tick, the system-clock follower, DHCP scan, local reference IDs, loop logging, the saved frequency, events and logs); gps_pps's loop (copying PPS stamps, its labeller and fit, its own discipline); ntp_server's once-a-second publication of what it serves, and its hand-over to the client (`note_served()`); ntp_info's reads |
| lwIP tcpip thread (ESP-IDF) | the client transport's receive callback (stamps the raw clock first, copies the packet into a ring); the DNS callback (stores the result); the server's receive callback, which builds and sends the reply |
| GPIO interrupt (ESP-IDF; the handler is in IRAM, the interrupt is installed without `ESP_INTR_FLAG_IRAM`) | the PPS edge: one raw-clock stamp into a ring, nothing else |
| any task (consumers) | `PreciseClock` readers (`ModelClock` over the published model): audio sync (the server's reply path is in the tcpip thread, above) |
| host build | no tcpip thread: the BSD transport's non-blocking sockets are polled from the main loop |

No component starts a task of its own.

The core's 1 s tick is not a timer of its own: the glue calls `tick()` from its `loop()` once a second has passed
(and at an armed leap second). ESPHome's main loop runs continuously, with no sleep between loops, so the tick
wakes nothing and costs no wake-up. On a device that deep-sleeps, the whole firmware stops, the core included: no
polls, no ticks; it runs again only when the device is awake.

### 5.1 Where each timestamp is taken

- **Receive (client, ESP-IDF):** the raw clock (`esp_timer_get_time()`) read first thing in lwIP's receive callback,
  in the tcpip thread, before any copying, so the main loop's latency (up to a loop period) doesn't enter the
  measurement.
- **Receive (client, host):** the kernel's socket receive stamp (wall clock), moved onto the raw clock by the
  difference of the two clocks read together when the main loop reads the packet (`RxStampMapper`, in the main
  loop). Each read is bracketed by the two clocks and the system step count; when the clocks' difference moved by
  more than slewing explains, or the step count moved, the system clock was stepped, and every packet still queued
  gets the raw clock at its read instead, until a read finds the queue empty. Without kernel stamps, the raw clock
  when the main loop reads it.
- **Transmit (client):** the raw clock read right before the send call (ESP-IDF: under the lwIP core lock, after the
  buffer is built); the glue passes it to `set_transmit_raw()`. `make_request()` uses the time it was called as the
  default.
- **PPS edge:** the raw clock read in the interrupt handler.
- **Server reply:** receive stamp first thing in the tcpip-thread callback; transmit stamp written into the reply
  right before it goes to the stack.

### 5.2 State that crosses contexts, and how

| state | writer -> reader | hand-over |
| --- | --- | --- |
| the model (`ModelSnapshot`) | core (main loop) -> any task | `SeqLock` in `ClientCore::published()`: single writer, lock-free readers; the core publishes after every model change (update, step, leap, slew re-plan) |
| gps_pps's model | gps_pps (main loop) -> any task | its own `SeqLock` |
| received client packets with stamps | tcpip thread -> main loop | single-producer / single-consumer ring: head stored with release by the producer, tail by the consumer; a full ring drops and counts (atomic) |
| DNS result | tcpip thread -> main loop | the address is written, then the state is stored with release; the main loop loads the state with acquire before reading the address |
| sends and DNS queries | main loop -> lwIP | made under the lwIP core lock (required configuration) |
| system clock step and its step count (`system_step_to()`) | main loop -> tcpip thread (the server's local clock, as its generation) | on ESP-IDF the step and the count are taken together under the lwIP core lock, which the tcpip thread holds while it handles a request; the count is an atomic |
| PPS stamps | interrupt -> main loop | ring with an atomic head (release in the ISR); the main loop copies out with interrupts masked |
| what the server serves (stratum, reference ID, root delay/dispersion, leap) | main loop -> tcpip thread | `SeqLock` in the server, published once a second from the client's `status()` |
| server statistics, per-client last-seen time | tcpip thread -> main loop | atomics |
| server rate-limit table | tcpip thread only | not shared |
| when the flash was last written or erased (ESP32, the glue's `flash_ops.*`; not in the core) | the task that runs the flash operation -> main loop (the client's glue marks a reply whose request was out meanwhile as `stamps_late`: the core sets its reach bit and uses no sample) and tcpip thread (the server drops a request stamped right after) | two 32-bit atomics and a count; readers never wait |

The core itself has no locks and no atomics of its own besides publishing the model: it must only ever be called
from one context, and nothing it owns is read from another, except through `published()`. A reference clock's
`take_samples()` is called from the core's `tick()`, so on the main loop; a driver whose samples come from an
interrupt hands them over itself (as gps_pps does, above).

## 6. Test suites that must pass

- `python3 tests/run.py`: the unit tests (core, gps_pps, ntp_server, ntp_info) and the simulator, in the dual-stack,
  IPv4-only and IPv6-only builds; also with `--sanitize address` and `--sanitize thread`.
- `python3 tests/glue/run.py`: the ESPHome glue against a test transport.
- every script in `tests/host/` (`*_test.py`): host builds against a local reference server and against our own
  server, and the address-family test.
- `python3 tests/clknetsim/run.py`: the network/clock simulator scenarios.
- `python3 tests/components/build.py --config-only`, and `python3 tests/components/build.py` (compile tests).
- `python3 tests/lint.py --esphome <ESPHome checkout>`: format, ruff, pylint, ESPHome's own lint.

The kept unit tests in `tests/core/` (clock model, addresses, packets, leap seconds, address-family order, log
formatting) must pass unchanged; the new unit tests replace the four deleted files (1.1).
