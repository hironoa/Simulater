// tools/readme_media/capture_demos.mjs - 新規解析機能のデモ動画（MP4）を撮影する
//
// 出力先: docs/demos/
//   1. demo_trigger.mp4        - 条件トリガ停止（ポストトリガ付き自動停止）
//   2. demo_write_watch.mp4    - 変数書き換え元の逆引き → ソース行ジャンプ
//   3. demo_source_trace.mp4   - ソーストレース（通過ハイライト・時系列ログ・ブレーク・行ステップ）
//   4. demo_cli_coverage_diff.mp4 - CLI: sim run --coverage & sim diff 実機出力デモ

import { spawn, execFileSync } from 'node:child_process';
import { mkdtempSync, mkdirSync, writeFileSync, rmSync, existsSync, readFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = join(dirname(fileURLToPath(import.meta.url)), '..', '..');
const SIM = join(ROOT, 'build', 'sim', 'sim');
const LMF = join(ROOT, 'tests', 'ca78k0r_probe', 'DefaultBuild', 'ca78k0r_probe.lmf');
const OUT = join(ROOT, 'docs', 'demos');
const CHROME = process.env.CHROME || '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';
const W = 1440, H = 860;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

if (!existsSync(SIM)) { console.error('先に ./build.sh で sim をビルドしてください'); process.exit(1); }
mkdirSync(OUT, { recursive: true });

function startSim(port, func, speed = null) {
  const args = ['gui', '--no-browser', '--abs', LMF, '--func', func, '--period-ms', '20', '--port', String(port)];
  if (speed !== null) args.push('--speed', String(speed));
  const proc = spawn(SIM, args, { cwd: ROOT, stdio: 'ignore' });
  return { proc, url: `http://127.0.0.1:${port}/` };
}

async function startChrome(port) {
  const prof = mkdtempSync(join(tmpdir(), 'demo-chrome-'));
  const proc = spawn(CHROME, [
    '--headless=new', `--remote-debugging-port=${port}`, `--user-data-dir=${prof}`,
    '--no-first-run', '--no-default-browser-check', '--hide-scrollbars',
    '--force-color-profile=srgb', '--lang=ja-JP', `--window-size=${W},${H}`, 'about:blank',
  ], { stdio: 'ignore' });
  let targets;
  for (let i = 0; i < 100; i++) {
    try {
      targets = await (await fetch(`http://127.0.0.1:${port}/json`)).json();
      if (targets.length) break;
    } catch { /* wait */ }
    await sleep(100);
  }
  const page = targets.find((t) => t.type === 'page');
  const ws = new WebSocket(page.webSocketDebuggerUrl);
  await new Promise((r) => ws.addEventListener('open', r, { once: true }));
  let id = 0;
  const wait = new Map();
  const handlers = [];
  ws.addEventListener('message', (m) => {
    const msg = JSON.parse(m.data);
    if (msg.id && wait.has(msg.id)) {
      const { res, rej } = wait.get(msg.id);
      wait.delete(msg.id);
      msg.error ? rej(new Error(msg.error.message)) : res(msg.result);
    } else if (msg.method) {
      handlers.forEach((h) => h(msg));
    }
  });
  const send = (method, params = {}) => new Promise((res, rej) => {
    const i = ++id;
    wait.set(i, { res, rej });
    ws.send(JSON.stringify({ id: i, method, params }));
  });
  return {
    proc, prof, send,
    on: (h) => handlers.push(h),
    close: () => { try { ws.close(); } catch {} try { proc.kill(); } catch {} try { rmSync(prof, { recursive: true, force: true }); } catch {} },
  };
}

const CURSOR_JS = `
addEventListener('DOMContentLoaded', () => {
  const c = document.createElement('div');
  c.style.cssText = 'position:fixed;left:0;top:0;width:22px;height:22px;z-index:2147483647;pointer-events:none;transform:translate(-100px,-100px);transition:transform .02s';
  c.innerHTML = '<svg width="22" height="22" viewBox="0 0 22 22"><path d="M3 2l14 9-6.2 1.3L14 19l-2.6 1.2-3.2-6.6L3 18z" fill="#111" stroke="#fff" stroke-width="1.4" stroke-linejoin="round"/></svg>';
  const r = document.createElement('div');
  r.style.cssText = 'position:fixed;width:36px;height:36px;margin:-18px 0 0 -18px;border-radius:50%;border:3px solid #0e8fae;z-index:2147483646;pointer-events:none;opacity:0';
  document.body.append(r, c);
  addEventListener('mousemove', (e) => { c.style.transform = 'translate(' + (e.clientX - 3) + 'px,' + (e.clientY - 2) + 'px)'; }, true);
  addEventListener('mousedown', (e) => {
    r.style.left = e.clientX + 'px'; r.style.top = e.clientY + 'px';
    r.animate([{ opacity: .9, transform: 'scale(.4)' }, { opacity: 0, transform: 'scale(1.3)' }], { duration: 500 });
  }, true);
});`;

function ui(cdp) {
  const ev = async (expr) => (await cdp.send('Runtime.evaluate', { expression: expr, returnByValue: true, awaitPromise: true })).result.value;
  let mx = W / 2, my = H / 2;
  const move = async (x, y, steps = 10) => {
    for (let i = 1; i <= steps; i++) {
      await cdp.send('Input.dispatchMouseEvent', { type: 'mouseMoved', x: mx + (x - mx) * i / steps, y: my + (y - my) * i / steps });
      await sleep(16);
    }
    mx = x; my = y;
  };
  const click = async (x, y) => {
    await move(x, y);
    await cdp.send('Input.dispatchMouseEvent', { type: 'mousePressed', x, y, button: 'left', clickCount: 1 });
    await cdp.send('Input.dispatchMouseEvent', { type: 'mouseReleased', x, y, button: 'left', clickCount: 1 });
    await sleep(300);
  };
  const at = async (finder, label) => {
    for (let i = 0; i < 60; i++) {
      const r = await ev(`(() => { const e = (${finder})(); if (!e) return null; e.scrollIntoView({block:'nearest'}); const b = e.getBoundingClientRect(); if (!b.width && !b.height) return null; return {x:b.x+b.width/2,y:b.y+b.height/2}; })()`);
      if (r) return r;
      await sleep(100);
    }
    throw new Error('要素が見つかりません: ' + label);
  };
  const byText = (sel, text, nth = 0) => `() => [...document.querySelectorAll('${sel}')].filter(e => e.innerText.trim() === ${JSON.stringify(text)} && e.offsetParent)[${nth}]`;
  const byTextIncludes = (sel, text, nth = 0) => `() => [...document.querySelectorAll('${sel}')].filter(e => e.innerText.includes(${JSON.stringify(text)}) && e.offsetParent)[${nth}]`;
  const byPh = (ph) => `() => [...document.querySelectorAll('input[placeholder=${JSON.stringify(ph)}]')].find(e => e.offsetParent)`;
  const clickOn = async (finder, label) => { const r = await at(finder, label); await click(r.x, r.y); return r; };
  const type = async (text, delay = 55) => { for (const ch of text) { await cdp.send('Input.insertText', { text: ch }); await sleep(delay); } };
  const key = async (k) => {
    const code = k === 'Enter' ? 13 : 9;
    await cdp.send('Input.dispatchKeyEvent', { type: 'keyDown', key: k, code: k, windowsVirtualKeyCode: code });
    await cdp.send('Input.dispatchKeyEvent', { type: 'keyUp', key: k, code: k, windowsVirtualKeyCode: code });
    await sleep(200);
  };
  const selectAll = async () => {
    await cdp.send('Input.dispatchKeyEvent', { type: 'keyDown', key: 'a', code: 'KeyA', modifiers: process.platform === 'darwin' ? 4 : 2, commands: ['selectAll'] });
    await cdp.send('Input.dispatchKeyEvent', { type: 'keyUp', key: 'a', code: 'KeyA', modifiers: process.platform === 'darwin' ? 4 : 2 });
  };
  const choose = async (finder, value) => ev(`(() => { const s = (${finder})(); if (!s) return false; const set = Object.getOwnPropertyDescriptor(HTMLSelectElement.prototype, 'value').set; set.call(s, ${JSON.stringify(value)}); s.dispatchEvent(new Event('change', {bubbles:true})); return true; })()`);
  return { ev, click, clickOn, at, byText, byTextIncludes, byPh, type, key, selectAll, choose, move };
}

async function openPage(cdp, url, cursor = true) {
  await cdp.send('Page.enable');
  await cdp.send('Runtime.enable');
  await cdp.send('Emulation.setDeviceMetricsOverride', { width: W, height: H, deviceScaleFactor: 1, mobile: false });
  await cdp.send('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-color-scheme', value: 'light' }] });
  if (cursor) await cdp.send('Page.addScriptToEvaluateOnNewDocument', { source: CURSOR_JS });
  await cdp.send('Page.navigate', { url });
  await sleep(1800);
}

