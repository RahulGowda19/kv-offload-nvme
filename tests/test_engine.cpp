#include <string>
#include <vector>

#include "autoswap/engine.h"
#include "check.h"
#include "fake_platform.h"

using namespace autoswap;

namespace {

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
