# Base48 Tram Display Controller

💡 **Transform your old IBIS display into a smart home device for ~300 CZK!**

An ESPHome component that breathes new life into vintage BUSE120 LED displays by converting them into modern, Home Assistant-integrated smart displays. Originally developed for the BUSE120 display found in Base48 hackerspace, Brno, this solution offers a cost-effective alternative to expensive legacy hardware. ⚠️ This is pre-alpha version.

## 🚀 Why This Project?

**💰 Cost-Effective**: Replace expensive legacy computers with a simple ESP32 (~300 CZK) + basic level shifters (3.3V ↔ 5V ↔ 24V)

**🏠 Smart Home Ready**: Direct Home Assistant integration - control your display from anywhere

**⚡ More Flexible**: Modern software stack vs. outdated proprietary systems

**🔧 Easy to Maintain**: Open-source ESPHome ecosystem instead of obsolete hardware

## 🎯 Features

- **📨 Message Management**: Prioritized message queueing (ephemeral and persistent)
- **🔄 Smart Transitions**: Smooth message transitions and display effects  
- **🏠 Home Assistant Integration**: Native ESPHome component with full HA support
- **💾 Persistent Storage**: SQLite database on ESP32 filesystem (LittleFS)
- **⚙️ Configurable Display**: Priority, duration, line positioning, and more
- **📡 Remote Control**: Web interface(work in progress) and HA/ESPHome API(working) for message management
- **🔧 IBIS Protocol**: Native support for original display communication (work in progress)

## 🛠️ Hardware Requirements

- **ESP32** with at least 4 MB FLASH (~300 CZK)
- **Level Shifters**: Simple circuits for 3.3V ↔ 5V ↔ 24V conversion
- **LittleFS Partition**: ~512 KB for database storage (see `specs/hardware-info.md`)

*Total cost: Much cheaper than maintaining old computers or buying proprietary controllers!*

## 📋 Usage

See `b48dc.example.yaml` for example ESPHome device configuration.

**Requirements:**

- ESPHome **2026.12.0 or newer**, ESP32 with the **ESP-IDF** framework (Arduino is not supported)
- Copy `b48c_partitions.csv` next to your device YAML and reference it with `esp32: partitions:`.
  It provides the `littlefs` data partition used for the SQLite database. OTA cannot change the
  partition table, so a new device has to be flashed over serial once.
- `api: custom_services: true` - the component registers its own Home Assistant actions
- The bundled SQLite (`esp32-idf-sqlite3/`) is a patched copy, do not replace it with upstream
  (see `BUGS.md`)

**Home Assistant actions** (besides `add_display_message` defined in the YAML):
`delete_persistent_message(message_id)`, `wipe_database`, `dump_messages_for_diagnostics`,
`purge_disabled_messages`, `display_filesystem_stats`, `format_storage` (formats the storage partition and reboots), `pause_display_state_machine`,
`resume_display_state_machine`, `send_raw_buse_command(payload)` (only while paused, `\xHH` escapes allowed).

**Message lifetime:** duration `0` = permanent; `< 3600 s` = ephemeral (RAM only, shown until it expires;
priority >= `emergency_priority_threshold` interrupts the display); otherwise stored with an expiry. Deleted
messages are disabled and physically removed by the periodic purge. The default messages are only added to a
newly created database. Editing the duration counts it from the edit. A message with an expiry that arrives before
the clock is synchronized (first seconds after boot) expires as soon as the clock is set.

**Web UI / REST API:** `http://<device>/b48/` (needs `web_server:` and `web_ui:`), API under `/b48/api/v1/`
(routes documented in `b48_web_handler.h`).

## 🧪 Development

- `scripts/run_host_tests.sh` - host unit tests (C++20 compiler only, no ESPHome needed)
- `scripts/build_web_index.py` - regenerate `b48_web_index.h` after editing `b48_web_ui.html`
- Persistence checks: compare `datetime_added` in the `dump_messages_for_diagnostics` output before and after a
  reboot; identical message texts prove nothing (a recreated database gets the same default messages).

**Getting Started**: This project requires some electronics knowledge for the level shifter setup. Feel free to reach out for help - integrating legacy displays can be tricky! Check `specs/` directory for documentation (note: under active development).

## ⚠️ Compatibility Note

This component is specifically designed for IBIS serial communication protocol. Adapting it for other display types will require significant modifications to the protocol implementation. The current implementation uses like 7 basic commands and Brno style cycle 0 for message display, cycle 6 @ 5 seconds (next stop) for transition.

## 🙏 Credits

Huge thanks to [Base48 hackerspace](https://base48.cz/), Brno for their support and providing the testing environment!

<br><br>
<p align="center">
<a href="https://base48.cz/" target="_blank">
  <img width="460px" src="https://raw.githubusercontent.com/hackerspace/logo/refs/heads/master/logo.png"></a>
</p>