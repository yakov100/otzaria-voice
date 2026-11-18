// Tests of letters.h, letter names said aloud written as letters. The words are
// as the decoder writes them (final letters included).
//
//   ctest -C Release   (or run otzaria-voice-letters-tests; exit code 0 = passed)
#define _CRT_SECURE_NO_WARNINGS
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

#include "letters.h"

static int failures = 0;

static std::vector<std::string> split(const std::string& s) {
  std::vector<std::string> out;
  std::istringstream in(s);
  for (std::string w; in >> w;) out.push_back(w);
  return out;
}

// The written words joined, letters marked [like this].
static std::string written(const std::string& said, const std::string& before = "") {
  std::string out;
  for (const auto& w : voice::writeLetterNames(split(said), split(before))) {
    if (!out.empty()) out += ' ';
    out += w.letters ? "[" + w.text + "]" : w.text;
  }
  return out;
}

static void expect(int line, const std::string& said, const std::string& before,
                   const std::string& want) {
  const std::string got = written(said, before);
  if (got != want) {
    std::fprintf(stderr, "FAILED line %d: \"%s\" (before \"%s\")\n  got  \"%s\"\n  want \"%s\"\n",
                 line, said.c_str(), before.c_str(), got.c_str(), want.c_str());
    failures++;
  }
}
#define EXPECT(said, before, want) expect(__LINE__, said, before, want)

// --scan <in> <out>: lines "a TAB b TAB c TAB count" (trigrams of written text)
// through the rule, each as one segment with nothing before it; writes those
// with letters: "a b c TAB count TAB written". In written text every such line
// is a suspect (the library writes letters as letters).
static int scan(const char* inPath, const char* outPath) {
  FILE* in = std::fopen(inPath, "rb");
  FILE* out = std::fopen(outPath, "wb");
  if (!in || !out) return 2;
  char buf[4096];
  while (std::fgets(buf, sizeof buf, in)) {
    std::string line(buf);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    std::vector<std::string> f;
    size_t at = 0;
    for (size_t t; (t = line.find('\t', at)) != std::string::npos; at = t + 1)
      f.push_back(line.substr(at, t - at));
    f.push_back(line.substr(at));
    if (f.size() != 4) continue;
    const std::vector<std::string> said = {f[0], f[1], f[2]};
    bool any = false;
    std::string w;
    for (const auto& x : voice::writeLetterNames(said, {})) {
      any = any || x.letters;
      if (!w.empty()) w += ' ';
      w += x.letters ? "[" + x.text + "]" : x.text;
    }
    if (any)
      std::fprintf(out, "%s %s %s\t%s\t%s\n", f[0].c_str(), f[1].c_str(), f[2].c_str(), f[3].c_str(),
                   w.c_str());
  }
  std::fclose(in);
  std::fclose(out);
  return 0;
}

