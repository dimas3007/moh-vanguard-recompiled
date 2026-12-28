'use strict';
const { invoke } = window.__TAURI__.core;
const { listen } = window.__TAURI__.event;
const $ = id => document.getElementById(id);
const el = (tag, props = {}, ...children) => {
  const e = Object.assign(document.createElement(tag), props);
  e.append(...children);
  return e;
};

const ON_OFF = [['1', 'On'], ['0', 'Off']];
// key, label, explanation, choices [value, text] or range [from, to, step]
const SETTINGS = [
  ['Picture', [
    ['fullscreen', 'Display', 'F11 or Alt+Enter changes it in the game', [['1', 'Full screen'], ['0', 'Window']]],
    ['window_size', 'Window size', '', ['1280x720', '1600x900', '1920x1080', '2560x1440'].map(s => [s, s.replace('x', ' x ')])],
    ['aspect', 'Shape of the picture', 'Wide shapes show more to the sides', ['16:9', '16:10', '21:9', '4:3'].map(s => [s, s])],
    ['scale', 'Resolution', 'Lower it when the game is slow', [['window', 'As sharp as the window'], ['1', '1x, as on the PS2'], ...[2, 3, 4, 6, 8].map(n => [String(n), n + 'x'])]],
    ['fps', 'Frame rate', 'The original ran at 30', [['display', 'As fast as the screen'], ['30', '30'], ['60', '60'], ['120', '120'], ['144', '144'], ['240', '240']]],
    ['vsync', 'V-Sync', 'No torn pictures', ON_OFF],
    ['aa', 'Smooth edges', '', [['off', 'Off'], ['2', '2x'], ['4', '4x'], ['8', '8x']]],
    ['anisotropy', 'Sharp ground and walls', 'Anisotropic filtering', [['1', 'Off'], ...[2, 4, 8, 16].map(n => [String(n), n + 'x'])]],
    ['fov', 'Field of view', 'Times the original', { range: [0.6, 1.6, 0.05] }],
    ['renderer', 'Drawn by', 'Processor only when the graphics card does not work', [['hw', 'Graphics card'], ['sw', 'Processor']]],
  ]],
  ['Mouse and movement', [
    ['sensitivity', 'Mouse speed', '', { range: [0.1, 5, 0.1] }],
    ['aim_sensitivity', 'Mouse speed while aiming', 'Times the speed above', { range: [0.1, 3, 0.1] }],
    ['invert_y', 'Invert up and down', '', ON_OFF],
    ['aim_toggle', 'Aim', '', [['0', 'Hold the key'], ['1', 'Press on, press off']]],
    ['crouch_toggle', 'Crouch', '', [['1', 'Press on, press off'], ['0', 'Hold the key']]],
    ['sprint_toggle', 'Sprint', '', [['0', 'Hold the key'], ['1', 'Press once']]],
    ['aim_move', 'Movement keys while aiming', '', [['1', 'Walk'], ['0', 'Lean, as on the PS2']]],
    ['grenade_quick', 'Grenade key', '', [['1', 'Hold, let go to throw'], ['0', 'Takes it, fire throws']]],
    ['pause_unfocused', 'Pause when you leave the window', '', ON_OFF],
    ['key_prompts', 'Hints in the game show', '', [['1', 'Your keys'], ['0', 'PS2 buttons']]],
  ]],
  ['Soldiers', [
    ['npc_fire_rate', 'Submachine guns of soldiers', 'Rate of fire, friend and enemy', [['0.6', 'Slow, 7 rounds a second'], ['0.75', 'Normal, 8 to 9'], ['1', 'As on the PS2, 11']]],
  ]],
  ['Gamepad', [
    ['pad_triggers', 'Fire and aim with', '', [['0', 'RB and LB'], ['1', 'RT and LT']]],
    ['pad_player', 'The gamepad is', 'For two players on one PC: keyboard against gamepad', [['1', 'Player 1'], ['2', 'Player 2']]],
  ]],
];
const ACTIONS = [
  ['Playing', { forward: 'Forward', back: 'Back', left: 'Left', right: 'Right', sprint: 'Sprint', jump: 'Jump, stand up',
    crouch: 'Crouch', prone: 'Lie down', lean: 'Lean (hold, with left or right)', fire: 'Fire', aim: 'Aim', reload: 'Reload',
    use: 'Use, pick up', melee: 'Hit', grenade: 'Grenade', weapon_next: 'Other weapon', weapon_1: 'Weapon 1', weapon_2: 'Weapon 2',
    zoom_in: 'Scope closer', zoom_out: 'Scope wider', objectives: 'Objectives', pause: 'Pause',
    look_up: 'Look up', look_down: 'Look down', look_left: 'Look left', look_right: 'Look right' }],
  ['Menus', { menu_up: 'Up', menu_down: 'Down', menu_left: 'Left', menu_right: 'Right', menu_accept: 'Select', menu_back: 'Back',
    menu_square: 'Square button', menu_circle: 'Circle button', menu_start: 'Start button', menu_select: 'Select button',
    menu_l1: 'L1 button', menu_r1: 'R1 button' }],
  ['Window', { fullscreen: 'Full screen or window', free_mouse: 'Give the mouse back' }],
];

