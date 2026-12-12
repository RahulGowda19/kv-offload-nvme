#include <string>

#include "autoswap/win_parse.h"
#include "check.h"

using namespace autoswap;

TEST(win_consent_store_key_to_path) {
  CHECK_EQ(consent_store_key_to_path("C:#Program Files#Zoom#bin#Zoom.exe"),
           std::string("C:\\Program Files\\Zoom\\bin\\Zoom.exe"));
  CHECK_EQ(consent_store_key_to_path(""), std::string());
}

TEST(win_command_line_quotes_arguments) {
  CHECK_EQ(windows_command_line({"C:\\Apps\\autoswap.exe", "guard", "42",
                                 "C:\\Users\\Me Too\\AppData\\autoswap\\state.txt"}),
           std::string("\"C:\\Apps\\autoswap.exe\" \"guard\" \"42\" "
                       "\"C:\\Users\\Me Too\\AppData\\autoswap\\state.txt\""));
  CHECK_EQ(windows_command_line({"a\"b", "c\\"}), std::string("\"a\\\"b\" \"c\\\\\""));
}
