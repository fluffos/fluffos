#!/usr/bin/env node
// dap-smoke.js -- end-to-end smoke test for the LPC DAP debug server
// (src/debugger/DESIGN.md) against the NATIVE driver over plain TCP
// (Content-Length framing).
//
//   node tools/dap-smoke.js [driver] [testsuite-dir]
//     driver        default build/src/driver (relative to the repo root)
//     testsuite-dir default testsuite/
//
// No npm dependencies. Exit code 0 = all checks passed.

"use strict";

const net = require("net");
const fs = require("fs");
const path = require("path");
const childProcess = require("child_process");

const repoRoot = path.resolve(__dirname, "..");
const driverPath = path.resolve(process.argv.at(2) || path.join(repoRoot, "build/src/driver"));
const suiteDir = path.resolve(process.argv.at(3) || path.join(repoRoot, "testsuite"));

const DEBUGGER_PORT = 47110;
const DEBUGGER_PASSWORD = "dap-smoke-secret";

// ---- basic utilities ------------------------------------------------------

function logLine(msg) {
  process.stdout.write(msg + "\n");
}

function errLine(msg) {
  process.stderr.write(msg + "\n");
}

function runSilent(fn) {
  try {
    fn();
  } catch (e) {
    return e;
  }
  return null;
}

function destroyQuiet(sock) {
  if (sock && !sock.destroyed) {
    sock.destroy();
  }
}

function killProc(proc) {
  runSilent(() => proc.kill("SIGKILL"));
}

function unlinkDapConfig() {
  if (fs.existsSync("etc/config.dap-smoke.test")) {
    runSilent(() => fs.unlinkSync("etc/config.dap-smoke.test"));
  }
}

function escapeConfigValue(s) {
  if (/[\r\n]/.test(s)) {
    throw new Error("DEBUGGER_PASSWORD must not contain newlines");
  }
  return s;
}

function findMarkerLine(lines, marker, label) {
  const i = lines.findIndex((l) => l.includes(marker));
  if (i < 0) {
    throw new Error("dap-smoke: cannot find " + label + " (" + marker + ")");
  }
  return i + 1;
}

function resolveMasterBpLine() {
  const lines = fs.readFileSync("single/master.lpc", "utf8").split("\n");
  return findMarkerLine(lines, "err = catch(login_ob = new(LOGIN_OB))", "master.lpc connect()");
}

function telnetPort(configText) {
  const m = /^port number\s*:\s*(\d+)/m.exec(configText);
  if (!m) {
    throw new Error("no \"port number\" line in config");
  }
  return parseInt(m.at(1), 10);
}

function parseHexSortable(addr) {
  const clean = String(addr || "").replace(/^0x/i, "").toLowerCase();
  return clean.padStart(16, "0");
}

function compareHex(a, b) {
  const sa = parseHexSortable(a);
  const sb = parseHexSortable(b);
  if (sa === sb) {
    return 0;
  }
  return sa < sb ? -1 : 1;
}

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

function waitForStep(fn, iv, startedAt, timeout, resolve) {
  if (fn()) {
    clearInterval(iv);
    resolve(true);
    return;
  }
  if (Date.now() - startedAt > timeout) {
    clearInterval(iv);
    resolve(false);
  }
}

function waitFor(fn, timeout) {
  return new Promise((resolve) => {
    const t0 = Date.now();
    const iv = setInterval(() => waitForStep(fn, iv, t0, timeout, resolve), 50);
  });
}

const results = [];

function formatCheckDetail(detail) {
  return detail ? "  -- " + detail : "";
}

function check(name, ok, detail) {
  results.push({ name, ok: Boolean(ok) });
  const label = ok ? "PASS" : "FAIL";
  logLine(`${label}  ${name}${formatCheckDetail(detail)}`);
}

// ---- TCP Content-Length transport -----------------------------------------

class TcpClient {
  constructor(socket) {
    this.sock = socket;
    this.buf = Buffer.alloc(0);
    this._onFrame = null;
    this._pending = [];
    this.onClose = null;
    socket.on("data", (d) => this.feed(d));
    socket.on("close", () => this._emitClose());
    socket.on("error", () => this._emitClose());
  }

  _emitClose() {
    if (this.onClose) {
      this.onClose();
    }
  }

  _deliver(payload) {
    if (this._onFrame) {
      this._onFrame(payload);
    } else {
      this._pending.push(payload);
    }
  }

  _readOne() {
    const end = this.buf.indexOf("\r\n\r\n");
    if (end === -1) {
      return false;
    }
    const m = /content-length:\s*(\d+)/i.exec(this.buf.slice(0, end).toString("latin1"));
    if (!m) {
      throw new Error("bad DAP header from driver");
    }
    const len = parseInt(m.at(1), 10);
    if (this.buf.length < end + 4 + len) {
      return false;
    }
    const payload = this.buf.slice(end + 4, end + 4 + len);
    this.buf = this.buf.slice(end + 4 + len);
    this._deliver(payload);
    return true;
  }

  feed(d) {
    this.buf = Buffer.concat([this.buf, d]);
    let ok = this._readOne();
    while (ok) {
      ok = this._readOne();
    }
  }

  get onFrame() {
    return this._onFrame;
  }

  set onFrame(fn) {
    this._onFrame = fn;
    const q = this._pending;
    this._pending = [];
    for (const payload of q) {
      fn(payload);
    }
  }

  sendText(str) {
    const body = Buffer.from(str, "utf8");
    this.sock.write(Buffer.concat([Buffer.from(`Content-Length: ${body.length}\r\n\r\n`), body]));
  }

  close() {
    destroyQuiet(this.sock);
  }
}

function connectTCP(port) {
  return new Promise((resolve, reject) => {
    const to = setTimeout(() => reject(new Error("tcp connect timeout")), 15000);
    const sock = net.connect(port, "127.0.0.1", () => {
      clearTimeout(to);
      resolve(new TcpClient(sock));
    });
    sock.on("error", (e) => {
      clearTimeout(to);
      reject(e);
    });
  });
}

