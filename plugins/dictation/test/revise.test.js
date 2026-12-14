// Checks what the plugin does with the service's revised updates (service 2.5.9, "revise"),
// without Otzaria:
//     node plugins/dictation/test/revise.test.js
// A revision replaces the text of sentences that already ended: "" for every segment of its
// window but the first, then the first one with the whole text, "revisedLast" and
// "revisedCount". The field must never show the text between those updates, and a revision
// that does not arrive whole must change nothing.
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const assert = require('assert');

const root = path.join(__dirname, '..');
const FILES = ['service.js', 'feedback.js', 'install_github.js', 'dictation.js', 'toolbar.js', 'field_actions.js', 'main.js'];  // build.py, FILES
const bundle = '(function () {\n\'use strict\';\n' +
  FILES.map(f => fs.readFileSync(path.join(root, 'src', f), 'utf8')).join('\n') + '\n})();\n';

const STATUS = {
  service: 'otzaria-voice', version: '9.9.9', platform: 'windows',
  runtime: true, pack: true, microphone: true, packOutdated: false,
};
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

/** [events]: the update events the fake service streams, one line each, 5 ms apart. */
function load(events, reason) {
  const handlers = {};
  const calls = [];
  async function* answer(obj) {
    yield { type: 'response', status: 200 };
    yield { type: 'data', body: JSON.stringify(obj) + '\n' };
  }
  async function* down() {
    throw new Error('connection refused');
  }
  async function* dictate() {
    yield { type: 'response', status: 200 };
    yield { type: 'data', body: '{"type":"listening"}\n{"type":"ready"}\n' };
    for (const ev of events) {
      await sleep(5);
      yield { type: 'data', body: JSON.stringify({ type: 'update', ...ev }) + '\n' };
    }
    await sleep(5);
    yield { type: 'data', body: JSON.stringify({ type: 'end', reason: reason || 'silence' }) + '\n' };
  }
  const Otzaria = {
    on(event, cb) { handlers[event] = cb; },
    call(method, payload) {
      calls.push({ method, payload });
      if (method === 'network.fetchStream') {
        const p = payload.url.replace(/^http:\/\/127\.0\.0\.1:47811/, '');
        if (p === '/status') return answer(STATUS);
        if (p === '/dictate') return dictate();
        if (p === '/cancel' || p === '/stop') return answer({ ok: true });
        return down();
      }
      if (method === 'search.setFieldText') return Promise.resolve({ success: true, data: true });
      if (method === 'storage.get') return Promise.resolve({ success: true, data: null });
      return Promise.resolve({ success: true, data: {} });
    },
  };
  const ctx = { Otzaria, console: { log() {}, warn() {}, error() {} }, setTimeout, clearTimeout, setInterval, clearInterval };
  vm.createContext(ctx);
  vm.runInContext(bundle, ctx);
  return { handlers, calls };
}

const of = (calls, method) => calls.filter((c) => c.method === method);
const writes = (h) => of(h.calls, 'search.setFieldText').map((c) => c.payload.text);

/** Presses the microphone in a search field and lets the fake dictation run out. */
async function dictateIntoField(events, reason) {
  const h = load(events, reason);
  h.handlers['plugin.boot']({ app: { platform: 'windows' } });
  await sleep(20);
  await h.handlers['search.fieldAction.invoked']({ actionId: 'dictate', sessionId: 's1', field: 'library', text: '', selectionStart: 0 });
  await sleep(50);
  return h;
}

const fin = (segment, text) => ({ segment, text, final: true });
const draft = (segment, text) => ({ segment, text, final: false });
const rev = (segment, text) => ({ segment, text, final: true, revised: true });
const last = (segment, text, count) => ({ segment, text, final: true, revised: true, revisedLast: true, revisedCount: count });

let failed = 0;
async function test(name, fn) {
  try {
    await fn();
    console.log('ok  ', name);
  } catch (e) {
    failed++;
    console.log('FAIL', name, '\n  ', e.message);
  }
}

