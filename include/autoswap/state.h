#pragma once

// Crash safety: every change autoswap makes to an app is written to a small
// state file, so the guard process, the next start, or `autoswap reset` can
// put every app back to normal even if autoswap itself was killed.

#include <cstdint>
#include <string>
#include <vector>

#include "autoswap/platform.h"
#include "autoswap/types.h"

namespace autoswap {

const char* change_kind_name(ChangeKind k);  // "eco", "eco-hot", "boost", "freeze"
bool change_kind_from_name(const std::string& name, ChangeKind& out);

// "autoswap-state 1", then one line per change:
// pid <tab> start_time <tab> kind <tab> name <tab> undo
std::string serialize_changes(const std::vector<Change>& changes);
// Skips malformed lines; empty when the header is wrong.
std::vector<Change> parse_changes(const std::string& text);

// Linux: $XDG_RUNTIME_DIR/autoswap.state, /run/autoswap.state as root,
// else /tmp/autoswap-<uid>.state. macOS: $TMPDIR/autoswap.state.
// Windows: %LOCALAPPDATA%\autoswap\state.txt.
std::string default_state_path();

class StateStore {
 public:
  explicit StateStore(std::string path);
  const std::string& path() const { return path_; }
  // Writes atomically (temp file + rename). An empty list removes the file.
  bool save(const std::vector<Change>& changes) const;
  // Empty when missing, unreadable, or (POSIX) not a regular file owned by
  // this user, so a planted file cannot steer what gets "restored".
  std::vector<Change> load() const;
  void clear() const;

 private:
  std::string path_;
};

// Only one `autoswap run` at a time: a second one would undo the first
// one's changes and overwrite its crash record.
class InstanceLock {
 public:
  explicit InstanceLock(std::string state_path);
  ~InstanceLock();
  InstanceLock(const InstanceLock&) = delete;
  InstanceLock& operator=(const InstanceLock&) = delete;
  bool acquire();
  void release();

 private:
  std::string path_;
  std::intptr_t handle_ = -1;  // POSIX fd, or Windows HANDLE
};

struct RestoreOutcome {
  int restored = 0;
  int gone = 0;    // process exited, or its pid now belongs to another app
  int failed = 0;  // kept in the file so `autoswap reset` can try again
  std::vector<std::string> messages;
};

// Undoes the saved changes, newest first, skipping processes that are gone
// or whose pid was reused. Only failed changes stay in the file.
RestoreOutcome restore_saved(Platform& platform, const StateStore& store);

}  // namespace autoswap
