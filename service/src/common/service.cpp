// Otzaria voice service: local Hebrew speech recognition for Otzaria plugins.
//
// Listens on http://127.0.0.1:47811 only, and answers only requests whose Host
// names this computer (hostAllowed). GET /.well-known/otzaria-service tells the
// plugin store the installed version. A plugin starts dictation with
// POST /dictate (network.fetchStream) and receives newline-delimited JSON while
// the user speaks; POST /stop ends it after the last sentence is recognized.
// POST /speak reads text aloud into an MP3 with the system voice (speech.h);
// POST /speak-live reads it to the speakers in a light voice (live.h).
// Idle, the service holds no model and trims its memory; the model is loaded on
// the first dictation and released after a few idle minutes.
#define _CRT_SECURE_NO_WARNINGS
#include "service.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>  // --eval only: GetProcessMemoryInfo
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <thread>

#include "handoff.h"
#include "json.h"
#include "light.h"
#include "live.h"
#include "nakdan.h"
#include "narrator.h"
#include "pack.h"
#include "speech.h"
#include "talmud_phrases.h"
#include "util.h"
#include "voicemodel.h"

namespace service {

const char* kVersion = "2.5.9";
const char* kServiceId = "com.yaakovisrael.voice-search";

namespace {

// A loaded engine holds some 350 MB, which the rest of the computer needs back
// soon after the user stops dictating. The price is a reload of 1-4 s (model
// graph, 98 MB language model, phrase tables) at the next dictation; the
// microphone is already open meanwhile, so only the first text comes later.
constexpr auto kUnloadAfter = std::chrono::minutes(5);
constexpr auto kMaxSession = std::chrono::seconds(100);  // fetchStream caps a request at 120s
// After a dictation with revise ends, the longest wait for the revisions on their
// way (a decode already running then is still waited for, its result thrown away).
// In EXP-2026-029 the longest such wait was 2.96 s.
constexpr auto kReviseDrain = std::chrono::seconds(5);

#if defined(_WIN32)
const char* kPlatform = "windows";
#elif defined(__ANDROID__)
const char* kPlatform = "android";
#elif defined(__APPLE__)
const char* kPlatform = "macos";
#else
const char* kPlatform = "linux";
#endif

// ---------------------------------------------------------------- sockets

#ifdef _WIN32
using Socket = SOCKET;
const Socket kNoSocket = INVALID_SOCKET;
void closeSocket(Socket s) { closesocket(s); }
#else
using Socket = int;
const Socket kNoSocket = -1;
void closeSocket(Socket s) { ::close(s); }
#endif

bool sendAll(Socket s, const std::string& data) {
  size_t sent = 0;
#if defined(MSG_NOSIGNAL)
  const int flags = MSG_NOSIGNAL;
#else
  const int flags = 0;
#endif
  while (sent < data.size()) {
    const auto n = send(s, data.data() + sent, int(data.size() - sent), flags);
    if (n <= 0) return false;
    sent += size_t(n);
  }
  return true;
}

void setReceiveTimeout(Socket s, int ms) {
#ifdef _WIN32
  DWORD timeout = DWORD(ms);
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof timeout);
#else
  timeval tv{ms / 1000, (ms % 1000) * 1000};
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#endif
}

void setNoDelay(Socket s) {
  int on = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof on);
#ifdef SO_NOSIGPIPE
  setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
}

bool clientGone(Socket s) {
  fd_set set;
  FD_ZERO(&set);
  FD_SET(s, &set);
  timeval tv{0, 0};
  if (select(int(s) + 1, &set, nullptr, nullptr, &tv) <= 0) return false;
  char c;
  return recv(s, &c, 1, MSG_PEEK) <= 0;
}

void netStartup() {
#ifdef _WIN32
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
#else
  signal(SIGPIPE, SIG_IGN);
#endif
}

sockaddr_in loopback(int port) {
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<unsigned short>(port));
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return addr;
}

// ---------------------------------------------------------------- HTTP

struct Request {
  std::string method, path, body;
  std::map<std::string, std::string> headers;  // lower-case names
};

bool readRequest(Socket s, Request& req) {
  std::string buf;
  char tmp[4096];
  size_t end;
  while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
    if (buf.size() > 16384) return false;
    const auto n = recv(s, tmp, sizeof tmp, 0);
    if (n <= 0) return false;
    buf.append(tmp, size_t(n));
  }
  auto lines = util::split(buf.substr(0, end), '\n');
  auto first = util::split(util::trim(lines[0].substr(0, lines[0].find('\r'))), ' ');
  if (first.size() < 2) return false;
  req.method = first[0];
  req.path = first[1];
  for (size_t i = 1; i < lines.size(); i++) {
    std::string l = lines[i];
    if (!l.empty() && l.back() == '\r') l.pop_back();
    auto c = l.find(':');
    if (c == std::string::npos) continue;
    std::string name = l.substr(0, c);
    for (auto& ch : name) ch = char(tolower(static_cast<unsigned char>(ch)));
    req.headers[name] = util::trim(l.substr(c + 1));
  }
  size_t length = 0;
  if (req.headers.count("content-length")) {
    try {
      length = std::stoul(req.headers["content-length"]);
    } catch (...) {
      return false;
    }
  }
  // Text to read aloud may be a whole chapter; everything else is small.
  if (length > (req.path == "/speak" ? (4u << 20) : 65536u)) return false;
  req.body = buf.substr(end + 4);
  while (req.body.size() < length) {
    const auto n = recv(s, tmp, sizeof tmp, 0);
    if (n <= 0) return false;
    req.body.append(tmp, size_t(n));
  }
  req.body.resize(length);
  return true;
}

// [headers]: extra header lines, each ending in "\r\n".
void respond(Socket s, int status, const std::string& body, const std::string& headers,
             const char* contentType) {
  const char* reason = status == 200   ? "OK"
                       : status == 204 ? "No Content"
                       : status == 403 ? "Forbidden"
                       : status == 404 ? "Not Found"
                       : status == 409 ? "Conflict"
                       : status == 501 ? "Not Implemented"
                       : status == 503 ? "Service Unavailable"
                                       : "Error";
  sendAll(s, "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\nContent-Type: " +
                 contentType + "\r\nContent-Length: " + std::to_string(body.size()) +
                 "\r\nCache-Control: no-store\r\nConnection: close\r\n" + headers + "\r\n" + body);
}

void respond(Socket s, int status, const std::string& body) {
  respond(s, status, body, "", "application/json; charset=utf-8");
}

std::string errorBody(const std::string& code, const std::string& message) {
  return "{\"error\":" + json::quote(code) + ",\"message\":" + json::quote(message) + "}";
}

// ---------------------------------------------------------------- engine

struct Engine {
  std::unique_ptr<voice::CtcModel> model;
  std::unique_ptr<voice::NgramLm> lm;
  std::unique_ptr<voice::PhraseSet> phrases;
  std::unique_ptr<voice::CtcDecoder> decoder;
  std::unique_ptr<voice::PhraseRescorer> rescorer;  // null = second pass off
};

std::mutex engineMu;
std::unique_ptr<Engine> engine;
// Set by a /dictate that cancels the dictation in progress, which may belong to
// the other plugin (the search fields and the Word editor share the service).
// Only the log tells it apart: the old stream still ends as "cancelled", which
// every published plugin already handles.
std::atomic<bool> replacing{false};
std::chrono::steady_clock::time_point lastUse = std::chrono::steady_clock::now();

Engine& loadEngine() {
  std::lock_guard<std::mutex> lock(engineMu);
  lastUse = std::chrono::steady_clock::now();
  if (engine) return *engine;
  const auto ort = platform::findOnnxRuntime();
  if (ort.empty()) throw std::runtime_error("ONNX Runtime not found (is Otzaria installed?)");
  const auto t0 = std::chrono::steady_clock::now();
  auto e = std::make_unique<Engine>();
  const int threads = std::max(2, std::min(6, int(std::thread::hardware_concurrency() / 2)));
  const auto packDir = pack::dir();
  e->model = std::make_unique<voice::CtcModel>(ort, packDir / "ctc", threads);
  e->lm = std::make_unique<voice::NgramLm>(packDir / "lm" / "library.otzlm");
  e->phrases = std::make_unique<voice::PhraseSet>(packDir / "lm" / "phrases.txt", *e->lm);
  voice::LmWeights weights;
  weights.phrasePair = 2.0;
  weights.phraseTriple = 1.0;
  // Evaluation only: try other weights without rebuilding.
  if (auto v = platform::env("OTZARIA_VOICE_PHRASE_PAIR"); !v.empty()) weights.phrasePair = atof(v.c_str());
  if (auto v = platform::env("OTZARIA_VOICE_PHRASE_TRIPLE"); !v.empty()) weights.phraseTriple = atof(v.c_str());
  e->decoder = std::make_unique<voice::CtcDecoder>(e->model->vocab(), e->model->blank(), *e->lm,
                                                   e->phrases.get(), weights);
  // Evaluation only: OTZARIA_VOICE_NO_RESCORE=1 turns the second pass off.
  if (platform::env("OTZARIA_VOICE_NO_RESCORE").empty())
    e->rescorer = std::make_unique<voice::PhraseRescorer>(
        e->model->vocab(), e->model->blank(), *e->lm, voice::talmudPhrases(),
        // The pack's files, then the speaker's own list next to the pack
        // (learn_personal_sounds.py in Otzaria; never in the pack).
        voice::PhraseRescorer::loadSounds({packDir / "phrases" / "talmud_sounds.tsv",
                                           packDir.parent_path() / "personal_sounds.tsv"}),
        voice::PhraseRescorer::loadWordSounds({packDir / "phrases" / "word_sounds.tsv",
                                               packDir.parent_path() / "personal_words.tsv"}));
  engine = std::move(e);
  // The settings as JSON at the end of the line, so that a measurement can
  // prove which ones a run had (otzaria-stt quickwins/recheck_meta.py).
  char vadMin[32];
  snprintf(vadMin, sizeof vadMin, "%g", voice::vadMin());
  const std::string settings = "{\"packDir\":" + json::quote(platform::toUtf8(packDir)) +
                               ",\"vadMin\":" + vadMin +
                               ",\"keepShown\":" + (voice::keepShownWords() ? "1" : "0") +
                               ",\"level\":" + std::to_string(voice::levelRule()) + "}";
  platform::log("engine loaded in " +
                std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count()) +
                " ms, ort " + platform::toUtf8(ort) + ", phrases " +
                std::to_string(engine->phrases->size()) + ", sounded phrases " +
                std::to_string(engine->rescorer ? engine->rescorer->sounded() : 0) +
                ", word sounds " +
                std::to_string(engine->rescorer ? engine->rescorer->wordSounds() : 0) +
                ", settings " + settings);
  return *engine;
}

