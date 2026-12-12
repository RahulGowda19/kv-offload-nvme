#include <string>
#include <vector>

#include "autoswap/engine.h"
#include "check.h"

using namespace autoswap;

namespace {

// Stands in for the OS: memory and processes are set by the test, and trim
// calls are recorded instead of touching real processes.
class FakePlatform : public Platform {
 public:
  MemoryStatus mem;
  std::vector<ProcessInfo> procs;
  int fg = -1;
  int self = 1;
  bool supports_trim = true;
  std::vector<int> trimmed;

  std::string name() const override { return "fake"; }
  bool can_trim() const override { return supports_trim; }
  std::string trim_note() const override { return "fake"; }
  MemoryStatus memory_status() override { return mem; }
  std::vector<ProcessInfo> list_processes() override { return procs; }
  int foreground_pid() override { return fg; }
  int self_pid() override { return self; }
  TrimResult trim(int pid) override {
    trimmed.push_back(pid);
    TrimResult r;
    r.ok = true;
    for (const auto& p : procs) {
      if (p.pid == pid) r.bytes_before = p.rss_bytes;
    }
    r.bytes_after = r.bytes_before / 10;
    return r;
  }
  void lower_own_priority() override {}
  SystemReport system_report() override { return {}; }
};

ProcessInfo proc(int pid, const char* name, std::uint64_t rss_mb) {
  ProcessInfo p;
  p.pid = pid;
  p.name = name;
  p.rss_bytes = rss_mb * kMiB;
  p.cpu_time_ms = 5000;  // flat between checks = idle
  return p;
}

MemoryStatus ram_used_percent(double percent) {
  MemoryStatus m;
  m.total_bytes = 16 * kGiB;
  m.available_bytes = static_cast<std::uint64_t>(
      static_cast<double>(m.total_bytes) * (100.0 - percent) / 100.0);
  m.swap_total_bytes = 8 * kGiB;
  return m;
}

Config engine_config() {
  Config c;
  c.high_percent = 85;
  c.low_percent = 75;
  c.idle_s = 30;
  c.cooldown_s = 120;
  c.max_per_cycle = 2;
  c.min_rss_bytes = 50 * kMiB;
  return c;
}

// Game in front, two idle background apps.
FakePlatform busy_machine(double ram_percent) {
  FakePlatform f;
  f.mem = ram_used_percent(ram_percent);
  f.procs = {proc(200, "game", 6000), proc(300, "chrome", 1500),
             proc(400, "slack", 600)};
  f.fg = 200;
  return f;
}

}  // namespace

TEST(engine_does_nothing_below_high_mark) {
  FakePlatform f = busy_machine(70);
  Engine e(f, engine_config());
  e.run_cycle(0);
  const auto r = e.run_cycle(60);
  CHECK(!r.trimming);
  CHECK(f.trimmed.empty());
}

TEST(engine_waits_until_apps_have_been_idle) {
  FakePlatform f = busy_machine(90);
  Engine e(f, engine_config());
  const auto r = e.run_cycle(0);  // first look: idle time unknown yet
  CHECK(r.trimming);
  CHECK(f.trimmed.empty());
}

TEST(engine_trims_idle_background_apps_not_the_game) {
  FakePlatform f = busy_machine(90);
  Engine e(f, engine_config());
  e.run_cycle(0);
  const auto r = e.run_cycle(60);
  // 90% -> 75% of 16 GiB = 2.4 GiB needed: chrome (1.5) + slack (0.6), both.
  CHECK_EQ(f.trimmed.size(), std::size_t{2});
  if (f.trimmed.size() == 2) {
    CHECK_EQ(f.trimmed[0], 300);
    CHECK_EQ(f.trimmed[1], 400);
  }
  CHECK_EQ(r.actions.size(), std::size_t{2});
  CHECK(r.bytes_needed > 2 * kGiB);
}

TEST(engine_does_not_trim_same_app_again_during_cooldown) {
  FakePlatform f = busy_machine(90);
  Engine e(f, engine_config());
  e.run_cycle(0);
  e.run_cycle(60);
  f.trimmed.clear();
  e.run_cycle(62);  // still under pressure, but both apps were just trimmed
  CHECK(f.trimmed.empty());
}

TEST(engine_dry_run_reports_without_trimming) {
  FakePlatform f = busy_machine(90);
  Config c = engine_config();
  c.dry_run = true;
  Engine e(f, c);
  e.run_cycle(0);
  const auto r = e.run_cycle(60);
  CHECK(f.trimmed.empty());
  CHECK_EQ(r.actions.size(), std::size_t{2});
  if (!r.actions.empty()) CHECK(r.actions[0].dry_run);
}

TEST(engine_monitor_only_platform_never_trims) {
  FakePlatform f = busy_machine(90);
  f.supports_trim = false;
  Engine e(f, engine_config());
  e.run_cycle(0);
  const auto r = e.run_cycle(60);
  CHECK(f.trimmed.empty());
  CHECK(r.actions.empty());
  CHECK(!r.trim_supported);
  CHECK(r.trimming);
}

TEST(engine_reports_when_pressure_starts_and_ends) {
  FakePlatform f = busy_machine(70);
  Engine e(f, engine_config());
  CHECK(!e.run_cycle(0).state_changed);
  f.mem = ram_used_percent(90);
  CHECK(e.run_cycle(2).state_changed);
  CHECK(!e.run_cycle(4).state_changed);
  f.mem = ram_used_percent(70);
  CHECK(e.run_cycle(6).state_changed);
}