function rawExchange(port, bytes) {
  return new Promise((resolve) => {
    let got = "";
    const sock = net.connect(port, "127.0.0.1", () => sock.write(bytes));
    sock.on("data", (d) => {
      got += d.toString("latin1");
    });
    const done = (closed) => {
      destroyQuiet(sock);
      resolve({ got, closed });
    };
    sock.on("close", () => done(true));
    sock.on("error", () => done(true));
    setTimeout(() => done(false), 3000);
  });
}

// ---- minimal DAP client ---------------------------------------------------

function tryResolveWaiter(w, msg) {
  if (w.pred(msg)) {
    w.resolve(msg);
    return true;
  }
  return false;
}

class DapClient {
  constructor(transport) {
    this.transport = transport;
    this.seq = 1;
    this.waiters = [];
    this.msgs = [];
    transport.onFrame = (payload) => this._onPayload(payload);
  }

  _onPayload(payload) {
    let msg = null;
    try {
      msg = JSON.parse(payload.toString("utf8"));
    } catch {
      return;
    }
    this.msgs.push(msg);
    this.waiters = this.waiters.filter((w) => !tryResolveWaiter(w, msg));
  }

  send(command, args) {
    const msg = { seq: this.seq++, type: "request", command, arguments: args || {} };
    this.transport.sendText(JSON.stringify(msg));
    return msg.seq;
  }

  wait(pred, what, ms) {
    const existing = this.msgs.find(pred);
    if (existing) {
      return Promise.resolve(existing);
    }
    return new Promise((resolve, reject) => {
      const to = setTimeout(() => reject(new Error("dap timeout waiting for " + what)), ms || 10000);
      this.waiters.push({
        pred,
        resolve: (m) => {
          clearTimeout(to);
          resolve(m);
        },
      });
    });
  }

  async request(command, args, ms) {
    const seq = this.send(command, args);
    return this.wait((m) => m.type === "response" && m.request_seq === seq, command, ms);
  }

  event(name, ms) {
    return this.wait((m) => m.type === "event" && m.event === name, "event:" + name, ms);
  }

  clearMsgs() {
    this.msgs.length = 0;
  }
}

// ---- test helpers ---------------------------------------------------------

function waitEvent(c, name, ms) {
  return c.event(name, ms).catch(() => null);
}

function waitClosed(transport, ms) {
  return new Promise((resolve) => {
    transport.onClose = () => resolve(true);
    setTimeout(() => resolve(false), ms);
  });
}

function isSuccessBody(resp) {
  return Boolean(resp && resp.success && resp.body);
}

function hasEvalResult(resp, expected) {
  return isSuccessBody(resp) && resp.body.result === expected;
}

function hasSetVarValue(resp, expected) {
  return isSuccessBody(resp) && resp.body.value === expected;
}

function stoppedWithReason(evt, reason) {
  return Boolean(evt && evt.body && evt.body.reason === reason);
}

function frameStartsWith(frame, prefix) {
  return Boolean(frame && String(frame.name).startsWith(prefix));
}

function firstBp(resp) {
  if (!isSuccessBody(resp) || !Array.isArray(resp.body.breakpoints)) {
    return null;
  }
  return resp.body.breakpoints.at(0);
}

function extractTopFrameSync(t) {
  if (!isSuccessBody(t) || !Array.isArray(t.body.stackFrames)) {
    return {};
  }
  return t.body.stackFrames.at(0) || {};
}

async function fetchTopFrame(c) {
  return extractTopFrameSync(await c.request("stackTrace", {}));
}

function spawnDriverProcess(configRel) {
  const proc = childProcess.spawn(driverPath, [configRel], { cwd: suiteDir, stdio: ["ignore", "pipe", "pipe"] });
  const state = { proc, log: "", spawnErr: null };
  proc.stdout.on("data", (d) => {
    state.log += d;
  });
  proc.stderr.on("data", (d) => {
    state.log += d;
  });
  proc.on("error", (err) => {
    state.spawnErr = err;
    state.log += String(err) + "\n";
  });
  process.on("exit", () => killProc(proc));
  return state;
}

// ---- driver smoke test sections -------------------------------------------

function wasClosedEmpty(res) {
  return Boolean(res && res.closed && res.got === "");
}

async function testTcpSecurity(port) {
  const post = await rawExchange(
    port,
    "POST / HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n\r\n{}"
  );
  check("an HTTP request to the DAP port is closed unanswered", wasClosedEmpty(post), JSON.stringify(post));
  const retryHttp = await rawExchange(port, "Content-Length: 2\r\n\r\n{}");
  check("a retry right after an HTTP reject is refused", wasClosedEmpty(retryHttp), JSON.stringify(retryHttp));
  await sleep(1150);

  const flood = new DapClient(await connectTCP(port));
  const floodClosed = waitClosed(flood.transport, 5000);
  for (let i = 0; i < 40; i++) {
    flood.send("initialize", {});
  }
  check("a client flooding requests without attaching is closed", await floodClosed);
  await sleep(1150);

  const bad = new DapClient(await connectTCP(port));
  await bad.request("initialize", {});
  const badClosed = waitClosed(bad.transport, 5000);
  const resp = await bad.request("attach", { token: "wrong-token" });
  check("bad attach token is rejected", resp.success === false);
  check("rejected client connection is closed", await badClosed);

  const retry = await rawExchange(port, "Content-Length: 2\r\n\r\n{}");
  check("a retry right after a bad token is refused", wasClosedEmpty(retry), JSON.stringify(retry));
  await sleep(1150);
}

function isMasterTopFrame(top, bpLine) {
  return top.line === bpLine && Boolean(top.source) && top.source.path === "/single/master.lpc" && top.source.sourceReference > 0;
}

function hasExpectedScopeNames(scopeList) {
  const scopeNames = scopeList.map((s) => s.name);
  return ["Arguments", "Locals", "Object variables"].every((n) => scopeNames.includes(n));
}

function hasMasterGlobals(varsResp) {
  const vars = varsResp.body.variables || [];
  const hasErrorVar = vars.find((v) => v.name === "has_error");
  return Boolean(hasErrorVar && hasErrorVar.type === "int");
}

function hasMasterLocals(varsResp) {
  const names = (varsResp.body.variables || []).map((v) => v.name);
  return names.includes("login_ob") && names.includes("err");
}