let defaults = {}, values = {}, discOk = false, running = false;
const value = k => values[k] ?? defaults[k] ?? '';

function say(text, bad = false) {
  $('message').textContent = text;
  $('message').classList.toggle('bad', bad);
}

let saving = Promise.resolve(); // one after the other, in the order of the changes
function save(key, v) { return (saving = saving.then(() => saveNow(key, v))); }
async function saveNow(key, v) {
  try {
    await invoke('save', { key, value: v });
    if (v === null || v === defaults[key]) delete values[key]; else values[key] = v;
    say(running ? 'Saved. The game uses it from its next start.' : 'Saved.');
    return true;
  } catch (e) { say(String(e), true); return false; }
}

// ---- Play ----
function showDisc(title, text, ok) {
  discOk = ok;
  $('disc-title').textContent = title;
  $('disc-text').textContent = text;
  $('choose').textContent = ok ? 'Choose another' : 'Choose disc image';
  $('choose').disabled = false;
  $('start').disabled = !ok || running;
  $('choose').classList.toggle('primary', !ok);
}
let latest = 0; // an old, slow check must not overwrite a newer choice
async function checkDisc() {
  const mine = ++latest, iso = value('iso');
  if (!iso) return showDisc('Choose your disc image', 'You need your own copy of the USA disc (SLUS-21597) as an .iso file. Choose it here, or drop it on this window.', false);
  $('disc-text').textContent = iso;
  let error = null;
  try { await invoke('check_disc', { path: iso }); } catch (e) { error = String(e); }
  if (mine !== latest) return;
  if (error) showDisc('The disc image does not work', `${iso}\n${error}`, false); else showDisc('Disc image found', iso, true);
}
async function useDisc(path) {
  const mine = ++latest;
  $('choose').disabled = true;
  try {
    await saving;
    await invoke('use_disc', { path });
    if (mine !== latest) return;
    values.iso = path;
    showDisc('Disc image found', path, true);
    say('');
    $('start').focus();
  } catch (e) {
    if (mine !== latest) return;
    $('choose').disabled = false;
    if (discOk) say(String(e), true); else showDisc('The disc image does not work', String(e), false);
  }
}
$('choose').onclick = async () => { const p = await invoke('pick_disc'); if (p) useDisc(p); };
$('start').onclick = async () => {
  running = true;
  $('start').disabled = true;
  say('The game is running.');
  try { await invoke('play'); }
  catch (e) { running = false; $('start').disabled = !discOk; say(String(e), true); }
};
listen('game-ended', e => {
  running = false;
  $('start').disabled = !discOk;
  if (e.payload) say(''); else say('The game ended with an error. moh.log and crash.log in the game\'s folder say more.', true);
});
listen('tauri://drag-enter', () => document.body.classList.add('drop'));
listen('tauri://drag-leave', () => document.body.classList.remove('drop'));
listen('tauri://drag-drop', e => {
  document.body.classList.remove('drop');
  if (e.payload.paths && e.payload.paths[0]) { page('play'); useDisc(e.payload.paths[0]); }
});

