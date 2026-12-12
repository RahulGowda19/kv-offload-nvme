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
