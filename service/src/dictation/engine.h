// Hebrew speech recognition: GigaAM-He CTC on ONNX Runtime, a prefix beam search
// fused with the library word LM, and a live transcriber that re-decodes the open
// segment while the user speaks. A C++ port of lib/voice_input/engine in Otzaria.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_set>
#include <string>
#include <string_view>
#include <vector>

namespace voice {

// Beam width of the final decode of a segment, in both paths (live and --eval);
// drafts use 8. 48 since 29.10.2026: on dev3 (the developer's voice, 51 clips)
// 16 -> 48 gave 2.44 fewer word errors per 100 offline and 3.76 live, both
// confidence intervals below 0, for about 12 ms more per second of speech.
constexpr int kFinalBeam = 48;

// Revising closed segments in the background (EXP-2026-026 and 029, build R), on
// only after LiveTranscriber::enableRevise(). A closed segment joins the open
// window when the pause from the previous segment's speechEnd to its speechStart
// is under kRevisePause and the window, from its first segment's first sample
// (preroll included) to this segment's end, is at most kReviseWindow; otherwise it
// starts a new window. Each join queues the whole window (its audio, the context
// saved when its first segment opened, its segment ids); with kReviseSingle a new
// window of one segment that got a final decode would be queued too. A worker
// thread decodes the queue in order (FIFO, every window) at kReviseBeam with the
// second pass; when the text differs from the window's segments' last text, it
// goes out as final updates marked [revised]: "" to every segment but the first,
// then the whole text to the first one. The live path never waits for the worker:
// what it finished goes out at the start of the next add() or finish(). Without
// enableRevise() none of this runs: no thread, no queue, no audio kept.
// The values are the ones measured in 029 (R against the same build without it,
// friends-dev, four models: 4.29 fewer word errors per 100).
constexpr int kReviseBeam = 48;
// At kReviseBeam == kFinalBeam a one-segment window decodes to the segment's own
// final text, so it is not queued.
constexpr bool kReviseSingle = false;
constexpr size_t kRevisePause = 16000;    // samples: 1.0 s
constexpr size_t kReviseWindow = 192000;  // samples: 12 s

struct OrtState;
struct MappedLm;
using Path = std::filesystem::path;

// log-mel features as in the pack's preprocessor.json (GigaAM).
class Features {
 public:
  Features(int sampleRate, int nFft, int hop, int nMels, double fMin, double fMax);
  int frames(size_t samples) const;
  // nMels x T, row-major (channel first), as the model expects.
  std::vector<float> compute(const float* audio, size_t n) const;
  int nMels() const { return nMels_; }

 private:
  int sampleRate_, nFft_, hop_, nMels_;
  std::vector<double> window_, cos_, sin_, filters_;
};

struct CtcOutput {
  std::vector<float> logProbs;  // frames x vocab, row-major
  int frames = 0;
  int vocab = 0;
};

class CtcModel {
 public:
  // Throws std::runtime_error with a readable message.
  CtcModel(const Path& onnxRuntimeLibrary, const Path& modelDir, int threads);
  ~CtcModel();
  CtcModel(const CtcModel&) = delete;
  CtcModel& operator=(const CtcModel&) = delete;

  CtcOutput run(const float* audio, size_t n);
  const std::vector<std::string>& vocab() const { return vocab_; }
  int blank() const { return blank_; }

 private:
  std::unique_ptr<OrtState> ort_;
  std::unique_ptr<Features> features_;
  void foldLatin(CtcOutput& r) const;
  std::vector<std::string> vocab_;
  int blank_ = 0;
};

// library.otzlm (tool/voice_pack/build_lm.py), memory-mapped.
class NgramLm {
 public:
  explicit NgramLm(const Path& path);
  ~NgramLm();
  NgramLm(const NgramLm&) = delete;
  NgramLm& operator=(const NgramLm&) = delete;

  int idOf(const std::string& word) const;  // -1 when absent
  bool isPrefix(const std::string& prefix) const;
  std::string displayOf(int id) const;  // "" = same as the word
  double score(int prev2, int prev1, int word) const;  // log10

 private:
  std::string_view word(uint32_t i) const;
  static int64_t find(const uint32_t* rows, const uint32_t* cols, uint32_t row, uint32_t key);

