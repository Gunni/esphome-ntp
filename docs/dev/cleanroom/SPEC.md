# NTP client core: specification

This is the behaviour the NTP client core must have: what it does with replies, how it estimates each source,
how it picks and combines sources, how it steers the clock model, how it schedules polls, and how it keeps
server names resolved. It is written to be implemented from, together with `INTERFACE.md` (the boundary to the
code that stays) and the RFCs listed in section 12.

Where this text gives a formula, the formula is the requirement; where it gives a reason, the reason is there so
that edge cases can be decided the same way. Section 11 lists where this specification deliberately differs
from the behaviour of the code it replaces.

## 0. Conventions

### 0.1 Units and signs

- Times on the raw clock are signed 64-bit microseconds (`raw`). The raw clock is monotonic and never adjusted.
- Offsets, delays, dispersions and distances are `double` microseconds unless a name says otherwise.
- Frequencies are dimensionless rate errors (1e-6 = 1 ppm) where they are applied to the model, and ppm where
  they are bounds or standard errors (`*_ppm`). The interface (INTERFACE.md) says which is which per field.
- **Offset sign**: an offset is *source minus clock*. Positive means the clock is behind the source.
- Quantities called a *bound* (skew, error bound, distance) are meant to contain the true error with high
  probability; quantities called a *standard deviation* (sd) or *standard error* are 1-sigma estimates.

### 0.2 The clock model (kept, not part of the core)

The model maps raw time to UTC as a piecewise-linear function with a frequency term and a temporary slew term
(`clock_model.h`, kept). The core owns one model, changes it only through its writer operations (re-anchor,
step, slew, set frequency, set error, set valid) and publishes a copy after every change through the kept
single-writer publication (`seqlock.h`). The model also carries an error bound: `err0` at the anchor plus
`err_rate` per microsecond of age plus the slew still pending.

### 0.3 Model-independent samples (kept representation)

A stored sample keeps the source's time as `y = source_time(raw) - (raw + epoch)` (`sample.h`, kept), where
`epoch` is one constant per client, set from the first sample that arrives (from any source). Samples stored this
way stay valid when the model is stepped or slewed; an offset against the model is computed when needed as
`y - (UTC_model(raw) - (raw + epoch))`. The per-source estimator therefore fits a line to `y` against raw time,
and its slope is the oscillator's own rate error, independent of the model's frequency.

### 0.4 Symbols for parameters

Parameters are named by symbols here. INTERFACE.md maps each symbol to the configuration field the kept code
sets. Defaults and ranges are in section 10.

| symbol | meaning |
| --- | --- |
| `P_lo`, `P_hi` | a server's lowest and highest poll exponent (interval 2^P s) |
| `N_t` | the poll adaptation's pace: about `4 N_t / P` well-predicted samples per octave at exponent `P` |
| `W_cap` | the largest number of samples in a source's fit |
| `W_floor` | the fewest samples window trimming may leave in a fit |
| `F` | an NTP source's median-filter length in polls (0: off) |
| `D_max` | the largest root distance a selectable source may have |
| `J_max` | the largest residual sd (jitter) a selectable source may have |
| `rho` | the local clock's precision (µs) |
| `PHI` | the frequency tolerance used for a sample's dispersion (RFC 5905 7.2) |
| `omega` | the oscillator's wander allowance (ppm): error growth beyond the measured bounds |
| `M` | the fewest agreeing sources needed to follow anyone |
| `S_thr`, `S_lim` | the step threshold, and the number of updates during which stepping is allowed |
| `X`, `X_start`, `X_ign` | the largest accepted correction once checking starts; updates before checking starts; corrections over `X` ignored before the discipline starts over |
| `R_slew` | the fastest extra rate a slew may add |
| `F_max` | the largest frequency correction that is taken |
| `B_upd` | a measured frequency bound above which the measurement moves no frequency |
| `K_corr` | the correction-time ratio (how slowly an offset is slewed relative to its uncertainty) |
| `H`, `E_max` | holdover duration, and the error bound that ends holdover early |

## 1. Polling

### 1.1 Poll level

Each NTP source has a real-valued *poll level* `L` with `P_lo <= L <= P_hi + 1`. The poll exponent used for
scheduling is `P = min(floor(L), P_hi)`. The level starts at `P_lo`. Every event below adds an adjustment `a` to
`L`, then clamps it: below `P_lo` it becomes `P_lo`, above `P_hi + 1` it becomes `P_hi + 1`. A reported poll value
is `P`.

Why a level and not an integer: small, frequent adjustments (one per reply) accumulate, so the exponent moves only
when the evidence for a move has built up; the clamp at `P_hi + 1` keeps one step of headroom at the top so that a
single small negative adjustment at `P_hi` doesn't immediately lower the exponent.

Adjustments:

| event | `a` |
| --- | --- |
| a request goes out while the previous one is still unanswered (the previous one is now counted as missed) | `+1/4` |
| a valid reply that is no sample (KoD, unsynchronised server, received before it was sent, root distance too big, timing loop) | `+1/8` |
| a valid reply whose sample fails the spike test (2.4), or whose stamps were held up (2.1 test 11a) | `+1/32` |
| a new sample enters the fit (3.x), with prediction error `e` and peer distance `d` (below) | see below |

For a new sample: let `e = |y_new - y_pred|`, where `y_pred` is what the source's statistics predicted for the
sample's raw time *before* the sample was added (the fitted line once the source has at least 3 samples; with 1
or 2 samples the newest stored sample carried forward at the model's current frequency; with none the model
itself), and `d = dispersion + delay / 2` of the new sample.

The source's *jitter* `sigma` is the fit's residual sd (3.3) before the sample was added (`d` while the fit has
fewer than 3 samples); `z = (y_new - y_pred) / sigma` is the signed miss in jitters. The source keeps a running
mean of the signed misses, `bias := bias + (clip(z, -4, 4) - bias) / 4` (starting at 0). With `P` the current
exponent and `step = P / (4 * N_t)`:

- `|z| > 4` (the prediction missed): `a = -min(1, 2 * step)`.
- Otherwise, the fit made with the sample was trimmed by the runs test (3.4): `a = 0` while the fit still holds at
  least `N_t` samples, else `a = -min(1, 2 * step)` (the window was cut short).
- Otherwise: `a = +step` when the fit holds at least `N_t` samples and `|bias| <= 1.5`; else `a = 0`.

This is the poll process of RFC 5905 13 put as a level: the interval grows while the clock is predictable and
shrinks when it isn't. There an offset within PGATE = 4 jitters counts towards a longer interval by the current
exponent, a larger one twice as much towards a shorter one, and the exponent moves once the count passes a limit
(30; `4 * N_t` here, 32 at the default `N_t`), so a source that is tracked well climbs at a steady pace (8 samples
per octave at poll 4, about 3 at poll 10), and one that is not comes down faster than it went up, by at most one
octave per sample. What is added to it, and why:

- The yardstick is the jitter, what a prediction scatters by; the sample's own distance (half its delay is usually
  far larger) would let a prediction that misses by the oscillator's wander pass.
- A wandering oscillator makes the predictions miss in one direction for a while; noise doesn't. The running mean
  of the signed misses tells the two apart: while it is large the interval is held, not grown, whatever single
  samples say. Single misses beyond 4 jitters happen on clean paths too (a few per cent, heavy-tailed delays), so a
  miss isn't enough to tell wander.
- A trimmed window that still holds `N_t` samples is held, not shortened: trimming at the 5 % level fires on clean
  data too, and the sine of a room's temperature trims a window now and then without the interval being too long.
  Cut below `N_t`, the window says the oscillator wanders faster than the interval follows.
- No growth before the fit holds `N_t` samples: a short window doesn't yet tell how far the source extrapolates.

### 1.2 Schedule

