#include <algorithm>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "autoswap/power_manager.h"
#include "autoswap/state.h"
#include "check.h"
#include "fake_platform.h"

using namespace autoswap;

namespace {

ProcessInfo app(int pid, const char* name, int ppid = 1) {
  ProcessInfo p = proc(pid, name, 100);
  p.ppid = ppid;
  return p;
}

// Moves time to `now`; each pid in `cpu` used that percent of one core
// over the last 2 seconds. The whole machine stays calm (1% busy).
void step(FakePlatform& f, ActivityTracker& a, double now,
          const std::map<int, double>& cpu) {
  for (auto& p : f.procs) {
    const auto it = cpu.find(p.pid);
    if (it != cpu.end()) p.cpu_time_ms += static_cast<std::uint64_t>(it->second * 20);
  }
  f.cpu.busy += 10;
  f.cpu.total += 1000;
  a.observe(f.procs, now);
}

int count(const std::vector<Change>& v, int pid, ChangeKind k) {
  return static_cast<int>(std::count_if(v.begin(), v.end(), [&](const Change& c) {
    return c.pid == pid && c.kind == k;
  }));
}

struct Rig {
  FakePlatform f;
  Config cfg;
  ActivityTracker a{2.0};
  Rig() {
    f.support_everything();
    f.fg = 200;
    f.procs = {app(200, "game"), app(300, "chrome"), app(400, "notes")};
    cfg.always = true;
  }
};

}  // namespace

TEST(power_does_nothing_while_gate_closed) {
  Rig r;
  r.cfg.always = false;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  m.scan(r.f.procs, r.a, 0);
  step(r.f, r.a, 2, {{300, 10}});
  const auto rep = m.scan(r.f.procs, r.a, 2);
  CHECK(!rep.gate_open);
  CHECK_EQ(rep.gate_reason, std::string("calm"));
  CHECK(r.f.applied.empty());
}

TEST(power_ecos_cpu_using_background_app_when_gate_open) {
  Rig r;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 10}});
  const auto rep = m.scan(r.f.procs, r.a, 2);
  CHECK(rep.gate_open);
  CHECK(rep.foreground_known);
  CHECK_EQ(r.f.applied.size(), std::size_t{2});
  CHECK_EQ(count(r.f.applied, 300, ChangeKind::Eco), 1);
  CHECK_EQ(count(r.f.applied, 200, ChangeKind::Boost), 1);
  CHECK_EQ(count(r.f.applied, 400, ChangeKind::Eco), 0);
}

TEST(power_never_slows_foreground_helpers) {
  Rig r;
  r.f.procs = {app(200, "chrome"), app(201, "chrome helper", 200),
               app(300, "chrome")};
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{200, 10}, {201, 10}, {300, 10}});
  m.scan(r.f.procs, r.a, 2);
  for (int pid : {200, 201, 300}) CHECK_EQ(count(r.f.applied, pid, ChangeKind::Eco), 0);
}

TEST(power_foreground_tick_restores_app_within_tick) {
  Rig r;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 10}});
  m.scan(r.f.procs, r.a, 2);
  m.foreground_tick(300, 2.25);
  CHECK_EQ(count(r.f.restored, 300, ChangeKind::Eco), 1);
  CHECK_EQ(count(r.f.restored, 200, ChangeKind::Boost), 1);
  CHECK_EQ(count(r.f.applied, 300, ChangeKind::Boost), 1);
  CHECK(m.foreground_tick(300, 2.5).empty());  // same app: nothing to do
}

TEST(power_unknown_foreground_restores_everything) {
  Rig r;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 10}});
  m.scan(r.f.procs, r.a, 2);
  r.f.fg = kForegroundUnknown;
  step(r.f, r.a, 4, {{300, 10}});
  const auto rep = m.scan(r.f.procs, r.a, 4);
  CHECK(!rep.foreground_known);
  CHECK(m.changes().empty());
  CHECK_EQ(count(r.f.restored, 300, ChangeKind::Eco), 1);
  CHECK_EQ(count(r.f.restored, 200, ChangeKind::Boost), 1);
}

TEST(power_ghost_foreground_thaws_frozen) {
  Rig r;
  r.cfg.freeze = true;
  r.cfg.freeze_after_s = 10;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 12, {});
  m.scan(r.f.procs, r.a, 12);
  CHECK_EQ(count(r.f.applied, 400, ChangeKind::Freeze), 1);
  m.foreground_tick(kForegroundGhost, 12.25);
  CHECK_EQ(count(r.f.restored, 400, ChangeKind::Freeze), 1);
}

