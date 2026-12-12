// Linux backend. Trimming uses process_madvise(MADV_PAGEOUT) (kernel 5.10+):
// the kernel writes the target's anonymous memory to swap right away, the
// same thing it would do later under pressure, but aimed at idle apps only.
//
// Power and heat mode prefers the app's own systemd scope (cgroup v2):
// cpu.weight for eco and boost, cpu.max when hot, cgroup.freeze for freeze.
// The user owns those files, so no extra permission is needed. Apps without
// their own scope (started from a terminal) fall back to per-thread nice,
// I/O priority and efficiency cores, which need CAP_SYS_NICE to undo.

#if defined(__linux__)

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <chrono>
#include <thread>

#include "autoswap/gate.h"
#include "autoswap/linux_parse.h"
#include "autoswap/platform.h"
#include "autoswap/sysinfo.h"
#include "posix_detach.h"

// Older libc headers may not know these yet; the numbers are the same on
// x86_64, arm64, arm and riscv.
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_process_madvise
#define SYS_process_madvise 440
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

namespace autoswap {

namespace {

bool read_file(const std::string& path, std::string& out) {
  std::ifstream f(path);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return true;
}

// Reads one "Key:   1234 kB" line from /proc/meminfo, in bytes.
std::uint64_t meminfo_bytes(const std::string& text, const std::string& key) {
  const std::string prefix = key + ":";
  std::istringstream is(text);
  std::string line;
  while (std::getline(is, line)) {
    if (line.compare(0, prefix.size(), prefix) == 0) {
      return std::strtoull(line.c_str() + prefix.size(), nullptr, 10) * 1024ull;
    }
  }
  return 0;
}

std::string kernel_release() {
  utsname u{};
  return uname(&u) == 0 ? std::string(u.release) : std::string();
}

std::string trimmed(const std::string& s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  const auto e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

std::string real_path(const std::string& p) {
  char buf[PATH_MAX];
  return realpath(p.c_str(), buf) ? std::string(buf) : std::string();
}

std::string base_name(const std::string& p) {
  const auto slash = p.find_last_of('/');
  return slash == std::string::npos ? p : p.substr(slash + 1);
}

// The whole disk behind a block device: a partition -> its disk; LVM, LUKS
// or RAID (device-mapper / md) -> the first device underneath.
std::string whole_disk(const std::string& name, int depth = 0) {
  if (name.empty() || depth > 4) return name;
  const std::string sys = "/sys/class/block/" + name;
  if (DIR* d = opendir((sys + "/slaves").c_str())) {
    std::string under;
    while (dirent* e = readdir(d)) {
      if (e->d_name[0] != '.') {
        under = e->d_name;
        break;
      }
    }
    closedir(d);
    if (!under.empty()) return whole_disk(under, depth + 1);
  }
  if (access((sys + "/partition").c_str(), F_OK) == 0) {
    const std::string full = real_path(sys);  // .../block/nvme0n1/nvme0n1p2
    const auto slash = full.find_last_of('/');
    if (slash != std::string::npos) return base_name(full.substr(0, slash));
  }
  return name;
}

int rotational_of(const std::string& disk) {
  std::string v;
  if (disk.empty() || !read_file("/sys/block/" + disk + "/queue/rotational", v)) {
    return -1;
  }
  v = trimmed(v);
  return v == "1" ? 1 : v == "0" ? 0 : -1;
}

// Block device that holds a swap area from /proc/swaps.
std::string block_device_of(const ProcSwapsEntry& e) {
  if (e.type == "partition") {
    const std::string dev = real_path(e.path);  // /dev/mapper/x -> /dev/dm-1
    return base_name(dev.empty() ? e.path : dev);
  }
  struct stat st {};
  if (stat(e.path.c_str(), &st) != 0) return "";
  const std::string link = "/sys/dev/block/" + std::to_string(major(st.st_dev)) +
                           ":" + std::to_string(minor(st.st_dev));
  const std::string full = real_path(link);  // empty on btrfs (virtual device)
  return full.empty() ? "" : base_name(full);
}

bool write_file(const std::string& path, const std::string& value) {
  std::ofstream f(path);
  if (!f) return false;
  f << value;
  f.flush();
  return static_cast<bool>(f);
}

std::string read_trimmed(const std::string& path) {
  std::string v;
  return read_file(path, v) ? trimmed(v) : std::string();
}

std::vector<std::string> list_dir(const std::string& path) {
  std::vector<std::string> out;
  if (DIR* d = opendir(path.c_str())) {
    while (dirent* e = readdir(d)) {
      if (e->d_name[0] != '.') out.push_back(e->d_name);
    }
    closedir(d);
  }
  std::sort(out.begin(), out.end());
  return out;
}

std::vector<int> threads_of(int pid) {
  std::vector<int> out;
  for (const auto& t : list_dir("/proc/" + std::to_string(pid) + "/task")) {
    out.push_back(std::atoi(t.c_str()));
  }
  return out;
}

// Field 4 (ppid) of /proc/<pid>/stat; -1 when gone.
int ppid_of(int pid) {
  std::string stat;
  if (!read_file("/proc/" + std::to_string(pid) + "/stat", stat)) return -1;
  const auto close = stat.rfind(')');
  if (close == std::string::npos) return -1;
  std::istringstream is(stat.substr(close + 2));
  std::string state;
  int ppid = -1;
  is >> state >> ppid;
  return ppid;
}

// Field 22 (start time in clock ticks since boot); 0 when gone.
std::uint64_t start_ticks_of(int pid) {
  std::string stat;
  if (!read_file("/proc/" + std::to_string(pid) + "/stat", stat)) return 0;
  const auto close = stat.rfind(')');
  if (close == std::string::npos || close + 2 > stat.size()) return 0;
  std::istringstream is(stat.substr(close + 2));
  std::string field;
  for (int k = 3; k <= 22 && is >> field; ++k) {
    if (k == 22) return std::strtoull(field.c_str(), nullptr, 10);
  }
  return 0;
}

constexpr const char* kCgroupRoot = "/sys/fs/cgroup";

bool cgroup_v2() {
  return access("/sys/fs/cgroup/cgroup.controllers", F_OK) == 0;
}

std::string comm_of(int pid) {
  return read_trimmed("/proc/" + std::to_string(pid) + "/comm");
}

// The app's own systemd scope, when `pid` started it and every process in
// it is the same app (same name, descended from `pid`): then changing the
// scope changes only this app, never a terminal's shell or another program
// started from it.
std::string own_scope_of(int pid, long owner_uid) {
  std::string text;
  if (!read_file("/proc/" + std::to_string(pid) + "/cgroup", text)) return {};
  const std::string scope = app_scope_of(text);
  if (scope.empty() || !user_app_scope(scope, owner_uid)) return {};
  std::string procs;
  if (!read_file(kCgroupRoot + scope + "/cgroup.procs", procs)) return {};
  const std::string name = comm_of(pid);
  std::istringstream is(procs);
  int q = 0;
  while (is >> q) {
    if (q == pid) continue;
    if (comm_of(q) != name) return {};
    int up = q;
    for (int hops = 0; up != pid && up > 1 && hops < 64; ++hops) up = ppid_of(up);
    if (up != pid) return {};
  }
  return scope;
}

long owner_of(int pid) {
  struct stat st {};
  if (stat(("/proc/" + std::to_string(pid)).c_str(), &st) != 0) return -1;
  return static_cast<long>(st.st_uid);
}

// Swaps one cgroup file's value, returning the old one.
bool swap_cgroup_value(const std::string& scope, const std::string& file,
                       const std::string& value, std::string& old) {
  const std::string path = kCgroupRoot + scope + "/" + file;
  old = read_trimmed(path);
  if (old.empty()) return false;
  return write_file(path, value);
}

std::map<std::string, std::string> undo_fields(const std::string& undo) {
  std::map<std::string, std::string> out;
  std::stringstream ss(undo);
  std::string part;
  while (std::getline(ss, part, ';')) {
    const auto eq = part.find('=');
    if (eq != std::string::npos) out[part.substr(0, eq)] = part.substr(eq + 1);
  }
  return out;
}

int ioprio_get_tid(int tid) {
#ifdef SYS_ioprio_get
  return static_cast<int>(syscall(SYS_ioprio_get, 1 /*IOPRIO_WHO_PROCESS*/, tid));
#else
  (void)tid;
  return -1;
#endif
}

void ioprio_set_tid(int tid, int value) {
#ifdef SYS_ioprio_set
  if (value >= 0) syscall(SYS_ioprio_set, 1 /*IOPRIO_WHO_PROCESS*/, tid, value);
#else
  (void)tid;
  (void)value;
#endif
}

std::string join_ints(const std::vector<int>& v) {
  std::string out;
  for (int x : v) {
    if (!out.empty()) out += ',';
    out += std::to_string(x);
  }
  return out;
}

// Efficiency cores: Intel hybrid (cpu_atom), or the ARM cores whose
// capacity is below the biggest. Empty when all cores are alike.
std::vector<int> efficiency_cores() {
  std::string text;
  if (read_file("/sys/devices/cpu_atom/cpus", text)) return parse_cpu_list(text);
  std::map<int, int> capacity;
  int top = 0;
  for (const auto& d : list_dir("/sys/devices/system/cpu")) {
    if (d.rfind("cpu", 0) != 0 || d.size() < 4 || !std::isdigit(static_cast<unsigned char>(d[3]))) {
      continue;
    }
    const std::string v = read_trimmed("/sys/devices/system/cpu/" + d + "/cpu_capacity");
    if (v.empty()) continue;
    const int cap = std::atoi(v.c_str());
    capacity[std::atoi(d.c_str() + 3)] = cap;
    top = std::max(top, cap);
  }
  std::vector<int> out;
  for (const auto& [cpu, cap] : capacity) {
    if (cap < top) out.push_back(cpu);
  }
  return out;
}

struct HeatSensor {
  std::string input;   // file with millidegrees C
  double critical_c = 0;
};

std::vector<HeatSensor> find_heat_sensors() {
  std::vector<HeatSensor> out;
  for (const auto& z : list_dir("/sys/class/thermal")) {
    if (z.rfind("thermal_zone", 0) != 0) continue;
    const std::string dir = "/sys/class/thermal/" + z;
    const std::string type = read_trimmed(dir + "/type");
    if (type != "x86_pkg_temp" && type.find("cpu") == std::string::npos &&
        type != "soc_thermal") {
      continue;
    }
    HeatSensor h;
    h.input = dir + "/temp";
    for (int i = 0; i < 16; ++i) {
      const std::string t = dir + "/trip_point_" + std::to_string(i);
      if (read_trimmed(t + "_type") == "critical") {
        h.critical_c = std::atof(read_trimmed(t + "_temp").c_str()) / 1000.0;
      }
    }
    out.push_back(h);
  }
  if (!out.empty()) return out;
  for (const auto& m : list_dir("/sys/class/hwmon")) {
    const std::string dir = "/sys/class/hwmon/" + m;
    const std::string name = read_trimmed(dir + "/name");
    if (name != "coretemp" && name != "k10temp" && name != "zenpower" &&
        name != "cpu_thermal") {
      continue;
    }
    for (const auto& f : list_dir(dir)) {
      const std::string suffix = "_input";
      if (f.rfind("temp", 0) != 0 || f.size() <= suffix.size() ||
          f.compare(f.size() - suffix.size(), suffix.size(), suffix) != 0) {
        continue;
      }
      HeatSensor h;
      h.input = dir + "/" + f;
      const std::string crit = dir + "/" + f.substr(0, f.size() - suffix.size()) + "_crit";
      h.critical_c = std::atof(read_trimmed(crit).c_str()) / 1000.0;
      out.push_back(h);
    }
  }
  return out;
}

// ---- the app in front ------------------------------------------------------

enum class FrontSource { None, Hyprland, Sway, X11, WaylandOther };

// Under sudo the desktop's variables are gone; borrow them from one of the
// user's own processes so autoswap can still see the app in front.
void borrow_desktop_env() {
  if (geteuid() != 0 || std::getenv("DISPLAY") || std::getenv("WAYLAND_DISPLAY")) return;
  const char* sudo_uid = std::getenv("SUDO_UID");
  if (!sudo_uid) return;
  const long uid = std::atol(sudo_uid);
  static const char* const kVars[] = {"DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY",
                                      "SWAYSOCK", "HYPRLAND_INSTANCE_SIGNATURE",
                                      "XDG_RUNTIME_DIR", "XDG_SESSION_TYPE"};
  for (const auto& d : list_dir("/proc")) {
    if (!std::isdigit(static_cast<unsigned char>(d[0]))) continue;
    struct stat st {};
    if (stat(("/proc/" + d).c_str(), &st) != 0 || static_cast<long>(st.st_uid) != uid) continue;
    std::string env;
    if (!read_file("/proc/" + d + "/environ", env)) continue;
    std::map<std::string, std::string> vars;
    std::size_t start = 0;
    while (start < env.size()) {
      const auto end = env.find('\0', start);
      const std::string kv = env.substr(start, end == std::string::npos ? std::string::npos
                                                                        : end - start);
      const auto eq = kv.find('=');
      if (eq != std::string::npos) vars[kv.substr(0, eq)] = kv.substr(eq + 1);
      if (end == std::string::npos) break;
      start = end + 1;
    }
    if (!vars.count("DISPLAY") && !vars.count("WAYLAND_DISPLAY")) continue;
    for (const char* v : kVars) {
      if (vars.count(v)) setenv(v, vars[v].c_str(), 1);
    }
    return;
  }
}

// One request/reply on a Unix socket, with a short timeout.
// `done` says when the reply is complete; without it, read until the other
// side closes the connection.
bool unix_request(const std::string& path, const std::string& request, std::string& reply,
                  const std::function<bool(const std::string&)>& done = {}) {
  const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  timeval tv{0, 300000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof(addr.sun_path)) {
    close(fd);
    return false;
  }
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  bool ok = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
            write(fd, request.data(), request.size()) == static_cast<ssize_t>(request.size());
  reply.clear();
  char buf[65536];
  while (ok) {
    const ssize_t n = read(fd, buf, sizeof(buf));
    if (n <= 0) break;
    reply.append(buf, static_cast<std::size_t>(n));
    if (done && done(reply)) break;
  }
  close(fd);
  return ok && !reply.empty();
}

std::string hyprland_socket() {
  const char* sig = std::getenv("HYPRLAND_INSTANCE_SIGNATURE");
  if (!sig) return {};
  const char* runtime = std::getenv("XDG_RUNTIME_DIR");
  if (runtime) {
    const std::string p = std::string(runtime) + "/hypr/" + sig + "/.socket.sock";
    if (access(p.c_str(), F_OK) == 0) return p;
  }
  return std::string("/tmp/hypr/") + sig + "/.socket.sock";
}

int hyprland_front() {
  std::string reply;
  if (!unix_request(hyprland_socket(), "j/activewindow", reply)) return kForegroundUnknown;
  const int pid = parse_json_int_field(reply, "pid");
  return pid > 0 ? pid : kForegroundUnknown;
}

int sway_front() {
  const char* sock = std::getenv("SWAYSOCK");
  if (!sock) return kForegroundUnknown;
  std::string msg = "i3-ipc";
  const std::uint32_t len = 0, type = 4;  // GET_TREE
  msg.append(reinterpret_cast<const char*>(&len), 4);
  msg.append(reinterpret_cast<const char*>(&type), 4);
  // sway keeps the connection open: stop once the 14-byte header's payload
  // length has arrived.
  std::string reply;
  const auto complete = [](const std::string& r) {
    if (r.size() < 14) return false;
    std::uint32_t payload = 0;
    std::memcpy(&payload, r.data() + 6, 4);
    return r.size() >= 14 + static_cast<std::size_t>(payload);
  };
  if (!unix_request(sock, msg, reply, complete)) return kForegroundUnknown;
  if (reply.size() < 14 || reply.compare(0, 6, "i3-ipc") != 0) return kForegroundUnknown;
  const int pid = sway_focused_pid(reply.substr(14));
  return pid > 0 ? pid : kForegroundUnknown;
}

// libX11 is loaded at run time, so autoswap needs no X11 packages to build
// or to run on Wayland and servers.
class X11Front {
 public:
  bool open() {
    lib_ = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (!lib_) return false;
    open_display_ = reinterpret_cast<void* (*)(const char*)>(dlsym(lib_, "XOpenDisplay"));
    root_ = reinterpret_cast<unsigned long (*)(void*)>(dlsym(lib_, "XDefaultRootWindow"));
    atom_ = reinterpret_cast<unsigned long (*)(void*, const char*, int)>(dlsym(lib_, "XInternAtom"));
    get_prop_ = reinterpret_cast<GetProp>(dlsym(lib_, "XGetWindowProperty"));
    free_ = reinterpret_cast<int (*)(void*)>(dlsym(lib_, "XFree"));
    auto set_handler = reinterpret_cast<void* (*)(int (*)(void*, void*))>(
        dlsym(lib_, "XSetErrorHandler"));
    if (!open_display_ || !root_ || !atom_ || !get_prop_ || !free_ || !set_handler) return false;
    set_handler([](void*, void*) { return 0; });  // a closed window is not fatal
    display_ = open_display_(nullptr);
    if (!display_) return false;
    if ((xres_lib_ = dlopen("libXRes.so.1", RTLD_LAZY | RTLD_LOCAL))) {
      query_ids_ = reinterpret_cast<QueryIds>(dlsym(xres_lib_, "XResQueryClientIds"));
      client_pid_ = reinterpret_cast<int (*)(void*)>(dlsym(xres_lib_, "XResGetClientPid"));
      destroy_ids_ = reinterpret_cast<void (*)(long, void*)>(dlsym(xres_lib_, "XResClientIdsDestroy"));
    }
    active_ = atom_(display_, "_NET_ACTIVE_WINDOW", 0);
    wm_pid_ = atom_(display_, "_NET_WM_PID", 0);
    return true;
  }

  int front() {
    if (!display_) return kForegroundUnknown;
    const unsigned long window = read_long(root_(display_), active_);
    if (window == 0) return kForegroundUnknown;
    // The X server knows the real pid of the client that owns the window
    // (XRes); _NET_WM_PID is what the app says about itself, and inside a
    // sandbox that is a namespaced pid.
    const int server_pid = xres_pid(window);
    if (server_pid > 0) return server_pid;
    const unsigned long pid = read_long(window, wm_pid_);
    return pid > 0 && pid < 0x7fffffff ? static_cast<int>(pid) : kForegroundUnknown;
  }

 private:
  using GetProp = int (*)(void*, unsigned long, unsigned long, long, long, int, unsigned long,
                          unsigned long*, int*, unsigned long*, unsigned long*,
                          unsigned char**);
  // Layouts from <X11/extensions/XRes.h>.
  struct ClientIdSpec {
    unsigned long client;
    unsigned int mask;
  };
  struct ClientIdValue {
    ClientIdSpec spec;
    long length;
    void* value;
  };
  using QueryIds = int (*)(void*, long, ClientIdSpec*, long*, ClientIdValue**);

  int xres_pid(unsigned long window) {
    if (!query_ids_ || !client_pid_ || !destroy_ids_) return -1;
    ClientIdSpec spec{window, 2 /*XRES_CLIENT_ID_PID_MASK*/};
    long count = 0;
    ClientIdValue* ids = nullptr;
    if (query_ids_(display_, 1, &spec, &count, &ids) != 0 || !ids) return -1;
    int pid = -1;
    for (long i = 0; i < count && pid <= 0; ++i) pid = client_pid_(&ids[i]);
    destroy_ids_(count, ids);
    return pid;
  }

  unsigned long read_long(unsigned long window, unsigned long property) {
    unsigned long type = 0, items = 0, after = 0;
    int format = 0;
    unsigned char* data = nullptr;
    if (get_prop_(display_, window, property, 0, 1, 0, 0 /*AnyPropertyType*/, &type, &format,
                  &items, &after, &data) != 0 ||
        !data) {
      return 0;
    }
    unsigned long value = 0;
    if (items >= 1 && format == 32) value = *reinterpret_cast<unsigned long*>(data);
    free_(data);
    return value;
  }

  void* lib_ = nullptr;
  void* display_ = nullptr;
  void* (*open_display_)(const char*) = nullptr;
  unsigned long (*root_)(void*) = nullptr;
  unsigned long (*atom_)(void*, const char*, int) = nullptr;
  GetProp get_prop_ = nullptr;
  int (*free_)(void*) = nullptr;
  unsigned long active_ = 0;
  unsigned long wm_pid_ = 0;
  void* xres_lib_ = nullptr;
  QueryIds query_ids_ = nullptr;
  int (*client_pid_)(void*) = nullptr;
  void (*destroy_ids_)(long, void*) = nullptr;
};

bool on_path(const char* tool) {
  const char* path = std::getenv("PATH");
  std::stringstream ss(path ? path : "/usr/bin:/bin");
  std::string dir;
  while (std::getline(ss, dir, ':')) {
    if (!dir.empty() && access((dir + "/" + tool).c_str(), X_OK) == 0) return true;
  }
  return false;
}

std::string run_quiet(const std::string& cmd) {
  std::string out;
  if (FILE* f = popen((cmd + " 2>/dev/null").c_str(), "r")) {
    char buf[4096];
    std::size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    pclose(f);
  }
  return out;
}

bool has_cap_sys_nice() {
  std::string s;
  if (!read_file("/proc/self/status", s)) return false;
  const auto pos = s.find("CapEff:");
  if (pos == std::string::npos) return false;
  const unsigned long long caps = std::strtoull(s.c_str() + pos + 7, nullptr, 16);
  return ((caps >> 23) & 1ull) != 0;  // CAP_SYS_NICE
}

class LinuxPlatform : public Platform {
 public:
  LinuxPlatform()
      : page_size_(static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE))),
        clk_tck_(static_cast<std::uint64_t>(sysconf(_SC_CLK_TCK))),
        kernel_ok_(kernel_version_at_least(kernel_release(), 5, 10)),
        cgroup_v2_(cgroup_v2()),
        can_renice_(geteuid() == 0 || has_cap_sys_nice()),
        ecores_(efficiency_cores()),
        sensors_(find_heat_sensors()) {
    if (clk_tck_ == 0) clk_tck_ = 100;
    borrow_desktop_env();
    pactl_ = on_path("pactl");
    if (std::getenv("HYPRLAND_INSTANCE_SIGNATURE")) {
      front_ = FrontSource::Hyprland;
    } else if (std::getenv("SWAYSOCK")) {
      front_ = FrontSource::Sway;
    } else if (std::getenv("WAYLAND_DISPLAY")) {
      front_ = FrontSource::WaylandOther;
    } else if (std::getenv("DISPLAY") && x11_.open()) {
      front_ = FrontSource::X11;
    }
    // Whose apps are "ours": the user, or under sudo the user who ran sudo.
    // A root service with no user behind it touches nobody's apps.
    owner_uid_ = static_cast<long>(getuid());
    if (geteuid() == 0) {
      const char* sudo_uid = std::getenv("SUDO_UID");
      owner_uid_ = sudo_uid ? std::atol(sudo_uid) : -1;
    }
  }

