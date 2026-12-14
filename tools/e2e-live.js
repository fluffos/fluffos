#!/usr/bin/env node
// e2e-live.js -- end-to-end checks that need a LIVE driver event loop.
//
//   node tools/e2e-live.js [driver] [testsuite-dir]
//
// The LPC suite runs inside master::flag(), where nothing is serviced: no
// network events, no async completions. Two fixes could therefore only be
// proven here, by booting the driver normally, driving it over the plain
// websocket port with `eval`, and talking to it from outside:
//
//   utf8_split_reads  (#1422)  a multi-byte UTF-8 character split across TCP
//                              reads reaches a text-mode STREAM socket's read
//                              callback intact, not as U+FFFD fragments.
//   async_nested_callbacks (#1421)  async_read callbacks that queue further
//                              async_reads must not freeze the main thread
//                              (finished_reqs_lock held across LPC).
//   remove_charmode_linemode   remove_charmode() tells a telnet client to
//                              leave character mode (IAC WONT SGA after the
//                              IAC WILL SGA get_char() sent), not just clears
//                              the driver's flag.
//
// Registered with ctest as `e2e-live` (label `e2e`), so the CI unit-test step
// (`ctest -LE testsuite`) runs it. Needs only node.

'use strict';

const net = require('net');
const crypto = require('crypto');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { spawn } = require('child_process');

const repoRoot = path.resolve(__dirname, '..');
const driverPath = path.resolve(process.argv[2] || path.join(repoRoot, 'build/src/driver'));
const suiteDir = path.resolve(process.argv[3] || path.join(repoRoot, 'testsuite'));
const configRel = 'etc/config.test';

function plainWsPort() {
  const conf = fs.readFileSync(path.join(suiteDir, configRel), 'utf8');
  const m = conf.match(/^external_port_\d+\s*:\s*websocket\s+(\d+)/m);
  if (!m) throw new Error('config.test needs a plain websocket port');
  return parseInt(m[1], 10);
}

function sendTextFrame(sock, text) {
  const payload = Buffer.from(text);
  const mask = crypto.randomBytes(4);
  let head;
  if (payload.length < 126) {
    head = Buffer.from([0x81, 0x80 | payload.length]);
  } else {
    head = Buffer.alloc(4);
    head[0] = 0x81;
    head[1] = 0x80 | 126;
    head.writeUInt16BE(payload.length, 2);
  }
  const masked = Buffer.from(payload);
  for (let i = 0; i < masked.length; i++) masked[i] ^= mask[i & 3];
  sock.write(Buffer.concat([head, mask, masked]));
}

// Run `eval <code>` on a fresh websocket login; resolve with everything the
// driver wrote once `marker` shows up (a frozen driver never answers).
function evalWs(port, code, marker, timeoutMs) {
  return new Promise((resolve, reject) => {
    const key = crypto.randomBytes(16).toString('base64');
    const sock = net.connect(port, '127.0.0.1');
    let buf = Buffer.alloc(0);
    let up = false;
    const to = setTimeout(() => {
      sock.destroy();
      reject(new Error('eval timed out waiting for ' + marker + '; got ' +
                       JSON.stringify(buf.toString('utf8').slice(-200))));
    }, timeoutMs);
    sock.on('error', (e) => { clearTimeout(to); reject(e); });
    sock.on('connect', () => {
      sock.write(
        `GET / HTTP/1.1\r\nHost: 127.0.0.1:${port}\r\nUpgrade: websocket\r\n` +
        'Connection: Upgrade\r\nSec-WebSocket-Key: ' + key + '\r\n' +
        'Sec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: telnet\r\n\r\n');
    });
    sock.on('data', (d) => {
      buf = Buffer.concat([buf, d]);
      if (!up) {
        const i = buf.indexOf('\r\n\r\n');
        if (i < 0) return;
        const head = buf.slice(0, i).toString('latin1');
        if (!/HTTP\/1\.1 101/.test(head)) {
          clearTimeout(to);
          sock.destroy();
          return reject(new Error('upgrade refused: ' + head.slice(0, 200)));
        }
        up = true;
        buf = buf.slice(i + 4);
        sendTextFrame(sock, code + '\r\n');
      }
      const text = buf.toString('utf8');
      if (up && text.includes(marker)) {
        clearTimeout(to);
        sock.destroy();
        resolve(text);
      }
    });
  });
}

function freePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.on('error', reject);
    srv.listen(0, '127.0.0.1', () => {
      const { port } = srv.address();
      srv.close(() => resolve(port));
    });
  });
}

function freePorts(count) {
  const servers = [];
  const ports = [];
  return new Promise((resolve, reject) => {
    const closeAll = () => {
      let left = servers.length;
      if (left === 0) return resolve(ports);
      for (const s of servers) {
        try {
          s.close(() => { if (--left === 0) resolve(ports); });
        } catch (_) {
          if (--left === 0) resolve(ports);
        }
      }
    };
    const next = () => {
      if (ports.length === count) return closeAll();
      const srv = net.createServer();
      servers.push(srv);
      srv.on('error', (err) => {
        for (const s of servers) { try { s.close(); } catch (_) {} }
        reject(err);
      });
      srv.listen(0, '127.0.0.1', () => {
        ports.push(srv.address().port);
        next();
      });
    };
    next();
  });
}