// ---------------------------------------------------------------- dictation

void dictate(Socket s, const Request& req) {
  if (active) {
    // A new dictation replaces a stale one. When the client already cancelled
    // its own (the search plugin does, before a dictation in another field),
    // that is a cancel, not a takeover: no plugin cancels the other one's.
    if (!cancelRequested) replacing = true;
    cancelRequested = true;
  }
  std::lock_guard<std::mutex> session(sessionMu);
  active = true;
  stopRequested = false;
  cancelRequested = false;
  replacing = false;
  struct Done {
    ~Done() {
      active = false;
      touchEngine();
    }
  } done;

  if (!pack::ready()) {
    respond(s, 503, errorBody("pack_missing", "Hebrew voice pack is not installed"));
    return;
  }
  if (!microphoneAllowed) {
    respond(s, 503, errorBody("microphone_background",
                              "open the Otzaria voice app once so it may use the microphone"));
    return;
  }
  std::set<std::string> hotwords;
  std::vector<std::string> context;
  AutoEnd autoEnd;
  // "revise": true asks for revised updates of closed segments (engine.h,
  // kReviseBeam). Only a client that asks gets them: one that writes each segment
  // once and never returns to it would lose words when a revision moves a window's
  // text to its first segment.
  bool revise = false;
  if (!req.body.empty()) {
    try {
      auto b = json::parse(req.body);
      auto millis = [&](const char* key) {
        if (!b.has(key) || b[key].kind != json::Value::Number) return std::chrono::milliseconds(0);
        return std::chrono::milliseconds(long(std::clamp(b[key].num(), 0.0, 60000.0)));
      };
      autoEnd.afterSilence = millis("endAfterSilenceMs");
      autoEnd.noSpeech = millis("noSpeechMs");
      if (b["hotwords"].kind == json::Value::Array)
        for (auto& w : b["hotwords"].arr())
          if (w.kind == json::Value::String && hotwords.size() < 2000)
            hotwords.insert(voice::normalizeLmWord(w.str()));
      if (b["context"].kind == json::Value::Array)
        for (auto& w : b["context"].arr())
          if (w.kind == json::Value::String) context.push_back(voice::normalizeLmWord(w.str()));
      if (context.size() > 2) context.erase(context.begin(), context.end() - 2);
      revise = b["revise"].kind == json::Value::Bool && b["revise"].b;
    } catch (...) {
      respond(s, 400, errorBody("bad_request", "body must be JSON"));
      return;
    }
  }
#ifdef __ANDROID__
  revise = false;  // not measured on a phone: a second decode beside the live one
#endif
  // The two plugins ask for different automatic ends (search: 1500 / 8000;
  // the Word editor: 0 / 30000), so this line tells their dictations apart.
  platform::log("dictation request: end after silence " + std::to_string(autoEnd.afterSilence.count()) +
                " ms, no speech " + std::to_string(autoEnd.noSpeech.count()) + " ms, hotwords " +
                std::to_string(hotwords.size()) + ", context words " + std::to_string(context.size()) +
                ", revise " + (revise ? "1" : "0"));
  // The microphone opens first, so nothing said while the model loads is lost.
  Microphone mic;
  std::string micError;
  if (!mic.open(micError)) {
    platform::log("dictation: the microphone did not open: " + micError);
    respond(s, 503, errorBody("microphone", micError));
    return;
  }
  if (!sendAll(s,
               "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson; charset=utf-8\r\n"
               "Transfer-Encoding: chunked\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"))
    return;
  bool alive = true;
  auto line = [&](const std::string& l) {
    if (!alive) return;
    const std::string data = l + "\n";
    char size[16];
    snprintf(size, sizeof size, "%zx\r\n", data.size());
    alive = sendAll(s, std::string(size) + data + "\r\n");
  };
  auto sendUpdates = [&](const std::vector<voice::LiveUpdate>& ups) {
    for (auto& u : ups) {
      // A revision: "revised" on each of its updates; its last one (the window's
      // first segment, with the whole text) also says how many they were.
      std::string more;
      if (u.revised) more = ",\"revised\":true";
      if (u.revised && u.revisedLast)
        more += ",\"revisedLast\":true,\"revisedCount\":" + std::to_string(u.revisedCount);
      line("{\"type\":\"update\",\"segment\":" + std::to_string(u.segment) +
           ",\"text\":" + json::quote(u.text) + ",\"final\":" + (u.isFinal ? "true" : "false") +
           more + "}");
    }
  };
  line("{\"type\":\"listening\"}");

  std::string reason;
  try {
    reason = recognizeLive(
        mic, hotwords, context, sendUpdates, [&] { return alive && !clientGone(s); },
        [&] { line("{\"type\":\"ready\"}"); }, kMaxSession, autoEnd, revise);
    if (reason == "gone") alive = false;
  } catch (const std::exception& ex) {
    platform::log(std::string("dictation error: ") + ex.what());
    line("{\"type\":\"error\",\"message\":" + json::quote(ex.what()) + "}");
    reason = "error";
  }
  mic.close();
  line("{\"type\":\"end\",\"reason\":" + json::quote(reason) + "}");
  if (alive) sendAll(s, "0\r\n\r\n");
}

// ---------------------------------------------------------------- reading aloud

std::string base64(const char* data, size_t n) {
  static const char* abc = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((n + 2) / 3 * 4);
  for (size_t i = 0; i < n; i += 3) {
    const unsigned b0 = static_cast<unsigned char>(data[i]);
    const unsigned b1 = i + 1 < n ? static_cast<unsigned char>(data[i + 1]) : 0;
    const unsigned b2 = i + 2 < n ? static_cast<unsigned char>(data[i + 2]) : 0;
    out += abc[b0 >> 2];
    out += abc[((b0 & 3) << 4) | (b1 >> 4)];
    out += i + 1 < n ? abc[((b1 & 15) << 2) | (b2 >> 6)] : '=';
    out += i + 2 < n ? abc[b2 & 63] : '=';
  }
  return out;
}

std::string voiceModelJob() {
  const auto p = voicemodel::progress();
  return "{\"state\":" + json::quote(p.state) + ",\"received\":" + std::to_string(p.received) +
         ",\"total\":" + std::to_string(p.total) + ",\"error\":" + json::quote(p.error) + "}";
}

bool voiceModelBusy() {
  const auto st = voicemodel::progress().state;
  return st == "downloading" || st == "verifying" || st == "extracting";
}

std::string voicesJson() {
  std::string out = "[";
  for (const auto& v : narrator::installedVoices()) out += (out.size() > 1 ? "," : "") + json::quote(v);
  return out + "]";
}

std::string lightVoicesJson() {
  std::string out = "[";
  for (const auto& v : light::installedVoices()) out += (out.size() > 1 ? "," : "") + json::quote(v);
  return out + "]";
}

std::string lightModelJob() {
  const auto p = voicemodel::lightProgress();
  return "{\"state\":" + json::quote(p.state) + ",\"received\":" + std::to_string(p.received) +
         ",\"total\":" + std::to_string(p.total) + ",\"error\":" + json::quote(p.error) + "}";
}

bool lightModelBusy() {
  const auto st = voicemodel::lightProgress().state;
  return st == "downloading" || st == "verifying" || st == "extracting";
}

std::string speakStatus() {
  const auto st = speech::status();
  char seconds[32];
  snprintf(seconds, sizeof seconds, "%.1f", st.seconds);
  return "{\"state\":" + json::quote(st.state) + ",\"error\":" + json::quote(st.error) +
         ",\"voice\":" + json::quote(st.voice) + ",\"done\":" + std::to_string(st.doneChars) +
         ",\"total\":" + std::to_string(st.totalChars) + ",\"seconds\":" + seconds +
         ",\"bytes\":" + std::to_string(st.bytes) + ",\"savedPath\":" + json::quote(st.savedPath) + "}";
}

/**
 * POST /speak {"text", "rate", "voice", "saveDir", "saveName"}: starts reading
 * into an MP3 in the background; with saveDir the service writes the file
 * there itself (a folder the user picked in the plugin).
 */
void speak(Socket s, const Request& req) {
  if (!speech::supported()) {
    respond(s, 501, errorBody("unsupported", "reading aloud to a file needs Windows"));
    return;
  }
  std::string text, voice, saveDir, saveName;
  double rate = 1.0;
  try {
    auto b = json::parse(req.body);
    text = b["text"].str();
    if (b["rate"].kind == json::Value::Number) rate = b["rate"].num();
    if (b["voice"].kind == json::Value::String) voice = b["voice"].str();
    if (b["saveDir"].kind == json::Value::String) saveDir = b["saveDir"].str();
    if (b["saveName"].kind == json::Value::String) saveName = b["saveName"].str();
  } catch (...) {
    respond(s, 400, errorBody("bad_request", "body must be JSON with a text"));
    return;
  }
  std::string error;
  if (!speech::start(text, rate, voice, saveDir, saveName, error)) {
    respond(s, 400, errorBody(error, "cannot start reading"));
    return;
  }
  respond(s, 200, speakStatus());
}

