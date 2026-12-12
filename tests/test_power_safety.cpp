// Regression tests from the final review: every way a change could outlive
// its reason, reach the wrong process, or be retried forever.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "autoswap/group.h"
#include "autoswap/linux_parse.h"
#include "autoswap/power_manager.h"
#include "autoswap/state.h"
#include "autoswap/win_parse.h"
#include "check.h"
#include "fake_platform.h"

using namespace autoswap;

namespace {

ProcessInfo sapp(int pid, const char* name, int ppid = 1) {
  ProcessInfo p = proc(pid, name, 100);
  p.ppid = ppid;
  return p;
}

void sstep(FakePlatform& f, ActivityTracker& a, double now, const std::map<int, double>& cpu) {
  for (auto& p : f.procs) {
    const auto it = cpu.find(p.pid);
    if (it != cpu.end()) p.cpu_time_ms += static_cast<std::uint64_t>(it->second * 20);
  }
  f.cpu.busy += 10;
  f.cpu.total += 1000;
  a.observe(f.procs, now);
}

int scount(const std::vector<Change>& v, int pid, ChangeKind k) {
  return static_cast<int>(std::count_if(v.begin(), v.end(), [&](const Change& c) {
    return c.pid == pid && c.kind == k;
  }));
}

std::string tmp_path(const char* leaf) {
  return (std::filesystem::temp_directory_path() / leaf).string();
}

}  // namespace

TEST(safety_boost_refusal_is_not_retried) {
  FakePlatform f;
  f.support_everything();
  f.fg = 200;
  f.procs = {sapp(200, "game"), sapp(300, "chrome")};
  f.refuse = {200};
  Config cfg;
  cfg.always = true;
  ActivityTracker a{2.0};
  PowerManager m(f, cfg, nullptr);
  int failures = 0;
  for (double t = 0; t <= 10; t += 2) {
    sstep(f, a, t, {{300, 10}});
    for (const auto& e : m.scan(f.procs, a, t).events) {
      if (e.process.pid == 200 && !e.ok) ++failures;
    }
  }
  CHECK_EQ(failures, 1);
}

TEST(safety_freeze_refusal_keeps_eco) {
  FakePlatform f;
  f.support_everything();
  f.fg = 200;
  f.procs = {sapp(200, "game"), sapp(300, "make")};
  Config cfg;
  cfg.always = true;
  cfg.freeze = true;
  cfg.freeze_after_s = 10;
  ActivityTracker a{2.0};
  PowerManager m(f, cfg, nullptr);
  sstep(f, a, 0, {});
  sstep(f, a, 2, {{300, 50}});
  m.scan(f.procs, a, 2);
  CHECK_EQ(scount(m.changes(), 300, ChangeKind::Eco), 1);
  f.refuse = {300};  // freeze is refused (no own scope on Linux)
  for (double t = 4; t <= 20; t += 2) {
    sstep(f, a, t, {});
    m.scan(f.procs, a, t);
  }
  CHECK_EQ(scount(m.changes(), 300, ChangeKind::Eco), 1);
  CHECK_EQ(scount(f.restored, 300, ChangeKind::Eco), 0);
}

TEST(safety_switching_to_child_restores_slowed_parent) {
  FakePlatform f;
  f.support_everything();
  f.fg = 500;  // user in a browser
  f.procs = {sapp(150, "steam"), sapp(200, "game", 150), sapp(500, "firefox")};
  Config cfg;
  cfg.always = true;
  cfg.freeze = true;
  cfg.freeze_after_s = 10;
  ActivityTracker a{2.0};
  PowerManager m(f, cfg, nullptr);
  sstep(f, a, 0, {});
  sstep(f, a, 12, {{200, 50}});
  m.scan(f.procs, a, 12);
  CHECK_EQ(scount(m.changes(), 150, ChangeKind::Freeze), 1);
  m.foreground_tick(200, 12.25);  // the user switches to the game
  CHECK_EQ(scount(m.changes(), 150, ChangeKind::Freeze), 0);
  CHECK_EQ(scount(f.restored, 150, ChangeKind::Freeze), 1);
}