async function writeChunked(conn, data, chunkSize = 65536) {
  const buf = Buffer.isBuffer(data) ? data : Buffer.from(data, 'utf8');
  for (let off = 0; off < buf.length; off += chunkSize) {
    const slice = buf.subarray(off, Math.min(off + chunkSize, buf.length));
    if (!conn.sock.write(slice)) {
      await new Promise((resolve, reject) => {
        const cleanup = () => {
          conn.sock.removeListener('drain', onDrain);
          conn.sock.removeListener('error', onErr);
          conn.sock.removeListener('close', onClose);
        };
        const onDrain = () => { cleanup(); resolve(); };
        const onErr = (err) => { cleanup(); reject(err); };
        const onClose = () => { cleanup(); resolve(); };
        conn.sock.on('drain', onDrain);
        conn.sock.on('error', onErr);
        conn.sock.on('close', onClose);
      });
    }
  }
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const tempPaths = new Set();
const extraDrivers = new Set();

function writeTempMudlibFile(relPath, content) {
  const full = path.join(suiteDir, relPath);
  fs.writeFileSync(full, content, 'utf8');
  tempPaths.add(full);
  return full;
}

function removeTempFile(full) {
  tempPaths.delete(full);
  try { fs.rmSync(full, { force: true }); } catch (_) {}
}

async function waitFor(pred, timeoutMs, label) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (pred()) return;
    await sleep(20);
  }
  throw new Error('timed out waiting for ' + (label || 'condition'));
}

function connectTcp(port) {
  return new Promise((resolve, reject) => {
    const sock = net.connect(port, '127.0.0.1');
    sock.setNoDelay(true);
    const st = {
      sock,
      buf: Buffer.alloc(0),
      clear() { this.buf = Buffer.alloc(0); },
      write(d) { sock.write(d); },
      destroy() { sock.destroy(); },
    };
    const to = setTimeout(() => { sock.destroy(); reject(new Error(`TCP connect timeout ${port}`)); }, 15000);
    sock.on('error', (e) => { clearTimeout(to); reject(e); });
    sock.on('data', (d) => { st.buf = Buffer.concat([st.buf, d]); });
    sock.on('connect', () => { clearTimeout(to); resolve(st); });
  });
}

async function spawnDriverWithOverrides(overrides) {
  const baseConf = fs.readFileSync(path.join(suiteDir, configRel), 'utf8');
  const lines = baseConf.split(/\r?\n/).filter((l) => {
    if (/^\s*(port number|external_port_\d+|external_port_\d+_tls)\s*:/.test(l)) return false;
    for (const k of Object.keys(overrides)) {
      if (new RegExp('^\\s*' + k.replace(/[.*+?^${}()|[\]\\]/g, '\\$&') + '\\s*:').test(l)) {
        return false;
      }
    }
    return true;
  });
  for (const [k, v] of Object.entries(overrides)) {
    lines.push(`${k} : ${v}`);
  }
  const cfgPath = path.join(
    os.tmpdir(), `fluffos_e2e_${process.pid}_${Date.now()}_${Math.random().toString(16).slice(2)}.cfg`);
  fs.writeFileSync(cfgPath, lines.join('\n') + '\n', 'utf8');
  tempPaths.add(cfgPath);
  const proc = spawn(driverPath, [cfgPath], {
    cwd: suiteDir, stdio: ['ignore', 'pipe', 'pipe'],
  });
  extraDrivers.add(proc);
  let dlog = '';
  let exited = false;
  let exitInfo = '';
  proc.stdout.on('data', (d) => { dlog += d; });
  proc.stderr.on('data', (d) => { dlog += d; });
  proc.once('exit', (code, sig) => {
    exited = true;
    exitInfo = `code=${code} sig=${sig}`;
  });
  await waitFor(() => {
    if (exited) {
      throw new Error('secondary driver exited early (' + exitInfo + '):\n' + dlog.slice(-500));
    }
    return dlog.includes('Initializations complete');
  }, 60000, 'secondary driver boot');
  return {
    stop() {
      extraDrivers.delete(proc);
      try { proc.kill('SIGKILL'); } catch (_) {}
      removeTempFile(cfgPath);
    },
  };
}

// Send `chunks` one TCP segment at a time and collect the echo until it is
// as long as what was sent (or the wait expires).
function echoRoundTrip(port, chunks, gapMs, waitMs) {
  return new Promise((resolve, reject) => {
    const sent = Buffer.concat(chunks);
    const sock = net.connect(port, '127.0.0.1');
    sock.setNoDelay(true);
    let got = Buffer.alloc(0);
    const finish = () => { clearTimeout(to); sock.destroy(); resolve({ sent, got }); };
    const to = setTimeout(finish, waitMs);
    sock.on('error', (e) => { clearTimeout(to); reject(e); });
    sock.on('data', (d) => {
      got = Buffer.concat([got, d]);
      if (got.length >= sent.length) finish();
    });
    sock.on('connect', async () => {
      for (const c of chunks) {
        sock.write(c);
        await sleep(gapMs);
      }
    });
  });
}

const results = [];
function record(name, ok, detail) {
  results.push(ok);
  if (ok) {
    console.log(`[       OK ] e2e-live.${name}`);
  } else {
    console.log(`[  FAILED  ] e2e-live.${name} -- ${detail}`);
  }
}

