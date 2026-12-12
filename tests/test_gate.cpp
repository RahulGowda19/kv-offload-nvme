#include <string>

#include "autoswap/gate.h"
#include "check.h"

using namespace autoswap;

namespace {
const PowerSource kCharger = PowerSource::Charger;
}

TEST(gate_stays_closed_when_calm) {
  ResourceGate g(70, 50);
  CHECK(!g.update({20, HeatLevel::Normal, kCharger}, 0));
  CHECK_EQ(g.reason(), std::string("calm"));
}

TEST(gate_opens_after_two_busy_scans) {
  ResourceGate g(70, 50);
  CHECK(!g.update({75, HeatLevel::Normal, kCharger}, 0));
  CHECK(g.update({75, HeatLevel::Normal, kCharger}, 2));
  CHECK_EQ(g.reason(), std::string("CPU 75% busy"));
}

TEST(gate_opens_at_once_on_battery_or_heat) {
  ResourceGate a(70, 50), b(70, 50);
  CHECK(a.update({5, HeatLevel::Normal, PowerSource::Battery}, 0));
  CHECK_EQ(a.reason(), std::string("on battery"));
  CHECK(b.update({5, HeatLevel::Warm, kCharger}, 0));
  CHECK_EQ(b.reason(), std::string("warm"));
}

TEST(gate_closes_only_after_30s_calm) {
  ResourceGate g(70, 50);
  g.update({5, HeatLevel::Hot, kCharger}, 0);
  CHECK(g.update({5, HeatLevel::Normal, kCharger}, 2));  // calm starts
  CHECK(g.update({5, HeatLevel::Normal, kCharger}, 31));
  CHECK(!g.update({5, HeatLevel::Normal, kCharger}, 32));
}

TEST(gate_holds_between_low_and_high) {
  ResourceGate g(70, 50);
  g.update({80, HeatLevel::Normal, kCharger}, 0);
  g.update({80, HeatLevel::Normal, kCharger}, 2);
  CHECK(g.update({60, HeatLevel::Normal, kCharger}, 100));
}

TEST(gate_busy_scan_restarts_calm_timer) {
  ResourceGate g(70, 50);
  g.update({5, HeatLevel::Warm, kCharger}, 0);
  g.update({5, HeatLevel::Normal, kCharger}, 2);
  g.update({5, HeatLevel::Warm, kCharger}, 20);
  CHECK(g.update({5, HeatLevel::Normal, kCharger}, 40));  // calm since 40 only
}

TEST(gate_lists_every_reason) {
  ResourceGate g(70, 50);
  CHECK(g.update({5, HeatLevel::Hot, PowerSource::Battery}, 0));
  CHECK_EQ(g.reason(), std::string("on battery, hot"));
}

TEST(heat_smoother_rises_at_once_and_drops_after_30s) {
  HeatSmoother h;
  CHECK(h.update(HeatLevel::Hot, 0) == HeatLevel::Hot);
  CHECK(h.update(HeatLevel::Normal, 1) == HeatLevel::Hot);
  CHECK(h.update(HeatLevel::Normal, 31) == HeatLevel::Normal);
}

TEST(heat_from_temperature_uses_critical_point) {
  CHECK(heat_from_temperature(70, 100) == HeatLevel::Normal);
  CHECK(heat_from_temperature(85, 100) == HeatLevel::Warm);
  CHECK(heat_from_temperature(91, 100) == HeatLevel::Hot);
  CHECK(heat_from_temperature(85, 0) == HeatLevel::Warm);
  CHECK(heat_from_temperature(75, 90) == HeatLevel::Warm);
  CHECK(heat_from_temperature(-1, 100) == HeatLevel::Unknown);
}

TEST(heat_from_pressure_maps_macos_levels) {
  CHECK(heat_from_pressure(-1) == HeatLevel::Unknown);
  CHECK(heat_from_pressure(0) == HeatLevel::Normal);
  CHECK(heat_from_pressure(1) == HeatLevel::Warm);
  CHECK(heat_from_pressure(4) == HeatLevel::Hot);
}

TEST(clock_throttle_needs_three_slow_busy_samples) {
  ClockThrottleDetector d;
  CHECK(d.update(2000, 4000, 90) == HeatLevel::Normal);
  CHECK(d.update(2000, 4000, 90) == HeatLevel::Normal);
  CHECK(d.update(2000, 4000, 90) == HeatLevel::Hot);
  CHECK(d.update(3900, 4000, 90) == HeatLevel::Normal);
  CHECK(d.update(2000, 4000, 30) == HeatLevel::Normal);  // idle: power saving
}

TEST(cpu_percent_between_counts_busy_share) {
  CHECK_EQ(cpu_percent_between({100, 1000}, {400, 2000}), 30.0);
  CHECK_EQ(cpu_percent_between({100, 1000}, {100, 1000}), 0.0);
}

TEST(heat_labels) {
  CHECK_EQ(std::string(heat_label(HeatLevel::Warm)), std::string("warm"));
  CHECK_EQ(std::string(heat_label(HeatLevel::Unknown)), std::string("unknown"));
}