function recorder(cdp) {
  const frames = [];
  cdp.on((m) => {
    if (m.method !== 'Page.screencastFrame') return;
    frames.push({ data: m.params.data, t: m.params.metadata.timestamp });
    cdp.send('Page.screencastFrameAck', { sessionId: m.params.sessionId });
  });
  return {
    start: () => cdp.send('Page.startScreencast', { format: 'jpeg', quality: 90, maxWidth: W, maxHeight: H, everyNthFrame: 1 }),
    async stop(name, tailSec = 1.8) {
      await cdp.send('Page.stopScreencast');
      if (frames.length === 0) throw new Error('フレームが 0 枚です: ' + name);
      const dir = mkdtempSync(join(tmpdir(), 'demo-frames-'));
      let list = '';
      frames.forEach((f, i) => {
        const fn = join(dir, `f${String(i).padStart(5, '0')}.jpg`);
        writeFileSync(fn, Buffer.from(f.data, 'base64'));
        const d = i + 1 < frames.length ? frames[i + 1].t - f.t : tailSec;
        list += `file '${fn}'\nduration ${Math.max(d, 0.02).toFixed(3)}\n`;
      });
      list += `file '${join(dir, `f${String(frames.length - 1).padStart(5, '0')}.jpg`)}'\n`;
      writeFileSync(join(dir, 'list.txt'), list);
      execFileSync('ffmpeg', [
        '-y', '-loglevel', 'error', '-f', 'concat', '-safe', '0', '-i', join(dir, 'list.txt'),
        '-vf', 'fps=25,scale=1280:-2:flags=lanczos', '-c:v', 'libx264', '-preset', 'medium', '-crf', '24',
        '-pix_fmt', 'yuv420p', '-movflags', '+faststart', '-an', join(OUT, name),
      ]);
      rmSync(dir, { recursive: true, force: true });
      console.log(`  OK: docs/demos/${name} (${frames.length} frames)`);
    },
  };
}