async function testUtf8SplitReads(wsPort) {
  const name = 'utf8_split_reads';
  console.log(`[ RUN      ] e2e-live.${name}`);
  const echoPort = await freePort();
  const out = await evalWs(
    wsPort,
    `eval object o = new("/clone/e2e_utf8_echo"); write("|STARTED=" + o->start(${echoPort}) + "|"); return 0`,
    '|STARTED=', 15000);
  if (out.includes('|STARTED=-999|')) {
    console.log(`[  SKIPPED ] e2e-live.${name} -- driver built without PACKAGE_SOCKETS`);
    return record(name, true);
  }
  if (!out.includes('|STARTED=1|')) {
    return record(name, false, 'echo server did not start: ' + JSON.stringify(out.slice(-200)));
  }

  const B = (...bytes) => Buffer.from(bytes);
  const cases = [
    ['ascii passthrough', [Buffer.from('hello\n')]],
    ['3-byte char split 2+1', [Buffer.from('ab'), B(0xe4, 0xbd), B(0xa0), Buffer.from('cd')]],
    ['two CJK chars split mid-sequence', [B(0xe4, 0xbd), B(0xa0, 0xe5, 0xa5), B(0xbd)]],
    ['4-byte emoji one byte per write',
      [Buffer.from('x'), B(0xf0), B(0x9f), B(0x98), B(0x80), Buffer.from('y')]],
  ];
  for (const [label, chunks] of cases) {
    const { sent, got } = await echoRoundTrip(echoPort, chunks, 150, 6000);
    if (!got.equals(sent)) {
      return record(name, false,
        `${label}: sent ${sent.toString('hex')} but LPC echoed ${got.toString('hex')}`);
    }
  }
  record(name, true);
}

async function testAsyncNestedCallbacks(wsPort) {
  const name = 'async_nested_callbacks';
  console.log(`[ RUN      ] e2e-live.${name}`);
  const total = 6000;
  const out = await evalWs(
    wsPort,
    `eval object o = load_object("/clone/e2e_async_nested"); o->start(8, ${total}); write("|QUEUED|"); return 0`,
    '|QUEUED|', 15000).catch((e) => {
    throw new Error('driver stopped answering after nested async_reads were queued ' +
                    '(main-thread deadlock in check_reqs?): ' + e.message.slice(0, 120));
  });
  if (!out.includes('|QUEUED|')) return record(name, false, 'could not queue');

  // Each poll is itself an eval on the main thread: a frozen loop never
  // answers, so evalWs's timeout is the deadlock detector.
  const deadline = Date.now() + 60000;
  let status = '';
  for (;;) {
    const t = await evalWs(
      wsPort,
      'eval write(load_object("/clone/e2e_async_nested")->status()); return 0',
      'BAD=', 15000).catch((e) => { throw new Error('driver stopped answering (deadlock?): ' + e.message); });
    const m = t.match(/\|DONE=(\d+)\/(\d+) BAD=(\d+)\|/);
    if (m) {
      status = m[0];
      if (parseInt(m[3], 10) !== 0) {
        return record(name, false, 'async_read callback got a non-string result: ' + status);
      }
      if (parseInt(m[1], 10) >= total) break;
    }
    if (Date.now() > deadline) {
      return record(name, false, 'chains did not finish: ' + status);
    }
    await sleep(200);
  }
  record(name, true);
}

// Telnet (the default `port number`): run `eval <code>` on a fresh login and
// resolve with the raw bytes received, so telnet negotiation is visible.
// Answers the driver's IAC WILL SGA with IAC DO SGA, as a real client does:
// libtelnet follows RFC 1143, so a change of mind (WONT) made while the WILL
// is still unanswered is only sent once the answer arrives. Resolves once
// `until(buf)` holds, or with what arrived when `settleMs` pass after the
// marker.
function evalTelnet(port, code, marker, until, settleMs, timeoutMs) {
  return new Promise((resolve, reject) => {
    const sock = net.connect(port, '127.0.0.1');
    let buf = Buffer.alloc(0);
    let sent = false;
    let answered = false;
    let settle = null;
    const willSga = Buffer.from([0xff, 0xfb, 0x03]);
    const finish = () => {
      clearTimeout(timer);
      if (settle) clearTimeout(settle);
      sock.destroy();
      resolve(buf);
    };
    const timer = setTimeout(() => {
      sock.destroy();
      reject(new Error('telnet eval timed out waiting for ' + marker));
    }, timeoutMs);
    sock.on('data', (d) => {
      buf = Buffer.concat([buf, d]);
      if (!sent) {
        sent = true;
        setTimeout(() => sock.write('eval ' + code + '\r\n'), 300);
      }
      if (!answered && buf.includes('|MARK|') && buf.includes(willSga)) {
        answered = true;
        sock.write(Buffer.from([0xff, 0xfd, 0x03]));  // IAC DO SGA
      }
      if (buf.includes(marker)) {
        if (until(buf)) {
          finish();
        } else if (!settle) {
          settle = setTimeout(finish, settleMs);
        }
      }
    });
    sock.on('error', (e) => { clearTimeout(timer); reject(e); });
  });
}

function telnetPort() {
  const conf = fs.readFileSync(path.join(suiteDir, configRel), 'utf8');
  const m = conf.match(/^port number\s*:\s*(\d+)/m);
  if (!m) throw new Error('config.test needs a telnet `port number`');
  return parseInt(m[1], 10);
}

