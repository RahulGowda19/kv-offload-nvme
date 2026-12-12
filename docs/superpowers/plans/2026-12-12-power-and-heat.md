# Power and Heat Mode Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** autoswap reviews CPU, heat, power source and RAM. When they call for it, it slows background apps (eco), boosts the app in use, slows background harder when hot, and optionally freezes long-idle apps. Every change is undone when the machine calms down, when the user switches to that app, and when autoswap stops or crashes. `autoswap power` measures watts and heat.

**Architecture:** Pure, unit-tested logic (resource gate, heat smoothing, foreground group, busy tracking, verdicts, state file, `PowerManager`) sits on top of new `Platform` virtuals with "not supported" defaults. Each OS backend implements them. `main.cpp` runs a 0.25 s foreground tick and an `interval_s` scan. A detached guard process restores everything from the state file if the main process dies.

**Tech Stack:** C++17, clang, CMake + Ninja, the existing `tests/check.h` harness. OS libraries only: CoreFoundation, CoreGraphics, IOKit and CoreAudio on macOS; powrprof and ole32 on Windows; libX11 through `dlopen` at runtime on Linux.

**Spec:** `docs/superpowers/specs/2026-12-12-power-and-heat-design.md` (read it first; section numbers below refer to it).

## Global Constraints

- No commits: the user commits. Each task ends with a green full suite, not a commit.
- Zero warnings under `-Wall -Wextra -Wpedantic` on macOS, Linux x86_64 and aarch64 (zig cross-compile), and Windows x86_64 MinGW (zig cross-compile).
- No new third-party dependencies. libX11 is optional at runtime (`dlopen("libX11.so.6")`).
- Never touched by eco, heat or freeze:
  - autoswap itself and any process named `autoswap` (the guard);
  - the foreground group;
  - system processes;
  - other users' processes;
  - protected and keep-full-speed apps;
  - busy apps.
- Boost applies to the foreground group even when an app in it is protected (spec section 8).
- Defaults:

  | Setting | Value |
  |---|---|
  | eco | on |
  | boost | on |
  | freeze | off |
  | freeze_after | 600 s |
  | gate opens at CPU | 70% for 2 scans in a row |
  | gate closes | 30 s calm, CPU < 50% |
  | heat step-down | 30 s |
  | busy linger | 30 s |
  | busy I/O | 1 MB/s (1,000,000 bytes/s) |
  | foreground poll | 0.25 s |
  | eco trigger | `active_cpu_percent` of a core; 0.5% when Warm or Hot |

- Linux values:

  | Setting | Value |
  |---|---|
  | eco `cpu.weight` | 10 |
  | boost `cpu.weight` | 300 |
  | Hot `cpu.max` | `25000 100000` |
  | eco fallback | nice 19 + ioprio best-effort 7 |
  | boost fallback | nice -5 |
  | Warm / Hot | critical-20 C / critical-10 C (80 / 90 C without a trip point) |

- Windows clock heuristic: Hot when the clock is below 80% of max for 3 samples while CPU is over 50%.
- macOS: eco = `PRIO_DARWIN_BG`; no boost, no freeze.
- The README shows only measured numbers. Windows is compile-only and the README says so.

## Review Focus

1. **Pid reuse.** A slowed app exits and its pid goes to a new app. The new app must never be "restored", resumed or reprioritised. Owned by Task 6 (`state_restore_skips_reused_pid`) and Task 7 (`power_drops_changes_of_exited_or_reused_pids`).
2. **Switching to a slowed or frozen app.** It must be back at full speed within one 0.25 s tick, not the next scan. Owned by Task 7 (`power_foreground_tick_restores_app_within_tick`).
3. **Helper processes of the app in use** (browser renderers, Electron helpers: children or same-name) must never be slowed. Owned by Task 3 and Task 7 (`power_never_slows_foreground_helpers`).
4. **Freezing a parent of the app in use** (Steam behind a game) or of autoswap (the terminal) hangs the user. They must never be frozen. Owned by Task 7 (`power_freeze_skips_ancestors_of_foreground_and_self`).
5. **The OS refuses a change** (EPERM, other user, protected process). One message, no retry every scan. Owned by Task 7 (`power_refused_process_is_not_retried`).

## Test commands

- Build and run everything: `cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++ && cmake --build build && ./build/autoswap_tests`
- One test: `./build/autoswap_tests <name>` (added in Task 1). Exit code 0 means pass.
- Cross-compile check (Task 14): `$S/cross.sh` in the scratchpad: zig targets x86_64-linux-gnu, aarch64-linux-gnu, x86_64-windows-gnu.

---

### Task 1: Shared types, Platform virtuals, test filter, shared fake

**Files:**
- Modify: `include/autoswap/types.h`, `include/autoswap/platform.h`, `include/autoswap/policy.h`, `src/policy.cpp`, `include/autoswap/engine.h`, `src/engine.cpp`, `tests/test_main.cpp`, `tests/test_engine.cpp`
- Create: `tests/fake_platform.h`
- Test: `tests/test_policy.cpp`, `tests/test_engine.cpp`

**Interfaces:**
- Produces (types.h):
  - Fields added to `ProcessInfo`:
    - `int ppid = 0;`
    - `std::uint64_t start_time = 0;` (OS start stamp; same pid + same start_time = same process; 0 = unknown)
    - `bool own = true;`
    - `std::uint64_t io_bytes = 0;` (cumulative read+write bytes)
  - `struct CpuTimes { std::uint64_t busy = 0, total = 0; };`
  - `enum class HeatLevel { Unknown, Normal, Warm, Hot };`
  - `enum class PowerSource { Unknown, Charger, Battery };`
  - `struct PowerReading { double system_watts = -1, cpu_watts = -1, temp_c = -1; HeatLevel heat = HeatLevel::Unknown; PowerSource source = PowerSource::Unknown; };` (-1 = not available)
  - `struct FeatureSupport { bool available = false; std::string note; };`
  - `enum class ChangeKind { Eco, EcoHot, Boost, Freeze };`
  - `struct Change { int pid = 0; std::uint64_t start_time = 0; std::string name; ChangeKind kind = ChangeKind::Eco; std::string undo; };` (`undo`: platform-private text with no tabs or newlines)