/**
 * POST /speak-wait: the job's status once a second until it ends, or for at
 * most 100 seconds (fetchStream's limit is 120). A plugin waiting this way
 * holds a request open the whole time, so Otzaria counts it as busy and does
 * not shut its background engine down; polling left gaps where it did.
 */
void streamWhile(Socket s, const std::function<std::string()>& status, const std::function<bool()>& busy) {
  if (!sendAll(s,
               "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson; charset=utf-8\r\n"
               "Transfer-Encoding: chunked\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"))
    return;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(100);
  while (true) {
    const std::string data = status() + "\n";
    char size[16];
    snprintf(size, sizeof size, "%zx\r\n", data.size());
    if (!sendAll(s, std::string(size) + data + "\r\n")) return;
    if (!busy() || std::chrono::steady_clock::now() >= until) break;
    for (int i = 0; i < 10 && busy(); i++) platform::sleepMs(100);
  }
  sendAll(s, "0\r\n\r\n");
}

void speakWait(Socket s) {
  streamWhile(s, speakStatus, [] { return speech::status().state == "working"; });
}

/** POST /speak-result: the finished MP3 as base64 lines, then {"type":"end"}. */
void speakResult(Socket s) {
  const std::string mp3 = speech::takeResult();
  if (mp3.empty()) {
    respond(s, 409, errorBody("not_ready", "no finished reading to take"));
    return;
  }
  if (!sendAll(s,
               "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson; charset=utf-8\r\n"
               "Transfer-Encoding: chunked\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"))
    return;
  auto line = [&](const std::string& l) {
    const std::string data = l + "\n";
    char size[16];
    snprintf(size, sizeof size, "%zx\r\n", data.size());
    return sendAll(s, std::string(size) + data + "\r\n");
  };
  constexpr size_t kPart = 48 * 1024;  // 64KB of base64 per line
  for (size_t at = 0; at < mp3.size(); at += kPart)
    if (!line("{\"type\":\"data\",\"b64\":\"" +
              base64(mp3.data() + at, std::min(kPart, mp3.size() - at)) + "\"}"))
      return;
  if (line("{\"type\":\"end\",\"bytes\":" + std::to_string(mp3.size()) + "}"))
    sendAll(s, "0\r\n\r\n");
}

std::string liveStatus(const live::Status& st = live::status()) {
  return "{\"state\":" + json::quote(st.state) + ",\"error\":" + json::quote(st.error) +
         ",\"voice\":" + json::quote(st.voice) + ",\"segment\":" + std::to_string(st.segment) +
         ",\"piece\":" + std::to_string(st.piece) + ",\"pieces\":" + std::to_string(st.pieces) +
         ",\"from\":" + std::to_string(st.from) + ",\"to\":" + std::to_string(st.to) +
         ",\"lastSegment\":" + std::to_string(st.lastSegment) + ",\"queued\":" + std::to_string(st.queued) + "}";
}

/**
 * POST /speak-live {"text", "voice", "rate", "id"}: starts reading [text] to
 * the speakers in a light voice, as segment [id] (a number the plugin
 * chooses, 0 when absent). POST /speak-live-append {"text", "id"} adds the
 * next segment to the reading.
 */
void speakLive(Socket s, const Request& req, bool append) {
  if (!live::supported()) {
    respond(s, 501, errorBody("unsupported", "live reading needs Windows"));
    return;
  }
  std::string text, voice;
  double rate = 1.0;
  int64_t id = 0;
  try {
    auto b = json::parse(req.body);
    text = b["text"].str();
    if (b["rate"].kind == json::Value::Number) rate = b["rate"].num();
    if (b["voice"].kind == json::Value::String) voice = b["voice"].str();
    if (b["id"].kind == json::Value::Number) id = int64_t(b["id"].num());
  } catch (...) {
    respond(s, 400, errorBody("bad_request", "body must be JSON with a text"));
    return;
  }
  std::string error;
  if (!(append ? live::append(text, id, error) : live::start(text, voice, rate, id, error))) {
    respond(s, error == "not_reading" ? 409 : 400, errorBody(error, "cannot read aloud live"));
    return;
  }
  respond(s, 200, liveStatus());
}

/**
 * POST /speak-live-wait: the live reading's status whenever the sentence
 * heard (or the state) changes, and at least once a second, while it is
 * loading or playing, for at most 100 seconds. As with /speak-wait, the open
 * request keeps Otzaria from shutting the plugin's engine down meanwhile.
 */
void liveWait(Socket s) {
  if (!sendAll(s,
               "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson; charset=utf-8\r\n"
               "Transfer-Encoding: chunked\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"))
    return;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(100);
  std::string last;
  auto lastSent = std::chrono::steady_clock::now();
  bool first = true;
  while (true) {
    const auto st = live::status();
    const std::string status = liveStatus(st);
    const auto now = std::chrono::steady_clock::now();
    if (first || status != last || now - lastSent >= std::chrono::seconds(1)) {
      const std::string data = status + "\n";
      char size[16];
      snprintf(size, sizeof size, "%zx\r\n", data.size());
      if (!sendAll(s, std::string(size) + data + "\r\n")) return;
      last = status;
      lastSent = now;
      first = false;
    }
    if ((st.state != "loading" && st.state != "playing") || now >= until) break;
    platform::sleepMs(50);
  }
  sendAll(s, "0\r\n\r\n");
}

// ---------------------------------------------------------------- server

std::atomic<bool> quitting{false};
Socket listener = kNoSocket;

std::string packJob() {
  const auto p = pack::progress();
  return "{\"state\":" + json::quote(p.state) + ",\"received\":" + std::to_string(p.received) +
         ",\"total\":" + std::to_string(p.total) + ",\"error\":" + json::quote(p.error) + "}";
}

bool packBusy() {
  const auto st = pack::progress().state;
  return st == "downloading" || st == "verifying" || st == "extracting";
}

bool runtimeFound() {
#ifdef _WIN32
  return !platform::findOnnxRuntime().empty();
#else
  // Looking it up may load the library to test it: once is enough.
  static std::atomic<int> cached{-1};
  if (cached < 0) cached = platform::findOnnxRuntime().empty() ? 0 : 1;
  return cached == 1;
#endif
}

// A web page whose name is made to resolve to 127.0.0.1 (DNS rebinding) reaches
// this port as if it were the page's own server, but its requests still carry
// the page's name in Host. Only the loopback names with this port pass, as the
// Otzaria plugin store requires of every path. (Services before 2.5.5 sent a
// bare "127.0.0.1" in POST /quit: an older installer cannot stop this service,
// and says so; quitting it first, or uninstalling, lets it through.)
bool hostAllowed(const Request& req) {
  const auto it = req.headers.find("host");
  if (it == req.headers.end()) return false;
  std::string host = it->second;
  for (auto& ch : host) ch = char(tolower(static_cast<unsigned char>(ch)));
  const std::string p = ":" + std::to_string(port());
  return host == "127.0.0.1" + p || host == "localhost" + p || host == "[::1]" + p;
}

// The Otzaria plugin store (otzaria.org) asks this path, from the browser,
// whether the service is installed and which version. It reveals nothing else,
// changes nothing, and is the only path a web page may read.
const char* kDetectionPath = "/.well-known/otzaria-service";
const char* kStoreOrigin = "https://otzaria.org";

void detection(Socket s, const Request& req) {
  const auto origin = req.headers.find("origin");
  std::string headers = "Vary: Origin\r\n";
  if (origin != req.headers.end() && origin->second == kStoreOrigin)
    headers += std::string("Access-Control-Allow-Origin: ") + kStoreOrigin + "\r\n";
  if (req.method == "OPTIONS") {
    // A browser may ask first whether a public page may reach a local address.
    respond(s, 204, "",
            headers + "Access-Control-Allow-Methods: GET\r\nAccess-Control-Allow-Private-Network: true\r\n",
            "text/plain");
    return;
  }
  respond(s, 200,
          std::string("{\"protocolVersion\":1,\"serviceId\":\"") + kServiceId +
              "\",\"serviceVersion\":\"" + kVersion + "\"}",
          headers, "application/json");
}