- A newly added source is due at once. A source is due when it is active, online and `raw >= next_poll`.
- After a request goes out, the next poll is scheduled at `t1 + T` where `T` is the interval for the current mode
  (below), lengthened by a uniform random fraction in `[0, 0.02)` of itself (independent per scheduling). The
  randomisation only lengthens, so an interval is never below its nominal value and never below the protocol
  minimum 2^4 s outside bursts. Why: devices that started together must not poll in lock-step (RFC 8633 3.6).
- Normal mode: `T = 2^P` s. Burst (1.3): `T = 2 s`.
- After a valid reply that changed `P`, or that ended a burst, the next poll is re-scheduled to
  `t1 + randomised(2^P s)` of the last request (the interval counts from the request, not from the reply). Within
  a burst the burst spacing stays.
- Before an armed leap second (6.6), no poll is due from 5 s before it until 5 s after it was applied: a reply
  stamped on one side of the leap and judged on the other would look like a 1 s offset.

### 1.3 Initial burst

When the source's burst option is on (default on), a burst starts when the source starts, and again whenever it
comes back online (1.5) or the clock resumes after a pause (1.7), but never because the
reach history ran empty. In a burst, requests go out 2 s apart (randomised as above) until 4 good samples have
arrived (replies that pass every test including the spike test; replies that are no sample don't count), or until
8 requests have been sent; the 8th request (or the request after the 4th good sample) is scheduled at the normal
interval. RFC 5905 13 describes a burst of eight packets two seconds apart; stopping after four good samples
gets the same start-up information with fewer packets.

### 1.4 Reach history

Each source keeps an 8-bit reach register (RFC 5905 9.2, 13): when a request goes out the register shifts left by
one and a 0 enters; a valid reply that is a candidate for a sample (it passed the packet tests, see 2.1: not a
KoD, not unsynchronised, not over the root-distance limit) sets the lowest bit. The source also counts:

- `known`: the register without the bit of a request still awaiting its reply (shifted right by one while one is
  outstanding);
- `size`: how many polls the register holds, up to 8 (reset to 1 when the source goes offline, see 1.5);
- `unreach_run`: polls in a row after which the register was empty (0 once any bit is set again).

### 1.5 Online and offline

The glue tells the core whether each source can be sent to at all (network up, address known). While offline no
poll is due (so none counts as missed), the register is cleared, `unreach_run` becomes 1, `size` becomes 1, an
outstanding request is abandoned. Going online makes the source due at once, with a burst.
A source starts online. If going offline leaves a followed source, a selection without clock update runs (5).

### 1.7 Pause and resume

The glue stops calling for requests while paused. On resume every source is made due now with a burst.

### 1.8 Kiss-o'-Death RATE

A RATE reply (RFC 5905 7.4) is a valid reply that is no sample. The next poll is pushed back once: it is the time
the next request would have been due (from the last request, the burst spacing during a burst, else `2^P`) plus 4
further intervals of `2^P`, randomised as in 1.2, measured from the reply.
`P` itself is not changed by the RATE (only by the `+1/8` of a non-sample reply). A burst in progress is not ended,
but has no good samples left to wait for: its next good sample ends it. Why once and not persistent: the server
asked for less traffic now; a persistent rate cut would leave a recovered server under-used for good.

## 2. Reply validation and sample intake

### 2.1 Tests, in order

A reply for source `i` received at raw `t4` is checked in this order; the first failure decides the outcome
(INTERFACE.md names the outcome codes):

1. Not an active source: `NOT_ACTIVE`.
2. Length is not exactly 48 bytes, or the header doesn't decode: `BAD_LENGTH`. No extension fields are accepted
   (none are ever sent; RFC 7822 says a server must not add fields the client didn't send).
3. Mode is not server (4): `BAD_MODE`.
4. Version is not 3 or 4 (RFC 5905 7.3; 3 is RFC 1305): `BAD_VERSION`.
5. No request outstanding, or the origin timestamp is not the nonce our request carried (2.6): `BAD_ORIGIN`.
   (Bogus, duplicate, replayed or late reply, RFC 5905 8.)
6. Receive or transmit timestamp is zero: `BAD_TIMESTAMPS`. (Not a valid reply: the outstanding request stays
   outstanding, so the server's real reply can still match.)

From here on the reply consumes the outstanding request (one reply per request).

7. Stratum 0 (KoD): RATE as 1.8 (the RATE outcome); DENY or RSTR (the DENY outcome); any other code (the other-KoD outcome). All three are
   no sample and set no reach bit; the poll level gets `+1/8`; a missing sample is counted for the median filter
   (2.5). For DENY/RSTR the source is **not** demobilised (unlike RFC 5905 7.4's suggestion): it is polled on as
   scheduled, so that a server that recovers (or a misconfigured access rule that is fixed) is used again as soon
   as it answers with the time.
8. Leap indicator 3 or stratum >= 16: `NOT_SYNCHRONIZED` (no sample, `+1/8`, missing sample for the filter).
9. Timestamps converted with the era pivot (the model's current UTC once valid, else the build time). A server
   transmit time earlier than its receive time is **not** rejected: a server answering within its own precision
   may fuzz the two stamps in either order. (`t4 < t1` is test 11b: it doesn't make the reply invalid.)
10. Root delay / 2 + root dispersion >= 16 s (RFC 5905 MAXDISP): `BAD_DISTANCE` (no sample, `+1/8`, missing
    sample for the filter).

A reply that gets here sets the reach bit, resets the unanswered counter, and records the leap indicator,
stratum and reference ID as the source's latest.

11. Timing-loop test (2.3): `SYNC_LOOP` (no sample, `+1/8`, missing sample for the filter).
11a. Stamps held up: the glue reports that the request's or the reply's stamp was taken late (on the ESP32, the
    flash was written or erased while the request was out; nothing in the packet shows it): `STAMPS_LATE` (no
    sample, `+1/32`, missing sample for the filter). The reply has set the reach bit: the server did answer.
11b. Received before it was sent, `t4 < t1` (raw; impossible on a monotonic raw clock, so a stamping fault):
    `BAD_TIMESTAMPS` (no sample, `+1/8`, missing sample for the filter). As in 11a the reply has set the reach bit:
    the server did answer, synchronised; only the sample, whose delay would be wrong, is dropped.
12. Sample computation (2.2), then the spike test (2.4): `SAMPLE_SPIKE` if it fails (`+1/32`, missing sample for
    the filter).
13. Otherwise the sample goes to the filter if one is configured (`SAMPLE_STORED` while the filter holds it, or
    `SAMPLE_NEW` when the filter completed a sample) or straight into the estimator (`SAMPLE_NEW`); it counts as
    a good burst sample.

Every outcome from 7 on is a valid reply for the reach register (reach bit as stated) and re-schedules per 1.2.
A reply that leaves a new sample in the estimator (from the filter or directly) starts a selection with clock
update, naming this source as the one with the new sample (5).

### 2.2 On-wire computation (RFC 5905 8)

With `t1` (raw, the transmit stamp the glue reported, else the time the request was built), `t2`, `t3` (server,
converted to Unix nanoseconds), `t4` (raw receive stamp):

- `raw_mid = t1 + (t4 - t1) / 2` (integer, the sample's raw time);
- `y = (t2 + t3) / 2 - raw_mid - epoch` (µs, see 0.3; the epoch is set from this sample if unset, as
  `(t2/2 + t3/2)/1000 - (t1 + t4)/2`);
- `delay = max(rho, |(t4 - t1) - (t3 - t2)|)`;
- `dispersion = rho + server_precision + PHI * (t4 - t1)` (RFC 5905 8, `epsilon`);
- the server's root delay and root dispersion as carried in the reply.

The sample's *peer distance* is `d = dispersion + delay / 2`; its *root delay* (to the primary) is
`server_root_delay + delay`, its *root dispersion* `server_root_dispersion + dispersion`, and its root distance
root delay / 2 + root dispersion (RFC 5905 A.5.5.2, without the minimum per hop).

For reports only, the core keeps the last valid reply's sample (whatever the spike test and filter did with it)
and its offset against the model at the time it arrived.

### 2.3 Timing loops

Only while the clock is served to NTP clients (the glue says so) can a server be synchronised to this device; only
then are two tests made:

- the reply's stratum is 2 or more and its reference ID equals the reference ID of one of this device's addresses
  (RFC 5905 7.3: IPv4 address, or the first 4 bytes of the MD5 of the IPv6 address; the glue supplies up to 12);
- the reply is this device's own server's: its stratum, reference ID, reference timestamp and root delay (within
  one unit of the short format) equal those of a reply our own server builds from what it last published about
  this clock, or, for 1 s after a newer publication, from the one before it (the server publishes once a second,
  so a reply built just before a publication still carries the older values). The glue hands each publication to
  the core: whether it serves this clock, its stratum, reference ID, root delay, and the raw time of its last
  update; the reference timestamp is that raw time's UTC on the model as it is when the reply is checked, as the
  server computes it when it answers, or, for 1 s after the model last changed (an update, a leap), on the model
  before that change (the server may have answered before an update the client made before checking the reply).
  The match is exact: a reply from another server with the same stratum, reference ID and root delay differs in
  its reference timestamp. A publication equal to the last one changes nothing (the older one keeps its time).

Either one makes the reply `SYNC_LOOP`. The source's earlier samples stay; the selection judges it by them. A
source is reported as looped while its latest valid reply was one.

### 2.4 Spike test

Once the source's fit holds at least 6 samples, a new sample is a spike when its extra delay is large compared
with how well the source's offsets are known:

- `excess = (delay - delay_min) / 2`, where `delay_min` is the smallest delay among the samples the estimator
  keeps (fit and look-back, 3.1);
- `allow = 10 * sd + age * (skew + omega)`, where `sd` is the fit's residual standard deviation (3.3), `skew` the
  fit's frequency bound in ppm (3.5), and `age` the time in seconds from the fit's newest sample to this sample;
- the sample passes when `excess <= allow`;
- otherwise it still passes when `|y - y_line(raw)| - excess > allow`: its offset moved by more than the extra
  delay explains, which means the path or the server changed, and dropping it would hide that.

Why half the delay: the offset error a delay increase can cause is at most half of it (RFC 5905 8). The age term
lets the allowance grow while the source has not been sampled for a while.

### 2.5 The NTP median filter (optional, length `F`)

With `F > 0`, good samples go into a filter instead of straight into the estimator. The filter counts polls: every
good sample counts one, and so does every poll that ended without a sample (a missed reply detected when the
next request goes out, a non-sample reply, a spike). When `F` polls have been counted, the filter makes one
sample from the samples it holds (at most `F`, the newest), if it holds any, and empties; the count restarts.

The filtered sample (own design):

1. Detrend: `o_k = y_k - f * (raw_k - raw_first)`, with `f` the model's current frequency (dimensionless), so that
   the oscillator's drift over the filter period doesn't widen the spread.
2. The output offset is the median of the `o_k` (the mean of the two middle values for an even count); its raw
   time is the mean of the raw times of all held samples, rounded; its `y` is the median plus `f` times the
   output time's distance from `raw_first`.
3. Spread: `MAD = median |o_k - median|`, `s = 1.4826 * MAD` (the normal-consistent scale of the median absolute
   deviation; Hampel 1974, Rousseeuw & Croux 1993). The standard error of the median is taken as
   `se = 1.2533 * s / sqrt(n)` (asymptotic efficiency of the median under normal errors, `sqrt(pi/2)`).
4. Delay, root delay, root dispersion: the means over the held samples. Dispersion: `max(mean dispersion, se)`;
   root dispersion: `max(mean root dispersion, se)`. Stratum and reference ID: the newest sample's.
5. A filter whose samples aren't in increasing raw order rejects the out-of-order one.
6. Provisional samples: a filtered sample made while the discipline has no frequency estimate yet (its frequency
   bound `s`, 6.3, is not below `B_upd`: no saved frequency and no frequency taken from an update) is
   *provisional*. It goes into the estimator like any other, since the first frequency estimate can only come from
   such samples; but as soon as the estimator's fit window holds 3 samples that are not provisional, every
   provisional sample is removed from it (fit window and look-back store) and the fit is made again. The same holds
   for the reference-clock filter (4). Why: detrended at a frequency far from the oscillator's, the held samples
   form a ramp, and the filter's output is biased wherever its trimming is uneven (a few outliers on one side of
   the ramp); the first update needs these samples, later fits must not keep them.

### 2.6 Request contents

Each request is an NTP v4 client packet (RFC 5905 7.3) with leap 0, the poll field set to the exponent used for
scheduling, and a random 64-bit transmit timestamp (lowest bit forced to 1, so never zero) used as the nonce for
test 5. All other fields are zero. Why random: it hides the client's clock and makes an off-path spoof need a
64-bit guess (RFC 9109 3.1 for the related port argument; RFC 8633 5.1 on leaking information).

## 3. The per-source estimator

### 3.1 Storage

Each source (and each reference clock, 4) keeps its samples oldest first, in two parts:

- the *fit window*: up to `W_cap` samples (at most 64) that the line is fitted to; each with raw time, `y`, peer
  distance, delay, root delay and root dispersion;
- the *look-back store*: samples that recently left the fit window, kept only for the trimming test (3.4), at
  most as many as the fit window holds at the time; each with raw time, `y` and delay.

Adding a sample when the fit window is full moves the oldest fit sample to the look-back store (dropping the
oldest look-back samples beyond the limit). There is no age limit: samples leave only through the capacity limit
or through trimming. (An expiry by age exists for callers outside the client; INTERFACE.md.) A leap second (6.6)
shifts every stored `y` by the leap's size.

### 3.2 Weights (own design)

Every fit recomputes the weights from the peer distances `d_k` of the samples in the fit window (before trimming):

- `d_min = min d_k`, `x_k = max(0, d_k - d_min)` (the excess distance of each sample);
- `s = max(rho, median of x_k)`;
- `w_k = 1 / (s^2 + x_k^2)`, then normalised so that the weights sum to the number of samples.

Why: a sample's offset error is bounded by its distance, and the part of the distance above the window's best is
mostly queueing that the sample may carry as offset. Modelling each sample's error variance as a common floor plus
its excess squared gives samples near the best path about equal weight and down-weights congested ones as the
square of their excess; tying the floor to the window's typical excess keeps the weighting scale-free (a jittery
Wi-Fi path and a quiet wired one are treated alike).

### 3.3 Weighted least squares

Fit `y = a + b * x` by weighted least squares (Draper & Smith, *Applied Regression Analysis*, ch. 9; Montgomery,
Peck & Vining, *Introduction to Linear Regression Analysis*, 5.5), with `x` in seconds measured from the newest
sample in the fit (so `a` is the offset at the newest sample). With the normalised weights over the `n` samples in
the fit:

- `xm = sum(w x) / sum(w)`, `ym = sum(w y) / sum(w)`, `Sxx = sum(w (x - xm)^2)`, `Sxy = sum(w (x - xm)(y - ym))`;
- the slope is *valid* when `n >= 3` and `Sxx / sum(w) > 0.25 s^2` (three points spread over about a second at
  least);
- `b = Sxy / Sxx` (µs/s = ppm) when valid; otherwise `b` is the caller's prior (the model's frequency in ppm);
- `a = ym - b * xm`;
- residual variance `var = (sum(w r^2) / sum(w)) * n / (n - 2)` for `n > 2`, with `r = y - (a + b x)`; for
  `n <= 2` it is `rho^2`; in every case at least `rho^2` (so collinear points don't give zero);
- residual sd (*jitter*): `sqrt(var)`;
- slope standard error `sd_b = sqrt(var / (n * Sxx / sum(w)))` ppm when valid, else 2000 ppm;
- offset standard error at the newest sample `sd_a = sqrt(var / n + (xm * sd_b)^2)` µs when valid, else 4 s;
- degrees of freedom `nu = n - 2`.

The fit is not made with zero samples.

### 3.3a Asymmetry of the delay jitter

A delay above the smallest one of the fit window is extra waiting on the way out, on the way back, or both. The
offset moves by half the difference of the two (RFC 5905 8). When the share `1/2 + k` of the extra wait is on the
way out, every offset leans by `k` times its extra delay, with `k` between -0.5 and +0.5.

`k` is the coefficient of the delay in the fit `y = a + b x + k (d - d_ref)`, with `d_ref` the smallest delay in the
fit window and the weights of 3.2. It is computed from the fit of 3.3: `k = sum(w r e) / sum(w e^2)`, with `r` the
residuals of that fit and `e` the delays `d - d_ref` less their weighted fit on `1` and `x`. Its variance is
`(sum(w r^2) - k^2 sum(w e^2)) / (n - 3) / sum(w e^2)`, at least `rho^2 / sum(w e^2)`.

- `k` is used when the fit is valid, `n >= 4` and `|k|` is over `t(n - 3)` standard errors, with `t` the 99.95 %
  quantile of the t distribution (a two-sided 99.9 % test), the level of the frequency bound (3.5). A `k` that noise
  could give would add that noise to every offset. The test needs `n - 3 >= 1` degrees of freedom, and `t` is large for
  small `n`, so no other minimum is set.
- `k` is held to -0.5 .. +0.5.
- With `k` in use, every `y` of the fit window and of the look-back store is replaced by `y - k (d - d_ref)`
  in the fit (3.3), the runs test (3.4), the best sample (3.6) and the prediction miss of 1.1. The line is then the
  offset at the smallest delay, the one with the least extra wait.
- `k` is estimated at every fit, from the whole window before trimming, and `d_ref` is the smallest delay of that
  window as well. The line is fitted again with it.

### 3.4 Window trimming by a runs test

A line that fits the window well leaves residuals whose signs alternate at random. When the oscillator wandered
(temperature), the old part of the window lies on another line and the residuals form long runs of one sign. The
window is trimmed from the oldest end until the signs look random:

1. Start with all `n` samples of the fit window. Fit (3.3).
2. Stop if the slope is not valid, or `n <= 3`, or `n <= W_floor`.
3. Take the residuals against the current line of the `n` fit samples and of up to `n` of the samples just older
   than the fit (from the trimmed-off part and the look-back store, newest first), in time order: `N` residuals.
4. Classify each residual as positive (`r > 0`) or not; let `n1`, `n2` be the counts, `R` the number of runs
   (maximal blocks of one class).
5. If the runs are too few for chance at the 5 % level (8.1), drop the oldest fit sample (`n -= 1`), refit, and
   go to 2. Otherwise stop.

Afterwards the dropped samples are moved to the look-back store (within its limit). The number of samples
dropped this way is counted (for reports).

Why the look-back samples: right after a trim, the survivors alone fit their own line; the older samples tell
whether that line is still consistent with the recent past, so a window that was trimmed too little is trimmed
further.

### 3.5 Frequency bound (skew)

The fit's frequency *bound* is `skew = sd_b * t(nu)` ppm, where `t(nu)` is the 0.9995 quantile of Student's t
distribution with `nu = n - 2` degrees of freedom (a two-sided 99.9 % interval), computed as in 8.2. With no valid
slope it is 2000 ppm.

### 3.6 Best sample, interval and distance

After each fit, the *best sample* is the fit sample with the smallest
`root_distance_k + skew * (raw_newest - raw_k)` (its root distance grown at the skew to the newest sample): the
one that bounds the source's error most tightly. Kept: its raw time, `y`, root distance and root delay.

A source's estimate at raw `now`:

- `offset = line(now) - model_offset_at(now)` (the fitted line, against the model);
- interval centre `c = y_best + b * (now - raw_best) - model_offset_at(now)` (the best sample carried forward
  with the slope; the signed difference);
- `age_best = |now - raw_best|` seconds;
- staleness: with `L = now - raw_newest` and `span = raw_newest - raw_oldest` (fit window), add
  `omega * max(0, L - span)` once the source has gone longer without a sample than its window spans; this lets
  the distance of a silent source that stays selectable grow;
- `distance = root_distance_best + skew * age_best + staleness`; the selection interval is
  `[c - distance, c + distance]`;
- also reported: slope (frequency), slope validity, `sd_b`, `skew`, `sd_a`, jitter, the latest sample's delay,
  stratum, reference ID, root delay, root dispersion, and the raw times of the oldest and newest fit samples.

### 3.7 Selectability

A source is selectable ("usable") when all of these hold, checked in this order; the first that fails is the
reported reason:

1. It has statistics: at least 3 samples in the fit, or (with `W_cap` set to 1 or 2) exactly `W_cap` samples, and
   its latest sample's stratum is below 16. Fails: `BAD_STATS`. (A source with fewer than 3 samples because its
   window is set that small is usable; its jitter is then taken as `J_max`.)
2. `distance <= D_max` and the interval's ends are in order (a NaN fails): else `BAD_DISTANCE`.
3. `jitter <= J_max`: else `JITTERY`.
4. Reachability: its reach register is not empty (a valid reply to at least one of its last 8 polls, RFC 5905's
   reach): else `UNREACHABLE`. (A source that has stopped answering is not followed on its old samples: whatever
   else still answers takes over, and with nothing else the clock runs on in holdover.)

## 4. Reference clocks

A reference clock (a driver behind the kept reference-clock driver interface, INTERFACE.md) is a source beside the servers. Per clock: a
poll exponent `P_rc` (default 4), a filter capacity (default 64, at most 64), selection options (prefer, trust,
require, noselect), its reference ID and stratum (default 0).

- Every tick the core takes the clock's new samples (oldest first, in batches) and, for each:
  - if its time-scale generation differs from the previous sample's, everything learned so far (filter and
    estimator) is dropped;
  - it is dropped if it is from the future or older than `max(2 * 2^P_rc s, 4 s)` (a clock may hold a sample back
    until its label is final; the 4 s floor keeps that from expiring samples at poll 0);
  - its dispersion is at least `rho`; it goes into the filter (out-of-order samples are dropped and counted).
- Every `2^P_rc` s (the first poll at once), a poll: the reach register shifts and records whether the past
  interval had any sample; `size` and `unreach_run` as for servers (1.4). The filter (below) makes one sample from
  what it holds and empties; that sample (stratum and reference ID from the configuration, delay 0, root delay 0,
  root dispersion its dispersion) goes into the clock's estimator (3), fitted with `W_floor = 6`, and a selection
  with clock update runs naming this clock, unless it is noselect or a leap second was applied less than 5 s ago
  (the clock's seconds are relabelled a moment later than ours). Without a filtered sample, and with the register
  now empty, a selection without clock update runs (it may have been the followed source).
- The reference-clock filter (own design): with the samples' detrended offsets `o_k` (2.5 step 1), sorted, the
  output offset is the 20 % trimmed mean (drop `floor(0.2 n)` from each end, average the rest; Tukey & McLaughlin
  1963, Wilcox, *Introduction to Robust Estimation and Hypothesis Testing*, 3.2). Its standard error is
  `s_w / (0.6 * sqrt(n))`, where `s_w` is the sd of the 20 % winsorised sample (each trimmed value replaced by the
  nearest kept one); with fewer than 2 samples it is `rho`. The output time is the mean raw time of all held
  samples; dispersion and root dispersion `max(mean dispersion, standard error)`. Its outputs made before the
  discipline has a frequency estimate are provisional, as 2.5 step 6.
- Selectable as 3.7, but with no delay; a reference clock counts as not in the selection when noselect.
- In the client status a selected reference clock reports stratum `stratum + 1`, its reference ID, its poll, no
  root delay, and root dispersion as 6.8 from its own estimator.

## 5. Selection

A selection runs after every new sample in an estimator (with clock update), and without clock update when a source
became unreachable (its register ran empty at a poll), went offline, or a followed server was restarted (7) or
removed (a DHCP server the lease no longer names). It produces the selection report (INTERFACE.md,
`SelectionReport`), and possibly a clock update (6).

### 5.1 Candidates

Every active NTP source and every reference clock that is not noselect is evaluated (3.6, 3.7); those that pass all
four tests are the candidates. A followed source whose register runs empty is therefore dropped by the selection
that runs then (without clock update, 5). Each candidate carries: interval centre and
half-width (distance), tracking offset (3.6 `offset`), `sd_a` and the raw time of its newest sample, stratum,
whether it is an NTP source, prefer/trust/require, frequency and validity, `sd_b`, skew, and its reach `size`.
"Some source requires" is decided over all reference clocks with `require`, candidates or not.

### 5.2 Waiting at start-up

While nothing is followed yet (none chosen, or the last selection failed), the selection waits (outcome
`WAITS_STATS`, nothing else happens) when all of these hold:

- there is at least one candidate;
- no candidate's reach `size` has reached 8;
- some active source (server, or non-noselect reference clock) is not yet selectable for lack of samples
  (3.7 test 1), and replied to at least one of its last two polls (bits 0-1 of its known reach register).

Why: servers polled side by side should be judged together, so that a falseticker that happens to answer first
can't set the clock; a server that has stopped answering holds nothing back for more than two polls, and the wait
ends for good once any candidate has 8 polls of history.

### 5.3 Agreement

Intervals `[c - d, c + d]` (closed). The point of agreement is searched among the candidates' lower ends; for each
such point count the candidates whose interval contains it (`count`), how many of those are trusted (`trust`),
whether one of them is preferred, and the sum of their distances. The best point has the most trusted intervals;
then the most intervals; then one with a preferred interval; then the smallest distance sum. (With at most 12
candidates trying each lower end is exact and cheap; the maximum overlap is always reached at some lower end.)

- If any trusted interval contains the best point, the majority is counted among trusted candidates only: more
  than half of the trusted candidates must contain the point. Otherwise more than half of all candidates must.
  Failing that: `NO_MAJORITY`, and every candidate is a falseticker. (Two sources that disagree are not followed,
  whichever is preferred: there is no telling which is wrong.)
- Survivors (truechimers): candidates whose interval contains the best point. When trusted candidates decided,
  a candidate that is not trusted survives only if its whole interval lies within the intersection of the trusted
  survivors' intervals (else `UNTRUSTED`), so it can't move the result out of what the trusted ones agree on.
- If some source requires, at least one survivor must have `require`, else `NO_REQUIRED`.
- At least `M` (at least 1) survivors, else `TOO_FEW_SOURCES`.

Any failure: nothing is followed from now (the clock runs on: SYNCED becomes HOLDOVER, 6.7), and the choice of followed source is cleared.

### 5.4 Eligibility and choice distance

Eligible for following and combining: the survivors, and if any survivor is preferred, only the preferred ones
(the others: `NONPREFERRED`). Among the eligible, `s_min` is the lowest stratum.

- stratum distance: `distance + (stratum - s_min) * 1 ms`;
- choice distance: stratum distance, plus 100 µs for an NTP source (not for a reference clock).

The stratum weight makes a source one stratum further away need to be more than a millisecond closer to win; the
extra 100 µs for NTP sources lets a reference clock win ties against servers.

### 5.5 Keeping the followed source (hysteresis; a design choice)

The core keeps, per source, a non-negative switch score `S` on the log distance ratio (it can be read as a
one-sided CUSUM, Page 1954; it is the same rule as a score that multiplies the distance ratios, floored at 1,
with a factor-10 threshold). With `cur` the source followed now (if it is eligible):

- whenever the selection was started by a new sample of source `j` or of `cur`, each eligible `j != cur` updates
  `S_j = max(0, S_j + ln(stratum_distance(cur) / choice_distance(j)))`; `S_cur` stays 0; non-eligible sources get
  `S = 0`;
- the source with the largest `S` takes over when its `S > ln(10)`; otherwise `cur` stays;
- if `cur` is not eligible (or there is none), the eligible source with the smallest choice distance is taken.

Whenever the followed source changes, all scores restart at 0. Why: a source must be closer repeatedly, not once,
to take over (one lucky sample doesn't move the clock to another server), and a much closer one still takes over
quickly.

### 5.6 Waiting for a fresh sample

Each source has a *fresh* flag: set when a new sample of it started a selection, cleared for all sources when the
clock is updated. If the source chosen is a different one than the source followed so far, and it is not fresh,
nothing is followed for now (`WAITS_UPDATE`): the choice is cleared, so the next selection chooses afresh; the switch scores keep their values from before this selection: the clock is only ever
set by the source it says it follows. If the followed source is not fresh, the selection completes but the clock is
not updated (`NO_NEW_SAMPLE`): other sources' samples alone never move the clock.

### 5.7 Leap-second vote

Among the survivors (only the trusted ones when trusted candidates decided), the leap indicator of each latest
reply (a reference clock votes "none") is counted. More than half voting insert: insert; else more than half
voting delete: delete; else none. The result is the client's leap announcement (6.6).

### 5.8 Combining (RFC 5905 11.2.3; the admission rule is a design choice)

The selected source `sel` and the eligible survivors are combined. Why this admission: a source much further away
than the selected one, or whose frequency clearly differs from it, would pull the combination away from the
source that bounds its error more than it adds; one that failed once has to show it agrees for a while before it
counts again, so a source near the limit doesn't flap in and out.

- admission: `j != sel` is admitted when `distance_j <= 3 * (distance_sel + m_sel)` (`m_sel` = 100 µs if `sel` is an
  NTP source, else 0) and `|f_j - f_sel| <= 3 * (skew_j + skew_sel + omega)` (ppm);
- a source that fails admission is excluded, and stays excluded until it has passed in 32 combinations in a row
  (in 1 while its reach `size` is still under 8, so start-up isn't held back); every source that is not eligible
  for the current selection is set to need the full 32; all exclusions are cleared when the followed source
  changes;
- offset: weighted mean of the admitted sources' tracking offsets with weights `1 / distance` (RFC 5905 11.2.3);
- offset sd: with each admitted source's `sd_a` carried to the selected source's newest-sample time,
  `sd'_j = sd_a_j + |raw_sel - raw_j| * sd_b_j`, the combined sd is
  `sqrt( sum(w_j (sd'_j^2 + (o_j - o)^2)) / sum(w_j) )` where `o` is the combined offset (the spread of a weighted
  mixture: within-source variance plus between-source variance);
- frequency: over admitted sources with a valid slope, the inverse-variance mean with weights `1 / max(sd_b, 1e-6
  ppm)^2`; its standard error `1 / sqrt(sum of weights)`; combined skew `1 / sqrt(sum 1 / max(skew, 1e-6)^2)`; no
  frequency when none has a valid slope;
- distance: the selected source's distance (it bounds the combined error).

The selected source is always admitted.

### 5.9 Report

Every selection rewrites the report (INTERFACE.md): a counter that increases per selection; the outcome (`NONE`
before the first, `NO_CANDIDATES`, `WAITS_STATS`, `NO_MAJORITY`, `NO_REQUIRED`, `TOO_FEW_SOURCES`,
`WAITS_UPDATE`, `SELECTED`); the clock action (`NONE`, `NO_NEW_SAMPLE`, `REFUSED_BUILD_TIME`, `REFUSED_STEP`,
`STEPPED`, `SLEWED`); the majority as counted (agreeing / of, trusted or not); the source whose sample started it;
the selected source; the combined offset; the update number; and per source: active, options, status (3.7),
state (`NOT_CANDIDATE`, `WAITS_STATS`, `FALSETICKER`, `UNTRUSTED`, `NONPREFERRED`, `DISTANT` for an eligible survivor
not admitted to the combination, `CANDIDATE`, `SELECTED`), offset, distance, jitter, and its switch score as
`exp(S)` (1 when not scored).

## 6. Clock discipline

### 6.1 Initialisation

The model starts anchored at the client's creation: UTC = the build time (or 0 if unknown), frequency = the saved
frequency (0 if none) held to `[-F_max, F_max]`, error bound unknown (very large), not valid. Held, not dropped: a
frequency saved under a larger `F_max` would otherwise keep every later estimate near it beyond `F_max` (6.3), so
none would be taken and the frequency could never come back. The discipline's frequency bound starts at the
saved bound (or 1e6 ppm if none: unknown).

### 6.2 Before the update

A completed selection with a fresh followed source gives a combined estimate (offset `theta`, offset sd, frequency,
its bounds, distance). Then, in order:

1. **Build time** (RFC 8633 5.2): if the build time is known and `UTC_model(now) + theta` is before it, the update
   is refused (`REFUSED_BUILD_TIME`, counted, the listener is told the refused time), SYNCED becomes HOLDOVER. The
   fresh flags stay. Why: whatever the servers say, this firmware didn't exist then (dead server RTC, rollover
   upstream, spoofing).
2. All fresh flags are cleared.
3. **Correction limit** (`X > 0` only): the first `X_start` updates are not checked (so a large initial offset can
   be corrected). After that an update with `|theta| > X` is refused (`REFUSED_STEP`, the clock is not changed,
   counted, listener told); after `X_ign` such refusals (`-1`: without end) the next one also restarts the
   discipline: the update count, `X_start` and `X_ign` counters start over as after a fresh start (stepping is
   allowed again within `S_lim`), the update is still refused, and the listener is told both. Any refusal turns
   SYNCED into HOLDOVER. Why restart rather than refuse forever: a device can't be restarted by a supervisor; a
   persistent large disagreement means the device's clock is the one that is wrong.

### 6.3 Frequency and its bound (own design: a scalar Kalman update)

Let `f`, `s` be the discipline's frequency (dimensionless) and its bound (ppm), `dt` the seconds since the last
taken update (0 before the first), and `f_m`, `s_m` the combined frequency and skew. When the combination has a
frequency:

- if `s_m > B_upd`: the measurement carries no frequency information: `f`, `s` unchanged, residual 0;
- prior: `s_p^2 = s^2 + (omega * dt / 1000 s)^2` (the oscillator may wander by up to `omega` over 1000 s);
- gain `g = s_p^2 / (s_p^2 + s_m^2)`;
- `f' = f + g * (f_m - f)`;
- `s'^2 = s_p^2 * s_m^2 / (s_p^2 + s_m^2) + g * (1 - g) * ((f_m - f) * 1e6)^2` (the posterior, plus the spread
  between the two estimates, so that a measurement that disagrees with the prior widens the bound and the next
  measurement counts more);
- if `|f'| > F_max`: keep `f`, `s` (counted as a frequency refusal; the phase is still corrected);
- else `f := f'`, `s := s'`, residual `= f_m - f'`.

Without a frequency from the combination, `f`, `s` stay and the residual is 0. The new frequency takes effect from
the update's anchor on.

### 6.4 Step or slew

- Stepping is allowed when the model has never been set, or `S_lim < 0`, or fewer than `S_lim` updates were
  taken. A step happens when allowed and (the model was never set, or `|theta| > S_thr`): the model steps by
  `theta` (generation + 1), any slew is dropped, the listener gets the step.
- Otherwise the offset is slewed: the slew's duration is `T = max(1 s, K_corr * (sd/2) * dt / |theta|, |theta| /
  R_slew)` (in consistent units: `sd` the combined offset sd, `dt` the time since the last taken update, 0 before
  the first), and the model spreads `theta` over `T` from now; an offset under 1 ns is applied at once. Why: an
  offset known to within its sd is corrected over a time proportional to that uncertainty and to how often updates
  come, so noise is averaged out over several updates instead of being followed; a large, certain offset is
  corrected as fast as the slew limit allows.

After either: the model's frequency is set (6.3), the model is valid, its error is set (6.5), the update count
goes up, the last-update time is now, the model is published, the client state becomes SYNCED, the leap arming is
refreshed (6.6). The listener hears of a step before the state change to SYNCED.

### 6.5 The error bound

At each taken update the model's error becomes `err0 = distance` of the combination (the selected source's root
distance), growing at `err_rate = (s + |residual| * 1e6 + omega) * 1e-6` per µs (frequency bound plus residual
frequency plus wander), plus whatever slew is still pending (the model adds that itself). RFC 5905 11.2 grows root
dispersion at a fixed `PHI`; growing at the measured bound is tighter and still covers the oscillator.

### 6.6 Leap seconds (RFC 5905 7.3, RFC 8633 3.7)

- The vote (5.7) sets the announcement. It is *armed* only when the model is valid, the client is not UNSYNCED, and
  today (UTC, by the model) is the last day of June or December, once per such day. Armed, the leap is due at the
  end of the day for an insertion (UTC 24:00), at 23:59:59 for a deletion.
- At its raw time (the glue ticks then), the model steps by -1 s (insert: 23:59:59 is played twice) or +1 s
  (delete: 23:59:59 skipped). This is not an update: it doesn't count towards `S_lim` and is never refused. Every
  stored sample in every source, look-back and filter is shifted by the same amount, so the leap never shows up as
  an offset; an outstanding request is abandoned. The announcement is cleared, and so is each server's latest leap
  indicator (its vote, 5.7): the warning it gave was for this leap second, not another, until its next reply says
  otherwise. The listener gets the leap.
- Becoming UNSYNCED clears the announcement and the arming.

### 6.7 States

- `UNSYNCED` at start; `SYNCING` once the first reply with a sample (new, stored or spike) or the first reference
  clock sample arrives before any update; `SYNCED` after each taken update.
- SYNCED becomes `HOLDOVER` when a selection fails, an update is refused, or at a tick no source is reachable: no
  active server, and no reference clock that is not noselect, has a non-empty reach register (1.4). Between samples
  nothing else ends SYNCED: not the time since the last update, and not a distance grown since a source's last
  sample; the tests of 3.7 are applied by the selections of 5 (the next sample's, or a reach register running
  empty). Why: carried forward at a young fit's skew (a few samples: `t(nu)` is large, 3.5), a source's distance
  passes `D_max` within seconds of the first update; tested at every tick, that ended a fresh sync until the next
  sample brought it back. A selection runs when there is something new to judge: a sample, or a source lost.
- HOLDOVER becomes UNSYNCED when the last update is more than `H` ago or the error bound exceeds `E_max`. `E_max`
  bounds holdover only: SYNCED reports the error bound whatever it is (early on, before the frequency is known, it
  grows fast), since a clock that follows a source is synchronised to it; a clock whose bound is already past
  `E_max` when it falls to HOLDOVER becomes UNSYNCED at that tick.
- Every change is told to the listener.

### 6.8 Status and statistics

The status (INTERFACE.md, `ClientStatus`) gives: state; the followed source (or reference clock); the last combined
offset and its sd; the model's error bound now; jitter, delay, poll of the followed source; frequency (ppm) and its
bound; stratum (followed source's latest stratum + 1, at most 16; 16 when none); its reference ID; the leap
announcement and whether it is armed; the update count; refused build-time updates; the number of survivors; the
model generation; the last update's raw time; RMS offset; residual frequency (ppm); the interval between the last
two updates. And the system's root delay and root dispersion, for a server relaying this clock (RFC 5905 11.2.3):

- root delay = the followed source's best sample's root delay;
- root dispersion = best sample's root dispersion + skew * (raw_newest - raw_best) + `sd_a` + `err_rate` * (now -
  raw_newest). No term for the last offset (a step would otherwise be advertised as error for a long time), no
  fixed minimum per hop.

RMS offset (own design): over taken updates that were slewed (steps are set-up, not tracking error): for the first
10 the plain mean of the squared offsets, then an exponentially weighted mean with gain 0.1; reported as its square
root.

## 7. Server names

The per-name lookup back-off (7.1) is this core's own design; the replacement and refresh rules (7.2, 7.3) are
design choices, for the reasons given there.

Names, addresses and replacements are managed per server slot (the glue's `servers:` list in order, then DHCP
servers). A slot is configured with a name that may be a hostname or an IP literal; DHCP slots have an address and
no name. Only hostnames are ever resolved or replaced.

### 7.1 Lookups

- The transport resolves one name at a time; the core module decides which and when. A lookup asks one preferred
  address family first (the glue's preference, IPv6 when the device has a global IPv6 address), then the other.
- A hostname slot needs a lookup when it has no address yet, or a replacement or refresh is pending.
- Pending lookups are served one after another in slot order. A lookup starts only while the network is connected;
  when the network comes up, waiting lookups start at once.
- A failed first lookup (the slot still has no address) is retried with a per-name back-off: 32 s, doubling per
  failure, at most 3600 s. The glue logs the first failure only, until the name resolves.
- A result's first address that no other slot uses (by its resolved address or by its configured literal), and
  that is not the slot's current address, becomes the slot's address. A replacement or refresh lookup starts at a
  uniformly random position in the result list and wraps around (so a pair of bad servers isn't retried forever);
  a refresh keeps the current address when the result still contains it. An address another slot uses is skipped
  (and logged at debug).
- A replacement or refresh is tried once: whatever the result, it is no longer pending afterwards.
- When an address replaces another, the glue gives the slot a new source port (RFC 9109 4) and the core restarts the
  slot's source: all statistics, reach history and selection state of the old server are dropped (configuration
  and index stay).
- IP-literal slots are added at start-up, unless another slot already has that literal (then the slot stays empty,
  logged as an error).

### 7.2 Replacement of bad sources

Why: a pool name stands for many servers; one that has stopped answering, or that the selection keeps rejecting,
is worth trading for another address of the same name. A hostname slot with an address is replaced (a replacement
lookup is queued) when either:

- *unreachable*: at one of its polls its known reach register is empty and its `size` is 8 (eight polls without an
  answer); such a replacement alternates the preferred family each time (lwIP returns one family per lookup, so a
  server reachable only over the other family must get a turn);
- *bad*: in 4 selections in a row that this source's own new sample started, it was a falseticker, too far (`BAD_
  DISTANCE` status) or too jittery (`JITTERY` status); any other result resets the count.

Rate limit: across all slots at most one replacement per randomised window: after a replacement is queued, the next
one may be queued no earlier than a uniformly random time in `[0, 3600 s]` later; a request inside the window is
dropped (it will be raised again by the next bad poll or selection). Why: a burst of bad results (a network
outage) must not start a lookup storm, and the random window spreads devices that failed together.

### 7.3 Refresh

Every 14 days (checked on every received reply), the hostname slot whose name was resolved longest ago is queued for
a refresh lookup (unless something is pending for it), so long-lived devices follow a pool's rotation.

## 8. Statistical functions (computed, never tabulated by hand)

### 8.1 The runs test (Wald & Wolfowitz 1940; NIST/SEMATECH e-Handbook 1.3.5.13; Siegel & Castellan,
*Nonparametric Statistics for the Behavioral Sciences*, 2nd ed., 1988, ch. 4)

For `n1` positives and `n2` non-positives (`N = n1 + n2`) in random order, the number of runs `R` has the exact
distribution:

- `P(R = 2k) = 2 * C(n1 - 1, k - 1) * C(n2 - 1, k - 1) / C(N, n1)`
- `P(R = 2k + 1) = (C(n1 - 1, k) * C(n2 - 1, k - 1) + C(n1 - 1, k - 1) * C(n2 - 1, k)) / C(N, n1)`

with `C(a, b) = 0` for `b < 0` or `b > a`. The observed `R` is *too few for chance* when
`P(R' <= R) < 0.05` (one-sided, lower tail). Compute the binomial coefficients in log space (`lgamma`) so that
`N` up to 128 doesn't overflow. When `n1 = 0` or `n2 = 0` the test never rejects (the fit makes both signs occur
among its own samples, so this only happens with degenerate data). Implementations may precompute, but only from
these formulas; a normal approximation (`mean = 2 n1 n2 / N + 1`, `var = 2 n1 n2 (2 n1 n2 - N) / (N^2 (N - 1))`,
continuity-corrected) is acceptable for `N > 60`.

### 8.2 Student's t quantile

`t(nu)` is the `p = 0.9995` quantile of Student's t with `nu` degrees of freedom (`nu >= 1`; window sizes give
`nu <= 62`, the 16-sample variant less). Exact CDF for integer `nu` (Abramowitz & Stegun, *Handbook of Mathematical
Functions*, 26.7.3-26.7.4), with `theta = atan(t / sqrt(nu))` and `A = P(|T| <= t) = 2p - 1`:

- `nu = 1`: `A = 2 theta / pi`;
- odd `nu >= 3`: `A = (2/pi) * (theta + sin(theta) cos(theta) * (1 + (2/3) cos^2 + (2*4)/(3*5) cos^4 + ... +
  (2*4*...*(nu-3))/(3*5*...*(nu-2)) cos^(nu-3)))`;
- even `nu`: `A = sin(theta) * (1 + (1/2) cos^2 + (1*3)/(2*4) cos^4 + ... + (1*3*...*(nu-3))/(2*4*...*(nu-2))
  cos^(nu-2))` (for `nu = 2`: `A = sin(theta)`).

Solve `A(t) = 0.999` for `t` by bisection (or Newton) to a relative accuracy of `1e-6`, once per `nu` (a table filled
at first use is fine). For `nu = 1` the result is `tan(pi * 0.4995)`, about 636.6; it falls towards the normal
quantile 3.2905 as `nu` grows. Hill's approximation (G. W. Hill, "Algorithm 396: Student's t-quantiles", CACM 13(10),
1970) is an acceptable substitute if it agrees with the exact value within 0.1 %.

## 9. Things the core does not do

- No authentication (RFC 5906 Autokey, symmetric keys, Network Time Security): requests carry no MAC and replies with extension
  fields are refused (2.1).
- No DHCPv6 NTP server option (RFC 5908); DHCPv4 option 42 (RFC 2132 8.3) servers are added by the glue as address
  slots.
- No symmetric, broadcast or server modes in the client (the responder is a separate component).
- No I/O, clock reads or allocation after setup (a reference clock's filter and estimator are allocated once, when
  it is added).

## 10. Defaults and ranges

| symbol | default | range / note |
| --- | --- | --- |
| `P_lo` / `P_hi` (core defaults if the glue sets none) | 4 / 6 | `P_lo >= 4` (forced), `P_hi >= P_lo` (forced); the platform's YAML defaults are 6 / 10, ranges 4..10 / 4..12 |
| burst | on; 4 good samples, at most 8 requests, 2 s apart | |
| poll randomisation | `[0, 2 %)` of each interval, lengthening only | |
| KoD RATE back-off | 4 extra intervals, once | |
| `N_t` | 8 | `>= 1` (forced) |
| `F` (NTP median filter) | 0 (off) | 0..16 |
| reference clock poll / filter | 4 / 64 | 0..10 / 1..64 |
| `W_cap` | 64 | 0 or less means 64; else clamped to 1..64 |
| `W_floor` | 6 | clamped to 1..`W_cap`; reference clocks 6 |
| samples to be selectable | 3 (or `W_cap` if that is 1 or 2) | |
| `D_max` | 3 s | |
| `J_max` | 1 s | |
| packet root-distance limit | 16 s | |
| `rho` | 1 µs | from the glue |
| `PHI` | 15 ppm | |
| `omega` | 1 ppm | |
| spike test | ratio 10, from 6 samples | |
| stratum weight / NTP margin / switch threshold | 1 ms / 100 µs / factor 10 | |
| combine distance ratio / frequency ratio / exclusion | 3 / 3 / 32 combinations (1 during start-up) | |
| `M` | 1 | `>= 1` |
| `S_thr` / `S_lim` | 1 s / 3 updates | `S_lim = -1`: always |
| `X` / `X_start` / `X_ign` | 0 (off) / 1 / 2 | `X_ign = -1`: ignore without end |
| `R_slew` | 1/12 (83333 ppm) | at most 0.1 |
| `F_max` | 500 ppm | |
| `B_upd` | 1000 ppm | |
| `K_corr` | 3 | |
| `H` / `E_max` | 1 h / 100 ms | |
| leap guard | 5 s either side | |
| sources / reference clocks / candidates | 4 (build-time define) / 4 / 12 | sources + reference clocks <= 12 |
| local reference IDs for loop detection | up to 12 | zeros skipped |
| name back-off | 32 s doubling to 3600 s | |
| replacement window | uniform `[0, 3600 s]` | |
| refresh | 14 days | |

## 11. Intended behaviour changes

Everything not listed here keeps the behaviour of the core it replaces.

1. Window trimming decides with the exact runs distribution given the counts of each sign (8.1) instead of a fixed
   critical value per residual count; a residual of exactly 0 counts as non-positive. Reason: the critical values
   come from the cited formula, not from a copied table; the conditional test is the textbook form.
2. The frequency bound's t quantile is computed for every degree of freedom (8.2); above 40 it no longer jumps to a
   fixed 3.5 but follows the curve to 3.29. Reason: computed, not tabulated; correct asymptote (slightly tighter
   bounds for long windows).
3. Fit weights follow the stated error model of 3.2. Reason: replaces a weighting scheme that had no derivation here.
4. The NTP median filter outputs the median with a MAD-based standard error, without any long-term variance
   smoothing; the reference-clock filter outputs a 20 % trimmed mean with the Tukey-McLaughlin standard error,
   without pre-selection by dispersion. No chi-square quantile is needed any more. Reason: own designs from the
   robust-statistics literature, simpler.
5. Poll adaptation (1.1): RFC 5905 13's scheme as a level, judged by the fit's jitter: a sample within 4 jitters
   raises it by `P / (4 N_t)` once the fit holds `N_t` samples and while the running mean of the signed misses is
   within 1.5 jitters; a miss, or a window trimmed below `N_t`, lowers it by twice that (at most one octave); a
   trimmed window that keeps `N_t` samples holds it. A missed reply raises it by 1/4 (also for the source the clock
   follows), a non-sample reply by 1/8, a spike by 1/32. Reason: the rule it replaces (growth with the fit's size
   against `N_t`, a fall on any miss beyond the sample's own distance) climbed too slowly and sent more requests
   than the reference (40 against 37 in 10000 s with 100 ms of jitter). Its first replacements climbed too fast
   under frequency wander and large jitter (judged by the sample's distance), then fell back too eagerly on clean
   Ethernet (every trim and every miss counted, 20 % of samples there: up to 205 against 176 requests per hour).
   Wander shows as a bias of the misses, not as their size; trims and single misses fire on clean paths too. A
   missed reply of the followed source counted half before; counted fully, a lossy path (a third lost) climbs as
   far as the reference's.
6. Frequency and bound update by the scalar Kalman rule of 6.3 (process noise `omega` per 1000 s, mixture-spread
   inflation). Reason: own, stated model in place of a hand-tuned weighting.
7. The combined offset sd measures the spread about the combined mean (not about the selected source's offset) and
   uses the absolute time difference (5.8). Reason: it is then the variance of a weighted mixture.
8. RMS offset is an exponentially weighted mean over slewed updates only, with a 10-update warm-up (6.8). Reason:
   own estimator; a step is set-up, not tracking error.
9. Reported root dispersion grows from the newest sample's time without a random 0-1 s back-dating. Reason: nothing
   here needs it; simpler and reproducible.
10. A slew longer than 10^4 s is no longer re-planned at a slower rate after 10^4 s; it runs as planned until the next
    update re-plans it anyway. Reason: simpler; with updates at least every 2^12 s it rarely mattered.
11. The start-up wait (5.2) is: some not-yet-selectable source answered one of its last two polls. Reason: own rule
    for the same purpose.
12. Name lookups that fail are retried with a back-off per name (32 s doubling to 3600 s) instead of in rounds over
    all names; the replacement window is up to 3600 s. Reason: own design; one name's failures don't delay
    another's retries.
13. A source whose reach register is empty is not selectable (3.7 test 4), so a followed source that stops answering
    for 8 polls is dropped; it no longer stays selectable while its newest sample is newer than the others' oldest
    (and the limit `U` is gone). Reason: a silent source's samples age while the others' windows can span hours, so
    the old rule could keep following a source that had stopped for that long; RFC 5905's reach is the plain test.
14. Filtered samples made before the discipline has a frequency estimate are provisional and leave the estimator
    once 3 later ones are in it (2.5 step 6, 4). Reason: they were detrended at a wrong frequency (0, at start-up)
    and their bias kept the first minutes' fits off (by up to ~20 µs for a PPS with late edges); removing them
    rather than detrending them again needs no copy of the raw samples behind each output.

## 12. References

RFCs (plain text in the RFC folder):

| RFC | title | used for |
| --- | --- | --- |
| 1305 | Network Time Protocol (Version 3) | accepting version 3 replies |
| 2132 | DHCP Options and BOOTP Vendor Extensions | 8.3, NTP servers option (glue) |
| 4330 | Simple Network Time Protocol (SNTP) Version 4 | 5, client sanity checks on replies |
| 5905 | Network Time Protocol Version 4: Protocol and Algorithms Specification | packet format, on-wire computation, KoD, reach, selection, combine, poll process, leap |
| 5906 | Network Time Protocol Version 4: Autokey Specification | not implemented (9) |
| 5908 | Network Time Protocol (NTP) Server Option for DHCPv6 | not implemented (9) |
| 6056 | Recommendations for Transport-Protocol Port Randomization | source ports (glue) |
| 7822 | Network Time Protocol Version 4 (NTPv4) Extension Fields | refusing replies with fields |
| 8633 | Network Time Protocol Best Current Practices | build-time floor (5.2), pool use (3.6), leap seconds (3.7), KoD (5.4) |
| 9109 | Network Time Protocol Version 4: Port Randomization | new port per server address (4) |

Literature:

- A. Wald, J. Wolfowitz, "On a test whether two samples are from the same population", Ann. Math. Statist. 11, 1940.
- NIST/SEMATECH e-Handbook of Statistical Methods, 1.3.5.13 "Runs Test for Detecting Non-randomness".
- S. Siegel, N. J. Castellan, *Nonparametric Statistics for the Behavioral Sciences*, 2nd ed., 1988.
- M. Abramowitz, I. A. Stegun, *Handbook of Mathematical Functions*, 1964, 26.7.
- G. W. Hill, "Algorithm 396: Student's t-quantiles", Communications of the ACM 13(10), 1970.
- N. R. Draper, H. Smith, *Applied Regression Analysis*, 3rd ed., 1998 (weighted least squares).
- D. C. Montgomery, E. A. Peck, G. G. Vining, *Introduction to Linear Regression Analysis*, 5th ed., 2012.
- E. S. Page, "Continuous inspection schemes", Biometrika 41, 1954 (CUSUM).
- F. R. Hampel, "The influence curve and its role in robust estimation", JASA 69, 1974; P. J. Rousseeuw, C. Croux,
  "Alternatives to the median absolute deviation", JASA 88, 1993.
- J. W. Tukey, D. H. McLaughlin, "Less vulnerable confidence and significance procedures for location based on a
  single sample", Sankhya A 25, 1963; R. R. Wilcox, *Introduction to Robust Estimation and Hypothesis Testing*.
- R. E. Kalman, "A new approach to linear filtering and prediction problems", J. Basic Eng. 82, 1960 (6.3).