async function testRemoveCharmodeLinemode() {
  const name = 'remove_charmode_linemode';
  const willSga = Buffer.from([0xff, 0xfb, 0x03]);
  const wontSga = Buffer.from([0xff, 0xfc, 0x03]);
  const out = await evalTelnet(
      telnetPort(),
      // remove_charmode() runs a second later, once the client has answered
      // get_char()'s WILL SGA -- as with a real client. (Called in the same
      // eval, the client's late DO SGA made the driver answer WONT on its
      // own and hid the bug.)
      'get_char("cb"); write("|MARK|"); ' +
          'call_out((: remove_charmode($1), tell_object($1, "|DONE|") :), 1, this_player()); return 0',
      '|DONE|', (b) => b.subarray(b.indexOf('|MARK|')).includes(wontSga), 2000, 15000);
  const mark = out.indexOf('|MARK|');
  if (mark < 0 || !out.subarray(0, mark).includes(willSga)) {
    return record(name, false, 'get_char() did not enter character mode (no IAC WILL SGA)');
  }
  if (!out.subarray(mark).includes(wontSga)) {
    return record(name, false, 'remove_charmode() left the client in character mode (no IAC WONT SGA)');
  }
  record(name, true);
}

async function testCommInputCharmodeNoEcho(wsPort, tPort) {
  const name = 'comm_input';
  console.log(`[ RUN      ] e2e-live.${name}`);
  const IAC = 0xff, WILL = 0xfb, WONT = 0xfc, DO = 0xfd, DONT = 0xfe;
  const ECHO = 1, SGA = 3;
  const B = (...a) => Buffer.from(a);

  const probeRel = 'data/e2e_comm_input.lpc';
  const probeFile = writeTempMudlibFile(probeRel, [
    'string *got = ({});',
    'void cb(string s, string tag) { got += ({ tag + ":" + s }); }',
    'void arm_daemon(string tag) { get_char("cb", 0, tag); }',
    'void arm_noecho(int flag, string tag) { input_to("cb", flag, tag); }',
    'void arm_get_char_noecho(string tag) { get_char("cb", 1, tag); }',
    'void self_get_char() { get_char("cb", 0, "exec"); }',
    'string query_got() { return implode(got, ","); }',
    '',
  ].join('\n'));

  const t1 = await connectTcp(tPort);
  const t2 = await connectTcp(tPort);
  try {
    await waitFor(() => t1.buf.includes('> '), 15000, 't1 banner');
    await waitFor(() => t2.buf.includes('> '), 15000, 't2 banner');
    await sleep(50);

    // 1. Non-interactive daemon get_char() must leave charmode on keystroke delivery.
    t1.clear();
    t1.write('eval load_object("/data/e2e_comm_input")->arm_daemon("d1"); write("|D1|"); return 0\r\n');
    await waitFor(() => t1.buf.includes('|D1|') && t1.buf.includes(B(IAC, WILL, SGA)), 10000, 'D1 WILL SGA');
    t1.write(B(IAC, DO, SGA));
    await sleep(50);
    t1.clear();
    t1.write('x');
    await waitFor(() => t1.buf.includes(B(IAC, WONT, SGA)), 5000, 'daemon get_char WONT SGA');
    t1.write(B(IAC, DONT, SGA));
    await sleep(30);

    // 2. Destructed get_char() owner must still leave charmode on keystroke delivery.
    t1.clear();
    t1.write(
      'eval object c = new("/data/e2e_comm_input"); c->arm_daemon("destr"); destruct(c); write("|CD|"); return 0\r\n');
    await waitFor(() => t1.buf.includes('|CD|') && t1.buf.includes(B(IAC, WILL, SGA)), 10000, 'CD WILL SGA');
    t1.write(B(IAC, DO, SGA));
    await sleep(50);
    t1.clear();
    t1.write('y');
    await waitFor(() => t1.buf.includes(B(IAC, WONT, SGA)), 5000, 'destructed owner WONT SGA');
    t1.write(B(IAC, DONT, SGA));
    await sleep(30);

    // 3. NOECHO persists across '!' escape until consumed; flag 3 (NOECHO|NOESC) passes '!who'.
    t1.clear();
    t1.write('eval load_object("/data/e2e_comm_input")->arm_noecho(1, "ne1"); write("|NE1|"); return 0\r\n');
    await waitFor(() => t1.buf.includes('|NE1|') && t1.buf.includes(B(IAC, WILL, ECHO)), 10000, 'NE1 WILL ECHO');
    t1.write(B(IAC, DO, ECHO));
    await sleep(50);
    t1.clear();
    t1.write('!who\r\n');
    await sleep(100);
    if (t1.buf.includes(B(IAC, WONT, ECHO))) {
      return record(name, false, 'NOECHO restored early on ! escape');
    }
    t1.clear();
    t1.write('secret\r\n');
    await waitFor(() => t1.buf.includes(B(IAC, WONT, ECHO)), 5000, 'NE1 WONT ECHO');
    t1.write(B(IAC, DONT, ECHO));
    await sleep(30);

    t1.clear();
    t1.write('eval load_object("/data/e2e_comm_input")->arm_noecho(3, "ne3"); write("|NE3|"); return 0\r\n');
    await waitFor(() => t1.buf.includes('|NE3|') && t1.buf.includes(B(IAC, WILL, ECHO)), 10000, 'NE3 WILL ECHO');
    t1.write(B(IAC, DO, ECHO));
    await sleep(50);
    t1.clear();
    t1.write('!who\r\n');
    await waitFor(() => t1.buf.includes(B(IAC, WONT, ECHO)), 5000, 'NE3 WONT ECHO');
    t1.write(B(IAC, DONT, ECHO));
    await sleep(30);

    const got1 = await evalWs(
      wsPort,
      'eval write("|GOT=" + load_object("/data/e2e_comm_input")->query_got() + "|"); return 0',
      '|GOT=', 15000);
    if (!got1.includes('ne1:secret,ne3:!who|')) {
      return record(name, false, 'NOECHO/NOESC mismatch: ' + got1.slice(-200));
    }

    // 4. get_char(1) + remove_get_char() frees input_to and sends WONT ECHO + WONT SGA.
    t1.clear();
    t1.write('eval load_object("/data/e2e_comm_input")->arm_get_char_noecho("rgc"); write("|RGC|"); return 0\r\n');
    await waitFor(
      () => t1.buf.includes('|RGC|') && t1.buf.includes(B(IAC, WILL, ECHO)) && t1.buf.includes(B(IAC, WILL, SGA)),
      10000, 'RGC WILL ECHO + WILL SGA');
    t1.write(B(IAC, DO, ECHO, IAC, DO, SGA));
    await sleep(50);
    t1.clear();
    const rgcOut = await evalWs(
      wsPort,
      'eval int hit = 0; foreach (object u in users()) if (in_input(u)) { hit = remove_get_char(u); hit += 10 * in_input(u); } write(sprintf("|RGC_RES=%d|", hit)); return 0',
      '|RGC_RES=', 15000);
    if (!rgcOut.includes('|RGC_RES=1|')) {
      return record(name, false, 'remove_get_char failed: ' + rgcOut.slice(-200));
    }
    await waitFor(
      () => t1.buf.includes(B(IAC, WONT, ECHO)) && t1.buf.includes(B(IAC, WONT, SGA)),
      5000, 'remove_get_char WONT ECHO + WONT SGA');

    // 5. get_char() armed by interactive t2 whose object is then exec()'d onto another body.
    t2.clear();
    t2.write(
      'eval get_char("catch_tell"); object n = new("/data/e2e_comm_input"); exec(n, this_player()); write("|EX|"); return 0\r\n');
    await waitFor(() => t2.buf.includes('|EX|') && t2.buf.includes(B(IAC, WILL, SGA)), 10000, 'EX WILL SGA');
    t2.write(B(IAC, DO, SGA));
    await sleep(50);
    t2.clear();
    t2.write('z');
    await waitFor(() => t2.buf.includes(B(IAC, WONT, SGA)), 5000, 'exec()d target WONT SGA');

    record(name, true);
  } finally {
    t1.destroy();
    t2.destroy();
    await evalWs(
      wsPort,
      'eval object p = find_object("/data/e2e_comm_input"); if (p) destruct(p); ' +
      'foreach (object u in objects((: inherits("/data/e2e_comm_input", $1) || base_name($1) == "/data/e2e_comm_input" :))) destruct(u); ' +
      'write("|DEL|"); return 0',
      '|DEL|', 15000).catch(() => {});
    removeTempFile(probeFile);
  }
}

