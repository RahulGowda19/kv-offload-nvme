cmake_minimum_required(VERSION 3.16)
project(autoswap VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(WARNING "autoswap is built with clang; ${CMAKE_CXX_COMPILER_ID} is not tested.")
endif()

# Each platform file compiles to nothing on the other systems.
add_library(autoswap_core STATIC
  src/config.cpp
  src/policy.cpp
  src/engine.cpp
  src/sysinfo.cpp
  src/gate.cpp
  src/group.cpp
  src/power.cpp
  src/state.cpp
  src/power_manager.cpp
  src/linux_parse.cpp
  src/win_parse.cpp
  src/platform/linux.cpp
  src/platform/macos.cpp
  src/platform/windows.cpp
)
target_include_directories(autoswap_core PUBLIC include)

if(MSVC)  # clang-cl
  target_compile_options(autoswap_core PUBLIC /W4)
else()
  target_compile_options(autoswap_core PUBLIC -Wall -Wextra -Wpedantic)
endif()
if(WIN32)
  target_link_libraries(autoswap_core PUBLIC psapi user32 advapi32 powrprof ole32)
elseif(APPLE)
  target_link_libraries(autoswap_core PUBLIC "-framework CoreFoundation"
    "-framework CoreGraphics" "-framework IOKit" "-framework CoreAudio")
else()
  target_link_libraries(autoswap_core PUBLIC ${CMAKE_DL_LIBS})
endif()

add_executable(autoswap src/main.cpp)
target_link_libraries(autoswap PRIVATE autoswap_core)

option(AUTOSWAP_BUILD_TESTS "Build the unit tests" ON)
if(AUTOSWAP_BUILD_TESTS)
  enable_testing()
  add_executable(autoswap_tests
    tests/test_main.cpp
    tests/test_policy.cpp
    tests/test_config.cpp
    tests/test_engine.cpp
    tests/test_platform.cpp
    tests/test_sysinfo.cpp
    tests/test_gate.cpp
    tests/test_group.cpp
    tests/test_power.cpp
    tests/test_state.cpp
    tests/test_power_manager.cpp
    tests/test_linux_parse.cpp
    tests/test_win_parse.cpp
    tests/test_power_safety.cpp
  )
  target_include_directories(autoswap_tests PRIVATE tests)
  target_link_libraries(autoswap_tests PRIVATE autoswap_core)
  add_test(NAME autoswap_tests COMMAND autoswap_tests)
endif()

install(TARGETS autoswap RUNTIME DESTINATION bin)
