#include <unordered_map>
#include <vector>

#include "autoswap/policy.h"
#include "check.h"

using namespace autoswap;

namespace {

ProcessInfo proc(int pid, const char* name, std::uint64_t rss_mb,
                 std::uint64_t cpu_ms = 0) {
  ProcessInfo p;
  p.pid = pid;
  p.name = name;
  p.rss_bytes = rss_mb * kMiB;
  p.cpu_time_ms = cpu_ms;
  return p;
}

Config test_config() {
  Config c;
  c.min_rss_bytes = 50 * kMiB;
  c.idle_s = 30;
  c.cooldown_s = 120;
  c.max_per_cycle = 5;
  c.active_cpu_percent = 2.0;
  return c;
}

}  // namespace

// ---- name_matches ---------------------------------------------------------

TEST(name_match_ignores_case_and_exe_suffix) {
  CHECK(name_matches("Chrome.exe", false, "chrome"));
  CHECK(name_matches("chrome", false, "CHROME.EXE"));
  CHECK(!name_matches("chromedriver", false, "chrome"));
}

TEST(name_match_trailing_star_matches_any_ending) {
  CHECK(name_matches("Antigravity IDE Helper (Plugin)", false, "antigravity*"));
  CHECK(name_matches("Antigravity", false, "Antigravity*"));
  CHECK(!name_matches("MyAntigravity", false, "antigravity*"));
  CHECK(!name_matches("anything", false, "*"));  // a bare * would protect everything
}

TEST(name_match_uses_prefix_only_for_truncated_names) {
  CHECK(name_matches("ollama_llama_se", true, "ollama_llama_server"));
  CHECK(!name_matches("ollama_llama_se", false, "ollama_llama_server"));
}

// ---- PressureGate ---------------------------------------------------------

TEST(gate_starts_at_high_mark_and_stops_at_low_mark) {
  PressureGate g(85, 75);
  CHECK(!g.update(80));
  CHECK(g.update(85));
  CHECK(g.update(78));   // between marks after starting: keep trimming
  CHECK(!g.update(75));
  CHECK(!g.update(80));  // between marks after stopping: stay quiet
}

// ---- ActivityTracker ------------------------------------------------------

TEST(tracker_new_process_counts_as_just_active) {
  ActivityTracker t(2.0);
  t.observe({proc(10, "slack", 300, 1000)}, 5.0);
  CHECK_EQ(t.idle_seconds(10, 5.0), 0.0);
}

TEST(tracker_counts_idle_time_while_cpu_time_is_flat) {
  ActivityTracker t(2.0);
  t.observe({proc(10, "slack", 300, 1000)}, 0.0);
  t.observe({proc(10, "slack", 300, 1000)}, 30.0);
  CHECK_EQ(t.idle_seconds(10, 30.0), 30.0);
}

TEST(tracker_resets_idle_time_when_cpu_use_passes_threshold) {
  ActivityTracker t(2.0);
  t.observe({proc(10, "slack", 300, 1000)}, 0.0);
  t.observe({proc(10, "slack", 300, 1000)}, 20.0);
  // 100 ms of CPU in 2 s = 5% of a core: active.
  t.observe({proc(10, "slack", 300, 1100)}, 22.0);
  CHECK_EQ(t.idle_seconds(10, 25.0), 3.0);
}

TEST(tracker_ignores_cpu_use_below_threshold) {
  ActivityTracker t(2.0);
  t.observe({proc(10, "slack", 300, 1000)}, 0.0);
  t.observe({proc(10, "slack", 300, 1000)}, 20.0);
  // 20 ms of CPU in 2 s = 1% of a core: still idle.
  t.observe({proc(10, "slack", 300, 1020)}, 22.0);
  CHECK_EQ(t.idle_seconds(10, 22.0), 22.0);
}

TEST(tracker_treats_reused_pid_as_new_process) {
  ActivityTracker t(2.0);
  t.observe({proc(10, "slack", 300, 1000)}, 0.0);
  t.observe({proc(10, "slack", 300, 1000)}, 30.0);
  t.observe({proc(10, "zoom", 300, 1000)}, 31.0);
  CHECK_EQ(t.idle_seconds(10, 31.0), 0.0);
}

TEST(tracker_forgets_processes_that_exited) {
  ActivityTracker t(2.0);
  t.observe({proc(10, "slack", 300, 1000)}, 0.0);
  t.observe({}, 30.0);
  t.observe({proc(10, "slack", 300, 1000)}, 60.0);
  CHECK_EQ(t.idle_seconds(10, 60.0), 0.0);
}

// ---- classify -------------------------------------------------------------

namespace {

// A tracker in which every listed pid has been idle for idle_for seconds.
ActivityTracker idle_tracker(const std::vector<ProcessInfo>& procs,
                             double idle_for, double now) {
  ActivityTracker t(2.0);
  t.observe(procs, now - idle_for);
  t.observe(procs, now);
  return t;
}

}  // namespace