TEST(safety_tick_skips_reused_pid) {
  FakePlatform f;
  f.support_everything();
  f.fg = 200;
  f.procs = {sapp(200, "game"), sapp(300, "chrome")};
  Config cfg;
  cfg.always = true;
  ActivityTracker a{2.0};
  PowerManager m(f, cfg, nullptr);
  sstep(f, a, 0, {});
  sstep(f, a, 2, {{300, 10}});
  m.scan(f.procs, a, 2);
  f.procs[1].start_time = 9999;  // 300 exited; a new app got the pid
  f.procs[1].name = "newapp";
  m.foreground_tick(300, 2.25);
  CHECK_EQ(scount(f.restored, 300, ChangeKind::Eco), 0);
}

TEST(safety_restore_all_skips_reused_pid) {
  FakePlatform f;
  f.support_everything();
  f.fg = 200;
  f.procs = {sapp(200, "game"), sapp(300, "chrome")};
  Config cfg;
  cfg.always = true;
  ActivityTracker a{2.0};
  PowerManager m(f, cfg, nullptr);
  sstep(f, a, 0, {});
  sstep(f, a, 2, {{300, 10}});
  m.scan(f.procs, a, 2);
  f.procs[1].start_time = 9999;
  m.restore_all("stopping");
  CHECK_EQ(scount(f.restored, 300, ChangeKind::Eco), 0);
  CHECK(m.changes().empty());
}

TEST(safety_busy_keeps_whole_app_at_full_speed) {
  FakePlatform f;
  f.support_everything();
  f.fg = 200;
  f.procs = {sapp(200, "game"), sapp(300, "chrome"), sapp(301, "chrome audio", 300),
             sapp(302, "chrome renderer", 300)};
  f.busy = {301};  // a background browser on a call
  Config cfg;
  cfg.always = true;
  ActivityTracker a{2.0};
  PowerManager m(f, cfg, nullptr);
  sstep(f, a, 0, {});
  sstep(f, a, 2, {{300, 10}, {301, 10}, {302, 30}});
  m.scan(f.procs, a, 2);
  for (int pid : {300, 301, 302}) CHECK_EQ(scount(m.changes(), pid, ChangeKind::Eco), 0);
}

TEST(safety_children_born_while_slowed_are_restored) {
  FakePlatform f;
  f.support_everything();
  f.fg = 200;
  f.now = 5000;
  f.procs = {sapp(200, "game"), sapp(300, "ide")};
  Config cfg;
  cfg.always = true;
  ActivityTracker a{2.0};
  PowerManager m(f, cfg, nullptr);
  sstep(f, a, 0, {});
  sstep(f, a, 2, {{300, 10}});
  m.scan(f.procs, a, 2);
  CHECK_EQ(scount(f.applied, 300, ChangeKind::Eco), 1);
  // The slowed app starts a helper: it inherits the slowdown from the OS.
  ProcessInfo child = sapp(310, "helper", 300);
  child.start_time = 6000;  // after eco was applied
  ProcessInfo old_child = sapp(320, "older", 300);
  old_child.start_time = 100;  // before: not inherited
  f.procs.push_back(child);
  f.procs.push_back(old_child);
  sstep(f, a, 4, {{300, 10}});
  m.scan(f.procs, a, 4);
  CHECK_EQ(scount(m.changes(), 310, ChangeKind::Eco), 1);
  CHECK_EQ(scount(f.applied, 310, ChangeKind::Eco), 0);  // recorded, not re-applied
  CHECK_EQ(scount(m.changes(), 320, ChangeKind::Eco), 0);
  // The parent exits; the child must still be put back when autoswap stops.
  f.procs.erase(f.procs.begin() + 1);
  sstep(f, a, 6, {});
  m.scan(f.procs, a, 6);
  m.restore_all("stopping");
  CHECK_EQ(scount(f.restored, 310, ChangeKind::Eco), 1);
}