TEST(power_gate_close_restores_everything) {
  Rig r;
  r.cfg.always = false;
  r.f.source = PowerSource::Battery;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 10}});
  const auto open = m.scan(r.f.procs, r.a, 2);
  CHECK(open.gate_open);
  CHECK_EQ(open.gate_reason, std::string("on battery"));
  CHECK_EQ(count(r.f.applied, 300, ChangeKind::Eco), 1);
  r.f.source = PowerSource::Charger;
  for (double t = 4; t <= 40; t += 2) {
    step(r.f, r.a, t, {{300, 10}});
    m.scan(r.f.procs, r.a, t);
  }
  CHECK(m.changes().empty());
  CHECK_EQ(count(r.f.restored, 300, ChangeKind::Eco), 1);
}

TEST(power_hot_adds_eco_hot_and_warm_lowers_trigger) {
  Rig r;
  r.f.heat = HeatLevel::Hot;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 1}});  // 1%: below the normal 2% trigger
  m.scan(r.f.procs, r.a, 2);
  CHECK_EQ(count(r.f.applied, 300, ChangeKind::Eco), 1);
  CHECK_EQ(count(r.f.applied, 300, ChangeKind::EcoHot), 1);
  r.f.heat = HeatLevel::Normal;
  for (double t = 4; t <= 40; t += 2) {
    step(r.f, r.a, t, {{300, 1}});
    m.scan(r.f.procs, r.a, t);
  }
  CHECK_EQ(count(r.f.restored, 300, ChangeKind::EcoHot), 1);
  CHECK_EQ(count(r.f.restored, 300, ChangeKind::Eco), 0);
  CHECK_EQ(count(m.changes(), 300, ChangeKind::Eco), 1);
}

TEST(power_busy_app_is_restored_and_skipped) {
  Rig r;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 10}});
  m.scan(r.f.procs, r.a, 2);
  r.f.busy = {300};
  step(r.f, r.a, 4, {{300, 10}});
  m.scan(r.f.procs, r.a, 4);
  CHECK_EQ(count(r.f.restored, 300, ChangeKind::Eco), 1);
  r.f.busy = {};
  step(r.f, r.a, 6, {{300, 10}});
  m.scan(r.f.procs, r.a, 6);
  CHECK_EQ(count(r.f.applied, 300, ChangeKind::Eco), 1);  // not re-applied
}

TEST(power_freeze_waits_for_freeze_after) {
  Rig r;
  r.cfg.freeze = true;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  m.scan(r.f.procs, r.a, 0);
  step(r.f, r.a, 599, {});
  m.scan(r.f.procs, r.a, 599);
  CHECK_EQ(count(r.f.applied, 400, ChangeKind::Freeze), 0);
  step(r.f, r.a, 601, {});
  m.scan(r.f.procs, r.a, 601);
  CHECK_EQ(count(r.f.applied, 400, ChangeKind::Freeze), 1);
}

TEST(power_freeze_skips_ancestors_of_foreground_and_self) {
  Rig r;
  r.cfg.freeze = true;
  r.cfg.freeze_after_s = 10;
  r.f.self = 500;
  r.f.procs = {app(150, "steam"), app(200, "game", 150), app(160, "terminal"),
               app(500, "autoswap", 160), app(400, "notes")};
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 12, {});
  m.scan(r.f.procs, r.a, 12);
  CHECK_EQ(count(r.f.applied, 400, ChangeKind::Freeze), 1);
  CHECK_EQ(count(r.f.applied, 150, ChangeKind::Freeze), 0);
  CHECK_EQ(count(r.f.applied, 160, ChangeKind::Freeze), 0);
  CHECK_EQ(count(r.f.applied, 500, ChangeKind::Freeze), 0);
}

TEST(power_refused_process_is_not_retried) {
  Rig r;
  r.f.refuse = {300};
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 10}});
  const auto first = m.scan(r.f.procs, r.a, 2);
  const auto failed = std::count_if(first.events.begin(), first.events.end(),
                                    [](const PowerEvent& e) {
                                      return e.process.pid == 300 && !e.ok;
                                    });
  CHECK_EQ(failed, 1);
  step(r.f, r.a, 4, {{300, 10}});
  const auto second = m.scan(r.f.procs, r.a, 4);
  CHECK(std::none_of(second.events.begin(), second.events.end(),
                     [](const PowerEvent& e) { return e.process.pid == 300; }));
}

