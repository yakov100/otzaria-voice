// Tests of DictationState (src/common/dictation_state.h), built only in a test
// build (cmake -DOTZARIA_VOICE_TEST_BUILD=ON): otzaria-voice-statetest.
//
// 1. Cases: made-up updates on a 10 ms clock, as the service's loop polls it
//    (the end is checked first, then the turn's updates arrive), in the search
//    plugin's ends (1500 / 8000 ms) and the Word editor's (0 / 30000), with the
//    old behaviour (keepShown false) and the new one.
// 2. Differential: with keepShown false the class must decide exactly as the
//    code it replaced (OldState, copied from service.cpp of service 2.5.1), on
//    10,000 random sequences.
// Exits 0 when everything passes.

#include <chrono>
#include <cstdio>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "dictation_state.h"

using service::AutoEnd;
using service::DictationState;
using Clock = std::chrono::steady_clock;
using ms = std::chrono::milliseconds;

namespace {

// The automatic end of service 2.5.1, word for word: take() and the checks in
// recognizeLive's loop.
struct OldState {
  Clock::time_point started, lastUpdate;
  std::chrono::seconds maxDuration;
  AutoEnd autoEnd;
  bool heard = false, sentenceDone = false;
  OldState(Clock::time_point s, std::chrono::seconds m, AutoEnd a)
      : started(s), lastUpdate(s), maxDuration(m), autoEnd(a) {}
  void take(const std::vector<voice::LiveUpdate>& ups, Clock::time_point now) {
    if (!ups.empty()) {
      lastUpdate = now;
      heard = true;
      sentenceDone = ups.back().isFinal;
    }
  }
  std::string endReason(Clock::time_point now) const {
    if (now - started > maxDuration) return "time_limit";
    if (autoEnd.afterSilence.count() && sentenceDone && now - lastUpdate > autoEnd.afterSilence)
      return "silence";
    if (autoEnd.noSpeech.count() && !heard && now - started > autoEnd.noSpeech) return "no_speech";
    return "";
  }
};

const AutoEnd kSearch{ms(1500), ms(8000)};
const AutoEnd kWord{ms(0), ms(30000)};
const auto kMax = std::chrono::seconds(100);
const Clock::time_point T0{};

// A turn at [atMs]: its updates in order.
struct Turn {
  int atMs;
  std::vector<voice::LiveUpdate> ups;
};
// [fromMs, toMs): a segment is open.
struct Open {
  int fromMs, toMs;
};

struct Result {
  std::string reason;
  int atMs = -1;
};

Result run(const std::vector<Turn>& turns, const std::vector<Open>& open, AutoEnd autoEnd,
           bool keepShown) {
  DictationState s(T0, kMax, autoEnd, keepShown);
  size_t next = 0;
  for (int t = 0; t <= 101000; t += 10) {
    bool inSpeech = false;
    for (const auto& o : open) inSpeech |= t >= o.fromMs && t < o.toMs;
    const auto why = s.endReason(T0 + ms(t), inSpeech);
    if (!why.empty()) return {why, t};
    while (next < turns.size() && turns[next].atMs == t) s.onUpdates(turns[next++].ups, T0 + ms(t));
  }
  return {};
}

int failures = 0;

void expect(const char* name, const char* ends, bool keepShown, const Result& r,
            const std::string& reason, int fromMs, int toMs) {
  const bool ok = r.reason == reason && r.atMs >= fromMs && r.atMs <= toMs;
  if (!ok) failures++;
  std::printf("%s %-46s %-6s keepShown=%d: %s at %d ms (expected %s in %d..%d)\n", ok ? "ok  " : "FAIL",
              name, ends, keepShown, r.reason.c_str(), r.atMs, reason.c_str(), fromMs, toMs);
}

voice::LiveUpdate draft(int seg, const char* text) { return {seg, text, false}; }
voice::LiveUpdate final_(int seg, const char* text) { return {seg, text, true}; }
// A revised update (the revise worker's): [count] > 0 on a revision's last one.
voice::LiveUpdate revised(int seg, const char* text, int count = 0) {
  return {seg, text, true, true, count > 0, count};
}

struct Expected {
  std::string reason;
  int fromMs, toMs;
};

// One case in both clients and both behaviours.
void check(const char* name, const std::vector<Turn>& turns, const std::vector<Open>& open,
           Expected search0, Expected search1, Expected word0, Expected word1) {
  const Expected* e[2][2] = {{&search0, &search1}, {&word0, &word1}};
  for (int client = 0; client < 2; client++)
    for (int keep = 0; keep < 2; keep++) {
      const auto& x = *e[client][keep];
      expect(name, client ? "word" : "search", keep, run(turns, open, client ? kWord : kSearch, keep),
             x.reason, x.fromMs, x.toMs);
    }
}

const Expected kTimeLimit{"time_limit", 100000, 100020};

void cases() {
  // 1. Two segments in a row, the second a noise that is erased: the first's
  //    state stays (a finished sentence), and the end counts from the erasure.
  check("1 sentence, then an erased noise",
        {{1000, {draft(1, "שלום")}}, {1250, {draft(1, "שלום עולם")}}, {2000, {final_(1, "שלום עולם")}},
         {2500, {draft(2, "א")}}, {2900, {final_(2, "")}}},
        {{900, 2000}, {2400, 2900}}, {"silence", 4400, 4420}, {"silence", 4400, 4420}, kTimeLimit,
        kTimeLimit);
  // 2. An empty final after an empty draft: before, a finished sentence (the
  //    search ends 1.5 s later); now nothing happened (it ends for no speech).
  check("2 empty final after an empty draft", {{1000, {draft(1, "")}}, {1600, {final_(1, "")}}},
        {{900, 1600}}, {"silence", 3100, 3120}, {"no_speech", 8000, 8020}, kTimeLimit, kTimeLimit);
  // 3. The same after a draft with words (whether to decode it is the engine's
  //    decision; here only the empty final counts).
  check("3 empty final after a draft with words", {{1000, {draft(1, "שלום")}}, {1600, {final_(1, "")}}},
        {{900, 1600}}, {"silence", 3100, 3120}, {"no_speech", 8000, 8020}, kTimeLimit, kTimeLimit);
  // 4. A second final of the same segment (never sent): ignored now.
  check("4 a second final of one segment",
        {{1000, {draft(1, "שלום")}}, {1600, {final_(1, "שלום")}}, {1700, {final_(1, "")}}},
        {{900, 1600}}, {"silence", 3200, 3220}, {"silence", 3100, 3120}, kTimeLimit, kTimeLimit);
  // 5. A draft after its segment's final (never sent): ignored now; before, it
  //    unfinished the sentence and the search never ended by itself.
  check("5 a draft after its segment's final",
        {{1000, {draft(1, "שלום")}}, {1600, {final_(1, "שלום")}}, {1700, {draft(1, "שלום")}}},
        {{900, 1600}}, kTimeLimit, {"silence", 3100, 3120}, kTimeLimit, kTimeLimit);
  // 6. Speech starts just before the no-speech limit: now not cut while its
  //    segment is open (its first draft comes 0.25 s later). Stop and cancel
  //    are checked before this class in the service's loop.
  check("6 speech opens at 7.9 s, first draft at 8.15 s",
        {{8150, {draft(1, "שלום")}}, {9000, {final_(1, "שלום")}}}, {{7900, 9000}},
        {"no_speech", 8000, 8020}, {"silence", 10500, 10520}, kTimeLimit, kTimeLimit);
  // 7. The 100 s limit ends even an open segment.
  check("7 time limit with a segment open", {{1000, {draft(1, "א")}}}, {{900, 200000}}, kTimeLimit,
        kTimeLimit, kTimeLimit, kTimeLimit);
  // 8. A short noise after a good sentence: the sentence stands, the end counts
  //    from the erasure.
  check("8 a short noise after a sentence",
        {{1000, {draft(1, "שלום")}}, {2000, {final_(1, "שלום")}}, {3000, {draft(2, "")}},
         {3300, {final_(2, "")}}},
        {{900, 2000}, {2900, 3300}}, {"silence", 4800, 4820}, {"silence", 4800, 4820}, kTimeLimit,
        kTimeLimit);
  // 9. One turn holds segment 1's final and segment 2's first draft: segment
  //    2's "before" is after segment 1's final, so erasing 2 keeps the sentence.
  check("9 final of 1 and draft of 2 in one turn",
        {{1000, {draft(1, "שלום")}}, {2000, {final_(1, "שלום"), draft(2, "")}}, {2500, {final_(2, "")}}},
        {{900, 2000}, {1950, 2500}}, {"silence", 4000, 4020}, {"silence", 4000, 4020}, kTimeLimit,
        kTimeLimit);
  // 10. An empty final with no draft before it (a segment opened and closed in
  //     one turn, as while the engine loads): the Word editor must not end
  //     where 2.5.1 did not.
  check("10 empty final with no draft", {{1000, {final_(1, "")}}}, {{400, 1000}},
        {"silence", 2500, 2520}, {"no_speech", 8000, 8020}, kTimeLimit, kTimeLimit);
  // 11. Quiet speech from 6 s shows words, and at 9 s its final is empty too:
  //     the search still waits 1.5 s before ending for no speech (the owner's
  //     choice, 30.10), as the finished sentence gave before.
  check("11 words shown, then erased after 8 s",
        {{6250, {draft(1, "מילה")}}, {6500, {draft(1, "מילה")}}, {9000, {final_(1, "")}}},
        {{6000, 9000}}, {"silence", 10500, 10520}, {"no_speech", 10500, 10520}, kTimeLimit,
        kTimeLimit);
  // 12. A revision of two closed segments 1 s after the second closed: it is no
  //     new speech, so the search still ends 1.5 s after the last sentence (at
  //     3.5 s, not at 4.5 s), in both behaviours.
  check("12 a revision after two sentences",
        {{1000, {draft(1, "שלום")}}, {1500, {final_(1, "שלום")}}, {1800, {draft(2, "עולם")}},
         {2000, {final_(2, "עולם")}}, {3000, {revised(2, ""), revised(1, "שלום עולם", 2)}}},
        {{900, 1500}, {1700, 2000}}, {"silence", 3500, 3520}, {"silence", 3500, 3520}, kTimeLimit,
        kTimeLimit);
  // 13. A revision names a segment that never sent an update (too short, no
  //     draft): nothing was heard, and it stays so. The search ends for no speech
  //     at 8 s (not 1.5 s after the revision), and the Word editor at 30 s (not
  //     at the time limit, as after an update that counts).
  check("13 a revision of a segment never sent", {{3000, {revised(2, ""), revised(1, "", 2)}}},
        {}, {"no_speech", 8000, 8020}, {"no_speech", 8000, 8020}, {"no_speech", 30000, 30020},
        {"no_speech", 30000, 30020});
  // 14. A revision and the next segment's draft in one turn: only the draft
  //     counts (the sentence is open again, so no end after silence).
  check("14 a revision and a draft in one turn",
        {{1000, {draft(1, "שלום")}}, {1500, {final_(1, "שלום")}}, {1800, {draft(2, "עולם")}},
         {2000, {final_(2, "עולם")}}, {2600, {revised(2, ""), revised(1, "שלום עולם", 2), draft(3, "טוב")}},
         {5000, {final_(3, "טוב")}}},
        {{900, 1500}, {1700, 2000}, {2500, 5000}}, {"silence", 6500, 6520}, {"silence", 6500, 6520},
        kTimeLimit, kTimeLimit);
  // 15. The same turn the other way round (never sent so: a revision goes out
  //     first), the revision last: still only the draft counts. With the old
  //     behaviour the turn's last update decided whether the sentence was done.
  check("15 a draft and then a revision in one turn",
        {{1000, {draft(1, "שלום")}}, {1500, {final_(1, "שלום")}}, {1800, {draft(2, "עולם")}},
         {2000, {final_(2, "עולם")}}, {2600, {draft(3, "טוב"), revised(2, ""), revised(1, "שלום עולם", 2)}},
         {5000, {final_(3, "טוב")}}},
        {{900, 1500}, {1700, 2000}, {2500, 5000}}, {"silence", 6500, 6520}, {"silence", 6500, 6520},
        kTimeLimit, kTimeLimit);
}

// keepShown false against the old code on random sequences: the same end at
// the same tick. Includes finals with no draft before them, what the
// transcriber never sends (a second final, a draft after a final), and random
// ends besides the plugins'. With [keepShown] true it must find differences
// (the test can see one); returns the count. [wordEarlier]: with keepShown
// true, counts the Word editor's runs where the new state ends before the old
// one (must be none).
int differential(bool keepShown, int* wordEarlier = nullptr) {
  std::mt19937 rng(20261030);
  auto chance = [&](double p) { return std::uniform_real_distribution<double>(0, 1)(rng) < p; };
  const int kRuns = 10000;
  int mismatches = 0;
  for (int run = 0; run < kRuns; run++) {
    AutoEnd a = run % 3 == 0 ? kSearch : run % 3 == 1 ? kWord : AutoEnd{};
    if (run % 3 == 2) {
      a.afterSilence = ms(chance(0.3) ? 0 : 200 + rng() % 3000);
      a.noSpeech = ms(chance(0.3) ? 0 : 1000 + rng() % 30000);
    }
    DictationState now(T0, kMax, a, keepShown);
    OldState old(T0, kMax, a);
    int segment = 1;
    bool open = false;
    // How often a turn brings updates: a third of the runs are sparse (a few
    // updates in 100 s), where one noise and then long silence happen.
    const double busy = run % 9 < 3 ? 0.0001 + 0.001 * (rng() % 100) / 100.0
                                    : 0.005 + 0.1 * (rng() % 100) / 100.0;
    for (int t = 0; t <= 101000; t += 10) {
      const auto at = T0 + ms(t);
      const auto a1 = now.endReason(at, chance(0.5)), a2 = old.endReason(at);
      if (wordEarlier && run % 3 == 1 && !a1.empty() && a2.empty()) {
        if (*wordEarlier < 5)
          std::printf("FAIL word ends earlier, run %d at %d ms: new %s\n", run, t, a1.c_str());
        ++*wordEarlier;
      }
      if (a1 != a2) {
        if (!keepShown && mismatches < 5)
          std::printf("FAIL differential run %d at %d ms: new %s, old %s\n", run, t, a1.c_str(),
                      a2.c_str());
        mismatches++;
        break;
      }
      if (!a1.empty()) break;
      if (!chance(busy)) continue;
      std::vector<voice::LiveUpdate> ups;
      const int n = 1 + (chance(0.2) ? 1 : 0);
      for (int k = 0; k < n; k++) {
        const char* text = chance(0.4) ? "" : "מילה";
        if (chance(0.03)) {
          ups.push_back({segment - 1, text, chance(0.5)});  // never sent: after a final
        } else if (!open && chance(0.1)) {
          ups.push_back(final_(segment++, text));  // a segment with no draft
        } else if (!open || chance(0.6)) {
          open = true;
          ups.push_back(draft(segment, text));
        } else {
          ups.push_back(final_(segment++, text));
          open = false;
        }
      }
      now.onUpdates(ups, at);
      old.take(ups, at);
    }
  }
  return mismatches;
}

}  // namespace

int main() {
  cases();
  const int same = differential(false);
  if (same) failures++;
  std::printf("%s differential, keepShown=0 against 2.5.1: 10000 random sequences, %d mismatches\n",
              same ? "FAIL" : "ok  ", same);
  int wordEarlier = 0;
  const int seen = differential(true, &wordEarlier);
  if (!seen) failures++;
  std::printf("%s differential sees a change: keepShown=1 differs from 2.5.1 in %d of 10000\n",
              seen ? "ok  " : "FAIL", seen);
  if (wordEarlier) failures++;
  std::printf("%s the Word editor never ends earlier with keepShown=1: %d earlier ends\n",
              wordEarlier ? "FAIL" : "ok  ", wordEarlier);
  std::printf(failures ? "\n%d FAILED\n" : "\nall passed\n", failures);
  return failures ? 1 : 0;
}