- Produces (platform.h):
  - `enum class Feature { Foreground, Eco, Boost, Freeze, Heat, PowerMeter, Busy };`
  - Constants: `kForegroundUnknown = -1`, `kForegroundGhost = -2`.
  - New non-pure virtuals with "unsupported" defaults:
    - `FeatureSupport support(Feature)` returns `{false, "not supported here"}`
    - `CpuTimes cpu_times()`
    - `PowerSource power_source()`
    - `HeatLevel heat_level()`
    - `PowerReading power_reading()`
    - `std::vector<int> busy_pids(const std::vector<int>& candidates)`
    - `bool apply(const ProcessInfo& p, ChangeKind kind, Change& out, std::string& error)`: the caller fills `out` except `undo`.
    - `bool restore(const Change& c, std::string& error)`: true when undone or the process is gone.
    - `std::uint64_t start_time_of(int pid)` (0 = gone)
    - `bool wait_for_exit(int pid)`
    - `std::string self_exe_path()`
    - `bool spawn_detached(const std::vector<std::string>& argv)`
- Produces (policy.h): `double ActivityTracker::cpu_percent(int pid) const;`. It returns the CPU % of one core measured between the last two `observe` calls, 0 when unknown.
- Produces (engine.h): `const ActivityTracker& Engine::activity() const;` and `const std::vector<ProcessInfo>& Engine::last_processes() const;` (procs from the last `run_cycle`).
- Produces (`tests/fake_platform.h`): `FakePlatform`, moved out of test_engine.cpp and extended with public fields:
  - `std::map<Feature, FeatureSupport> features`
  - `CpuTimes cpu`, `PowerSource source`, `HeatLevel heat`
  - `std::vector<int> busy`
  - `std::set<int> refuse` (apply fails with "refused")
  - `std::vector<Change> applied`, `std::vector<Change> restored`

  Its `start_time_of` looks the pid up in `procs`. `apply` sets `out.undo = "fake"`. `restore` always succeeds. Helpers `proc(...)`, `ram_used_percent(...)` and `engine_config()` move too.

- [ ] **Step 1: Write the failing tests** (in `tests/test_policy.cpp`)

```cpp
TEST(activity_reports_cpu_percent_between_scans) {
  ActivityTracker t(2.0);
  ProcessInfo p; p.pid = 5; p.name = "x"; p.cpu_time_ms = 1000;
  t.observe({p}, 0);
  p.cpu_time_ms = 1500;  // 500 ms over 2 s = 25%
  t.observe({p}, 2);
  CHECK(t.cpu_percent(5) > 24.9 && t.cpu_percent(5) < 25.1);
  CHECK_EQ(t.cpu_percent(99), 0.0);
}
```

- [ ] **Step 2: Run to see it fail.** Build fails: `cpu_percent` is not a member.
- [ ] **Step 3: Implement.** The `ActivityTracker::Entry` gains `double cpu_percent`. Add the types, the virtuals and the Engine accessors. In `test_main.cpp`, an optional argv[1] runs only cases whose name contains it. Move FakePlatform to `tests/fake_platform.h`.
- [ ] **Step 4: Run the full suite.** All 62 old tests plus the new one pass.

### Task 2: Resource gate and heat logic (pure)

**Files:**
- Create: `include/autoswap/gate.h`, `src/gate.cpp`, `tests/test_gate.cpp`
- Modify: `CMakeLists.txt` (add the sources)

**Interfaces:**
- Produces:
  - `double cpu_percent_between(const CpuTimes& before, const CpuTimes& after);` (0..100; 0 when total does not grow)
  - `const char* heat_label(HeatLevel);` gives "unknown", "normal", "warm" or "hot".
  - `HeatLevel heat_from_temperature(double temp_c, double critical_c);` (critical <= 0 means 100; temp < 0 means Unknown)
  - `HeatLevel heat_from_pressure(int level);` (macOS: <0 Unknown, 0 Normal, 1 Warm, >=2 Hot)
  - `class ClockThrottleDetector { HeatLevel update(double current_mhz, double max_mhz, double cpu_percent); };`
  - `class HeatSmoother { explicit HeatSmoother(double step_down_s = 30); HeatLevel update(HeatLevel raw, double now_s); };` A rise applies at once. A drop applies only after raw has stayed lower for `step_down_s`.
  - `struct GateInput { double cpu_percent = 0; HeatLevel heat = HeatLevel::Unknown; PowerSource source = PowerSource::Unknown; };`
  - `class ResourceGate { ResourceGate(double cpu_high, double cpu_low, double calm_s = 30); bool update(const GateInput&, double now_s); bool open() const; const std::string& reason() const; };`
    - Reasons are joined with ", ": `"CPU 82% busy"` (rounded), `"on battery"`, `"warm"`, `"hot"`.
    - When closed, the reason is `"calm"`.

- [ ] **Step 1: Write the failing tests**

```cpp
TEST(gate_stays_closed_when_calm) {
  ResourceGate g(70, 50);
  CHECK(!g.update({20, HeatLevel::Normal, PowerSource::Charger}, 0));
  CHECK_EQ(g.reason(), std::string("calm"));
}
TEST(gate_opens_after_two_busy_scans) {
  ResourceGate g(70, 50);
  CHECK(!g.update({75, HeatLevel::Normal, PowerSource::Charger}, 0));
  CHECK(g.update({75, HeatLevel::Normal, PowerSource::Charger}, 2));
  CHECK_EQ(g.reason(), std::string("CPU 75% busy"));
}
TEST(gate_opens_at_once_on_battery_or_heat) {
  ResourceGate a(70, 50), b(70, 50);
  CHECK(a.update({5, HeatLevel::Normal, PowerSource::Battery}, 0));
  CHECK_EQ(a.reason(), std::string("on battery"));
  CHECK(b.update({5, HeatLevel::Warm, PowerSource::Charger}, 0));
  CHECK_EQ(b.reason(), std::string("warm"));
}
TEST(gate_closes_only_after_30s_calm) {
  ResourceGate g(70, 50);
  g.update({5, HeatLevel::Hot, PowerSource::Charger}, 0);
  CHECK(g.update({5, HeatLevel::Normal, PowerSource::Charger}, 2));   // calm starts
  CHECK(g.update({5, HeatLevel::Normal, PowerSource::Charger}, 31));
  CHECK(!g.update({5, HeatLevel::Normal, PowerSource::Charger}, 32));
}
TEST(gate_holds_between_low_and_high) {
  ResourceGate g(70, 50);
  g.update({80, HeatLevel::Normal, PowerSource::Charger}, 0);
  g.update({80, HeatLevel::Normal, PowerSource::Charger}, 2);
  CHECK(g.update({60, HeatLevel::Normal, PowerSource::Charger}, 100));
}
TEST(gate_busy_scan_restarts_calm_timer) {
  ResourceGate g(70, 50);
  g.update({5, HeatLevel::Warm, PowerSource::Charger}, 0);
  g.update({5, HeatLevel::Normal, PowerSource::Charger}, 2);
  g.update({5, HeatLevel::Warm, PowerSource::Charger}, 20);
  CHECK(g.update({5, HeatLevel::Normal, PowerSource::Charger}, 40));  // calm since 40 only
}
TEST(heat_smoother_rises_at_once_and_drops_after_30s) {
  HeatSmoother h;
  CHECK(h.update(HeatLevel::Hot, 0) == HeatLevel::Hot);
  CHECK(h.update(HeatLevel::Normal, 1) == HeatLevel::Hot);
  CHECK(h.update(HeatLevel::Normal, 31) == HeatLevel::Normal);
}
TEST(heat_from_temperature_uses_critical_point) {
  CHECK(heat_from_temperature(70, 100) == HeatLevel::Normal);
  CHECK(heat_from_temperature(85, 100) == HeatLevel::Warm);
  CHECK(heat_from_temperature(91, 100) == HeatLevel::Hot);
  CHECK(heat_from_temperature(85, 0) == HeatLevel::Warm);
  CHECK(heat_from_temperature(75, 90) == HeatLevel::Warm);
  CHECK(heat_from_temperature(-1, 100) == HeatLevel::Unknown);
}
TEST(heat_from_pressure_maps_macos_levels) {
  CHECK(heat_from_pressure(-1) == HeatLevel::Unknown);
  CHECK(heat_from_pressure(0) == HeatLevel::Normal);
  CHECK(heat_from_pressure(1) == HeatLevel::Warm);
  CHECK(heat_from_pressure(4) == HeatLevel::Hot);
}
TEST(clock_throttle_needs_three_slow_busy_samples) {
  ClockThrottleDetector d;
  CHECK(d.update(2000, 4000, 90) == HeatLevel::Normal);
  CHECK(d.update(2000, 4000, 90) == HeatLevel::Normal);
  CHECK(d.update(2000, 4000, 90) == HeatLevel::Hot);
  CHECK(d.update(3900, 4000, 90) == HeatLevel::Normal);
  CHECK(d.update(2000, 4000, 30) == HeatLevel::Normal);  // idle CPU: power saving, not heat
}
TEST(cpu_percent_between_counts_busy_share) {
  CHECK_EQ(cpu_percent_between({100, 1000}, {400, 2000}), 30.0);
  CHECK_EQ(cpu_percent_between({100, 1000}, {100, 1000}), 0.0);
}
```

