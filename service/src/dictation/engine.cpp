#include "engine.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "../../third_party/onnxruntime_c_api.h"
#include "json.h"
#include "letters.h"
#include "platform.h"
#include "util.h"

namespace voice {

// ---------------------------------------------------------------- features

Features::Features(int sampleRate, int nFft, int hop, int nMels, double fMin, double fMax)
    : sampleRate_(sampleRate), nFft_(nFft), hop_(hop), nMels_(nMels) {
  const double pi = 3.14159265358979323846;
  const int bins = nFft / 2 + 1;
  window_.resize(nFft);
  for (int i = 0; i < nFft; i++) window_[i] = 0.5 - 0.5 * std::cos(2 * pi * i / nFft);
  cos_.resize(size_t(bins) * nFft);
  sin_.resize(size_t(bins) * nFft);
  for (int k = 0; k < bins; k++) {
    for (int i = 0; i < nFft; i++) {
      const double a = 2 * pi * double((k * i) % nFft) / nFft;
      cos_[size_t(k) * nFft + i] = std::cos(a);
      sin_[size_t(k) * nFft + i] = std::sin(a);
    }
  }
  auto hzToMel = [](double f) { return 2595.0 * std::log10(1.0 + f / 700.0); };
  auto melToHz = [](double m) { return 700.0 * (std::pow(10.0, m / 2595.0) - 1.0); };
  const double lo = hzToMel(fMin), hi = hzToMel(fMax);
  std::vector<double> pts(nMels + 2);
  for (int i = 0; i < nMels + 2; i++) pts[i] = melToHz(lo + (hi - lo) * i / (nMels + 1));
  filters_.assign(size_t(bins) * nMels, 0.0);
  for (int k = 0; k < bins; k++) {
    const double freq = k * (sampleRate / 2.0) / (bins - 1);
    for (int m = 0; m < nMels; m++) {
      const double up = (freq - pts[m]) / (pts[m + 1] - pts[m]);
      const double down = (pts[m + 2] - freq) / (pts[m + 2] - pts[m + 1]);
      filters_[size_t(k) * nMels + m] = std::max(0.0, std::min(up, down));
    }
  }
}

int Features::frames(size_t samples) const {
  return samples < size_t(nFft_) ? 0 : int(1 + (samples - nFft_) / hop_);
}

std::vector<float> Features::compute(const float* audio, size_t n) const {
  const int t = frames(n);
  const int bins = nFft_ / 2 + 1;
  std::vector<float> out(size_t(nMels_) * t);
  std::vector<double> frame(nFft_), power(bins);
  for (int f = 0; f < t; f++) {
    const size_t start = size_t(f) * hop_;
    for (int i = 0; i < nFft_; i++) frame[i] = audio[start + i] * window_[i];
    for (int k = 0; k < bins; k++) {
      double re = 0, im = 0;
      const double* c = &cos_[size_t(k) * nFft_];
      const double* s = &sin_[size_t(k) * nFft_];
      for (int i = 0; i < nFft_; i++) {
        re += frame[i] * c[i];
        im -= frame[i] * s[i];
      }
      power[k] = re * re + im * im;
    }
    for (int m = 0; m < nMels_; m++) {
      double sum = 0;
      for (int k = 0; k < bins; k++) sum += power[k] * filters_[size_t(k) * nMels_ + m];
      out[size_t(m) * t + f] = float(std::log(std::clamp(sum, 1e-9, 1e9)));
    }
  }
  return out;
}

// ---------------------------------------------------------------- ONNX Runtime

struct OrtState {
  std::unique_ptr<platform::DynamicLibrary> dll;
  const OrtApi* api = nullptr;
  OrtEnv* env = nullptr;
  OrtSession* session = nullptr;
  OrtMemoryInfo* memory = nullptr;

  void check(OrtStatus* s) {
    if (!s) return;
    std::string msg = api->GetErrorMessage(s);
    api->ReleaseStatus(s);
    throw std::runtime_error("ONNX Runtime: " + msg);
  }

  ~OrtState() {
    if (api) {
      if (memory) api->ReleaseMemoryInfo(memory);
      if (session) api->ReleaseSession(session);
      if (env) api->ReleaseEnv(env);
    }
  }
};

static std::string readFile(const Path& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("missing file: " + platform::toUtf8(path));
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

CtcModel::CtcModel(const Path& library, const Path& modelDir, int threads)
    : ort_(std::make_unique<OrtState>()) {
  auto& o = *ort_;
  o.dll = std::make_unique<platform::DynamicLibrary>(library);
  using GetApiBase = const OrtApiBase*(ORT_API_CALL*)();
  auto getBase = reinterpret_cast<GetApiBase>(o.dll->symbol("OrtGetApiBase"));
  if (!getBase) throw std::runtime_error("OrtGetApiBase missing");
  // The OrtApi table only grows, so an older runtime serves the calls used here.
  for (uint32_t v = ORT_API_VERSION; v >= 11 && !o.api; v--) o.api = getBase()->GetApi(v);
  if (!o.api) throw std::runtime_error("ONNX Runtime too old");
  auto* api = o.api;

  o.check(api->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "otzaria-voice", &o.env));
  OrtSessionOptions* opts = nullptr;
  o.check(api->CreateSessionOptions(&opts));
  struct OptsGuard {
    const OrtApi* api;
    OrtSessionOptions* p;
    ~OptsGuard() { api->ReleaseSessionOptions(p); }
  } guard{api, opts};
  o.check(api->SetIntraOpNumThreads(opts, threads));
  o.check(api->SetInterOpNumThreads(opts, 1));
  o.check(api->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL));
  // Threads sleep instead of spinning between updates: idle CPU stays at zero.
  o.check(api->AddSessionConfigEntry(opts, "session.intra_op.allow_spinning", "0"));
  const Path model = modelDir / "model.int8.onnx";
  o.check(api->CreateSession(o.env, model.c_str(), opts, &o.session));
  o.check(api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &o.memory));

  const auto pre = json::parse(readFile(modelDir / "preprocessor.json"));
  const double fMax = pre.has("f_max") && !pre["f_max"].isNull()
                          ? pre["f_max"].num()
                          : pre["sample_rate"].num() / 2;
  features_ = std::make_unique<Features>(int(pre["sample_rate"].num()), int(pre["n_fft"].num()),
                                         int(pre["hop_length"].num()), int(pre["n_mels"].num()),
                                         pre["f_min"].num(), fMax);
  blank_ = int(pre["blank_id"].num());
  // Keep the parsed document alive: arr() refers into it.
  const auto vocab = json::parse(readFile(modelDir / "vocab.json"));
  for (const auto& c : vocab.arr()) vocab_.push_back(c.str());
  // The blank comes after the characters; its slot makes the list one row wide.
  vocab_.push_back("");
}

CtcModel::~CtcModel() = default;

CtcOutput CtcModel::run(const float* audio, size_t n) {
  CtcOutput r;
  r.vocab = int(vocab_.size());
  const int frames = features_->frames(n);
  if (frames < 4) return r;
  auto& o = *ort_;
  auto* api = o.api;
  std::vector<float> feats = features_->compute(audio, n);
  int64_t featShape[3] = {1, features_->nMels(), frames};
  int64_t len = frames;
  int64_t lenShape[1] = {1};
  OrtValue* in[2] = {nullptr, nullptr};
  OrtValue* out = nullptr;
  struct Guard {
    const OrtApi* api;
    OrtValue** in;
    OrtValue** out;
    ~Guard() {
      if (in[0]) api->ReleaseValue(in[0]);
      if (in[1]) api->ReleaseValue(in[1]);
      if (*out) api->ReleaseValue(*out);
    }
  } guard{api, in, &out};
  o.check(api->CreateTensorWithDataAsOrtValue(o.memory, feats.data(), feats.size() * sizeof(float),
                                              featShape, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
                                              &in[0]));
  o.check(api->CreateTensorWithDataAsOrtValue(o.memory, &len, sizeof(len), lenShape, 1,
                                              ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, &in[1]));
  const char* inNames[2] = {"features", "feature_lengths"};
  const char* outNames[1] = {"log_probs"};
  o.check(api->Run(o.session, nullptr, inNames, in, 2, outNames, 1, &out));

  OrtTensorTypeAndShapeInfo* info = nullptr;
  o.check(api->GetTensorTypeAndShape(out, &info));
  size_t dims = 0;
  int64_t shape[3] = {0, 0, 0};
  OrtStatus* s = api->GetDimensionsCount(info, &dims);
  if (!s && dims == 3) s = api->GetDimensions(info, shape, 3);
  api->ReleaseTensorTypeAndShapeInfo(info);
  o.check(s);
  if (dims != 3) throw std::runtime_error("unexpected model output");
  float* data = nullptr;
  o.check(api->GetTensorMutableData(out, reinterpret_cast<void**>(&data)));
  r.frames = int(shape[1]);
  r.vocab = int(shape[2]);
  r.logProbs.assign(data, data + size_t(r.frames) * r.vocab);
  for (int t = 0; t < r.frames; t++) {
    float* row = &r.logProbs[size_t(t) * r.vocab];
    double mx = -std::numeric_limits<double>::infinity();
    for (int c = 0; c < r.vocab; c++) mx = std::max(mx, double(row[c]));
    double sum = 0;
    for (int c = 0; c < r.vocab; c++) sum += std::exp(row[c] - mx);
    const double lse = mx + std::log(sum);
    for (int c = 0; c < r.vocab; c++) row[c] = float(row[c] - lse);
  }
  foldLatin(r);
  return r;
}

