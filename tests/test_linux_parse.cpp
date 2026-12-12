#include <string>
#include <vector>

#include "autoswap/linux_parse.h"
#include "check.h"

using namespace autoswap;

TEST(parse_proc_stat_cpu_counts_busy_and_total) {
  const auto t = parse_proc_stat_cpu("cpu  100 0 50 800 50 0 0 0 0 0\ncpu0 1 2 3 4\n");
  CHECK_EQ(t.busy, std::uint64_t{150});
  CHECK_EQ(t.total, std::uint64_t{1000});
  CHECK_EQ(parse_proc_stat_cpu("garbage").total, std::uint64_t{0});
}

TEST(parse_app_scope_of_cgroup_line) {
  CHECK_EQ(app_scope_of("0::/user.slice/user-1000.slice/user@1000.service/app.slice/"
                        "app-gnome-firefox-4242.scope\n"),
           std::string("/user.slice/user-1000.slice/user@1000.service/app.slice/"
                       "app-gnome-firefox-4242.scope"));
  CHECK_EQ(app_scope_of("0::/user.slice/user-1000.slice/session-2.scope\n"), std::string());
  CHECK_EQ(app_scope_of("12:cpu,cpuacct:/user.slice\n"), std::string());
  CHECK_EQ(app_scope_of("0::/user.slice/user-1000.slice/user@1000.service/app.slice/"
                        "app-firefox.scope/tab-3\n"),
           std::string());  // nested deeper: not the app's own scope
}

TEST(parse_proc_io_bytes_counts_disk_not_pipes) {
  // rchar/wchar also count /dev/null and pipes (`yes > /dev/null` would look
  // like a download); read_bytes/write_bytes are real storage I/O.
  CHECK_EQ(parse_proc_io_bytes("rchar: 9000000\nwchar: 9000000\nsyscr: 5\n"
                               "read_bytes: 1000\nwrite_bytes: 234\n"),
           std::uint64_t{1234});
  CHECK_EQ(parse_proc_io_bytes(""), std::uint64_t{0});
}

TEST(parse_pactl_active_pids_skips_corked) {
  const std::string json =
      "[{\"index\":1,\"corked\":false,\"properties\":{\"application.name\":\"Firefox\","
      "\"application.process.id\":\"4242\"}},"
      "{\"index\":2,\"corked\":true,\"properties\":{\"application.process.id\":\"5151\"}}]";
  CHECK(parse_pactl_active_pids(json) == (std::vector<int>{4242}));
  CHECK(parse_pactl_active_pids("[]").empty());
  CHECK(parse_pactl_active_pids("not json").empty());
}

TEST(parse_json_int_field_reads_number) {
  CHECK_EQ(parse_json_int_field("{\"pid\": 77, \"x\":1}", "pid"), 77);
  CHECK_EQ(parse_json_int_field("{\"class\":\"pid\",\"pid\":5}", "pid"), 5);
  CHECK_EQ(parse_json_int_field("{\"x\":1}", "pid"), -1);
}

TEST(parse_sway_focused_pid_finds_leaf) {
  const std::string tree =
      "{\"id\":1,\"focused\":false,\"nodes\":[{\"id\":2,\"focused\":false,\"nodes\":["
      "{\"id\":3,\"pid\":111,\"focused\":false,\"nodes\":[]},"
      "{\"id\":4,\"focused\":true,\"pid\":222,\"nodes\":[],\"floating_nodes\":[]}]}]}";
  CHECK_EQ(sway_focused_pid(tree), 222);
  CHECK_EQ(sway_focused_pid("{\"focused\":false}"), -1);
}

TEST(parse_cpu_list_ranges) {
  CHECK(parse_cpu_list("16-19,22\n") == (std::vector<int>{16, 17, 18, 19, 22}));
  CHECK(parse_cpu_list("").empty());
}