  std::unique_ptr<MappedLm> file_;
  const uint8_t* base_ = nullptr;
  uint32_t v_ = 0, nb_ = 0, nt_ = 0;
  float step_ = 0, backoff_ = 0, unk_ = 0;
  const uint32_t* wOff_ = nullptr;
  const char* wRaw_ = nullptr;
  const uint32_t* dOff_ = nullptr;
  const char* dRaw_ = nullptr;
  const uint8_t* uniQ_ = nullptr;
  const uint32_t *biRow_ = nullptr, *biCol_ = nullptr;
  const uint8_t* biQ_ = nullptr;
  const uint32_t *triRow_ = nullptr, *triCol_ = nullptr;
  const uint8_t* triQ_ = nullptr;
};

std::string normalizeLmWord(const std::string& w);

// Fixed expressions (lm/phrases.txt, tools/build_phrases.py): consecutive word
// pairs and triples of frequent Talmud phrases, as LM ids.
class PhraseSet {
 public:
  PhraseSet() = default;
  PhraseSet(const Path& path, const NgramLm& lm);  // a missing file = empty
  bool pair(int a, int b) const;
  bool triple(int a, int b, int c) const;
  size_t size() const { return count_; }

 private:
  std::unordered_set<uint64_t> pairs_;
  std::unordered_set<uint64_t> triples_;
  size_t count_ = 0;
};

struct LmWeights {
  double alpha = 0.5, beta = 2.0, oov = -8.0, nonPrefix = -6.0, hotword = 3.0, prune = -12.0;
  // Each further letter of a word already off the known prefixes: gluing known
  // words onto an unknown one ("ומנתתאמרהדתניא...") is then not free.
  double oovChar = -1.0;
  double phrasePair = 0.0, phraseTriple = 0.0;  // bonus for continuing a fixed phrase
};

class CtcDecoder {
 public:
  CtcDecoder(const std::vector<std::string>& vocab, int blank, const NgramLm& lm,
             const PhraseSet* phrases = nullptr, LmWeights weights = {});
  // Normalized text (no display forms). [context]: last written words, normalized.
  std::string decode(const CtcOutput& out, int beam, const std::set<std::string>& hotwords,
                     const std::vector<std::string>& context) const;
  // The words as shown: letter names as letters (letters.h), the others in
  // their library spelling. [before]: the words written before [text], last last.
  std::string display(const std::string& text, const std::vector<std::string>& before = {}) const;
  // [lastIsDraft]: the last word may be cut ("חו" of "חושן"); a library spelling
  // would turn it into an abbreviation, so it is shown as is, and so are the
  // letter names it would join.
  std::string display(const std::vector<std::string>& words, const std::vector<std::string>& before,
                      bool lastIsDraft) const;

 private:
  std::vector<std::string> vocab_;
  std::vector<std::string> vocabNorm_;
  // Latin letters are never written: the model sometimes hears a Hebrew vowel
  // as "a" or "v", which glues junk into a word.
  std::vector<char> latin_;
  int blank_, space_;
  const NgramLm& lm_;
  const PhraseSet* phrases_;
  LmWeights w_;
};

// Second pass over a finished segment: tries known Talmud phrases over its spans.
// The beam builds words letter by letter and prunes early, so "הכא במאי עסקינן
// כגון" may never be tried although the whole sentence scores better with it. A
// candidate is a span whose consonant skeleton is close to a phrase; a swap is kept
// only when acoustic CTC log-prob + LM of the whole sentence rises. [sounds] gives
// how a phrase sounds (yeshivish, "תו שמע" for "תא שמע"): the audio is scored
// against the best spelling, the LM and the output use the phrase as written.
// The work is bounded by [maxCandidates], so the output never depends on how
// fast the machine is (see rescore for the order the budget is spent in).
// Port of lib/voice_input/engine/phrase_rescorer.dart in Otzaria (spec:
// tool/voice_eval/phrase_rescore.py there).
class PhraseRescorer {
 public:
  using Sounds = std::map<std::string, std::vector<std::string>>;
  // Candidate sentences scored per segment at most, all rounds together (the
  // sentence as decoded and sentences scored before do not count); each round
  // gets half of what is left, and when it runs out the best sentence found so
  // far is returned. MAX_CANDIDATES in the spec: the largest value at which the
  // Dart second pass stays under ~0.5 s median / ~1.5 s max on 10-s sentences.
  // A huge budget gives the same output as no budget.
  static constexpr size_t kDefaultMaxCandidates = 6000;
  size_t maxCandidates = kDefaultMaxCandidates;
  // [wordSounds]: frequent words by how they sound (loadWordSounds): a word the
  // beam wrote exactly as such a sound ("קרו") may take the word's spelling (קרא).
  PhraseRescorer(const std::vector<std::string>& vocab, int blank, const NgramLm& lm,
                 const std::vector<std::string>& phrases, const Sounds& sounds = {},
                 Sounds wordSounds = {}, LmWeights weights = {});
  std::vector<std::string> rescore(const CtcOutput& out, std::vector<std::string> words) const;
  // phrases/talmud_sounds.tsv of the pack: phrase TAB sound [TAB sound]; # = comment.
  // A missing file is empty.
  // Several files merge in order (the pack's, then the speaker's own).
  static Sounds loadSounds(const std::vector<Path>& paths);
  // phrases/word_sounds.tsv: sound TAB word [TAB word], keys normalized.
  static Sounds loadWordSounds(const std::vector<Path>& paths);
  size_t sounded() const { return sounded_; }
  size_t wordSounds() const { return wordSounds_.size(); }