// ---------------------------------------------------------------- Demo 1: 条件トリガ停止
async function demoTrigger() {
  console.log('1/4 条件トリガ停止の撮影...');
  const sim = startSim(18811, 'f_void', 1);
  const cdp = await startChrome(19311);
  try {
    await openPage(cdp, sim.url, true);
    const u = ui(cdp);
    const rec = recorder(cdp);
    await rec.start();
    await sleep(500);

    // 監視に g_bss_uc を追加
    await u.clickOn(u.byPh('監視する変数を検索'), '監視の検索');
    await u.type('g_bss_uc');
    await sleep(500);
    await u.clickOn(u.byText('button', '監視', 0), '監視に追加');
    await sleep(500);

    // 「条件トリガ」節を開く
    await u.clickOn(u.byTextIncludes('button', '条件トリガ', 0), '条件トリガ節');
    await sleep(400);
    await u.clickOn(u.byTextIncludes('button', '条件追加', 0), '条件追加');
    await sleep(300);
    await u.clickOn(u.byPh('変数名'), 'トリガ変数名');
    await u.type('g_bss_uc');
    await sleep(250);
    // 演算子を >= に変更
    await u.choose(`() => [...document.querySelectorAll('select')].find(s => [...s.options].some(o => o.value === 'changed'))`, '>=');
    await sleep(250);
    // 値を 15 に設定
    const valInput = await u.at(`() => { const inp = [...document.querySelectorAll('input[placeholder="変数名"]')].find(e => e.offsetParent); return inp && inp.parentElement.querySelector('input[type="number"]'); }`, 'トリガ値');
    await u.click(valInput.x, valInput.y);
    await u.selectAll();
    await u.type('15');
    await sleep(250);
    // ポストトリガを 5 周期に設定
    const postInput = await u.at(`() => [...document.querySelectorAll('label')].find(l => l.innerText.includes('成立後の追加実行'))?.querySelector('input')`, 'ポストトリガ');
    await u.click(postInput.x, postInput.y);
    await u.selectAll();
    await u.type('5');
    await sleep(250);
    // トリガ有効チェック -> 適用
    await u.clickOn(`() => [...document.querySelectorAll('label')].find(l => l.innerText.includes('トリガ有効'))?.querySelector('input')`, 'トリガ有効');
    await sleep(200);
    await u.clickOn(u.byText('button', '適用', 0), '適用');
    await sleep(400);

    // 実行ボタンを押して自動停止を待つ
    await u.clickOn(u.byTextIncludes('button', '実行', 0), '実行');
    await sleep(2200);
    await rec.stop('demo_trigger.mp4', 2.0);
  } finally {
    cdp.close();
    sim.proc.kill();
  }
}

