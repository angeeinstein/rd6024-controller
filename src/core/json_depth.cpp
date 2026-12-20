#include "json_depth.h"

extern "C" size_t rdc_json_depth(const char* text, size_t len) {
  if (text == nullptr) return 0;
  size_t depth = 0, deepest = 0;
  bool in_string = false;
  for (size_t k = 0; k < len; ++k) {
    const char c = text[k];
    if (in_string) {
      if (c == '\\') {
        ++k;  // the escaped character (also \" and \\) is part of the string
      } else if (c == '"') {
        in_string = false;
      }
      continue;
    }
    if (c == '"') {
      in_string = true;
    } else if (c == '{' || c == '[') {
      if (++depth > deepest) deepest = depth;
    } else if ((c == '}' || c == ']') && depth > 0) {
      --depth;
    }
  }
  return deepest;
}