 private:
  struct Spelling {
    std::vector<std::string> words;
    std::u32string skeleton;
    std::array<int, 32> counts;  // letters by code point modulo 32
  };
  struct Phrase {
    std::vector<std::string> words;
    std::string norm;
    std::vector<Spelling> spellings;  // the phrase itself first
  };
  std::vector<int> labels(const std::vector<std::string>& words) const;
  double lmScore(const std::vector<std::string>& words) const;
  double ctcLogProb(const std::vector<double>& p, int frames, int v,
                    const std::vector<int>& labels) const;

  std::map<std::string, int> index_;
  int blank_;
  const NgramLm& lm_;
  LmWeights w_;
  std::vector<Phrase> phrases_;
  // All spellings in list order, (phrase, spelling), and their ids by skeleton length.
  std::vector<std::pair<size_t, size_t>> flat_;
  std::map<size_t, std::vector<size_t>> byLength_;
  std::vector<size_t> closeTo(size_t skeletonLength) const;
  // The spellings whose skeleton is close to [ss] (lengths within 3, edit
  // distance at most kLoose of the spelling's length), with the distance, in
  // list order.
  std::vector<std::pair<size_t, int>> matches(const std::u32string& ss) const;
  int maxDistance_ = 0;  // the largest distance the threshold allows
  Sounds wordSounds_;
  size_t sounded_ = 0;
};

struct LiveUpdate {
  int segment;
  std::string text;
  bool isFinal;
  // From the revise worker: the new text of a segment that already closed. One
  // revision's updates come one after the other, with nothing between them: ""
  // for every segment of the window but its first, then the first one with the
  // whole text, [revisedLast] and [revisedCount], the number of updates in the
  // revision (this one included).
  bool revised = false;
  bool revisedLast = false;
  int revisedCount = 0;
};

// One window the live path queued for the revise worker.
struct Revision {
  int window = 0;              // queue order, from 0
  std::vector<int> segments;   // its segment ids, first to last
  size_t samples = 0;          // its audio
  int queuedCall = 0;          // the call (add, finish, stop or cancel; from 0) that queued it
  std::chrono::steady_clock::time_point queued, started, ended;  // started/ended: never = {}
  int64_t decodeNs = 0;
  bool decoded = false;  // decoded to the end, and the result used
  bool sent = false;     // its text differed from the segments' last text
  // Thrown away by stop() or cancel(): still waiting, being decoded, or finished
  // and not returned yet.
  bool dropped = false;
  std::string text;      // the window's text (also when not sent)
  int delivered = -2;    // the call that returned it; -1 a drain; -2 never
  std::string error;     // the decode threw
};

// The worker when stop() or cancel() came.
struct ReviseStop {
  bool decoding = false;  // in the middle of a window
  size_t queue = 0;       // windows waiting, the one being decoded included
  int64_t joinNs = 0;     // from the stop to the thread's join
  bool joined = false;
};

// The worker's counts so far, for the service's log and --eval.
struct ReviseStats {
  size_t queued = 0;    // windows queued
  size_t sent = 0;      // revisions a call returned
  size_t dropped = 0;   // windows stop() or cancel() threw away (see Revision::dropped)
  size_t queueMax = 0;  // most windows waiting at once, the one being decoded included
  size_t failed = 0;    // windows whose decode threw
  int64_t decodeMaxNs = 0;  // the longest decode of a window
};

// Measurement switches, read once from the environment.
// OTZARIA_VOICE_KEEP_SHOWN=0: a segment with under kMinSpeechSec of speech frames
// gets no final decode and its shown draft is erased, as up to service 2.5.1.
// The default (1) decodes it when a draft already showed words.
bool keepShownWords();
// The absolute floor of the speech threshold (RMS of a 20 ms frame, 0.012, about
// -38 dBFS); OTZARIA_VOICE_VAD_MIN overrides it.
double vadMin();
// The speech threshold follows the speaker's level (EXP-2026-013).
// OTZARIA_VOICE_LEVEL=0: the fixed vadMin(). Unset or 1 (L1, the default): the absolute
// threshold is 0.12 x the level estimate, between 0.0006 and vadMin(); the
// estimate (one per process, 0.10 at first) is learned at the end of a segment
// whose final has text, from the segment's largest 20 ms frame RMS: up at once,
// down by half the distance. 2 (L2): L1, plus a cold start: while nothing was
// learned in this process, 0.5 s of frames above the floor outside a segment
// set the estimate to the largest of them.
int levelRule();
// The estimate, and its reset to the first value (--eval with
// OTZARIA_VOICE_LEVEL_RESET=1: every recording starts cold).
double levelEstimate();
void resetLevelEstimate();

// Where a segment sat in the stream and when its final decode ran, for the
// service's log. Positions count samples from the transcriber's first one.
struct SegmentTiming {
  int segment = 0;
  size_t speechStart = 0;     // the start of the frame that opened it
  size_t speechEnd = 0;       // the end of its last speech frame
  size_t end = 0;             // the end of the frame that closed it; 0 while open
  size_t samples = 0;         // its length, preroll and closing silence included
  const char* closedBy = "";  // "silence", "length" (the 15 s cut) or "stop"
  bool hasText = false;       // its final update had text
  int drafts = 0;             // drafts decoded
  int skipped = 0;            // draft turns folded into a later draft
  std::chrono::steady_clock::time_point closing, decoded;  // the final decode's start and end
  // Levels: RMS over its speech frames, its largest |sample|, the noise floor
  // when it opened and closed, and the highest speech threshold while open.
  double speechRms = 0, peak = 0, floorAtOpen = 0, floorAtClose = 0, maxThreshold = 0;
  // The level rule: its largest 20 ms frame RMS, the estimate when it closed
  // and the absolute part of the threshold at its last frame.
  double framePeak = 0, levelEst = 0, absThreshold = 0;
  // Draft against final, in words of the decoder (before display):
  bool shownWords = false;  // a draft showed words
  int shownMax = 0;   // most words any of its drafts showed
  int lastShown = 0;  // words of its last draft
  int finalWords = -1;  // words of its final update; -1 = none was sent
  bool erasedAfterEmpty = false;  // empty final; no draft had shown words
  bool erasedShown = false;       // empty final after a draft that showed words
  bool finalShorter = false;      // final at most lastShown - 2 words and under half of it
  bool finalDifferent = false;    // final differs in half of the last draft's settled words
  std::string lastDraft;  // the last draft's text, for --eval only (never logged)
};

class LiveTranscriber {
 public:
  // [rescorer]: second pass at the end of each segment; null = none. The final
  // update may then revise committed words once.
  LiveTranscriber(CtcModel& model, const CtcDecoder& decoder, std::set<std::string> hotwords,
                  std::vector<std::string> context, const PhraseRescorer* rescorer = nullptr);
  ~LiveTranscriber();  // stops and joins the revise worker, if any
  LiveTranscriber(const LiveTranscriber&) = delete;
  LiveTranscriber& operator=(const LiveTranscriber&) = delete;
  std::vector<LiveUpdate> add(const float* chunk, size_t n);
  std::vector<LiveUpdate> finish();
  // One entry per segment so far, segment n at [n - 1].
  const std::vector<SegmentTiming>& timings() const { return timings_; }
  // A segment is open (speech started and has not closed yet).
  bool inSpeech() const { return inSpeech_; }

