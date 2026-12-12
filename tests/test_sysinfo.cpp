#include <string>

#include "autoswap/sysinfo.h"
#include "check.h"

using namespace autoswap;

namespace {

SystemReport linux_ready() {
  SystemReport r;
  r.os = "Linux";
  r.kernel = "6.8.0-117-generic";
  r.can_trim = true;
  r.has_permission = true;
  r.memory.total_bytes = 16 * kGiB;
  r.memory.available_bytes = 8 * kGiB;
  r.memory.swap_total_bytes = 16 * kGiB;
  r.swap_areas = {{"/swapfile", "nvme0n1", DiskKind::Nvme, 16 * kGiB}};
  // A fully ready desktop also sees the app in front and can use eco mode.
  r.foreground = r.eco = r.boost = r.heat = r.power_meter = r.freeze = {true, ""};
  return r;
}

const CheckItem* item(const Assessment& a, const std::string& title) {
  for (const auto& i : a.items) {
    if (i.title == title) return &i;
  }
  return nullptr;
}

bool has_level(const Assessment& a, CheckLevel level) {
  for (const auto& i : a.items) {
    if (i.level == level) return true;
  }
  return false;
}

bool item_is(const Assessment& a, const std::string& title, CheckLevel level) {
  const CheckItem* i = item(a, title);
  return i && i->level == level;
}

}  // namespace

// ---- assess ---------------------------------------------------------------

TEST(assess_linux_with_nvme_swap_and_root_is_ready) {
  const auto a = assess(linux_ready());
  CHECK(a.readiness == Readiness::Ready);
  CHECK(!has_level(a, CheckLevel::Warn));
  CHECK(!has_level(a, CheckLevel::Fail));
}

TEST(assess_without_swap_needs_setup_and_says_how) {
  SystemReport r = linux_ready();
  r.memory.swap_total_bytes = 0;
  r.swap_areas.clear();
  const auto a = assess(r);
  CHECK(a.readiness == Readiness::NeedsSetup);
  CHECK(item_is(a, "Swap", CheckLevel::Fail));
  const CheckItem* swap = item(a, "Swap");
  CHECK(swap && swap->fix.find("swapfile") != std::string::npos);
}

TEST(assess_windows_without_pagefile_points_to_settings) {
  SystemReport r = linux_ready();
  r.os = "Windows";
  r.memory.swap_total_bytes = 0;
  r.swap_areas.clear();
  const auto a = assess(r);
  CHECK(a.readiness == Readiness::NeedsSetup);
  const CheckItem* swap = item(a, "Swap");
  CHECK(swap && swap->fix.find("sysdm.cpl") != std::string::npos);
}

TEST(assess_small_swap_warns_but_stays_ready) {
  SystemReport r = linux_ready();
  r.memory.swap_total_bytes = 2 * kGiB;
  r.swap_areas[0].size_bytes = 2 * kGiB;
  const auto a = assess(r);
  CHECK(a.readiness == Readiness::Ready);
  CHECK(item_is(a, "Swap", CheckLevel::Warn));
}

TEST(assess_zram_only_warns_that_nvme_is_not_used) {
  SystemReport r = linux_ready();
  r.swap_areas = {{"/dev/zram0", "zram0", DiskKind::Zram, 8 * kGiB}};
  const auto a = assess(r);
  CHECK(a.readiness == Readiness::Ready);
  CHECK(item_is(a, "Swap disk", CheckLevel::Warn));
}

TEST(assess_zram_plus_nvme_swap_is_fine) {
  SystemReport r = linux_ready();
  r.swap_areas.push_back({"/dev/zram0", "zram0", DiskKind::Zram, 8 * kGiB});
  const auto a = assess(r);
  CHECK(item_is(a, "Swap disk", CheckLevel::Ok));
}

TEST(assess_hard_disk_swap_warns) {
  SystemReport r = linux_ready();
  r.swap_areas = {{"/dev/sda2", "sda", DiskKind::Hdd, 16 * kGiB}};
  const auto a = assess(r);
  CHECK(item_is(a, "Swap disk", CheckLevel::Warn));
}