// The model sometimes hears a Hebrew vowel as a Latin letter ("a" for the "אי"
// of "איבעית"). Latin letters are never written, so their probability joins the
// Hebrew letter that sounds like them (Dart OnnxCtcModel.foldLatin).
void CtcModel::foldLatin(CtcOutput& r) const {
  static const std::pair<const char*, const char*> kMap[] = {
      {"a", "\xD7\x90"}, {"e", "\xD7\x90"}, {"i", "\xD7\x99"}, {"o", "\xD7\x95"}, {"u", "\xD7\x95"}};
  std::vector<std::pair<int, int>> pairs;
  auto find = [&](const char* ch) {
    for (size_t i = 0; i < vocab_.size() && int(i) < r.vocab; i++)
      if (vocab_[i] == ch) return int(i);
    return -1;
  };
  for (const auto& [from, to] : kMap) {
    const int f = find(from), t = find(to);
    if (f >= 0 && t >= 0) pairs.emplace_back(f, t);
  }
  for (int t = 0; t < r.frames; t++) {
    float* row = &r.logProbs[size_t(t) * r.vocab];
    for (const auto& [f, to] : pairs) {
      const double a = row[to], b = row[f], m = std::max(a, b);
      row[to] = float(m + std::log(std::exp(a - m) + std::exp(b - m)));
      row[f] = -std::numeric_limits<float>::infinity();
    }
  }
}

// ---------------------------------------------------------------- language model

struct MappedLm : platform::MappedFile {
  using platform::MappedFile::MappedFile;
};

NgramLm::NgramLm(const Path& path) {
  file_ = std::make_unique<MappedLm>(path);
  base_ = file_->data();
  const uint64_t fileSize = file_->size();
  static const uint8_t magic[8] = {'O', 'T', 'Z', 'L', 'M', 0, 1, 0};
  if (fileSize < 40 || std::memcmp(base_, magic, 8) != 0)
    throw std::runtime_error("not an otzlm file");
  auto u32at = [&](size_t off) {
    uint32_t v;
    std::memcpy(&v, base_ + off, 4);
    return v;
  };
  auto f32at = [&](size_t off) {
    float v;
    std::memcpy(&v, base_ + off, 4);
    return v;
  };
  v_ = u32at(8);
  nb_ = u32at(12);
  nt_ = u32at(16);
  const uint32_t wb = u32at(20), db = u32at(24);
  step_ = f32at(28);
  backoff_ = f32at(32);
  unk_ = f32at(36);
  size_t o = 40;
  auto align = [&] { o = (o + 3) & ~size_t(3); };
  wOff_ = reinterpret_cast<const uint32_t*>(base_ + o);
  o += size_t(v_ + 1) * 4;
  wRaw_ = reinterpret_cast<const char*>(base_ + o);
  o += wb;
  align();
  dOff_ = reinterpret_cast<const uint32_t*>(base_ + o);
  o += size_t(v_ + 1) * 4;
  dRaw_ = reinterpret_cast<const char*>(base_ + o);
  o += db;
  align();
  uniQ_ = base_ + o;
  o += v_;
  align();
  biRow_ = reinterpret_cast<const uint32_t*>(base_ + o);
  o += size_t(v_ + 1) * 4;
  biCol_ = reinterpret_cast<const uint32_t*>(base_ + o);
  o += size_t(nb_) * 4;
  biQ_ = base_ + o;
  o += nb_;
  align();
  triRow_ = reinterpret_cast<const uint32_t*>(base_ + o);
  o += size_t(nb_ + 1) * 4;
  triCol_ = reinterpret_cast<const uint32_t*>(base_ + o);
  o += size_t(nt_) * 4;
  triQ_ = base_ + o;
  o += nt_;
  if (o > fileSize) throw std::runtime_error("truncated language model");
}

NgramLm::~NgramLm() = default;

std::string_view NgramLm::word(uint32_t i) const {
  return std::string_view(wRaw_ + wOff_[i], wOff_[i + 1] - wOff_[i]);
}

// Words are sorted by code point; for UTF-8 that is plain byte order.
int NgramLm::idOf(const std::string& w) const {
  uint32_t lo = 0, hi = v_;
  while (lo < hi) {
    const uint32_t mid = (lo + hi) / 2;
    if (word(mid) < std::string_view(w)) lo = mid + 1;
    else hi = mid;
  }
  return lo < v_ && word(lo) == w ? int(lo) : -1;
}

bool NgramLm::isPrefix(const std::string& prefix) const {
  uint32_t lo = 0, hi = v_;
  while (lo < hi) {
    const uint32_t mid = (lo + hi) / 2;
    if (word(mid) < std::string_view(prefix)) lo = mid + 1;
    else hi = mid;
  }
  return lo < v_ && word(lo).substr(0, prefix.size()) == prefix;
}

std::string NgramLm::displayOf(int id) const {
  if (id < 0) return "";
  return std::string(dRaw_ + dOff_[id], dOff_[id + 1] - dOff_[id]);
}

int64_t NgramLm::find(const uint32_t* rows, const uint32_t* cols, uint32_t row, uint32_t key) {
  uint32_t lo = rows[row], hi = rows[row + 1];
  const uint32_t end = hi;
  while (lo < hi) {
    const uint32_t mid = (lo + hi) / 2;
    if (cols[mid] < key) lo = mid + 1;
    else hi = mid;
  }
  return lo < end && cols[lo] == key ? int64_t(lo) : -1;
}

double NgramLm::score(int p2, int p1, int w) const {
  if (w < 0) return unk_;
  double penalty = 0;
  if (p1 >= 0 && p2 >= 0) {
    const int64_t pair = find(biRow_, biCol_, uint32_t(p2), uint32_t(p1));
    if (pair >= 0) {
      const int64_t k = find(triRow_, triCol_, uint32_t(pair), uint32_t(w));
      if (k >= 0) return -double(step_) * triQ_[k];
    }
    penalty += backoff_;
  }
  if (p1 >= 0) {
    const int64_t k = find(biRow_, biCol_, uint32_t(p1), uint32_t(w));
    if (k >= 0 && biQ_[k] != 255) return penalty - double(step_) * biQ_[k];
    penalty += backoff_;
  }
  return penalty - double(step_) * uniQ_[w];
}

// ---------------------------------------------------------------- decoder

static const char* const kFinals[][2] = {
    {"\xD7\x9A", "\xD7\x9B"},  // ך -> כ
    {"\xD7\x9D", "\xD7\x9E"},  // ם -> מ
    {"\xD7\x9F", "\xD7\xA0"},  // ן -> נ
    {"\xD7\xA3", "\xD7\xA4"},  // ף -> פ
    {"\xD7\xA5", "\xD7\xA6"},  // ץ -> צ
};

static std::string normChar(const std::string& ch) {
  for (const auto& f : kFinals)
    if (ch == f[0]) return f[1];
  return ch;
}

std::string normalizeLmWord(const std::string& w) {
  std::string out;
  for (const auto& ch : util::utf8Chars(w)) out += normChar(ch);
  return out;
}

static std::string restoreFinal(const std::string& w) {
  auto chars = util::utf8Chars(w);
  if (chars.size() < 2) return w;
  for (const auto& f : kFinals) {
    if (chars.back() == f[1]) {
      chars.back() = f[0];
      std::string out;
      for (const auto& c : chars) out += c;
      return out;
    }
  }
  return w;
}

static inline double logAddExp(double a, double b) {
  const double ninf = -std::numeric_limits<double>::infinity();
  if (a == ninf) return b;
  if (b == ninf) return a;
  const double m = std::max(a, b);
  return m + std::log(std::exp(a - m) + std::exp(b - m));
}