function hasSourceText(src, needle) {
  return Boolean(src && src.success && src.body.content.includes(needle));
}

async function verifyMasterBreakVars(c, bpLine) {
  const st = await c.request("stackTrace", {});
  const top = extractTopFrameSync(st);
  check("stackTrace shows the stopped frame at the breakpoint line", isMasterTopFrame(top, bpLine), JSON.stringify(top));
  const srcByRef = await c.request("source", { sourceReference: top.source.sourceReference });
  check("source fetches file content via sourceReference", hasSourceText(srcByRef, "object connect()"));

  const scopes = await c.request("scopes", { frameId: 0 });
  const scopeList = scopes.body.scopes || [];
  check("scopes include Arguments, Locals, and Object variables", hasExpectedScopeNames(scopeList), JSON.stringify(scopeList));

  const globalsScope = scopeList.find((s) => s.name === "Object variables");
  const globals = await c.request("variables", { variablesReference: globalsScope.variablesReference });
  check("object variables include a known master.lpc global", hasMasterGlobals(globals), JSON.stringify(globals.body));

  const localsScope = scopeList.find((s) => s.name === "Locals");
  const localsBefore = await c.request("variables", { variablesReference: localsScope.variablesReference });
  check("Locals scope shows the compiler-captured real names", hasMasterLocals(localsBefore), JSON.stringify(localsBefore.body));
  return localsScope;
}

async function verifyMasterStepAndContinue(c, telnet, bpLine) {
  c.clearMsgs();
  await c.request("next", { threadId: 1 });
  const stepStopped = await waitEvent(c, "stopped", 15000);
  const top2 = stepStopped ? await fetchTopFrame(c) : null;
  const stepOk = stoppedWithReason(stepStopped, "step") && Boolean(top2) && top2.line > bpLine;
  check("step (next) advances to a later line in the same frame", stepOk, JSON.stringify(top2));

  let telnetData = "";
  telnet.on("data", (d) => {
    telnetData += d.toString("latin1");
  });
  await c.request("continue", { threadId: 1 });
  check("continue resumes the world (telnet banner arrives)", await waitFor(() => telnetData.length > 0, 10000));
}

async function verifyMasterSetVariable(c, localsScope, telnet, bpLine) {
  const ref = localsScope.variablesReference;
  const setVar = await c.request("setVariable", { variablesReference: ref, name: "err", value: "\"probed-by-dap-smoke\"" });
  check("setVariable writes a real local by its captured name", hasSetVarValue(setVar, "\"probed-by-dap-smoke\""), JSON.stringify(setVar));

  const localsAfter = await c.request("variables", { variablesReference: ref });
  const errAfter = (localsAfter.body.variables || []).find((v) => v.name === "err");
  const visible = Boolean(errAfter && errAfter.value === "\"probed-by-dap-smoke\"");
  check("the write is visible in a subsequent variables fetch", visible, JSON.stringify(errAfter));

  const restoreVar = await c.request("setVariable", { variablesReference: ref, name: "err", value: "0" });
  check("setVariable restores err to falsy 0 (also exercises a string->int type change)", hasSetVarValue(restoreVar, "0"), JSON.stringify(restoreVar));

  await verifyMasterStepAndContinue(c, telnet, bpLine);
}

function hasExpectedEvalCaps(body) {
  return body.supportsConditionalBreakpoints === true && body.supportsLogPoints === true;
}

function hasInitFilters(init) {
  return (
    isSuccessBody(init) &&
    Array.isArray(init.body.exceptionBreakpointFilters) &&
    hasExpectedEvalCaps(init.body) &&
    init.body.supportsEvaluateForHovers === true
  );
}

function isBpVerifiedAt(bp0, bpLine) {
  return Boolean(bp0 && bp0.verified && bp0.line === bpLine);
}

function isSingleThreadOne(threads) {
  if (!isSuccessBody(threads) || threads.body.threads.length !== 1) {
    return false;
  }
  return threads.body.threads.at(0).id === 1;
}

function hitExpectedBp(stopped, bpId) {
  return stoppedWithReason(stopped, "breakpoint") && stopped.body.hitBreakpointIds.at(0) === bpId;
}

async function testInitialSession(port, tPort, bpLine) {
  const c = new DapClient(await connectTCP(port));
  const init = await c.request("initialize", {});
  check("initialize succeeds with exception filter capabilities", hasInitFilters(init));

  const attach = await c.request("attach", { token: DEBUGGER_PASSWORD });
  check("attach with correct token succeeds", attach.success === true);
  await c.event("initialized");

  const bps = await c.request("setBreakpoints", { source: { path: "/single/master.c" }, breakpoints: [{ line: bpLine }] });
  const bp0 = firstBp(bps);
  check("setBreakpoints verifies a real code line", isBpVerifiedAt(bp0, bpLine), JSON.stringify(bps.body));

  await c.request("configurationDone", {});
  const threads = await c.request("threads", {});
  check("threads reports the single LPC thread", isSingleThreadOne(threads));

  const telnet = net.connect(tPort, "127.0.0.1");
  telnet.on("error", () => null);
  const stopped = await waitEvent(c, "stopped", 15000);
  check("breakpoint hit stops the VM", hitExpectedBp(stopped, bp0.id));

  const localsScope = await verifyMasterBreakVars(c, bpLine);
  await verifyMasterSetVariable(c, localsScope, telnet, bpLine);

  const sources = await c.request("loadedSources", {});
  check("loadedSources lists at least one program", sources.body.sources.length > 0);
  return { c, telnet };
}

function hasMasterObjectInfo(info) {
  if (!isSuccessBody(info) || !info.body.found) {
    return false;
  }
  return info.body.program === "/single/master.lpc" && Array.isArray(info.body.variables);
}

function listsMasterObject(objList) {
  return isSuccessBody(objList) && objList.body.objects.some((o) => o.name === "/single/master");
}