TEST(power_drops_changes_of_exited_or_reused_pids) {
  Rig r;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 10}});
  m.scan(r.f.procs, r.a, 2);
  CHECK_EQ(count(m.changes(), 300, ChangeKind::Eco), 1);
  r.f.procs[1].start_time = 9999;  // pid 300 now belongs to a new app
  r.f.procs[1].name = "newapp";
  step(r.f, r.a, 4, {});
  m.scan(r.f.procs, r.a, 4);
  CHECK_EQ(count(m.changes(), 300, ChangeKind::Eco), 0);
  CHECK_EQ(count(r.f.restored, 300, ChangeKind::Eco), 0);
}

TEST(power_dry_run_reports_without_applying) {
  Rig r;
  r.cfg.dry_run = true;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 10}});
  const auto first = m.scan(r.f.procs, r.a, 2);
  CHECK(r.f.applied.empty());
  CHECK(std::any_of(first.events.begin(), first.events.end(), [](const PowerEvent& e) {
    return e.process.pid == 300 && e.kind == ChangeKind::Eco && e.dry_run;
  }));
  step(r.f, r.a, 4, {{300, 10}});
  const auto second = m.scan(r.f.procs, r.a, 4);
  CHECK(std::none_of(second.events.begin(), second.events.end(),
                     [](const PowerEvent& e) { return e.process.pid == 300; }));
}

TEST(power_protected_app_is_boosted_but_never_slowed) {
  Rig r;
  r.cfg.protected_names = {"code"};
  r.f.procs = {app(200, "code"), app(300, "chrome")};
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{200, 10}});
  m.scan(r.f.procs, r.a, 2);
  CHECK_EQ(count(r.f.applied, 200, ChangeKind::Boost), 1);
  r.f.fg = 300;
  step(r.f, r.a, 4, {{200, 10}});
  m.scan(r.f.procs, r.a, 4);
  CHECK_EQ(count(r.f.applied, 200, ChangeKind::Eco), 0);
  CHECK_EQ(count(r.f.restored, 200, ChangeKind::Boost), 1);
}

TEST(power_not_own_process_untouched) {
  Rig r;
  r.f.procs[1].own = false;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 50}});
  m.scan(r.f.procs, r.a, 2);
  CHECK_EQ(count(r.f.applied, 300, ChangeKind::Eco), 0);
}

TEST(power_saves_state_file) {
  Rig r;
  const std::string path =
      (std::filesystem::temp_directory_path() / "autoswap-test-manager.state").string();
  StateStore store(path);
  store.clear();
  PowerManager m(r.f, r.cfg, &store);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 10}});
  m.scan(r.f.procs, r.a, 2);
  CHECK_EQ(store.load().size(), std::size_t{2});
  m.restore_all();
  CHECK(store.load().empty());
  CHECK(m.changes().empty());
}

TEST(power_features_off_are_not_used) {
  Rig r;
  r.f.features.clear();
  r.f.features[Feature::Foreground] = {true, ""};
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 10}});
  m.scan(r.f.procs, r.a, 2);
  CHECK(r.f.applied.empty());
}

TEST(power_eco_skips_ancestors_of_foreground) {
  Rig r;
  r.f.procs = {app(150, "steam"), app(200, "game", 150), app(300, "chrome")};
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{150, 10}, {300, 10}});
  m.scan(r.f.procs, r.a, 2);
  CHECK_EQ(count(r.f.applied, 150, ChangeKind::Eco), 0);
  CHECK_EQ(count(r.f.applied, 300, ChangeKind::Eco), 1);
}

TEST(power_watches_foreground_only_while_it_matters) {
  Rig r;
  r.cfg.always = false;
  PowerManager m(r.f, r.cfg, nullptr);
  CHECK(!m.needs_foreground_watch());
  r.f.source = PowerSource::Battery;
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 10}});
  m.scan(r.f.procs, r.a, 2);
  CHECK(m.needs_foreground_watch());
  r.f.source = PowerSource::Charger;
  for (double t = 4; t <= 40; t += 2) {
    step(r.f, r.a, t, {});
    m.scan(r.f.procs, r.a, t);
  }
  CHECK(!m.needs_foreground_watch());
}

TEST(power_skips_hot_limit_where_platform_has_none) {
  Rig r;
  r.f.features[Feature::HotLimit] = {false, "already strongest"};
  r.f.heat = HeatLevel::Hot;
  PowerManager m(r.f, r.cfg, nullptr);
  step(r.f, r.a, 0, {});
  step(r.f, r.a, 2, {{300, 10}});
  m.scan(r.f.procs, r.a, 2);
  CHECK_EQ(count(r.f.applied, 300, ChangeKind::Eco), 1);
  CHECK_EQ(count(r.f.applied, 300, ChangeKind::EcoHot), 0);
}