void handle(Socket s) {
  setReceiveTimeout(s, 10000);
  setNoDelay(s);
  Request req;
  if (readRequest(s, req)) {
    if (!hostAllowed(req)) {
      respond(s, 403, errorBody("forbidden", "the Host header must name this computer"));
    } else if ((req.method == "GET" || req.method == "OPTIONS") && req.path == kDetectionPath) {
      detection(s, req);
    } else if (req.headers.count("origin") || !req.headers.count("x-otzaria-voice")) {
      // Web pages always send Origin and cannot add custom headers without a
      // preflight, which is never answered: only local programs get through.
      respond(s, 403, errorBody("forbidden", "requests must come from an Otzaria plugin"));
    } else if (req.method == "GET" && req.path == "/status") {
      // engineMu is held for the whole of a load (1-4 s): do not wait for it,
      // a status that blocks that long delays the start of every dictation.
      bool loaded = false;
      if (std::unique_lock<std::mutex> lock(engineMu, std::try_to_lock); lock.owns_lock())
        loaded = engine != nullptr;
      respond(s, 200,
              std::string("{\"service\":\"otzaria-voice\",\"version\":\"") + kVersion +
                  "\",\"platform\":\"" + kPlatform + "\",\"arch\":\"" + handoff::name(handoff::self()) +
                  "\",\"pack\":" +
                  (pack::ready() ? "true" : "false") +
                  ",\"packVersion\":" + std::to_string(pack::installedVersion()) +
                  ",\"packSize\":" + std::to_string(pack::kRelease.size) +
                  ",\"packLatest\":" + std::to_string(pack::kRelease.version) +
                  ",\"packOutdated\":" + (pack::outdated() ? "true" : "false") +
                  ",\"packJob\":" + packJob() +
                  ",\"runtime\":" + (runtimeFound() ? "true" : "false") +
                  ",\"microphone\":" + (microphoneAllowed ? "true" : "false") +
                  ",\"loaded\":" + (loaded ? "true" : "false") +
                  ",\"busy\":" + (active ? "true" : "false") +
                  ",\"speak\":" + (speech::supported() ? "true" : "false") +
                  ",\"speakLive\":" + (live::supported() ? "true" : "false") + ",\"voiceModel\":" +
                  (narrator::modelReady() ? "true" : "false") + ",\"voiceModelSize\":" +
                  std::to_string(voicemodel::kRelease.size) + ",\"voiceModelJob\":" + voiceModelJob() +
                  ",\"lexicon\":" + (narrator::lexiconReady() ? "true" : "false") +
                  ",\"voices\":" + voicesJson() + ",\"lightVoices\":" + lightVoicesJson() +
                  ",\"lightModel\":" + (voicemodel::lightReady() ? "true" : "false") +
                  ",\"lightModelSize\":" + std::to_string(voicemodel::lightDownloadSize()) +
                  ",\"lightModelJob\":" + lightModelJob() +
                  ",\"lightPublished\":" + (voicemodel::lightPublished() ? "true" : "false") +
                  ",\"nakdan\":" + (voicemodel::nakdanReady() ? "true" : "false") + "}");
    } else if (req.method == "POST" && req.path == "/warm") {
      // The plugin asks as soon as it wakes, so that the model loads while the
      // user is still reaching for the microphone. Answers at once.
      std::thread([] {
        try {
          if (pack::ready() && !packBusy()) loadEngine();
        } catch (const std::exception& ex) {
          platform::log(std::string("warm-up failed: ") + ex.what());
        }
      }).detach();
      respond(s, 200, "{\"warming\":true}");
    } else if (req.method == "POST" && req.path == "/dictate") {
      if (packBusy())
        respond(s, 503, errorBody("pack_installing", "the voice pack is being installed"));
      else
        dictate(s, req);
    } else if (req.method == "POST" && req.path == "/install-pack") {
      if (active) {
        respond(s, 409, errorBody("busy", "stop dictation first"));
      } else {
        // The new pack replaces files the loaded engine has open.
        pack::startInstall([] {
          std::lock_guard<std::mutex> lock(engineMu);
          engine.reset();
        });
        respond(s, 200, "{\"started\":true,\"packJob\":" + packJob() + "}");
      }
    } else if (req.method == "POST" && req.path == "/stop") {
      const bool was = active;
      stopRequested = true;
      respond(s, 200, std::string("{\"stopped\":") + (was ? "true" : "false") + "}");
    } else if (req.method == "POST" && req.path == "/cancel") {
      const bool was = active;
      cancelRequested = true;
      respond(s, 200, std::string("{\"cancelled\":") + (was ? "true" : "false") + "}");
    } else if (req.method == "POST" && req.path == "/speak") {
      speak(s, req);
    } else if (req.method == "GET" && req.path == "/speak-status") {
      respond(s, 200, speakStatus());
    } else if (req.method == "POST" && req.path == "/speak-wait") {
      speakWait(s);
    } else if (req.method == "POST" && req.path == "/install-voice-model") {
      // Nothing holds the model's files open between jobs; a running job is
      // cancelled so that the swap finds them closed.
      voicemodel::startInstall([] {
        speech::cancel();
        live::release();
      });
      respond(s, 200, "{\"started\":true,\"voiceModelJob\":" + voiceModelJob() + "}");
    } else if (req.method == "POST" && req.path == "/remove-voice-model") {
      // Frees the model pack's space from inside Otzaria (the plugin's menu).
      if (voiceModelBusy() || speech::status().state == "working") {
        respond(s, 409, errorBody("busy", "wait for the download or the reading to end"));
      } else {
        speech::cancel();
        live::release();
        const uint64_t freed = voicemodel::removeInstalled();
        respond(s, 200, "{\"removed\":true,\"freedBytes\":" + std::to_string(freed) + "}");
      }
    } else if (req.method == "POST" && req.path == "/voice-model-wait") {
      // The download takes minutes; the plugin holds this open in 100-second
      // stretches (see speakWait) so that Otzaria keeps it alive meanwhile.
      streamWhile(s, voiceModelJob, voiceModelBusy);
    } else if (req.method == "POST" && req.path == "/install-light-model") {
      if (!voicemodel::lightPublished()) {
        respond(s, 409, errorBody("not_published", "the light voice is not published yet"));
      } else {
        voicemodel::startInstallLight([] {
          speech::cancel();
          live::release();
        });
        respond(s, 200, "{\"started\":true,\"lightModelJob\":" + lightModelJob() + "}");
      }
    } else if (req.method == "POST" && req.path == "/light-model-wait") {
      streamWhile(s, lightModelJob, lightModelBusy);
    } else if (req.method == "POST" && req.path == "/remove-light-model") {
      if (lightModelBusy() || speech::status().state == "working") {
        respond(s, 409, errorBody("busy", "wait for the download or the reading to end"));
      } else {
        speech::cancel();
        live::release();
        const uint64_t freed = voicemodel::removeLight();
        respond(s, 200, "{\"removed\":true,\"freedBytes\":" + std::to_string(freed) + "}");
      }
    } else if (req.method == "POST" && req.path == "/speak-result") {
      speakResult(s);
    } else if (req.method == "POST" && req.path == "/speak-cancel") {
      speech::cancel();
      respond(s, 200, speakStatus());
    } else if (req.method == "POST" && req.path == "/speak-live") {
      speakLive(s, req, false);
    } else if (req.method == "POST" && req.path == "/speak-live-append") {
      speakLive(s, req, true);
    } else if (req.method == "GET" && req.path == "/speak-live-status") {
      respond(s, 200, liveStatus());
    } else if (req.method == "POST" && req.path == "/speak-live-wait") {
      liveWait(s);
    } else if (req.method == "POST" && req.path == "/speak-live-pause") {
      live::pause();
      respond(s, 200, liveStatus());
    } else if (req.method == "POST" && req.path == "/speak-live-resume") {
      live::resume();
      respond(s, 200, liveStatus());
    } else if (req.method == "POST" && req.path == "/speak-live-stop") {
      live::stop();
      respond(s, 200, liveStatus());
    } else if (req.method == "POST" && req.path == "/quit") {
      respond(s, 200, "{\"quitting\":true}");
      requestQuit();
    } else {
      respond(s, 404, errorBody("not_found", "unknown endpoint"));
    }
  }
#ifdef _WIN32
  shutdown(s, SD_BOTH);
#else
  shutdown(s, SHUT_RDWR);
#endif
  closeSocket(s);
}

void idleLoop() {
  bool first = true;
  while (!quitting) {
    for (int i = 0; i < (first ? 20 : 150) && !quitting; i++) platform::sleepMs(100);
    first = false;
    bool unloaded = false, idleEmpty = false;
    {
      std::lock_guard<std::mutex> lock(engineMu);
      if (engine && !active && std::chrono::steady_clock::now() - lastUse > kUnloadAfter) {
        engine.reset();
        unloaded = true;
      }
      idleEmpty = !engine;
    }
    if (unloaded) platform::log("engine unloaded");
    // Trimming the working set also evicts the loaded model and the mapped
    // language model, which then page back in from disk on the next dictation.
    live::trim();
    if (!active && idleEmpty) platform::trimMemory();
  }
}

}  // namespace

std::mutex sessionMu;
std::atomic<bool> active{false};
std::atomic<bool> stopRequested{false};
std::atomic<bool> cancelRequested{false};
std::atomic<bool> microphoneAllowed{true};

void touchEngine() {
  std::lock_guard<std::mutex> lock(engineMu);
  lastUse = std::chrono::steady_clock::now();
}