TEST(assess_missing_permission_warns_but_stays_ready) {
  SystemReport r = linux_ready();
  r.has_permission = false;
  const auto a = assess(r);
  CHECK(a.readiness == Readiness::Ready);
  CHECK(item_is(a, "Permission", CheckLevel::Warn));
}

TEST(assess_old_linux_kernel_is_monitor_only_with_upgrade_fix) {
  SystemReport r = linux_ready();
  r.kernel = "5.4.0-150-generic";
  r.can_trim = false;
  r.eco = {false, "no eco either"};
  const auto a = assess(r);
  CHECK(a.readiness == Readiness::MonitorOnly);
  r.eco = {true, ""};
  CHECK(assess(r).readiness == Readiness::Ready);  // eco still works there
  const CheckItem* trim = item(a, "Trimming");
  CHECK(trim && trim->level == CheckLevel::Warn && !trim->fix.empty());
}

TEST(assess_macos_is_monitor_only_without_failures) {
  SystemReport r;
  r.os = "macOS";
  r.can_trim = false;
  r.swap_managed_by_os = true;
  r.memory.total_bytes = 16 * kGiB;
  r.memory.available_bytes = 4 * kGiB;
  const auto a = assess(r);
  CHECK(a.readiness == Readiness::MonitorOnly);
  CHECK(!has_level(a, CheckLevel::Fail));
  CHECK(item(a, "Permission") == nullptr);  // nothing to grant on macOS
}

// ---- parse helpers --------------------------------------------------------

TEST(parse_proc_swaps_reads_each_area) {
  const auto e = parse_proc_swaps(
      "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n"
      "/swapfile                               file\t\t1048572\t\t0\t\t-2\n"
      "/dev/zram0                              partition\t8388604\t\t0\t\t100\n");
  CHECK_EQ(e.size(), std::size_t{2});
  if (e.size() == 2) {
    CHECK_EQ(e[0].path, std::string("/swapfile"));
    CHECK_EQ(e[0].type, std::string("file"));
    CHECK_EQ(e[0].size_bytes, std::uint64_t{1048572} * 1024);
    CHECK_EQ(e[1].path, std::string("/dev/zram0"));
    CHECK_EQ(e[1].type, std::string("partition"));
  }
}

TEST(parse_proc_swaps_without_swap_is_empty) {
  CHECK(parse_proc_swaps("Filename\tType\tSize\tUsed\tPriority\n").empty());
}

TEST(disk_kind_from_linux_block_name) {
  CHECK(disk_kind_for_block("nvme0n1", 0) == DiskKind::Nvme);
  CHECK(disk_kind_for_block("nvme1n1", -1) == DiskKind::Nvme);
  CHECK(disk_kind_for_block("zram0", 0) == DiskKind::Zram);
  CHECK(disk_kind_for_block("sda", 0) == DiskKind::Ssd);
  CHECK(disk_kind_for_block("sda", 1) == DiskKind::Hdd);
  CHECK(disk_kind_for_block("sda", -1) == DiskKind::Unknown);
  CHECK(disk_kind_for_block("", -1) == DiskKind::Unknown);
}

TEST(kernel_version_compare) {
  CHECK(kernel_version_at_least("5.10.0-28-amd64", 5, 10));
  CHECK(kernel_version_at_least("6.1.0", 5, 10));
  CHECK(!kernel_version_at_least("5.4.0-150-generic", 5, 10));
  CHECK(!kernel_version_at_least("4.18.0-513.el8.x86_64", 5, 10));
  CHECK(!kernel_version_at_least("garbage", 5, 10));
}

TEST(os_release_pretty_name_strips_quotes) {
  CHECK_EQ(os_release_pretty_name("NAME=\"Ubuntu\"\nPRETTY_NAME=\"Ubuntu 24.04.1 LTS\"\nID=ubuntu\n"),
           std::string("Ubuntu 24.04.1 LTS"));
  CHECK_EQ(os_release_pretty_name("PRETTY_NAME=Arch\n"), std::string("Arch"));
  CHECK_EQ(os_release_pretty_name("NAME=Foo\n"), std::string(""));
}

