// When a dictation ends by itself: what the live transcriber sent so far and
// when, apart from the microphone and the clock so that statetest.cpp can drive
// it with made-up updates and times.
#pragma once

#include <chrono>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "engine.h"

namespace service {

// Optional automatic ends of a dictation (0 = off).
struct AutoEnd {
  // After a finished sentence, this long without new speech ends it.
  std::chrono::milliseconds afterSilence{0};
  // Nothing said at all for this long ends it.
  std::chrono::milliseconds noSpeech{0};
};

class DictationState {
 public:
  using Clock = std::chrono::steady_clock;

  // [keepShown] false: every update counts, as up to service 2.5.1 (an empty
  // final is a finished sentence). true: a segment whose final update is empty
  // (a cough, a click, nothing recognized) did not happen; with an end after
  // silence (the search plugin) it is not "heard" either, so it neither ends
  // the dictation 1.5 s later nor keeps it from ending for lack of speech. The
  // Word editor (no end after silence) keeps "heard" as before: it never
  // closes where it did not.
  DictationState(Clock::time_point started, std::chrono::seconds maxDuration, AutoEnd autoEnd,
                 bool keepShown)
      : started_(started), lastUpdate_(started), maxDuration_(maxDuration), autoEnd_(autoEnd),
        keepShown_(keepShown) {}

  // One turn of the transcriber, in the order it sent them. A revised update
  // (the revise worker's new text for segments that closed) is no speech and no
  // sentence: it changes nothing here, whatever segment it names.
  void onUpdates(const std::vector<voice::LiveUpdate>& ups, Clock::time_point now) {
    const voice::LiveUpdate* last = nullptr;
    for (const auto& u : ups)
      if (!u.revised) last = &u;
    if (!last) return;
    if (!keepShown_) {
      lastUpdate_ = now;
      heard_ = true;
      sentenceDone_ = last->isFinal;
      return;
    }
    // Without an end after silence (the Word editor) any update is "heard", as
    // before: an empty final with no draft (a segment opened and closed in one
    // turn) must not let it end for lack of speech where it did not.
    if (!autoEnd_.afterSilence.count()) heard_ = true;
    for (const auto& u : ups) {
      if (u.revised) continue;
      // The transcriber sends one final per segment and drafts only for the
      // open one; anything after a segment's final is ignored.
      if (closed_.count(u.segment)) continue;
      auto before = before_.find(u.segment);
      if (before == before_.end()) before = before_.emplace(u.segment, Before{sentenceDone_, heard_}).first;
      lastUpdate_ = now;
      if (!u.isFinal) {
        heard_ = true;
        sentenceDone_ = false;
        continue;
      }
      closed_.insert(u.segment);
      if (!u.text.empty()) {
        heard_ = true;
        sentenceDone_ = true;
      } else {
        sentenceDone_ = before->second.sentenceDone;
        if (autoEnd_.afterSilence.count()) heard_ = before->second.heard;
      }
      before_.erase(before);
    }
  }

  // Why the dictation should end now ("time_limit", "silence", "no_speech"),
  // or "" to go on. [segmentOpen]: the transcriber is inside a segment.
  std::string endReason(Clock::time_point now, bool segmentOpen) const {
    if (now - started_ > maxDuration_) return "time_limit";
    if (autoEnd_.afterSilence.count() && sentenceDone_ && now - lastUpdate_ > autoEnd_.afterSilence)
      return "silence";
    // With keepShown, not in the middle of a segment (its first draft may be on
    // its way), nor sooner than the end after silence after the last update:
    // when words were shown and then erased, the user keeps the time to go on
    // that a finished sentence gave before.
    if (autoEnd_.noSpeech.count() && !heard_ && now - started_ > autoEnd_.noSpeech &&
        !(keepShown_ && (segmentOpen || now - lastUpdate_ <= autoEnd_.afterSilence)))
      return "no_speech";
    return "";
  }

  bool heard() const { return heard_; }
  bool sentenceDone() const { return sentenceDone_; }
  Clock::time_point lastUpdate() const { return lastUpdate_; }

 private:
  struct Before {
    bool sentenceDone, heard;
  };
  Clock::time_point started_, lastUpdate_;
  std::chrono::seconds maxDuration_;
  AutoEnd autoEnd_;
  bool keepShown_;
  bool heard_ = false, sentenceDone_ = false;
  std::map<int, Before> before_;  // the state before each open segment's first update
  std::set<int> closed_;          // segments whose final came
};

}  // namespace service