async function testCommSnoopAndBufferFraming(wsPort, tPort) {
  const name = 'comm_snoop_buf';
  console.log(`[ RUN      ] e2e-live.${name}`);
  const snoopRel = 'data/e2e_comm_snoop.lpc';
  const snoopFile = writeTempMudlibFile(snoopRel, [
    'nosave object u1, u2, u3;',
    'void reg(int idx, object u) {',
    '  if (idx == 1) u1 = u; else if (idx == 2) u2 = u; else if (idx == 3) u3 = u;',
    '}',
    'string test_cycles() {',
    '  object b1 = new("/data/e2e_comm_snoop");',
    '  snoop(u1, u2);',
    '  exec(b1, u1);',
    '  exec(u1, u2);',
    '  object self_s = query_snoop(u1);',
    '  if (!self_s) tell_object(u1, "|NO_SELF_CYCLE|");',
    '  object b2 = new("/data/e2e_comm_snoop");',
    '  snoop(b1, u1);',
    '  snoop(u1, u3);',
    '  exec(b2, b1);',
    '  exec(b1, u3);',
    '  object two_s = query_snoop(b1);',
    '  if (!two_s) tell_object(b1, "|NO_TWO_CYCLE|");',
    '  if (u2 && !interactive(u2)) destruct(u2);',
    '  if (u3 && !interactive(u3)) destruct(u3);',
    '  return sprintf("self=%O,two=%O", self_s, two_s);',
    '}',
    '',
  ].join('\n'));
  const t1 = await connectTcp(tPort);
  const t2 = await connectTcp(tPort);
  const t3 = await connectTcp(tPort);
  const t4 = await connectTcp(tPort);
  try {
    await waitFor(() => t1.buf.includes('> '), 15000, 'snoop t1 banner');
    await waitFor(() => t2.buf.includes('> '), 15000, 'snoop t2 banner');
    await waitFor(() => t3.buf.includes('> '), 15000, 'snoop t3 banner');
    await waitFor(() => t4.buf.includes('> '), 15000, 'snoop t4 banner');

    t1.write('eval load_object("/data/e2e_comm_snoop")->reg(1, this_player()); write("|U1|"); return 0\r\n');
    await waitFor(() => t1.buf.includes('|U1|'), 10000, 'reg u1');
    t2.write('eval load_object("/data/e2e_comm_snoop")->reg(2, this_player()); write("|U2|"); return 0\r\n');
    await waitFor(() => t2.buf.includes('|U2|'), 10000, 'reg u2');
    t3.write('eval load_object("/data/e2e_comm_snoop")->reg(3, this_player()); write("|U3|"); return 0\r\n');
    await waitFor(() => t3.buf.includes('|U3|'), 10000, 'reg u3');

    const cyc = await evalWs(
      wsPort,
      'eval write("|CYC=" + load_object("/data/e2e_comm_snoop")->test_cycles() + "|"); return 0',
      '|CYC=', 15000);
    if (!cyc.includes('|CYC=self=0,two=0|')) {
      return record(name, false, 'exec left snoop cycle behind: ' + cyc.slice(-200));
    }
    await waitFor(() => t2.buf.includes('|NO_SELF_CYCLE|'), 5000, 'NO_SELF_CYCLE');
    await waitFor(() => t3.buf.includes('|NO_TWO_CYCLE|'), 5000, 'NO_TWO_CYCLE');

    // Backspace floor must not erase across prior newline in a multi-line burst.
    t4.clear();
    t4.write('eval write("|L1|"); return 0\r\n\x7f\x7f\x7f\x7feval write("|L2|"); return 0\r\n');
    await waitFor(() => t4.buf.includes('|L1|') && t4.buf.includes('|L2|'), 10000, 'backspace floor L1+L2');

    // Overlong telnet line (> MAX_TEXT = 1 MiB) with split \r / \n discards cleanly
    // without executing the prefix or corrupting the next line.
    t4.clear();
    await writeChunked(
      t4, 'eval write("|SHOULD_NOT_RUN|"); return 0;' + 'a'.repeat(1024 * 1024 + 4096) + '\r');
    await sleep(100);
    t4.write('\neval write("|AFTER_LONG|"); return 0\r\n');
    await waitFor(() => t4.buf.includes('|AFTER_LONG|'), 15000, 'AFTER_LONG');
    if (t4.buf.includes('|SHOULD_NOT_RUN|')) {
      return record(name, false, 'overlong telnet prefix was executed instead of discarded');
    }

    // Overlong chunk (> MAX_TEXT) while SINGLE_CHAR (get_char) active never delivers
    // discarded 'z' bytes and recovers cleanly on the next line.
    t4.clear();
    t4.write('eval get_char((: write("|GC=" + $1 + "|") :)); write("|GC_LONG|"); return 0\r\n');
    await waitFor(() => t4.buf.includes('|GC_LONG|'), 10000, 'GC_LONG');
    t4.clear();
    await writeChunked(t4, 'q' + 'z'.repeat(1024 * 1024 + 4096) + '\r\n');
    await sleep(80);
    const inInpOut = await evalWs(
      wsPort,
      'eval int any_inp = 0; foreach (object u in users()) if (in_input(u)) any_inp = 1; ' +
      'write(sprintf("|INP=%d|", any_inp)); return 0',
      '|INP=', 15000);
    if (inInpOut.includes('|INP=1|')) {
      t4.write('k');
      await waitFor(() => t4.buf.includes('|GC=k|'), 10000, 'GC=k after overflow');
    } else {
      await waitFor(() => t4.buf.includes('|GC=q|'), 10000, 'GC=q before overflow');
    }
    if (t4.buf.includes('|GC=z|')) {
      return record(name, false, 'discarded overlong byte delivered to get_char');
    }
    t4.write('eval write("|AFTER_GC_LONG|"); return 0\r\n');
    await waitFor(() => t4.buf.includes('|AFTER_GC_LONG|'), 10000, 'AFTER_GC_LONG');

    record(name, true);
  } finally {
    t1.destroy();
    t2.destroy();
    t3.destroy();
    t4.destroy();
    await evalWs(
      wsPort,
      'eval foreach (object u in objects((: inherits("/data/e2e_comm_snoop", $1) || base_name($1) == "/data/e2e_comm_snoop" :))) destruct(u); ' +
      'write("|DEL|"); return 0',
      '|DEL|', 15000).catch(() => {});
    removeTempFile(snoopFile);
  }
}

