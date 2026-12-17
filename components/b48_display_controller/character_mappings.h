#pragma once

#include <string>

namespace esphome {
namespace b48_display_controller {

/**
 * Converts UTF-8 text to the BUSE120 display encoding. ASCII passes through; Czech letters and a few pictograms
 * (emoji such as 🚊 ✈️ ➡️) become the display's own codes; typographic ellipsis and dashes become ASCII; any other
 * character, including control characters, becomes a space. A variation selector (U+FE0E / U+FE0F) after a character is dropped.
 */
std::string encode_for_display(const std::string &text);

}  // namespace b48_display_controller
}  // namespace esphome