async function testRunningIntrospection(c, port) {
  const objList = await c.request("fluffos_objects", { filter: "single/master", start: 0, count: 10 });
  check("fluffos_objects lists /single/master while running", listsMasterObject(objList));

  const info = await c.request("fluffos_object", { name: "/single/master" });
  check("fluffos_object returns program and variables for /single/master", hasMasterObjectInfo(info));

  const files = await c.request("fluffos_files", { path: "/single" });
  check("fluffos_files lists testsuite/single", files.body.files.length > 0);

  const slashObj = await c.request("fluffos/objects", { filter: "single/master", start: 0, count: 10 });
  check("fluffos/objects slash alias returns matching objects", listsMasterObject(slashObj));

  const runEval = await c.request("fluffos/eval", { expression: "6 * 7" });
  check(
    "fluffos/eval evaluates expressions while running",
    isSuccessBody(runEval) && runEval.body.result === "42" && runEval.body.variablesReference === 0,
    JSON.stringify(runEval)
  );
  const runMutReject = await c.request("fluffos/eval", { expression: "1 = 2" });
  check(
    "fluffos/eval rejects mutation expressions while running",
    runMutReject && runMutReject.success === false,
    JSON.stringify(runMutReject)
  );

  const src = await c.request("source", { path: "/single/master.lpc" });
  check("source returns real file content", hasSourceText(src, "object connect()"));

  const busy = await rawExchange(port, "Content-Length: 2\r\n\r\n{}");
  check("a second TCP client is refused while a session is attached", wasClosedEmpty(busy));
}

async function testHitCondition(c, tPort, bpLine) {
  c.clearMsgs();
  const hcBps = await c.request("setBreakpoints", { source: { path: "/single/master.c" }, breakpoints: [{ line: bpLine, hitCondition: ">= 2" }] });
  const bp0 = firstBp(hcBps);
  check("setBreakpoints accepts a hitCondition and still verifies", bp0 && bp0.verified === true, JSON.stringify(hcBps.body));

  const t2 = net.connect(tPort, "127.0.0.1");
  t2.on("error", () => null);
  const notStopped = await waitEvent(c, "stopped", 3000);
  check("hitCondition \">= 2\" does not stop on the first hit", notStopped === null);

  const t3 = net.connect(tPort, "127.0.0.1");
  t3.on("error", () => null);
  const onSecond = await waitEvent(c, "stopped", 15000);
  check("hitCondition \">= 2\" stops on the second hit", hitExpectedBp(onSecond, bp0.id), JSON.stringify(onSecond));
  await c.request("continue", { threadId: 1 });
  t2.end("quit\r\n");
  t3.end("quit\r\n");
}

function makeFixtureContext(c, telnet) {
  const fixLines = fs.readFileSync("clone/dap_fixture.lpc", "utf8").split("\n");
  const ctx = {
    c,
    telnet,
    fixturePath: "/clone/dap_fixture.lpc",
    out: "",
    fixLine: (marker) => findMarkerLine(fixLines, marker, "dap_fixture.lpc"),
    runCaller: () => {
      ctx.out = "";
      c.clearMsgs();
      telnet.write("eval return \"/clone/dap_fixture\"->caller()\r\n");
    },
    setBp: (bp) => c.request("setBreakpoints", { source: { path: ctx.fixturePath }, breakpoints: [bp] }),
  };
  telnet.on("data", (d) => {
    ctx.out += d.toString("latin1");
  });
  return ctx;
}

function hasBoundBpEvent(c, bpId) {
  return c.msgs.some(
    (m) => m.type === "event" && m.event === "breakpoint" && m.body.breakpoint.id === bpId && m.body.breakpoint.verified === true
  );
}

async function testFixtureStepping(ctx) {
  const c = ctx.c;
  c.clearMsgs();
  const pend = await ctx.setBp({ line: ctx.fixLine("DAP_CALLER_LINE") });
  const pendBp = firstBp(pend);
  check("a breakpoint in a not-yet-loaded file is pending (unverified)", pendBp && pendBp.verified === false, JSON.stringify(pend.body));

  ctx.runCaller();
  const atCaller = await waitEvent(c, "stopped", 15000);
  check("the pending breakpoint binds when its program loads", hasBoundBpEvent(c, pendBp.id));

  const f1 = await fetchTopFrame(c);
  const atLine = Boolean(atCaller) && f1.line === ctx.fixLine("DAP_CALLER_LINE") && frameStartsWith(f1, "caller (");
  check("it stops at the caller line", atLine, JSON.stringify(f1));

  c.clearMsgs();
  await c.request("stepIn", { threadId: 1 });
  await waitEvent(c, "stopped", 10000);
  const f2 = await fetchTopFrame(c);
  check("stepIn enters the callee", frameStartsWith(f2, "add ("), JSON.stringify(f2));

  c.clearMsgs();
  await c.request("stepOut", { threadId: 1 });
  await waitEvent(c, "stopped", 10000);
  const f3 = await fetchTopFrame(c);
  check("stepOut returns to the caller", frameStartsWith(f3, "caller ("), JSON.stringify(f3));

  await c.request("setBreakpoints", { source: { path: ctx.fixturePath }, breakpoints: [] });
  await c.request("continue", { threadId: 1 });
  check("the stepped call completes with the right result", await waitFor(() => ctx.out.includes("Result = 50"), 10000), ctx.out.slice(-200));
}

async function checkHoverValues(ev) {
  const h1 = await ev("b", "hover");
  check("hover shows a plain variable", hasEvalResult(h1, "3"), JSON.stringify(h1));

  const ha = await ev("dbg_arr[1]", "hover");
  check("hover resolves array index path without code execution", hasEvalResult(ha, "20"), JSON.stringify(ha));

  const hm = await ev("dbg_map[\"k\"]", "hover");
  check("hover resolves mapping bracket key path without code execution", hasEvalResult(hm, "77"), JSON.stringify(hm));

  const hd = await ev("dbg_map.k", "hover");
  check("hover resolves mapping dot key path without code execution", hasEvalResult(hd, "77"), JSON.stringify(hd));

  const h2 = await ev("b + 1", "hover");
  check("hover evaluates safe expression in paused frame", hasEvalResult(h2, "4"), JSON.stringify(h2));
}

function strictlyIncreasingAddrs(ins) {
  for (let i = 1; i < ins.length; i++) {
    if (compareHex(ins.at(i).address, ins.at(i - 1).address) <= 0) {
      return false;
    }
  }
  return true;
}

