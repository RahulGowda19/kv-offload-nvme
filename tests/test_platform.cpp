// Runs against the real OS backend of whatever machine builds the tests.

#include <algorithm>

#include "autoswap/platform.h"
#include "check.h"

using namespace autoswap;

TEST(platform_reads_real_memory_numbers) {
  auto p = make_platform();
  const auto m = p->memory_status();
  CHECK(m.total_bytes > 256 * kMiB);
  CHECK(m.available_bytes <= m.total_bytes);
  CHECK(m.swap_used_bytes <= m.swap_total_bytes);
}

TEST(platform_describes_this_machine) {
  auto p = make_platform();
  const auto s = p->system_report();
  CHECK(!s.os.empty());
  CHECK(!s.os_version.empty());
  CHECK(!s.arch.empty());
  CHECK(s.cpu_count > 0);
  CHECK(s.memory.total_bytes > 256 * kMiB);
  CHECK_EQ(s.can_trim, p->can_trim());
}

TEST(platform_lists_its_own_process) {
  auto p = make_platform();
  const int self = p->self_pid();
  const auto procs = p->list_processes();
  CHECK(procs.size() > 1);
  const auto it = std::find_if(procs.begin(), procs.end(),
                               [&](const ProcessInfo& x) { return x.pid == self; });
  CHECK(it != procs.end());
  if (it != procs.end()) {
    CHECK(!it->name.empty());
    CHECK(it->rss_bytes > 0);
  }
}

TEST(platform_sees_its_own_cpu_time_grow) {
  auto p = make_platform();
  const int self = p->self_pid();
  auto cpu_of_self = [&] {
    for (const auto& x : p->list_processes()) {
      if (x.pid == self) return x.cpu_time_ms;
    }
    return std::uint64_t{0};
  };
  const auto before = cpu_of_self();
  volatile std::uint64_t sink = 0;
  for (std::uint64_t i = 0; i < 400000000ull; ++i) sink = sink + i;
  CHECK(cpu_of_self() > before);
}

#if defined(__APPLE__)
// ---- macOS power features, against the real OS -----------------------------

#include <libproc.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <thread>

namespace {

int mac_priority(int pid) {
  proc_taskinfo ti{};
  if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) != sizeof(ti)) return -1;
  return ti.pti_priority;
}

pid_t spinning_child() {
  const pid_t pid = fork();
  if (pid == 0) {
    for (volatile unsigned long i = 0;; ++i) {
    }
  }
  return pid;
}

void end_child(pid_t pid) {
  kill(pid, SIGKILL);
  int status = 0;
  waitpid(pid, &status, 0);
}

}  // namespace

TEST(mac_eco_slows_and_restores_a_child) {
  auto plat = make_platform();
  const pid_t child = spinning_child();
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  ProcessInfo p;
  p.pid = child;
  p.name = "child";
  p.start_time = plat->start_time_of(child);
  CHECK(p.start_time > 0);
  Change c;
  c.pid = p.pid;
  c.start_time = p.start_time;
  c.kind = ChangeKind::Eco;
  std::string error;
  CHECK(plat->apply(p, ChangeKind::Eco, c, error));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const int slowed = mac_priority(child);
  CHECK(slowed >= 0 && slowed < 10);
  CHECK(plat->restore(c, error));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(mac_priority(child) >= 20);
  end_child(child);
  CHECK(plat->restore(c, error));  // gone: nothing left to undo
}

TEST(mac_reads_cpu_times_and_heat) {
  auto plat = make_platform();
  const auto a = plat->cpu_times();
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const auto b = plat->cpu_times();
  CHECK(b.total > a.total);
  CHECK(plat->support(Feature::Heat).available);
  CHECK(plat->heat_level() != HeatLevel::Unknown);
  CHECK(plat->power_source() != PowerSource::Unknown);
}

TEST(mac_power_reading_has_watts_or_says_why) {
  auto plat = make_platform();
  const auto r = plat->power_reading();
  const auto s = plat->support(Feature::PowerMeter);
  CHECK(r.system_watts > 0 || (!s.available && !s.note.empty()));
  CHECK(r.heat != HeatLevel::Unknown);
}

TEST(mac_lists_ppid_start_time_and_own) {
  auto plat = make_platform();
  bool found = false;
  for (const auto& p : plat->list_processes()) {
    if (p.pid != getpid()) continue;
    found = true;
    CHECK_EQ(p.ppid, static_cast<int>(getppid()));
    CHECK(p.start_time > 0);
    CHECK_EQ(p.start_time, plat->start_time_of(getpid()));
    CHECK(p.own);
  }
  CHECK(found);
}

TEST(mac_wait_for_exit_returns_when_child_dies) {
  auto plat = make_platform();
  const pid_t child = fork();
  if (child == 0) {
    usleep(100000);
    _exit(0);
  }
  CHECK(plat->wait_for_exit(child));
  int status = 0;
  waitpid(child, &status, 0);
  CHECK(!plat->self_exe_path().empty());
}

TEST(mac_boost_and_freeze_say_why_not) {
  auto plat = make_platform();
  CHECK(!plat->support(Feature::Boost).available);
  CHECK(!plat->support(Feature::Boost).note.empty());
  CHECK(!plat->support(Feature::Freeze).available);
  CHECK(plat->support(Feature::Eco).available);
  CHECK(plat->support(Feature::Foreground).available);
}
#endif

#if defined(__APPLE__)
TEST(mac_marks_apple_components_as_os) {
  auto plat = make_platform();
  bool saw_apple = false;
  for (const auto& p : plat->list_processes()) {
    if (p.pid == getpid()) CHECK(!p.os_process);
    if (p.name == "Dock" || p.name == "Finder" || p.name == "tccd") {
      saw_apple = true;
      CHECK(p.os_process);
    }
  }
  CHECK(saw_apple);
  CHECK(!plat->support(Feature::HotLimit).available);
}
#endif

#if defined(__APPLE__)
TEST(mac_eco_leaves_an_app_that_is_already_in_background_mode) {
  auto plat = make_platform();
  const pid_t child = fork();
  if (child == 0) {
    setpriority(PRIO_DARWIN_PROCESS, 0, PRIO_DARWIN_BG);  // the app's own choice
    for (volatile unsigned long i = 0;; ++i) {
    }
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  CHECK(mac_priority(child) < 10);
  ProcessInfo p;
  p.pid = child;
  p.start_time = plat->start_time_of(child);
  Change c;
  c.pid = child;
  c.start_time = p.start_time;
  std::string error;
  CHECK(plat->apply(p, ChangeKind::Eco, c, error));
  CHECK_EQ(c.undo, std::string("none"));
  CHECK(plat->restore(c, error));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(mac_priority(child) < 10);  // still the app's own background mode
  end_child(child);
}
#endif