TEST(classify_idle_background_app_is_candidate) {
  const auto p = proc(100, "slack", 400);
  const auto t = idle_tracker({p}, 60, 1000);
  SelectionContext ctx;
  ctx.now_s = 1000;
  ctx.tracker = &t;
  CHECK(classify(p, test_config(), ctx) == Verdict::Candidate);
}

TEST(classify_never_picks_self_or_foreground) {
  SelectionContext ctx;
  ctx.self_pid = 50;
  ctx.foreground_pid = 60;
  CHECK(classify(proc(50, "autoswap", 400), test_config(), ctx) == Verdict::Self);
  CHECK(classify(proc(60, "game", 4000), test_config(), ctx) ==
        Verdict::Foreground);
}

TEST(classify_protects_os_processes) {
  SelectionContext ctx;
  CHECK(classify(proc(700, "dwm.exe", 400), test_config(), ctx) ==
        Verdict::System);
  CHECK(classify(proc(300, "WindowServer", 900), test_config(), ctx) ==
        Verdict::System);
  CHECK(classify(proc(1, "init", 400), test_config(), ctx) == Verdict::System);
}

TEST(classify_protects_user_listed_names) {
  Config c = test_config();
  c.protected_names = {"discord"};
  SelectionContext ctx;
  CHECK(classify(proc(100, "Discord.exe", 400), c, ctx) == Verdict::Protected);
}

TEST(classify_skips_small_processes) {
  SelectionContext ctx;
  CHECK(classify(proc(100, "helper", 10), test_config(), ctx) ==
        Verdict::TooSmall);
}

TEST(classify_skips_recently_active_apps) {
  const auto p = proc(100, "slack", 400);
  const auto t = idle_tracker({p}, 10, 1000);  // idle 10 s, needs 30 s
  SelectionContext ctx;
  ctx.now_s = 1000;
  ctx.tracker = &t;
  CHECK(classify(p, test_config(), ctx) == Verdict::RecentlyActive);
}

TEST(classify_waits_for_cooldown_before_trimming_again) {
  std::unordered_map<int, double> last = {{100, 950.0}};
  SelectionContext ctx;
  ctx.now_s = 1000;  // trimmed 50 s ago, cooldown is 120 s
  ctx.last_trim_s = &last;
  CHECK(classify(proc(100, "slack", 400), test_config(), ctx) ==
        Verdict::CoolingDown);
  ctx.now_s = 1100;  // 150 s later
  CHECK(classify(proc(100, "slack", 400), test_config(), ctx) ==
        Verdict::Candidate);
}

// ---- select_victims -------------------------------------------------------

TEST(select_picks_largest_first_until_enough_is_freed) {
  const std::vector<ProcessInfo> procs = {
      proc(1001, "a", 200), proc(1002, "b", 800), proc(1003, "c", 500)};
  SelectionContext ctx;
  const auto v = select_victims(procs, test_config(), ctx, 1000 * kMiB);
  CHECK_EQ(v.size(), std::size_t{2});
  if (v.size() == 2) {
    CHECK_EQ(v[0].pid, 1002);
    CHECK_EQ(v[1].pid, 1003);
  }
}

TEST(select_respects_max_per_cycle) {
  Config c = test_config();
  c.max_per_cycle = 2;
  const std::vector<ProcessInfo> procs = {
      proc(1001, "a", 200), proc(1002, "b", 800), proc(1003, "c", 500)};
  SelectionContext ctx;
  CHECK_EQ(select_victims(procs, c, ctx, 100 * kGiB).size(), std::size_t{2});
}

TEST(select_returns_nothing_when_nothing_is_needed) {
  const std::vector<ProcessInfo> procs = {proc(1001, "a", 200)};
  SelectionContext ctx;
  CHECK(select_victims(procs, test_config(), ctx, 0).empty());
}

TEST(select_skips_protected_even_when_largest) {
  const std::vector<ProcessInfo> procs = {proc(1001, "game", 6000),
                                          proc(1002, "chrome", 900)};
  SelectionContext ctx;
  ctx.foreground_pid = 1001;
  const auto v = select_victims(procs, test_config(), ctx, 10 * kGiB);
  CHECK_EQ(v.size(), std::size_t{1});
  if (!v.empty()) CHECK_EQ(v[0].pid, 1002);
}

TEST(activity_reports_cpu_percent_between_scans) {
  ActivityTracker t(2.0);
  ProcessInfo p;
  p.pid = 5;
  p.name = "x";
  p.cpu_time_ms = 1000;
  t.observe({p}, 0);
  p.cpu_time_ms = 1500;  // 500 ms over 2 s = 25%
  t.observe({p}, 2);
  CHECK(t.cpu_percent(5) > 24.9 && t.cpu_percent(5) < 25.1);
  CHECK_EQ(t.cpu_percent(99), 0.0);
}