  std::string name() const override { return "Linux"; }
  bool can_trim() const override { return kernel_ok_; }

  std::string trim_note() const override {
    if (!kernel_ok_) {
      return "Trimming needs Linux kernel 5.10 or newer (process_madvise). "
             "This kernel is older, so autoswap only monitors.";
    }
    return "Uses process_madvise(MADV_PAGEOUT). Needs swap (a swap file on "
           "your NVMe) and root or CAP_SYS_NICE: run with sudo, or once run "
           "sudo setcap cap_sys_nice,cap_sys_ptrace+ep ./autoswap";
  }

  MemoryStatus memory_status() override {
    MemoryStatus m;
    std::string text;
    if (!read_file("/proc/meminfo", text)) return m;
    m.total_bytes = meminfo_bytes(text, "MemTotal");
    m.available_bytes = meminfo_bytes(text, "MemAvailable");
    m.swap_total_bytes = meminfo_bytes(text, "SwapTotal");
    const auto swap_free = meminfo_bytes(text, "SwapFree");
    m.swap_used_bytes =
        m.swap_total_bytes > swap_free ? m.swap_total_bytes - swap_free : 0;
    return m;
  }

  std::vector<ProcessInfo> list_processes() override {
    std::vector<ProcessInfo> out;
    DIR* dir = opendir("/proc");
    if (!dir) return out;
    while (dirent* e = readdir(dir)) {
      if (!std::isdigit(static_cast<unsigned char>(e->d_name[0]))) continue;
      ProcessInfo p;
      if (!read_stat(std::atoi(e->d_name), p)) continue;
      struct stat st {};
      const std::string dir = std::string("/proc/") + e->d_name;
      p.own = owner_uid_ >= 0 && stat(dir.c_str(), &st) == 0 &&
              static_cast<long>(st.st_uid) == owner_uid_;
      std::string io;
      if (p.own && read_file(dir + "/io", io)) p.io_bytes = parse_proc_io_bytes(io);
      if (p.own) {
        // Desktop helpers (portals, gvfs, input methods) live in /usr/libexec.
        char exe[PATH_MAX];
        const ssize_t n = readlink((dir + "/exe").c_str(), exe, sizeof(exe) - 1);
        p.os_process = n > 13 && std::strncmp(exe, "/usr/libexec/", 13) == 0;
      }
      out.push_back(std::move(p));
    }
    closedir(dir);
    return out;
  }

