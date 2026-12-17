#pragma once

#include "esphome/components/uart/uart.h"

#include <cstdint>
#include <string>

namespace esphome {
namespace b48_display_controller {

/**
 * IBIS commands for the BUSE120 display (UART 1200 baud, 7E2). Every command is sent as
 * <payload> CR <checksum>, where the checksum is 0x7F XOR all payload bytes XOR CR.
 * Texts are converted with encode_for_display() and cut to what the display accepts.
 */
class BUSE120SerialProtocol {
 public:
  void set_uart(uart::UARTComponent *uart) { this->uart_ = uart; }

  /// Sends a raw command payload (without CR and checksum).
  bool send_command(const std::string &payload);

  void send_line_number(int line);                         // l###
  void send_tarif_zone(int zone);                          // e###000
  void send_static_intro(const std::string &text);        // zI <text>, destination, max 15 encoded bytes
  void send_scrolling_message(const std::string &text);   // zM <text>, max 230 encoded bytes
  void send_next_message_hint(const std::string &text);   // v <text>, next stop, max 15 encoded bytes
  void send_time_update(int hour, int minute);             // u####
  void switch_to_cycle(int cycle);                         // xC#: 0 = scrolling message, 6 = next stop

  /// Cuts encoded text to max_bytes without splitting a two-byte (0x0E + code) display sequence.
  static std::string safe_truncate(const std::string &text, size_t max_bytes);
  static uint8_t checksum(const std::string &payload);

 protected:
  uart::UARTComponent *uart_{nullptr};
};

}  // namespace b48_display_controller
}  // namespace esphome
