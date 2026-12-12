# Power and heat mode: design

Date: 2026-12-12. Status: approved by the user with the resource gate (section 0) added.

## Why

Today autoswap only manages RAM. The user wants the machine able to run near
100% load while the app they are using never lags and the machine never
overheats, using less energy overall.

What is physically possible: autoswap cannot add computing power, and chips
already protect themselves: at their heat limit the hardware slows down the
whole chip. That whole-chip slowdown is the lag people feel. What autoswap can
do is decide who slows down first: background work gives way, so the app in
use keeps the fast cores and the hardware rarely needs to throttle everything.

## Goals

1. The app in use (the "foreground group", below) always runs at full speed.
2. Background apps that keep using CPU run in low-power mode ("eco").
3. When the machine gets hot, background work is slowed harder, before the
   hardware has to slow everything.
4. Optional: apps idle in the background for a long time are frozen.
5. Watts and heat can be measured, so any savings are shown with numbers.

## Non-goals

- Fan control, overclocking, undervolting: they need vendor drivers or kernel
  extensions and can damage hardware.
- Claiming savings in the README before they are measured.

## Anti-goals (failure even if it "works")

- Slowing or freezing the app the user is using, even once.
- Leaving any app slowed or frozen after autoswap stops or crashes.
- Breaking calls, music, screen recording or downloads in the default setup.

## Approaches

Three were proposed; the user chose all three, then added heat management.

| | What | Trade-off |
|---|---|---|
| A. Eco | Background apps using CPU go to low-power mode; full speed back on switch | Background jobs (builds, exports) run slower unless protected |
| B. Freeze | Long-idle background apps are paused | Biggest saving; a frozen app gets no messages, music or downloads |
| C. Boost | The app in use gets higher priority | Small speed gain, no power saving |

