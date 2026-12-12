#include <string>
#include <vector>

#include "autoswap/config.h"
#include "autoswap/policy.h"
#include "check.h"

using namespace autoswap;

namespace {

ProcessInfo big_proc(const char* name) {
  ProcessInfo p;
  p.pid = 4242;
  p.name = name;
  p.rss_bytes = 2 * kGiB;
  return p;
}

bool is_protected(const Config& c, const char* name) {
  SelectionContext ctx;
  return classify(big_proc(name), c, ctx) == Verdict::Protected;
}

}  // namespace

TEST(config_no_arguments_shows_help) {
  const auto r = parse_args({});
  CHECK(r.ok);
  CHECK(r.command == Command::Help);
}

TEST(config_run_defaults_to_daily_profile) {
  const auto r = parse_args({"run"});
  CHECK(r.ok);
  CHECK(r.command == Command::Run);
  CHECK_EQ(r.config.profile, std::string("daily"));
}

TEST(config_explicit_flag_beats_profile_in_any_order) {
  const auto gaming = parse_args({"run", "--profile", "gaming"});
  const auto r = parse_args({"run", "--high", "90", "--profile", "gaming"});
  CHECK(r.ok);
  CHECK_EQ(r.config.high_percent, 90.0);
  CHECK_EQ(r.config.low_percent, gaming.config.low_percent);
}

TEST(config_llm_profile_protects_model_servers) {
  const auto r = parse_args({"run", "--profile", "llm"});
  CHECK(r.ok);
  CHECK(is_protected(r.config, "ollama"));
  CHECK(is_protected(r.config, "llama-server"));
}

TEST(config_coding_profile_protects_editor_and_compiler) {
  const auto r = parse_args({"run", "--profile", "coding"});
  CHECK(r.ok);
  CHECK(is_protected(r.config, "Code.exe"));
  CHECK(is_protected(r.config, "clangd"));
}

TEST(config_protect_flag_adds_to_profile_list) {
  const auto r =
      parse_args({"run", "--profile", "gaming", "--protect", "MyGame,obs64"});
  CHECK(r.ok);
  CHECK(is_protected(r.config, "MyGame.exe"));
  CHECK(is_protected(r.config, "obs64.exe"));
  CHECK(is_protected(r.config, "Discord.exe"));  // from the gaming profile
  CHECK(!is_protected(r.config, "chrome.exe"));
}

TEST(config_dry_run_flag) {
  const auto r = parse_args({"run", "--dry-run"});
  CHECK(r.ok);
  CHECK(r.config.dry_run);
}

TEST(config_rejects_low_mark_not_below_high_mark) {
  CHECK(!parse_args({"run", "--high", "70", "--low", "80"}).ok);
  CHECK(!parse_args({"run", "--high", "70", "--low", "70"}).ok);
}

TEST(config_rejects_percent_out_of_range) {
  CHECK(!parse_args({"run", "--high", "150"}).ok);
  CHECK(!parse_args({"run", "--low", "-5"}).ok);
}

TEST(config_rejects_bad_input) {
  CHECK(!parse_args({"run", "--profile", "turbo"}).ok);
  CHECK(!parse_args({"run", "--fast"}).ok);
  CHECK(!parse_args({"run", "--high", "abc"}).ok);
  CHECK(!parse_args({"run", "--high"}).ok);
  CHECK(!parse_args({"explode"}).ok);
  CHECK(!parse_args({"run", "--interval", "0"}).ok);
  CHECK(!parse_args({"run", "--max-per-cycle", "0"}).ok);
}

TEST(config_check_command_accepts_a_profile) {
  const auto r = parse_args({"check", "--profile", "gaming"});
  CHECK(r.ok);
  CHECK(r.command == Command::Check);
  CHECK_EQ(r.config.profile, std::string("gaming"));
}

TEST(config_trim_needs_a_pid) {
  CHECK(!parse_args({"trim"}).ok);
  CHECK(!parse_args({"trim", "abc"}).ok);
  const auto r = parse_args({"trim", "1234"});
  CHECK(r.ok);
  CHECK(r.command == Command::Trim);
  CHECK_EQ(r.trim_pid, 1234);
}

TEST(config_min_rss_is_given_in_megabytes) {
  const auto r = parse_args({"run", "--min-rss", "200"});
  CHECK(r.ok);
  CHECK_EQ(r.config.min_rss_bytes, 200 * kMiB);
}

TEST(config_power_defaults) {
  const auto r = parse_args({"run"});
  CHECK(r.ok);
  CHECK(r.config.eco);
  CHECK(r.config.boost);
  CHECK(!r.config.freeze);
  CHECK(!r.config.always);
  CHECK_EQ(r.config.freeze_after_s, 600.0);
  CHECK_EQ(r.config.cpu_high_percent, 70.0);
  CHECK_EQ(r.config.cpu_low_percent, 50.0);
  CHECK_EQ(r.config.foreground_poll_s, 0.25);
}

TEST(config_power_flags) {
  const auto r = parse_args({"run", "--no-eco", "--no-boost", "--freeze",
                             "--freeze-after", "120", "--always"});
  CHECK(r.ok);
  CHECK(!r.config.eco);
  CHECK(!r.config.boost);
  CHECK(r.config.freeze);
  CHECK(r.config.always);
  CHECK_EQ(r.config.freeze_after_s, 120.0);
}

TEST(config_freeze_after_must_be_positive) {
  const auto r = parse_args({"run", "--freeze-after", "0"});
  CHECK(!r.ok);
  CHECK(r.error.find("--freeze-after") != std::string::npos);
}

TEST(config_power_command_takes_optional_seconds) {
  const auto a = parse_args({"power"});
  CHECK(a.ok);
  CHECK(a.command == Command::Power);
  CHECK_EQ(a.power_seconds, 30);
  const auto b = parse_args({"power", "10"});
  CHECK(b.ok);
  CHECK_EQ(b.power_seconds, 10);
  const auto c = parse_args({"power", "10", "--profile", "gaming"});
  CHECK(c.ok);
  CHECK(!parse_args({"power", "0"}).ok);
}

TEST(config_reset_and_guard_commands) {
  CHECK(parse_args({"reset"}).command == Command::Reset);
  const auto g = parse_args({"guard", "123", "/tmp/s"});
  CHECK(g.ok);
  CHECK(g.command == Command::Guard);
  CHECK_EQ(g.guard_pid, 123);
  CHECK_EQ(g.guard_state_path, std::string("/tmp/s"));
  CHECK(!parse_args({"guard"}).ok);
  CHECK(!parse_args({"guard", "123"}).ok);
}

TEST(config_coding_profile_keeps_dev_servers) {
  const auto r = parse_args({"run", "--profile", "coding"});
  CHECK(r.ok);
  CHECK(is_protected(r.config, "postgres"));
  CHECK(is_protected(r.config, "com.docker.backend"));
  CHECK(is_protected(r.config, "qemu-system-x86_64"));
}

TEST(config_usage_lists_power_commands) {
  const std::string u = usage_text();
  CHECK(u.find("autoswap power") != std::string::npos);
  CHECK(u.find("autoswap reset") != std::string::npos);
  CHECK(u.find("--freeze") != std::string::npos);
  CHECK(u.find("--no-eco") != std::string::npos);
  CHECK(u.find("guard") == std::string::npos);
}