- [ ] **Step 2: Run `./build/autoswap_tests gate`.** Build fails because the header is missing.
- [ ] **Step 3: Implement** `gate.h`/`gate.cpp` with the signatures above.
- [ ] **Step 4: Run the full suite.** Everything passes.

### Task 3: Foreground group and ancestors (pure)

**Files:**
- Create: `include/autoswap/group.h`, `src/group.cpp`, `tests/test_group.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- Produces:
  - `std::unordered_set<int> foreground_group(const std::vector<ProcessInfo>& procs, int fg_pid);`
    - Returns empty when `fg_pid <= 0`.
    - Otherwise returns fg, all its descendants, and every process with the same name (`name_matches` from policy.h).
    - If fg is not in procs, returns `{fg}`.
  - `std::unordered_set<int> ancestors_of(const std::vector<ProcessInfo>& procs, const std::unordered_set<int>& pids);`
    - Returns every ancestor of any pid in the set, excluding the set itself and pids <= 1.
    - Safe against ppid cycles.

- [ ] **Step 1: Write the failing tests**
  - `group_includes_children_grandchildren_and_same_name`: procs 200 chrome (ppid 1), 201 "chrome helper" (ppid 200), 202 gpu (ppid 201), 300 chrome (ppid 1), 400 slack. `foreground_group(procs, 200)` is {200, 201, 202, 300}.
  - `group_unknown_foreground_is_empty`: `foreground_group(procs, -1).empty()`.
  - `group_of_unlisted_pid_is_itself`: `foreground_group(procs, 999)` is {999}.
  - `ancestors_follow_parents_and_survive_cycles`: 10 (ppid 1), 11 (ppid 10), 12 (ppid 11), plus 50 (ppid 51) and 51 (ppid 50). `ancestors_of(procs, {12})` is {10, 11}, and `ancestors_of(procs, {50})` returns.
- [ ] **Step 2: Run `./build/autoswap_tests group`.** It fails to build.
- [ ] **Step 3: Implement.** Build a ppid map, walk children breadth-first, and walk parents with a visited set.
- [ ] **Step 4: Run the full suite.** Everything passes.

### Task 4: Busy tracking and power verdicts (pure)

**Files:**
- Create: `include/autoswap/power.h`, `src/power.cpp`, `tests/test_power.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- Consumes: `name_matches`, `system_process_names()` (policy.h); `Config` (Task 5 adds fields; this task needs only `protected_names`).
- Produces:
  - `const std::vector<std::string>& keep_full_speed_names();` The list:

    ```
    zoom, zoom.us, teams, ms-teams, msteams, discord, skype, slack, obs, obs64,
    spotify, music, vlc, mpv, iina, foobar2000, audacious, rhythmbox, com.apple.*
    ```

  - `class BusyTracker { explicit BusyTracker(double linger_s = 30, double io_bytes_per_s = 1e6); void observe(const std::vector<ProcessInfo>& procs, const std::vector<int>& busy_now, double now_s); bool busy(int pid, double now_s) const; };`
    - A pid is marked busy at `now_s` when it is in `busy_now`, or when its `io_bytes` grew faster than `io_bytes_per_s` since the last observe.
    - A process with the same pid but a different `start_time` or name starts fresh.
  - `enum class PowerVerdict { Eligible, Self, Foreground, System, NotOwn, Protected, KeepFullSpeed, Refused, Busy };`
  - `const char* power_verdict_label(PowerVerdict);`
  - `struct PowerContext { int self_pid = -1; const std::unordered_set<int>* group = nullptr; const BusyTracker* busy = nullptr; const std::set<std::pair<int, std::uint64_t>>* refused = nullptr; double now_s = 0; };`
  - `PowerVerdict power_verdict(const ProcessInfo& p, const Config& cfg, const PowerContext& ctx);`
    - Checked in enum order.
    - `Self` = pid == self_pid or name "autoswap".
    - `System` = pid <= 1 or system list.
    - `Refused` = (pid, start_time) in refused.

- [ ] **Step 1: Write the failing tests**
  - `busy_marks_sound_and_lingers_30s`: `observe(procs, {300}, 0)`. Then `busy(300, 29)` is true, and after `observe(procs, {}, 31)`, `busy(300, 31)` is false.
  - `busy_marks_fast_io`: io_bytes 0 at t=0, then 3,000,000 at t=2 (1.5 MB/s), so busy at t=2. A process at 1,000,000 over 2 s (0.5 MB/s) is not busy.
  - `busy_forgets_reused_pid`: busy pid 300 (start_time 1). Observing 300 with start_time 2 and an empty busy list means `busy(300, 1)` is false.
  - `verdict_order_and_rules`: one CHECK per verdict:
    - autoswap (name "autoswap", other pid) → Self
    - in group → Foreground
    - "svchost" → System
    - `own=false` → NotOwn
    - protected "code" → Protected
    - "spotify" → KeepFullSpeed
    - "com.apple.WebKit.WebContent" → KeepFullSpeed
    - refused pair → Refused
    - busy → Busy
    - plain "chrome" → Eligible
