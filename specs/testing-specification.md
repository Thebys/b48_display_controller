# B48 Display Controller - Testing

The on-device self-tests (`run_tests_on_startup`) and the diagnostic display modes (time test, character test,
IBIS probe) were removed in December 2026; the option is still accepted and ignored.

- **Host unit tests:** `scripts/run_host_tests.sh` builds `tests/host/*.cpp` with a plain C++20 compiler.
  Currently covers the text encoder (`encode_for_display`).
- **Build check:** `esphome compile b48dc.example.yaml` with the current ESPHome release.
- **On the device:** the web API (`/b48/api/v1/status`, `/messages`) and the `dump_messages_for_diagnostics`
  action. For persistence, compare `datetime_added` before and after a reboot.
