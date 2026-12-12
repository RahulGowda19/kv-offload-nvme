#include "autoswap/state.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <fstream>
#include <sstream>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace autoswap {

namespace {

constexpr const char* kHeader = "autoswap-state 2";

std::string clean(const std::string& s) {
  std::string out = s;
  for (char& c : out) {
    if (c == '\t' || c == '\n' || c == '\r') c = ' ';
  }
  return out;
}

std::vector<std::string> split_tabs(const std::string& line) {
  std::vector<std::string> parts;
  std::size_t start = 0;
  for (;;) {
    const auto tab = line.find('\t', start);
    parts.push_back(line.substr(start, tab == std::string::npos ? std::string::npos
                                                                 : tab - start));
    if (tab == std::string::npos) break;
    start = tab + 1;
  }
  return parts;
}

bool to_u64(const std::string& s, std::uint64_t& out) {
  if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos) {
    return false;
  }
  try {
    out = std::stoull(s);
  } catch (...) {
    return false;
  }
  return true;
}

std::string env(const char* name) {
  const char* v = std::getenv(name);
  return v ? std::string(v) : std::string();
}

}  // namespace

const char* change_kind_name(ChangeKind k) {
  switch (k) {
    case ChangeKind::Eco: return "eco";
    case ChangeKind::EcoHot: return "eco-hot";
    case ChangeKind::Boost: return "boost";
    case ChangeKind::Freeze: return "freeze";
  }
  return "?";
}

bool change_kind_from_name(const std::string& name, ChangeKind& out) {
  for (ChangeKind k : {ChangeKind::Eco, ChangeKind::EcoHot, ChangeKind::Boost,
                       ChangeKind::Freeze}) {
    if (name == change_kind_name(k)) {
      out = k;
      return true;
    }
  }
  return false;
}

std::string serialize_changes(const std::vector<Change>& changes) {
  std::ostringstream os;
  os << kHeader << "\n";
  for (const auto& c : changes) {
    os << c.pid << "\t" << c.start_time << "\t" << change_kind_name(c.kind) << "\t"
       << c.applied_stamp << "\t" << clean(c.name) << "\t" << clean(c.undo) << "\n";
  }
  return os.str();
}

std::vector<Change> parse_changes(const std::string& text) {
  std::vector<Change> out;
  std::istringstream is(text);
  std::string line;
  if (!std::getline(is, line) || line != kHeader) return out;
  while (std::getline(is, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const auto f = split_tabs(line);
    if (f.size() != 6) continue;
    Change c;
    std::uint64_t pid = 0;
    if (!to_u64(f[0], pid) || pid == 0 || pid > 0x7fffffff) continue;
    if (!to_u64(f[1], c.start_time)) continue;
    if (!change_kind_from_name(f[2], c.kind)) continue;
    if (!to_u64(f[3], c.applied_stamp)) continue;
    c.pid = static_cast<int>(pid);
    c.name = f[4];
    c.undo = f[5];
    out.push_back(c);
  }
  return out;
}

std::string default_state_path() {
#ifdef _WIN32
  std::string base = env("LOCALAPPDATA");
  if (base.empty()) {
    std::error_code ec;
    base = std::filesystem::temp_directory_path(ec).string();
  }
  const std::filesystem::path dir = std::filesystem::path(base) / "autoswap";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return (dir / "state.txt").string();
#elif defined(__APPLE__)
  std::string tmp = env("TMPDIR");
  if (tmp.empty()) return "/tmp/autoswap-" + std::to_string(getuid()) + ".state";
  if (tmp.back() != '/') tmp += '/';
  return tmp + "autoswap.state";
#else
  // Root never uses a user-writable folder (under sudo XDG_RUNTIME_DIR is
  // the user's), so nobody can plant a link that root then writes through.
  if (geteuid() == 0) return "/run/autoswap.state";
  const std::string runtime = env("XDG_RUNTIME_DIR");
  if (!runtime.empty()) return runtime + "/autoswap.state";
  return "/tmp/autoswap-" + std::to_string(getuid()) + ".state";
#endif
}

StateStore::StateStore(std::string path) : path_(std::move(path)) {}

bool StateStore::save(const std::vector<Change>& changes) const {
  if (changes.empty()) {
    clear();
    return true;
  }
  const std::string tmp = path_ + ".tmp";
  std::error_code ec;
  std::filesystem::remove(tmp, ec);
  const std::string text = serialize_changes(changes);
#ifdef _WIN32
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << text;
    if (!out) return false;
  }
#else
  // A fresh file only: never write through a link someone planted.
  const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  const bool wrote = write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
  close(fd);
  if (!wrote) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
#endif
  std::filesystem::rename(tmp, path_, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  return true;
}

std::vector<Change> StateStore::load() const {
#ifdef _WIN32
  std::ifstream in(path_, std::ios::binary);
  if (!in) return {};
  std::ostringstream os;
  os << in.rdbuf();
  return parse_changes(os.str());
#else
  // Open first, then check what was opened: no window to swap the file.
  const int fd = open(path_.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return {};
  struct stat st {};
  std::string text;
  if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
      st.st_size < (1 << 20)) {
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) text.append(buf, static_cast<std::size_t>(n));
  }
  close(fd);
  return parse_changes(text);
#endif
}

void StateStore::clear() const {
  std::error_code ec;
  std::filesystem::remove(path_, ec);
}

InstanceLock::InstanceLock(std::string state_path) : path_(std::move(state_path)) {}
InstanceLock::~InstanceLock() { release(); }

bool InstanceLock::acquire() {
  if (handle_ != -1) return true;
#ifdef _WIN32
  // One mutex name per state file (that is, per user).
  std::size_t h = std::hash<std::string>{}(path_);
  const std::string name = "Local\\autoswap-run-" + std::to_string(h);
  HANDLE m = CreateMutexA(nullptr, TRUE, name.c_str());
  if (!m) return false;
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(m);
    return false;
  }
  handle_ = reinterpret_cast<std::intptr_t>(m);
  return true;
#else
  const std::string lock = path_ + ".lock";
  // O_CLOEXEC: the guard process must not inherit (and hold) the lock.
  const int fd = open(lock.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    close(fd);
    return false;
  }
  handle_ = fd;
  return true;
#endif
}

void InstanceLock::release() {
  if (handle_ == -1) return;
#ifdef _WIN32
  HANDLE m = reinterpret_cast<HANDLE>(handle_);
  ReleaseMutex(m);
  CloseHandle(m);
#else
  close(static_cast<int>(handle_));
#endif
  handle_ = -1;
}

RestoreOutcome restore_saved(Platform& platform, const StateStore& store) {
  RestoreOutcome out;
  const auto changes = store.load();
  std::vector<Change> failed;
  for (auto it = changes.rbegin(); it != changes.rend(); ++it) {
    const Change& c = *it;
    const std::uint64_t now_start = platform.start_time_of(c.pid);
    if (now_start == 0 || now_start != c.start_time) {
      ++out.gone;
      continue;
    }
    std::string error;
    if (platform.restore(c, error)) {
      ++out.restored;
    } else {
      ++out.failed;
      failed.insert(failed.begin(), c);
      out.messages.push_back("could not undo " + std::string(change_kind_name(c.kind)) +
                             " on " + c.name + " (pid " + std::to_string(c.pid) +
                             "): " + error);
    }
  }
  store.save(failed);
  return out;
}

}  // namespace autoswap
