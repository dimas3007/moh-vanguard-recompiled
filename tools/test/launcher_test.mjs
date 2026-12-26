// Drives Launcher.exe of a release folder through its WebView2 debugging port:
//   node tools/test/launcher_test.mjs <folder> <MoH .iso> <another .iso> [<folder for pictures>]
// The folder must be fresh (no moh.ini) and no disc image may lie in it or in the two folders above it.
import { spawn, execFileSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
const [dir, iso, other, pictures] = process.argv.slice(2);
const PORT = 9341, sleep = ms => new Promise(r => setTimeout(r, ms));
let bad = 0;
const check = (name, ok, info = '') => { if (!ok) bad++; console.log(`  ${ok ? 'PASS' : 'FAIL'} ${name}`, ok ? '' : info); };
const ini = () => fs.existsSync(path.join(dir, 'moh.ini')) ? fs.readFileSync(path.join(dir, 'moh.ini'), 'utf8') : '';
// The system PATH only: a DLL of the build tools must not help.
const env = { ...process.env, WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS: `--remote-debugging-port=${PORT}`, MOH_WINDOW_BACKGROUND: '1', MOH_AUDIO_DEVICE: '0',
  PATH: `${process.env.SystemRoot}\\System32;${process.env.SystemRoot}` };
for (const k of Object.keys(env)) if (k !== 'PATH' && k.toUpperCase() === 'PATH') delete env[k];

async function open() {
  const p = spawn(path.join(dir, 'Launcher.exe'), [], { cwd: process.env.SystemRoot, env });
  let page;
  for (let i = 0; i < 100 && !page; i++) {
    await sleep(200);
    try { page = (await (await fetch(`http://127.0.0.1:${PORT}/json`)).json()).find(t => t.type === 'page' && t.url.includes('tauri')); } catch {}
  }
  if (!page) { p.kill(); throw new Error('the launcher window did not open'); }
  const ws = new WebSocket(page.webSocketDebuggerUrl), wait = new Map();
  let n = 0;
  await new Promise((ok, no) => { ws.onopen = ok; ws.onerror = no; });
  ws.onmessage = m => { const d = JSON.parse(m.data); if (wait.has(d.id)) { wait.get(d.id)(d.result ?? d.error); wait.delete(d.id); } };
  const send = (method, params = {}) => new Promise(r => { wait.set(++n, r); ws.send(JSON.stringify({ id: n, method, params })); });
  const js = async code => { const r = await send('Runtime.evaluate', { expression: code, awaitPromise: true, returnByValue: true });
    return r.exceptionDetails ? 'EXCEPTION ' + (r.exceptionDetails.exception?.description ?? r.exceptionDetails.text) : r.result.value; };
  const until = async (code, ms = 15000) => { const t = Date.now(); let v; while (Date.now() - t < ms) { v = await js(code); if (v === true) return true; await sleep(100); } return v; };
  const shot = async name => { if (!pictures) return; const r = await send('Page.captureScreenshot'); fs.writeFileSync(path.join(pictures, name + '.png'), Buffer.from(r.data, 'base64')); };
  const key = async (code, key, repeat = 0) => {
    for (let i = 0; i <= repeat; i++) await send('Input.dispatchKeyEvent', { type: 'keyDown', code, key, autoRepeat: i > 0 });
    await send('Input.dispatchKeyEvent', { type: 'keyUp', code, key });
    await sleep(300);
  };
  return { p, js, until, shot, key, send, close: async () => { ws.close(); p.kill(); await sleep(1200); } };
}
const text = id => `document.getElementById('${id}').textContent`;
const tab = name => `document.querySelector('nav [data-page=${name}]').click()`;
const press = k => `document.querySelector('[data-key="${k}"]').click()`;

let l = await open();
try {
  check('first start asks for the disc', await l.until(`${text('disc-title')} === 'Choose your disc image'`), await l.js(text('disc-title') + '+' + text('disc-text')));
  check('Play is off', await l.js(`document.getElementById('start').disabled`));
  await l.shot('1_first');
  await l.js(`useDisc(${JSON.stringify(other)})`);
  check('another disc is refused by name', (await l.js(text('disc-text'))).includes('SCUS_971.77'), await l.js(text('disc-text')));
  await l.shot('2_wrong');
  check('nothing is saved yet', !/^iso/m.test(ini()));
  await l.js(`useDisc(${JSON.stringify(iso)})`);
  check('the right disc is taken', await l.until(`${text('disc-title')} === 'Disc image found' && !document.getElementById('start').disabled`), await l.js(text('disc-text')));
  check('and saved', ini().includes(`iso = "${iso}"`), ini().slice(0, 600));
  await l.shot('3_ready');

  await l.js(tab('settings'));
  const set = (k, v) => l.js(`(() => { const e = document.getElementById('s-${k}'); e.value = '${v}'; e.dispatchEvent(new Event('input')); e.dispatchEvent(new Event('change')); return saving; })()`);
  await set('fullscreen', '0'); await set('window_size', '1280x720'); await set('sensitivity', '2.5'); await set('scale', '2');
  check('settings are written', /^fullscreen = 0 /m.test(ini()) && /^window_size = 1280x720/m.test(ini()) && /^sensitivity = 2.5/m.test(ini()) && /^scale = 2 /m.test(ini()), ini());
  check('explanations stay in the file', /^scale = 2 .*# internal resolution/m.test(ini()));
  await set('scale', 'window');
  check('a default is a comment again', /^# scale = window /m.test(ini()) && !/^scale/m.test(ini()));
  check('no empty choices', await l.js(`[...document.querySelectorAll('#settings select')].every(s => s.value !== '' && s.selectedOptions[0].textContent !== '')`));
  await l.shot('4_settings');

  await l.js(tab('keys'));
  await l.js(press('jump-change'));
  await l.shot('5_listening');
  await l.key('KeyJ', 'j', 3);
  check('a key is taken, repeats are not', /^bind_jump = j$/m.test(ini()) && await l.js('listening === null'), ini().match(/.*bind_jump.*/)?.[0]);
  await l.js(press('jump-add'));
  await l.key('NumpadEnter', 'Enter');
  check('a second key', /^bind_jump = "j, enter"$/m.test(ini()), ini().match(/.*bind_jump.*/)?.[0]);
  await l.js(press('fire-change'));
  await l.send('Input.dispatchMouseEvent', { type: 'mousePressed', x: 400, y: 300, button: 'middle', clickCount: 1 });
  await l.send('Input.dispatchMouseEvent', { type: 'mouseReleased', x: 400, y: 300, button: 'middle', clickCount: 1 });
  await sleep(300);
  check('a mouse button', /^bind_fire = mouse3$/m.test(ini()), ini().match(/.*bind_fire.*/)?.[0]);
  await l.js(press('use-change'));
  await l.send('Input.dispatchMouseEvent', { type: 'mouseWheel', x: 400, y: 300, deltaX: 0, deltaY: -100 });
  await sleep(300);
  check('the wheel', /^bind_use = wheelup$/m.test(ini()), ini().match(/.*bind_use.*/)?.[0]);
  await l.shot('6_keys');
  for (const k of ['jump', 'fire', 'use']) { await l.js(press(k + '-reset')); await sleep(200); }
  check('Reset puts the keys back', /^# bind_jump = space$/m.test(ini()) && /^# bind_fire = mouse1$/m.test(ini()) && /^# bind_use = e$/m.test(ini()));
  await l.js(tab('about'));
  await l.shot('7_about');
  await l.close();

  l = await open();
  check('the next start knows the disc', await l.until(`${text('disc-title')} === 'Disc image found'`), await l.js(text('disc-text')));
  check('and the settings', await l.js(`document.getElementById('s-window_size').value`) === '1280x720');
  await l.js(tab('play'));
  await l.js(`document.getElementById('start').click()`);
  await sleep(9000);
  const log = () => fs.readFileSync(path.join(dir, 'moh.log'), 'utf8');
  check('the game runs', log().includes('[BOOT] Game thread') && await l.js(`running && document.getElementById('start').disabled`), log().slice(-500));
  check('a second start is refused', String(await l.js(`invoke('play').then(() => 'started', String)`)).includes('already running'));
  const pids = execFileSync('powershell', ['-NoProfile', '-Command', `Get-CimInstance Win32_Process -Filter "ParentProcessId=${l.p.pid} AND Name='moh_vanguard.exe'" | % ProcessId`]).toString().trim();
  await sleep(12000);
  check('its window lives', pids && log().length > 20000, log().length);
  process.kill(Number(pids.split(/\s+/)[0]));
  check('Play is back after the game', await l.until(`!running && !document.getElementById('start').disabled`));
  check('a memory card folder beside the game', fs.existsSync(path.join(dir, 'memcard')));
} finally { await l.close(); }
console.log(bad ? `${bad} failed` : 'all passed');
process.exit(bad ? 1 : 0);