std::string recognizeLive(Microphone& mic, const std::set<std::string>& hotwords,
                          const std::vector<std::string>& context,
                          const std::function<void(const std::vector<voice::LiveUpdate>&)>& sink,
                          const std::function<bool()>& alive, const std::function<void()>& onReady,
                          std::chrono::seconds maxDuration, AutoEnd autoEnd, bool revise) {
  using Clock = std::chrono::steady_clock;
  const auto ms = [](Clock::time_point a, Clock::time_point b) {
    return long(std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count());
  };
  const auto opened = Clock::now();
  Engine& e = loadEngine();
  const long loadMs = ms(opened, Clock::now());
  voice::LiveTranscriber live(*e.model, *e.decoder, hotwords, context, e.rescorer.get());
  if (revise) live.enableRevise();
  onReady();
  const auto started = Clock::now();
  DictationState state(started, maxDuration, autoEnd, voice::keepShownWords());
  // Timing of the live path, one summary line per dictation in service.log:
  // where a slow one lost its time (engine load, a long decode, a final pass).
  long firstTextMs = -1, decodeMax = 0, finalMax = 0;
  int slowDecodes = 0, finals = 0;
  auto timed = [&](auto&& decode) {
    const auto t = Clock::now();
    auto ups = decode();
    const long d = ms(t, Clock::now());
    decodeMax = std::max(decodeMax, d);
    if (d > 250) slowDecodes++;  // longer than the draft interval: the mic backs up
    // (A revision is never the first text: it follows its segments' finals.)
    if (firstTextMs < 0 && std::any_of(ups.begin(), ups.end(), [](const auto& u) { return !u.revised; }))
      firstTextMs = ms(started, Clock::now());
    // A turn may close a segment and then draft the next one. A revision is not
    // a sentence of its own.
    const auto f = std::count_if(ups.begin(), ups.end(),
                                 [](const auto& u) { return u.isFinal && !u.revised; });
    if (f) {
      finals += int(f);
      finalMax = std::max(finalMax, d);
    }
    return ups;
  };
  // Lag: each microphone chunk as the loop got it (samples so far, time), and
  // when each segment's text went out.
  std::vector<std::pair<size_t, Clock::time_point>> chunks;
  auto got = [&](const std::vector<float>& pcm) {
    chunks.emplace_back((chunks.empty() ? 0 : chunks.back().first) + pcm.size(), Clock::now());
  };
  int firstSegment = 0;
  Clock::time_point firstSent{}, stopSeen{};
  std::map<int, Clock::time_point> finalSent;
  auto send = [&](const std::vector<voice::LiveUpdate>& ups) {
    const auto now = Clock::now();
    for (const auto& u : ups) {
      if (!firstSegment && !u.text.empty() && !u.revised) {
        firstSegment = u.segment;
        firstSent = now;
      }
      if (u.isFinal && !u.revised) finalSent[u.segment] = now;
    }
    sink(ups);
  };
  // Revise: the wait for revisions after the end (-1: there was none) and how
  // it ended.
  long drainMs = -1;
  std::string drainEnd;
  auto summary = [&](const std::string& why) {
    // Stream positions as times. The microphone hands over audio when a chunk
    // fills; the earliest any chunk reached the loop, against its place in the
    // stream, sets the device's own delay. A position's chunk then "came in"
    // at opened + delay + the chunk's end, and was spoken at opened + delay +
    // the position (later than true by the device's buffering, tens of ms).
    Clock::duration delay = Clock::duration::max();
    const auto span = [](size_t samples) {
      return std::chrono::duration_cast<Clock::duration>(
          std::chrono::microseconds(int64_t(samples) * 1000000 / Microphone::kSampleRate));
    };
    for (const auto& [end, at] : chunks) delay = std::min(delay, at - (opened + span(end)));
    const auto spoken = [&](size_t pos) { return opened + delay + span(pos); };
    const auto cameIn = [&](size_t pos) {
      auto c = std::lower_bound(chunks.begin(), chunks.end(), pos,
                                [](const auto& ch, size_t p) { return ch.first < p; });
      return spoken(c == chunks.end() ? pos : c->first);
    };
    const auto& timings = live.timings();
    long firstSpeechMs = -1;
    if (firstSegment && !chunks.empty())
      firstSpeechMs = ms(spoken(timings[firstSegment - 1].speechStart), firstSent);
    const double audioSec = chunks.empty() ? 0 : double(chunks.back().first) / Microphone::kSampleRate;
    const auto ended = stopSeen == Clock::time_point{} ? Clock::now() : stopSeen;
    char audio[64];
    snprintf(audio, sizeof audio, "%.1f s of %.1f s", audioSec,
             std::chrono::duration<double>(ended - opened).count());
    platform::log("dictation: load " + std::to_string(loadMs) + " ms, first text " +
                  std::to_string(firstTextMs) + " ms (" + std::to_string(firstSpeechMs) +
                  " ms from speech), sentences " + std::to_string(finals) +
                  ", slowest decode " + std::to_string(decodeMax) + " ms, final pass max " +
                  std::to_string(finalMax) + " ms, decodes over 250 ms " +
                  std::to_string(slowDecodes) + ", audio " + audio + ", ended " + why);
    if (live.reviseEnabled()) {
      // Counts only, never text: windows queued for the worker, revisions that
      // went out, windows thrown away at the end, the longest queue.
      const auto rs = live.reviseStats();
      platform::log("dictation revise: windows " + std::to_string(rs.queued) + ", revisions sent " +
                    std::to_string(rs.sent) + ", dropped " + std::to_string(rs.dropped) +
                    ", failed " + std::to_string(rs.failed) + ", queue max " +
                    std::to_string(rs.queueMax) +
                    (drainMs < 0 ? std::string(", no wait at the end")
                                 : ", wait at the end " + std::to_string(drainMs) + " ms") +
                    (drainEnd.empty() ? "" : " (" + drainEnd + ")") + ", stopping the worker " +
                    std::to_string(live.stopInfo().joinNs / 1000000) + " ms, slowest window decode " +
                    std::to_string(rs.decodeMaxNs / 1000000) + " ms");
    }
    if (chunks.empty()) return;
    // One line per closed segment: its length, the lag when its last frame
    // reached the engine, the final text's time after speech ended, its levels
    // (speech RMS, peak, noise floor at open and close, highest threshold) and
    // its draft against its final in words. No dictated text.
    for (const auto& t : timings) {
      if (!t.end) continue;
      const auto sent = finalSent.find(t.segment);
      const char* outcome = t.hasText                ? ""
                            : t.erasedShown          ? ", erased after showing words"
                            : t.erasedAfterEmpty     ? ", erased, nothing shown"
                                                     : ", nothing sent";
      char line[640];
      snprintf(line, sizeof line,
               "segment %d: %.1f s, closed by %s, lag at close %ld ms, final text %ld ms after "
               "speech, final decode %ld ms, drafts %d (skipped %d), level rms %.3f peak %.2f "
               "floor %.4f-%.4f threshold max %.4f, frame peak %.4f estimate %.4f absolute %.4f, "
               "words shown %d last %d final %d%s%s%s",
               t.segment, double(t.samples) / Microphone::kSampleRate, t.closedBy,
               ms(cameIn(t.end), t.closing),
               sent == finalSent.end() ? -1L : ms(spoken(t.speechEnd), sent->second),
               ms(t.closing, t.decoded), t.drafts, t.skipped, t.speechRms, t.peak, t.floorAtOpen,
               t.floorAtClose, t.maxThreshold, t.framePeak, t.levelEst, t.absThreshold, t.shownMax,
               t.lastShown, t.finalWords, outcome,
               t.finalShorter ? ", final shorter" : "", t.finalDifferent ? ", final different" : "");
      platform::log(line);
    }
  };
  auto take = [&](const std::vector<voice::LiveUpdate>& ups) {
    state.onUpdates(ups, Clock::now());
    send(ups);
  };
  std::string reason = "stopped";
  while (true) {
    if (cancelRequested) {
      // The open segment gets no final decode: what the client shows of it
      // stays a draft. The log says whether a new dictation took over.
      live.cancel();  // revise: nothing more comes from the worker
      summary(replacing ? "cancelled (replaced by a new dictation)" : "cancelled");
      return "cancelled";
    }
    if (stopRequested) break;
    if (auto why = state.endReason(Clock::now(), live.inSpeech()); !why.empty()) {
      reason = why;
      break;
    }
    if (!alive()) {
      live.cancel();
      summary("gone");
      return "gone";
    }
    mic.wait(50);
    // All the audio waiting goes in at once, so the transcriber drafts once on
    // the latest of it, and stop and cancel are checked between turns.
    std::vector<float> pcm;
    mic.drain([&](const std::vector<float>& c) {
      got(c);
      pcm.insert(pcm.end(), c.begin(), c.end());
    });
    if (!pcm.empty()) take(timed([&] { return live.add(pcm.data(), pcm.size()); }));
  }
  stopSeen = Clock::now();
  mic.stop();
  std::vector<float> rest;
  mic.drain([&](const std::vector<float>& c) {
    got(c);
    rest.insert(rest.end(), c.begin(), c.end());
  }, false);
  if (!rest.empty()) send(timed([&] { return live.add(rest.data(), rest.size()); }));
  // After time_limit with revise there is no wait for revisions: the Word editor
  // starts its next recording when this one ends, and every second until then is
  // a second it does not hear. So what the worker already finished goes out, and
  // it is stopped before the last segment's final decode (which then queues
  // nothing): only a decode that was already running is waited for. (Outside
  // timed(): that wait is not the live path's.)
  const bool noWait = live.reviseEnabled() && reason == "time_limit";
  if (noWait) {
    bool idle = false;
    send(live.drainRevisionsFor(std::chrono::milliseconds(0), idle));
    live.stopRevising();
    drainEnd = "none after time_limit";
  }
  send(timed([&] { return live.finish(); }));
  if (live.reviseEnabled() && !noWait) {
    // The revisions on their way. The microphone is already stopped, and the
    // client waits for "end": in turns of 100 ms, so that a cancel, a client that
    // left and the limit are seen.
    const auto from = Clock::now();
    bool idle = false;
    while (!idle) {
      if (cancelRequested) drainEnd = "cut by a cancel";
      else if (!alive()) drainEnd = "the client left";
      else if (Clock::now() - from >= kReviseDrain) drainEnd = "cut at the limit";
      if (!drainEnd.empty()) break;
      send(live.drainRevisionsFor(std::chrono::milliseconds(100), idle));
    }
    // Whatever still waits is thrown away; a decode that is running is waited for.
    live.stopRevising();
    drainMs = ms(from, Clock::now());
  }
  summary(reason);
  return reason;
}

int port() {
  auto e = platform::env("OTZARIA_VOICE_PORT");
  return e.empty() ? 47811 : atoi(e.c_str());
}

void requestQuit() {
  quitting = true;
  cancelRequested = true;
#ifdef _WIN32
  closesocket(listener);  // wakes accept()
#endif
}

