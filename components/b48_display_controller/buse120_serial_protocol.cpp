#include "buse120_serial_protocol.h"
#include "character_mappings.h"

#include "esphome/core/log.h"

#include <algorithm>
#include <cstdio>

namespace esphome {
namespace b48_display_controller {

static const char *const TAG = "buse120";

static constexpr char CR = 0x0D;
static constexpr char DISPLAY_ESCAPE = 0x0E;  // Starts a two-byte display character
static constexpr size_t MAX_SHORT_TEXT_BYTES = 15;
// Tested on the panel: 230 encoded bytes are fine, 240 corrupt the display.
static constexpr size_t MAX_SCROLLING_BYTES = 230;

uint8_t BUSE120SerialProtocol::checksum(const std::string &payload) {
  uint8_t sum = 0x7F;
  for (char c : payload)
    sum ^= static_cast<uint8_t>(c);
  return sum ^ CR;
}

bool BUSE120SerialProtocol::send_command(const std::string &payload) {
  if (this->uart_ == nullptr) {
    ESP_LOGE(TAG, "UART not set");
    return false;
  }
#if ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE
  std::string hex;
  for (char c : payload) {
    char buf[4];
    snprintf(buf, sizeof(buf), "%02X ", static_cast<uint8_t>(c));
    hex += buf;
  }
  ESP_LOGV(TAG, "TX %s", hex.c_str());
#endif
  this->uart_->write_array(reinterpret_cast<const uint8_t *>(payload.data()), payload.size());
  this->uart_->write_byte(CR);
  this->uart_->write_byte(checksum(payload));
  return true;
}

std::string BUSE120SerialProtocol::safe_truncate(const std::string &text, size_t max_bytes) {
  if (text.size() <= max_bytes)
    return text;
  // Do not end with the escape byte of a two-byte display character
  size_t cut = max_bytes;
  if (cut > 0 && text[cut - 1] == DISPLAY_ESCAPE)
    cut--;
  return text.substr(0, cut);
}

void BUSE120SerialProtocol::send_line_number(int line) {
  char payload[8];
  snprintf(payload, sizeof(payload), "l%03d", line);
  this->send_command(payload);
}

void BUSE120SerialProtocol::send_tarif_zone(int zone) {
  char payload[12];
  snprintf(payload, sizeof(payload), "e%03d000", zone);
  this->send_command(payload);
}

void BUSE120SerialProtocol::send_static_intro(const std::string &text) {
  this->send_command("zI " + safe_truncate(encode_for_display(text), MAX_SHORT_TEXT_BYTES));
}

void BUSE120SerialProtocol::send_next_message_hint(const std::string &text) {
  this->send_command("v " + safe_truncate(encode_for_display(text), MAX_SHORT_TEXT_BYTES));
}

void BUSE120SerialProtocol::send_scrolling_message(const std::string &text) {
  std::string encoded = encode_for_display(text);
  if (encoded.size() > MAX_SCROLLING_BYTES) {
    ESP_LOGW(TAG, "Scrolling message too long (%zu encoded bytes, max %zu), truncating", encoded.size(),
             MAX_SCROLLING_BYTES);
    // Prefer ending at a sentence ("." followed by a space or the end) in the second half of the text
    std::string best_cut;
    size_t estimate = text.size() * MAX_SCROLLING_BYTES / encoded.size();
    for (size_t i = std::min(estimate, text.size() - 1); i > estimate / 2; --i) {
      if (text[i] == '.' && (i + 1 == text.size() || text[i + 1] == ' ')) {
        std::string candidate = encode_for_display(text.substr(0, i + 1));
        if (candidate.size() <= MAX_SCROLLING_BYTES) {
          best_cut = std::move(candidate);
          break;
        }
      }
    }
    encoded = !best_cut.empty() ? best_cut : safe_truncate(encoded, MAX_SCROLLING_BYTES - 3) + "...";
  }
  this->send_command("zM " + encoded);
}

void BUSE120SerialProtocol::send_time_update(int hour, int minute) {
  char payload[8];
  snprintf(payload, sizeof(payload), "u%02d%02d", hour, minute);
  this->send_command(payload);
}

void BUSE120SerialProtocol::switch_to_cycle(int cycle) {
  char payload[8];
  snprintf(payload, sizeof(payload), "xC%d", cycle);
  this->send_command(payload);
}

}  // namespace b48_display_controller
}  // namespace esphome