function hasPcAtOffset(ins, at) {
  return ins.length === 12 && at === 4 && ins.at(at).instruction.length > 0;
}

function isValidDisassembleWindow(dis, ins, ip, at) {
  return Boolean(ip) && dis.success && hasPcAtOffset(ins, at);
}

function isInvalidPadding(before) {
  const ins = isSuccessBody(before) ? before.body.instructions : [];
  return ins.length === 3 && ins.every((i) => i.presentationHint === "invalid");
}

function hasInstructionAtLine(ins, filePath, target) {
  return ins.some((i) => i.location && i.location.path === filePath && i.line === target);
}

function isInstructionStepped(istop, fi, ip, target) {
  return stoppedWithReason(istop, "step") && fi.line === target && compareHex(fi.instructionPointerReference, ip) > 0;
}

async function verifyDisassembleEdges(c, ip, target) {
  const before = await c.request("disassemble", { memoryReference: ip, instructionOffset: -100000, instructionCount: 3 });
  check("a window before the program is padded with invalid entries", isInvalidPadding(before));

  const bogus = await c.request("disassemble", { memoryReference: "0x7fff00000000", instructionCount: 1 });
  check("an unknown memory reference is refused", bogus.success === false);

  c.clearMsgs();
  await c.request("next", { threadId: 1, granularity: "instruction" });
  const istop = await waitEvent(c, "stopped", 10000);
  const fi = await fetchTopFrame(c);
  check("an instruction step moves one opcode, not one line", isInstructionStepped(istop, fi, ip, target), `${ip} -> ${fi.instructionPointerReference} line ${fi.line}`);
}

async function testDisassemblyWindow(ctx, fc, target) {
  const c = ctx.c;
  const ip = fc.instructionPointerReference || "0x0";
  const dis = await c.request("disassemble", { memoryReference: ip, instructionOffset: -4, instructionCount: 12 });
  const ins = isSuccessBody(dis) && Array.isArray(dis.body.instructions) ? dis.body.instructions : [];
  const at = ins.findIndex((i) => i.address === ip);
  check("disassemble returns the requested window around the frame's pc", isValidDisassembleWindow(dis, ins, fc.instructionPointerReference, at), JSON.stringify(ins.slice(Math.max(0, at - 1), at + 2)));
  check("instruction addresses are strictly increasing", strictlyIncreasingAddrs(ins));
  check("instructions carry their source line", hasInstructionAtLine(ins, ctx.fixturePath, target));

  await verifyDisassembleEdges(c, ip, target);
}

async function checkMemoryCleanAfterEval(ctx) {
  ctx.out = "";
  ctx.telnet.write("eval return \"/clone/dap_fixture\"->check_mem_clean()\r\n");
  const got = await waitFor(() => ctx.out.includes("Result = "), 10000);
  const clean = got && ctx.out.includes("Result = \"\"");
  check("check_memory reports clean refs after debugger session activity", clean, ctx.out.slice(-200));
}

async function testFixtureEvaluateAndHover(ctx) {
  const c = ctx.c;
  await ctx.setBp({ line: ctx.fixLine("DAP_STEP_INTO_TARGET") });
  ctx.runCaller();
  const inAdd = await waitEvent(c, "stopped", 15000);
  const fe = await fetchTopFrame(c);
  check("stops in add() for hover and disassembly", inAdd && frameStartsWith(fe, "add ("), JSON.stringify(fe));

  const ev = (expr, mode) => c.request("evaluate", { expression: expr, frameId: fe.id, context: mode || "watch" });
  await checkHoverValues(ev);

  const eWatch = await ev("a + b", "watch");
  check("watch evaluate computes arithmetic over locals", hasEvalResult(eWatch, "5"), JSON.stringify(eWatch));
  const eRepl = await ev("sizeof(dbg_arr) * 10 + dbg_map.k", "repl");
  check("repl evaluate combines builtins and member lookups", hasEvalResult(eRepl, "107"), JSON.stringify(eRepl));

  const eKeys = await ev("keys(dbg_map)", "repl");
  const keysRef = isSuccessBody(eKeys) ? eKeys.body.variablesReference : 0;
  const keysChildren = keysRef > 0 ? await c.request("variables", { variablesReference: keysRef }) : null;
  check(
    "evaluate pins synthesized array with expandable variablesReference",
    keysRef > 0 && isSuccessBody(keysChildren) && (keysChildren.body.variables || []).some((v) => v.value === "\"k\""),
    JSON.stringify({ eKeys, keysChildren })
  );

  const eMut = await ev("a = 40", "repl");
  check("repl evaluate rejects assignment", !eMut.success, JSON.stringify(eMut));
  const eCall = await ev("add(1, 2)", "repl");
  check("repl evaluate rejects LPC function call", !eCall.success, JSON.stringify(eCall));

  await testDisassemblyWindow(ctx, fe, ctx.fixLine("DAP_STEP_INTO_TARGET"));

  await c.request("setBreakpoints", { source: { path: ctx.fixturePath }, breakpoints: [] });
  await c.request("continue", { threadId: 1 });
  check("the resumed code completes with normal value", await waitFor(() => ctx.out.includes("Result = 50"), 10000), ctx.out.slice(-200));

  const eRun = await c.request("fluffos/eval", { expression: "find_object(\"/clone/dap_fixture\")->dbg_map.k + (sizeof(objects()) > 0)" });
  check("fluffos/eval evaluates global expressions while VM is running", hasEvalResult(eRun, "78"), JSON.stringify(eRun));

  await checkMemoryCleanAfterEval(ctx);
}

function hasStoppedEvent(c) {
  return c.msgs.some((m) => m.type === "event" && m.event === "stopped");
}

function isCaughtExceptionInfo(info) {
  return Boolean(
    info &&
    info.success &&
    info.body.breakMode === "always" &&
    String(info.body.description).includes("dap-smoke caught")
  );
}

function isDebugBreakLine(ft, breakLine, returnLine) {
  return Boolean(ft && (ft.line === breakLine || ft.line === returnLine));
}

function isDebugBreakStop(evt, ft, breakLine, returnLine) {
  if (!stoppedWithReason(evt, "breakpoint")) {
    return false;
  }
  return evt.body.description === "debug_break()" && isDebugBreakLine(ft, breakLine, returnLine);
}

