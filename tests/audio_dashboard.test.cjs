const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const html = fs.readFileSync('dashboard3.html', 'utf8');
const script = html.slice(html.indexOf('let audioSettingsBusy'), html.indexOf('// ─── STATO ───'));

function dashboard(fetch) {
  const elements = Object.fromEntries(['ws-host', 'tts-voice', 'stt-model', 'stt-language',
    'audio-feedback', 'audio-save', 'audio-preview', 'audio-player', 'llm-model', 'llm-save', 'llm-feedback'].map(id => [id, {
      value: '', textContent: '', disabled: false,
      replaceChildren(...options) { this.options = options; },
      prepend(option) { this.options.unshift(option); },
      play() { return Promise.resolve(); }
    }]));
  elements['ws-host'].value = 'ws://localhost:8765/dashboard';
  const context = vm.createContext({
    document: { getElementById: id => elements[id] }, fetch, URL,
    Option: function(label, value) { this.label = label; this.value = value; }
  });
  vm.runInContext(script, context);
  return { context, elements };
}

const settings = { tts_voice: 'paola.onnx', stt_model: 'base', stt_language: 'it',
  tts_voices: ['paola.onnx', 'riccardo.onnx'], stt_models: ['base'], stt_languages: ['it'] };
const response = body => ({ ok: true, json: async () => body });

test('salvataggio usa il server configurato e mostra i valori restituiti', async () => {
  const calls = [];
  const { context, elements } = dashboard(async (url, options) => {
    calls.push({ url: String(url), options });
    return response(options ? { ...settings, ...JSON.parse(options.body) } : settings);
  });
  await context.loadAudioSettings();
  elements['tts-voice'].value = 'riccardo.onnx';
  await context.saveAudioSettings();
  assert.equal(calls[0].url, 'http://localhost:8765/audio/settings');
  assert.equal(calls[1].options.method, 'PUT');
  assert.equal(JSON.parse(calls[1].options.body).tts_voice, 'riccardo.onnx');
  assert.equal(elements['tts-voice'].value, 'riccardo.onnx');
  assert.equal(elements['audio-save'].disabled, false);
});

test('il menu LLM mostra solo i modelli restituiti da Ollama', async () => {
  const { context, elements } = dashboard(async () => response({
    model: 'gemma:latest', models: ['gemma:latest', 'llama:8b']
  }));
  await context.loadLlmSettings();
  assert.deepEqual(Array.from(elements['llm-model'].options, option => option.value), ['gemma:latest', 'llama:8b']);
  assert.equal(elements['llm-model'].value, 'gemma:latest');
  assert.equal(elements['llm-save'].disabled, false);
});

test('un modello attivo assente richiede una nuova selezione', async () => {
  const { context, elements } = dashboard(async () => response({ model: 'missing', models: ['gemma:latest'] }));
  await context.loadLlmSettings();
  assert.equal(elements['llm-model'].value, '');
  assert.equal(elements['llm-save'].disabled, true);
  assert.match(elements['llm-feedback'].textContent, /assente/);
});

test('una risposta di lettura tardiva non sovrascrive il salvataggio', async () => {
  let resolveLoad;
  let count = 0;
  const { context, elements } = dashboard(async () => {
    if (++count === 1) return new Promise(resolve => { resolveLoad = resolve; });
    return response(settings);
  });
  const loading = context.loadAudioSettings();
  elements['tts-voice'].value = 'paola.onnx';
  elements['stt-model'].value = 'base';
  elements['stt-language'].value = 'it';
  await context.saveAudioSettings();
  resolveLoad(response({ ...settings, tts_voice: 'riccardo.onnx' }));
  await loading;
  assert.equal(elements['tts-voice'].value, 'paola.onnx');
  assert.equal(elements['audio-feedback'].textContent, 'Configurazione audio salvata e attiva');
});

test('un errore del server viene mostrato e i controlli si riabilitano', async () => {
  const { context, elements } = dashboard(async () => ({
    ok: false, status: 503, json: async () => ({ detail: 'Piper non disponibile.' })
  }));
  elements['tts-voice'].value = 'paola.onnx';
  elements['stt-model'].value = 'base';
  elements['stt-language'].value = 'it';
  await context.saveAudioSettings();
  assert.equal(elements['audio-feedback'].textContent, 'Piper non disponibile.');
  assert.equal(elements['tts-voice'].disabled, false);
  assert.equal(elements['audio-save'].disabled, false);
});