  // Hyprland and sway answer over their IPC sockets; X11 through
  // _NET_ACTIVE_WINDOW. GNOME and KDE on Wayland offer no public way.
  int foreground_pid() override {
    int pid = kForegroundUnknown;
    switch (front_) {
      case FrontSource::Hyprland: pid = hyprland_front(); break;
      case FrontSource::Sway: pid = sway_front(); break;
      case FrontSource::X11: pid = x11_.front(); break;
      default: break;
    }
    // A sandboxed (Flatpak) client can report a pid from its own namespace,
    // which on the host is some other process. Only one of the user's own
    // processes can be the app in front; anything else counts as unknown.
    if (pid > 0 && owner_of(pid) != owner_uid_) return kForegroundUnknown;
    return pid;
  }

  std::vector<int> busy_pids(const std::vector<int>& candidates) override {
    std::vector<int> out;
    std::vector<int> playing;
    if (pactl_) {
      for (const char* what : {"sink-inputs", "source-outputs"}) {
        const auto pids = parse_pactl_active_pids(
            run_quiet(std::string("pactl -f json list ") + what));
        playing.insert(playing.end(), pids.begin(), pids.end());
      }
    }
    for (int pid : candidates) {
      bool busy = std::find(playing.begin(), playing.end(), pid) != playing.end();
      const std::string fd_dir = "/proc/" + std::to_string(pid) + "/fd";
      if (!busy) {
        for (const auto& fd : list_dir(fd_dir)) {
          char target[PATH_MAX];
          const ssize_t n = readlink((fd_dir + "/" + fd).c_str(), target, sizeof(target) - 1);
          if (n <= 0) continue;
          target[n] = '\0';
          if (std::strncmp(target, "/dev/snd/pcm", 12) == 0 ||
              std::strncmp(target, "/dev/video", 10) == 0) {
            busy = true;
            break;
          }
        }
      }
      if (busy) out.push_back(pid);
    }
    return out;
  }
  int self_pid() override { return static_cast<int>(getpid()); }