function isRspOk(rsp) {
  return Boolean(rsp && rsp.success);
}

function isWorldResumedOk(telnetResumed, init2, attach2) {
  return Boolean(telnetResumed && isRspOk(init2) && isRspOk(attach2));
}

async function pollParkedResult99(ctx) {
  for (let i = 0; i < 40; i++) {
    ctx.out = "";
    ctx.telnet.write("eval return \"/clone/dap_fixture\"->query_parked_result()\r\n");
    const got = await waitFor(() => ctx.out.includes("Result = "), 5000);
    if (got && ctx.out.includes("Result = 99")) {
      return true;
    }
    await sleep(50);
  }
  return false;
}

function isRejectedBp(res) {
  const bp = firstBp(res);
  return Boolean(bp && !bp.verified && bp.message);
}

function isVerifiedBp(res) {
  const bp = firstBp(res);
  return Boolean(bp && bp.verified);
}

function isLogOutputMatch(logEvt, expected) {
  return Boolean(logEvt && String(logEvt.body.output).includes(expected));
}

async function testInvalidBpClauses(ctx, target) {
  // 1. Invalid condition/logMessage syntax is rejected (verified: false) and never stops.
  const badCond = await ctx.setBp({ line: target, condition: "a ==" });
  check("invalid condition syntax is rejected as unverified", isRejectedBp(badCond), JSON.stringify(badCond.body));
  const badLog = await ctx.setBp({ line: target, logMessage: "broken {a" });
  check("invalid logpoint syntax is rejected as unverified", isRejectedBp(badLog), JSON.stringify(badLog.body));
}

async function testFalseConditionAndLogpoint(ctx, target) {
  // 2. False condition skips; logpoint emits DAP output event without stopping.
  const c = ctx.c;
  c.clearMsgs();
  ctx.out = "";
  const logRes = await c.request("setBreakpoints", {
    source: { path: ctx.fixturePath },
    breakpoints: [
      { line: target, condition: "a == 999" },
      { line: target, logMessage: "log_add({a}, {b})={a + b}" },
    ],
  });
  check("logpoint and conditional breakpoint verify", logRes.body.breakpoints.every((b) => b.verified), JSON.stringify(logRes.body));
  ctx.runCaller();
  const doneNoStop = await waitFor(() => ctx.out.includes("Result = 50"), 10000);
  const logEvt = await waitEvent(c, "output", 5000);
  const passed = doneNoStop && !hasStoppedEvent(c) && isLogOutputMatch(logEvt, "log_add(2, 3)=5");
  check(
    "false condition skips and logpoint emits formatted output without stopping",
    passed,
    JSON.stringify({ doneNoStop, stopped: hasStoppedEvent(c), logEvt })
  );
}

async function testMatchingCondAndFuncBp(ctx, target) {
  // 3. Matching condition stops, and matching function breakpoint condition stops.
  const c = ctx.c;
  c.clearMsgs();
  ctx.out = "";
  await ctx.setBp({ line: target, condition: "a + b == 5" });
  ctx.runCaller();
  const stoppedCond = await waitEvent(c, "stopped", 15000);
  check("true conditional breakpoint stops execution", stoppedWithReason(stoppedCond, "breakpoint"), JSON.stringify(stoppedCond));
  await c.request("setBreakpoints", { source: { path: ctx.fixturePath }, breakpoints: [] });
  await c.request("continue", { threadId: 1 });
  await waitFor(() => ctx.out.includes("Result = 50"), 10000);

  c.clearMsgs();
  ctx.out = "";
  const fbpRes = await c.request("setFunctionBreakpoints", {
    breakpoints: [{ name: "add", condition: "a == 2 && b == 3" }],
  });
  check("conditional function breakpoint verifies", isVerifiedBp(fbpRes), JSON.stringify(fbpRes.body));
  ctx.runCaller();
  const stoppedFbp = await waitEvent(c, "stopped", 15000);
  check("conditional function breakpoint stops when condition holds", stoppedWithReason(stoppedFbp, "function breakpoint"), JSON.stringify(stoppedFbp));
  await c.request("setFunctionBreakpoints", { breakpoints: [] });
  await c.request("continue", { threadId: 1 });
  await waitFor(() => ctx.out.includes("Result = 50"), 10000);
}

async function testConditionsAndLogpoints(ctx) {
  const target = ctx.fixLine("DAP_STEP_INTO_TARGET");
  await testInvalidBpClauses(ctx, target);
  await testFalseConditionAndLogpoint(ctx, target);
  await testMatchingCondAndFuncBp(ctx, target);
  await checkMemoryCleanAfterEval(ctx);
}

async function writeStopAtPause(c, spinFrame) {
  if (!spinFrame) {
    return;
  }
  const sc = await c.request("scopes", { frameId: spinFrame.id });
  const g = (sc.body.scopes || []).find((x) => x.name === "Object variables");
  const w = await c.request("setVariable", { variablesReference: g.variablesReference, name: "stop", value: "1" });
  check("setVariable on a global at a pause point", w.success, JSON.stringify(w));
}

async function checkPauseRunawayLoop(ctx) {
  const c = ctx.c;
  ctx.out = "";
  c.clearMsgs();
  ctx.telnet.write("eval return \"/clone/dap_fixture\"->spin()\r\n");
  await waitFor(() => ctx.out.includes("DAP_SPIN_STARTED"), 10000);
  await c.request("pause", { threadId: 1 });
  const paused = await waitEvent(c, "stopped", 10000);
  const t = await c.request("stackTrace", {});
  const frames = isSuccessBody(t) ? t.body.stackFrames : [];
  const spinFrame = frames.find((f) => frameStartsWith(f, "spin ("));
  check("pause stops a runaway loop inside it", stoppedWithReason(paused, "pause") && spinFrame, JSON.stringify(frames.map((f) => f.name)));

  await writeStopAtPause(c, spinFrame);
  await c.request("continue", { threadId: 1 });
  check("the loop ends once the global is set", await waitFor(() => /Result = [0-9]+/.test(ctx.out), 10000), ctx.out.slice(-200));
}

