#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "autoswap/state.h"
#include "check.h"
#include "fake_platform.h"

using namespace autoswap;

namespace {

Change ch(int pid, std::uint64_t start, ChangeKind kind, const char* name,
          const char* undo = "u") {
  Change c;
  c.pid = pid;
  c.start_time = start;
  c.kind = kind;
  c.name = name;
  c.undo = undo;
  return c;
}

std::string temp_path(const char* leaf) {
  return (std::filesystem::temp_directory_path() / leaf).string();
}

}  // namespace

TEST(state_round_trips_changes) {
  const std::vector<Change> in = {
      ch(300, 7, ChangeKind::Eco, "chrome", "pc=32"),
      ch(300, 7, ChangeKind::EcoHot, "chrome"),
      ch(400, 9, ChangeKind::Freeze, "my\tapp"),
  };
  const auto out = parse_changes(serialize_changes(in));
  CHECK_EQ(out.size(), std::size_t{3});
  if (out.size() == 3) {
    CHECK_EQ(out[0].pid, 300);
    CHECK_EQ(out[0].start_time, std::uint64_t{7});
    CHECK(out[0].kind == ChangeKind::Eco);
    CHECK_EQ(out[0].undo, std::string("pc=32"));
    CHECK(out[1].kind == ChangeKind::EcoHot);
    CHECK(out[2].kind == ChangeKind::Freeze);
    CHECK_EQ(out[2].name, std::string("my app"));
  }
  CHECK_EQ(std::string(change_kind_name(ChangeKind::EcoHot)), std::string("eco-hot"));
}

TEST(state_rejects_wrong_header_and_bad_lines) {
  CHECK(parse_changes("something else\n300\t7\teco\tchrome\tu\n").empty());
  const auto out = parse_changes(
      "autoswap-state 2\n"
      "300\t7\teco\t0\tchrome\tu\n"
      "x\t7\teco\t0\tchrome\tu\n"
      "301\t7\tnope\t0\tchrome\tu\n"
      "303\t7\teco\tchrome\tu\n"
      "302\t7\tboost\n");
  CHECK_EQ(out.size(), std::size_t{1});
}

TEST(state_store_save_load_clear) {
  const std::string path = temp_path("autoswap-test-store.state");
  StateStore store(path);
  const std::vector<Change> in = {ch(300, 7, ChangeKind::Boost, "game")};
  CHECK(store.save(in));
  CHECK_EQ(store.load().size(), std::size_t{1});
  store.clear();
  CHECK(store.load().empty());
  CHECK(store.save(in));
  CHECK(store.save({}));
  CHECK(!std::filesystem::exists(path));
}

TEST(state_restore_skips_reused_pid) {
  const std::string path = temp_path("autoswap-test-reused.state");
  StateStore store(path);
  store.save({ch(300, 6, ChangeKind::Eco, "chrome")});
  FakePlatform f;
  ProcessInfo p = proc(300, "other", 10);
  p.start_time = 7;
  f.procs = {p};
  const auto out = restore_saved(f, store);
  CHECK_EQ(out.gone, 1);
  CHECK_EQ(out.restored, 0);
  CHECK(f.restored.empty());
  CHECK(!std::filesystem::exists(path));
}

TEST(state_restore_undoes_in_reverse_order) {
  const std::string path = temp_path("autoswap-test-order.state");
  StateStore store(path);
  store.save({ch(300, 7, ChangeKind::Eco, "chrome"),
              ch(300, 7, ChangeKind::EcoHot, "chrome")});
  FakePlatform f;
  ProcessInfo p = proc(300, "chrome", 10);
  p.start_time = 7;
  f.procs = {p};
  const auto out = restore_saved(f, store);
  CHECK_EQ(out.restored, 2);
  CHECK_EQ(f.restored.size(), std::size_t{2});
  if (f.restored.size() == 2) {
    CHECK(f.restored[0].kind == ChangeKind::EcoHot);
    CHECK(f.restored[1].kind == ChangeKind::Eco);
  }
  CHECK(!std::filesystem::exists(path));
}

TEST(state_default_path_is_set) {
  CHECK(!default_state_path().empty());
}