  TrimResult trim(int pid) override {
    TrimResult r;
    r.bytes_before = rss_of(pid);

    const long pidfd = syscall(SYS_pidfd_open, pid, 0);
    if (pidfd < 0) {
      r.message = errno == ESRCH ? "process has exited" : std::strerror(errno);
      return r;
    }

    std::vector<iovec> ranges = anonymous_ranges(pid);
    bool advised = false;
    bool fatal = false;
    int last_errno = 0;
    const std::size_t kBatch = 512;  // kernel limit is 1024 (UIO_MAXIOV)

    for (std::size_t i = 0; i < ranges.size() && !fatal;) {
      const std::size_t n = std::min(kBatch, ranges.size() - i);
      const long got = syscall(SYS_process_madvise, pidfd, &ranges[i], n,
                               MADV_PAGEOUT, 0u);
      if (got >= 0) {
        // Newer kernels stop at a range they cannot page out (locked or
        // device memory) and return the bytes done so far; skip that range.
        std::size_t done = 0;
        auto left = static_cast<std::uint64_t>(got);
        while (done < n && left >= ranges[i + done].iov_len) {
          left -= ranges[i + done].iov_len;
          ++done;
        }
        if (done > 0) advised = true;
        i += (done < n) ? done + 1 : n;
        continue;
      }
      last_errno = errno;
      if (last_errno == EPERM || last_errno == ESRCH || last_errno == ENOSYS ||
          last_errno == EBADF) {
        fatal = true;
        break;
      }
      // Kernel 5.10-5.x returns an error without saying how far it got:
      // retry this batch one range at a time.
      for (std::size_t k = 0; k < n; ++k) {
        if (syscall(SYS_process_madvise, pidfd, &ranges[i + k], 1,
                    MADV_PAGEOUT, 0u) >= 0) {
          advised = true;
        } else {
          last_errno = errno;
        }
      }
      i += n;
    }
    close(static_cast<int>(pidfd));

    r.bytes_after = rss_of(pid);
    r.ok = advised && !fatal;
    if (!r.ok) {
      if (ranges.empty()) {
        r.message = "no anonymous memory to page out";
      } else if (last_errno == EPERM) {
        r.message =
            "permission denied: run with sudo or give autoswap CAP_SYS_NICE "
            "(see README)";
      } else if (last_errno == ESRCH) {
        r.message = "process has exited";
      } else {
        r.message = std::strerror(last_errno);
      }
    }
    return r;
  }