PhraseSet::PhraseSet(const Path& path, const NgramLm& lm) {
  std::ifstream f(path, std::ios::binary);
  std::string line;
  auto key2 = [](int a, int b) { return (uint64_t(uint32_t(a)) << 32) | uint32_t(b); };
  auto key3 = [](int a, int b, int c) {
    return (uint64_t(uint32_t(a)) << 42) ^ (uint64_t(uint32_t(b)) << 21) ^ uint64_t(uint32_t(c));
  };
  while (std::getline(f, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    line = line.substr(0, line.find('\t'));
    std::vector<int> ids;
    bool known = true;
    for (const auto& w : util::split(line, ' ')) {
      if (w.empty()) continue;
      const int id = lm.idOf(normalizeLmWord(w));
      if (id < 0) known = false;
      ids.push_back(id);
    }
    if (!known || ids.size() < 2) continue;
    for (size_t i = 1; i < ids.size(); i++) pairs_.insert(key2(ids[i - 1], ids[i]));
    for (size_t i = 2; i < ids.size(); i++) triples_.insert(key3(ids[i - 2], ids[i - 1], ids[i]));
    count_++;
  }
}

bool PhraseSet::pair(int a, int b) const {
  return a >= 0 && b >= 0 && pairs_.count((uint64_t(uint32_t(a)) << 32) | uint32_t(b));
}

bool PhraseSet::triple(int a, int b, int c) const {
  return a >= 0 && b >= 0 && c >= 0 &&
         triples_.count((uint64_t(uint32_t(a)) << 42) ^ (uint64_t(uint32_t(b)) << 21) ^
                        uint64_t(uint32_t(c)));
}

CtcDecoder::CtcDecoder(const std::vector<std::string>& vocab, int blank, const NgramLm& lm,
                       const PhraseSet* phrases, LmWeights weights)
    : vocab_(vocab), blank_(blank), space_(-1), lm_(lm), phrases_(phrases), w_(weights) {
  for (size_t i = 0; i < vocab_.size(); i++) {
    vocabNorm_.push_back(normChar(vocab_[i]));
    latin_.push_back(vocab_[i].size() == 1 && vocab_[i][0] >= 'a' && vocab_[i][0] <= 'z');
    if (vocab_[i] == " ") space_ = int(i);
  }
}

namespace {
struct Beam {
  std::string text;
  int prev2 = -1, prev1 = -1;  // LM ids; -1 = none or out of vocabulary
  std::string partialNorm;     // current word, normalized
  int last = -1;               // last character id of text
  double pb = -std::numeric_limits<double>::infinity();
  double pnb = -std::numeric_limits<double>::infinity();
  double lm = 0;
  bool hasLm = false;
  void mergeLm(double v) {
    lm = hasLm ? std::max(lm, v) : v;
    hasLm = true;
  }
  double total() const { return logAddExp(pb, pnb) + lm; }
};
}  // namespace

std::string CtcDecoder::decode(const CtcOutput& out, int beamWidth,
                               const std::set<std::string>& hotwords,
                               const std::vector<std::string>& context) const {
  const int v = out.vocab;
  const double ln10 = std::log(10.0);
  auto wordScore = [&](int p2, int p1, const std::string& word) {
    if (hotwords.count(word)) return w_.beta + w_.hotword;
    const int id = lm_.idOf(word);
    if (id < 0) return w_.beta + w_.oov;
    double bonus = 0;
    if (phrases_ && phrases_->pair(p1, id)) {
      bonus += w_.phrasePair;
      if (phrases_->triple(p2, p1, id)) bonus += w_.phraseTriple;
    }
    return w_.alpha * lm_.score(p2, p1, id) * ln10 + w_.beta + bonus;
  };

  // The text alone identifies a beam: context, previous words and the open word
  // all follow from it.
  std::unordered_map<std::string, Beam> beams;
  {
    Beam s;
    s.prev2 = context.size() > 1 ? lm_.idOf(context[context.size() - 2]) : -1;
    s.prev1 = context.empty() ? -1 : lm_.idOf(context.back());
    s.pb = 0;
    s.mergeLm(0);
    beams.emplace("", s);
  }
  for (int t = 0; t < out.frames; t++) {
    const float* row = &out.logProbs[size_t(t) * v];
    std::unordered_map<std::string, Beam> next;
    next.reserve(beams.size() * 8);
    auto at = [&](const std::string& text, const Beam& from) -> Beam& {
      auto it = next.find(text);
      if (it != next.end()) return it->second;
      Beam b;
      b.text = text;
      b.prev2 = from.prev2;
      b.prev1 = from.prev1;
      b.partialNorm = from.partialNorm;
      b.last = from.last;
      return next.emplace(text, std::move(b)).first->second;
    };
    for (const auto& [key, b] : beams) {
      const double pAll = logAddExp(b.pb, b.pnb);
      for (int c = 0; c < v; c++) {
        const double p = row[c];
        if (p <= w_.prune || (size_t(c) < latin_.size() && latin_[c])) continue;
        if (c == blank_) {
          Beam& e = at(b.text, b);
          e.pb = logAddExp(e.pb, pAll + p);
          e.mergeLm(b.lm);
          continue;
        }
        if (c == space_) {
          if (b.partialNorm.empty()) {
            Beam& e = at(b.text, b);
            e.pnb = logAddExp(e.pnb, pAll + p);
            e.mergeLm(b.lm);
            continue;
          }
          const std::string text = b.text + " ";
          const bool fresh = next.find(text) == next.end();
          Beam& e = at(text, b);
          if (fresh) {
            e.prev2 = b.prev1;
            e.prev1 = lm_.idOf(b.partialNorm);
            e.partialNorm.clear();
            e.last = c;
          }
          e.pnb = logAddExp(e.pnb, pAll + p);
          e.mergeLm(b.lm + wordScore(b.prev2, b.prev1, b.partialNorm));
          continue;
        }
        if (c == b.last) {
          // A doubled letter only after a blank.
          Beam& same = at(b.text, b);
          same.pnb = logAddExp(same.pnb, b.pnb + p);
          same.mergeLm(b.lm);
          const std::string text = b.text + vocab_[c];
          const bool fresh = next.find(text) == next.end();
          Beam& e = at(text, b);
          if (fresh) {
            e.partialNorm = b.partialNorm + vocabNorm_[c];
            e.last = c;
          }
          e.pnb = logAddExp(e.pnb, b.pb + p);
          e.mergeLm(b.lm);
          continue;
        }
        const std::string grown = b.partialNorm + vocabNorm_[c];
        // Leaving the known prefixes costs once; each further letter of a word that
        // is already unknown costs a little, so gluing known words onto an unknown
        // one is not cheaper than spacing them.
        double pen = 0;
        if (!lm_.isPrefix(grown) && !hotwords.count(grown))
          pen = (b.partialNorm.empty() || lm_.isPrefix(b.partialNorm)) ? w_.nonPrefix : w_.oovChar;
        const std::string text = b.text + vocab_[c];
        const bool fresh = next.find(text) == next.end();
        Beam& e = at(text, b);
        if (fresh) {
          e.partialNorm = grown;
          e.last = c;
        }
        e.pnb = logAddExp(e.pnb, pAll + p);
        e.mergeLm(b.lm + pen);
      }
    }
    std::vector<Beam*> sorted;
    sorted.reserve(next.size());
    for (auto& [k, b] : next) sorted.push_back(&b);
    const size_t keep = std::min(sorted.size(), size_t(beamWidth));
    std::partial_sort(sorted.begin(), sorted.begin() + keep, sorted.end(),
                      [](const Beam* a, const Beam* b) { return a->total() > b->total(); });
    std::unordered_map<std::string, Beam> kept;
    kept.reserve(keep);
    for (size_t i = 0; i < keep; i++) kept.emplace(sorted[i]->text, std::move(*sorted[i]));
    beams = std::move(kept);
  }

  const Beam* best = nullptr;
  double bestScore = -std::numeric_limits<double>::infinity();
  for (const auto& [k, b] : beams) {
    double s = b.total();
    if (!b.partialNorm.empty()) s += wordScore(b.prev2, b.prev1, b.partialNorm);
    if (s > bestScore) {
      bestScore = s;
      best = &b;
    }
  }
  return best ? util::trim(best->text) : "";
}

std::string CtcDecoder::display(const std::string& text,
                                const std::vector<std::string>& before) const {
  std::vector<std::string> words;
  for (auto& w : util::split(text, ' '))
    if (!w.empty()) words.push_back(std::move(w));
  return display(words, before, false);
}

std::string CtcDecoder::display(const std::vector<std::string>& given,
                                const std::vector<std::string>& before, bool lastIsDraft) const {
  // One word per item (a second pass's word may hold a space), but the draft
  // word as it came: as before letter names were written.
  std::vector<std::string> words;
  const bool draft = lastIsDraft && !given.empty();
  for (size_t i = 0; i + (draft ? 1 : 0) < given.size(); i++)
    for (auto& w : util::split(given[i], ' '))
      if (!w.empty()) words.push_back(std::move(w));
  if (draft) words.push_back(given.back());
  std::string out;
  auto add = [&](const std::string& d) {
    if (!out.empty()) out += ' ';
    out += d;
  };
  const auto written = writeLetterNames(words, before);
  size_t at = 0;  // the first input word [w] stands for
  for (size_t i = 0; i < written.size(); i++) {
    const auto& w = written[i];
    if (draft && i + 1 == written.size()) {
      for (size_t k = at; k < at + w.words; k++) add(words[k]);
    } else if (w.letters) {
      add(w.text);
    } else {
      const std::string d = lm_.displayOf(lm_.idOf(normalizeLmWord(w.text)));
      add(d.empty() ? restoreFinal(w.text) : d);
    }
    at += w.words;
  }
  return out;
}

// ---------------------------------------------------------------- phrase rescorer

namespace {
std::u32string toU32(const std::string& s) {
  std::u32string out;
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    const size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
    char32_t cp = n == 1 ? c : n == 2 ? (c & 0x1F) : n == 3 ? (c & 0x0F) : (c & 0x07);
    for (size_t k = 1; k < n && i + k < s.size(); k++) cp = (cp << 6) | (s[i + k] & 0x3F);
    out += cp;
    i += n;
  }
  return out;
}

// Letters the model swaps or drops by sound; only to pick candidates.
std::u32string skeletonOf(const std::string& text) {
  std::u32string out;
  for (char32_t c : toU32(text)) {
    switch (c) {
      case 0x05DA: c = 0x05DB; break;  // ך -> כ
      case 0x05DD: c = 0x05DE; break;  // ם -> מ
      case 0x05DF: c = 0x05E0; break;  // ן -> נ
      case 0x05E3: c = 0x05E4; break;  // ף -> פ
      case 0x05E5: c = 0x05E6; break;  // ץ -> צ
    }
    switch (c) {
      case 0x05D0: case 0x05D4: case 0x05E2: case 0x05D5: case 0x05D9:  // א ה ע ו י
      case U'"': case U'\'': case U' ':
        continue;
      case 0x05D7: case 0x05E7: c = 0x05DB; break;  // ח ק -> כ
      case 0x05D8: case 0x05D3: c = 0x05EA; break;  // ט ד -> ת
      case 0x05E1: c = 0x05E9; break;               // ס -> ש
    }
    out += c;
  }
  return out;
}

size_t editDistance(const std::u32string& a, const std::u32string& b) {
  std::vector<size_t> d(b.size() + 1);
  for (size_t j = 0; j <= b.size(); j++) d[j] = j;
  for (size_t i = 1; i <= a.size(); i++) {
    size_t prev = d[0];
    d[0] = i;
    for (size_t j = 1; j <= b.size(); j++) {
      const size_t cur = d[j];
      d[j] = std::min({d[j] + 1, d[j - 1] + 1, prev + (a[i - 1] == b[j - 1] ? 0 : 1)});
      prev = cur;
    }
  }
  return d[b.size()];
}

// How often each letter occurs (by code point modulo 32, as the Dart port).
std::array<int, 32> letterCounts(const std::u32string& s) {
  std::array<int, 32> out{};
  for (char32_t c : s) out[c % 32]++;
  return out;
}

// editDistance(a, b) if it is at most [max] and the lengths differ by at most 3,
// else -1. The letter counts give a cheap lower bound first: one edit changes
// them by at most 2.
int distanceOf(const std::u32string& a, const std::u32string& b, int max,
               const std::array<int, 32>& ca, const std::array<int, 32>& cb) {
  const size_t lengthDiff = a.size() > b.size() ? a.size() - b.size() : b.size() - a.size();
  if (lengthDiff > 3) return -1;
  int diff = 0;
  for (size_t k = 0; k < 32; k++) diff += std::abs(ca[k] - cb[k]);
  if (diff > 2 * max) return -1;
  const int d = int(editDistance(a, b));
  return d <= max ? d : -1;
}

std::vector<std::string> words(const std::string& s) {
  std::vector<std::string> out;
  for (auto& w : util::split(s, ' '))
    if (!w.empty()) out.push_back(std::move(w));
  return out;
}

std::string join(const std::vector<std::string>& ws, size_t from, size_t to) {
  std::string s;
  for (size_t i = from; i < to; i++) {
    if (i > from) s += ' ';
    s += ws[i];
  }
  return s;
}

constexpr size_t kMaxSpan = 6;
constexpr int kMaxRounds = 4;
constexpr double kLoose = 0.5;
}  // namespace

