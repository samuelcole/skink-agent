// Where an address in someone's message ends, and what they typed when the
// model's copy says otherwise. See README's "Typed addresses".
#include "tools/lookup.h"
#include <initializer_list>
#include <iostream>
#include <string>
#include <vector>
using namespace std;

static int failures = 0;
static string joined(const vector<string> &all) {
  string out;
  for (const auto &one : all)
    out += (out.empty() ? "" : " | ") + one;
  return out;
}
static void check(const string &what, const string &got, const string &wanted) {
  if (got == wanted)
    return;
  ++failures;
  cerr << what << "\n  got    " << got << "\n  wanted " << wanted << "\n";
}
// What counts as typed once the model has asked for `url`.
static string typed(const string &message, const string &url) {
  auto all = addressesIn(message);
  for (auto &one : all)
    one = typedCopy(message, url, one);
  return joined(all);
}

int main() {
  const string page = "https://library.example/hours",
               other = "https://other.example/rooms";
  // Another script's punctuation isn't part of it.
  for (const string &ask :
       initializer_list<string>{"متى تغلق حسب " + page + "؟", "متى تغلق " + page + "، من فضلك؟",
        "図書館（" + page + "）は何時まで？", "「" + page + "」は何時まで？",
        "图书馆几点关门？" + page + "。谢谢", "几点关门：" + page + "，谢谢",
        "कब बंद होता है " + page + "।धन्यवाद", "כמה עולה " + page + "״?",
        string("библиотека «library.example/hours»…"),
        string("何時まで？library.example/hours？"), "see " + page + "😀",
        "see " + page + "€", page + "\u200e", "(" + page + ").", page + "؟؟"})
    check(ask, joined(addressesIn(ask)), page);
  // A word right after it is told apart by the model's copy.
  for (const string &ask :
       initializer_list<string>{page + "を見て", "ปิดกี่โมงตาม" + page + "ครับ", page + "에서 언제 닫아요?",
        "library.example/hoursを見て"})
    check(ask, typed(ask, page), page);
  check("root", typed("https://library.example/を見て", "https://library.example/"),
        "https://library.example/");
  // Letters, symbols, quotes, dashes and brackets of any script can be in it.
  for (const string &url :
       initializer_list<string>{string("https://lantern.example/wiki/さくら（曲）"),
        string("https://lantern.example/wiki/Köln"),
        string("https://lantern.example/wiki/हिन्दी"),
        string("https://lantern.example/wiki/Paris–Dakar"),
        string("https://lantern.example/wiki/Paris—Dakar"),
        string("https://lantern.example/كتب/ليل"),
        string("https://bücher.example/neu"),
        string("https://lantern.example/€10"),
        string("https://lantern.example/→tag"),
        string("https://lantern.example/?q=€10"),
        string("https://lantern.example/wiki/“Quote”"),
        string("https://lantern.example/a,b;c"),
        string("https://lantern.example/wiki/A_(B)")})
    for (const string &ask :
         initializer_list<string>{"what is " + url + " about?", url, "（" + url + "）は？", url + "؟",
          "「" + url + "」。", url + ", please"})
      check(ask, typed(ask, url), url);
  // A second one can come right after a mark or a word.
  for (const string &ask : initializer_list<string>{"قارن " + page + "؟" + other,
                            page + "。" + other + "を比べて",
                            page + "，" + other + "。"})
    check(ask, typed(ask, other), page + " | " + other);
  // The model's copy was cut short: theirs stands.
  const string lantern = "https://lantern.example/a";
  for (const string &rest : initializer_list<string>{"/b", ".pdf", "?b=1", "-2", "%20b", "b", "#c", "/", "~x"})
    check(rest, typed("what is " + lantern + rest + " about?", lantern),
          joined(addressesIn("what is " + lantern + rest + " about?")));
  // Nor does another address in the message, or one that isn't there.
  check("other", typedCopy("see " + page + " or " + other, other, page), page);
  check("absent", typedCopy("see " + page, page + "/today", page), page);
  if (failures)
    cerr << failures << " failed\n";
  return failures != 0;
}
