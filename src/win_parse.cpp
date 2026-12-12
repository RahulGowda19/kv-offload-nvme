#include "autoswap/win_parse.h"

namespace autoswap {

std::string consent_store_key_to_path(const std::string& key) {
  std::string out = key;
  for (char& c : out) {
    if (c == '#') c = '\\';
  }
  return out;
}

bool allowed_priority_class(unsigned long priority_class) {
  return priority_class == 0x40 /*IDLE*/ || priority_class == 0x4000 /*BELOW_NORMAL*/ ||
         priority_class == 0x20 /*NORMAL*/ || priority_class == 0x8000 /*ABOVE_NORMAL*/;
}

std::string windows_command_line(const std::vector<std::string>& args) {
  std::string out;
  for (const auto& arg : args) {
    if (!out.empty()) out += ' ';
    out += '"';
    std::size_t backslashes = 0;
    for (char c : arg) {
      if (c == '\\') {
        ++backslashes;
        continue;
      }
      if (c == '"') {
        out.append(backslashes * 2 + 1, '\\');
      } else {
        out.append(backslashes, '\\');
      }
      backslashes = 0;
      out += c;
    }
    out.append(backslashes * 2, '\\');  // before the closing quote
    out += '"';
  }
  return out;
}

}  // namespace autoswap