// ---------------------------------------------------------------- Demo 2: 変数書き換え元の逆引き（コールスタック＋直前パス＋パス強調）
async function demoWriteWatch() {
  console.log('2/4 変数書き換え元逆引き（コールスタック＋直前パス）の撮影...');
  const sim = startSim(18812, 'f_static2', 1);
  const cdp = await startChrome(19312);
  try {
    await openPage(cdp, sim.url, true);
    const u = ui(cdp);
    const rec = recorder(cdp);
    await rec.start();
    await sleep(500);

    // 「書換元逆引き」節を開く
    await u.clickOn(u.byTextIncludes('button', '書換元逆引き', 0), '書換元逆引き節');
    await sleep(400);
    await u.clickOn(u.byPh('変数名（例: g_bss_uc）'), '追跡変数名');
    await u.type('f_static2@cnt');
    await sleep(300);
    await u.clickOn(u.byTextIncludes('button', '追跡', 0), '追跡ボタン');
    await sleep(500);

    // ステップを 3 回実行
    for (let i = 0; i < 3; i++) {
      await u.clickOn(u.byTextIncludes('button', 'ステップ', 0), 'ステップ');
      await sleep(550);
    }
    await sleep(400);

    // 書き換え履歴の先頭行をクリック -> コールスタック＆ソースビューアで通過パス(水色)+書換行(赤色)を一括強調
    await u.clickOn(`() => [...document.querySelectorAll('button')].find(b => b.innerText.includes('f_static2') && b.innerText.includes('→'))`, '書き換え履歴行');
    await sleep(1400);

    // 「直前パス」タブに切り替えて書き換えに到達するまでの通過行一覧を表示
    await u.clickOn(u.byTextIncludes('button', '直前パス', 0), '直前パスタブ');
    await sleep(1000);

    // 直前パスの先頭行（234行目）をクリックしてジャンプ
    await u.clickOn(`() => [...document.querySelectorAll('button')].find(b => b.innerText.includes('1.') && b.innerText.includes('probe.c:'))`, '直前パス1行目');
    await sleep(1400);
    await rec.stop('demo_write_watch.mp4', 2.0);
  } finally {
    cdp.close();
    sim.proc.kill();
  }
}

// ---------------------------------------------------------------- Demo 3: ソーストレース＆ブレークポイント
async function demoSourceTrace() {
  console.log('3/4 ソーストレース＆ブレークポイントの撮影...');
  const sim = startSim(18813, 'f_static2', 1);
  const cdp = await startChrome(19313);
  try {
    await openPage(cdp, sim.url, true);
    const u = ui(cdp);
    const rec = recorder(cdp);
    await rec.start();
    await sleep(500);

    await u.clickOn(u.byTextIncludes('button', 'ソース', 0), 'ソースボタン');
    await sleep(600);
    await u.clickOn(u.byTextIncludes('button', 'トレース OFF', 0), 'トレース ON');
    await sleep(400);

    // ステップを 2 回実行して通過行ハイライト＆時系列ログを記録
    await u.clickOn(u.byTextIncludes('button', 'ステップ', 0), 'ステップ1');
    await sleep(500);
    await u.clickOn(u.byTextIncludes('button', 'ステップ', 0), 'ステップ2');
    await sleep(600);

    // ログの先頭をクリックして f_static2 へジャンプ
    await u.clickOn(`() => [...document.querySelectorAll('button')].find(b => b.innerText.includes('probe.c:234'))`, 'ログ行234');
    await sleep(700);

    // 234 行目の左ガターをクリックしてブレークポイント設定
    await u.clickOn(`() => document.querySelector('button[aria-label="行 234 のブレークポイントを切り替え"]')`, 'BP 234');
    await sleep(600);

    // ステップ実行でブレーク停止
    await u.clickOn(u.byTextIncludes('button', 'ステップ', 0), 'ステップ3(ブレーク)');
    await sleep(900);

    // 次行（Step Over）を 2 回押して 237 -> 239 へ移動
    await u.clickOn(u.byTextIncludes('button', '次行', 0), '次行1');
    await sleep(800);
    await u.clickOn(u.byTextIncludes('button', '次行', 0), '次行2');
    await sleep(800);

    // 続行で完了
    await u.clickOn(u.byTextIncludes('button', '続行', 0), '続行');
    await sleep(1000);
    await rec.stop('demo_source_trace.mp4', 1.8);
  } finally {
    cdp.close();
    sim.proc.kill();
  }
}

