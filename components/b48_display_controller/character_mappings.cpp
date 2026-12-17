#include "character_mappings.h"

#include <algorithm>
#include <cstdint>
#include <iterator>

namespace esphome {
namespace b48_display_controller {

namespace {

struct Glyph {
  uint32_t codepoint;
  const char *code;  // Display encoding (mostly 0x0E + one byte, see specs/mb_char_map.md)
};

// Sorted by codepoint for binary search; lives in flash. Czech letters are verified against the panel; the
// pictograms reuse the display's public-transport symbols (several emoji share one symbol).
constexpr Glyph GLYPHS[] = {
    {0x000C1, "\x0e\x8f"},  // Á
    {0x000C9, "\x0e\x90"},  // É
    {0x000CD, "\x7f"},  // Í
    {0x000D3, "\x0e\x95"},  // Ó
    {0x000DA, "\x0e\x97"},  // Ú
    {0x000DD, "\x0e\x9d"},  // Ý
    {0x000E1, "\x0e\x20"},  // á
    {0x000E9, "\x0e\x82"},  // é
    {0x000ED, "\x0e\x21"},  // í
    {0x000F3, "\x0e\x22"},  // ó
    {0x000FA, "\x0e\x23"},  // ú
    {0x000FD, "\x0e\x98"},  // ý
    {0x0010C, "\x0e\x80"},  // Č
    {0x0010D, "\x0e\x87"},  // č
    {0x0010E, "\x0e\x85"},  // Ď
    {0x0010F, "\x0e\x83"},  // ď
    {0x0011A, "\x0e\x89"},  // Ě
    {0x0011B, "\x0e\x88"},  // ě
    {0x00147, "\x0e\xa5"},  // Ň
    {0x00148, "\x0e\x24"},  // ň
    {0x00158, "\x0e\x9e"},  // Ř
    {0x00159, "\x0e\x29"},  // ř
    {0x00160, "\x0e\x9b"},  // Š
    {0x00161, "\x0e\x28"},  // š
    {0x00164, "\x0e\x86"},  // Ť
    {0x00165, "\x0e\x9f"},  // ť
    {0x0016E, "\x96"},  // Ů
    {0x0016F, "\x0e\x96"},  // ů
    {0x0017D, "\x0e\x92"},  // Ž
    {0x0017E, "\x0e\x91"},  // ž
    {0x02013, "-"},  // –
    {0x02014, "-"},  // —
    {0x02026, "..."},  // …
    {0x02190, "\x0e\x7c"},  // ←
    {0x02191, "\x0e\x7d"},  // ↑
    {0x02192, "\x0e\x2a"},  // →
    {0x02194, "\x0e\xf0"},  // ↔
    {0x023E9, "\x0e\xf0"},  // ⏩
    {0x0267F, "\x0e\x2f"},  // ♿
    {0x02693, "\x0e\x75"},  // ⚓
    {0x02695, "\x0e\x7a"},  // ⚕
    {0x026F5, "\x0e\x75"},  // ⛵
    {0x02708, "\x0e\xf7"},  // ✈
    {0x02764, "\x0e\x7a"},  // ❤
    {0x027A1, "\x0e\x2a"},  // ➡
    {0x02B05, "\x0e\x7c"},  // ⬅
    {0x02B06, "\x0e\x7d"},  // ⬆
    {0x1F3A8, "\x0e\x2c"},  // 🎨
    {0x1F3AA, "\x0e\x2c"},  // 🎪
    {0x1F3AC, "\x0e\x2c"},  // 🎬
    {0x1F3AD, "\x0e\x2c"},  // 🎭
    {0x1F3B5, "\x0e\x2c"},  // 🎵
    {0x1F3B6, "\x0e\x2c"},  // 🎶
    {0x1F3E5, "\x0e\x7a"},  // 🏥
    {0x1F48A, "\x0e\x7a"},  // 💊
    {0x1F51A, "\x0e\x71"},  // 🔚
    {0x1F682, "\x0e\x76"},  // 🚂
    {0x1F686, "\x0e\x74"},  // 🚆
    {0x1F687, "\x0e\x74"},  // 🚇
    {0x1F68A, "\x0e\x73"},  // 🚊
    {0x1F68B, "\x0e\x73"},  // 🚋
    {0x1F68C, "\x0e\x72"},  // 🚌
    {0x1F68E, "\x0e\xf4"},  // 🚎
    {0x1F68F, "\x0e\x71"},  // 🚏
    {0x1F691, "\x0e\x7a"},  // 🚑
    {0x1F6A2, "\x0e\x75"},  // 🚢
    {0x1F6A5, "\x0e\x71"},  // 🚥
    {0x1F6D1, "\x0e\x71"},  // 🛑
    {0x1F6E1, "\x0e\xff"},  // 🛡
    {0x1F6E9, "\x0e\xf7"},  // 🛩
    {0x1F6F3, "\x0e\x75"},  // 🛳
    {0x1F98C, "\x0e\xf8"},  // 🦌
    {0x1F9BC, "\x0e\x2f"},  // 🦼
    {0x1F9BD, "\x0e\x2f"},  // 🦽
    {0x1FA7A, "\x0e\x7a"},  // 🩺
};

const char *find_glyph(uint32_t codepoint) {
  auto it = std::lower_bound(std::begin(GLYPHS), std::end(GLYPHS), codepoint,
                             [](const Glyph &glyph, uint32_t cp) { return glyph.codepoint < cp; });
  return it != std::end(GLYPHS) && it->codepoint == codepoint ? it->code : nullptr;
}

bool is_variation_selector(uint32_t codepoint) { return codepoint == 0xFE0E || codepoint == 0xFE0F; }

/// Decodes the UTF-8 sequence starting at text[i] (a non-ASCII byte). Returns its length as given by the lead byte
/// (1 for a byte that cannot start a sequence) and sets codepoint, or 0 when the sequence is invalid or truncated.
size_t decode_utf8(const std::string &text, size_t i, uint32_t &codepoint) {
  const auto lead = static_cast<unsigned char>(text[i]);
  size_t len;
  if ((lead & 0xE0) == 0xC0) {
    len = 2;
    codepoint = lead & 0x1F;
  } else if ((lead & 0xF0) == 0xE0) {
    len = 3;
    codepoint = lead & 0x0F;
  } else if ((lead & 0xF8) == 0xF0) {
    len = 4;
    codepoint = lead & 0x07;
  } else {
    codepoint = 0;
    return 1;
  }
  if (i + len > text.size()) {
    codepoint = 0;
    return len;
  }
  for (size_t k = 1; k < len; k++) {
    const auto cont = static_cast<unsigned char>(text[i + k]);
    if ((cont & 0xC0) != 0x80) {
      codepoint = 0;
      return len;
    }
    codepoint = (codepoint << 6) | (cont & 0x3F);
  }
  return len;
}

}  // namespace

std::string encode_for_display(const std::string &text) {
  std::string out;
  out.reserve(text.size() + 8);
  size_t i = 0;
  while (i < text.size()) {
    const auto c = static_cast<unsigned char>(text[i]);
    if (c < 0x80) {
      // Control characters (CR ends an IBIS command early, LF from a textarea) become a space
      out += c < 0x20 ? ' ' : static_cast<char>(c);
      i++;
      continue;
    }
    uint32_t codepoint;
    i += decode_utf8(text, i, codepoint);
    const char *code = codepoint != 0 ? find_glyph(codepoint) : nullptr;
    out += code != nullptr ? code : " ";  // Characters the display cannot show become a space
    // Emoji usually arrive as "U+2708 U+FE0F" (character + variation selector): drop the selector
    if (codepoint != 0 && i < text.size() && static_cast<unsigned char>(text[i]) >= 0x80) {
      uint32_t next;
      size_t next_len = decode_utf8(text, i, next);
      if (is_variation_selector(next))
        i += next_len;
    }
  }
  return out;
}

}  // namespace b48_display_controller
}  // namespace esphome
