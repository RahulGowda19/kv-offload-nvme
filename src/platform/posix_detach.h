#pragma once

// Shared by the Linux and macOS backends: start a program fully detached
// (own session, no terminal, stdio on /dev/null), as the guard process needs
// to outlive the terminal that started autoswap.

#if !defined(_WIN32)

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <string>
#include <vector>

namespace autoswap {

inline bool posix_spawn_detached(const std::vector<std::string>& argv) {
  if (argv.empty() || argv[0].empty()) return false;
  std::vector<char*> args;
  args.reserve(argv.size() + 1);
  for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
  args.push_back(nullptr);

  const pid_t first = fork();
  if (first < 0) return false;
  if (first == 0) {
    setsid();
    if (fork() != 0) _exit(0);  // the grandchild is adopted by init
    const int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, 0);
      dup2(devnull, 1);
      dup2(devnull, 2);
      if (devnull > 2) close(devnull);
    }
    execv(args[0], args.data());
    _exit(127);
  }
  int status = 0;
  waitpid(first, &status, 0);
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

}  // namespace autoswap

#endif
