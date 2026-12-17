// Host unit test for encode_for_display(). Run: scripts/run_host_tests.sh
#include "character_mappings.h"

#include <cstdio>
#include <string>

using esphome::b48_display_controller::encode_for_display;

static int failures = 0;

static std::string hex(const std::string &s) {
  std::string out;
  char buf[4];
  for (unsigned char c : s) {
    snprintf(buf, sizeof(buf), "%02x ", c);
    out += buf;
  }
  return out;
}

static void expect(const char *name, const std::string &input, const std::string &expected) {
  std::string actual = encode_for_display(input);
  if (actual != expected) {
    printf("FAIL %s\n  expected: %s\n  actual:   %s\n", name, hex(expected).c_str(), hex(actual).c_str());
    failures++;
  }
}

int main() {
  expect("ascii passes through", "Base48 l048 !?", "Base48 l048 !?");
  expect("empty", "", "");
  expect("czech lowercase", "áčďéěíňóřšťúůýž",
         "\x0e\x20\x0e\x87\x0e\x83\x0e\x82\x0e\x88\x0e\x21\x0e\x24\x0e\x22\x0e\x29\x0e\x28\x0e\x9f\x0e\x23\x0e\x96"
         "\x0e\x98\x0e\x91");
  expect("czech uppercase", "ÁČĎÉĚÍŇÓŘŠŤÚŮÝŽ",
         "\x0e\x8f\x0e\x80\x0e\x85\x0e\x90\x0e\x89\x7f\x0e\xa5\x0e\x95\x0e\x9e\x0e\x9b\x0e\x86\x0e\x97\x96\x0e\x9d"
         "\x0e\x92");
  expect("mixed sentence", "Šalina č. 4", "\x0e\x9b" "alina \x0e\x87. 4");
  expect("typographic punctuation", "a…b–c—d", "a...b-c-d");
  expect("emoji", "🚊🛑", "\x0e\x73\x0e\x71");
  // Emoji typed on phones carry a variation selector (U+FE0F); these never matched before 2026-12
  expect("emoji with variation selector", "✈️➡️⬅️⬆️↔️❤️", "\x0e\xf7\x0e\x2a\x0e\x7c\x0e\x7d\x0e\xf0\x0e\x7a");
  expect("emoji without variation selector", "✈➡", "\x0e\xf7\x0e\x2a");
  expect("unmapped characters become spaces", "ä€😀中", "    ");
  expect("selector after unmapped character is dropped", "😀️x", " x");
  expect("lone selector", "\xef\xb8\x8f", " ");
  expect("invalid UTF-8", "a\x80" "b\xc3", "a b ");
  expect("truncated sequence at end", "ok\xe2\x82", "ok ");
  expect("control characters become spaces", "a\rb\nc\td", "a b c d");

  if (failures == 0)
    printf("test_encoder: all tests passed\n");
  return failures == 0 ? 0 : 1;
}