async function testCommApplyCacheAndAsciiPort(wsPort) {
  const name = 'comm_cache_ascii';
  console.log(`[ RUN      ] e2e-live.${name}`);
  const tPort = telnetPort();
  const cacheRel = 'data/e2e_comm_cache.lpc';
  const recompRel = 'data/e2e_comm_recomp.lpc';
  const baseRel = 'data/e2e_comm_base.lpc';
  const shRel = 'data/e2e_comm_shadow.lpc';

  const cacheFile = writeTempMudlibFile(cacheRel, [
    'int pi_calls = 0, wp_calls = 0;',
    'string *seen = ({});',
    'void arm_exec(object u) { exec(this_object(), u); }',
    'int process_input(string s) {',
    '  pi_calls++;',
    '  if (pi_calls == 1) error("pi_boom");',
    '  seen += ({ s });',
    '  return 1;',
    '}',
    'void write_prompt() {',
    '  wp_calls++;',
    '  if (wp_calls == 1) error("wp_boom");',
    '  receive("|WP=" + wp_calls + "|");',
    '}',
    'string query_state() { return sprintf("%d:%d:%s", pi_calls, wp_calls, implode(seen, ",")); }',
    '',
  ].join('\n'));

  const recompFile = writeTempMudlibFile(recompRel, [
    'void arm_exec(object u) { exec(this_object(), u); }',
    'void write_prompt() { receive("|PR|"); }',
    '',
  ].join('\n'));

  const baseFile = writeTempMudlibFile(baseRel, [
    'void arm_exec(object u) { exec(this_object(), u); }',
    'void write_prompt() { receive("|PR|"); }',
    '',
  ].join('\n'));

  const asciiRel = 'data/e2e_comm_ascii_probe.lpc';
  const asciiFile = writeTempMudlibFile(asciiRel, [
    'void arm_exec(object u) { exec(this_object(), u); }',
    'void process_input(string s) { receive("|PI=" + s + "|"); }',
    '',
  ].join('\n'));

  const shFile = writeTempMudlibFile(shRel, [
    'string *sh = ({});',
    'void go(object b) { shadow(b, 1); }',
    'int process_input(string s) { sh += ({ s }); return 1; }',
    'string query_sh() { return implode(sh, ","); }',
    '',
  ].join('\n'));

  const t1 = await connectTcp(tPort);
  const t2 = await connectTcp(tPort);
  const t3 = await connectTcp(tPort);
  let asciiSec = null;
  let asciiSock = null;
  try {
    await waitFor(() => t1.buf.includes('> '), 15000, 'cache t1 banner');
    await waitFor(() => t2.buf.includes('> '), 15000, 'recomp t2 banner');
    await waitFor(() => t3.buf.includes('> '), 15000, 'shadow t3 banner');

    // 1. process_input()/write_prompt() throwing an error keeps flags armed.
    t1.clear();
    t1.write('eval load_object("/data/e2e_comm_cache")->arm_exec(this_player()); write("|CE|"); return 0\r\n');
    await waitFor(() => t1.buf.includes('|CE|'), 10000, 'CE exec');
    t1.write('cmd1\r\n');
    let csReady = false;
    const csDeadline = Date.now() + 10000;
    while (Date.now() < csDeadline) {
      const st = await evalWs(
        wsPort,
        'eval write("|CS=" + load_object("/data/e2e_comm_cache")->query_state() + "|"); return 0',
        '|CS=', 15000);
      if (st.includes('|CS=1:1:|')) {
        csReady = true;
        break;
      }
      await sleep(20);
    }
    if (!csReady) {
      return record(name, false, 'timed out waiting for CS=1:1: after cmd1');
    }
    t1.write('cmd2\r\n');
    await waitFor(() => t1.buf.includes('|WP=2|'), 10000, 'WP=2 after cmd2');
    const cstate = await evalWs(
      wsPort,
      'eval write("|CS=" + load_object("/data/e2e_comm_cache")->query_state() + "|"); return 0',
      '|CS=', 15000);
    if (!cstate.includes('|CS=2:2:cmd2|')) {
      return record(name, false, 'apply error dropped HAS_* flags: ' + cstate.slice(-200));
    }

    // 2. recompile_object() re-arms cleared apply cache.
    t2.clear();
    t2.write('eval load_object("/data/e2e_comm_recomp")->arm_exec(this_player()); write("|RE|"); return 0\r\n');
    await waitFor(() => t2.buf.includes('|RE|') && t2.buf.includes('Result = 0'), 10000, 'RE exec');
    t2.clear();
    t2.write('clear_cache_cmd\r\n');
    await waitFor(() => t2.buf.includes('|PR|'), 10000, 'clear_cache_cmd t2');
    writeTempMudlibFile(recompRel, [
      'string *seen = ({});',
      'void arm_exec(object u) { exec(this_object(), u); }',
      'void write_prompt() { receive("|PR|"); }',
      'int process_input(string s) { seen += ({ s }); receive("|R_PI|"); return 1; }',
      'string query_seen() { return implode(seen, ","); }',
      '',
    ].join('\n'));
    const rc = await evalWs(
      wsPort,
      'eval write(sprintf("|RC=%d|", recompile_object(find_object("/data/e2e_comm_recomp")))); return 0',
      '|RC=', 15000);
    if (!rc.includes('|RC=1|')) {
      return record(name, false, 'recompile_object failed: ' + rc.slice(-200));
    }
    t2.clear();
    t2.write('after_recomp\r\n');
    await waitFor(() => t2.buf.includes('|R_PI|'), 10000, 'R_PI after_recomp');
    const seenOut = await evalWs(
      wsPort,
      'eval write("|RS=" + load_object("/data/e2e_comm_recomp")->query_seen() + "|"); return 0',
      '|RS=', 15000);
    if (!seenOut.includes('|RS=after_recomp|')) {
      return record(name, false, 'recompile_object did not re-arm apply cache: ' + seenOut.slice(-200));
    }

    // 3. shadow() re-arms cleared apply cache.
    t3.clear();
    t3.write('eval load_object("/data/e2e_comm_base")->arm_exec(this_player()); write("|SE|"); return 0\r\n');
    await waitFor(() => t3.buf.includes('|SE|') && t3.buf.includes('Result = 0'), 10000, 'SE exec');
    t3.clear();
    t3.write('clear_cache_cmd\r\n');
    await waitFor(() => t3.buf.includes('|PR|'), 10000, 'clear_cache_cmd t3');
    await evalWs(
      wsPort,
      'eval load_object("/data/e2e_comm_shadow")->go(find_object("/data/e2e_comm_base")); write("|SH_ON|"); return 0',
      '|SH_ON|', 15000);
    t3.clear();
    t3.write('after_shadow\r\n');
    await waitFor(() => t3.buf.includes('|PR|'), 10000, 'PR after_shadow');
    const shOut = await evalWs(
      wsPort,
      'eval write("|SS=" + load_object("/data/e2e_comm_base")->query_sh() + "|"); return 0',
      '|SS=', 15000);
    if (!shOut.includes('|SS=after_shadow|')) {
      return record(name, false, 'shadow() did not re-arm apply cache: ' + shOut.slice(-200));
    }

    // 4. PORT_TYPE_ASCII multi-line CRLF + overlong (> MAX_TEXT = 1 MiB) skip on secondary driver.
    const [ctrlPort, secWsPort, asciiPort] = await freePorts(3);
    asciiSec = await spawnDriverWithOverrides({
      'port number': ctrlPort,
      'external_port_2': `websocket ${secWsPort}`,
      'external_port_3': `ascii ${asciiPort}`,
    });
    asciiSock = await connectTcp(asciiPort);
    await waitFor(() => asciiSock.buf.includes('> '), 15000, 'ascii banner');
    await evalWs(
      secWsPort,
      'eval foreach (object u in users()) if (u != this_player()) load_object("/data/e2e_comm_ascii_probe")->arm_exec(u); write("|AE|"); return 0',
      '|AE|', 15000);
    asciiSock.clear();
    asciiSock.write('line1\r\nline2\r\n');
    await waitFor(
      () => asciiSock.buf.includes('|PI=line1|') && asciiSock.buf.includes('|PI=line2|'),
      10000, 'ASCII multi-line PI line1+line2');
    asciiSock.clear();
    await writeChunked(
      asciiSock, 'OVERLONG_PREFIX_' + 'x'.repeat(1024 * 1024 + 4096) + '\r');
    await sleep(100);
    asciiSock.write('\nline3\r\n');
    await waitFor(() => asciiSock.buf.includes('|PI=line3|'), 15000, 'ASCII overlong skip PI line3');
    if (asciiSock.buf.includes('OVERLONG_PREFIX_') || asciiSock.buf.includes('|PI=xxxx')) {
      return record(name, false, 'ASCII overlong prefix was delivered instead of discarded');
    }

    record(name, true);
  } finally {
    if (asciiSock) asciiSock.destroy();
    if (asciiSec) asciiSec.stop();
    t1.destroy();
    t2.destroy();
    t3.destroy();
    await evalWs(
      wsPort,
      'eval foreach (string p in ({ "/data/e2e_comm_cache", "/data/e2e_comm_recomp", "/data/e2e_comm_base", "/data/e2e_comm_shadow", "/data/e2e_comm_ascii_probe" })) { ' +
      'object o = find_object(p); if (o) destruct(o); } write("|DEL|"); return 0',
      '|DEL|', 15000).catch(() => {});
    removeTempFile(cacheFile);
    removeTempFile(recompFile);
    removeTempFile(baseFile);
    removeTempFile(shFile);
    removeTempFile(asciiFile);
  }
}