- [ ] **Step 2: Run `./build/autoswap_tests busy`.** It fails to build.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run the full suite.** Everything passes.

### Task 5: Config, flags, commands, profiles

**Files:**
- Modify: `include/autoswap/config.h`, `src/config.cpp`
- Test: `tests/test_config.cpp`

**Interfaces:**
- Produces:
  - New `Config` fields:
    - `bool eco = true;`
    - `bool boost = true;`
    - `bool freeze = false;`
    - `double freeze_after_s = 600;`
    - `double cpu_high_percent = 70;`
    - `double cpu_low_percent = 50;`
    - `bool always = false;`
    - `double foreground_poll_s = 0.25;`
  - `Command` gains `Power`, `Reset` and `Guard`.
  - `ParseResult` gains `int power_seconds = 30; int guard_pid = -1; std::string guard_state_path;`.
  - Flags: `--no-eco`, `--no-boost`, `--freeze`, `--always`, `--freeze-after SEC` (must be > 0).
  - `power [SECONDS]` (optional positive integer).
  - `reset`.
  - `guard PID PATH`: internal, not shown in usage.
  - The coding profile adds `docker`, `dockerd`, `com.docker.*`, `qemu*`, `vmmem`, `postgres`, `mysqld`, `redis-server`, `mongod`.
  - The usage text lists the new commands and flags. `--protect` reads "never slow, freeze or trim these apps".

- [ ] **Step 1: Write the failing tests**
  - `config_power_defaults`: from `parse_args({"run"})`:
    - `eco` and `boost` are true; `freeze` is false;
    - `freeze_after_s` is 600;
    - `cpu_high_percent` is 70 and `cpu_low_percent` is 50;
    - `foreground_poll_s` is 0.25.
  - `config_power_flags`: `run --no-eco --no-boost --freeze --freeze-after 120 --always` sets each.
  - `config_freeze_after_must_be_positive`: `--freeze-after 0` gives an error.
  - `config_power_command_takes_optional_seconds`: `power` gives 30; `power 10` gives 10; `power 0` gives an error.
  - `config_reset_and_guard_commands`: `reset` gives `Command::Reset`. `guard 123 /tmp/s` gives `Command::Guard`, pid 123 and path "/tmp/s". `guard` alone gives an error.
  - `config_coding_profile_keeps_dev_servers`: the protected names include "postgres" and "com.docker.*".
- [ ] **Step 2: Run `./build/autoswap_tests config`.** It fails to build.
- [ ] **Step 3: Implement** in the existing parser style.
- [ ] **Step 4: Run the full suite.** Everything passes.

### Task 6: State file and restore

**Files:**
- Create: `include/autoswap/state.h`, `src/state.cpp`, `tests/test_state.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- Produces:
  - `const char* change_kind_name(ChangeKind);` gives "eco", "eco-hot", "boost" or "freeze".
  - `bool change_kind_from_name(const std::string&, ChangeKind&);`
  - `std::string serialize_changes(const std::vector<Change>&);` Format:
    - first line `autoswap-state 1`;
    - one line per change: `pid\tstart_time\tkind\tname\tundo`;
    - tabs and newlines in the name become spaces.
  - `std::vector<Change> parse_changes(const std::string&);` skips malformed lines and returns empty on a wrong header.
  - `std::string default_state_path();`
    - Linux: `$XDG_RUNTIME_DIR/autoswap.state`, else `/run/autoswap.state` when euid 0, else `/tmp/autoswap-<uid>.state`.
    - macOS: `$TMPDIR/autoswap.state`.
    - Windows: `%LOCALAPPDATA%\autoswap\state.txt`, creating the folder.
  - `class StateStore { explicit StateStore(std::string path); const std::string& path() const; bool save(const std::vector<Change>&) const; std::vector<Change> load() const; void clear() const; };`
    - `save` writes `<path>.tmp` and renames it; saving an empty list removes the file.
  - `struct RestoreOutcome { int restored = 0, gone = 0, failed = 0; std::vector<std::string> messages; };`
  - `RestoreOutcome restore_saved(Platform&, const StateStore&);`
    - Walks the changes in reverse order.
    - `start_time_of(pid)` of 0, or different from the saved value, counts as gone (no restore call).
    - Otherwise calls `restore`.
    - Clears the file at the end.

- [ ] **Step 1: Write the failing tests.** Temp paths come from `std::filesystem::temp_directory_path()`.
  - `state_round_trips_changes`: three changes (one per kind except boost, names with a tab) survive serialize, then parse; the tab becomes a space.
  - `state_rejects_wrong_header_and_bad_lines`.
  - `state_store_save_load_clear`: `save` then `load` gives the same list; `clear` gives an empty `load`; saving an empty list removes the file.
  - `state_restore_skips_reused_pid`: FakePlatform has proc 300 with start_time 7; the saved change has 300 with start_time 6. The outcome is `gone == 1`, `restored == 0` and `fake.restored` is empty.
  - `state_restore_undoes_in_reverse_order`: Eco then EcoHot on 300 (matching start). `fake.restored` kinds are EcoHot, then Eco, and the file is gone afterwards.
- [ ] **Step 2: Run `./build/autoswap_tests state`.** It fails.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run the full suite.** Everything passes.

### Task 7: PowerManager

**Files:**
- Create: `include/autoswap/power_manager.h`, `src/power_manager.cpp`, `tests/test_power_manager.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- Consumes: Tasks 1–6.
- Produces:
  - `struct PowerEvent { ProcessInfo process; ChangeKind kind = ChangeKind::Eco; bool applied = true; bool ok = true; bool dry_run = false; std::string message; };` (`applied == false` means it was restored)
  - `struct PowerReport { bool gate_open = false; bool gate_changed = false; std::string gate_reason; HeatLevel heat = HeatLevel::Unknown; double cpu_percent = 0; PowerSource source = PowerSource::Unknown; bool foreground_known = false; std::vector<PowerEvent> events; };`
  - `class PowerManager`:
    - `PowerManager(Platform&, const Config&, const StateStore* store);` (store may be null)
    - `PowerReport scan(const std::vector<ProcessInfo>& procs, const ActivityTracker& activity, double now_s);`
    - `std::vector<PowerEvent> foreground_tick(int fg_pid, double now_s);`
    - `std::vector<PowerEvent> restore_all();`
    - `const std::vector<Change>& changes() const;`
