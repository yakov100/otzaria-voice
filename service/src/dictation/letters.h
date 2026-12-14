// Letter names said aloud, written as letters: "סימן אלף" -> "סימן א",
// "דף כף גימל עמוד בית" -> "דף כג עמוד ב". No ONNX Runtime here, so the unit
// tests build it alone.
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace voice {

// One written word of a segment. [letters]: letters written for letter names,
// shown as they are (never looked up for a library spelling: "ממ" would show
// as the abbreviation מ"מ).
struct WrittenWord {
  std::string text;
  bool letters = false;
  size_t words = 1;  // how many of the input words it stands for
};

// Letter names next to each other are one number, written joined ("כף גימל"
// -> כג), as far as they make one (going down: hundreds, one ten, one one);
// the names after that go on by themselves ("עמוד אלף הא דאמרינן" -> "עמוד א
// הא דאמרינן"). Most names are also words ("בית המקדש", "הא תינח", "אלף
// אמה", "ריש לקיש"), so a run becomes letters only where letters are expected:
//   - right after a word that numbers something, with or without one or two
//     prefix letters of ובלשמכד (בסימן, ובדף; not ה); that word may also be
//     the last one written before this segment. After סימן, סעיף, סעיף קטן,
//     עמוד and אות a letter always follows. After the others (דף, פרק, פסוק,
//     משנה, הלכה...) one name alone may start a phrase ("פרק בית שמאי",
//     "בפסוק צדיק באמונתו"), so it is a letter only before a pause or another
//     numbering word. ריש and סוף alone are letters only before a pause
//     ("משנה ריש פרק", "משנה סוף מסכת");
//   - or when one of its names is hardly ever a word when said (גימל, טית,
//     שין, ואו, ויו, יוד, תיו, תאו, and the yeshivish בייס, דלד, פיי, רייש).
// Names next to each other that hold a Name not erased (אל, אד, שדי, צבאות,
// יה, יו: "יוד הא ואו הא", "אלף למד הא יוד כף") stay as they were said.
// A name said alone, with no numbering word before it, stays a word: the
// toolbar microphone searches what was said ("עין", "גמל").
// A letter the decoder wrote by itself stays as it is, apart: synthetic speech
// of the names left stray letters after them ("סימן גמל א"), and joined they
// made a wrong number (גא).
// [words]: one segment as decoded. [before]: the words written before it,
// last last (the decoder's context); either may carry final letters or marks.
std::vector<WrittenWord> writeLetterNames(const std::vector<std::string>& words,
                                          const std::vector<std::string>& before);

}  // namespace voice
