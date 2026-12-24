#include "text.h"
#include "llama-unicode.h"
#include <vector>
using namespace std;

u32string codePoints(string_view text) {
  u32string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size();) {
    const auto byte = [&](size_t at) {
      return at < text.size() ? static_cast<unsigned char>(text[at]) : 0u;
    };
    const unsigned first = byte(i);
    const int extra = first < 0x80             ? 0
                      : (first & 0xe0) == 0xc0 ? 1
                      : (first & 0xf0) == 0xe0 ? 2
                      : (first & 0xf8) == 0xf0 ? 3
                                               : -1;
    char32_t c = extra <= 0 ? first : first & (0x3fu >> extra);
    bool valid = extra >= 0;
    for (int k = 1; valid && k <= extra; ++k) {
      valid = (byte(i + k) & 0xc0) == 0x80;
      c = (c << 6) | (byte(i + k) & 0x3f);
    }
    out += valid ? c : U'\ufffd';
    i += valid ? extra + 1 : 1;
  }
  return out;
}

string utf8(u32string_view text) {
  string out;
  out.reserve(text.size());
  for (const char32_t c : text) {
    if (c < 0x80) {
      out += static_cast<char>(c);
    } else if (c < 0x800) {
      out += static_cast<char>(0xc0 | (c >> 6));
      out += static_cast<char>(0x80 | (c & 0x3f));
    } else if (c < 0x10000) {
      out += static_cast<char>(0xe0 | (c >> 12));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3f));
      out += static_cast<char>(0x80 | (c & 0x3f));
    } else {
      out += static_cast<char>(0xf0 | (c >> 18));
      out += static_cast<char>(0x80 | ((c >> 12) & 0x3f));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3f));
      out += static_cast<char>(0x80 | (c & 0x3f));
    }
  }
  return out;
}

bool isSpace(char32_t c) {
  return c == ' ' || (c >= 9 && c <= 13) || c == 0xa0 || c == 0x1680 ||
         (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 ||
         c == 0x202f || c == 0x205f || c == 0x3000 || c == 0xfeff;
}

bool isWord(char32_t c) {
  if (c < 0x80)
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z');
  const auto flags = unicode_cpt_flags_from_cpt(c);
  return flags.is_letter || flags.is_number;
}

bool isMark(char32_t c) {
  // The two joiners shape the letters around them, in Persian and Hindi.
  return c == 0x200c || c == 0x200d ||
         (c >= 0x80 && unicode_cpt_flags_from_cpt(c).is_accent_mark);
}

char32_t lower(char32_t c) {
  if (c < 0x80)
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
  return unicode_tolower(c);
}

u32string lower(u32string text) {
  for (auto &c : text)
    c = lower(c);
  return text;
}

u32string foldText(string_view text) {
  static const u32string_view ligatures[] = {U"ff", U"fi", U"fl", U"ffi",
                                             U"ffl", U"st", U"st"};
  // U+FF66 to U+FF9D, the half-width kana, in order.
  static const u32string_view kana =
      U"ヲァィゥェォャュョッーアイウエオカキクケコサシスセソタチツテトナニヌネノ"
      U"ハヒフヘホマミムメモヤユヨラリルレロワン";
  u32string out;
  bool space = false;
  const auto add = [&](char32_t c) {
    if (space && !out.empty())
      out += U' ';
    space = false;
    out += lower(c);
  };
  for (char32_t c : codePoints(text)) {
    if (c == 0xad || (c >= 0x200b && c <= 0x200f) || c == 0x2060 ||
        c == 0xfeff || (c >= 0x300 && c <= 0x36f) || c == 0x3099 ||
        c == 0x309a || c == 0xff9e || c == 0xff9f ||
        (c >= 0xfe00 && c <= 0xfe0f))
      continue;
    // Korean can arrive as separate letters: put each syllable together.
    if (!space && !out.empty()) {
      const char32_t last = out.back();
      if (c >= 0x1161 && c <= 0x1175 && last >= 0x1100 && last <= 0x1112) {
        out.back() = 0xac00 + ((last - 0x1100) * 21 + c - 0x1161) * 28;
        continue;
      }
      if (c >= 0x11a8 && c <= 0x11c2 && last >= 0xac00 && last <= 0xd7a3 &&
          (last - 0xac00) % 28 == 0) {
        out.back() = last + c - 0x11a7;
        continue;
      }
    }
    // What's sent may have its control characters turned into spaces.
    if (isSpace(c) || c < 0x20 || (c >= 0x7f && c < 0xa0)) {
      space = true;
    } else if (c >= 0xfb00 && c <= 0xfb06) {
      for (char32_t letter : ligatures[c - 0xfb00])
        add(letter);
    } else {
      if (c >= 0xff01 && c <= 0xff5e)
        c -= 0xfee0;
      else if (c >= 0xff66 && c <= 0xff9d)
        c = kana[c - 0xff66];
      // Only scripts whose marks are accents. In Korean the table would
      // reduce a whole syllable to its first letter.
      if ((c >= 0xc0 && c < 0x530) || (c >= 0x1e00 && c < 0x2000) ||
          (c >= 0x3040 && c < 0x3100))
        c = unicode_cpts_normalize_nfd({static_cast<uint32_t>(c)}).front();
      add(c);
    }
  }
  return out;
}

string percentDecoded(string_view text) {
  const auto hex = [](char c) {
    return c >= '0' && c <= '9'   ? c - '0'
           : c >= 'a' && c <= 'f' ? c - 'a' + 10
           : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                  : -1;
  };
  string out;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '%' && i + 2 < text.size() && hex(text[i + 1]) >= 0 &&
        hex(text[i + 2]) >= 0) {
      out += static_cast<char>(hex(text[i + 1]) * 16 + hex(text[i + 2]));
      i += 2;
    } else {
      out += text[i];
    }
  }
  return out;
}