- Behaviour of `scan`, in order:
  1. Drop changes whose pid is missing from procs or has a new start_time (no restore call).
  2. CPU % from `cpu_times()` against the previous scan. Heat comes from `HeatSmoother(heat_level())`. Then `ResourceGate::update` runs; `cfg.always` forces it open.
  3. Find the foreground: `foreground_pid()` when `support(Foreground).available`, otherwise unknown.
  4. Unknown foreground, or gate closed: `restore_all()` and return.
  5. Build the group; observe busy, using `busy_pids` over the eligible-so-far candidates.
  6. Group members: restore their Eco, EcoHot and Freeze. Boost them if `cfg.boost` and `support(Boost)`, they are own, not system and not Self (protected ones still get boost). Unboost anyone outside the group.
  7. Others: a non-Eligible verdict restores any change they hold. Eligible ones:
     - Eco when `cfg.eco` and `support(Eco)`, and `activity.cpu_percent >= trigger`. The trigger is `active_cpu_percent`, or 0.5 when Warm or Hot.
     - EcoHot when Hot and they are in Eco; EcoHot is restored when not Hot.
     - Freeze when `cfg.freeze` and `support(Freeze)`, `activity.idle_seconds >= freeze_after_s`, and they are not an ancestor of the group or of `self_pid`.
  8. A failed `apply` puts (pid, start_time) in the refused set and creates one `ok=false` event.
  9. In dry run, nothing reaches the platform: changes are kept in memory so they are reported once, and the store is not written.
  10. Save the store after any change.
- `foreground_tick(fg)` does nothing if fg equals the last fg.
  - `kForegroundGhost`: restore every Freeze.
  - `kForegroundUnknown`: `restore_all()`.
  - Otherwise: the group comes from the last scan's procs. Its Eco, EcoHot and Freeze are restored, its members are boosted, and the old group is unboosted.

- [ ] **Step 1: Write the failing tests.** Each test uses FakePlatform with all features available, and `ActivityTracker` fed twice so per-process CPU is known.
  - `power_does_nothing_while_gate_closed`: calm CPU, charger, Normal; `applied` is empty.
  - `power_ecos_cpu_using_background_app_when_gate_open`: `always`; fg 200 game; 300 chrome at 10% CPU; 400 idle at 0%. `applied` has exactly Eco on 300 and Boost on 200.
  - `power_never_slows_foreground_helpers`: fg 200 chrome, 201 child, 300 "chrome" (ppid 1), all at 10% CPU. No Eco at all.
  - `power_foreground_tick_restores_app_within_tick`: after the scan, 300 is in Eco. `foreground_tick(300, t+0.25)` produces these events: restore Eco 300, Boost 300, restore Boost 200.
  - `power_unknown_foreground_restores_everything`: then `fg = -1`; the next scan leaves `changes()` empty and `restored` has every kind.
  - `power_ghost_foreground_thaws_frozen`: freeze on and 400 frozen. `foreground_tick(kForegroundGhost)` restores Freeze 400.
  - `power_gate_close_restores_everything`: open on battery, then charger + calm for over 30 s; `changes()` ends empty.
  - `power_hot_adds_eco_hot_and_warm_lowers_trigger`: Hot. 300 at 1% CPU gets Eco and EcoHot. With heat Normal for over 30 s, EcoHot is restored and Eco stays.
  - `power_busy_app_is_restored_and_skipped`: 300 in Eco; then `busy = {300}`. Eco is restored and not re-applied in the next scan.
  - `power_freeze_waits_for_freeze_after`: 400 is idle from t=0 with `freeze_after_s` 600. No Freeze at t=599, Freeze at t=601.
  - `power_freeze_skips_ancestors_of_foreground_and_self`: 150 steam (parent of fg 200) and 160 terminal (parent of self 1) are idle forever and are never frozen.
  - `power_refused_process_is_not_retried`: `refuse = {300}`. The first scan gives one `ok=false` event; the second gives no event for 300.
  - `power_drops_changes_of_exited_or_reused_pids`: 300 in Eco, then 300 gets a new start_time. Its change is dropped with no restore call, and the new 300 is judged fresh.
  - `power_dry_run_reports_without_applying`: `applied` is empty, the Eco event for 300 has `dry_run`, and the next scan has no repeat event.
  - `power_protected_app_is_boosted_but_never_slowed`: protect "code". In front, code gets Boost; in the background at 10% CPU, it gets no Eco.
  - `power_not_own_process_untouched`: 300 `own=false` at 50% CPU gets no Eco.
  - `power_saves_state_file`: after an Eco, `store.load().size() == 2` (Eco + Boost). After `restore_all()`, `load()` is empty.
- [ ] **Step 2: Run `./build/autoswap_tests power_`.** It fails to build.
- [ ] **Step 3: Implement** `power_manager.cpp`.
- [ ] **Step 4: Run the full suite.** Everything passes.

### Task 8: `check` readiness with power features

**Files:**
- Modify: `include/autoswap/sysinfo.h`, `src/sysinfo.cpp`
- Test: `tests/test_sysinfo.cpp`

**Interfaces:**
- Produces:
  - `SystemReport` gains `FeatureSupport foreground, eco, boost, freeze, heat, power_meter;`.
  - `assess()` adds items titled "Foreground app", "Eco", "Boost", "Heat sensor", "Power meter" and "Freeze". Each is Ok when available; otherwise:
    - Foreground: Warn, detail includes "eco, boost and freeze are off".
    - Eco: Warn.
    - Boost, Heat sensor, Power meter: Info.
    - Freeze: Info. When available the detail is "off unless you add --freeze".
  - Readiness: `MonitorOnly` only when `!can_trim && !(foreground.available && eco.available)`; else `NeedsSetup` if any Fail; else `Ready`.
  - On macOS the trimming item becomes Info (it is not a Fail today; keep it non-blocking).

- [ ] **Step 1: Write the failing tests**
  - `assess_lists_power_features`
  - `assess_no_swap_with_eco_needs_setup`: Linux; eco, foreground and trim available; no swap; readiness NeedsSetup.
  - `assess_mac_with_eco_is_ready`: can_trim false, swap managed by OS, eco and foreground available; readiness Ready.
  - `assess_nothing_can_act_is_monitor_only`
  - `assess_unknown_foreground_warns`
- [ ] **Step 2: Run `./build/autoswap_tests assess`.** It fails.
- [ ] **Step 3: Implement.** Existing assess tests stay green. Update any expectations only where readiness changes by design, and state each one in the task report.
- [ ] **Step 4: Run the full suite.** Everything passes.