Plus heat guard (added from the user's message): eco gets stronger as the
machine heats up.

**My call:** freeze is opt-in (`--freeze`), because a frozen chat app misses
messages and a frozen player stops music. Eco, boost and heat guard are on by
default.

## Design

### 0. Resource gate (user's requirement: act only when resources need it)

autoswap reviews the machine's resources on every scan and changes nothing
unless they call for it. When the machine is calm, every app runs at full
speed, untouched.

- Reviewed each scan: total CPU use, heat level (section 4), power source,
  RAM (the existing high/low marks).
  - Total CPU: Linux `/proc/stat`; macOS `host_statistics(HOST_CPU_LOAD_INFO)`;
    Windows `GetSystemTimes`.
  - Power source: Linux `/sys/class/power_supply/*` (`Mains` `online`, or a
    battery `Discharging`); macOS `IOPSGetProvidingPowerSourceType`; Windows
    `GetSystemPowerStatus` (`ACLineStatus`).
- The gate opens (eco, boost, freeze allowed) when any of:
  - total CPU at or above `cpu_high_percent` (default 70) for 2 scans in a
    row;
  - heat level Warm or Hot;
  - running on battery.
- The gate closes after 30 s with total CPU below `cpu_low_percent`
  (default 50), heat Normal and on the charger. Then every eco, boost and
  freeze change is undone.
- Trimming keeps its own RAM gate, unchanged.
- `status` and `run` print the gate state and the reason ("CPU 82% busy",
  "on battery", "warm"), so the user can see why autoswap acted.
- `--always` keeps the gate open for testing and measuring.

### 1. Foreground group

Everything depends on knowing which app is in use.

- Foreground pid:
  - Windows: `GetForegroundWindow` (exists). If the owner is
    `ApplicationFrameHost` (UWP apps), use the owner of its child window with
    a different pid. If the window class is `Ghost` (Windows replaced a
    frozen app's window), thaw every frozen app.
  - macOS: first on-screen layer-0 window from `CGWindowListCopyWindowInfo`
    (tested on this Mac: it found the editor in use).
  - Linux, in this order: Hyprland IPC socket (`activewindow`, pid), sway IPC
    socket (`get_tree`, focused node pid), X11 (`_NET_ACTIVE_WINDOW` and
    `_NET_WM_PID`, libX11 loaded with `dlopen` so there is no hard
    dependency). GNOME Wayland and KDE Wayland: not supported (no public
    way); foreground is unknown there.
- Group = foreground pid + all its descendants + every process with the same
  name (browsers and Electron apps run many helper processes).
- Polled every 0.25 s (cheap); the full process scan stays at `interval_s`.
  When the foreground changes, the new group is restored to full speed
  (un-eco, thaw, boost) in that same 0.25 s tick.
- Foreground unknown: no new eco, boost or freeze, and everything already
  applied is restored. `check` says why.

### 2. Eco (on by default)

- Scope (decided after review): only processes owned by the logged-in user
  (same uid; on Windows the same user SID). Databases, containers, VMs and
  services run by other accounts are never touched. The `coding` profile
  also keeps docker, qemu, vmmem, postgres, mysqld, redis-server and mongod
  at full speed.
- Eligible: not autoswap, not a system process, not protected, not in the
  built-in "keep full speed" list (calls, music, recording: zoom, teams,
  discord, skype, slack, obs, spotify, music, vlc, mpv, iina, foobar2000 and
  similar), not in the foreground group; on macOS not `com.apple.*`. A
  process we are not allowed to change (EPERM) is remembered and skipped.
- Trigger: used at least `active_cpu_percent` of a core in the last scan.
  Once in eco it stays in eco until it joins the foreground group or exits
  (no flapping).
- Per OS:
  - Windows: `SetProcessInformation(ProcessPowerThrottling,
    EXECUTION_SPEED)` (EcoQoS, the same as Task Manager's Efficiency mode)
    and priority class `BELOW_NORMAL` if it was `NORMAL`. Restore both.
  - macOS: `setpriority(PRIO_DARWIN_PROCESS, pid, PRIO_DARWIN_BG)`; restore
    with 0. Tested here: priority 31 -> 4 -> 31, no root needed.
  - Linux (decided after review): nice alone barely works on desktops,
    because autogroup and per-app systemd scopes make nice rank threads only
    inside their own group. So:
    - When the app sits alone in its own user-owned systemd scope
      (`app-*.scope` with the cpu controller delegated): write
      `cpu.weight` 10. The user owns these files, so no extra permission.
    - Otherwise (for example an app started from a terminal, sharing the
      shell's scope): every thread in `/proc/pid/task` gets nice 19 and
      ioprio best-effort 7. Undoing nice needs CAP_SYS_NICE.
    - On hybrid CPUs (`/sys/devices/cpu_atom/cpus`, or ARM `cpu_capacity`
      lower than the max) also pin threads to the efficiency cores.
    - Remember previous values; re-apply each scan to catch new threads.
    - Honest limit for the README: on x86 Linux without efficiency cores,
      eco changes priority, not clock speed; the energy saving on Linux
      comes from the Hot cap (section 4) and from freeze.

### 2b. Busy detection (user's choice: detect and skip)

Browsers are the biggest background CPU users, but a background browser may
be on a call, playing music or downloading. The user chose to detect these
and keep such apps at full speed, browsers included. A busy app is treated
like a protected one for eco, heat and freeze, and is restored at once if it
was already slowed. Busy means any of:

- Making sound or using the microphone:
  - Windows: WASAPI `IAudioSessionManager2` sessions on all active render
    and capture endpoints; a session in `AudioSessionStateActive` marks its
    `GetProcessId()`.
  - Linux: `pactl -f json list sink-inputs` and `source-outputs` (works on
    PipeWire and PulseAudio), `application.process.id` of entries that are
    not corked; plus processes holding `/dev/snd/pcm*` open.
  - macOS 14+: CoreAudio process objects
    (`kAudioHardwarePropertyProcessObjectList`,
    `kAudioProcessPropertyIsRunningOutput` / `IsRunningInput`).
- Using the camera:
  - Windows: `CapabilityAccessManager` consent store in the registry
    (`webcam`, entries with `LastUsedTimeStop` = 0), matched by exe path.
  - Linux: processes holding `/dev/video*` open.
  - macOS: no public per-app camera API; calls are caught by the microphone
    check.
- Downloading or writing a lot: more than 1 MB/s of I/O averaged over the
  scan. Windows `GetProcessIoCounters`; Linux `/proc/pid/io` (`rchar` +
  `wchar`, which include network); macOS `proc_pid_rusage`
  (`ri_diskio_bytesread` + `ri_diskio_byteswritten`; a download shows as
  disk writes).
- An app stays busy for 30 s after the last busy sign, so short pauses
  between songs or chunks do not flip it.

macOS note (tested on this Mac): lowering only the CPU priority cannot be
undone without root (restore returned "Permission denied"), so eco on macOS
stays `PRIO_DARWIN_BG`. Its network slowdown only affects connections opened
after eco starts, and downloading apps are skipped by the I/O check.

### 3. Boost (on by default)

- Windows: foreground group `NORMAL` -> `ABOVE_NORMAL`; restored when it
  leaves the group. Never `HIGH` or `REALTIME`.
- Linux: nice -5 on each thread (needs CAP_SYS_NICE); restored.
- macOS: not offered; macOS already raises the front app. `check` says so.

### 4. Heat guard (on with eco)

Heat level: Normal, Warm, Hot, with 30 s of hysteresis before stepping down.

- macOS: thermal pressure via `notify` and
  `kOSThermalNotificationPressureLevelName`: 0 Normal, 1 Warm, 2+ Hot.
  Tested here: this Mac reads 1 right now.
- Linux: hottest CPU zone in `/sys/class/thermal` (x86_pkg_temp,
  cpu-thermal) or hwmon (coretemp, k10temp). Warm at critical-20 C, Hot at
  critical-10 C; 80 C and 90 C when no critical trip point exists.
- Windows: no public temperature API. Use `CallNtPowerInformation
  (ProcessorInformation)`: CPU clock below 80% of max for 3 samples while
  total CPU is over 50% = Hot ("CPU is slowing itself down"). Not testable
  here.

Actions (never on the foreground group):
- Warm: the eco trigger drops to 0.5% CPU, so nearly all background work is
  in eco.
- Hot: background apps in eco also get idle-only priority: Windows
  `IDLE_PRIORITY_CLASS`; Linux `cpu.max` 25% of one core on the app's own
  scope, or else `SCHED_IDLE` on threads that are `SCHED_OTHER`/
  `SCHED_BATCH` (never real-time threads); macOS nothing more (DARWIN_BG is
  already the strongest). Restored at Normal.

### 5. Freeze (opt-in, `--freeze`)

- Linux: `cgroup.freeze` on the app's own scope. Apps without their own
  scope are not frozen (SIGSTOP on a terminal job breaks the shell's job
  control). Windows: `NtSuspendProcess` /
  `NtResumeProcess` from ntdll via `GetProcAddress` (what Resource Monitor's
  "Suspend process" uses). macOS: not offered: App Nap already pauses hidden
  apps, and a stopped app's window may not come to the front on click.
- Eligible: as eco, and also not an ancestor of the foreground group or of
  autoswap (a frozen Steam would hang the game; a frozen terminal would
  block autoswap's own output).
- Freeze after `freeze_after_s` (default 600) of continuous idle (below
  `active_cpu_percent`) in the background.
- Thaw: when it or a same-name process becomes foreground (0.25 s tick), on
  a Windows ghost window, when foreground becomes unknown, on autoswap exit,
  and with `autoswap reset`.

### 6. Crash safety

- Every change (eco, boost, heat, freeze) is written to a state file: pid,
  process start time, what changed, previous values. Path: Linux
  `$XDG_RUNTIME_DIR/autoswap.state` (`/run/autoswap.state` as root); macOS
  `$TMPDIR/autoswap.state`; Windows `%LOCALAPPDATA%\autoswap\state.txt`.
- On start and on `autoswap reset`: restore every entry whose pid and start
  time still match.
- On SIGINT, SIGTERM, SIGHUP and Windows console close: restore
  everything.
- Guard process (decided after review, so a crash never leaves apps slowed
  or frozen): `autoswap run` starts a small second copy of itself in its
  own session that only waits for the main process to exit (Linux
  `pidfd_open` + `poll`, macOS `kqueue` `NOTE_EXIT`, Windows
  `WaitForSingleObject` on the process handle) and then restores everything
  from the state file. If both are killed at once (`killall -9`), the next
  start or `autoswap reset` restores; the README says so.
- Autostart restarts autoswap if it stops: systemd user unit with
  `Restart=on-failure`, launchd `KeepAlive`, Windows task "restart on
  failure".
- `ProcessInfo` gains `ppid` and `start_time`.

### 7. Measuring: `autoswap power [seconds]`

Samples once a second (default 30 s) and prints average and peak:
- Whole-machine watts: macOS `AppleSmartBattery` `PowerTelemetryData`
  `SystemPowerIn` (works on charger; reads 64.6 W here) or battery draw;
  Linux `/sys/class/power_supply/BAT*/power_now` (or current x voltage) on
  battery; Windows `CallNtPowerInformation(SystemBatteryState).Rate` on
  battery.
- CPU package watts: Linux RAPL `energy_uj` (root only).
- Heat level, and temperature where known.

`status` shows one power and heat line. The README explains an A/B test
(same workload with `--no-eco` and with eco) and shows only measured numbers.

### 8. Command line

- New flags: `--no-eco`, `--no-boost`, `--freeze`, `--freeze-after SEC`.
- `--protect NAME` means "never slowed, frozen or trimmed". The app in use
  is still boosted even if protected (so editors in `coding` and ollama in
  `llm` get the boost).
- New commands: `power [seconds]`, `reset`.
- Profiles keep their protect lists; eco, boost and heat are on in all four.
- `check` gains items: Foreground app, Eco, Boost, Heat sensor, Power meter,
  Freeze.
- Readiness (decided after review): each feature is judged on its own.
  Exit 0: everything ready. Exit 1: some features need setup (for example
  no swap turns trimming off); `check` prints the fixes and the launchers
  still start the features that work. Exit 3: nothing can act (monitor
  only). macOS is no longer "monitor only" when eco and heat work; trimming
  is listed as unavailable there. Foreground unknown is a WARN that turns
  eco, boost and freeze off.

### 9. Linux permissions

- `run.sh` prefers `sudo setcap cap_sys_nice,cap_sys_ptrace+ep
  build/autoswap` (once per build, same capabilities the README already
  uses for trimming) and runs autoswap as the user, which keeps the display variables
  foreground detection needs.
- Run as root through sudo: borrow `DISPLAY`, `XAUTHORITY`, `SWAYSOCK`,
  `HYPRLAND_INSTANCE_SIGNATURE` and `XDG_RUNTIME_DIR` from a process owned
  by `SUDO_UID`.
- README: the root systemd service is replaced by desktop autostart; a root
  service stays possible for swap only.

### 10. Testing

- Pure logic with `FakePlatform`: foreground group, eligibility, eco on/off
  without flapping, boost, heat levels and hysteresis, freeze timing, thaw
  on foreground, unknown foreground restores all, state-file round trip,
  `reset`.
- macOS, real: eco on test processes, foreground detection, power and heat
  readings, and a measured A/B run (background CPU load, watts with eco off
  vs on).
- Linux in a temporary VM: eco, boost and freeze on test processes; X11
  foreground via Xvfb and a window manager; sway headless.
- Windows: cross-compiled only; stated plainly in the README and the report.

## Left to the builder

Exact file layout, class names, and tuning of thresholds within the ranges
above.
