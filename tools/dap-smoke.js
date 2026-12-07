#!/usr/bin/env node
// dap-smoke.js -- end-to-end smoke test for the WebSocket LPC debugger
// (src/debugger/DESIGN.md) against the NATIVE driver.
//
//   node tools/dap-smoke.js [driver] [testsuite-dir]
//     driver        default build/src/driver (relative to the repo root)
//     testsuite-dir default testsuite/
//
// Boots `driver etc/config.dap-smoke.test` (a copy of the normal test config
// with a "debugger port" line added) and drives a real DAP session over the
// "dap" websocket subprotocol: authentication (accept + reject), attach,
// setBreakpoints with extension-blind path matching and snap-to-next-line,
// hitting a breakpoint from a real player command over the telnet port,
// stack/scopes/variables inspection, stepping, continue (world resumes),
// object/file browsing while running, source fetch, and a disconnect-while-
// stopped safety-net check (killing the client must un-freeze the mud).
//
// No npm dependencies: same minimal RFC6455 client as tools/ws-smoke.js.
// Exit code 0 = all checks passed.

'use strict';

const net = require('net');
const fs = require('fs');
const path = require('path');
const crypto = require('crypto');
const tls = require('tls');
const { spawn } = require('child_process');

const repoRoot = path.resolve(__dirname, '..');
const driverPath = path.resolve(process.argv[2] || path.join(repoRoot, 'build/src/driver'));
const suiteDir = path.resolve(process.argv[3] || path.join(repoRoot, 'testsuite'));
const baseConfigRel = 'etc/config.test';
const dapConfigRel = 'etc/config.dap-smoke.test';
// Breakpoint target: the `err = catch(login_ob = ...)` line in master::connect().
// Located by content, not a hard-coded number, so edits above it in
// testsuite/single/master.lpc don't silently retarget the smoke test.
const BP_LINE = (() => {
  const lines = fs.readFileSync(path.join(suiteDir, 'single/master.lpc'), 'utf8').split('\n');
  const i = lines.findIndex((l) => l.includes('err = catch(login_ob = new(LOGIN_OB))'));
  if (i < 0) throw new Error('dap-smoke: cannot find the connect() catch line in master.lpc');
  return i + 1;
})();
const DEBUGGER_PORT = 47110;
const DEBUGGER_PASSWORD = 'dap-smoke-secret';
const DEBUGGER_TCP_PORT = 47112;  // 'debugger tcp port': Content-Length framing
const DEBUGGER_TLS_PORT = 47113;  // second boot: 'debugger tls'

// ---- tiny websocket client (RFC6455 client side, no deps) ---------------

class WSClient {
  constructor(socket, host, port, subprotocol) {
    this.sock = socket;
    this.buf = Buffer.alloc(0);
    this._onFrame = null;
    this._pending = [];
    this.onClose = () => {};
    this.established = false;
    this.negotiated = null;
    const key = crypto.randomBytes(16).toString('base64');
    this.acceptWant = crypto.createHash('sha1')
      .update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
    socket.write(
      `GET / HTTP/1.1\r\nHost: ${host}:${port}\r\nUpgrade: websocket\r\n` +
      `Connection: Upgrade\r\nSec-WebSocket-Key: ${key}\r\n` +
      `Sec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: ${subprotocol}\r\n\r\n`);
    socket.on('data', (d) => this.feed(d));
    socket.on('close', () => this.onClose());
    socket.on('error', () => this.onClose());
  }

  feed(d) {
    this.buf = Buffer.concat([this.buf, d]);
    if (!this.established) {
      const end = this.buf.indexOf('\r\n\r\n');
      if (end === -1) return;
      const head = this.buf.slice(0, end).toString('latin1');
      this.buf = this.buf.slice(end + 4);
      if (!/HTTP\/1\.1 101/.test(head)) throw new Error('upgrade refused:\n' + head);
      const accept = /sec-websocket-accept:\s*(\S+)/i.exec(head);
      if (!accept || accept[1] !== this.acceptWant) throw new Error('bad Sec-WebSocket-Accept');
      const proto = /sec-websocket-protocol:\s*(\S+)/i.exec(head);
      this.negotiated = proto ? proto[1] : null;
      this.established = true;
    }
    for (;;) {
      if (this.buf.length < 2) return;
      const b0 = this.buf[0], b1 = this.buf[1];
      const opcode = b0 & 0x0f;
      let len = b1 & 0x7f, off = 2;
      if (len === 126) {
        if (this.buf.length < 4) return;
        len = this.buf.readUInt16BE(2); off = 4;
      } else if (len === 127) {
        if (this.buf.length < 10) return;
        len = Number(this.buf.readBigUInt64BE(2)); off = 10;
      }
      if (b1 & 0x80) off += 4;  // masked server frame (never, but be safe)
      if (this.buf.length < off + len) return;
      const payload = this.buf.slice(off, off + len);
      this.buf = this.buf.slice(off + len);
      if (opcode === 0x9) { this.sendFrame(0xA, payload); continue; }  // ping -> pong
      if (opcode === 0x8) { this.sock.destroy(); this.onClose(); return; }
      if (opcode === 0x1 || opcode === 0x2 || opcode === 0x0) {
        if (this._onFrame) this._onFrame(payload);
        else this._pending.push(payload);
      }
    }
  }

  get onFrame() { return this._onFrame; }
  set onFrame(fn) {
    this._onFrame = fn;
    if (fn && this._pending.length) {
      const q = this._pending;
      this._pending = [];
      for (const payload of q) fn(payload);
    }
  }

  sendFrame(opcode, payload) {
    const mask = crypto.randomBytes(4);
    let head;
    if (payload.length < 126) {
      head = Buffer.from([0x80 | opcode, 0x80 | payload.length]);
    } else if (payload.length < 65536) {
      head = Buffer.alloc(4);
      head[0] = 0x80 | opcode; head[1] = 0x80 | 126;
      head.writeUInt16BE(payload.length, 2);
    } else {
      throw new Error('frame too large for this test client');
    }
    const masked = Buffer.from(payload);
    for (let i = 0; i < masked.length; i++) masked[i] ^= mask[i & 3];
    this.sock.write(Buffer.concat([head, mask, masked]));
  }