### Task 9: macOS backend

**Files:**
- Modify: `src/platform/macos.cpp`, `CMakeLists.txt` (frameworks CoreFoundation, CoreGraphics, IOKit, CoreAudio on APPLE)
- Test: `tests/test_platform.cpp` (`#ifdef __APPLE__` blocks)

**Implementation notes** (all public APIs; spec sections 1, 2, 2b, 4, 7):
- `list_processes`:
  - `ppid` and `own` (`pbi_uid == getuid()`) from `proc_bsdinfo`;
  - `start_time` = `pbi_start_tvsec * 1000000 + pbi_start_tvusec`;
  - `io_bytes` from `proc_pid_rusage(RUSAGE_INFO_V2)`, `ri_diskio_bytesread + ri_diskio_byteswritten`.
- `foreground_pid`: the first window with `kCGWindowLayer == 0` from `CGWindowListCopyWindowInfo(OnScreenOnly | ExcludeDesktopElements)`.
- `apply(Eco)`: `setpriority(PRIO_DARWIN_PROCESS, pid, PRIO_DARWIN_BG)`. `restore`: same call with 0. `apply(EcoHot)`: success with `undo "none"`, and a no-op restore.
- Boost and Freeze: `support` false, with notes "macOS already raises the app in front" and "macOS App Nap already pauses hidden apps".
- `cpu_times`: `host_statistics(HOST_CPU_LOAD_INFO)`.
- `power_source`: `IOPSGetProvidingPowerSourceType`.
- `heat_level`: `notify_register_check(kOSThermalNotificationPressureLevelName)` + `notify_get_state` → `heat_from_pressure`.
- `power_reading`:
  - `system_watts` = `PowerTelemetryData["SystemPowerIn"] / 1000` from the `AppleSmartBattery` IORegistry entry; on battery with no telemetry, use `Voltage * -InstantAmperage / 1e6`;
  - `heat` and `source` filled; `temp_c` stays -1.
- `busy_pids`:
  - `AudioObjectGetPropertyData(kAudioObjectSystemObject, kAudioHardwarePropertyProcessObjectList)`;
  - for each object: `kAudioProcessPropertyPID`, plus `IsRunningOutput` or `IsRunningInput`;
  - when the property list is unavailable (before macOS 14), return empty and set `support(Busy)` false.
- `start_time_of`: `proc_pidinfo`.
- `wait_for_exit`: `kqueue` + `EVFILT_PROC` + `NOTE_EXIT`; true immediately if the process is gone.
- `self_exe_path`: `_NSGetExecutablePath`.
- `spawn_detached`: `fork`, child `setsid`, `fork` again, `execv`; the parent reaps the first child.
- `system_report` fills the six `FeatureSupport` fields from `support()`.

- [ ] **Step 1: Write the failing tests** (real OS, macOS only)
  - `mac_eco_slows_and_restores_a_child`: fork a child that spins. `apply(Eco)` makes `proc_pidinfo(PROC_PIDTASKINFO).pti_priority` < 10; `restore` brings it back to >= 20. Kill the child.
  - `mac_reads_cpu_times_and_heat`: two `cpu_times` 200 ms apart give a growing `total`; `heat_level() != Unknown`.
  - `mac_power_reading_has_watts_or_says_why`: `system_watts > 0` or `support(PowerMeter).available == false`.
  - `mac_lists_ppid_start_time_and_own`: our own entry has `ppid == getppid()`, `start_time > 0`, `own`.
  - `mac_wait_for_exit_returns_when_child_dies`: the child exits after 100 ms; `wait_for_exit` returns true.
- [ ] **Step 2: Run `./build/autoswap_tests mac_`.** They fail.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run the full suite on this Mac.** Everything passes.

### Task 10: Linux backend, part 1: data, heat, power, actions

**Files:**
- Modify: `src/platform/linux.cpp`
- Create: `include/autoswap/linux_parse.h`, `src/linux_parse.cpp` (pure parsers that compile on every OS), `tests/test_linux_parse.cpp`
- Modify: `CMakeLists.txt` (add `${CMAKE_DL_LIBS}` on Linux)

**Interfaces** (pure, in `linux_parse.h`):
- `CpuTimes parse_proc_stat_cpu(const std::string& proc_stat);`: from the first `cpu` line, busy = total − idle − iowait.
- `std::string app_scope_of(const std::string& proc_pid_cgroup);`: from a `0::` line ending in `.scope` whose last component starts with `app-`, returns the cgroup path (e.g. `/user.slice/user-1000.slice/user@1000.service/app.slice/app-firefox-1234.scope`); otherwise empty.
- `std::uint64_t parse_proc_io_bytes(const std::string& proc_pid_io);`: rchar + wchar.
- `std::vector<int> parse_pactl_active_pids(const std::string& json);`: `application.process.id` of objects with `"corked":false`.
- `int parse_json_int_field(const std::string& json, const std::string& key);`: first `"key":N`, or -1.
- `int sway_focused_pid(const std::string& tree_json);`: pid of the innermost object containing `"focused":true`, or -1.

**Implementation notes:**
- `list_processes`:
  - `ppid` = stat field 4; `start_time` = stat field 22;
  - `own` = uid from `/proc/pid/status` `Uid:` equals `getuid()`;
  - `io_bytes` from `/proc/pid/io` (0 when unreadable).
- Eco:
  - If `app_scope_of` is non-empty, every pid in that scope's `cgroup.procs` belongs to the app (same name or a descendant), and `cpu.weight` is writable: save the old weight, write 10. Undo: `cg=<path>;w=<old>`.
  - Else: per thread in `/proc/pid/task`, nice 19 and `ioprio_set` best-effort 7, saving each thread's old value. On hybrid CPUs, also `sched_setaffinity` to `/sys/devices/cpu_atom/cpus` (or the CPUs whose `cpu_capacity` is below the max), saving the old mask.
  - Without CAP_SYS_NICE and with no scope: refuse with "needs CAP_SYS_NICE to undo".
- EcoHot: scope `cpu.max` = `25000 100000`, saving the old value; else `SCHED_IDLE` on SCHED_OTHER/SCHED_BATCH threads only.
- Boost: scope `cpu.weight` 300; else nice -5 per thread (needs CAP_SYS_NICE).
- Freeze: scope `cgroup.freeze` = 1, undone with 0; with no own scope, refuse with "no own app scope".
- `support(Freeze)` is true when cgroup v2 is mounted.
- `cpu_times`: `/proc/stat`.
- `power_source`: any `/sys/class/power_supply/*` of type `Mains` with `online` 1 means Charger; a `Battery` with status `Discharging` means Battery.
- `heat_level`:
  - the hottest of `/sys/class/thermal/thermal_zone*` whose type is `x86_pkg_temp`, `cpu-thermal`, `cpu_thermal` or `soc_thermal`, else hwmon `coretemp`/`k10temp`/`zenpower` `temp*_input`;
  - critical point from the zone's `trip_point_*_type == critical` or hwmon `temp*_crit`;
  - classified with `heat_from_temperature`.
