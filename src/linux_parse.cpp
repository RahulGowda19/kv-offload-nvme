#include "autoswap/linux_parse.h"

#include <cctype>
#include <cstdlib>
#include <map>
#include <set>
#include <sstream>

namespace autoswap {

namespace {

// Calls fn(key, value, innermost_object_start, outermost_object_start) for
// every key whose value is a string, number or literal. String-aware, so
// braces inside window titles do not confuse it. Escapes stay raw.
template <class Fn>
void walk_json(const std::string& s, Fn fn) {
  std::vector<std::size_t> objects;
  const std::size_t n = s.size();
  auto skip_ws = [&](std::size_t i) {
    while (i < n && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return i;
  };
  auto read_string = [&](std::size_t& i) {  // s[i] == '"'
    std::size_t j = i + 1;
    while (j < n && s[j] != '"') j += s[j] == '\\' ? 2 : 1;
    std::string out = s.substr(i + 1, (j < n ? j : n) - i - 1);
    i = j < n ? j + 1 : n;
    return out;
  };
  std::size_t i = 0;
  while (i < n) {
    const char c = s[i];
    if (c == '{') {
      objects.push_back(i++);
    } else if (c == '}') {
      if (!objects.empty()) objects.pop_back();
      ++i;
    } else if (c == '"') {
      const std::string str = read_string(i);
      std::size_t k = skip_ws(i);
      if (k < n && s[k] == ':' && !objects.empty()) {
        k = skip_ws(k + 1);
        std::string value;
        if (k < n && s[k] == '"') {
          value = read_string(k);
        } else if (k < n && s[k] != '{' && s[k] != '[') {
          const std::size_t start = k;
          while (k < n && s[k] != ',' && s[k] != '}' && s[k] != ']' &&
                 !std::isspace(static_cast<unsigned char>(s[k]))) {
            ++k;
          }
          value = s.substr(start, k - start);
        } else {
          i = k;  // nested object or array: keep walking into it
          continue;
        }
        fn(str, value, objects.back(), objects.front());
        i = k;
      }
    } else {
      ++i;
    }
  }
}

bool to_int(const std::string& s, int& out) {
  if (s.empty()) return false;
  char* end = nullptr;
  const long v = std::strtol(s.c_str(), &end, 10);
  if (!end || *end != '\0' || v < 0 || v > 0x7fffffff) return false;
  out = static_cast<int>(v);
  return true;
}

}  // namespace

CpuTimes parse_proc_stat_cpu(const std::string& proc_stat) {
  CpuTimes t;
  std::istringstream is(proc_stat);
  std::string label;
  if (!(is >> label) || label != "cpu") return t;
  std::uint64_t v[8] = {};
  for (auto& x : v) {
    if (!(is >> x)) return CpuTimes{};
  }
  // user nice system idle iowait irq softirq steal (guest is inside user).
  for (auto x : v) t.total += x;
  t.busy = t.total - v[3] - v[4];
  return t;
}

std::string app_scope_of(const std::string& proc_pid_cgroup) {
  std::istringstream is(proc_pid_cgroup);
  std::string line;
  while (std::getline(is, line)) {
    if (line.rfind("0::", 0) != 0) continue;
    const std::string path = line.substr(3);
    const auto slash = path.rfind('/');
    const std::string leaf = slash == std::string::npos ? path : path.substr(slash + 1);
    const std::string suffix = ".scope";
    if (leaf.rfind("app-", 0) == 0 && leaf.size() > suffix.size() &&
        leaf.compare(leaf.size() - suffix.size(), suffix.size(), suffix) == 0) {
      return path;
    }
  }
  return {};
}

std::uint64_t parse_proc_io_bytes(const std::string& proc_pid_io) {
  std::istringstream is(proc_pid_io);
  std::string key;
  std::uint64_t value = 0, total = 0;
  while (is >> key >> value) {
    if (key == "read_bytes:" || key == "write_bytes:") total += value;
  }
  return total;
}

std::vector<int> parse_pactl_active_pids(const std::string& json) {
  std::map<std::size_t, int> pid_of;
  std::set<std::size_t> playing;
  walk_json(json, [&](const std::string& key, const std::string& value,
                      std::size_t, std::size_t root) {
    int pid = 0;
    if (key == "corked" && value == "false") playing.insert(root);
    if (key == "application.process.id" && to_int(value, pid)) pid_of[root] = pid;
  });
  std::vector<int> out;
  for (const auto& [root, pid] : pid_of) {
    if (playing.count(root)) out.push_back(pid);
  }
  return out;
}

int parse_json_int_field(const std::string& json, const std::string& key) {
  int found = -1;
  walk_json(json, [&](const std::string& k, const std::string& value, std::size_t,
                      std::size_t) {
    int v = 0;
    if (found < 0 && k == key && to_int(value, v)) found = v;
  });
  return found;
}

int sway_focused_pid(const std::string& tree_json) {
  std::map<std::size_t, int> pid_of;
  std::size_t focused = static_cast<std::size_t>(-1);
  walk_json(tree_json, [&](const std::string& key, const std::string& value,
                           std::size_t object, std::size_t) {
    int v = 0;
    if (key == "focused" && value == "true") focused = object;
    if (key == "pid" && to_int(value, v)) pid_of[object] = v;
  });
  const auto it = pid_of.find(focused);
  return it == pid_of.end() ? -1 : it->second;
}

bool user_app_scope(const std::string& scope, long uid) {
  if (uid < 0 || scope.find("..") != std::string::npos ||
      scope.find_first_of(";\t\n ") != std::string::npos) {
    return false;
  }
  const std::string u = std::to_string(uid);
  const std::string prefix = "/user.slice/user-" + u + ".slice/user@" + u + ".service/";
  if (scope.rfind(prefix, 0) != 0) return false;
  const auto slash = scope.rfind('/');
  const std::string leaf = scope.substr(slash + 1);
  const std::string suffix = ".scope";
  return leaf.rfind("app-", 0) == 0 && leaf.size() > suffix.size() &&
         leaf.compare(leaf.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool safe_ioprio(int value) {
  if (value < 0) return false;
  const int io_class = value >> 13;  // 0 none, 1 real time, 2 best effort, 3 idle
  return io_class == 0 || io_class == 2 || io_class == 3;
}

std::vector<int> parse_cpu_list(const std::string& text) {
  std::vector<int> out;
  std::stringstream ss(text);
  std::string part;
  while (std::getline(ss, part, ',')) {
    while (!part.empty() && std::isspace(static_cast<unsigned char>(part.back()))) part.pop_back();
    if (part.empty()) continue;
    const auto dash = part.find('-');
    int a = 0, b = 0;
    if (dash == std::string::npos) {
      if (to_int(part, a)) out.push_back(a);
    } else if (to_int(part.substr(0, dash), a) && to_int(part.substr(dash + 1), b)) {
      for (int x = a; x <= b && x - a < 4096; ++x) out.push_back(x);
    }
  }
  return out;
}

}  // namespace autoswap