#ifdef _WIN32
// Windows slows a windowless process it started itself ("efficiency mode"):
// the service started at login or from Explorer decoded about ten times slower
// than the same file started from a console, and dictation fell seconds behind.
// It asks to run at full speed. Looked up at run time: Windows 8 and later.
static bool runAtFullSpeed() {
  struct Throttling {
    ULONG version, controlMask, stateMask;
  } never{1, 1, 0};  // execution speed: in the mask, never throttled
  using Set = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
  auto set = reinterpret_cast<Set>(
      GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation"));
  return set && set(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &never, sizeof never);
}
#endif

#ifdef _WIN32
// One instance per port (a test instance may run beside the installed one).
static std::wstring mutexName() { return L"Local\\OtzariaVoiceService-" + std::to_wstring(port()); }

// 0: may switch builds; 1: switching now; 2: the other build failed at start.
static std::atomic<int> buildSwitch{0};

static const char* kSwitching =
    "שירות הדיבור מתחלף לגרסה המתאימה למחשב, נסו שוב בעוד כמה שניות";

// Otzaria changed processor while the service ran (its update moves ARM
// machines to the ARM build): the library is now built for the other one.
// The x64 build in this folder is started to wait for this process to end
// and to start as at login, handing over to the right build; this one quits.
static std::string switchBuild(const platform::Path& library) {
  const auto want = handoff::wanted(handoff::self(), handoff::machine(library));
  if (want == handoff::Arch::Unknown) return "";
  std::error_code ec;
  const auto other = platform::exeDir() / handoff::exeName(want);
  if (!std::filesystem::exists(other, ec)) return "";
  if (buildSwitch == 2)
    return "הקובץ השני של שירות הדיבור בגרסה אחרת או לא עולה. התקינו מחדש את שירות הדיבור";
  int idle = 0;
  if (!buildSwitch.compare_exchange_strong(idle, 1)) return kSwitching;
  auto entry = platform::exeDir() / handoff::exeName(handoff::Arch::X64);
  if (!std::filesystem::exists(entry, ec)) entry = other;
  std::wstring line = handoff::quote(entry.wstring()) + L" --serve --after-pid " +
                      std::to_wstring(GetCurrentProcessId());
  STARTUPINFOW si{sizeof si};
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(entry.c_str(), line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si,
                      &pi)) {
    buildSwitch = 2;
    platform::log("cannot start " + platform::toUtf8(entry) + " to switch builds");
    return "";
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  platform::log(std::string("ONNX Runtime is now ") + handoff::name(want) + ": restarting through " +
                platform::toUtf8(entry));
  // The failed request gets its message first.
  std::thread([] {
    platform::sleepMs(500);
    requestQuit();
  }).detach();
  return kSwitching;
}

bool running() {
  HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, mutexName().c_str());
  if (!m) return false;
  CloseHandle(m);
  return true;
}

void handoffFailed() { buildSwitch = 2; }
#else
bool running() { return false; }
void handoffFailed() {}
#endif

int serve() {
#ifdef _WIN32
  HANDLE single = CreateMutexW(nullptr, TRUE, mutexName().c_str());
  if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
  if (!runAtFullSpeed()) platform::log("cannot turn efficiency mode off");
  platform::onOtherProcessor(switchBuild);
#endif
  netStartup();
  quitting = false;
  listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#ifdef _WIN32
  BOOL exclusive = TRUE;
  setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
             sizeof exclusive);
#else
  // Lets a restarted service bind while old connections linger; POSIX still
  // refuses a second listener on the same port, which keeps one instance.
  int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
#endif
  sockaddr_in addr = loopback(port());
  if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
      listen(listener, 8) != 0) {
    platform::log("cannot listen on port " + std::to_string(port()));
    closeSocket(listener);
    return 1;
  }
  platform::log(std::string("service ") + kVersion + " (" + kPlatform +
                ") listening on 127.0.0.1:" + std::to_string(port()));
  // A pack installed before the lexicon existed gets it now (1.2MB, quiet).
  voicemodel::ensureLexicon();
  std::thread idle(idleLoop);
  platform::trimMemory();
  while (!quitting) {
#ifndef _WIN32
    // accept() is not woken by closing the socket everywhere: poll instead.
    pollfd p{listener, POLLIN, 0};
    if (poll(&p, 1, 500) <= 0) continue;
#endif
    Socket c = accept(listener, nullptr, nullptr);
    if (c == kNoSocket) {
      if (quitting) break;
      platform::sleepMs(100);
      continue;
    }
    std::thread(handle, c).detach();
  }
#ifndef _WIN32
  closeSocket(listener);
#endif
  listener = kNoSocket;
  idle.join();
  speech::cancel();
  live::stop();
  platform::log("service stopped");
  platform::sleepMs(300);  // let the last responses go out
#ifdef _WIN32
  CloseHandle(single);
#endif
  return 0;
}

void postQuit() {
  netStartup();
  Socket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in addr = loopback(port());
  if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0) {
    sendAll(s,
            "POST /quit HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port()) +
                "\r\nX-Otzaria-Voice: 1\r\nContent-Length: 0\r\n\r\n");
    char buf[256];
    recv(s, buf, sizeof buf, 0);
  }
  closeSocket(s);
}

namespace {

using EvalClock = std::chrono::steady_clock;

int64_t evalNs(EvalClock::duration d) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
}

// The process's peak working set so far, in MB (2^20 bytes); -1 where it is not read.
double evalPeakMemoryMB() {
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS pmc{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc))
    return double(pmc.PeakWorkingSetSize) / (1024.0 * 1024.0);
#endif
  return -1;
}

}  // namespace

