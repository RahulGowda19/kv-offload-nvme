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
