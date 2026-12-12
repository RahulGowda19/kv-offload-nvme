#include <cmath>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "autoswap/power.h"
#include "check.h"

using namespace autoswap;

namespace {
ProcessInfo pp(int pid, const char* name, std::uint64_t start = 1) {
  ProcessInfo p;
  p.pid = pid;
  p.name = name;
  p.start_time = start;
  p.ppid = 1;
  return p;
}
}  // namespace

TEST(busy_marks_sound_and_lingers_30s) {
  BusyTracker b;
  const std::vector<ProcessInfo> procs = {pp(300, "chrome")};
  b.observe(procs, {300}, 0);
  CHECK(b.busy(300, 29));
  b.observe(procs, {}, 31);
  CHECK(!b.busy(300, 31));
}

TEST(busy_marks_fast_io) {
  BusyTracker b;
  ProcessInfo fast = pp(300, "chrome"), slow = pp(400, "slack");
  b.observe({fast, slow}, {}, 0);
  fast.io_bytes = 3000000;  // 1.5 MB/s over 2 s
  slow.io_bytes = 1000000;  // 0.5 MB/s
  b.observe({fast, slow}, {}, 2);
  CHECK(b.busy(300, 2));
  CHECK(!b.busy(400, 2));
}

TEST(busy_forgets_reused_pid) {
  BusyTracker b;
  b.observe({pp(300, "chrome", 1)}, {300}, 0);
  b.observe({pp(300, "chrome", 2)}, {}, 1);
  CHECK(!b.busy(300, 1));
}

TEST(verdict_order_and_rules) {
  Config cfg;
  cfg.protected_names = {"code"};
  const std::unordered_set<int> group = {200};
  BusyTracker busy;
  busy.observe({pp(900, "zoomish")}, {900}, 0);
  const std::set<std::pair<int, std::uint64_t>> refused = {{800, 1}};
  PowerContext ctx;
  ctx.self_pid = 1;
  ctx.group = &group;
  ctx.busy = &busy;
  ctx.refused = &refused;
  ctx.now_s = 1;

  ProcessInfo other = pp(301, "chrome");
  other.own = false;
  CHECK(power_verdict(pp(1, "autoswap"), cfg, ctx) == PowerVerdict::Self);
  CHECK(power_verdict(pp(55, "autoswap"), cfg, ctx) == PowerVerdict::Self);
  CHECK(power_verdict(pp(200, "game"), cfg, ctx) == PowerVerdict::Foreground);
  CHECK(power_verdict(pp(60, "svchost"), cfg, ctx) == PowerVerdict::System);
  CHECK(power_verdict(other, cfg, ctx) == PowerVerdict::NotOwn);
  CHECK(power_verdict(pp(70, "code"), cfg, ctx) == PowerVerdict::Protected);
  CHECK(power_verdict(pp(71, "spotify"), cfg, ctx) == PowerVerdict::KeepFullSpeed);
  CHECK(power_verdict(pp(72, "com.apple.WebKit.WebContent"), cfg, ctx) ==
        PowerVerdict::KeepFullSpeed);
  CHECK(power_verdict(pp(800, "updater"), cfg, ctx) == PowerVerdict::Refused);
  CHECK(power_verdict(pp(900, "zoomish"), cfg, ctx) == PowerVerdict::Busy);
  CHECK(power_verdict(pp(300, "chrome"), cfg, ctx) == PowerVerdict::Eligible);
  CHECK_EQ(std::string(power_verdict_label(PowerVerdict::Busy)),
           std::string("busy (sound, camera or download)"));
}

TEST(verdict_os_components_are_system) {
  Config cfg;
  PowerContext ctx;
  ProcessInfo p = pp(590, "tccd");
  p.os_process = true;
  CHECK(power_verdict(p, cfg, ctx) == PowerVerdict::System);
}

TEST(whole_machine_watts_adds_battery_share) {
  // Charger maxed out at 64.6 W while the battery also supplies 1.88 A at 11.1 V.
  CHECK(std::abs(whole_machine_watts(64600, 11100, -1882) - 85.49) < 0.05);
  // Charging: part of the charger's power goes into the battery, not the machine.
  CHECK(std::abs(whole_machine_watts(60000, 12000, 1000) - 48.0) < 0.05);
  // Battery only, no charger telemetry.
  CHECK(std::abs(whole_machine_watts(0, 11000, -2000) - 22.0) < 0.05);
  CHECK(whole_machine_watts(0, 0, 0) < 0);  // nothing to read
  // Out-of-step samples (charging more than the charger gives): no reading.
  CHECK(whole_machine_watts(36000, 12000, 3000) < 0);  // exactly 0 W
  CHECK(whole_machine_watts(30000, 12000, 3000) < 0);
}