(async () => {
  await test('the dictation does not ask for revisions (off from 2.3.8): the request is as in 2.3.6', async () => {
    const h = await dictateIntoField([fin(1, 'שלום')]);
    const body = JSON.parse(of(h.calls, 'network.fetchStream').find((c) => c.payload.url.endsWith('/dictate')).payload.body);
    assert.deepStrictEqual(Object.keys(body).sort(), ['context', 'endAfterSilenceMs', 'noSpeechMs']);
    assert.strictEqual(body.endAfterSilenceMs, 1500, 'the automatic end changed');
    assert.strictEqual(body.noSpeechMs, 8000, 'the no-speech end changed');
  });

  await test('a revision of two sentences: the field goes straight to the revised text', async () => {
    const h = await dictateIntoField([fin(1, 'שלום עולם'), fin(2, 'היום'), rev(2, ''), last(1, 'שלום עולם הזה היום', 2)]);
    // Between the two updates of the revision the joined text is "שלום עולם" again (the second
    // sentence gone): it must not be written.
    assert.deepStrictEqual(writes(h), ['שלום עולם', 'שלום עולם היום', 'שלום עולם הזה היום']);
  });

  await test('a revision of three sentences, and a sentence after it', async () => {
    const h = await dictateIntoField([
      fin(1, 'אמר רבא'), fin(2, 'הכי קאמר'), fin(3, 'תא שמע'),
      rev(2, ''), rev(3, ''), last(1, 'אמר רבה הכי קאמר תא שמע', 3), fin(4, 'סוף')]);
    const w = writes(h);
    assert.strictEqual(w[w.length - 1], 'אמר רבה הכי קאמר תא שמע סוף');
    assert.ok(!w.includes('אמר רבא'.concat(' תא שמע')), 'a text between the updates of the revision was written: ' + JSON.stringify(w));
    assert.strictEqual(w.filter((t) => t === 'אמר רבא הכי קאמר תא שמע').length, 1, JSON.stringify(w));
  });

  await test('a revision that leaves no text empties the field', async () => {
    const h = await dictateIntoField([fin(1, 'אה'), fin(2, 'אמ'), rev(2, ''), last(1, '', 2)]);
    const w = writes(h);
    assert.strictEqual(w[w.length - 1], '', JSON.stringify(w));
  });

  await test('a revision cut before its last update changes nothing', async () => {
    const h = await dictateIntoField([fin(1, 'שלום עולם'), fin(2, 'היום'), rev(2, '')]);
    const w = writes(h);
    assert.strictEqual(w[w.length - 1], 'שלום עולם היום', JSON.stringify(w));
    assert.ok(!w.slice(2).includes('שלום עולם'), 'the cut revision was written: ' + JSON.stringify(w));
  });

  await test('a revision whose count is not the number of its updates changes nothing', async () => {
    const h = await dictateIntoField([fin(1, 'שלום עולם'), fin(2, 'היום'), fin(3, 'טוב'), rev(3, ''), last(1, 'שלום עולם הזה היום טוב', 3)]);
    const w = writes(h);
    assert.strictEqual(w[w.length - 1], 'שלום עולם היום טוב', JSON.stringify(w));
  });

  await test('a regular update inside a revision: the revision is dropped, the update is kept', async () => {
    const h = await dictateIntoField([
      fin(1, 'שלום עולם'), fin(2, 'היום'), rev(2, ''), draft(3, 'חדש'), last(1, 'שלום עולם הזה היום', 2), fin(3, 'חדש מאוד')]);
    const w = writes(h);
    assert.strictEqual(w[w.length - 1], 'שלום עולם היום חדש מאוד', JSON.stringify(w));
  });

  await test('a service that sends no revisions (older than 2.5.9): as before', async () => {
    const h = await dictateIntoField([draft(1, 'שלו'), fin(1, 'שלום'), draft(2, 'עול'), fin(2, 'עולם')]);
    assert.deepStrictEqual(writes(h), ['שלו', 'שלום', 'שלום עול', 'שלום עולם']);
  });

  console.log(failed ? failed + ' failed' : 'all passed');
  process.exit(failed ? 1 : 0);
})();