  // The revise worker (see kReviseBeam). enableRevise: before the first add();
  // starts the worker thread (returns once it runs). [singleSegments]: queue
  // one-segment windows too.
  void enableRevise(int beam = kReviseBeam, bool singleSegments = kReviseSingle);
  // Waits until the worker has decoded every queued window, and returns what it
  // finished that no call returned yet (FIFO). After finish(), in --eval.
  std::vector<LiveUpdate> drainRevisions();
  // The same in turns, for a caller that must stay responsive (the service, after
  // finish()): waits at most [wait] for the worker to finish a window or to run
  // out of them, and returns what it finished that no call returned yet. [idle]:
  // nothing is waiting or being decoded, so nothing more will come.
  std::vector<LiveUpdate> drainRevisionsFor(std::chrono::milliseconds wait, bool& idle);
  // Stops the worker: the queue is emptied, a decode already running is not cut
  // but its result is thrown away, finished results not yet returned too, and the
  // thread is joined (so it takes as long as the decode that is running). The live
  // path goes on as without revise: a segment that closes later queues nothing,
  // and no worker update comes out any more. Once only; nothing without a worker.
  void stopRevising();
  // Both stop the worker first (stopRevising). Then stop() gives the open segment
  // its final decode (as finish()); cancel() leaves it (as the service's cancel).
  std::vector<LiveUpdate> stop();
  void cancel();
  bool reviseEnabled() const { return revise_; }
  bool workerStarted();
  size_t windowSamplesMax() const { return winMax_; }  // the most audio kept for a window
  size_t queueLength();  // windows waiting, the one being decoded included
  bool decodingNow();    // the worker took a window and decodes it
  ReviseStats reviseStats();
  std::vector<Revision> revisions();  // a copy of the worker's log
  const ReviseStop& stopInfo() const { return stopInfo_; }