  void lower_own_priority() override {
    setpriority(PRIO_PROCESS, 0, 10);
#ifdef SYS_ioprio_set
    // Best-effort class, lowest level: our swap writes yield to the game's
    // and editor's disk reads.
    const int kWhoProcess = 1, kClassBestEffort = 2, kLowest = 7;
    syscall(SYS_ioprio_set, kWhoProcess, 0, (kClassBestEffort << 13) | kLowest);
#endif
  }

  SystemReport system_report() override {
    SystemReport r;
    r.os = "Linux";
    std::string text;
    if (read_file("/etc/os-release", text)) r.os_version = os_release_pretty_name(text);
    if (r.os_version.empty()) r.os_version = "Linux";
    utsname u{};
    if (uname(&u) == 0) {
      r.kernel = u.release;
      r.arch = u.machine;
    }
    if (read_file("/sys/class/dmi/id/product_name", text)) {
      r.model = trimmed(text);
    } else if (read_file("/proc/device-tree/model", text)) {
      r.model = trimmed(text.c_str());  // Raspberry Pi and other boards
    }
    if (read_file("/proc/cpuinfo", text)) r.cpu_name = cpuinfo_model_name(text);
    r.cpu_count = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
    r.memory = memory_status();
    if (read_file("/proc/swaps", text)) {
      for (const auto& e : parse_proc_swaps(text)) {
        SwapArea a;
        a.where = e.path;
        a.size_bytes = e.size_bytes;
        a.device = whole_disk(block_device_of(e));
        a.kind = disk_kind_for_block(a.device, rotational_of(a.device));
        r.swap_areas.push_back(a);
      }
    }
    r.can_trim = can_trim();
    r.trim_note = trim_note();
    r.has_permission = geteuid() == 0 || has_cap_sys_nice();
    fill_features(*this, r);
    return r;
  }