- `power_reading`:
  - battery `power_now`, or `current_now * voltage_now`, in µW (only when Discharging);
  - `cpu_watts` from the delta of `/sys/class/powercap/intel-rapl:0/energy_uj` over the call, when readable;
  - `temp_c` from the heat source.
- `start_time_of`: stat field 22.
- `wait_for_exit`: `pidfd_open` + `poll`.
- `self_exe_path`: `readlink /proc/self/exe`.
- `spawn_detached`: double fork + `setsid` + `execv`.

- [ ] **Step 1: Write the failing tests** for every parser, with literal sample input:
  - `parse_proc_stat_cpu("cpu  100 0 50 800 50 0 0 0 0 0\n")` gives busy 150, total 1000.
  - `app_scope_of`: a GNOME app scope sample, a terminal (`session-2.scope`, which returns empty), and a cgroup v1 line (empty).
  - `parse_pactl_active_pids`: two sink inputs, one corked, gives `{4242}`.
  - `parse_json_int_field("{\"pid\": 77, \"x\":1}", "pid") == 77`.
  - `sway_focused_pid` on a nested tree sample gives the leaf's pid.
- [ ] **Step 2: Run `./build/autoswap_tests parse_`.** They fail.
- [ ] **Step 3: Implement** the parsers and then the backend.
- [ ] **Step 4: Run the full suite on the Mac (parsers) and in the Linux VM (Task 16).**

### Task 11: Linux backend, part 2: foreground and busy

**Files:**
- Modify: `src/platform/linux.cpp`

**Implementation notes:**
- Foreground, tried in this order:
  1. **Hyprland:** connect to `$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/.socket.sock` (fallback `/tmp/hypr/...`), send `j/activewindow`, take `parse_json_int_field(reply, "pid")`.
  2. **sway:** `$SWAYSOCK`, i3-ipc header `"i3-ipc"` + uint32 length + uint32 type 4 (GET_TREE), then `sway_focused_pid`.
  3. **X11:** when `$DISPLAY` is set, `dlopen("libX11.so.6")` with `XOpenDisplay`, `XDefaultRootWindow`, `XInternAtom`, `XGetWindowProperty`, `XFree` and `XSetErrorHandler`, all resolved by `dlsym`. Read the root's `_NET_ACTIVE_WINDOW`, then that window's `_NET_WM_PID`. Keep the display open.
- None works: `-1`. `support(Foreground)` names the desktop. Wayland with no Hyprland or sway socket reads "GNOME/KDE on Wayland: no public way to see the app in front".
- Under sudo (`SUDO_UID` set, euid 0), when the variables are missing, read `DISPLAY`, `XAUTHORITY`, `WAYLAND_DISPLAY`, `SWAYSOCK`, `HYPRLAND_INSTANCE_SIGNATURE` and `XDG_RUNTIME_DIR` from `/proc/<pid>/environ` of a process owned by `SUDO_UID` that has `DISPLAY` or `WAYLAND_DISPLAY`. Do this once, at startup.
- `busy_pids(candidates)`:
  - `popen("pactl -f json list sink-inputs")` and `source-outputs`, then `parse_pactl_active_pids`; skipped when `pactl` is missing;
  - plus candidates whose `/proc/pid/fd/*` links to `/dev/snd/pcm*` or `/dev/video*`.

- [ ] **Step 1: Build for Linux with the zig cross-compile; it has 0 warnings.**
- [ ] **Step 2: Real tests run in the VM in Task 16** (Xvfb + openbox + xdotool for X11; sway headless when available).

### Task 12: Windows backend

