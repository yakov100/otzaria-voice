#include "letters.h"

#include <map>
#include <set>

namespace voice {

namespace {

// The Hebrew letters of [w] only (no marks, quotes or punctuation), final forms
// as the others: the keys below are written that way.
std::string key(const std::string& w) {
  std::string out;
  for (size_t i = 0; i + 1 < w.size(); i++) {
    const unsigned char a = (unsigned char)w[i], b = (unsigned char)w[i + 1];
    if (a != 0xD7 || b < 0x90 || b > 0xAA) continue;
    unsigned char c = b;
    if (c == 0x9A || c == 0x9D || c == 0x9F || c == 0xA3 || c == 0xA5) c++;  // ך ם ן ף ץ
    out += char(a);
    out += char(c);
    i++;
  }
  return out;
}

struct Name {
  const char* letter;
  bool onlyLetter;  // hardly ever a word when said: a letter wherever it stands
};

// How the decoder writes each name (keys as key() gives them), in the usual
// and the yeshivish sounds, and as synthetic speech of them was decoded (רש,
// גמל; probe of 18.11.2026). The library's trigrams decided which are also
// words: אלף (a thousand), בית, דלת, הא, חית (a beast), כף, למד, סמך, עין,
// צדי (sides), צדיק, ריש (ריש לקיש), סוף, חס (חס ושלום), טס (ט"ס), זין (כלי
// זין). יוד is
// there mostly the short יו"ד (יורה דעה), which is not said "yud".
// Left out, as they stand for numbers after a numbering word: פא and פה (פ"א,
// פ"ה: "דף פה עמוד ב" is 85), תו (ת"ו), and פי with them; and קף, the decoder's
// spelling of both כף and קוף.
const std::map<std::string, Name>& names() {
  static const std::map<std::string, Name> m = {
      {"אלפ", {"א", false}},  {"בית", {"ב", false}},  {"בייס", {"ב", true}},
      {"גימל", {"ג", true}},  {"גמל", {"ג", false}},  {"דלת", {"ד", false}},
      {"דלד", {"ד", true}},   {"הא", {"ה", false}},   {"הי", {"ה", false}},
      {"היי", {"ה", false}},  {"וו", {"ו", false}},   {"ואו", {"ו", true}},
      {"ויו", {"ו", true}},   {"זינ", {"ז", false}},  {"זיינ", {"ז", false}},
      {"חית", {"ח", false}},  {"חס", {"ח", false}},   {"טית", {"ט", true}},
      {"טס", {"ט", false}},   {"יוד", {"י", true}},   {"כפ", {"כ", false}},
      {"למד", {"ל", false}},  {"ממ", {"מ", false}},   {"נונ", {"נ", false}},
      {"סמכ", {"ס", false}},  {"עינ", {"ע", false}},  {"פיי", {"פ", true}},
      {"צדי", {"צ", false}},  {"צדיק", {"צ", false}}, {"קופ", {"ק", false}},
      {"ריש", {"ר", false}},  {"רש", {"ר", false}},   {"רייש", {"ר", true}},
      {"שינ", {"ש", true}},   {"תיו", {"ת", true}},   {"תאו", {"ת", true}},
      {"סופ", {"ת", false}},
  };
  return m;
}

// Words after which the library writes a letter as a number (trigram counts),
// keys as key() gives them. After a strong one a letter always follows. After
// a weak one a name may also start the words that follow ("פרק בית שמאי",
// "בפסוק צדיק באמונתו", "פרק כף היד", "הלכה סמך על", "תשובה הא מילתא"), so a
// name alone becomes a letter there only before a pause or another numbering
// word. Left out although frequent in the library: כלל (כלל מ"מ), עם (keyed as
// עמ', the short עמוד), דין, יום ("כל יום למד") and the books' names; קטן
// numbers only as סעיף קטן.
enum class Numbering { None, Weak, Strong };

const std::map<std::string, Numbering>& numberingWords() {
  using N = Numbering;
  static const std::map<std::string, Numbering> m = {
      {"סימנ", N::Strong}, {"סעיפ", N::Strong}, {"עמוד", N::Strong}, {"אות", N::Strong},
      {"סי", N::Strong},   {"סעי", N::Strong},  {"סק", N::Strong},   {"דפ", N::Weak},
      {"פרק", N::Weak},    {"משנה", N::Weak},   {"הלכה", N::Weak},   {"שער", N::Weak},
      {"פסוק", N::Weak},   {"חלק", N::Weak},    {"שורש", N::Weak},   {"מאמר", N::Weak},
      {"ענפ", N::Weak},    {"מצוה", N::Weak},   {"הגהה", N::Weak},   {"שורה", N::Weak},
      {"אופנ", N::Weak},   {"פרשה", N::Weak},   {"תשובה", N::Weak},  {"שאלה", N::Weak},
  };
  return m;
}

bool endsWith(const std::string& s, const std::string& end) {
  return s.size() >= end.size() && s.compare(s.size() - end.size(), end.size(), end) == 0;
}

// [w] as a numbering word; [before] is the word before it (for סעיף קטן).
Numbering numberingOf(const std::string& w, const std::string& before) {
  const std::string k = key(w);
  if (k == "קטנ") return endsWith(key(before), "סעיפ") ? Numbering::Strong : Numbering::None;
  // Words that only look like a prefix and a numbering word ("מאות אלף רגלי").
  static const std::set<std::string> lookAlike = {"מאות", "כהלכה", "לחלק", "מחלק", "שחלק"};
  // Up to two prefix letters: בסימן, ובדף, שבסעיף. Not ה: "המשנה פה", "היום".
  static const std::string prefixes = "ובלשמכד";
  size_t at = 0;
  for (int n = 0;; n++) {
    const std::string rest = k.substr(at);
    if (lookAlike.count(rest)) return Numbering::None;
    auto it = numberingWords().find(rest);
    if (it != numberingWords().end()) return it->second;
    if (n == 2 || at + 2 > k.size() || prefixes.find(k.substr(at, 2)) == std::string::npos)
      return Numbering::None;
    at += 2;
  }
}

// One name alone after a numbering word ([after]), by what follows it: [next]
// is empty at the segment's end (a pause), [nextBefore] the word before [next].
// ריש and סוף are "the beginning / end of" before anything ("משנה ריש פרק",
// "מגיד משנה ריש הלכות", "משנה סוף מסכת"), so they are letters only before a
// pause.
bool singleNameFits(const std::string& k, Numbering after, const std::string& next,
                    const std::string& nextBefore) {
  if (k == "ריש" || k == "סופ") return next.empty();
  if (after == Numbering::Strong) return true;
  return next.empty() || numberingOf(next, nextBefore) != Numbering::None;
}

// The Names that are not erased, as letters (no final forms): a run that
// holds one ("יוד הא ואו הא", the Name's spelling in the books of Kabbalah;
// "אלף למד הא יוד כף") stays as it was said. Held anywhere in the run: אל
// (and so אלהים, אלוה...), אד (אדני), שדי, צבאות, and יה and יו. No number
// holds any of them: the letters of a number go down (15 and 16 are ט"ו and
// ט"ז for that reason). The decoder itself may still write a Name it hears
// said as a word; this is only about spelling, and only within one segment.
bool spellsName(const std::string& letters) {
  for (const char* n : {"אל", "אד", "שדי", "צבאות", "יה", "יו"})
    if (letters.find(n) != std::string::npos) return true;
  return false;
}

int valueOf(const std::string& letter) {
  static const std::map<std::string, int> v = {
      {"א", 1},  {"ב", 2},  {"ג", 3},  {"ד", 4},  {"ה", 5},   {"ו", 6},   {"ז", 7},   {"ח", 8},
      {"ט", 9},  {"י", 10}, {"כ", 20}, {"ל", 30}, {"מ", 40},  {"נ", 50},  {"ס", 60},  {"ע", 70},
      {"פ", 80}, {"צ", 90}, {"ק", 100}, {"ר", 200}, {"ש", 300}, {"ת", 400},
  };
  auto it = v.find(letter);
  return it == v.end() ? 0 : it->second;
}

// Whether the letters are one Hebrew number: going down, ת alone repeating
// (תתק), at most one of the tens and one of the ones, but for ט"ו and ט"ז (15
// and 16, which have no ten).
bool isNumber(const std::vector<std::string>& letters) {
  int prev = 1000;
  bool tens = false, ones = false;
  for (const auto& l : letters) {
    const int v = valueOf(l);
    if (v == 0 || v > prev || (v == prev && v != 400)) return false;
    if (v >= 10 && v < 100) {
      if (tens) return false;
      tens = true;
    }
    if (v < 10) {
      if (ones && !(prev == 9 && (v == 6 || v == 7) && !tens)) return false;
      ones = true;
    }
    prev = v;
  }
  return true;
}

std::vector<std::string> splitSpaces(const std::string& s) {
  std::vector<std::string> out;
  size_t at = 0;
  while (at <= s.size()) {
    size_t sp = s.find(' ', at);
    if (sp == std::string::npos) sp = s.size();
    if (sp > at) out.push_back(s.substr(at, sp - at));
    at = sp + 1;
  }
  return out;
}

}  // namespace

std::vector<WrittenWord> writeLetterNames(const std::vector<std::string>& words,
                                          const std::vector<std::string>& before) {
  std::vector<WrittenWord> out;
  // The last two words written before the segment, one word each (the second
  // pass may have written "סעיף קטן" as one).
  std::vector<std::string> said;
  for (const auto& b : before)
    for (auto& p : splitSpaces(b)) said.push_back(std::move(p));
  if (said.size() > 2) said.erase(said.begin(), said.end() - 2);
  const size_t base = said.size();
  said.insert(said.end(), words.begin(), words.end());
  auto wordAt = [&](size_t i, size_t back) {  // [back] words before words[i], or ""
    return base + i >= back ? said[base + i - back] : std::string();
  };
  auto asSaid = [&](size_t from, size_t to) {
    for (size_t t = from; t < to; t++) out.push_back({words[t], false, 1});
  };
  size_t i = 0;
  while (i < words.size()) {
    // The run of names that starts here.
    size_t j = i;
    std::vector<std::string> run;  // their letters
    for (; j < words.size(); j++) {
      auto it = names().find(key(words[j]));
      if (it == names().end()) break;
      run.push_back(it->second.letter);
    }
    if (j == i) {
      asSaid(i, i + 1);
      i++;
      continue;
    }
    std::string all;
    for (const auto& l : run) all += l;
    if (spellsName(all)) {
      asSaid(i, j);
      i = j;
      continue;
    }
    // One number is the longest start of the run that is one; the names after
    // it go on by themselves ("עמוד אלף הא דאמרינן": א, and הא stays a word).
    size_t m = 1;
    while (m < run.size() && isNumber(std::vector<std::string>(run.begin(), run.begin() + m + 1))) m++;
    const size_t e = i + m;
    bool onlyLetter = false;
    std::string letters;
    for (size_t t = i; t < e; t++) {
      onlyLetter = onlyLetter || names().at(key(words[t])).onlyLetter;
      letters += run[t - i];
    }
    const Numbering after = numberingOf(wordAt(i, 1), wordAt(i, 2));
    const std::string next = e < words.size() ? words[e] : std::string();
    bool write = onlyLetter || after != Numbering::None;
    if (write && !onlyLetter && m == 1) write = singleNameFits(key(words[i]), after, next, words[i]);
    if (write) out.push_back({letters, true, m});
    else asSaid(i, e);
    i = e;
  }
  return out;
}

}  // namespace voice
