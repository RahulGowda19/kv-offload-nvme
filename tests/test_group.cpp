#include <unordered_set>
#include <vector>

#include "autoswap/group.h"
#include "check.h"

using namespace autoswap;

namespace {
ProcessInfo pr(int pid, int ppid, const char* name) {
  ProcessInfo p;
  p.pid = pid;
  p.ppid = ppid;
  p.name = name;
  return p;
}

std::vector<ProcessInfo> browser_desktop() {
  return {pr(200, 1, "chrome"), pr(201, 200, "chrome helper"),
          pr(202, 201, "gpu"), pr(300, 1, "chrome"), pr(400, 1, "slack")};
}
}  // namespace

TEST(group_includes_children_grandchildren_and_same_name) {
  const auto g = foreground_group(browser_desktop(), 200);
  CHECK(g == (std::unordered_set<int>{200, 201, 202, 300}));
}

TEST(group_unknown_foreground_is_empty) {
  CHECK(foreground_group(browser_desktop(), -1).empty());
  CHECK(foreground_group(browser_desktop(), -2).empty());
}

TEST(group_of_unlisted_pid_is_itself) {
  CHECK(foreground_group(browser_desktop(), 999) == (std::unordered_set<int>{999}));
}

TEST(ancestors_follow_parents_and_survive_cycles) {
  const std::vector<ProcessInfo> procs = {pr(10, 1, "a"), pr(11, 10, "b"),
                                          pr(12, 11, "c"), pr(50, 51, "x"),
                                          pr(51, 50, "y")};
  CHECK(ancestors_of(procs, {12}) == (std::unordered_set<int>{10, 11}));
  CHECK(ancestors_of(procs, {50}) == (std::unordered_set<int>{51}));
  CHECK(ancestors_of(procs, {11, 12}) == (std::unordered_set<int>{10}));
}