PhraseRescorer::PhraseRescorer(const std::vector<std::string>& vocab, int blank,
                               const NgramLm& lm, const std::vector<std::string>& phrases,
                               const Sounds& sounds, Sounds wordSounds, LmWeights weights)
    : blank_(blank), lm_(lm), w_(weights), wordSounds_(std::move(wordSounds)) {
  for (size_t i = 0; i < vocab.size(); i++) index_.emplace(vocab[i], int(i));
  for (const auto& p : phrases) {
    Phrase ph{words(p), normalizeLmWord(p), {}};
    if (ph.words.size() < 2 || skeletonOf(p).empty()) continue;
    ph.spellings.push_back({ph.words, skeletonOf(p), letterCounts(skeletonOf(p))});
    if (auto it = sounds.find(p); it != sounds.end()) {
      for (const auto& s : it->second) {
        if (s == p || skeletonOf(s).empty()) continue;
        // A sound with fewer words leaves the last ones empty ("בוייסאמ" for
        // איבעית אימא); one with more joins its tail into the last.
        auto sw = words(s);
        if (sw.size() < ph.words.size()) {
          sw.resize(ph.words.size());
        } else if (sw.size() > ph.words.size()) {
          std::string tail = join(sw, ph.words.size() - 1, sw.size());
          sw.resize(ph.words.size());
          sw.back() = tail;
        }
        ph.spellings.push_back({std::move(sw), skeletonOf(s), letterCounts(skeletonOf(s))});
      }
    }
    if (ph.spellings.size() > 1) sounded_++;
    phrases_.push_back(std::move(ph));
  }
  for (size_t pi = 0; pi < phrases_.size(); pi++)
    for (size_t si = 0; si < phrases_[pi].spellings.size(); si++) {
      const size_t n = phrases_[pi].spellings[si].skeleton.size();
      byLength_[n].push_back(flat_.size());
      flat_.push_back({pi, si});
      maxDistance_ = std::max(maxDistance_, int(kLoose * double(n)));
    }
}

std::vector<std::pair<size_t, int>> PhraseRescorer::matches(const std::u32string& ss) const {
  const auto counts = letterCounts(ss);
  std::vector<std::pair<size_t, int>> out;
  for (size_t id : closeTo(ss.size())) {
    const auto& sp = phrases_[flat_[id].first].spellings[flat_[id].second];
    const int d = distanceOf(ss, sp.skeleton, int(kLoose * double(sp.skeleton.size())), counts, sp.counts);
    if (d >= 0) out.push_back({id, d});
  }
  return out;
}

// Spellings whose skeleton length is within 3 of [n], in list order.
std::vector<size_t> PhraseRescorer::closeTo(size_t n) const {
  std::vector<size_t> ids;
  for (size_t len = n > 3 ? n - 3 : 0; len <= n + 3; len++)
    if (auto it = byLength_.find(len); it != byLength_.end())
      ids.insert(ids.end(), it->second.begin(), it->second.end());
  std::sort(ids.begin(), ids.end());
  return ids;
}

PhraseRescorer::Sounds PhraseRescorer::loadWordSounds(const std::vector<Path>& paths) {
  Sounds out;
  for (auto& [k, vs] : loadSounds(paths)) {
    auto& list = out[normalizeLmWord(k)];
    for (auto& v : vs)
      if (std::find(list.begin(), list.end(), v) == list.end()) list.push_back(v);
  }
  return out;
}