// --eval <manifest.jsonl> <out.jsonl> [--revise]: offline (voice::kFinalBeam) and
// live-simulated transcripts for each recording, for tool/voice_eval/metrics.py.
// The live path is fed 0.1 s in each call. With OTZARIA_EVAL_REPLAY=1 it is fed as
// the service feeds it, on a virtual clock: chunk k (0.1 s) "arrives" when its audio
// ends; a call starts when the call before it returned, or when the next chunk
// arrives if that is later, takes every chunk that has arrived by then, and returns
// after the time it really took. So a long decode is followed by a larger call, as
// in the service, and the text can change from one run to the next.
// Every row also has "replay"; "calls", "live_compute_ms" and "max_call_samples" (the
// calls to the live path, the time they took together, and the largest one);
// "first_final", each segment's first final text from the live path (empty ones too),
// with the virtual clock when its call returned ("at_ms", replay) and where its speech
// ended in the recording ("speech_end_ms"); "revise_windows", the worker's log;
// "peak_mb", the process's peak memory so far (it never falls from row to row, and
// the offline decode of the whole recording is in it); and, in replay:
//   - "finish_return_ms", the virtual clock when finish() returned;
//   - for each window, on the virtual clock: "release_virtual_ms" (the call that queued
//     it returned; the worker really starts a little earlier, inside that call),
//     "end_virtual_ms" (its decode starts at its release or when the decode before it
//     ended, and takes the time it really took) and, if it was decoded (sent or not:
//     for one that was not sent, this is when its text would have come),
//     "delivered_call" (the first call that starts at or after its end; -1 after the
//     last call), "delivered_virtual_ms" (that call's start) and
//     "delivered_return_virtual_ms" (that call's return: when the client has the
//     revision); after the last call both are its end or finish()'s return, the later.
//     A segment's text is stable, as EXP-2026-029 scored it, at the latest
//     "delivered_return_virtual_ms" of the windows that hold it, or at its
//     "first_final" "at_ms" when no window holds it;
//   - "drain_virtual_ms", how long after finish() returned the last decode ended (0 if
//     all had ended by then);
//   - "hyp_live_5s", the text when only the revisions that ended within 5 s of finish()
//     are written. The service's wait has the same limit; it checks it once every
//     0.1 s, so there a revision that ends up to 0.1 s later is still sent.
// --revise: the live path runs with the revise worker (engine.h, kReviseBeam), and
// "hyp_live" is the text after every queued window was decoded (no limit on the
// wait here, unlike the service). Every row says whether the
// worker ran ("revise", from the transcriber itself), and gives "drain_ms" (the wait
// after finish()), "windows_queued", "revisions_sent" and "windows_dropped".
int evaluate(const platform::Path& manifest, const platform::Path& outPath, bool revise) {
  Engine& e = loadEngine();
  const bool replay = platform::env("OTZARIA_EVAL_REPLAY") == "1";
  platform::log(std::string("eval: replay ") + (replay ? "1" : "0") + ", revise " + (revise ? "1" : "0"));
  const platform::Path base = manifest.parent_path();
  std::ifstream in(manifest, std::ios::binary);
#ifdef _WIN32
  FILE* out = _wfopen(outPath.c_str(), L"wb");
#else
  FILE* out = fopen(outPath.c_str(), "wb");
#endif
  if (!in || !out) return 2;
  std::string raw;
  while (std::getline(in, raw)) {
    const std::string line = raw.substr(0, raw.find_last_not_of("\r\n") + 1);
    if (!util::trim(line).size() || line[0] != '{') continue;
    auto row = json::parse(util::trim(line));
    auto pcm = readWav(base / platform::fromUtf8(row["wav"].str()));
    auto t0 = std::chrono::steady_clock::now();
    auto r = e.model->run(pcm.data(), pcm.size());
    std::string offline;
    if (r.frames) {
      std::vector<std::string> words;
      for (auto& w : util::split(e.decoder->decode(r, voice::kFinalBeam, {}, {}), ' '))
        if (!w.empty()) words.push_back(std::move(w));
      if (e.rescorer) words = e.rescorer->rescore(r, std::move(words));
      std::string text;
      for (const auto& w : words) text += (text.empty() ? "" : " ") + w;
      offline = e.decoder->display(text);
    }
    auto t1 = std::chrono::steady_clock::now();
    // Measurement only: every recording starts cold, as the first dictation
    // after the service starts (the level estimate otherwise carries over).
    if (platform::env("OTZARIA_VOICE_LEVEL_RESET") == "1") voice::resetLevelEstimate();
    voice::LiveTranscriber live(*e.model, *e.decoder, {}, {}, e.rescorer.get());
    if (revise) live.enableRevise();
    // Each segment's last text ("hyp_live", as the plugin composes it); every update
    // in the order the calls returned it; and each segment's first final text from
    // the live path, with the virtual clock when its call returned.
    std::map<int, std::string> segs;
    std::vector<voice::LiveUpdate> all;
    struct FirstFinal {
      std::string text;
      int64_t atNs = 0;
    };
    std::map<int, FirstFinal> firstFinal;
    // Half a second of silence after the end, as when the user stops talking.
    pcm.insert(pcm.end(), 8000, 0.0f);
    const size_t total = pcm.size(), chunk = 1600, chunks = (total + chunk - 1) / chunk;
    // When chunk k has arrived, in ns (16 samples a ms).
    const auto arrival = [&](size_t k) {
      return int64_t(std::min((k + 1) * chunk, total)) * 62500;
    };
    std::vector<int64_t> started, returned;  // the virtual clock at each call's start and return
    int64_t vnow = 0, liveComputeNs = 0;
    size_t maxCallSamples = 0;
    const auto call = [&](int64_t vstart, auto&& fn) {
      const auto a = EvalClock::now();
      const std::vector<voice::LiveUpdate> ups = fn();
      const int64_t took = evalNs(EvalClock::now() - a);
      liveComputeNs += took;
      vnow = vstart + took;
      started.push_back(vstart);
      returned.push_back(vnow);
      for (const auto& u : ups) {
        segs[u.segment] = u.text;
        if (u.isFinal && !u.revised && !firstFinal.count(u.segment))
          firstFinal[u.segment] = {u.text, vnow};
        all.push_back(u);
      }
    };
    for (size_t next = 0; next < chunks;) {
      size_t upTo = next + 1;  // this call takes the chunks [next, upTo)
      int64_t vstart = 0;
      if (replay) {
        vstart = std::max(vnow, arrival(next));
        while (upTo < chunks && arrival(upTo) <= vstart) upTo++;
      }
      const size_t from = next * chunk, to = std::min(upTo * chunk, total);
      maxCallSamples = std::max(maxCallSamples, to - from);
      call(vstart, [&] { return live.add(&pcm[from], to - from); });
      next = upTo;
    }
    call(vnow, [&] { return live.finish(); });
    const int64_t lastReturn = vnow;
    const auto d0 = EvalClock::now();
    for (auto& u : live.drainRevisions()) {
      segs[u.segment] = u.text;
      all.push_back(u);
    }
    const long long drainMs = evalNs(EvalClock::now() - d0) / 1000000;
    const auto reviseStats = live.reviseStats();
    // The worker on the virtual clock.
    const std::vector<voice::Revision> windows = live.revisions();
    std::vector<int64_t> windowRelease(windows.size(), -1), windowEnd(windows.size(), -1),
        windowDelivered(windows.size(), -1), windowDeliveredReturn(windows.size(), -1);
    std::vector<int> windowDeliveredCall(windows.size(), -2);  // -2: not decoded
    int64_t drainVirtualNs = 0;
    {
      int64_t prevEnd = 0;
      for (size_t i = 0; i < windows.size(); i++) {
        const auto& w = windows[i];
        if (w.ended == EvalClock::time_point{}) continue;  // never decoded
        windowRelease[i] = w.queuedCall >= 0 && size_t(w.queuedCall) < returned.size()
                               ? returned[size_t(w.queuedCall)]
                               : 0;
        windowEnd[i] = std::max(windowRelease[i], prevEnd) + w.decodeNs;
        prevEnd = windowEnd[i];
        drainVirtualNs = std::max(drainVirtualNs, windowEnd[i] - lastReturn);
        if (w.decoded) {
          size_t c = 0;
          while (c < started.size() && started[c] < windowEnd[i]) c++;
          const bool byCall = c < started.size();
          const int64_t after = std::max(windowEnd[i], lastReturn);
          windowDeliveredCall[i] = byCall ? int(c) : -1;
          windowDelivered[i] = byCall ? started[c] : after;
          windowDeliveredReturn[i] = byCall ? returned[c] : after;
        }
      }
    }
    // "hyp_live_5s". The k-th run of revised updates (it ends with revisedLast) is
    // the k-th window that was sent.
    std::string streamed5;
    bool have5 = replay;
    if (replay) {
      std::vector<size_t> sentWindows;
      for (size_t i = 0; i < windows.size(); i++)
        if (windows[i].sent) sentWindows.push_back(i);
      std::map<int, std::string> at5;
      size_t run = 0;
      for (const auto& u : all) {
        if (!u.revised) {
          at5[u.segment] = u.text;
          continue;
        }
        if (run >= sentWindows.size()) {
          have5 = false;  // more runs than windows sent: not expected
          break;
        }
        const int64_t end = windowEnd[sentWindows[run]];
        if (end >= 0 && end - lastReturn <= 5000000000LL) at5[u.segment] = u.text;
        if (u.revisedLast) run++;
      }
      if (run != sentWindows.size()) have5 = false;
      for (auto& [k, text] : at5)
        if (!text.empty()) streamed5 += (streamed5.empty() ? "" : " ") + text;
    }
    std::string streamed;
    for (auto& [k, t] : segs)
      if (!t.empty()) streamed += (streamed.empty() ? "" : " ") + t;
    std::string tags = "[";
    for (auto& t : row["tags"].arr()) tags += (tags.size() > 1 ? "," : "") + json::quote(t.str());
    tags += "]";
    // Draft against final per recording (engine.h, SegmentTiming), and where
    // each segment that erased shown words sat, with its last draft.
    int segments = 0, shown = 0, erasedEmpty = 0, erasedShown = 0, shorter = 0, different = 0;
    long wordsDiff = 0;
    std::string examples = "[";
    for (const auto& t : live.timings()) {
      if (!t.end) continue;
      segments++;
      shown += t.shownWords;
      erasedEmpty += t.erasedAfterEmpty;
      erasedShown += t.erasedShown;
      shorter += t.finalShorter;
      different += t.finalDifferent;
      if (t.finalWords >= 0) wordsDiff += t.finalWords - t.shownMax;
      if (t.erasedShown)
        examples += std::string(examples.size() > 1 ? "," : "") + "{\"segment\":" +
                    std::to_string(t.segment) + ",\"start\":" + std::to_string(t.speechStart) +
                    ",\"end\":" + std::to_string(t.end) + ",\"draft\":" + json::quote(t.lastDraft) + "}";
    }
    examples += "]";
    std::map<int, size_t> speechEnd;
    for (const auto& t : live.timings()) speechEnd[t.segment] = t.speechEnd;
    std::string firsts = "[";
    for (const auto& [k, f] : firstFinal)
      firsts += std::string(firsts.size() > 1 ? "," : "") + "{\"segment\":" + std::to_string(k) +
                ",\"text\":" + json::quote(f.text) + ",\"at_ms\":" +
                (replay ? std::to_string(f.atNs / 1000000) : std::string("null")) +
                ",\"speech_end_ms\":" +
                (speechEnd.count(k) ? std::to_string(speechEnd[k] / 16) : std::string("null")) + "}";
    firsts += "]";
    // A time on the virtual clock, in ms: null without replay, and for what never happened.
    const auto virtualMs = [&](int64_t ns) {
      return replay && ns >= 0 ? std::to_string(ns / 1000000) : std::string("null");
    };
    std::string windowsJson = "[";
    for (size_t i = 0; i < windows.size(); i++) {
      const auto& w = windows[i];
      std::string ids;
      for (int id : w.segments) ids += (ids.empty() ? "" : ",") + std::to_string(id);
      windowsJson += std::string(windowsJson.size() > 1 ? "," : "") + "{\"window\":" +
                     std::to_string(w.window) + ",\"segments\":[" + ids + "],\"decoded\":" +
                     (w.decoded ? "true" : "false") + ",\"sent\":" + (w.sent ? "true" : "false") +
                     ",\"decode_ms\":" + std::to_string(w.decodeNs / 1000000) +
                     ",\"queued_call\":" + std::to_string(w.queuedCall) +
                     ",\"release_virtual_ms\":" + virtualMs(windowRelease[i]) +
                     ",\"end_virtual_ms\":" + virtualMs(windowEnd[i]) +
                     ",\"delivered_call\":" +
                     (replay && windowDeliveredCall[i] != -2 ? std::to_string(windowDeliveredCall[i])
                                                             : std::string("null")) +
                     ",\"delivered_virtual_ms\":" + virtualMs(windowDelivered[i]) +
                     ",\"delivered_return_virtual_ms\":" + virtualMs(windowDeliveredReturn[i]) +
                     ",\"error\":" + json::quote(w.error) + ",\"text\":" + json::quote(w.text) + "}";
    }
    windowsJson += "]";
    char peak[32];
    snprintf(peak, sizeof peak, "%.2f", evalPeakMemoryMB());
    const std::string extra =
        std::string(",\"replay\":") + (replay ? "true" : "false") + ",\"calls\":" +
        std::to_string(returned.size()) + ",\"live_compute_ms\":" +
        std::to_string(liveComputeNs / 1000000) + ",\"max_call_samples\":" +
        std::to_string(maxCallSamples) + ",\"finish_return_ms\":" + virtualMs(lastReturn) +
        ",\"drain_virtual_ms\":" + virtualMs(drainVirtualNs) +
        ",\"hyp_live_5s\":" + (have5 ? json::quote(streamed5) : std::string("null")) +
        ",\"first_final\":" + firsts + ",\"revise_windows\":" + windowsJson + ",\"peak_mb\":" +
        peak;
    fprintf(out,
            "{\"id\":%s,\"ref\":%s,\"hyp\":%s,\"hyp_live\":%s,\"ms\":%lld,\"tags\":%s,\"split\":%s,"
            "\"segments\":%d,\"segments_shown\":%d,\"erased_after_empty\":%d,\"erased_shown\":%d,"
            "\"final_shorter\":%d,\"final_different\":%d,\"words_diff\":%ld,\"erased_examples\":%s,"
            "\"level_est\":%.4f,\"revise\":%s,\"drain_ms\":%lld,\"windows_queued\":%zu,"
            "\"revisions_sent\":%zu,\"windows_dropped\":%zu,\"windows_failed\":%zu%s}\n",
            json::quote(row["id"].str()).c_str(), json::quote(row["ref"].str()).c_str(),
            json::quote(offline).c_str(), json::quote(streamed).c_str(),
            (long long)std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count(),
            tags.c_str(), json::quote(row["split"].str()).c_str(), segments, shown, erasedEmpty,
            erasedShown, shorter, different, wordsDiff, examples.c_str(), voice::levelEstimate(),
            live.reviseEnabled() ? "true" : "false", drainMs, reviseStats.queued, reviseStats.sent,
            reviseStats.dropped, reviseStats.failed, extra.c_str());
    fflush(out);
  }
  fclose(out);
  return 0;
}