  FeatureSupport support(Feature f) override {
    switch (f) {
      case Feature::Foreground:
        return foreground_support();
      case Feature::HotLimit:
        if (cgroup_v2_ || can_renice_) return {true, "CPU cap or idle priority when hot"};
        return {false, "needs cgroup v2 or CAP_SYS_NICE"};
      case Feature::Eco:
      case Feature::Boost:
        if (owner_uid_ < 0) return {false, "running as root with no user behind it (use sudo or setcap)"};
        if (cgroup_v2_ && can_renice_) {
          return {true, f == Feature::Eco ? "app scopes (cgroup v2) and process priority"
                                          : "raises the app in use (cgroup v2 / priority)"};
        }
        if (cgroup_v2_) {
          return {true, "only apps in their own systemd scope; for the rest run "
                        "sudo setcap cap_sys_nice,cap_sys_ptrace+ep ./autoswap"};
        }
        if (can_renice_) return {true, "process priority (no cgroup v2)"};
        return {false, "needs cgroup v2 or CAP_SYS_NICE"};
      case Feature::Freeze:
        if (owner_uid_ >= 0 && cgroup_v2_) {
          return {true, "pauses apps that have their own systemd scope"};
        }
        return {false, "needs cgroup v2 (systemd desktops have it)"};
      case Feature::Heat:
        if (!sensors_.empty()) return {true, "CPU temperature sensor"};
        return {false, "no CPU temperature sensor found"};
      case Feature::PowerMeter:
        if (!battery_dir().empty()) return {true, "battery draw (on battery only)"};
        if (access("/sys/class/powercap/intel-rapl:0/energy_uj", R_OK) == 0) {
          return {true, "CPU package watts (RAPL)"};
        }
        return {false, "no battery, and RAPL needs root"};
      case Feature::Busy:
        return {true, "sees apps playing sound (PulseAudio/PipeWire) or using the camera"};
    }
    return {false, "not supported here"};
  }

  CpuTimes cpu_times() override {
    std::string text;
    return read_file("/proc/stat", text) ? parse_proc_stat_cpu(text) : CpuTimes{};
  }

  PowerSource power_source() override {
    bool battery_draining = false;
    for (const auto& d : list_dir("/sys/class/power_supply")) {
      const std::string dir = "/sys/class/power_supply/" + d;
      const std::string type = read_trimmed(dir + "/type");
      if (type == "Mains" && read_trimmed(dir + "/online") == "1") return PowerSource::Charger;
      if (type == "Battery" && read_trimmed(dir + "/status") == "Discharging") {
        battery_draining = true;
      }
    }
    return battery_draining ? PowerSource::Battery : PowerSource::Unknown;
  }

  HeatLevel heat_level() override {
    double temp = -1;
    return hottest(temp);
  }

  PowerReading power_reading() override {
    PowerReading r;
    r.heat = hottest(r.temp_c);
    r.source = power_source();
    const std::string bat = battery_dir();
    if (!bat.empty() && read_trimmed(bat + "/status") == "Discharging") {
      const double p = std::atof(read_trimmed(bat + "/power_now").c_str());
      const double i = std::atof(read_trimmed(bat + "/current_now").c_str());
      const double v = std::atof(read_trimmed(bat + "/voltage_now").c_str());
      if (p > 0) r.system_watts = p / 1e6;
      else if (i > 0 && v > 0) r.system_watts = i * v / 1e12;
    }
    const std::string energy = read_trimmed("/sys/class/powercap/intel-rapl:0/energy_uj");
    if (!energy.empty()) {
      const std::uint64_t now_uj = std::strtoull(energy.c_str(), nullptr, 10);
      const auto now = std::chrono::steady_clock::now();
      if (last_energy_uj_ > 0) {
        const double s = std::chrono::duration<double>(now - last_energy_time_).count();
        std::uint64_t delta = now_uj - last_energy_uj_;
        if (now_uj < last_energy_uj_) {
          const std::uint64_t range = std::strtoull(
              read_trimmed("/sys/class/powercap/intel-rapl:0/max_energy_range_uj").c_str(),
              nullptr, 10);
          delta = range + now_uj - last_energy_uj_;
        }
        if (s > 0.05) r.cpu_watts = static_cast<double>(delta) / 1e6 / s;
      }
      last_energy_uj_ = now_uj;
      last_energy_time_ = now;
    }
    return r;
  }

  bool apply(const ProcessInfo& p, ChangeKind kind, Change& out,
             std::string& error) override {
    const std::string scope = cgroup_v2_ ? own_scope_of(p.pid, owner_uid_) : std::string();
    std::string old;
    auto via_scope = [&](const char* file, const std::string& value) {
      if (scope.empty() || !swap_cgroup_value(scope, file, value, old)) return false;
      for (char& c : old) {
        if (c == ' ') c = '_';
      }
      out.undo = "cg=" + scope + ";file=" + file + ";old=" + old;
      return true;
    };
    switch (kind) {
      case ChangeKind::Eco:
        if (via_scope("cpu.weight", "10")) return true;
        return set_threads(p.pid, 19, true, out, error);
      case ChangeKind::EcoHot:
        if (via_scope("cpu.max", "25000 100000")) return true;
        return idle_threads(p.pid, out, error);
      case ChangeKind::Boost:
        if (via_scope("cpu.weight", "300")) return true;
        return set_threads(p.pid, -5, false, out, error);
      case ChangeKind::Freeze:
        if (via_scope("cgroup.freeze", "1")) return true;
        error = "has no systemd scope of its own (started from a terminal?), so it is not frozen";
        return false;
    }
    error = "unknown change";
    return false;
  }