 private:
  void step(const float* part, size_t n, std::vector<LiveUpdate>& out);
  std::vector<std::string> recognize(int beam, CtcOutput* keep = nullptr);
  void update(std::vector<LiveUpdate>& out);
  void endSegment(std::vector<LiveUpdate>& out);
  std::string display(const std::vector<std::string>& words, bool lastIsDraft) const;

  // The revise worker.
  struct ReviseJob {
    int window = 0;
    std::vector<int> segments;
    std::vector<float> audio;
    std::vector<std::string> context;
  };
  void collect(std::vector<LiveUpdate>& out, int call);
  void take(std::vector<LiveUpdate>& out, int call);  // under mu_
  void windowOnClose(const SegmentTiming& t, const std::string& shown, bool decoded);
  void queueWindow();
  void reviseLoop();
  std::string reviseDecode(const ReviseJob& job) const;
  void stopWorker();

  // The live thread's own. The worker reads only reviseBeam_, and the members the
  // live path never changes after the constructor (model_, decoder_, rescorer_,
  // hotwords_); reviseBeam_ is set before the thread starts. It never reads
  // context_, which the live path changes at the end of every segment: a window
  // carries its own copy (ReviseJob::context).
  bool revise_ = false;
  bool reviseSingle_ = false;
  int reviseBeam_ = 0;
  bool closed_ = false;  // stop() or cancel() came
  int calls_ = 0, call_ = -1;  // calls so far; the current one
  bool winOpen_ = false;
  std::vector<float> win_;  // the open window's audio, from winStart_ in the stream
  size_t winStart_ = 0;
  std::vector<int> winSegments_;
  std::vector<std::string> winContext_, openContext_;  // context_ when its first / the open segment opened
  size_t winMax_ = 0;
  ReviseStop stopInfo_;
  // Shared with the worker, under mu_.
  std::mutex mu_;
  std::condition_variable wake_;  // the worker: a window was queued, or stop
  std::condition_variable idle_;  // the drains: a window was done
  std::deque<ReviseJob> queue_;   // waiting; the one being decoded left it (inFlight_)
  bool inFlight_ = false, stopping_ = false, workerRunning_ = false;
  std::vector<std::pair<int, LiveUpdate>> ready_;  // (window, update), not returned yet
  std::map<int, std::string> lastText_;            // each closed segment's last text
  std::vector<Revision> log_;
  ReviseStats stats_;
  std::thread worker_;

  CtcModel& model_;
  const CtcDecoder& decoder_;
  const PhraseRescorer* rescorer_;
  std::set<std::string> hotwords_;
  std::vector<std::string> context_;

  double floor_ = -1;
  bool inSpeech_ = false;
  std::vector<std::vector<float>> preroll_;
  double prerollSec_ = 0;
  std::vector<float> segment_;
  double speechSec_ = 0, silenceSec_ = 0;
  size_t sinceUpdate_ = 0;
  bool draftDue_ = false;  // a draft turn came up during this add()
  int segmentId_ = 0;
  std::vector<std::string> committed_;
  std::vector<std::string> previous_;
  bool hasPrevious_ = false;
  bool shownWords_ = false;              // a draft of the open segment showed words
  std::vector<std::string> lastShown_;   // the words of its last draft
  double speechSq_ = 0;                  // sum of squares over its speech frames
  size_t speechN_ = 0;
  double candSec_ = 0, candPeak_ = 0;    // L2 cold start: sound above the floor outside a segment
  size_t fed_ = 0;  // samples so far
  std::vector<SegmentTiming> timings_;
};

}  // namespace voice