  sendText(str) { this.sendFrame(0x1, Buffer.from(str, 'utf8')); }
  close() { try { this.sock.destroy(); } catch (_) {} }
}

function connectWS(port, subprotocol) {
  return new Promise((resolve, reject) => {
    const to = setTimeout(() => reject(new Error('ws connect timeout')), 15000);
    const sock = net.connect(port, '127.0.0.1', () => {
      clearTimeout(to);
      resolve(new WSClient(sock, '127.0.0.1', port, subprotocol));
    });
    sock.on('error', (e) => { clearTimeout(to); reject(e); });
  });
}

// A raw websocket upgrade with extra headers; resolves to the response head
// ('' if the server closed without answering). Used for handshakes the
// driver must refuse, where WSClient would throw.
function rawUpgrade(port, subprotocol, extraHeaders) {
  return new Promise((resolve) => {
    const sock = net.connect(port, '127.0.0.1', () => {
      const key = crypto.randomBytes(16).toString('base64');
      sock.write(
        `GET / HTTP/1.1\r\nHost: 127.0.0.1:${port}\r\nUpgrade: websocket\r\n` +
        `Connection: Upgrade\r\nSec-WebSocket-Key: ${key}\r\n` +
        `Sec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: ${subprotocol}\r\n` +
        `${extraHeaders}\r\n`);
    });
    let head = '';
    const done = () => { try { sock.destroy(); } catch (_) {} resolve(head); };
    sock.on('data', (d) => {
      head += d.toString('latin1');
      if (head.includes('\r\n\r\n')) done();
    });
    sock.on('close', done);
    sock.on('error', done);
    setTimeout(done, 5000);
  });
}

// DAP base-protocol framing over a plain socket ('debugger tcp port'); the
// same onFrame/sendText/close surface as WSClient so DapClient runs over
// either transport.
class TcpClient {
  constructor(socket) {
    this.sock = socket;
    this.buf = Buffer.alloc(0);
    this._onFrame = null;
    this._pending = [];
    this.onClose = () => {};
    socket.on('data', (d) => this.feed(d));
    socket.on('close', () => this.onClose());
    socket.on('error', () => this.onClose());
  }
  feed(d) {
    this.buf = Buffer.concat([this.buf, d]);
    for (;;) {
      const end = this.buf.indexOf('\r\n\r\n');
      if (end === -1) return;
      const m = /content-length:\s*(\d+)/i.exec(this.buf.slice(0, end).toString('latin1'));
      if (!m) throw new Error('bad DAP header from driver');
      const len = parseInt(m[1], 10);
      if (this.buf.length < end + 4 + len) return;
      const payload = this.buf.slice(end + 4, end + 4 + len);
      this.buf = this.buf.slice(end + 4 + len);
      if (this._onFrame) this._onFrame(payload);
      else this._pending.push(payload);
    }
  }
  get onFrame() { return this._onFrame; }
  set onFrame(fn) {
    this._onFrame = fn;
    const q = this._pending;
    this._pending = [];
    for (const payload of q) fn(payload);
  }
  sendText(str) {
    const body = Buffer.from(str, 'utf8');
    this.sock.write(Buffer.concat([Buffer.from(`Content-Length: ${body.length}\r\n\r\n`), body]));
  }
  close() { try { this.sock.destroy(); } catch (_) {} }
}

function connectTCP(port) {
  return new Promise((resolve, reject) => {
    const sock = net.connect(port, '127.0.0.1', () => resolve(new TcpClient(sock)));
    sock.on('error', reject);
  });
}

// Sends raw bytes and resolves to whatever came back before the server
// closed ('' if nothing) -- for inputs the TCP transport must refuse.
function rawExchange(port, bytes) {
  return new Promise((resolve) => {
    let got = '';
    let closed = false;
    const sock = net.connect(port, '127.0.0.1', () => sock.write(bytes));
    sock.on('data', (d) => { got += d.toString('latin1'); });
    const done = (c) => { closed = c; try { sock.destroy(); } catch (_) {} resolve({ got, closed }); };
    sock.on('close', () => done(true));
    sock.on('error', () => done(true));
    setTimeout(() => done(false), 3000);
  });
}

function connectWSS(port, subprotocol) {
  return new Promise((resolve, reject) => {
    const to = setTimeout(() => reject(new Error('wss connect timeout')), 15000);
    // testsuite/etc/cert.pem is self-signed.
    const sock = tls.connect({ port, host: '127.0.0.1', rejectUnauthorized: false }, () => {
      clearTimeout(to);
      resolve(new WSClient(sock, '127.0.0.1', port, subprotocol));
    });
    sock.on('error', (e) => { clearTimeout(to); reject(e); });
  });
}

// ---- minimal DAP request/response/event client --------------------------

class DapClient {
  constructor(ws) {
    this.ws = ws;
    this.seq = 1;
    this.waiters = [];
    this.msgs = [];
    ws.onFrame = (payload) => {
      let msg;
      try { msg = JSON.parse(payload.toString('utf8')); } catch (_) { return; }
      this.msgs.push(msg);
      this.waiters = this.waiters.filter((w) => {
        if (w.pred(msg)) { w.resolve(msg); return false; }
        return true;
      });
    };
  }
  send(command, args) {
    const msg = { seq: this.seq++, type: 'request', command, arguments: args || {} };
    this.ws.sendText(JSON.stringify(msg));
    return msg.seq;
  }
  wait(pred, what, ms) {
    return new Promise((resolve, reject) => {
      for (const m of this.msgs) if (pred(m)) return resolve(m);
      const to = setTimeout(() => reject(new Error('dap timeout waiting for ' + what)), ms || 10000);
      this.waiters.push({ pred, resolve: (m) => { clearTimeout(to); resolve(m); } });
    });
  }
  async request(command, args, ms) {
    const seq = this.send(command, args);
    return this.wait((m) => m.type === 'response' && m.request_seq === seq, command, ms);
  }
  event(name, ms) {
    return this.wait((m) => m.type === 'event' && m.event === name, 'event:' + name, ms);
  }
  clearMsgs() { this.msgs.length = 0; }
}