  // Undo records come from a state file, so they are checked before use:
  // only the user's own app scopes and processes, only safe values.
  bool restore(const Change& c, std::string& error) override {
    auto f = undo_fields(c.undo);
    if (f.count("cg")) {
      // A scope outlives the process that started it: undo it whatever the pid.
      const std::string& file = f["file"];
      if (!user_app_scope(f["cg"], owner_uid_) ||
          (file != "cpu.weight" && file != "cpu.max" && file != "cgroup.freeze")) {
        error = "bad undo record";
        return false;
      }
      std::string old = f["old"];
      for (char& ch : old) {
        if (ch == '_') ch = ' ';
      }
      const std::string path = kCgroupRoot + f["cg"] + "/" + file;
      if (access(path.c_str(), F_OK) != 0) return true;  // scope gone with the app
      if (write_file(path, old)) return true;
      error = std::string("could not write ") + path;
      return false;
    }
    // Per-process records: only the same process (pid not reused), owned by
    // the user autoswap works for.
    const std::uint64_t now_start = start_ticks_of(c.pid);
    if (now_start == 0 || now_start != c.start_time || owner_of(c.pid) != owner_uid_) {
      return true;  // gone, reused, or not ours: nothing of ours to undo
    }
    if (f.count("nice")) {
      const int nice = std::atoi(f["nice"].c_str());
      if (nice < 0 || nice > 19) {
        error = "bad undo record";
        return false;
      }
      const bool has_io = f.count("io") > 0;
      const int io = has_io ? std::atoi(f["io"].c_str()) : -1;
      if (has_io && !safe_ioprio(io)) {
        error = "bad undo record";
        return false;
      }
      const std::vector<int> aff = parse_cpu_list(f["aff"]);
      bool ok = true;
      for (int tid : threads_of(c.pid)) {
        if (setpriority(PRIO_PROCESS, static_cast<id_t>(tid), nice) != 0 && errno != ESRCH) ok = false;
        if (has_io) ioprio_set_tid(tid, io);
        if (!aff.empty()) set_affinity(tid, aff);
      }
      if (!ok) error = std::strerror(errno);
      return ok;
    }
    if (f.count("sched")) {
      for (int tid : threads_of(c.pid)) {
        if (sched_getscheduler(tid) == SCHED_IDLE) {
          sched_param sp{};
          sched_setscheduler(tid, SCHED_OTHER, &sp);
        }
      }
      return true;
    }
    return true;
  }

  std::uint64_t start_time_of(int pid) override { return start_ticks_of(pid); }

  // Clock ticks since boot, the unit of /proc/<pid>/stat's start time.
  std::uint64_t now_stamp() override {
    timespec ts{};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) return 0;
    return static_cast<std::uint64_t>(ts.tv_sec) * clk_tck_ +
           static_cast<std::uint64_t>(ts.tv_nsec) * clk_tck_ / 1000000000ull;
  }

  bool outlives_process(const Change& c) override { return c.undo.rfind("cg=", 0) == 0; }

