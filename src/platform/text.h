#pragma once
#include <string>
#include <string_view>

// Unicode text as code points, for the checks that compare what people and
// pages wrote. Invalid UTF-8 becomes U+FFFD, never an error.
std::u32string codePoints(std::string_view utf8);
std::string utf8(std::u32string_view text);
bool isSpace(char32_t c);
// A letter or a digit in any script.
bool isWord(char32_t c);
// Written on or beside the letter before it: an accent, or a vowel sign.
bool isMark(char32_t c);
char32_t lower(char32_t c);
std::u32string lower(std::u32string text);
// One spelling for text that reads the same: lowercase, single spaces, plain
// letters for accented and full-width ones, and no invisible characters.
std::u32string foldText(std::string_view utf8);
// %41 becomes A. A stray % stays as it is.
std::string percentDecoded(std::string_view text);