PhraseRescorer::Sounds PhraseRescorer::loadSounds(const std::vector<Path>& paths) {
  Sounds out;
  for (const auto& path : paths) {
    std::ifstream f(path, std::ios::binary);
    std::string line;
    while (std::getline(f, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (util::trim(line).empty() || line[0] == '#') continue;
      auto parts = util::split(line, '\t');
      auto& list = out[util::trim(parts[0])];
      for (size_t i = 1; i < parts.size(); i++) {
        const std::string v = util::trim(parts[i]);
        if (!v.empty() && std::find(list.begin(), list.end(), v) == list.end()) list.push_back(v);
      }
    }
  }
  return out;
}

std::vector<int> PhraseRescorer::labels(const std::vector<std::string>& sounded) const {
  // A sounded "word" may be empty or hold several words (a personal sound).
  std::vector<std::string> ws;
  for (const auto& w : sounded)
    for (auto& x : words(w)) ws.push_back(std::move(x));
  std::vector<int> out;
  const auto space = index_.find(" ");
  for (size_t k = 0; k < ws.size(); k++) {
    if (k > 0 && space != index_.end()) out.push_back(space->second);
    // The last letter of a word in its final form, as the model writes it.
    for (const auto& ch : util::utf8Chars(restoreFinal(ws[k])))
      if (auto it = index_.find(ch); it != index_.end()) out.push_back(it->second);
  }
  return out;
}

double PhraseRescorer::lmScore(const std::vector<std::string>& ws) const {
  const double ln10 = std::log(10.0);
  int p2 = -1, p1 = -1;
  double s = 0;
  for (const auto& raw : ws) {
    std::string w;
    for (char c : raw)
      if (c != '"' && c != '\'') w += c;
    const int id = lm_.idOf(normalizeLmWord(w));
    s += id < 0 ? w_.oov + w_.beta : w_.alpha * lm_.score(p2, p1, id) * ln10 + w_.beta;
    p2 = p1;
    p1 = id;
  }
  return s;
}

// log P(labels | audio): the CTC forward pass in probabilities, normalized at
// every frame (no exp/log in the inner loop).
double PhraseRescorer::ctcLogProb(const std::vector<double>& p, int frames, int v,
                                  const std::vector<int>& labels) const {
  const double ninf = -std::numeric_limits<double>::infinity();
  const size_t s = labels.size() * 2 + 1;
  std::vector<int> ext(s, blank_);
  for (size_t k = 0; k < labels.size(); k++) ext[2 * k + 1] = labels[k];
  // A label may skip the blank before it unless it repeats the label two back.
  std::vector<char> skip(s, 0);
  for (size_t i = 2; i < s; i++) skip[i] = ext[i] != blank_ && ext[i] != ext[i - 2];
  std::vector<double> alpha(s, 0.0), next(s, 0.0);
  alpha[0] = p[blank_];
  if (s > 1) alpha[1] = p[ext[1]];
  double logScale = 0;
  for (int t = 1; t < frames; t++) {
    double sum = 0;
    for (size_t i = 0; i < s; i++) sum += alpha[i];
    if (sum <= 0) return ninf;
    logScale += std::log(sum);
    const double* row = &p[size_t(t) * v];
    for (size_t i = 0; i < s; i++) {
      double a = alpha[i];
      if (i >= 1) a += alpha[i - 1];
      if (skip[i]) a += alpha[i - 2];
      next[i] = a / sum * row[ext[i]];
    }
    std::swap(alpha, next);
  }
  const double end = s > 1 ? alpha[s - 1] + alpha[s - 2] : alpha[s - 1];
  return end <= 0 ? ninf : logScale + std::log(end);
}

std::vector<std::string> PhraseRescorer::rescore(const CtcOutput& out,
                                                 std::vector<std::string> written) const {
  if (out.frames == 0 || written.empty()) return written;
  const int v = out.vocab;
  std::vector<double> probs(out.logProbs.size());
  for (size_t k = 0; k < probs.size(); k++) probs[k] = std::exp(double(out.logProbs[k]));
  // The same candidate comes back from several spans and every round. The key
  // separates words by a character no word holds: a sounded word may hold a space.
  std::unordered_map<std::string, double> memo;
  auto keyOf = [](const std::vector<std::string>& w, const std::vector<std::string>& s) {
    std::string key;
    for (const auto& x : s) key += x + '\x02';
    key += '\x01';
    for (const auto& x : w) key += x + '\x02';
    return key;
  };
  auto score = [&](const std::vector<std::string>& w, const std::vector<std::string>& s) {
    return ctcLogProb(probs, out.frames, v, labels(s)) + lmScore(w);
  };
  struct Cand {
    std::vector<std::string> w, s;
    std::string key;
  };
  const unsigned threads = std::max(1u, std::min(6u, std::thread::hardware_concurrency()));
  // Skeleton -> the spellings close to it: most spans and glued words come back
  // unchanged in the next round.
  std::unordered_map<std::u32string, std::vector<std::pair<size_t, int>>> matchCache;
  auto matchesOf = [&](const std::u32string& ss) -> const std::vector<std::pair<size_t, int>>& {
    auto it = matchCache.find(ss);
    if (it == matchCache.end()) it = matchCache.emplace(ss, matches(ss)).first;
    return it->second;
  };

  // Each word is written one way and scored against the audio another; only the
  // words of a swapped-in phrase differ.
  std::vector<std::string> sounded = written;
  // Candidates that may still be scored; a memo hit is free.
  size_t remaining = maxCandidates;
  for (int round = 0; round < kMaxRounds; round++) {
    if (remaining == 0) break;
    // This round's share: half of what is left (the last round gets the rest).
    // Most wins, and the largest, are in the first round; what a round does not
    // use flows on.
    const int roundsLeft = kMaxRounds - round;
    const size_t cap = roundsLeft == 1 ? remaining : (remaining + 1) / 2;
    const std::string curKey = keyOf(written, sounded);
    if (!memo.count(curKey)) memo.emplace(curKey, score(written, sounded));
    double best = memo[curKey];
    // Collect this round's candidates in order (up to the share), score the new
    // ones on several threads, then take the first best in order: the same pick
    // as one by one.
    std::vector<Cand> cands;
    std::vector<size_t> todo;  // the new ones, as indices into cands
    std::unordered_set<std::string> queued;
    // False once the share is spent: the caller stops generating. The budget is
    // checked before every candidate, memo hit or not, so generation stops at a
    // fixed point that does not depend on speed.
    auto add = [&](std::vector<std::string> cw, std::vector<std::string> cs) {
      if (todo.size() >= cap) return false;
      std::string key = keyOf(cw, cs);
      if (!memo.count(key) && queued.insert(key).second) todo.push_back(cands.size());
      cands.push_back({std::move(cw), std::move(cs), std::move(key)});
      return true;
    };

    // The candidates of a round, in the order the budget is spent, chosen by the
    // chance to win: nearly every swap that is kept has the phrase's exact
    // skeleton (distance 0), a few are at distance 1 or 2, although the
    // threshold allows up to half the skeleton's length. So all candidates at
    // distance 0 first, then distance 1, and so on; at the same distance:
    // 1. word-sound swaps (a few per sentence, no acoustic work); 2. spans of
    // whole words, by spelling in list order (the phrases are sorted by
    // frequency, a phrase before its sounds), and per spelling the shorter spans
    // first, left to right; 3. glued-word splits (only words the LM does not
    // know), which are several times as many and win more rarely, in their
    // generation order. As candidates() in the spec.
    // 1. A word written exactly as a frequent word sounds ("קרו" = קְרָא): the
    // audio stays, only the LM judges the spelling.
    bool open = true;
    for (size_t k = 0; k < written.size() && open; k++) {
      if (written[k] != sounded[k]) continue;
      auto it = wordSounds_.find(normalizeLmWord(written[k]));
      if (it == wordSounds_.end()) continue;
      for (const auto& x : it->second) {
        auto cw = written;
        cw[k] = x;
        if (!(open = add(std::move(cw), sounded))) break;
      }
    }

    // The matches of the next two stages by skeleton distance: only a short
    // description of each; the full sentence is built when its turn comes.
    // 2. Spans of whole words, shortest first, left to right: spelling << 10 | span.
    struct Span {
      size_t i, j;
      std::u32string skeleton;
      std::string norm;
    };
    std::vector<Span> spans;
    for (size_t n = 1; n <= std::min(written.size(), kMaxSpan); n++)
      for (size_t i = 0; i + n <= written.size(); i++)
        spans.push_back({i, i + n, skeletonOf(join(written, i, i + n)),
                         normalizeLmWord(join(written, i, i + n))});
    std::vector<std::vector<uint32_t>> spanHits(size_t(maxDistance_) + 1);
    for (size_t n = 0; n < spans.size(); n++)
      for (const auto& [id, d] : matchesOf(spans[n].skeleton)) {
        if (spans[n].norm == phrases_[flat_[id].first].norm) continue;
        spanHits[size_t(d)].push_back(uint32_t(id) << 10 | uint32_t(n));
      }
    for (auto& bucket : spanHits) std::sort(bucket.begin(), bucket.end());

    // 3. Inside a word the LM does not know, glued by the beam ("הבוייסאמקרו"):
    // part of it becomes a phrase, the rest stays as words ("ה" + איבעית אימא +
    // "קרו"): (word, start, end, spelling).
    struct Glued {
      size_t k, a, b, id;
    };
    std::vector<std::vector<Glued>> gluedHits(size_t(maxDistance_) + 1);
    std::vector<std::vector<std::string>> charsOf(written.size());
    for (size_t k = 0; k < written.size(); k++) {
      const std::string& w = written[k];
      if (w != sounded[k]) continue;
      charsOf[k] = util::utf8Chars(w);
      const auto& chars = charsOf[k];
      std::string stripped;
      for (char c : w)
        if (c != '"' && c != '\'') stripped += c;
      if (chars.size() < 4 || lm_.idOf(normalizeLmWord(stripped)) >= 0) continue;
      for (size_t a = 0; a < chars.size(); a++) {
        for (size_t b = a + 1; b <= chars.size(); b++) {
          if (a == 0 && b == chars.size()) continue;
          std::string piece;
          for (size_t c = a; c < b; c++) piece += chars[c];
          for (const auto& [id, d] : matchesOf(skeletonOf(piece)))
            gluedHits[size_t(d)].push_back({k, a, b, id});
        }
      }
    }
    // A leftover of one or two letters may also be dropped (often the phrase's
    // own vowel, heard twice), and a leftover may take its word-sounds spelling
    // in the same step: "קרו" alone after the phrase scores worse than the glued
    // word, "קרא" better. (written, sounded) choices for a leftover; {"", ""} = none.
    auto leftovers = [&](const std::string& piece, bool keep) {
      std::vector<std::pair<std::string, std::string>> out;
      if (piece.empty() || !keep) return decltype(out){{"", ""}};
      out.push_back({piece, piece});
      if (auto it = wordSounds_.find(normalizeLmWord(piece)); it != wordSounds_.end())
        for (const auto& x : it->second) out.push_back({x, piece});
      return out;
    };
    auto expandGlued = [&](const Glued& g) {
      const auto& chars = charsOf[g.k];
      auto piece = [&](size_t a, size_t b) {
        std::string s;
        for (size_t c = a; c < b; c++) s += chars[c];
        return s;
      };
      const auto& ph = phrases_[flat_[g.id].first];
      const auto& sp = ph.spellings[flat_[g.id].second];
      const std::string pre = piece(0, g.a), post = piece(g.b, chars.size());
      const size_t preLen = g.a, postLen = chars.size() - g.b;
      for (int keepPre = 1; keepPre >= (preLen > 0 && preLen <= 2 ? 0 : 1); keepPre--) {
        for (int keepPost = 1; keepPost >= (postLen > 0 && postLen <= 2 ? 0 : 1); keepPost--) {
          for (const auto& left : leftovers(pre, preLen && keepPre)) {
            for (const auto& right : leftovers(post, postLen && keepPost)) {
              std::vector<std::string> cw(written.begin(), written.begin() + g.k);
              std::vector<std::string> cs(sounded.begin(), sounded.begin() + g.k);
              if (!left.first.empty()) cw.push_back(left.first), cs.push_back(left.second);
              cw.insert(cw.end(), ph.words.begin(), ph.words.end());
              cs.insert(cs.end(), sp.words.begin(), sp.words.end());
              if (!right.first.empty()) cw.push_back(right.first), cs.push_back(right.second);
              cw.insert(cw.end(), written.begin() + g.k + 1, written.end());
              cs.insert(cs.end(), sounded.begin() + g.k + 1, sounded.end());
              if (!add(std::move(cw), std::move(cs))) return false;
            }
          }
        }
      }
      return true;
    };
    for (int d = 0; d <= maxDistance_ && open; d++) {
      for (uint32_t packed : spanHits[size_t(d)]) {
        const auto& ph = phrases_[flat_[packed >> 10].first];
        const auto& sp = ph.spellings[flat_[packed >> 10].second];
        const Span& span = spans[packed & 1023];
        std::vector<std::string> cw(written.begin(), written.begin() + span.i);
        cw.insert(cw.end(), ph.words.begin(), ph.words.end());
        cw.insert(cw.end(), written.begin() + span.j, written.end());
        std::vector<std::string> cs(sounded.begin(), sounded.begin() + span.i);
        cs.insert(cs.end(), sp.words.begin(), sp.words.end());
        cs.insert(cs.end(), sounded.begin() + span.j, sounded.end());
        if (!(open = add(std::move(cw), std::move(cs)))) break;
      }
      for (size_t g = 0; g < gluedHits[size_t(d)].size() && open; g++)
        open = expandGlued(gluedHits[size_t(d)][g]);
    }

    std::vector<double> scores(todo.size());
    if (todo.size() < 8 || threads == 1) {
      for (size_t n = 0; n < todo.size(); n++) scores[n] = score(cands[todo[n]].w, cands[todo[n]].s);
    } else {
      std::vector<std::thread> pool;
      for (unsigned t = 1; t < threads; t++) pool.emplace_back([&, t] {
        for (size_t n = t; n < todo.size(); n += threads)
          scores[n] = score(cands[todo[n]].w, cands[todo[n]].s);
      });
      for (size_t n = 0; n < todo.size(); n += threads)
        scores[n] = score(cands[todo[n]].w, cands[todo[n]].s);
      for (auto& th : pool) th.join();
    }
    for (size_t n = 0; n < todo.size(); n++) memo.emplace(cands[todo[n]].key, scores[n]);
    remaining -= todo.size();
    const Cand* pick = nullptr;
    for (const auto& c : cands) {
      const double s = memo[c.key];
      if (s > best) {
        best = s;
        pick = &c;
      }
    }
    if (!pick) break;
    written = pick->w;
    sounded = pick->s;
  }
  return written;
}

// ---------------------------------------------------------------- live transcriber

namespace {
constexpr int kRate = 16000;
constexpr double kUpdateEvery = 0.25;
constexpr double kSilenceToEnd = 0.6;
constexpr double kMaxSegment = 15.0;
constexpr double kPrerollSec = 0.3;
constexpr double kMinSpeechSec = 0.25;

// Word-level edit distance (insertions, deletions, substitutions).
size_t wordDistance(const std::vector<std::string>& a, const std::vector<std::string>& b) {
  std::vector<size_t> d(b.size() + 1);
  for (size_t j = 0; j <= b.size(); j++) d[j] = j;
  for (size_t i = 1; i <= a.size(); i++) {
    size_t diag = d[0];
    d[0] = i;
    for (size_t j = 1; j <= b.size(); j++) {
      const size_t up = d[j];
      d[j] = std::min({d[j] + 1, d[j - 1] + 1, diag + (a[i - 1] == b[j - 1] ? 0 : 1)});
      diag = up;
    }
  }
  return d[b.size()];
}
}  // namespace

bool keepShownWords() {
  static const bool value = platform::env("OTZARIA_VOICE_KEEP_SHOWN") != "0";
  return value;
}

double vadMin() {
  static const double value = [] {
    const auto v = platform::env("OTZARIA_VOICE_VAD_MIN");
    return v.empty() ? 0.012 : std::max(0.0, atof(v.c_str()));
  }();
  return value;
}

// The level rule (EXP-2026-013). The estimate E is one per process: the largest
// 20 ms frame RMS of the speaker's recognized speech, starting at kLevelRef.
namespace {
constexpr double kLevelRef = 0.10;     // R: from here up the threshold is vadMin()
constexpr double kLevelRatio = 0.12;   // the absolute threshold = kLevelRatio * E
constexpr double kLevelFloor = 0.0006; // and never under this
constexpr double kColdSec = 0.5;       // L2: this much sound above the floor starts cold
double levelEst = kLevelRef;
bool levelLearned = false;  // E was set in this process (a recognized segment, or the cold start)
}  // namespace

int levelRule() {
  static const int value = [] {
    const auto v = platform::env("OTZARIA_VOICE_LEVEL");
    if (v.empty()) return 1;  // the default: L1
    if (v == "0") return 0;
    if (v == "1") return 1;
    if (v == "2") return 2;
    platform::log("level rule unknown: " + v);
    return 0;
  }();
  return value;
}

double levelEstimate() { return levelEst; }

void resetLevelEstimate() {
  levelEst = kLevelRef;
  levelLearned = false;
}

LiveTranscriber::LiveTranscriber(CtcModel& model, const CtcDecoder& decoder,
                                 std::set<std::string> hotwords, std::vector<std::string> context,
                                 const PhraseRescorer* rescorer)
    : model_(model), decoder_(decoder), rescorer_(rescorer), hotwords_(std::move(hotwords)),
      context_(std::move(context)) {}

LiveTranscriber::~LiveTranscriber() {
  if (worker_.joinable()) stopWorker();
}

std::vector<LiveUpdate> LiveTranscriber::add(const float* chunk, size_t n) {
  std::vector<LiveUpdate> out;
  call_ = calls_++;
  // What the revise worker finished before this call goes out first.
  if (revise_) collect(out, call_);
  constexpr size_t frame = 320;  // 20ms
  draftDue_ = false;
  for (size_t o = 0; o < n; o += frame) step(chunk + o, std::min(frame, n - o), out);
  // However much audio piled up while decoding fell behind, one draft on where
  // the segment is now: each draft decodes the whole segment, so one per 0.25 s
  // of backlog only grows the backlog.
  if (draftDue_ && inSpeech_) update(out);
  return out;
}

std::vector<LiveUpdate> LiveTranscriber::finish() {
  std::vector<LiveUpdate> out;
  call_ = calls_++;
  if (revise_) collect(out, call_);
  if (inSpeech_) {
    timings_.back().closedBy = "stop";
    endSegment(out);
  }
  return out;
}

void LiveTranscriber::step(const float* part, size_t n, std::vector<LiveUpdate>& out) {
  const size_t at = fed_;
  fed_ += n;
  // The open window (revise) keeps every sample from its start. Once a frame
  // starts kRevisePause after the last segment's speechEnd, no segment can join
  // any more, and the window's audio is let go.
  if (revise_ && winOpen_) {
    if (!inSpeech_ &&
        (long long)at - (long long)timings_.back().speechEnd >= (long long)kRevisePause) {
      winOpen_ = false;
      win_.clear();
      win_.shrink_to_fit();
      winSegments_.clear();
    } else {
      win_.insert(win_.end(), part, part + n);
      winMax_ = std::max(winMax_, win_.size());
    }
  }
  const double sec = double(n) / kRate;
  double sum = 0, peak = 0;
  for (size_t i = 0; i < n; i++) {
    sum += double(part[i]) * part[i];
    peak = std::max(peak, double(std::fabs(part[i])));
  }
  const double level = std::sqrt(sum / n);
  // Noise floor: drops at once, rises slowly.
  floor_ = floor_ < 0 ? level : std::min(level, floor_ * 1.02 + 1e-5);
  const int rule = levelRule();
  // L2, cold start: nothing was learned in this process, and sound above the
  // floor keeps arriving outside a segment: the estimate is its largest frame.
  if (rule == 2 && !levelLearned && !inSpeech_) {
    if (level > std::max(kLevelFloor, floor_ * 3)) {
      candSec_ += sec;
      candPeak_ = std::max(candPeak_, level);
    }
    if (candSec_ >= kColdSec) {
      levelEst = candPeak_;
      levelLearned = true;
    }
  }
  // The absolute part of the threshold: fixed (rule 0), or a share of the
  // speaker's level, never above the fixed one.
  const double absolute =
      rule == 0 ? vadMin() : std::min(vadMin(), std::max(kLevelFloor, kLevelRatio * levelEst));
  const double threshold = std::max(absolute, floor_ * 3);
  const bool speaking = level > threshold;

  if (!inSpeech_) {
    preroll_.emplace_back(part, part + n);
    prerollSec_ += sec;
    while (prerollSec_ > kPrerollSec && preroll_.size() > 1) {
      prerollSec_ -= double(preroll_.front().size()) / kRate;
      preroll_.erase(preroll_.begin());
    }
    if (!speaking) return;
    inSpeech_ = true;
    segmentId_++;
    SegmentTiming t;
    t.segment = segmentId_;
    t.speechStart = at;
    t.speechEnd = fed_;
    t.floorAtOpen = floor_;
    t.maxThreshold = threshold;
    t.peak = peak;
    t.speechRms = level;
    t.framePeak = level;
    t.absThreshold = absolute;
    timings_.push_back(t);
    speechSq_ = sum;
    speechN_ = n;
    shownWords_ = false;
    lastShown_.clear();
    segment_.clear();
    for (const auto& p : preroll_) segment_.insert(segment_.end(), p.begin(), p.end());
    preroll_.clear();
    prerollSec_ = 0;
    speechSec_ = 0;
    silenceSec_ = 0;
    sinceUpdate_ = 0;
    committed_.clear();
    previous_.clear();
    hasPrevious_ = false;
    if (revise_) openContext_ = context_;  // a window this segment starts decodes with it
    return;
  }

  segment_.insert(segment_.end(), part, part + n);
  sinceUpdate_ += n;
  SegmentTiming& t = timings_.back();
  t.peak = std::max(t.peak, peak);
  t.maxThreshold = std::max(t.maxThreshold, threshold);
  t.framePeak = std::max(t.framePeak, level);
  t.absThreshold = absolute;
  if (speaking) {
    speechSec_ += sec;
    silenceSec_ = 0;
    t.speechEnd = fed_;
    speechSq_ += sum;
    speechN_ += n;
    t.speechRms = std::sqrt(speechSq_ / double(speechN_));
  } else {
    silenceSec_ += sec;
  }
  if (silenceSec_ >= kSilenceToEnd || double(segment_.size()) / kRate >= kMaxSegment) {
    timings_.back().closedBy = silenceSec_ >= kSilenceToEnd ? "silence" : "length";
    endSegment(out);
  } else if (double(sinceUpdate_) >= kUpdateEvery * kRate) {
    sinceUpdate_ = 0;
    if (draftDue_) timings_.back().skipped++;
    draftDue_ = true;  // add() drafts once, at the end
  }
}

std::vector<std::string> LiveTranscriber::recognize(int beam, CtcOutput* keep) {
  CtcOutput r = model_.run(segment_.data(), segment_.size());
  if (r.frames == 0) return {};
  std::vector<std::string> words;
  for (auto& w : util::split(decoder_.decode(r, beam, hotwords_, context_), ' '))
    if (!w.empty()) words.push_back(std::move(w));
  if (keep) *keep = std::move(r);
  return words;
}

void LiveTranscriber::update(std::vector<LiveUpdate>& out) {
  const auto hyp = recognize(8);
  if (hasPrevious_) {
    size_t agree = 0;
    const long limit = long(std::min(previous_.size(), hyp.size())) - 1;
    while (long(agree) < limit && previous_[agree] == hyp[agree]) agree++;
    if (agree > committed_.size()) committed_.assign(hyp.begin(), hyp.begin() + agree);
  }
  previous_ = hyp;
  hasPrevious_ = true;
  timings_.back().drafts++;
  std::vector<std::string> shown = committed_;
  if (hyp.size() > committed_.size())
    shown.insert(shown.end(), hyp.begin() + committed_.size(), hyp.end());
  std::string text = display(shown, true);
  SegmentTiming& t = timings_.back();
  if (!text.empty()) shownWords_ = t.shownWords = true;
  t.lastShown = int(shown.size());
  t.shownMax = std::max(t.shownMax, t.lastShown);
  t.lastDraft = text;
  lastShown_ = std::move(shown);
  out.push_back({segmentId_, std::move(text), false});
}

void LiveTranscriber::endSegment(std::vector<LiveUpdate>& out) {
  inSpeech_ = false;
  draftDue_ = false;  // the final decode replaces it
  SegmentTiming& t = timings_.back();
  t.end = fed_;
  t.samples = segment_.size();
  t.floorAtClose = floor_;
  t.closing = std::chrono::steady_clock::now();
  // Draft against final, for the log and --eval (the final always replaces the
  // draft: its beam and second pass are the more accurate).
  auto record = [&](const std::vector<std::string>& words, const std::string& text) {
    t.finalWords = int(words.size());
    t.hasText = !text.empty();
    if (text.empty()) {
      (shownWords_ ? t.erasedShown : t.erasedAfterEmpty) = true;
      return;
    }
    const int shown = int(lastShown_.size()), final = int(words.size());
    t.finalShorter = final <= shown - 2 && 2 * final < shown;
    // The last draft word may be cut ("חו" of "חושן"), and words the final adds
    // at the end (after a stop, a cut or skipped drafts) are not a difference.
    if (shown - 1 >= 2) {
      const std::vector<std::string> settled(lastShown_.begin(), lastShown_.end() - 1);
      const std::vector<std::string> head(
          words.begin(), words.begin() + std::min(words.size(), settled.size()));
      t.finalDifferent = 2 * wordDistance(settled, head) >= settled.size();
    }
  };
  // A segment with little speech is a cough or a click, unless a draft already
  // showed words: then the final decode settles it (the speech of a quiet
  // microphone may stay under the threshold).
  std::string shown;          // revise: the segment's text as the client has it now
  bool decodedFinal = false;  // it got a final decode
  if (speechSec_ >= kMinSpeechSec || (keepShownWords() && shownWords_)) {
    CtcOutput r;
    const auto finalWords = recognize(kFinalBeam, &r);
    // With a second pass, it gets the final decode of the whole segment (the
    // final update may revise committed words). Without one, the final decode
    // only completes what follows the committed words. Joining like that loses
    // words when the final decode glues differently: "אי" committed + a final
    // decode of one word = "אי" alone.
    std::vector<std::string> words;
    if (rescorer_ && r.frames) {
      words = rescorer_->rescore(r, finalWords);
    } else {
      words = committed_;
      if (finalWords.size() > committed_.size())
        words.insert(words.end(), finalWords.begin() + committed_.size(), finalWords.end());
    }
    std::string text = display(words, false);
    record(words, text);
    // The level rule learns from a segment whose final has text: up at once,
    // down by half the distance.
    if (levelRule() != 0 && t.hasText) {
      levelEst = std::max(t.framePeak, 0.5 * levelEst + 0.5 * t.framePeak);
      levelLearned = true;
    }
    out.push_back({segmentId_, std::move(text), true});
    shown = out.back().text;
    decodedFinal = true;
    for (const auto& w : words) context_.push_back(normalizeLmWord(w));
    if (context_.size() > 2) context_.erase(context_.begin(), context_.end() - 2);
  } else if (hasPrevious_) {
    // Too short (a cough, a click) after a draft was sent: clear it.
    record({}, "");
    out.push_back({segmentId_, "", true});
  }
  t.decoded = std::chrono::steady_clock::now();
  t.levelEst = levelEst;
  // Revise: after the final text is out, the window rule (segment_ still holds the
  // segment's audio); the live path does not wait for the worker.
  if (revise_ && !closed_) windowOnClose(t, shown, decodedFinal);
  shownWords_ = false;
  lastShown_.clear();
  segment_.clear();
  segment_.shrink_to_fit();
  committed_.clear();
  previous_.clear();
  hasPrevious_ = false;
}

// [context_] holds the words written before this segment: a numbering word said
// before the pause still makes the letter names after it letters.
std::string LiveTranscriber::display(const std::vector<std::string>& words,
                                     bool lastIsDraft) const {
  return decoder_.display(words, context_, lastIsDraft);
}

// ---------------------------------------------------------------- revise worker
// (engine.h, kReviseBeam.) Threads: the live path (add, finish, stop, cancel, the
// drains and the accessors: one thread, the caller's) and the worker. Everything
// both touch is under mu_: queue_, inFlight_, stopping_, workerRunning_, ready_,
// lastText_, log_ and stats_. The worker reads model_, decoder_, rescorer_ and
// hotwords_, which nothing changes after the constructor, and reviseBeam_, set
// before it starts; it calls model_.run (the same ONNX Runtime session as the live
// path, at the same time), decoder_.decode, rescorer_->rescore and
// decoder_.display with the window's own context, all const but model_.run, whose
// state (OrtState) is not changed after it is built. It never calls display() of
// this class, which reads context_.

void LiveTranscriber::enableRevise(int beam, bool singleSegments) {
  if (revise_) return;
  if (fed_ || calls_) throw std::logic_error("enableRevise: after audio went in");
  reviseBeam_ = beam;
  reviseSingle_ = singleSegments;
  worker_ = std::thread([this] { reviseLoop(); });
  revise_ = true;
  std::unique_lock<std::mutex> lock(mu_);
  idle_.wait(lock, [this] { return workerRunning_; });
}

bool LiveTranscriber::workerStarted() {
  std::lock_guard<std::mutex> lock(mu_);
  return workerRunning_;
}

bool LiveTranscriber::decodingNow() {
  std::lock_guard<std::mutex> lock(mu_);
  return inFlight_;
}

size_t LiveTranscriber::queueLength() {
  std::lock_guard<std::mutex> lock(mu_);
  return queue_.size() + (inFlight_ ? 1 : 0);
}

ReviseStats LiveTranscriber::reviseStats() {
  std::lock_guard<std::mutex> lock(mu_);
  return stats_;
}

std::vector<Revision> LiveTranscriber::revisions() {
  std::lock_guard<std::mutex> lock(mu_);
  return log_;
}

// Under mu_: moves what the worker finished to [out], whole revisions in order.
void LiveTranscriber::take(std::vector<LiveUpdate>& out, int call) {
  for (auto& [window, u] : ready_) {
    if (u.revisedLast) {
      log_[size_t(window)].delivered = call;
      stats_.sent++;
    }
    out.push_back(std::move(u));
  }
  ready_.clear();
}

void LiveTranscriber::collect(std::vector<LiveUpdate>& out, int call) {
  std::lock_guard<std::mutex> lock(mu_);
  take(out, call);
}

// Segment t just closed, and the client shows [shown] for it.
void LiveTranscriber::windowOnClose(const SegmentTiming& t, const std::string& shown, bool decoded) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    lastText_[t.segment] = shown;
  }
  bool join = false;
  if (winOpen_ && t.segment >= 2) {
    const SegmentTiming& prev = timings_[size_t(t.segment) - 2];  // the window's last segment
    const long long pause = (long long)t.speechStart - (long long)prev.speechEnd;
    const long long span = (long long)t.end - (long long)winStart_;
    join = pause < (long long)kRevisePause && span <= (long long)kReviseWindow;
  }
  if (join) {
    // win_ already holds every sample up to t.end (step() keeps them before this).
    winSegments_.push_back(t.segment);
    queueWindow();
    return;
  }
  winOpen_ = true;
  win_.assign(segment_.begin(), segment_.end());  // the stream from t.end - t.samples to t.end
  winStart_ = t.end - t.samples;
  winSegments_.assign(1, t.segment);
  winContext_ = openContext_;
  winMax_ = std::max(winMax_, win_.size());
  if (reviseSingle_ && decoded) queueWindow();
}