  bool wait_for_exit(int pid) override {
    const long fd = syscall(SYS_pidfd_open, pid, 0);
    if (fd >= 0) {
      pollfd pfd{static_cast<int>(fd), POLLIN, 0};
      int n;
      do {
        n = poll(&pfd, 1, -1);
      } while (n < 0 && errno == EINTR);
      close(static_cast<int>(fd));
      return n > 0;
    }
    if (errno == ESRCH) return true;
    // Kernel before 5.3: check twice a second.
    while (kill(pid, 0) == 0 || errno == EPERM) {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return true;
  }

  std::string self_exe_path() override {
    char buf[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return {};
    buf[n] = '\0';
    return buf;
  }

  bool spawn_detached(const std::vector<std::string>& argv) override {
    return posix_spawn_detached(argv);
  }

 private:
  // Per-thread nice (and for eco: lowest I/O priority, efficiency cores).
  // Remembers the main thread's values; undoing needs CAP_SYS_NICE.
  bool set_threads(int pid, int nice, bool eco, Change& out, std::string& error) {
    if (!can_renice_) {
      error = "needs CAP_SYS_NICE to undo; run ./run.sh or "
              "sudo setcap cap_sys_nice,cap_sys_ptrace+ep ./autoswap";
      return false;
    }
    errno = 0;
    const int old_nice = getpriority(PRIO_PROCESS, static_cast<id_t>(pid));
    if (errno != 0) {
      error = std::strerror(errno);
      return false;
    }
    if (old_nice < 0) {
      // Raised on purpose by its owner (or root): leave it as it is. This
      // also keeps every undo value in 0..19.
      error = "already runs at a raised priority";
      return false;
    }
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(pid), nice) != 0) {
      error = errno == EPERM ? "not allowed" : std::strerror(errno);
      return false;
    }
    out.undo = "nice=" + std::to_string(old_nice);
    int old_io = -1;
    std::vector<int> old_aff;
    if (eco) {
      old_io = ioprio_get_tid(pid);
      if (old_io >= 0 && safe_ioprio(old_io)) out.undo += ";io=" + std::to_string(old_io);
      if (!ecores_.empty()) {
        cpu_set_t set;
        CPU_ZERO(&set);
        if (sched_getaffinity(pid, sizeof(set), &set) == 0) {
          for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (CPU_ISSET(cpu, &set)) old_aff.push_back(cpu);
          }
          out.undo += ";aff=" + join_ints(old_aff);
        }
      }
    }
    for (int tid : threads_of(pid)) {
      setpriority(PRIO_PROCESS, static_cast<id_t>(tid), nice);
      if (eco) {
        ioprio_set_tid(tid, (2 << 13) | 7);  // best effort, lowest
        if (!old_aff.empty()) set_affinity(tid, ecores_);
      }
    }
    return true;
  }

  // Hot without a scope: SCHED_IDLE on normal threads (never real-time ones).
  bool idle_threads(int pid, Change& out, std::string& error) {
    if (!can_renice_) {
      error = "needs CAP_SYS_NICE to undo";
      return false;
    }
    bool any = false;
    for (int tid : threads_of(pid)) {
      const int policy = sched_getscheduler(tid);
      if (policy != SCHED_OTHER && policy != SCHED_BATCH) continue;
      sched_param sp{};
      if (sched_setscheduler(tid, SCHED_IDLE, &sp) == 0) any = true;
    }
    if (!any) {
      error = "could not lower its threads";
      return false;
    }
    out.undo = "sched=idle";
    return true;
  }

  static void set_affinity(int tid, const std::vector<int>& cpus) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int cpu : cpus) {
      if (cpu >= 0 && cpu < CPU_SETSIZE) CPU_SET(cpu, &set);
    }
    sched_setaffinity(tid, sizeof(set), &set);
  }

  HeatLevel hottest(double& temp_c) const {
    HeatLevel level = HeatLevel::Unknown;
    temp_c = -1;
    for (const auto& s : sensors_) {
      const std::string v = read_trimmed(s.input);
      if (v.empty()) continue;
      const double t = std::atof(v.c_str()) / 1000.0;
      temp_c = std::max(temp_c, t);
      level = std::max(level, heat_from_temperature(t, s.critical_c));
    }
    return level;
  }

  static std::string battery_dir() {
    for (const auto& d : list_dir("/sys/class/power_supply")) {
      const std::string dir = "/sys/class/power_supply/" + d;
      if (read_trimmed(dir + "/type") == "Battery") return dir;
    }
    return {};
  }

  bool read_stat(int pid, ProcessInfo& p) const {
    std::string stat;
    if (!read_file("/proc/" + std::to_string(pid) + "/stat", stat)) return false;
    // The name sits in parentheses and may itself contain spaces or ')'.
    const auto open = stat.find('(');
    const auto close = stat.rfind(')');
    if (open == std::string::npos || close == std::string::npos ||
        close + 2 > stat.size()) {
      return false;
    }
    p.pid = pid;
    p.name = stat.substr(open + 1, close - open - 1);
    p.name_truncated = p.name.size() >= 15;  // TASK_COMM_LEN - 1

    // Fields after the name, numbered as in `man 5 proc`: 3 = state,
    // 14 = utime, 15 = stime, 24 = rss (pages).
    std::istringstream is(stat.substr(close + 2));
    std::string state;
    is >> state;
    long long field[25] = {};
    for (int k = 4; k <= 24 && is; ++k) is >> field[k];
    if (!is) return false;

    p.ppid = static_cast<int>(field[4]);
    p.start_time = field[22] > 0 ? static_cast<std::uint64_t>(field[22]) : 0;
    const auto ticks = static_cast<std::uint64_t>(field[14] + field[15]);
    p.cpu_time_ms = ticks * 1000ull / clk_tck_;
    p.rss_bytes = field[24] > 0 ? static_cast<std::uint64_t>(field[24]) * page_size_ : 0;
    return true;
  }

  std::uint64_t rss_of(int pid) const {
    std::string statm;
    if (!read_file("/proc/" + std::to_string(pid) + "/statm", statm)) return 0;
    std::istringstream is(statm);
    std::uint64_t size = 0, resident = 0;
    is >> size >> resident;
    return resident * page_size_;
  }

  // Private anonymous memory (heap, stacks, malloc arenas): what swap holds.
  // File-backed pages are left to the kernel; it can drop clean ones cheaply.
  static std::vector<iovec> anonymous_ranges(int pid) {
    std::vector<iovec> out;
    std::ifstream maps("/proc/" + std::to_string(pid) + "/maps");
    std::string line;
    while (std::getline(maps, line)) {
      std::istringstream ls(line);
      std::string range, perms, offset, dev;
      unsigned long long inode = 0;
      ls >> range >> perms >> offset >> dev >> inode;
      std::string path;
      std::getline(ls >> std::ws, path);

      if (perms.size() < 4 || perms[3] != 'p') continue;  // private only
      if (perms.compare(0, 3, "---") == 0) continue;      // guard pages
      const bool anonymous =
          inode == 0 &&
          (path.empty() || path == "[heap]" || path.rfind("[stack", 0) == 0 ||
           path.rfind("[anon:", 0) == 0);
      if (!anonymous) continue;

      const auto dash = range.find('-');
      if (dash == std::string::npos) continue;
      const auto start = std::strtoull(range.c_str(), nullptr, 16);
      const auto end = std::strtoull(range.c_str() + dash + 1, nullptr, 16);
      if (end <= start) continue;
      iovec v{};
      v.iov_base = reinterpret_cast<void*>(static_cast<std::uintptr_t>(start));
      v.iov_len = static_cast<std::size_t>(end - start);
      out.push_back(v);
    }
    return out;
  }

  std::uint64_t page_size_;
  std::uint64_t clk_tck_;
  bool kernel_ok_;
  bool cgroup_v2_;
  bool can_renice_;
  std::vector<int> ecores_;
  std::vector<HeatSensor> sensors_;
  long owner_uid_ = -1;
  FrontSource front_ = FrontSource::None;
  X11Front x11_;
  bool pactl_ = false;

  FeatureSupport foreground_support() const {
    switch (front_) {
      case FrontSource::Hyprland: return {true, "Hyprland (IPC socket)"};
      case FrontSource::Sway: return {true, "sway (IPC socket)"};
      case FrontSource::X11: return {true, "X11 (_NET_ACTIVE_WINDOW)"};
      case FrontSource::WaylandOther:
        return {false, "GNOME/KDE on Wayland: no public way to see the app in front "
                       "(log in to an X11 session, or use sway or Hyprland)"};
      case FrontSource::None: break;
    }
    return {false, "no desktop session found (DISPLAY and WAYLAND_DISPLAY are not set)"};
  }
  // RAPL reading from the previous power_reading() call.
  std::uint64_t last_energy_uj_ = 0;
  std::chrono::steady_clock::time_point last_energy_time_{};
};

}  // namespace

std::unique_ptr<Platform> make_platform() {
  return std::make_unique<LinuxPlatform>();
}

}  // namespace autoswap

#endif  // __linux__