TEST(safety_scope_change_is_undone_after_its_process_exits) {
  FakePlatform f;
  f.support_everything();
  f.fg = 200;
  f.scope_undo = true;  // this platform's changes live on a scope, not the pid
  f.procs = {sapp(200, "game"), sapp(300, "chrome")};
  Config cfg;
  cfg.always = true;
  ActivityTracker a{2.0};
  PowerManager m(f, cfg, nullptr);
  sstep(f, a, 0, {});
  sstep(f, a, 2, {{300, 10}});
  m.scan(f.procs, a, 2);
  f.procs.erase(f.procs.begin() + 1);  // the scope's first process exits
  sstep(f, a, 4, {});
  m.scan(f.procs, a, 4);
  CHECK_EQ(scount(f.restored, 300, ChangeKind::Eco), 1);
}

TEST(safety_only_one_instance_runs) {
  const std::string path = tmp_path("autoswap-test-lock.state");
  InstanceLock a(path), b(path);
  CHECK(a.acquire());
  CHECK(!b.acquire());
  a.release();
  CHECK(b.acquire());
}

#if !defined(_WIN32)
TEST(safety_state_file_never_follows_links) {
  const std::string path = tmp_path("autoswap-test-link.state");
  const std::string target = tmp_path("autoswap-test-link-target.txt");
  std::filesystem::remove(path);
  { std::ofstream(target) << "precious"; }
  std::filesystem::create_symlink(target, path);
  StateStore store(path);
  CHECK(store.load().empty());
  Change c;
  c.pid = 1;
  c.name = "x";
  store.save({c});
  std::ifstream in(target);
  std::string text;
  std::getline(in, text);
  CHECK_EQ(text, std::string("precious"));
  std::filesystem::remove(path);
  std::filesystem::remove(target);
}
#endif

TEST(safety_state_records_when_a_change_was_applied) {
  Change c;
  c.pid = 300;
  c.start_time = 7;
  c.applied_stamp = 4242;
  c.name = "chrome";
  c.undo = "u";
  const auto out = parse_changes(serialize_changes({c}));
  CHECK_EQ(out.size(), std::size_t{1});
  if (!out.empty()) CHECK_EQ(out[0].applied_stamp, std::uint64_t{4242});
}

TEST(safety_activity_forgets_reused_pid_with_same_name) {
  ActivityTracker t(2.0);
  ProcessInfo p;
  p.pid = 300;
  p.name = "chrome";
  p.start_time = 1;
  t.observe({p}, 0);
  t.observe({p}, 100);
  CHECK(t.idle_seconds(300, 100) >= 100);
  p.start_time = 2;  // new process, same name, same pid
  t.observe({p}, 101);
  CHECK(t.idle_seconds(300, 101) < 1);
}

TEST(safety_app_family_reaches_siblings) {
  const std::vector<ProcessInfo> procs = {sapp(300, "chrome"), sapp(301, "audio", 300),
                                          sapp(302, "renderer", 300), sapp(400, "other")};
  const auto fam = app_family(procs, 301);
  CHECK(fam.count(300) && fam.count(301) && fam.count(302));
  CHECK(!fam.count(400));
}

TEST(safety_linux_restore_only_touches_the_users_app_scopes) {
  const std::string ok =
      "/user.slice/user-1000.slice/user@1000.service/app.slice/app-firefox-42.scope";
  CHECK(user_app_scope(ok, 1000));
  CHECK(!user_app_scope(ok, 1001));
  CHECK(!user_app_scope("/system.slice", 1000));
  CHECK(!user_app_scope("/user.slice/user-1000.slice/user@1000.service/app.slice/"
                        "app-x.scope/../../../system.slice",
                        1000));
  CHECK(!user_app_scope("/user.slice/user-1000.slice/session-2.scope", 1000));
  CHECK(safe_ioprio((2 << 13) | 7));
  CHECK(safe_ioprio(0));
  CHECK(!safe_ioprio((1 << 13) | 0));  // real-time I/O class
}

TEST(safety_windows_restore_never_sets_high_or_realtime) {
  CHECK(allowed_priority_class(0x20));     // NORMAL
  CHECK(allowed_priority_class(0x4000));   // BELOW_NORMAL
  CHECK(allowed_priority_class(0x40));     // IDLE
  CHECK(allowed_priority_class(0x8000));   // ABOVE_NORMAL
  CHECK(!allowed_priority_class(0x80));    // HIGH
  CHECK(!allowed_priority_class(0x100));   // REALTIME
}