int main(int argc, char** argv) {
  if (argc == 4 && std::string(argv[1]) == "--scan") return scan(argv[2], argv[3]);

  // After a word that numbers something.
  EXPECT("סימן אלף", "", "סימן [א]");
  EXPECT("עיין סעיף בית", "", "עיין סעיף [ב]");
  EXPECT("דף כף גימל עמוד בית", "", "דף [כג] עמוד [ב]");
  EXPECT("סימן יוד חית סעיף קטן גימל", "", "סימן [יח] סעיף קטן [ג]");
  EXPECT("סימן סוף קוף מם בית", "", "סימן [תקמב]");  // yeshivish: sof
  EXPECT("סימן מם", "", "סימן [מ]");  // not the abbreviation מ"מ
  EXPECT("אות עין", "", "אות [ע]");
  EXPECT("בסימן אלף", "", "בסימן [א]");
  EXPECT("ובדף למד", "", "ובדף [ל]");
  EXPECT("שבסעיף דלת", "", "שבסעיף [ד]");
  // The numbering word was said before the pause.
  EXPECT("אלף", "כמבואר בסימן", "[א]");
  EXPECT("למד בית עמוד אלף", "דף", "[לב] עמוד [א]");
  // A letter the decoder wrote by itself stays apart (synthetic speech left
  // stray ones after names: "סימן גמל א" must not become גא).
  EXPECT("סימן כ גימל", "", "סימן כ [ג]");
  EXPECT("סימן גמל א זה", "", "סימן [ג] א זה");
  EXPECT("סימן א הי", "", "סימן א הי");
  EXPECT("דף ק ג עמוד ב", "", "דף ק ג עמוד ב");
  EXPECT("ה' גימל", "", "ה' [ג]");

  // Names that are only letters: everywhere.
  EXPECT("גימל", "שכתב", "[ג]");
  EXPECT("כתוב בטית", "", "כתוב בטית");  // with a prefix it is not the name
  EXPECT("מלא ואו", "", "מלא [ו]");
  EXPECT("כף גימל", "ויש", "[כג]");
  EXPECT("סעיף בייס", "", "סעיף [ב]");
  EXPECT("סעיף דלד", "", "סעיף [ד]");

  // Names that are words too stay words elsewhere.
  EXPECT("בית המקדש", "", "בית המקדש");
  EXPECT("הא תינח", "", "הא תינח");
  EXPECT("אלף אמה", "", "אלף אמה");
  EXPECT("ריש לקיש", "", "ריש לקיש");
  EXPECT("ותו לא", "", "ותו לא");
  EXPECT("על פי", "", "על פי");
  EXPECT("ונתן עין", "", "ונתן עין");
  EXPECT("עד סוף", "", "עד סוף");
  EXPECT("אמר ליה אלף", "", "אמר ליה אלף");
  EXPECT("אלף", "ויש", "אלף");  // after other words: a thousand

  // After a numbering word, a phrase that starts with the name.
  EXPECT("פרק בית שמאי", "", "פרק בית שמאי");
  EXPECT("שער בית השחי", "", "שער בית השחי");
  EXPECT("תשובה הא מילתא", "", "תשובה הא מילתא");
  EXPECT("פרק בית", "", "פרק [ב]");
  EXPECT("פרק בית משנה גימל", "", "פרק [ב] משנה [ג]");
  EXPECT("משנה ריש פרק", "", "משנה ריש פרק");  // the beginning of the chapter
  EXPECT("הלכה סוף סימן", "", "הלכה סוף סימן");
  EXPECT("סימן ריש", "", "סימן [ר]");
  EXPECT("סימן ריש כתב", "", "סימן ריש כתב");
  EXPECT("מגיד משנה ריש הלכות שבת", "", "מגיד משנה ריש הלכות שבת");
  EXPECT("משנה סוף מסכת סוטה", "", "משנה סוף מסכת סוטה");

  // Names that are numbers after a numbering word stay as written.
  EXPECT("דף פה עמוד ב", "", "דף פה עמוד ב");  // פ"ה, 85
  EXPECT("סימן פא", "", "סימן פא");
  EXPECT("סימן תו", "", "סימן תו");  // ת"ו, 406
  EXPECT("סימן קף", "", "סימן קף");  // כף or קוף?
  // ה is not a prefix of a numbering word.
  EXPECT("המשנה פה אומרת", "", "המשנה פה אומרת");
  EXPECT("היום אלף", "", "היום אלף");

  // A name said alone, with nothing before it, stays a word (the toolbar
  // microphone searches what was said).
  EXPECT("אלף", "", "אלף");
  EXPECT("עין", "", "עין");
  EXPECT("גמל", "", "גמל");
  EXPECT("בית", "", "בית");
  EXPECT("גימל", "", "[ג]");  // but a name that is only a letter

  // Names join only as far as they make one number; the rest go on alone.
  EXPECT("חסר הא ואו", "", "חסר הא [ו]");  // הו is no number; ואו is only a letter
  EXPECT("עמוד אלף הא דאמרינן", "", "עמוד [א] הא דאמרינן");
  EXPECT("סעיף קטן גימל כף החיים", "", "סעיף קטן [ג] כף החיים");
  EXPECT("סעיף דלת בית יוסף", "", "סעיף [ד] בית יוסף");
  EXPECT("בפרק בית ריש לקיש אמר", "", "בפרק בית ריש לקיש אמר");
  EXPECT("סימן טית ואו", "", "סימן [טו]");
  EXPECT("סימן תיו תיו קוף", "", "סימן [תתק]");
  EXPECT("סימן כף יוד", "", "סימן [כ] [י]");  // כי is no number
  // ...but never a Name that is not erased.
  EXPECT("יוד הא ואו הא", "", "יוד הא ואו הא");
  EXPECT("אות יוד הא", "", "אות יוד הא");
  EXPECT("שין דלת יוד", "", "שין דלת יוד");
  // Words that only look like a prefix and a numbering word.
  EXPECT("מאות אלף רגלי", "", "מאות אלף רגלי");
  EXPECT("למלאות אלף", "", "למלאות אלף");
  // זין is also a weapon.
  EXPECT("כלי זין", "", "כלי זין");
  EXPECT("סימן זין", "", "סימן [ז]");

  // Strong numbering words (סימן, סעיף, סעיף קטן, עמוד, אות): a letter always
  // follows; weak ones: one name only before a pause or a numbering word.
  EXPECT("דף בית עמוד בית אמר רבא", "", "דף [ב] עמוד [ב] אמר רבא");
  EXPECT("אות הא ראשונה", "", "אות [ה] ראשונה");
  EXPECT("בפסוק צדיק באמונתו יחיה", "", "בפסוק צדיק באמונתו יחיה");
  EXPECT("בפסוק עין תחת עין", "", "בפסוק עין תחת עין");
  EXPECT("פסוק עין", "", "פסוק [ע]");
  EXPECT("פרק כף היד", "", "פרק כף היד");
  EXPECT("הלכה סמך על", "", "הלכה סמך על");
  EXPECT("פרק למד בית כתב", "", "פרק [לב] כתב");  // a run of names: a number
  // קטן numbers only as סעיף קטן; יום is not a numbering word.
  EXPECT("סעיף קטן למד", "", "סעיף קטן [ל]");
  EXPECT("ובסעיף קטן אלף", "", "ובסעיף קטן [א]");
  EXPECT("אלף", "סעיף קטן", "[א]");    // the second pass wrote it as one word
  EXPECT("אלף", "בסעיף קטן", "[א]");
  EXPECT("כשהיה קטן למד", "", "כשהיה קטן למד");
  EXPECT("כל יום למד שני דפים", "", "כל יום למד שני דפים");
  EXPECT("כיום אלף", "", "כיום אלף");
  // The look-alikes, also with a prefix of their own.
  EXPECT("ומאות אלף", "", "ומאות אלף");
  EXPECT("כמאות אלף", "", "כמאות אלף");
  EXPECT("ולחלק אלף", "", "ולחלק אלף");
  // More spellings of Names: none written.
  EXPECT("יוד הא ואו", "", "יוד הא ואו");
  EXPECT("סימן אלף למד", "", "סימן אלף למד");
  EXPECT("אלף למד הא יוד", "", "אלף למד הא יוד");
  EXPECT("יוד ואו", "", "יוד ואו");
  EXPECT("אלף למד יוד", "", "אלף למד יוד");          // with a suffix
  EXPECT("אלף למד הא יוד כף", "", "אלף למד הא יוד כף");
  EXPECT("סימן אלף דלת נון יוד", "", "סימן אלף דלת נון יוד");
  // Names that are only letters, in phrases of the books (the user decides).
  EXPECT("תיו של דיו", "", "[ת] של דיו");
  EXPECT("שין של תפילין", "", "[ש] של תפילין");

  // The context as the service keeps it: the second pass's "סעיף קטן" is one item.
  {
    const auto w = voice::writeLetterNames(split("אלף"), {"וכן", "סעיף קטן"});
    if (!(w.size() == 1 && w[0].letters && w[0].text == "א")) {
      std::fprintf(stderr, "FAILED: context item with a space\n");
      failures++;
    }
  }

  // How many input words each written word stands for.
  {
    const auto w = voice::writeLetterNames(split("דף כף גימל עמוד בית"), {});
    const bool ok = w.size() == 4 && w[0].words == 1 && w[1].words == 2 && w[2].words == 1 &&
                    w[3].words == 1;
    if (!ok) {
      std::fprintf(stderr, "FAILED: word counts\n");
      failures++;
    }
  }

  if (failures) std::fprintf(stderr, "%d failed\n", failures);
  else std::printf("letters: all passed\n");
  return failures ? 1 : 0;
}