**Files:**
- Modify: `src/platform/windows.cpp`, `CMakeLists.txt` (add `powrprof ole32` on WIN32)
- Create: pure helper `std::string consent_store_key_to_path(const std::string& key)` in `include/autoswap/win_parse.h` and `src/win_parse.cpp` (`#` becomes `\`), `tests/test_win_parse.cpp`

**Implementation notes:**
- `list_processes`:
  - `ppid` = `th32ParentProcessID`;
  - `start_time` = the creation FILETIME from `GetProcessTimes`;
  - `own` = token user SID equals ours (`OpenProcessToken` + `GetTokenInformation(TokenUser)` + `EqualSid`; false when the token can't be opened);
  - `io_bytes` = `GetProcessIoCounters` read + write + other transfer.
- Foreground:
  - window class `Ghost` returns `kForegroundGhost`;
  - owner `ApplicationFrameHost.exe`: `EnumChildWindows` and take the first child owned by a different pid.
- Eco: `SetProcessInformation(ProcessPowerThrottling)` with `ControlMask = StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED`, then `BELOW_NORMAL_PRIORITY_CLASS` if the class was `NORMAL`. Undo: `ControlMask = 0, StateMask = 0` and the old class (`pc=<n>`).
- EcoHot: `IDLE_PRIORITY_CLASS` (undo to the previous class).
- Boost: `ABOVE_NORMAL_PRIORITY_CLASS` only if the class was `NORMAL`.
- Freeze: `NtSuspendProcess`/`NtResumeProcess` from ntdll via `GetProcAddress`.
- `cpu_times`: `GetSystemTimes`.
- `power_source`: `GetSystemPowerStatus.ACLineStatus`.
- `heat_level`:
  - `CallNtPowerInformation(ProcessorInformation)`;
  - average `CurrentMhz` vs `MaxMhz` and total CPU into a member `ClockThrottleDetector`;
  - the note says "Windows has no public temperature API; autoswap watches for the CPU slowing itself down".
- `power_reading`: `CallNtPowerInformation(SystemBatteryState)`; `Rate` in mW when discharging.
- `busy_pids`:
  - WASAPI: `IMMDeviceEnumerator::EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE)`, then `IAudioSessionManager2` and the session enumerator per device;
  - a session in `AudioSessionStateActive` marks `IAudioSessionControl2::GetProcessId()`;
  - plus the registry `HKCU\Software\Microsoft\Windows\CurrentVersion\CapabilityAccessManager\ConsentStore\{webcam,microphone}\NonPackaged\*` with `LastUsedTimeStop == 0`, matched to candidates by `QueryFullProcessImageNameW` (case-insensitive) through `consent_store_key_to_path`;
  - COM is initialised once per process (`COINIT_MULTITHREADED`).
- `start_time_of`, `wait_for_exit` (`OpenProcess(SYNCHRONIZE)` + `WaitForSingleObject(INFINITE)`), `self_exe_path` (`GetModuleFileNameW`), `spawn_detached` (`CreateProcessW` with `DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP`).

- [ ] **Step 1: Write the failing test** `consent_store_key_to_path("C:#Program Files#Zoom#bin#Zoom.exe") == "C:\\Program Files\\Zoom\\bin\\Zoom.exe"`.
- [ ] **Step 2: Run it.** It fails.
- [ ] **Step 3: Implement** the helper and the backend.
- [ ] **Step 4: Cross-compile x86_64-windows-gnu (app and tests) with 0 warnings.** It cannot be run here; record that.

### Task 13: main.cpp: run loop, guard, status, power, reset, check output

**Files:**
- Modify: `src/main.cpp`

**Behaviour:**
- `run`:
  1. `StateStore store(default_state_path())`, then `restore_saved` (prints "Put N apps back to normal after an earlier stop" when N > 0).
  2. Spawn the guard: `spawn_detached({self_exe_path(), "guard", <own pid>, store.path()})`.
  3. Build `Engine` and `PowerManager(platform, cfg, &store)`.
  4. Loop: every `foreground_poll_s`, call `foreground_pid()` and pass changes to `foreground_tick`. Every `interval_s`, call `engine.run_cycle` and then `power.scan(engine.last_processes(), engine.activity(), now)`.
  5. Print gate changes (`Power mode on: CPU 82% busy` / `Power mode off: calm, all apps back to normal`) and events (`eco  chrome (pid 300)`, `full speed  chrome (pid 300): in front`, `boost`, `frozen`, `thawed`, `could not slow chrome (pid 300): <message>`).
  6. On exit: `power.restore_all()`, `store.clear()`.
- Signals: SIGINT, SIGTERM and SIGHUP on POSIX; `SetConsoleCtrlHandler` for CTRL_CLOSE_EVENT on Windows.
- `guard PID PATH`: ignore SIGINT and SIGHUP; `wait_for_exit(PID)`; `restore_saved(platform, StateStore(PATH))`; exit 0.
- `reset`: `restore_saved` and print `Put N apps back to normal` (or `Nothing to put back`); exit 0.
- `power [N]`: sample `power_reading()` once a second for N seconds, then print:
  - `Whole machine: avg X W, peak Y W`
  - `CPU package: ...`
  - `Heat: <label>`
  - `Temperature: Z C`

  Each line shows "not available here (<note>)" when unknown.
- `status`: one line `Resources: CPU X%, heat <label>, <on charger|on battery>`, then for each process with CPU above the trigger, its `power_verdict_label`.
- `check`: prints the new items through the existing item printer. When readiness is NeedsSetup, the Start line remains.
- `--dry-run` covers power changes: they are printed, not applied.

- [ ] **Step 1: Build and smoke-test on the Mac.** `autoswap power 3` prints watts and heat. `autoswap reset` prints "Nothing to put back".
- [ ] **Step 2: Smoke-test run.**
  1. Start a `yes > /dev/null` load, then `autoswap run --always --no-boost -v` for 10 s.
  2. The load's `pti_priority` drops below 10, the output shows `eco  yes (pid N)`, and Ctrl-C restores it (priority back to >= 20).
  3. `kill -9` on autoswap during a second run: within 1 s, the guard restores the load's priority.
- [ ] **Step 3: Run the full suite.** Everything passes.

### Task 14: Build files and launchers

**Files:**
- Modify: `CMakeLists.txt`, `run.sh`, `run.ps1`, `compile_flags.txt` if needed

**Behaviour:**
- `run.sh` compiles `src/*.cpp` plus the platform file:
  - macOS adds `-framework CoreFoundation -framework CoreGraphics -framework IOKit -framework CoreAudio`;
  - Linux adds `-ldl`.
- `run.sh` handles check exit 1 by printing `Some features need setup (see above); starting the rest.` and continuing.
- `run.sh` on Linux, when not root and `getcap` shows no `cap_sys_nice`:
  - if `setcap` exists, run `sudo setcap cap_sys_nice,cap_sys_ptrace+ep build/autoswap` and then exec as the user;
  - otherwise fall back to `exec sudo` as before.
- `run.ps1`: link `-lpowrprof -lole32`, plus the same exit 1 handling.

- [ ] **Step 1: Check `bash -n run.sh` and run `./run.sh daily` from a fresh copy on the Mac.** It builds, checks, starts, and Ctrl-C stops it with apps restored.
- [ ] **Step 2: Cross-compile three targets with 0 warnings.**

### Task 15: README

**Files:**
- Modify: `REAdME.md`

**Content:**
- A new section "Power and heat":
  - what the resource gate is;
  - eco, boost, heat guard and freeze per OS, as in the spec tables;
  - what stays at full speed (busy detection, keep-full-speed list, protect);
  - limits: GNOME/KDE Wayland, Linux without efficiency cores, Windows untested, macOS no boost/freeze;
  - crash safety (guard, `autoswap reset`).
- "Measure it yourself": `autoswap power`, and the A/B method with `--no-eco` vs default.
- The measured numbers from Task 16, labelled with the machine and the workload.
- The commands list gets `power` and `reset` plus the new flags. The build lines match `run.sh`. The Linux autostart switches to desktop autostart (with a `systemd --user` unit using `Restart=on-failure`). The macOS launchd plist gets `KeepAlive`, and the Windows task gets restart-on-failure.

- [ ] **Step 1: Every command in the README runs as written on the Mac (or is Linux/Windows-only and marked so).**

### Task 16: Verification on real systems

- [ ] **Step 1: macOS A/B measurement.**
  1. Start 4 × `yes > /dev/null`.
  2. Run `autoswap run --always --no-eco` and measure `autoswap power 60`.
  3. Run `autoswap run --always` and measure `autoswap power 60`.
  4. Record both averages and the heat level. Report the numbers whatever they show.
- [ ] **Step 2: Linux VM** (temporary Colima VM, deleted afterwards, Docker context restored to `default`):
  - the full suite;
  - eco on a `systemd-run --user --scope` load, checking `cpu.weight` = 10 and the restore;
  - the nice fallback on a terminal-started load;
  - freeze through `cgroup.freeze` with `--freeze --freeze-after 5`;
  - X11 foreground via Xvfb + openbox + xdotool (switching to the load window gives full speed within 0.25 s);
  - the guard restoring after `kill -9`.
- [ ] **Step 3: Cross-compile the Windows app and tests with 0 warnings.**
- [ ] **Step 4: Full suite on the Mac, `git status` review, report to the user.** The report says plainly what was tested where and what was not.