// ---- Settings ----
function control(key, id, kind) {
  if (kind.range) {
    const [min, max, step] = kind.range;
    const out = el('output', { textContent: Number(value(key)).toFixed(2) });
    const input = el('input', { type: 'range', id, min, max, step, value: value(key) });
    input.oninput = () => { out.textContent = Number(input.value).toFixed(2); };
    input.onchange = async () => {
      const same = Number(input.value) === Number(defaults[key]);
      if (!await save(key, same ? null : input.value)) { input.value = value(key); input.oninput(); }
    };
    return el('div', { className: 'range' }, input, out);
  }
  const now = value(key), list = kind.some(([v]) => v === now) ? kind : [...kind, [now, now]]; // a value written by hand stays
  const select = el('select', { id }, ...list.map(([v, text]) => el('option', { value: v, textContent: text })));
  select.value = now;
  select.onchange = async () => { if (!await save(key, select.value)) select.value = value(key); };
  return select;
}
function drawSettings() {
  const names = SETTINGS.flatMap(([, rows]) => rows.map(r => r[0]));
  const reset = el('button', { textContent: 'Reset all settings' });
  reset.onclick = async () => {
    for (const k of names) if (k in values && !await save(k, null)) break;
    drawSettings();
    $('settings').querySelector('button').focus();
  };
  $('settings').replaceChildren(el('h1', { textContent: 'Settings' }), ...SETTINGS.map(([title, rows]) =>
    el('fieldset', {}, el('legend', { textContent: title }), ...rows.map(([key, label, note, kind]) =>
      el('div', { className: 'row' },
        el('label', { htmlFor: 's-' + key }, label, ...(note ? [el('small', { textContent: note })] : [])),
        control(key, 's-' + key, kind))))), el('p'), reset);
}

// ---- Keys ----
// The game goes by the place of a key, named after the US keyboard, and so does e.code.
const CODES = { Space: 'space', Enter: 'enter', Escape: 'escape', Tab: 'tab', Backspace: 'backspace', CapsLock: 'capslock',
  ShiftLeft: 'shift', ShiftRight: 'rshift', ControlLeft: 'ctrl', ControlRight: 'rctrl', AltLeft: 'alt', AltRight: 'ralt',
  ArrowUp: 'up', ArrowDown: 'down', ArrowLeft: 'left', ArrowRight: 'right', Insert: 'insert', Delete: 'delete', Home: 'home',
  End: 'end', PageUp: 'pageup', PageDown: 'pagedown', NumpadAdd: 'kpplus', NumpadSubtract: 'kpminus', NumpadMultiply: 'kpmultiply',
  NumpadDivide: 'kpdivide', NumpadDecimal: 'kpperiod', NumpadEnter: 'enter',
  Minus: 'minus', Equal: 'equals', Comma: 'comma', Period: 'period', Slash: 'slash', Semicolon: 'semicolon', Quote: 'quote',
  Backquote: 'backquote', Backslash: 'backslash', BracketLeft: 'lbracket', BracketRight: 'rbracket' };
const LABELS = { mouse1: 'Left mouse button', mouse2: 'Right mouse button', mouse3: 'Middle mouse button', mouse4: 'Mouse 4', mouse5: 'Mouse 5',
  wheelup: 'Wheel up', wheeldown: 'Wheel down', escape: 'Esc', none: 'No key' };
const keyLabel = k => LABELS[k] || (k.startsWith('kp') ? 'Num ' + k.slice(2) : k[0].toUpperCase() + k.slice(1));
function keyName({ code }) {
  if (CODES[code]) return CODES[code];
  const m = /^(?:Key([A-Z])|Digit(\d)|Numpad(\d)|(F(?:[1-9]|1[0-2])))$/.exec(code);
  return m && (m[3] ? 'kp' + m[3] : (m[1] || m[2] || m[4]).toLowerCase());
}
const keysOf = action => value('bind_' + action).split(',').map(k => k.trim().toLowerCase()).filter(k => k && k !== 'none');

