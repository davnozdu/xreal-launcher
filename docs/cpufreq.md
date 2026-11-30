# CPU frequency on the glasses: what DP, AI HDR and 3D actually need

Measured on XREAL One Pro (AR9481, kernel 4.9.38) with a 1080p60 picture coming
over DP from a Mac. Question: how far can the CPU clock be lowered without the
picture starting to judder.

## How it was measured

- The clock is pinned with the `userspace` governor (`scaling_setspeed`) or a
  fixed `performance` ceiling, one frequency at a time.
- **Load** = pilot's own CPU time: `/proc/<pid>/stat` fields 14+15 read once a
  second. One tick is 10 ms, so ticks/s is exactly "percent of one core".
  Total CPU from `/proc/stat` is not the signal — the load average on this
  kernel counts CUSE/D-state waits and reads 5+ on an idle box.
- **Audio** = `/proc/asound/card0/pcm0c/sub0/status`, the `hw_ptr` delta. A
  healthy UAC capture advances exactly 48000 samples per second; a stalled
  userspace shows up as a reset/jump before anything is visible on the panel.
- **Video** = `/sys/devices/platform/soc/a0a0000.dp/dprx_video_attrs/fps`.
- The subjective verdict is the wearer's, at 25 s per step — a clean metric line
  does not prove a smooth picture on this device.

## Plain 2D DP

| MHz | pilot | audio | verdict |
|---|---|---|---|
| 1272 | 29 % | 48000/s exact | baseline (vendor setting) |
| 1008 | 33 % | exact | fine |
| 888 | 36 % | exact | fine |
| 696 | 42 % | no resets | fine |
| 600 | 47 % | no resets | fine |
| 504 | 54 % | no resets | **fine, ~2x headroom — the chosen floor** |
| 408 | 65 % | no resets | fine, at the edge |
| 300 | 82 % | no resets | too close to the ceiling |
| 200 | >100 % | buffer reset | judder (confirmed by the wearer) |
| 100 | — | — | watchdog power cycle, glasses reboot |

At 504 the 30 s audio check showed 29 deltas of 48288..48720 samples (1 Hz
sampling jitter), zero resets, fps 60 throughout.

Note the non-linearity: pilot's CPU *time* grows as the clock drops
(29 % → 54 % → 82 %), so the margin shrinks faster than `1/f`. That is why 300
"passes" a 10 s sample and still is not a place to stay.

## AI HDR and 2D→3D

Both are CPU-bound, and pilot manages the clock itself:

- AI HDR (`hdr_type` 1 in `/usrdata/pilot_data/pilot_user_config_normal.json`)
  puts pilot at **288 % of a core** on the same 1080p60 input — nearly three of
  the four cores.
- On the mode switch pilot asks for `over` = **1584 MHz**, then settles on its
  `normal` = **1272 MHz** and keeps it. That write goes through
  `/lib/libpower.so` (`NRPowerSetGlassesCpuFrequencyMode`), whose mode map is
  `/etc/cpu_frequency.conf`:

  ```
  low    = 504000
  middle = 1272000   # normal, used by pilot
  high   = 1416000
  over   = 1584000   # performance, used by pilot
  ```

- Because pilot writes `scaling_max_freq` directly, a lower ceiling is not a
  trap: switch AI HDR on and the ceiling goes 504 → 1584 → 1272 by itself, and
  the picture is fine.
- 1584 vs 1272 measured the same 284 ticks/s of pilot CPU, i.e. the same work —
  the extra clock only buys headroom.

## What the daemon does

`device/opt/cpufreqd.sh` (service `S55-cpufreq`, started from `/usrdata/run.sh`):

```
no DP video                 ondemand 408..1272, up_threshold 90
DP video, pilot calm        performance @ 504
DP video, pilot loaded      performance @ 1584
```

The switch is pilot's own CPU time: ≥ 85 ticks/s lifts the ceiling, ≤ 45 for six
consecutive seconds lowers it. A calm 2D picture sits at 28–54 depending on the
clock, AI HDR goes past 280, so the thresholds are far apart and nothing else on
the device can trip them.

Knobs live in `/usrdata/opt/cpufreq.conf` (shell syntax, read at start):

```
dp_max=504000      # ceiling for plain DP video
dp_high=1584000    # ceiling when pilot is loaded
load_high=85       # ticks/s that lift it
load_low=45        # ticks/s that lower it
drop_secs=6        # how long it must stay low
idle_min=408000    # floor of the idle ondemand range
```

Verified end to end after deploy: 504 on plain DP → AI HDR on → 1584 then 1272
(pilot's own) → AI HDR off → back to 504 after six seconds.

## Reverting

- `touch /usrdata/opt/cpufreq.off` — the daemon exits and restores
  `performance @ 1272` (the vendor state).
- Or delete the `dp_max` line from `/usrdata/opt/cpufreq.conf` and restart the
  service to go back to 1272 for DP while keeping the idle logic.

## Traps

- Starting the daemon as `sh /usrdata/opt/init.d/S55-cpufreq` blocks the ssh
  call forever: the init script `exec`s an infinite loop. Use
  `setsid /usrdata/opt/cpufreqd.sh </dev/null &`.
- A static `scaling_max_freq` of 1272 does not mean pilot "did not ask for
  more" — pilot's own `normal` mode is 1272, which masked its 1584 request in
  the first round of measurements.
- Do not read the load average as CPU load here; 5+ is normal on this box.