static void writeWav16(const platform::Path& path, const std::vector<float>& pcm, int rate) {
  std::ofstream f(path, std::ios::binary);
  auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
  auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
  const uint32_t bytes = uint32_t(pcm.size() * 2);
  f.write("RIFF", 4);
  u32(36 + bytes);
  f.write("WAVEfmt ", 8);
  u32(16);
  u16(1);
  u16(1);
  u32(uint32_t(rate));
  u32(uint32_t(rate) * 2);
  u16(2);
  u16(16);
  f.write("data", 4);
  u32(bytes);
  for (float x : pcm) {
    const int16_t v = int16_t(std::lround(std::clamp(x, -1.0f, 1.0f) * 32767));
    f.write(reinterpret_cast<const char*>(&v), 2);
  }
}

int narrateTest(const platform::Path& models, const platform::Path& voicePath, const platform::Path& text,
                const platform::Path& outDir) {
  const auto ort = platform::findOnnxRuntime();
  if (ort.empty()) throw std::runtime_error("ONNX Runtime not found");
  auto envInt = [](const char* name, int fallback) {
    const auto v = platform::env(name);
    return v.empty() ? fallback : atoi(v.c_str());
  };
  // Evaluation only: OTZARIA_NARRATOR_LM_THREADS, _DECODER_THREADS,
  // _PROMPT_SECONDS (0 = the whole example) and _PIPELINE=1.
  const int lmThreads = envInt("OTZARIA_NARRATOR_LM_THREADS", 6);
  const int decoderThreads = envInt("OTZARIA_NARRATOR_DECODER_THREADS", 6);
  const int promptSeconds = envInt("OTZARIA_NARRATOR_PROMPT_SECONDS", 0);
  const bool pipeline = envInt("OTZARIA_NARRATOR_PIPELINE", 0) != 0;
  auto t0 = std::chrono::steady_clock::now();
  narrator::Narrator n(ort, models, lmThreads, decoderThreads);
  auto voice = narrator::Voice::load(voicePath);
  if (promptSeconds > 0) voice = voice.shortened(promptSeconds);
  auto ms = [](auto a, auto b) {
    return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
  };
  std::filesystem::create_directories(outDir);
#ifdef _WIN32
  FILE* report = _wfopen((outDir / "report.jsonl").c_str(), L"wb");
#else
  FILE* report = fopen((outDir / "report.jsonl").c_str(), "wb");
#endif
  if (!report) return 2;
  fprintf(report, "{\"load_ms\":%lld,\"ort\":%s}\n", ms(t0, std::chrono::steady_clock::now()),
          json::quote(platform::toUtf8(ort)).c_str());
  std::ifstream in(text, std::ios::binary);
  std::string line;
  int lineNo = 0;
  if (pipeline) {
    // All the lines' pieces go through speakAll together, in chunks of
    // lines, so that the batches are full even when every line is one short
    // sentence (the training-data generator feeds a sentence a line).
    constexpr size_t kChunkLines = 40;
    std::vector<std::string> lines;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (!util::trim(line).empty()) lines.push_back(line);
    }
    for (size_t start = 0; start < lines.size(); start += kChunkLines) {
      const size_t end = std::min(lines.size(), start + kChunkLines);
      std::vector<std::string> pieces;
      std::vector<size_t> lineOf;  // piece -> index into lines
      for (size_t i = start; i < end; i++)
        for (const auto& p : narrator::pieces(lines[i])) {
          pieces.push_back(p);
          lineOf.push_back(i);
        }
      std::vector<std::vector<float>> audio(end - start);
      const auto t1 = std::chrono::steady_clock::now();
      n.speakAll(pieces, voice, [] { return false; }, [&](size_t piece, std::vector<float> pcm) {
        auto& all = audio[lineOf[piece] - start];
        if (!all.empty()) all.insert(all.end(), narrator::kSampleRate / 6, 0.0f);
        all.insert(all.end(), pcm.begin(), pcm.end());
      });
      const auto t2 = std::chrono::steady_clock::now();
      for (size_t i = start; i < end; i++) {
        lineNo++;
        fprintf(report, "{\"line\":%d,\"pipeline\":true,\"seconds\":%.2f,\"ms\":%lld}\n", lineNo,
                double(audio[i - start].size()) / narrator::kSampleRate, ms(t1, t2) / (long long)(end - start));
        char name[32];
        snprintf(name, sizeof name, "%02d.wav", lineNo);
        writeWav16(outDir / name, audio[i - start], narrator::kSampleRate);
      }
      fflush(report);
    }
    fclose(report);
    return 0;
  }
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (util::trim(line).empty()) continue;
    lineNo++;
    std::vector<float> all;
    for (const auto& piece : narrator::pieces(line)) {
      const auto t1 = std::chrono::steady_clock::now();
      const std::string vocalized = n.vocalize(piece);
      const auto t2 = std::chrono::steady_clock::now();
      const auto pcm = n.speak(vocalized, voice, [] { return false; });
      const auto t3 = std::chrono::steady_clock::now();
      std::string ids;
      for (auto id : n.textTokens(vocalized)) ids += (ids.empty() ? "" : ",") + std::to_string(id);
      fprintf(report,
              "{\"line\":%d,\"piece\":%s,\"vocalized\":%s,\"tokens\":[%s],\"seconds\":%.2f,"
              "\"nikud_ms\":%lld,\"speak_ms\":%lld}\n",
              lineNo, json::quote(piece).c_str(), json::quote(vocalized).c_str(), ids.c_str(),
              double(pcm.size()) / narrator::kSampleRate, ms(t1, t2), ms(t2, t3));
      fflush(report);
      all.insert(all.end(), pcm.begin(), pcm.end());
      all.insert(all.end(), narrator::kSampleRate / 6, 0.0f);  // a short pause between pieces
    }
    char name[32];
    snprintf(name, sizeof name, "%02d.wav", lineNo);
    writeWav16(outDir / name, all, narrator::kSampleRate);
  }
  fclose(report);
  return 0;
}

int lightTest(const platform::Path& model, const platform::Path& text, const platform::Path& outDir, bool raw) {
  const auto ort = platform::findOnnxRuntime();
  if (ort.empty()) throw std::runtime_error("ONNX Runtime not found");
  auto ms = [](auto a, auto b) {
    return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
  };
  const auto t0 = std::chrono::steady_clock::now();
  std::unique_ptr<nakdan::Nakdan> nk;
  if (!raw) nk = std::make_unique<nakdan::Nakdan>(ort, nakdan::dir(), 4);
  light::LightVoice voice(ort, model, 4);
  const auto t1 = std::chrono::steady_clock::now();
  std::filesystem::create_directories(outDir);
#ifdef _WIN32
  FILE* report = _wfopen((outDir / "report.jsonl").c_str(), L"wb");
#else
  FILE* report = fopen((outDir / "report.jsonl").c_str(), "wb");
#endif
  if (!report) return 2;
  fprintf(report, "{\"load_ms\":%lld,\"sample_rate\":%d}\n", ms(t0, t1), voice.sampleRate());
  std::ifstream in(text, std::ios::binary);
  std::string line;
  int lineNo = 0;
  double seconds = 0;
  long long total = 0;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (util::trim(line).empty()) continue;
    lineNo++;
    std::vector<float> all;
    const auto a = std::chrono::steady_clock::now();
    for (const auto& piece : narrator::pieces(line)) {
      const std::string symbols = raw ? piece : nk->vocalize(piece, true);
      const auto pcm = voice.speak(symbols);
      all.insert(all.end(), pcm.begin(), pcm.end());
      all.insert(all.end(), size_t(voice.sampleRate() / 6), 0.0f);
      fprintf(report, "{\"line\":%d,\"symbols\":%s,\"ids\":%zu,\"seconds\":%.2f}\n", lineNo,
              json::quote(symbols).c_str(), voice.ids(symbols).size(), double(pcm.size()) / voice.sampleRate());
    }
    const auto b = std::chrono::steady_clock::now();
    total += ms(a, b);
    seconds += double(all.size()) / voice.sampleRate();
    char name[32];
    snprintf(name, sizeof name, "%02d.wav", lineNo);
    writeWav16(outDir / name, all, voice.sampleRate());
  }
  fprintf(report, "{\"lines\":%d,\"audio_seconds\":%.1f,\"ms\":%lld}\n", lineNo, seconds, total);
  fclose(report);
  return 0;
}

int vocalizeTest(const platform::Path& models, const platform::Path& text, const platform::Path& out,
                 bool withMarks) {
  const auto ort = platform::findOnnxRuntime();
  if (ort.empty()) throw std::runtime_error("ONNX Runtime not found");
  // Only the diacritizer is needed: [models] is any folder with nakdan.onnx
  // and nakdan_tokenizer.json (the pack, or a tiny diacritizer under test).
  nakdan::Nakdan n(ort, models, 4);
  std::ifstream in(text, std::ios::binary);
  std::ofstream o(out, std::ios::binary);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    o << (util::trim(line).empty() ? line : n.vocalize(line, withMarks)) << '\n';
  }
  return 0;
}

}  // namespace service
