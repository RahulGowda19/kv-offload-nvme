#pragma once

// Pure helpers for the Windows backend; they compile on every OS so the unit
// tests run everywhere.

#include <string>
#include <vector>

namespace autoswap {

// Camera/microphone privacy store key name -> exe path ('#' stands for '\').
std::string consent_store_key_to_path(const std::string& key);

// Quotes each argument the way CommandLineToArgvW reads it back.
std::string windows_command_line(const std::vector<std::string>& args);

// Priority classes restore may set: idle, below normal, normal, above
// normal. Never high or real time.
bool allowed_priority_class(unsigned long priority_class);

}  // namespace autoswap