async function testUncaughtExceptionStop(ctx) {
  const c = ctx.c;
  c.clearMsgs();
  ctx.out = "";
  await c.request("setExceptionBreakpoints", { filters: ["uncaught"] });
  ctx.telnet.write("eval return \"/clone/dap_fixture\"->caught_boom()\r\n");
  const caughtIgnored = await waitFor(() => ctx.out.includes("Result = 1"), 10000);
  check("uncaught exception filter skips caught errors", caughtIgnored && !hasStoppedEvent(c), ctx.out.slice(-200));

  ctx.telnet.write("eval \"/clone/dap_fixture\"->boom()\r\n");
  const exc = await waitEvent(c, "stopped", 15000);
  check("an uncaught error stops with reason \"exception\"", stoppedWithReason(exc, "exception"), JSON.stringify(exc));

  const info = await c.request("exceptionInfo", { threadId: 1 });
  check("exceptionInfo carries the error text", info.success && String(info.body.description).includes("dap-smoke boom"), JSON.stringify(info.body));
  await c.request("continue", { threadId: 1 });

  c.clearMsgs();
  ctx.out = "";
  await c.request("setExceptionBreakpoints", { filters: ["all"] });
  ctx.telnet.write("eval return \"/clone/dap_fixture\"->caught_boom()\r\n");
  const caughtStop = await waitEvent(c, "stopped", 15000);
  const caughtInfo = await c.request("exceptionInfo", { threadId: 1 });
  check("all exception filter stops on caught errors", stoppedWithReason(caughtStop, "exception") && isCaughtExceptionInfo(caughtInfo), JSON.stringify(caughtInfo.body));
  await c.request("setExceptionBreakpoints", { filters: [] });
  await c.request("continue", { threadId: 1 });
  await waitFor(() => ctx.out.includes("Result = 1"), 10000);
}

async function testDebugBreakEfun(ctx) {
  const c = ctx.c;
  c.clearMsgs();
  ctx.out = "";
  ctx.telnet.write("eval return \"/clone/dap_fixture\"->check_attached_and_break()\r\n");
  const brk = await waitEvent(c, "stopped", 15000);
  const ft = await fetchTopFrame(c);
  check("debug_break() stops at next instruction when attached", isDebugBreakStop(brk, ft, ctx.fixLine("DAP_DEBUG_BREAK_LINE"), ctx.fixLine("DAP_DEBUG_BREAK_RETURN")), JSON.stringify({ brk, ft }));
  await c.request("continue", { threadId: 1 });
  check("debugger_attached() returns 1 while attached", await waitFor(() => ctx.out.includes("Result = 1"), 10000), ctx.out.slice(-200));
}

async function testFunctionBreakpointStop(ctx) {
  const c = ctx.c;
  c.clearMsgs();
  const fbp = await c.request("setFunctionBreakpoints", { breakpoints: [{ name: "add" }] });
  const fbp0 = firstBp(fbp);
  check("setFunctionBreakpoints binds a loaded function", fbp0 && fbp0.verified === true, JSON.stringify(fbp.body));

  ctx.runCaller();
  const atFn = await waitEvent(c, "stopped", 15000);
  const ff = await fetchTopFrame(c);
  check("a function breakpoint stops on entry, reason \"function breakpoint\"", stoppedWithReason(atFn, "function breakpoint") && frameStartsWith(ff, "add ("), JSON.stringify(ff));

  await c.request("setFunctionBreakpoints", { breakpoints: [] });
  await c.request("continue", { threadId: 1 });
  check("the call completes after it", await waitFor(() => ctx.out.includes("Result = 50"), 10000), ctx.out.slice(-200));
}

async function testExceptionAndPauseAndFnBp(ctx) {
  await testDebugBreakEfun(ctx);
  await testUncaughtExceptionStop(ctx);
  await checkPauseRunawayLoop(ctx);
  await testFunctionBreakpointStop(ctx);
}

async function addScopeVariables(c, scope, byName) {
  const v = await c.request("variables", { variablesReference: scope.variablesReference });
  for (const x of v.body.variables || []) {
    byName.set(x.name, x.value);
  }
}

async function collectFrameScopeVars(c, frameId) {
  const sc = await c.request("scopes", { frameId });
  const scopeList = sc.body.scopes || [];
  const byName = new Map();
  for (const scope of scopeList) {
    await addScopeVariables(c, scope, byName);
  }
  return { scopes: scopeList, byName };
}

async function inspectParkedThread(ctx, ct) {
  const c = ctx.c;
  const cs = await c.request("stackTrace", { threadId: ct.id });
  const cf = extractTopFrameSync(cs);
  check("its stack is the parked frame, at the await", cf.line === ctx.fixLine("DAP_PARKED_LINE"), JSON.stringify(cs.body));

  const col = await collectFrameScopeVars(c, cf.id);
  const savedOk = col.byName.get("seed") === "21" && col.byName.get("doubled") === "42";
  check("its saved argument and local are shown by name", savedOk, JSON.stringify(Object.fromEntries(col.byName)));

  const lsc = col.scopes.find((x) => x.name === "Locals");
  const w = await c.request("setVariable", { variablesReference: lsc.variablesReference, name: "doubled", value: "99" });
  check("setVariable writes the parked frame", w.success, JSON.stringify(w));
}

function isResumedWaiterFrame(afterAwait, fb, expectedLine) {
  return stoppedWithReason(afterAwait, "step") && frameStartsWith(fb, "waiter (") && fb.line === expectedLine;
}

async function testNextOverAwait(ctx) {
  const c = ctx.c;
  c.clearMsgs();
  await ctx.setBp({ line: ctx.fixLine("DAP_AWAIT_LINE") });
  ctx.telnet.write("eval return \"/clone/dap_fixture\"->waiter()\r\n");
  const atAwait = await waitEvent(c, "stopped", 15000);
  const fa = await fetchTopFrame(c);
  const stopOk = Boolean(atAwait) && fa.line === ctx.fixLine("DAP_AWAIT_LINE") && frameStartsWith(fa, "waiter (");
  check("stops on the await line", stopOk, JSON.stringify(fa));

  await c.request("setBreakpoints", { source: { path: ctx.fixturePath }, breakpoints: [] });
  c.clearMsgs();
  await c.request("next", { threadId: 1 });
  const afterAwait = await waitEvent(c, "stopped", 15000);
  const fb = await fetchTopFrame(c);
  check("next over an await stops after it, in the same async body", isResumedWaiterFrame(afterAwait, fb, ctx.fixLine("DAP_AFTER_AWAIT_LINE")), JSON.stringify(fb));
  await c.request("continue", { threadId: 1 });
}