void LiveTranscriber::queueWindow() {
  ReviseJob job;
  job.segments = winSegments_;
  job.audio = win_;  // a copy: the window may grow while the worker decodes this one
  job.context = winContext_;
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lock(mu_);
    job.window = int(log_.size());
    Revision r;
    r.window = job.window;
    r.segments = job.segments;
    r.samples = job.audio.size();
    r.queuedCall = call_;
    r.queued = now;
    log_.push_back(std::move(r));
    queue_.push_back(std::move(job));
    stats_.queued++;
    stats_.queueMax = std::max(stats_.queueMax, queue_.size() + (inFlight_ ? 1 : 0));
  }
  wake_.notify_one();
}

std::string LiveTranscriber::reviseDecode(const ReviseJob& job) const {
  CtcOutput r = model_.run(job.audio.data(), job.audio.size());
  if (r.frames == 0) return {};
  std::vector<std::string> words;
  for (auto& w : util::split(decoder_.decode(r, reviseBeam_, hotwords_, job.context), ' '))
    if (!w.empty()) words.push_back(std::move(w));
  if (rescorer_) words = rescorer_->rescore(r, std::move(words));
  // The words written before the window, as the live path had them when its first
  // segment opened (letter names after a numbering word said before a pause).
  return decoder_.display(words, job.context, false);
}