// ---- helpers --------------------------------------------------------------

const results = [];
function check(name, ok, detail) {
  results.push({ name, ok });
  console.log(`${ok ? 'PASS' : 'FAIL'}  ${name}${detail ? '  -- ' + detail : ''}`);
}

function waitFor(fn, timeout, what) {
  return new Promise((resolve) => {
    const t0 = Date.now();
    const iv = setInterval(() => {
      if (fn()) { clearInterval(iv); resolve(true); }
      else if (Date.now() - t0 > timeout) { clearInterval(iv); resolve(false); }
    }, 50);
  });
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function telnetPort(configText) {
  const m = /^port number\s*:\s*(\d+)/m.exec(configText);
  if (!m) throw new Error('no "port number" line in config');
  return parseInt(m[1], 10);
}

// ---- the test ---------------------------------------------------------

async function main() {
  if (!fs.existsSync(driverPath)) {
    console.error('driver not found: ' + driverPath);
    process.exit(2);
  }

  // A dedicated config so this test never races other suites/instances for
  // the debugger port; derived from config.test, not hand-duplicated, so it
  // never drifts from the real port layout.
  const baseConfig = fs.readFileSync(path.join(suiteDir, baseConfigRel), 'utf8');
  const dapConfig = baseConfig +
    `\ndebugger port : ${DEBUGGER_PORT}\ndebugger password : ${DAP_ESCAPE(DEBUGGER_PASSWORD)}\n` +
    `debugger tcp port : ${DEBUGGER_TCP_PORT}\n`;
  fs.writeFileSync(path.join(suiteDir, dapConfigRel), dapConfig);
  const telnet_port = telnetPort(dapConfig);

  console.log(`booting ${driverPath} ${dapConfigRel} (debugger port ${DEBUGGER_PORT}, telnet ${telnet_port})`);
  const driver = spawn(driverPath, [dapConfigRel], { cwd: suiteDir, stdio: ['ignore', 'pipe', 'pipe'] });
  let driverLog = '';
  driver.stdout.on('data', (d) => { driverLog += d; });
  driver.stderr.on('data', (d) => { driverLog += d; });
  const kill = () => { try { driver.kill('SIGKILL'); } catch (_) {} };
  const cleanupConfig = () => { try { fs.unlinkSync(path.join(suiteDir, dapConfigRel)); } catch (_) {} };
  process.on('exit', () => { kill(); cleanupConfig(); });

  const up = await waitFor(() => driverLog.includes('Initializations complete'), 60000);
  if (!up) {
    console.error('driver did not boot; log tail:\n' + driverLog.slice(-2000));
    process.exit(2);
  }
  check('debugger listener came up', driverLog.includes(`Debugger: listening on 127.0.0.1:${DEBUGGER_PORT}`));

  // 0. a browser-originated handshake (any Origin header) is refused before
  // the upgrade: otherwise any web page could attach under the default
  // loopback/no-password config.
  {
    const head = await rawUpgrade(DEBUGGER_PORT, 'dap', 'Origin: http://evil.example\r\n');
    check('a handshake from a web page (Origin header) is refused', !/HTTP\/1\.1 101/.test(head));
    check('the refusal is logged', await waitFor(() => driverLog.includes('Debugger: refused a connection from a web page'), 5000));
  }

  // 0b. an unauthenticated connection cannot keep the driver busy: past a
  // small number of messages without a successful attach it is closed.
  {
    const flood = new DapClient(await connectWS(DEBUGGER_PORT, 'dap'));
    const closed = new Promise((resolve) => {
      flood.ws.onClose = () => resolve(true);
      setTimeout(() => resolve(false), 5000);
    });
    for (let i = 0; i < 40; i++) flood.send('initialize', {});
    check('a client flooding requests without attaching is closed', await closed);
  }

  // 1. bad token is rejected, and the connection is actually closed (not
  // just told "no") -- this is the exact race tools/dap-smoke.js's driver
  // counterpart (src/debugger/transport_lws.cc) must get right: the reject
  // response must be flushed to the wire before the socket is torn down.
  {
    const bad = new DapClient(await connectWS(DEBUGGER_PORT, 'dap'));
    await bad.request('initialize', {});
    const resp = await bad.request('attach', { token: 'wrong-token' });
    check('bad attach token is rejected', resp.success === false);
    const closed = await new Promise((resolve) => {
      bad.ws.onClose = () => resolve(true);
      setTimeout(() => resolve(false), 5000);
    });
    check('rejected client connection is closed', closed);
    // A password can't be guessed at connection rate: a retry within a
    // second of a bad token is refused before the upgrade.
    const retry = await rawUpgrade(DEBUGGER_PORT, 'dap', '');
    check('a retry right after a bad token is refused', !/HTTP\/1\.1 101/.test(retry));
    await new Promise((r) => setTimeout(r, 1200));
  }

  // 2. real session
  const c = new DapClient(await connectWS(DEBUGGER_PORT, 'dap'));
  const init = await c.request('initialize', {});
  check('initialize succeeds with exception filter capabilities',
        init.success && Array.isArray(init.body && init.body.exceptionBreakpointFilters));
  const attach = await c.request('attach', { token: DEBUGGER_PASSWORD });
  check('attach with correct token succeeds', attach.success === true);
  await c.event('initialized');

  const bps = await c.request('setBreakpoints', {
    // Deliberately a ".c" path against a real ".lpc" file: pins the
    // extension-blind path matching documented in AGENTS.md.
    source: { path: '/single/master.c' },
    breakpoints: [{ line: BP_LINE }],
  });
  check('setBreakpoints verifies a real code line',
        bps.success && bps.body.breakpoints.length === 1 &&
        bps.body.breakpoints[0].verified === true && bps.body.breakpoints[0].line === BP_LINE,
        JSON.stringify(bps.body));

  await c.request('configurationDone', {});
  const threads = await c.request('threads', {});
  check('threads reports the single LPC thread',
        threads.success && threads.body.threads.length === 1 && threads.body.threads[0].id === 1);

  // 3. hit the breakpoint via a real player connection (master::connect()).
  const telnet = net.connect(telnet_port, '127.0.0.1');
  telnet.on('error', () => {});
  const stopped = await c.event('stopped', 15000).catch(() => null);
  check('breakpoint hit stops the VM',
        !!stopped && stopped.body.reason === 'breakpoint' &&
        JSON.stringify(stopped.body.hitBreakpointIds) === JSON.stringify([bps.body.breakpoints[0].id]));

  const st = await c.request('stackTrace', {});
  const top = st.body && st.body.stackFrames && st.body.stackFrames[0];
  check('stackTrace shows the stopped frame at the breakpoint line',
        !!top && top.line === BP_LINE && top.source.path === '/single/master.lpc',
        JSON.stringify(top));

  const scopes = await c.request('scopes', { frameId: 0 });
  const scopeNames = (scopes.body.scopes || []).map((s) => s.name);
  check('scopes include Arguments, Locals, and Object variables',
        ['Arguments', 'Locals', 'Object variables'].every((n) => scopeNames.includes(n)),
        JSON.stringify(scopeNames));

  const globalsScope = scopes.body.scopes.find((s) => s.name === 'Object variables');
  const globals = await c.request('variables', { variablesReference: globalsScope.variablesReference });
  const hasErrorVar = (globals.body.variables || []).find((v) => v.name === 'has_error');
  check('object variables include a known master.lpc global',
        !!hasErrorVar && hasErrorVar.type === 'int', JSON.stringify(hasErrorVar));

  // 3b. Locals scope: connect() declares `object login_ob; mixed err;` --
  // with "debugger port" set (as this config always has it), the compiler
  // captures real local names (DESIGN.md §9), so these must show as
  // "login_ob"/"err", never "local0"/"local1".
  const localsScope = scopes.body.scopes.find((s) => s.name === 'Locals');
  const localsBefore = await c.request('variables', { variablesReference: localsScope.variablesReference });
  const localNames = (localsBefore.body.variables || []).map((v) => v.name);
  check('Locals scope shows the compiler-captured real names',
        localNames.includes('login_ob') && localNames.includes('err'),
        JSON.stringify(localNames));

  // setVariable against a real stopped frame (the GTest suite can only
  // reach the object-global/array/mapping paths, not this one -- there's no
  // live csp/fp outside a real stopped VM). Restore `err` to falsy 0
  // afterward so connect()'s `if (err) destruct(this_object())` below --
  // this_object() being the MASTER object here -- never fires; the rest of
  // this script's telnet/continue checks depend on the master staying alive.
  const setVar = await c.request('setVariable', {
    variablesReference: localsScope.variablesReference, name: 'err', value: '"probed-by-dap-smoke"',
  });
  check('setVariable writes a real local by its captured name',
        setVar.success && setVar.body.value === '"probed-by-dap-smoke"', JSON.stringify(setVar));
  const localsAfterWrite = await c.request('variables', { variablesReference: localsScope.variablesReference });
  const errAfterWrite = (localsAfterWrite.body.variables || []).find((v) => v.name === 'err');
  check('the write is visible in a subsequent variables fetch',
        !!errAfterWrite && errAfterWrite.value === '"probed-by-dap-smoke"', JSON.stringify(errAfterWrite));

  const restoreVar = await c.request('setVariable', {
    variablesReference: localsScope.variablesReference, name: 'err', value: '0',
  });
  check('setVariable restores err to falsy 0 (also exercises a string->int type change)',
        restoreVar.success && restoreVar.body.value === '0', JSON.stringify(restoreVar));

  // 4. step, then continue -- the world must resume (telnet data flows).
  c.clearMsgs();
  await c.request('next', { threadId: 1 });
  const stepStopped = await c.event('stopped', 15000).catch(() => null);
  const st2 = stepStopped ? await c.request('stackTrace', {}) : null;
  check('step (next) advances to a later line in the same frame',
        !!stepStopped && stepStopped.body.reason === 'step' &&
        st2 && st2.body.stackFrames[0].line > BP_LINE,
        st2 && JSON.stringify(st2.body.stackFrames[0]));

  let telnetData = '';
  telnet.on('data', (d) => { telnetData += d.toString('latin1'); });
  await c.request('continue', { threadId: 1 });
  const resumed = await waitFor(() => telnetData.length > 0, 10000);
  check('continue resumes the world (telnet banner arrives)', resumed);

  // 5. introspection while RUNNING (no pause required).
  const sources = await c.request('loadedSources', {});
  check('loadedSources lists at least one program', sources.body.sources.length > 0);

  const objs = await c.request('fluffos_objects', { filter: 'master', count: 5 });
  check('fluffos_objects finds the loaded master object',
        objs.body.objects.some((o) => o.name === '/single/master'), JSON.stringify(objs.body));

  // The VS Code "LPC Objects" view (tools/vscode-lpc-debug/objects_view.js),
  // driven against this driver through a stub of the vscode classes it uses.
  {
    const { createObjectsView } = require('./vscode-lpc-debug/objects_view');
    class TreeItem { constructor(label, collapsibleState) { this.label = label; this.collapsibleState = collapsibleState; } }
    const fakeVscode = {
      EventEmitter: class { constructor() { this.event = () => {}; } fire() {} },
      TreeItem,
      TreeItemCollapsibleState: { None: 0, Collapsed: 1 },
      ThemeIcon: class { constructor(id) { this.id = id; } },
      Uri: { file: (f) => ({ fsPath: f }) },
    };
    const session = { customRequest: async (cmd, a) => (await c.request(cmd, a)).body };
    const view = createObjectsView(fakeVscode, { session: () => session, toLocal: (p) => '/local' + p });
    view.setFilter('single/master');
    const roots = await view.provider.getChildren();
    const master = roots.find((n) => n.name === '/single/master');
    check('the objects view lists filtered objects', !!master && master.item.collapsibleState === 1,
          JSON.stringify(roots.map((n) => n.item.label)));
    const kids = master ? await view.provider.getChildren(master) : [];
    const vars = kids.find((n) => String(n.item.label).startsWith('variables'));
    const varKids = vars ? await view.provider.getChildren(vars) : [];
    check('expanding an object shows its program (openable) and variables',
          kids.length >= 2 && kids[0].item.label === 'program /single/master.lpc' &&
          kids[0].item.command && kids[0].item.command.arguments[0].fsPath === '/local/single/master.lpc' &&
          varKids.some((v) => v.item.label === 'has_error'),
          JSON.stringify(kids.map((k) => k.item.label)));
    view.setFilter('');
    const all = await view.provider.getChildren();
    check('an unfiltered object list pages with a "more" node',
          all.length > 1 && (all[all.length - 1].kind === 'more' || all.length < 200),
          `${all.length} nodes`);
    view.dispose();
  }

  const files = await c.request('fluffos_files', { path: '/single' });
  check('fluffos_files lists testsuite/single', files.body.files.length > 0);

  const src = await c.request('source', { path: '/single/master.lpc' });
  check('source returns real file content',
        src.success && src.body.content.includes('object connect()'));

  // 5b. hitCondition: re-setBreakpoints on the same line (REPLACING the
  // unconditional breakpoint from step 3) with ">= 2" -- a fresh connection
  // is a fresh hit of the same bytecode address, so the first of two new
  // connections must NOT stop, only the second.
  c.clearMsgs();
  const hcBps = await c.request('setBreakpoints', {
    source: { path: '/single/master.c' },
    breakpoints: [{ line: BP_LINE, hitCondition: '>= 2' }],
  });
  check('setBreakpoints accepts a hitCondition and still verifies',
        hcBps.success && hcBps.body.breakpoints.length === 1 &&
        hcBps.body.breakpoints[0].verified === true, JSON.stringify(hcBps.body));

  const telnet2 = net.connect(telnet_port, '127.0.0.1');
  telnet2.on('error', () => {});
  const notStoppedYet = await c.event('stopped', 3000).catch(() => null);
  check('hitCondition ">= 2" does not stop on the first hit', notStoppedYet === null);

  const telnet3 = net.connect(telnet_port, '127.0.0.1');
  telnet3.on('error', () => {});
  const stoppedOnSecond = await c.event('stopped', 15000).catch(() => null);
  check('hitCondition ">= 2" stops on the second hit',
        !!stoppedOnSecond && stoppedOnSecond.body.reason === 'breakpoint' &&
        JSON.stringify(stoppedOnSecond.body.hitBreakpointIds) ===
          JSON.stringify([hcBps.body.breakpoints[0].id]),
        JSON.stringify(stoppedOnSecond));

  await c.request('continue', { threadId: 1 });

  // 5c. Stepping, exception stops and pausing a runaway loop, driven through
  // the first telnet session's `eval` command against
  // testsuite/clone/dap_fixture.lpc (lines found by their marker comments).
  const fixLines = fs.readFileSync(path.join(suiteDir, 'clone/dap_fixture.lpc'), 'utf8').split('\n');
  const fixLine = (marker) => {
    const i = fixLines.findIndex((l) => l.includes(marker));
    if (i < 0) throw new Error('dap-smoke: marker ' + marker + ' not in dap_fixture.lpc');
    return i + 1;
  };
  const fixturePath = '/clone/dap_fixture.lpc';
  {
    const topFrame = async () => {
      const t = await c.request('stackTrace', {});
      return (t.body && t.body.stackFrames && t.body.stackFrames[0]) || {};
    };

    // A breakpoint in a file nothing has loaded yet stays pending, then binds
    // (with a `breakpoint` changed event) when the program compiles.
    c.clearMsgs();
    const pend = await c.request('setBreakpoints', {
      source: { path: fixturePath }, breakpoints: [{ line: fixLine('DAP_CALLER_LINE') }],
    });
    check('a breakpoint in a not-yet-loaded file is pending (unverified)',
          pend.success && pend.body.breakpoints[0].verified === false, JSON.stringify(pend.body));
    telnet.write('eval return "/clone/dap_fixture"->caller()\r\n');
    const atCaller = await c.event('stopped', 15000).catch(() => null);
    const bound = c.msgs.find((m) => m.type === 'event' && m.event === 'breakpoint' &&
                                     m.body.breakpoint.id === pend.body.breakpoints[0].id &&
                                     m.body.breakpoint.verified === true);
    check('the pending breakpoint binds when its program loads', !!bound);
    const f1 = await topFrame();
    check('it stops at the caller line', !!atCaller && f1.line === fixLine('DAP_CALLER_LINE') &&
          String(f1.name).startsWith('caller ('), JSON.stringify(f1));

    c.clearMsgs();
    await c.request('stepIn', { threadId: 1 });
    await c.event('stopped', 10000).catch(() => null);
    const f2 = await topFrame();
    check('stepIn enters the callee', String(f2.name).startsWith('add ('), JSON.stringify(f2));

    c.clearMsgs();
    await c.request('stepOut', { threadId: 1 });
    await c.event('stopped', 10000).catch(() => null);
    const f3 = await topFrame();
    check('stepOut returns to the caller', String(f3.name).startsWith('caller ('), JSON.stringify(f3));

    let out = '';
    const onData = (d) => { out += d.toString('latin1'); };
    telnet.on('data', onData);
    await c.request('setBreakpoints', { source: { path: fixturePath }, breakpoints: [] });
    await c.request('continue', { threadId: 1 });
    check('the stepped call completes with the right result', await waitFor(() => out.includes('Result = 50'), 10000), out.slice(-200));

    // Expression evaluation in a stopped frame (DESIGN.md 18.5): arguments,
    // globals (private ones too), calls into the object, errors, hover, and
    // a write to an argument that the resumed code then uses.
    c.clearMsgs();
    await c.request('setBreakpoints', {
      source: { path: fixturePath }, breakpoints: [{ line: fixLine('DAP_STEP_INTO_TARGET') }],
    });
    out = '';
    telnet.write('eval return "/clone/dap_fixture"->caller()\r\n');
    const inAdd = await c.event('stopped', 15000).catch(() => null);
    const fe = await topFrame();
    check('stops in add() for evaluation', !!inAdd && String(fe.name).startsWith('add ('), JSON.stringify(fe));
    const ev = async (expression, context) =>
      c.request('evaluate', { expression, frameId: fe.id, context: context || 'watch' });
    const e1 = await ev('a + b');
    check('evaluate an expression over the arguments', e1.success && e1.body.result === '5', JSON.stringify(e1));
    const e2 = await ev('secret + stop + 1');
    check('evaluate reads object globals, private ones included',
          e2.success && e2.body.result === '8', JSON.stringify(e2));
    const e3 = await ev('query_parked_result() + 1');
    check("evaluate calls the object's own functions", e3.success && e3.body.result === '1', JSON.stringify(e3));
    const e4 = await ev('no_such_variable + 1');
    check('a compile error comes back as the message',
          !e4.success && /no_such_variable|[Uu]ndefined/.test(e4.message || ''), JSON.stringify(e4));
    const e5 = await ev('error("dap-smoke eval boom")');
    check('a runtime error comes back as the message',
          !e5.success && String(e5.message).includes('dap-smoke eval boom'), JSON.stringify(e5));
    const h1 = await ev('b', 'hover');
    check('hover shows a plain variable', h1.success && h1.body.result === '3', JSON.stringify(h1));
    const h2 = await ev('b + 1', 'hover');
    check('hover never evaluates an expression', !h2.success, JSON.stringify(h2));
    const e6 = await ev('a = 40', 'repl');
    check('an assignment in the console writes the argument', e6.success && e6.body.result === '40', JSON.stringify(e6));
    await c.request('setBreakpoints', { source: { path: fixturePath }, breakpoints: [] });
    await c.request('continue', { threadId: 1 });
    check('the resumed code uses the written value', await waitFor(() => out.includes('Result = 430'), 10000),
          out.slice(-200));

    // Conditional breakpoints and logpoints (DESIGN.md 18.5), evaluated in
    // the hitting frame.
    const target = fixLine('DAP_STEP_INTO_TARGET');
    const setBp = (bp) => c.request('setBreakpoints', { source: { path: fixturePath }, breakpoints: [bp] });
    const runCaller = async () => {
      out = '';
      c.clearMsgs();
      telnet.write('eval return "/clone/dap_fixture"->caller()\r\n');
    };
    await setBp({ line: target, condition: 'a == 99' });
    await runCaller();
    const noStop = await c.event('stopped', 3000).catch(() => null);
    check('a false condition does not stop', noStop === null && (await waitFor(() => out.includes('Result = 50'), 10000)),
          JSON.stringify(noStop && noStop.body));
    await setBp({ line: target, condition: 'a == 2 && b == 3' });
    await runCaller();
    const condStop = await c.event('stopped', 15000).catch(() => null);
    const fc = await topFrame();
    check('a true condition stops', !!condStop && condStop.body.reason === 'breakpoint' &&
          String(fc.name).startsWith('add ('), JSON.stringify(condStop && condStop.body));
    // Disassembly (DESIGN.md 18.6): the frame's instruction pointer, a window
    // around it, and an instruction-granularity step.
    {
      const ip = fc.instructionPointerReference;
      const dis = await c.request('disassemble', { memoryReference: ip || '0x0', instructionOffset: -4, instructionCount: 12 });
      const ins = (dis.body && dis.body.instructions) || [];
      const at = ins.findIndex((i) => i.address === ip);
      check('disassemble returns the requested window around the frame\'s pc',
            !!ip && dis.success && ins.length === 12 && at === 4 && ins[at].instruction.length > 0,
            JSON.stringify(ins.slice(Math.max(0, at - 1), at + 2)));
      const addrs = ins.map((i) => BigInt(i.address));
      check('instruction addresses are strictly increasing', addrs.every((a, i) => i === 0 || a > addrs[i - 1]));
      check('instructions carry their source line',
            ins.some((i) => i.location && i.location.path === fixturePath && i.line === target),
            JSON.stringify(ins.filter((i) => i.location)));
      const before = await c.request('disassemble', { memoryReference: ip || '0x0', instructionOffset: -100000, instructionCount: 3 });
      check('a window before the program is padded with invalid entries',
            before.success && before.body.instructions.length === 3 &&
            before.body.instructions.every((i) => i.presentationHint === 'invalid'));
      const bogus = await c.request('disassemble', { memoryReference: '0x7fff00000000', instructionCount: 1 });
      check('an unknown memory reference is refused', bogus.success === false);
      c.clearMsgs();
      await c.request('next', { threadId: 1, granularity: 'instruction' });
      const istop = await c.event('stopped', 10000).catch(() => null);
      const fi = await topFrame();
      check('an instruction step moves one opcode, not one line',
            !!istop && istop.body.reason === 'step' && fi.line === target &&
            BigInt(fi.instructionPointerReference) > BigInt(ip),
            `${ip} -> ${fi.instructionPointerReference} line ${fi.line}`);
    }
    await c.request('continue', { threadId: 1 });
    await waitFor(() => out.includes('Result = 50'), 10000);
    await setBp({ line: target, condition: 'no_such_thing > 1' });
    await runCaller();
    const badStop = await c.event('stopped', 15000).catch(() => null);
    check('a broken condition stops and says why',
          !!badStop && badStop.body.reason === 'exception' && String(badStop.body.text).includes('no_such_thing'),
          JSON.stringify(badStop && badStop.body));
    await c.request('continue', { threadId: 1 });
    await waitFor(() => out.includes('Result = 50'), 10000);
    await setBp({ line: target, logMessage: 'add({a}, {b})' });
    await runCaller();
    const logged = await waitFor(() => c.msgs.some((m) => m.type === 'event' && m.event === 'output' &&
                                                          m.body.output === 'add(2, 3)\n'), 10000);
    const logStop = c.msgs.find((m) => m.type === 'event' && m.event === 'stopped');
    check('a logpoint logs its interpolated message and does not stop', logged && !logStop,
          JSON.stringify(c.msgs.filter((m) => m.type === 'event').map((m) => [m.event, m.body && m.body.output])));
    await waitFor(() => out.includes('Result = 50'), 10000);
    await c.request('setBreakpoints', { source: { path: fixturePath }, breakpoints: [] });

    // Break on an uncaught LPC error.
    c.clearMsgs();
    await c.request('setExceptionBreakpoints', { filters: ['uncaught'] });
    telnet.write('eval "/clone/dap_fixture"->boom()\r\n');
    const exc = await c.event('stopped', 15000).catch(() => null);
    check('an uncaught error stops with reason "exception"', !!exc && exc.body.reason === 'exception',
          JSON.stringify(exc && exc.body));
    const info = await c.request('exceptionInfo', { threadId: 1 });
    check('exceptionInfo carries the error text',
          info.success && String(info.body.description).includes('dap-smoke boom'), JSON.stringify(info.body));
    await c.request('setExceptionBreakpoints', { filters: [] });
    await c.request('continue', { threadId: 1 });

    // Pause interrupts a runaway loop -- the case the main-loop pump alone can
    // never reach -- and a global written at that pause ends the loop.
    out = '';
    c.clearMsgs();
    telnet.write('eval return "/clone/dap_fixture"->spin()\r\n');
    await sleep(500);
    await c.request('pause', { threadId: 1 });
    const paused = await c.event('stopped', 10000).catch(() => null);
    const t = await c.request('stackTrace', {});
    const frames = (t.body && t.body.stackFrames) || [];
    const spinFrame = frames.find((f) => String(f.name).startsWith('spin ('));
    check('pause stops a runaway loop inside it', !!paused && paused.body.reason === 'pause' && !!spinFrame,
          JSON.stringify(frames.map((f) => f.name)));
    if (spinFrame) {
      const sc = await c.request('scopes', { frameId: spinFrame.id });
      const g = (sc.body.scopes || []).find((x) => x.name === 'Object variables');
      const w = await c.request('setVariable', { variablesReference: g.variablesReference, name: 'stop', value: '1' });
      check('setVariable on a global at a pause point', w.success, JSON.stringify(w));
    }
    await c.request('continue', { threadId: 1 });
    check('the loop ends once the global is set', await waitFor(() => /Result = [0-9]+/.test(out), 10000), out.slice(-200));

    // A function breakpoint stops on entry to the named function, wherever
    // it is called from (DESIGN.md 18.3).
    c.clearMsgs();
    const fbp = await c.request('setFunctionBreakpoints', { breakpoints: [{ name: 'add' }] });
    check('setFunctionBreakpoints binds a loaded function',
          fbp.success && fbp.body.breakpoints[0].verified === true, JSON.stringify(fbp.body));
    out = '';
    telnet.write('eval return "/clone/dap_fixture"->caller()\r\n');
    const atFn = await c.event('stopped', 15000).catch(() => null);
    const ff = await topFrame();
    check('a function breakpoint stops on entry, reason "function breakpoint"',
          !!atFn && atFn.body.reason === 'function breakpoint' && String(ff.name).startsWith('add ('),
          JSON.stringify(atFn && atFn.body) + ' ' + JSON.stringify(ff));
    await c.request('setFunctionBreakpoints', { breakpoints: [] });
    await c.request('continue', { threadId: 1 });
    check('the call completes after it', await waitFor(() => out.includes('Result = 50'), 10000), out.slice(-200));

    // `next` over an `await` stops where THIS async body resumes (the line
    // after the await), not in the caller that got the promise meanwhile.
    c.clearMsgs();
    await c.request('setBreakpoints', {
      source: { path: fixturePath }, breakpoints: [{ line: fixLine('DAP_AWAIT_LINE') }],
    });
    telnet.write('eval return "/clone/dap_fixture"->waiter()\r\n');
    const atAwait = await c.event('stopped', 15000).catch(() => null);
    const fa = await topFrame();
    check('stops on the await line', !!atAwait && fa.line === fixLine('DAP_AWAIT_LINE') &&
          String(fa.name).startsWith('waiter ('), JSON.stringify(fa));
    await c.request('setBreakpoints', { source: { path: fixturePath }, breakpoints: [] });
    c.clearMsgs();
    await c.request('next', { threadId: 1 });
    const afterAwait = await c.event('stopped', 15000).catch(() => null);
    const fb = await topFrame();
    check('next over an await stops after it, in the same async body',
          !!afterAwait && afterAwait.body.reason === 'step' &&
          String(fb.name).startsWith('waiter (') && fb.line === fixLine('DAP_AFTER_AWAIT_LINE'),
          JSON.stringify(fb));
    await c.request('continue', { threadId: 1 });

    // A parked async function is a thread of its own (DESIGN.md 18.4): its
    // saved frame is its stack, its saved arguments and locals its scopes,
    // and a write to one takes effect when it resumes.
    out = '';
    telnet.write('eval "/clone/dap_fixture"->make_gate()\r\n');
    await waitFor(() => out.includes('Result'), 10000);
    telnet.write('eval "/clone/dap_fixture"->parked_waiter(21)\r\n');
    await sleep(500);
    c.clearMsgs();
    await c.request('pause', { threadId: 1 });
    telnet.write('eval return 1\r\n');
    await c.event('stopped', 10000).catch(() => null);
    const thr = await c.request('threads', {});
    const ct = (thr.body.threads || []).find((t) => String(t.name).startsWith('async parked_waiter()'));
    check('a parked async function is listed as a thread', !!ct, JSON.stringify(thr.body));
    if (ct) {
      const cs = await c.request('stackTrace', { threadId: ct.id });
      const cf = (cs.body.stackFrames || [])[0] || {};
      check("its stack is the parked frame, at the await", cf.line === fixLine('DAP_PARKED_LINE'),
            JSON.stringify(cs.body));
      const sc = await c.request('scopes', { frameId: cf.id });
      const byName = {};
      for (const scope of sc.body.scopes || []) {
        const v = await c.request('variables', { variablesReference: scope.variablesReference });
        for (const x of v.body.variables || []) byName[x.name] = x.value;
      }
      check('its saved argument and local are shown by name',
            byName.seed === '21' && byName.doubled === '42', JSON.stringify(byName));
      const lsc = (sc.body.scopes || []).find((x) => x.name === 'Locals');
      const w = await c.request('setVariable', { variablesReference: lsc.variablesReference, name: 'doubled', value: '99' });
      check('setVariable writes the parked frame', w.success, JSON.stringify(w));
    }
    await c.request('continue', { threadId: 1 });
    out = '';
    telnet.write('eval "/clone/dap_fixture"->open_gate()\r\n');
    await sleep(500);
    telnet.write('eval return "/clone/dap_fixture"->query_parked_result()\r\n');
    check('the write took effect when it resumed', await waitFor(() => out.includes('Result = 99'), 10000),
          out.slice(-200));
    telnet.removeListener('data', onData);
  }

  // 6. disconnect-while-stopped safety net: arm a pause, let it stop, then
  // kill the client's raw socket (no `disconnect` request) -- the driver
  // must notice via LWS_CALLBACK_CLOSED and resume on its own.
  c.clearMsgs();
  await c.request('pause', { threadId: 1 });
  telnet.write('look\r\n');
  const pausedEvt = await c.event('stopped', 10000).catch(() => null);
  check('pause stops the VM', !!pausedEvt);
  c.ws.close();
  await sleep(1000);
  const afterKillLog = driverLog.includes('Debugger: client connection closed.');
  check('driver notices the killed client', afterKillLog);
  // A fresh session must be able to attach and run a command -- proof the
  // world actually un-froze rather than staying stopped forever.
  const c2 = new DapClient(await connectWS(DEBUGGER_PORT, 'dap'));
  await c2.request('initialize', {});
  await c2.request('attach', { token: DEBUGGER_PASSWORD });
  await c2.request('setBreakpoints', { source: { path: '/single/master.c' }, breakpoints: [] });
  const stillAlive = await waitFor(() => driverLog.includes('Initializations complete'), 2000);
  check('mud is not frozen after client death', stillAlive);
  // 7. the raw-TCP transport ('debugger tcp port'), and the single-client
  // rule spanning both transports (c2 is still attached over websocket).
  {
    const busy = await rawExchange(DEBUGGER_TCP_PORT, 'Content-Length: 2\r\n\r\n{}');
    check('a TCP client is refused while a websocket client is attached', busy.closed && busy.got === '');
  }
  await c2.request('disconnect', {});
  c2.ws.close();
  await sleep(500);
  {
    // What a web page's cross-origin fetch() to the port looks like: refused
    // on the request line, before any body is read.
    const post = await rawExchange(DEBUGGER_TCP_PORT,
      'POST / HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n\r\n{}');
    check('an HTTP request to the TCP port is closed unanswered', post.closed && post.got === '', JSON.stringify(post));
    const t = new DapClient(await connectTCP(DEBUGGER_TCP_PORT));
    const tinit = await t.request('initialize', {});
    check('initialize over TCP', tinit.success === true);
    const tattach = await t.request('attach', { token: DEBUGGER_PASSWORD });
    check('attach over TCP', tattach.success === true);
    await t.request('setBreakpoints', { source: { path: fixturePath }, breakpoints: [{ line: fixLine('DAP_STEP_INTO_TARGET') }] });
    t.clearMsgs();
    telnet.write('eval return "/clone/dap_fixture"->caller()\r\n');
    const tstop = await t.event('stopped', 15000).catch(() => null);
    check('a breakpoint stops over TCP', !!tstop && tstop.body.reason === 'breakpoint');
    const tst = await t.request('stackTrace', { threadId: 1 });
    check('stackTrace over TCP', tst.success && String(tst.body.stackFrames[0].name).startsWith('add ('));
    await t.request('setBreakpoints', { source: { path: fixturePath }, breakpoints: [] });
    await t.request('continue', { threadId: 1 });
    await t.request('disconnect', {});
    t.ws.close();
  }

  kill();
  await waitFor(() => driver.exitCode !== null || driver.signalCode !== null, 10000);

  // 8. 'debugger tls': a second boot serving the websocket port as wss://.
  {
    const tlsConfig = baseConfig + `\ndebugger port : ${DEBUGGER_TLS_PORT}\n` +
      `debugger password : ${DAP_ESCAPE(DEBUGGER_PASSWORD)}\n` +
      'debugger tls : cert=etc/cert.pem key=etc/key.pem\n';
    fs.writeFileSync(path.join(suiteDir, dapConfigRel), tlsConfig);
    const d2 = spawn(driverPath, [dapConfigRel], { cwd: suiteDir, stdio: ['ignore', 'pipe', 'pipe'] });
    let log2 = '';
    d2.stdout.on('data', (d) => { log2 += d; });
    d2.stderr.on('data', (d) => { log2 += d; });
    process.on('exit', () => { try { d2.kill('SIGKILL'); } catch (_) {} });
    const up2 = await waitFor(() => log2.includes('Initializations complete'), 60000);
    check('the TLS listener came up',
          up2 && log2.includes(`Debugger: listening on 127.0.0.1:${DEBUGGER_TLS_PORT} (DAP over TLS websocket`),
          log2.split('\n').filter((l) => l.includes('Debugger')).join(' | '));
    const w = new DapClient(await connectWSS(DEBUGGER_TLS_PORT, 'dap'));
    const winit = await w.request('initialize', {});
    const wattach = await w.request('attach', { token: DEBUGGER_PASSWORD });
    check('initialize and attach over wss://', winit.success === true && wattach.success === true);
    await w.request('disconnect', {});
    w.ws.close();
    try { d2.kill('SIGKILL'); } catch (_) {}
  }

  cleanupConfig();
  const failed = results.filter((r) => !r.ok);
  console.log(`\n${results.length - failed.length}/${results.length} debugger smoke checks passed`);
  process.exit(failed.length ? 1 : 0);
}

function DAP_ESCAPE(s) {
  // rc.cc config lines are simple "key : value" pairs read to end-of-line;
  // the test password never contains a newline, so no escaping is needed --
  // named defensively so a future password value change fails loudly here
  // instead of silently corrupting the config file.
  if (/[\r\n]/.test(s)) throw new Error('DEBUGGER_PASSWORD must not contain newlines');
  return s;
}

const watchdog = setTimeout(() => {
  console.error('dap-smoke: global timeout');
  process.exit(2);
}, 240000);
watchdog.unref();

main().catch((e) => {
  console.error('dap-smoke error:', e);
  process.exit(2);
});