TEST(cpuinfo_model_name_reads_first_cpu) {
  CHECK_EQ(cpuinfo_model_name("processor\t: 0\nvendor_id\t: GenuineIntel\n"
                              "model name\t: Intel(R) Core(TM) i7-9750H CPU @ 2.60GHz\n"
                              "processor\t: 1\nmodel name\t: other\n"),
           std::string("Intel(R) Core(TM) i7-9750H CPU @ 2.60GHz"));
  CHECK_EQ(cpuinfo_model_name("processor\t: 0\nBogoMIPS\t: 108.00\n"), std::string(""));
}

TEST(pagefile_drive_letter_from_registry_entries) {
  CHECK_EQ(pagefile_drive_letter("\\??\\C:\\pagefile.sys"), 'C');
  CHECK_EQ(pagefile_drive_letter("d:\\pagefile.sys 0 0"), 'D');
  CHECK_EQ(pagefile_drive_letter("?:\\pagefile.sys"), '\0');
  CHECK_EQ(pagefile_drive_letter(""), '\0');
}

// ---- power features in check ----------------------------------------------

namespace {
void all_power_features(SystemReport& r) {
  for (FeatureSupport* f : {&r.foreground, &r.eco, &r.boost, &r.freeze, &r.heat,
                            &r.power_meter}) {
    *f = {true, "works"};
  }
}
}  // namespace

TEST(assess_lists_power_features) {
  SystemReport r = linux_ready();
  all_power_features(r);
  const auto a = assess(r);
  for (const char* t : {"Foreground app", "Eco", "Boost", "Heat sensor", "Power meter",
                        "Freeze"}) {
    CHECK(item(a, t) != nullptr);
  }
  CHECK(item_is(a, "Eco", CheckLevel::Ok));
  CHECK(item_is(a, "Freeze", CheckLevel::Info));
  CHECK(item(a, "Freeze")->detail.find("--freeze") != std::string::npos);
  CHECK(a.readiness == Readiness::Ready);
}

TEST(assess_no_swap_with_eco_needs_setup) {
  SystemReport r = linux_ready();
  all_power_features(r);
  r.memory.swap_total_bytes = 0;
  r.swap_areas.clear();
  CHECK(assess(r).readiness == Readiness::NeedsSetup);
}

TEST(assess_mac_with_eco_is_ready) {
  SystemReport r;
  r.os = "macOS";
  r.can_trim = false;
  r.swap_managed_by_os = true;
  r.memory.total_bytes = 16 * kGiB;
  r.memory.available_bytes = 4 * kGiB;
  r.foreground = {true, "front window"};
  r.eco = {true, "background mode"};
  r.heat = {true, "thermal pressure"};
  r.boost = {false, "macOS already raises the app in front"};
  const auto a = assess(r);
  CHECK(a.readiness == Readiness::Ready);
  CHECK(item_is(a, "Boost", CheckLevel::Info));
  CHECK(item_is(a, "Trimming", CheckLevel::Info));
}

TEST(assess_nothing_can_act_is_monitor_only) {
  SystemReport r = linux_ready();
  r.can_trim = false;
  r.eco = {true, "works"};
  r.foreground = {false, "GNOME on Wayland"};
  CHECK(assess(r).readiness == Readiness::MonitorOnly);
}

TEST(assess_unknown_foreground_warns) {
  SystemReport r = linux_ready();
  all_power_features(r);
  r.foreground = {false, "GNOME/KDE on Wayland: no public way to see the app in front"};
  const auto a = assess(r);
  CHECK(item_is(a, "Foreground app", CheckLevel::Warn));
  CHECK(item(a, "Foreground app")->detail.find("eco, boost and freeze are off") !=
        std::string::npos);
  CHECK(a.readiness == Readiness::Ready);  // trimming still works
}