void LiveTranscriber::reviseLoop() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    workerRunning_ = true;
  }
  idle_.notify_all();
  while (true) {
    ReviseJob job;
    {
      std::unique_lock<std::mutex> lock(mu_);
      wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (stopping_) break;
      job = std::move(queue_.front());
      queue_.pop_front();
      inFlight_ = true;
    }
    std::string text, error;
    bool ok = false;
    const auto t0 = std::chrono::steady_clock::now();
#ifdef OTZARIA_VOICE_TEST_BUILD
    // Test builds only: a slow machine, for the tests of the wait at the end.
    if (const auto delay = platform::env("OTZARIA_VOICE_TEST_REVISE_DELAY_MS"); !delay.empty())
      std::this_thread::sleep_for(std::chrono::milliseconds(atoi(delay.c_str())));
#endif
    try {
      text = reviseDecode(job);
      ok = true;
    } catch (const std::exception& ex) {
      error = ex.what();
    } catch (...) {
      error = "unknown exception";
    }
    const auto t1 = std::chrono::steady_clock::now();
    {
      std::lock_guard<std::mutex> lock(mu_);
      inFlight_ = false;
      Revision& r = log_[size_t(job.window)];
      r.started = t0;
      r.ended = t1;
      r.decodeNs = int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
      stats_.decodeMaxNs = std::max(stats_.decodeMaxNs, r.decodeNs);
      r.text = text;
      r.error = error;
      if (!ok) {
        stats_.failed++;
      } else if (stopping_) {
        r.dropped = true;
        stats_.dropped++;
      } else {
        r.decoded = true;
        // The segments' last text as the client joins it (non-empty ones, by spaces).
        std::string last;
        for (int s : job.segments) {
          const auto it = lastText_.find(s);
          if (it != lastText_.end() && !it->second.empty()) last += (last.empty() ? "" : " ") + it->second;
        }
        if (text != last) {
          r.sent = true;
          // The emptied segments first and the text last, so that a client that
          // joins the segments never shows the window's text twice.
          const int count = int(job.segments.size());
          for (size_t i = 1; i < job.segments.size(); i++) {
            const int s = job.segments[i];
            lastText_[s].clear();
            ready_.push_back({job.window, LiveUpdate{s, std::string(), true, true, false, 0}});
          }
          const int first = job.segments.front();
          lastText_[first] = text;
          ready_.push_back({job.window, LiveUpdate{first, text, true, true, true, count}});
        }
      }
    }
    idle_.notify_all();
  }
  idle_.notify_all();
}