// ---------------------------------------------------------------- Demo 4: CLI (sim run --coverage & sim diff)
async function demoCli() {
  console.log('4/4 CLI (sim run --coverage & sim diff) の撮影...');
  const work = mkdtempSync(join(tmpdir(), 'demo-cli-'));
  const covOut = join(work, 'cov.txt');
  const resDir = join(work, 'res');
  const diffCfg = join(work, 'diff_b.cfg');
  writeFileSync(diffCfg, 'skip = f_static1:0\n');

  const covStdout = execFileSync(SIM, [
    'run', '--abs', LMF, join(ROOT, 'tests/rl78/csv/probe_call.csv'), '-o', resDir, '--coverage', covOut,
  ], { encoding: 'utf8' });
  const covBody = readFileSync(covOut, 'utf8').split('\n').slice(0, 26).join('\n');

  let diffStdout = '';
  try {
    diffStdout = execFileSync(SIM, [
      'diff', '--a-abs', LMF, '--b-abs', LMF, '--b-cfg', diffCfg, join(ROOT, 'tests/rl78/csv/probe_call.csv'),
    ], { encoding: 'utf8' });
  } catch (e) {
    diffStdout = e.stdout || '';
  }
  rmSync(work, { recursive: true, force: true });

  const esc = (s) => s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
  const html = `<!doctype html><html><head><meta charset="utf-8"><style>
    body { margin:0; background:#0f172a; color:#e2e8f0; font-family:ui-monospace,SFMono-Regular,Menlo,monospace; padding:28px 36px; font-size:15px; line-height:1.45; }
    h1 { font-size:18px; color:#38bdf8; margin:0 0 12px; font-family:system-ui,sans-serif; }
    .box { background:#020617; border:1px solid #334155; border-radius:10px; padding:18px 22px; min-height:700px; white-space:pre-wrap; overflow:hidden; }
    .cmd { color:#4ade80; font-weight:bold; }
    .hi { color:#facc15; font-weight:bold; }
    .err { color:#f87171; font-weight:bold; }
  </style></head><body>
  <h1 id="title">CLI 解析機能デモ: sim run --coverage &amp; sim diff</h1>
  <div class="box" id="term"></div>
  <script>
    window.appendHtml = (h) => { const t = document.getElementById('term'); t.innerHTML += h; t.scrollTop = t.scrollHeight; };
    window.clearTerm = () => { document.getElementById('term').innerHTML = ''; };
  </script></body></html>`;
  const htmlPath = join(tmpdir(), 'demo_cli_render.html');
  writeFileSync(htmlPath, html);

  const cdp = await startChrome(19314);
  try {
    await openPage(cdp, 'file://' + htmlPath, false);
    const u = ui(cdp);
    const rec = recorder(cdp);
    await rec.start();
    await sleep(400);

    await u.ev(`appendHtml('<span class="cmd">$ sim run --abs ca78k0r_probe.lmf probe_call.csv --coverage cov.txt</span>\\n')`);
    await sleep(900);
    const covLines = covStdout.trim().split('\n').slice(-5);
    for (const ln of covLines) {
      const cls = ln.includes('C0 行カバレッジ') ? 'hi' : '';
      await u.ev(`appendHtml(${JSON.stringify((cls ? `<span class="${cls}">` : '') + esc(ln) + (cls ? '</span>' : '') + '\n')})`);
      await sleep(160);
    }
    await sleep(500);
    await u.ev(`appendHtml('\\n<span class="cmd">$ head cov.txt（C0 行カバレッジ + 未到達行 + 変数値域サマリ）</span>\\n')`);
    await sleep(600);
    for (const ln of covBody.split('\n').slice(0, 14)) {
      await u.ev(`appendHtml(${JSON.stringify(esc(ln) + '\n')})`);
      await sleep(90);
    }
    await sleep(1600);

    await u.ev(`clearTerm()`);
    await u.ev(`appendHtml('<span class="cmd">$ sim diff --a-abs probe.lmf --b-abs probe.lmf --b-cfg skip_static1.cfg probe_call.csv</span>\\n\\n')`);
    await sleep(900);
    for (const ln of diffStdout.trim().split('\n').filter((l) => !l.startsWith('  mod ') || l.includes('f_static1'))) {
      const cls = ln.includes('最初のズレ') || ln.includes('f_static1@cnt') || ln.includes('差分あり') ? 'err' : '';
      await u.ev(`appendHtml(${JSON.stringify((cls ? `<span class="${cls}">` : '') + esc(ln) + (cls ? '</span>' : '') + '\n')})`);
      await sleep(220);
    }
    await sleep(1800);
    await rec.stop('demo_cli_coverage_diff.mp4', 2.0);
  } finally {
    cdp.close();
    rmSync(htmlPath, { force: true });
  }
}

await demoTrigger();
await demoWriteWatch();
await demoSourceTrace();
await demoCli();
console.log('すべてのデモ動画の撮影が完了しました -> docs/demos/');