async function testAsyncAndCoroutines(ctx) {
  await testNextOverAwait(ctx);

  const c = ctx.c;
  ctx.out = "";
  ctx.telnet.write("eval \"/clone/dap_fixture\"->make_gate()\r\n");
  await waitFor(() => ctx.out.includes("Result"), 10000);
  ctx.out = "";
  ctx.telnet.write("eval \"/clone/dap_fixture\"->parked_waiter(21)\r\n");
  await waitFor(() => ctx.out.includes("Result"), 10000);
  c.clearMsgs();
  await c.request("pause", { threadId: 1 });
  ctx.telnet.write("eval return 1\r\n");
  await waitEvent(c, "stopped", 10000);

  const thr = await c.request("threads", {});
  const ct = (thr.body.threads || []).find((t) => String(t.name).startsWith("async parked_waiter()"));
  check("a parked async function is listed as a thread", Boolean(ct), JSON.stringify(thr.body));
  if (ct) {
    await inspectParkedThread(ctx, ct);
  }
  await c.request("continue", { threadId: 1 });
  await waitFor(() => ctx.out.includes("Result = 1"), 10000);
  ctx.out = "";
  ctx.telnet.write("eval \"/clone/dap_fixture\"->open_gate()\r\n");
  await waitFor(() => ctx.out.includes("Result"), 10000);
  const resumed99 = await pollParkedResult99(ctx);
  check("the write took effect when it resumed", resumed99, ctx.out.slice(-200));
}

async function testDisconnectSafety(ctx, drvState, port) {
  const c = ctx.c;
  c.clearMsgs();
  await c.request("pause", { threadId: 1 });
  ctx.telnet.write("look\r\n");
  const pausedEvt = await waitEvent(c, "stopped", 10000);
  check("pause stops the VM", Boolean(pausedEvt));

  const logOffset = drvState.log.length;
  c.transport.close();
  const closedLogged = await waitFor(
    () => drvState.log.slice(logOffset).includes("Debugger: client connection closed."),
    5000
  );
  check("driver notices the killed client", closedLogged);

  ctx.out = "";
  ctx.telnet.write("eval return 123 + 456\r\n");
  const telnetResumed = await waitFor(() => ctx.out.includes("Result = 579"), 10000);

  const c2 = new DapClient(await connectTCP(port));
  const init2 = await c2.request("initialize", {});
  const attach2 = await c2.request("attach", { token: DEBUGGER_PASSWORD });
  await c2.request("setBreakpoints", { source: { path: "/single/master.c" }, breakpoints: [] });
  check("mud is not frozen after client death", isWorldResumedOk(telnetResumed, init2, attach2), ctx.out.slice(-200));

  await c2.request("disconnect", {});
  c2.transport.close();
}

function isDriverBootFinished(drvState) {
  return Boolean(drvState.spawnErr) || drvState.log.includes("Initializations complete");
}

async function bootAndWaitDriver(tPort) {
  logLine(`booting ${driverPath} etc/config.dap-smoke.test (debugger port ${DEBUGGER_PORT}, telnet ${tPort})`);
  const drvState = spawnDriverProcess("etc/config.dap-smoke.test");
  const ready = await waitFor(() => isDriverBootFinished(drvState), 60000);
  if (!ready || drvState.spawnErr) {
    errLine("driver did not boot; log tail:\n" + drvState.log.slice(-2000));
    process.exit(2);
  }
  const expectedBanner = `Debugger: listening on 127.0.0.1:${DEBUGGER_PORT} (DAP over TCP, Content-Length framing).`;
  check("debugger listener came up", drvState.log.includes(expectedBanner));
  return drvState;
}

function hasExited(proc) {
  return proc.exitCode !== null || proc.signalCode !== null;
}

async function runFixtureSuite(ctx) {
  await testFixtureStepping(ctx);
  await testFixtureEvaluateAndHover(ctx);
  await testConditionsAndLogpoints(ctx);
  await testExceptionAndPauseAndFnBp(ctx);
  await testAsyncAndCoroutines(ctx);
}

async function main() {
  process.chdir(suiteDir);

  const bpLine = resolveMasterBpLine();
  const baseConfig = fs.readFileSync("etc/config.test", "utf8");
  const dapConfig = baseConfig + `\ndebugger port : ${DEBUGGER_PORT}\ndebugger password : ${escapeConfigValue(DEBUGGER_PASSWORD)}\n`;
  fs.writeFileSync("etc/config.dap-smoke.test", dapConfig);
  const tPort = telnetPort(dapConfig);
  process.on("exit", unlinkDapConfig);

  const drvState = await bootAndWaitDriver(tPort);
  await testTcpSecurity(DEBUGGER_PORT);
  const sess = await testInitialSession(DEBUGGER_PORT, tPort, bpLine);
  await testRunningIntrospection(sess.c, DEBUGGER_PORT);
  await testHitCondition(sess.c, tPort, bpLine);

  const ctx = makeFixtureContext(sess.c, sess.telnet);
  await runFixtureSuite(ctx);
  await testDisconnectSafety(ctx, drvState, DEBUGGER_PORT);

  killProc(drvState.proc);
  await waitFor(() => hasExited(drvState.proc), 10000);
  unlinkDapConfig();

  const failed = results.filter((r) => !r.ok);
  logLine(`\n${results.length - failed.length}/${results.length} debugger smoke checks passed`);
  process.exit(failed.length ? 1 : 0);
}

const watchdog = setTimeout(() => {
  errLine("dap-smoke: global timeout");
  process.exit(2);
}, 240000);
watchdog.unref();

main().catch((e) => {
  errLine("dap-smoke error: " + String(e));
  process.exit(2);
});