std::vector<LiveUpdate> LiveTranscriber::drainRevisions() {
  std::vector<LiveUpdate> out;
  if (!revise_) return out;
  std::unique_lock<std::mutex> lock(mu_);
  idle_.wait(lock, [this] { return stopping_ || (queue_.empty() && !inFlight_); });
  take(out, -1);
  return out;
}

std::vector<LiveUpdate> LiveTranscriber::drainRevisionsFor(std::chrono::milliseconds wait, bool& idle) {
  std::vector<LiveUpdate> out;
  idle = true;
  if (!revise_) return out;
  std::unique_lock<std::mutex> lock(mu_);
  idle_.wait_for(lock, wait, [this] {
    return stopping_ || !ready_.empty() || (queue_.empty() && !inFlight_);
  });
  take(out, -1);
  idle = stopping_ || (queue_.empty() && !inFlight_);
  return out;
}

void LiveTranscriber::stopWorker() {
  const auto t0 = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lock(mu_);
    stopInfo_.decoding = inFlight_;
    stopInfo_.queue = queue_.size() + (inFlight_ ? 1 : 0);
    stopping_ = true;
    // Thrown away: the windows still waiting, and finished ones no call returned.
    for (const auto& job : queue_) log_[size_t(job.window)].dropped = true;
    stats_.dropped += queue_.size();
    for (const auto& [window, u] : ready_)
      if (u.revisedLast) {
        log_[size_t(window)].dropped = true;
        stats_.dropped++;
      }
    queue_.clear();
    ready_.clear();
  }
  wake_.notify_all();
  if (worker_.joinable()) worker_.join();
  stopInfo_.joinNs = int64_t(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
  stopInfo_.joined = !worker_.joinable();
}

void LiveTranscriber::stopRevising() {
  if (closed_) return;
  closed_ = true;
  if (revise_) stopWorker();
  else stopInfo_.joined = true;  // no worker to join
}

std::vector<LiveUpdate> LiveTranscriber::stop() {
  call_ = calls_++;
  stopRevising();
  std::vector<LiveUpdate> out;
  if (inSpeech_) {
    timings_.back().closedBy = "stop";
    endSegment(out);
  }
  return out;
}

void LiveTranscriber::cancel() {
  call_ = calls_++;
  stopRevising();
}

}  // namespace voice
