// ---------------------------------------------------------------- dictation
//
// One dictation at a time (the service has one microphone). The service ends
// it by itself after a finished sentence and a short silence, or when nothing
// is said at all; a second press ends it at once.

const END_AFTER_SILENCE_MS = 1500;
const NO_SPEECH_MS = 8000;
// From service 2.5.9 the plugin may ask for revisions ("revise"): sentences that already ended are
// decoded again together, in the background, and their text may change (updates marked "revised").
// Off for now (the owner, 14.12.2026, after the release measurement EXP-2026-028): the request is
// then the same as 2.3.6's. What the plugin does with revised updates stays, for when it is on.
const ASK_REVISE = false;

let current = null; // { id, signal, segments, revision, stopping, cancelled }
let nextId = 1;

function isDictating() {
  return current !== null;
}

function composeText(segments) {
  return Object.keys(segments)
    .map(Number)
    .sort((a, b) => a - b)
    .map((k) => segments[k])
    .filter((t) => t)
    .join(' ')
    .replace(/\s+/g, ' ')
    .trim();
}

/** The last two words before the cursor help the language model continue them. */
function contextWords(text) {
  return String(text || '')
    .split(/\s+/)
    .filter((w) => w)
    .slice(-2);
}

/**
 * Runs one dictation. [hooks]: onReady(), onText(text, isFinal).
 * Resolves to { text, reason } — reason as the service reports it
 * (stopped | silence | no_speech | time_limit | cancelled | error).
 * Throws ServiceError when it could not start; the caller explains it.
 */
async function dictate(options, hooks) {
  if (current) throw new ServiceError('busy', 'already dictating');
  const s = { id: nextId++, signal: {}, segments: {}, revision: {}, stopping: false, cancelled: false };
  current = s;
  const request = {
    context: contextWords(options && options.before),
    endAfterSilenceMs: END_AFTER_SILENCE_MS,
    noSpeechMs: NO_SPEECH_MS,
  };
  if (ASK_REVISE) request.revise = true; // an older service ignores the field
  const body = JSON.stringify(request);
  let reason = 'error';
  try {
    for await (const ev of serviceLines('/dictate', { body, signal: s.signal })) {
      if (s.cancelled) break;
      if (ev.type === 'ready') {
        if (hooks.onReady) hooks.onReady();
      } else if (ev.type === 'update') {
        if (ev.revised) {
          // A revision comes as several updates, one after the other: "" for every segment of
          // its window but the first, then the first one with the whole text, "revisedLast"
          // and the number of updates ("revisedCount"). Written one by one, the joined text
          // would lose the window's words for a moment, and a revision cut in the middle would
          // lose them for good. So its parts wait, and go in together when the last one comes.
          s.revision[ev.segment] = ev.text;
          if (!ev.revisedLast) continue;
          const parts = s.revision;
          s.revision = {};
          if (typeof ev.revisedCount === 'number' && ev.revisedCount !== Object.keys(parts).length) continue;
          Object.assign(s.segments, parts);
        } else {
          s.revision = {}; // a revision that did not reach its last update is dropped whole
          s.segments[ev.segment] = ev.text;
        }
        if (hooks.onText) hooks.onText(composeText(s.segments), ev.final);
      } else if (ev.type === 'error') {
        sayError('זיהוי הדיבור נכשל: ' + ev.message);
      } else if (ev.type === 'end') {
        reason = ev.reason;
      }
    }
  } finally {
    if (current === s) current = null;
  }
  if (s.cancelled) reason = 'cancelled';
  return { text: composeText(s.segments), reason };
}

/** Ends the dictation after the last sentence is recognized. */
async function stopDictation() {
  const s = current;
  if (!s || s.stopping) return;
  s.stopping = true;
  try {
    await serviceCall('/stop', 'POST');
  } catch (_) {
    // the dictation stream reports the outcome either way
  }
}

/** Drops the dictation and its text at once. */
function cancelDictation() {
  const s = current;
  if (!s) return;
  s.cancelled = true;
  current = null;
  if (s.signal.close) s.signal.close();
  serviceCall('/cancel', 'POST').catch(() => {});
}

/**
 * Checks the service before opening the microphone, so that a missing
 * service or voice pack is explained instead of failing silently.
 * Returns the status, or null after explaining the problem.
 */
async function readyToDictate() {
  let st;
  try {
    st = await serviceStatus();
  } catch (e) {
    await explainNoService(platformName);
    return null;
  }
  if (!st.runtime) {
    sayError('שירות הדיבור לא מצא את רכיב ONNX Runtime של אוצריא; ודאו שאוצריא מותקנת כרגיל');
    return null;
  }
  // First, so that a service about to be replaced does not download the old voice pack.
  if (await offerServiceUpdate(st)) return null;
  if (!st.pack || PACK_BUSY.includes(st.packJob && st.packJob.state)) {
    await offerPack(st);
    return null;
  }
  if (st.microphone === false) {
    await explainFailure(new ServiceError('microphone_background', ''), st);
    return null;
  }
  if (await offerPackUpdate(st)) return null;
  return st;
}


