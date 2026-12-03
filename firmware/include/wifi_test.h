#pragma once

// WiFi hardware test — env:ori_wifi_test only (excluded from env:ori by
// build_src_filter). Runs WiFi load on top of the normal firmware so WiFi, the
// RGB LCD and the iPhone BLE link can be checked together before the WiFi
// pivot builds on them (.claude/memory.md). Driven from the PC by
// tools/wifi_hw_test.py; see wifi_test.cpp for the serial protocol.

namespace wifi_test {

// Call once at the end of setup(), after ble_manager::init(). Starts the load
// immediately if a saved config says the test was running before a reboot.
void init();

// Call every loop() iteration, before lv_timer_handler(). Reads config lines
// from Serial, refreshes the on-screen stats, prints the stats line.
void poll();

}  // namespace wifi_test