let listening = null;
function stopListening() {
  if (!listening) return;
  clearTimeout(listening.timer);
  listening = null;
  drawKeys();
}
function listenFor(button, action, add) {
  if (listening) stopListening();
  // drawKeys made new buttons: take the one now on the page
  button = document.querySelector(`[data-key="${button.dataset.key}"]`);
  button.classList.add('listening');
  button.textContent = 'Press a key';
  listening = { action, add, timer: setTimeout(stopListening, 6000) };
}
async function gotKey(name) {
  const { action, add } = listening;
  clearTimeout(listening.timer);
  listening = null;
  const keys = add ? keysOf(action) : [];
  if (!keys.includes(name)) keys.push(name);
  if (keys.length > 6) say('An action takes six keys at most.', true);
  else await save('bind_' + action, keys.join(', '));
  drawKeys();
  document.querySelector(`[data-key="${action}-${add ? 'add' : 'change'}"]`)?.focus();
}
const take = (e, name) => { e.preventDefault(); e.stopImmediatePropagation(); if (name) gotKey(name); else say('The game does not know this key.', true); };
let ctrlTimer = 0, heldKey = ''; // the key just taken: its repeats must not press the button again
addEventListener('keydown', e => {
  if (e.repeat && (listening || e.code === heldKey)) { e.preventDefault(); e.stopImmediatePropagation(); return; }
  if (!listening) return;
  clearTimeout(ctrlTimer);
  heldKey = e.code;
  if (e.code === 'ControlLeft') { // AltGr arrives as left Ctrl and right Alt: wait for the second
    e.preventDefault(); e.stopImmediatePropagation();
    ctrlTimer = setTimeout(() => { if (listening) gotKey('ctrl'); }, 60);
  } else take(e, keyName(e));
}, true);
addEventListener('keyup', e => { if (e.code === heldKey) { heldKey = ''; e.preventDefault(); e.stopImmediatePropagation(); } }, true);
addEventListener('mousedown', e => { if (listening) { swallow = true; take(e, 'mouse' + [1, 3, 2, 4, 5][e.button]); } }, true);
addEventListener('wheel', e => { if (listening) { if (e.deltaY) take(e, e.deltaY < 0 ? 'wheelup' : 'wheeldown'); else e.preventDefault(); } }, { capture: true, passive: false });
let swallow = false; // the click that belongs to a mouse button just taken
for (const t of ['mouseup', 'click', 'auxclick']) addEventListener(t, e => {
  if (swallow) { e.preventDefault(); e.stopImmediatePropagation(); if (t === 'mouseup') setTimeout(() => { swallow = false; }); }
}, true);
addEventListener('contextmenu', e => e.preventDefault());

function drawKeys() {
  const at = document.querySelector('main').scrollTop, focus = document.activeElement.dataset.key;
  $('key-rows').replaceChildren(...ACTIONS.map(([title, actions]) => el('fieldset', {}, el('legend', { textContent: title }),
    ...Object.entries(actions).map(([action, label]) => {
      const keys = keysOf(action);
      const same = Object.entries(actions).filter(([a]) => a !== action && keysOf(a).some(k => keys.includes(k)))
        .filter(([a]) => !(action.startsWith('zoom') || a.startsWith('zoom'))).map(([, l]) => l); // the scope has its own keys
      const button = (kind, text, click) => { const b = el('button', { textContent: text }); b.dataset.key = action + '-' + kind;
        b.setAttribute('aria-label', `${text}: ${label}`); b.onclick = click; return b; };
      const change = button('change', 'Change', () => listenFor(change, action, false));
      const add = button('add', 'Add', () => listenFor(add, action, true));
      const reset = button('reset', 'Reset', async () => { await save('bind_' + action, null); drawKeys(); });
      reset.disabled = !(('bind_' + action) in values);
      return el('div', { className: 'row' },
        el('div', { className: 'name' }, label + ': ', el('b', { textContent: keys.length ? keys.map(keyLabel).join(', ') : 'No key' }),
          ...(same.length ? [el('small', { className: 'same', textContent: 'Same key as ' + same.join(', ') })] : [])),
        el('div', { className: 'keys' }, change, add, reset));
    }))));
  if (focus) {
    const b = document.querySelector(`[data-key="${focus}"]`);
    (b.disabled ? b.parentElement.firstChild : b).focus();
  }
  document.querySelector('main').scrollTop = at;
}

// ---- Pages ----
function page(name) {
  stopListening();
  if (!running) say('');
  for (const b of document.querySelectorAll('nav button')) {
    if (b.dataset.page === name) b.setAttribute('aria-current', 'page'); else b.removeAttribute('aria-current');
    $(b.dataset.page).hidden = b.dataset.page !== name;
  }
  document.querySelector('main').scrollTop = 0;
}
for (const b of document.querySelectorAll('nav button')) b.onclick = () => page(b.dataset.page);
$('folder').onclick = () => invoke('open_folder');

(async () => {
  try {
    const s = await invoke('load');
    defaults = Object.fromEntries(s.defaults);
    values = Object.fromEntries(s.values);
    running = s.running;
    $('version').textContent = `Version ${s.version}. Folder: ${s.folder}`;
  } catch (e) {
    showDisc('The game does not start', String(e), false);
    $('choose').disabled = true;
    return;
  }
  drawSettings();
  drawKeys();
  await checkDisc();
  if (document.activeElement === document.body) (discOk ? $('start') : $('choose')).focus();
})();