async function main() {
  if (!fs.existsSync(driverPath)) {
    console.error('driver not found: ' + driverPath);
    process.exit(2);
  }
  const wsPort = plainWsPort();
  const tPort = telnetPort();
  const driver = spawn(driverPath, [configRel], {
    cwd: suiteDir, stdio: ['ignore', 'pipe', 'pipe'],
  });
  let log = '';
  driver.stdout.on('data', (d) => { log += d; });
  driver.stderr.on('data', (d) => { log += d; });
  let cleaned = false;
  const cleanup = () => {
    if (cleaned) return;
    cleaned = true;
    try { driver.kill('SIGKILL'); } catch (_) {}
    for (const p of extraDrivers) {
      try { p.kill('SIGKILL'); } catch (_) {}
    }
    for (const f of tempPaths) {
      try { fs.rmSync(f, { force: true }); } catch (_) {}
    }
    // `eval` writes this scratch file into the mudlib; leaving it makes
    // testsuite/format.sh --check flag it.
    try { fs.rmSync(path.join(suiteDir, 'tmp_eval_file.c'), { force: true }); } catch (_) {}
  };
  process.on('exit', cleanup);
  process.on('SIGINT', () => { cleanup(); process.exit(1); });
  process.on('SIGTERM', () => { cleanup(); process.exit(1); });

  const t0 = Date.now();
  while (!log.includes('Initializations complete')) {
    if (Date.now() - t0 > 60000) {
      console.log('[  FAILED  ] e2e-live -- driver did not boot\n' + log.slice(-500));
      process.exit(1);
    }
    await sleep(50);
  }

  const only = process.env.E2E_ONLY;
  try {
    if (!only || only === 'utf8') await testUtf8SplitReads(wsPort);
    if (!only || only === 'async') await testAsyncNestedCallbacks(wsPort);
    if (!only || only === 'charmode') await testRemoveCharmodeLinemode();
    if (!only || only === 'comm_input') await testCommInputCharmodeNoEcho(wsPort, tPort);
    if (!only || only === 'comm_snoop_buf') await testCommSnoopAndBufferFraming(wsPort, tPort);
    if (!only || only === 'comm_cache_ascii') await testCommApplyCacheAndAsciiPort(wsPort);
  } catch (e) {
    record('harness', false, e.message);
  }
  const failed = results.filter((ok) => !ok).length;
  if (failed) console.log('--- driver log tail ---\n' + log.slice(-1500));
  process.exit(failed ? 1 : 0);
}

const watchdog = setTimeout(() => {
  console.error('e2e-live: global timeout');
  process.exit(2);
}, 180000);
watchdog.unref();

main().catch((e) => {
  console.error(e);
  process.exit(2);
});
