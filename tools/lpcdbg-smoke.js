#!/usr/bin/env node
// lpcdbg-smoke.js -- live end-to-end test driving the compiled `lpcdbg` CLI
// against a real running FluffOS driver over plain-TCP DAP.
//
//   node tools/lpcdbg-smoke.js <driver> <lpcdbg> [testsuite-dir]

"use strict";

const net = require("net");
const fs = require("fs");
const crypto = require("crypto");
const path = require("path");
const childProcess = require("child_process");

const repoRoot = path.resolve(__dirname, "..");
const driverPath = path.resolve(process.argv.at(2) || path.join(repoRoot, "build/src/driver"));
const lpcdbgPath = path.resolve(process.argv.at(3) || path.join(repoRoot, "build/src/lpcdbg"));
const suiteDir = path.resolve(process.argv.at(4) || path.join(repoRoot, "testsuite"));

const DEBUGGER_PASSWORD = crypto.randomBytes(16).toString("hex");

const checks = [];
function check(name, ok, detail) {
  checks.push({ name, ok: Boolean(ok) });
  process.stdout.write(`${ok ? "PASS" : "FAIL"}  ${name}${detail ? "  -- " + detail : ""}\n`);
}

function runSilent(fn) {
  try {
    fn();
  } catch (err) {
    return err;
  }
  return null;
}

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

function waitFor(fn, timeoutMs) {
  return new Promise((resolve) => {
    const t0 = Date.now();
    const iv = setInterval(() => {
      if (fn()) {
        clearInterval(iv);
        resolve(true);
      } else if (Date.now() - t0 > timeoutMs) {
        clearInterval(iv);
        resolve(false);
      }
    }, 30);
  });
}

function killQuiet(proc) {
  if (proc && proc.pid) {
    runSilent(() => proc.kill("SIGKILL"));
  }
}

function cleanupCfg() {
  if (fs.existsSync("etc/config.lpcdbg-smoke.test")) {
    runSilent(() => fs.unlinkSync("etc/config.lpcdbg-smoke.test"));
  }
  if (fs.existsSync("tmp_eval_file.c")) {
    runSilent(() => fs.unlinkSync("tmp_eval_file.c"));
  }
}

function findMarkerLine(lines, marker) {
  const idx = lines.findIndex((l) => l.includes(marker));
  if (idx < 0) {
    throw new Error("Missing marker: " + marker);
  }
  return idx + 1;
}

function pickFreePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.unref();
    srv.on("error", reject);
    srv.listen(0, "127.0.0.1", () => {
      const addr = srv.address();
      const port = addr && typeof addr === "object" ? addr.port : 0;
      srv.close((err) => (err ? reject(err) : resolve(port)));
    });
  });
}

function runBatch(args, envExtra) {
  return new Promise((resolve) => {
    const proc = childProcess.spawn(lpcdbgPath, args, {
      cwd: suiteDir,
      env: { ...process.env, ...envExtra },
      stdio: ["ignore", "pipe", "pipe"],
    });
    let out = "";
    let err = "";
    proc.stdout.on("data", (d) => { out += d.toString("utf8"); });
    proc.stderr.on("data", (d) => { err += d.toString("utf8"); });
    proc.on("error", (e) => resolve({ code: -1, out, err: err + String(e) }));
    proc.on("close", (code) => resolve({ code, out, err }));
  });
}

async function testBadToken(dbgPort) {
  const bad = await runBatch(
    ["127.0.0.1:" + dbgPort, "--batch", "--timeout", "4000", "-ex", "sources"],
    { LPCDBG_TOKEN: "wrong-secret" }
  );
  check("bad token exits non-zero", bad.code !== 0 && bad.err.includes("authentication failed"), bad.err);
  await sleep(1150);
}

async function testRunningIntrospection(dbgPort) {
  const intro = await runBatch(
    [
      "127.0.0.1:" + dbgPort,
      "--batch",
      "-ex", "objects single/master",
      "-ex", "object /single/master",
      "-ex", "files /single",
      "-ex", "list /single/master.lpc:1",
      "-ex", "sources",
      "-ex", "q",
    ],
    { LPCDBG_TOKEN: DEBUGGER_PASSWORD }
  );
  const checksOk = [
    intro.code === 0,
    intro.out.includes("/single/master"),
    intro.out.includes("master.lpc"),
    intro.out.includes("/inherit/master/valid"),
    intro.out.includes("Loaded programs:"),
  ];
  check("batch objects/files/list/sources succeeds while running", checksOk.every(Boolean), intro.out + "\n" + intro.err);

  const runEval = await runBatch(
    [
      "127.0.0.1:" + dbgPort,
      "--batch",
      "-ex", "eval 6 * 7 + (sizeof(objects()) > 0)",
      "-ex", "q",
    ],
    { LPCDBG_TOKEN: DEBUGGER_PASSWORD }
  );
  check("batch eval succeeds while running", runEval.code === 0 && runEval.out.includes("$1 = 43 (int)"), runEval.out + "\n" + runEval.err);
}

async function sendAndWait(ctx, cmd, needle) {
  const startLen = ctx.dbgOut.length;
  ctx.dbg.stdin.write(cmd + "\n");
  if (needle) {
    const ok = await waitFor(() => ctx.dbgOut.slice(startLen).includes(needle), 10000);
    check(`cmd '${cmd}' produced '${needle}'`, ok, ctx.dbgOut.slice(startLen));
  }
}

async function testInteractiveSession(ctx, bpCallerLine, stepLine) {
  const fixFile = path.join(suiteDir, "clone/dap_fixture.lpc").replace(/\\/g, "/");
  await sendAndWait(ctx, `b /clone/dap_fixture.lpc:${bpCallerLine}`, "pending until loaded");

  ctx.mudOut = "";
  const bpLen = ctx.dbgOut.length;
  ctx.telnet.write("eval return \"/clone/dap_fixture\"->caller()\r\n");
  check(
    "pending breakpoint binds and stops caller() with localRoot path mapping",
    await waitFor(() => ctx.dbgOut.slice(bpLen).includes(`Breakpoint 1, caller () at ${fixFile}:${bpCallerLine}`), 10000),
    ctx.dbgOut.slice(bpLen)
  );

  await sendAndWait(ctx, "bt", "#0  caller");
  await sendAndWait(ctx, "list /single/master.lpc:1", "/inherit/master/valid");
  await sendAndWait(ctx, "p dbg_map[\"k\"]", "$1 = 77 (int)");
  await sendAndWait(ctx, "s", `add () at ${fixFile}:${stepLine}`);
  await sendAndWait(ctx, "i locals", "[Arguments]");
  await sendAndWait(ctx, "set a = 40", "a = 40 (int)");
  await sendAndWait(ctx, "n", `add () at ${fixFile}:${stepLine + 1}`);
  await sendAndWait(ctx, "p sum", "$2 = 43 (int)");
  await sendAndWait(ctx, "p a + b", "$3 = 43 (int)");
  await sendAndWait(ctx, "disassemble 6", "0x");
  await sendAndWait(ctx, "ni", "(0x");
  await sendAndWait(ctx, "c", "Continuing.");

  check("setVariable mutation took effect in resumed caller()",
        await waitFor(() => ctx.mudOut.includes("Result = 430"), 10000),
        ctx.mudOut);

  await sendAndWait(ctx, "d", "All breakpoints deleted");

  // Conditional breakpoint + logpoint via CLI `b ... if ... log ...`
  await sendAndWait(ctx, `b /clone/dap_fixture.lpc:${stepLine} log "lpcdbg_log({a}+{b}={a+b})"`, "Breakpoint ");
  await sendAndWait(ctx, `b /clone/dap_fixture.lpc:${stepLine} if a == 2`, "Breakpoint ");
  ctx.mudOut = "";
  const condLogStart = ctx.dbgOut.length;
  ctx.telnet.write("eval return \"/clone/dap_fixture\"->caller()\r\n");
  check(
    "logpoint output and conditional breakpoint stop arrive via lpcdbg",
    await waitFor(() => {
      const slice = ctx.dbgOut.slice(condLogStart);
      return slice.includes("lpcdbg_log(2+3=5)") && slice.includes("Breakpoint ");
    }, 10000),
    ctx.dbgOut.slice(condLogStart)
  );
  await sendAndWait(ctx, "c", "Continuing.");
  await waitFor(() => ctx.mudOut.includes("Result = "), 10000);
  await sendAndWait(ctx, "d", "All breakpoints deleted");
}

async function waitForPauseReply(ctx, pauseLen) {
  return waitFor(
    () => ctx.dbgOut.slice(pauseLen).includes("Pause armed") ||
          ctx.dbgOut.slice(pauseLen).includes(" at "),
    10000
  );
}

async function triggerPauseOnAsync(ctx, tid) {
  const pauseLen = ctx.dbgOut.length;
  ctx.dbg.stdin.write("pause\n");
  await waitForPauseReply(ctx, pauseLen);
  if (!ctx.dbgOut.slice(pauseLen).includes(" at ")) {
    ctx.telnet.write("eval return 1\r\n");
  }
  check("pause stops on next LPC instruction",
        await waitFor(() => ctx.dbgOut.slice(pauseLen).includes(" at "), 10000),
        ctx.dbgOut.slice(pauseLen));
  await sendAndWait(ctx, `thread ${tid}`, "Switching to thread " + tid);
  await sendAndWait(ctx, "i locals", "doubled = 42");
  await sendAndWait(ctx, "c", "Continuing.");
}

async function testAsyncCoroutine(ctx) {
  ctx.mudOut = "";
  ctx.telnet.write("eval \"/clone/dap_fixture\"->make_gate()\r\n");
  await waitFor(() => ctx.mudOut.includes("Result"), 10000);
  ctx.mudOut = "";
  ctx.telnet.write("eval \"/clone/dap_fixture\"->parked_waiter(21)\r\n");
  await waitFor(() => ctx.mudOut.includes("Result"), 10000);

  const thrStart = ctx.dbgOut.length;
  ctx.dbg.stdin.write("info threads\n");
  const gotAsync = await waitFor(() => ctx.dbgOut.slice(thrStart).includes("parked_waiter"), 10000);
  check("info threads shows parked async coroutine", gotAsync, ctx.dbgOut.slice(thrStart));

  const m = gotAsync ? /^\s*\*?\s*(\d+)\s+async parked_waiter/m.exec(ctx.dbgOut.slice(thrStart)) : null;
  check("parsed parked async thread id", Boolean(m), ctx.dbgOut.slice(thrStart));
  if (m) {
    await triggerPauseOnAsync(ctx, m[1]);
  }

  ctx.mudOut = "";
  ctx.telnet.write("eval \"/clone/dap_fixture\"->open_gate()\r\n");
  await waitFor(() => ctx.mudOut.includes("Result"), 10000);
}

function startDriver(dbgPort) {
  const baseCfg = fs.readFileSync("etc/config.test", "utf8");
  const mPort = /^port number\s*:\s*(\d+)/m.exec(baseCfg);
  if (!mPort) {
    throw new Error("Missing port number in etc/config.test");
  }
  const telnetPort = parseInt(mPort[1], 10);

  cleanupCfg();
  fs.writeFileSync(
    "etc/config.lpcdbg-smoke.test",
    baseCfg + `\ndebugger port : ${dbgPort}\ndebugger password : ${DEBUGGER_PASSWORD}\n`,
    { mode: 0o600, flag: "wx" }
  );

  const drv = childProcess.spawn(driverPath, ["etc/config.lpcdbg-smoke.test"], {
    cwd: suiteDir,
    stdio: ["ignore", "pipe", "pipe"],
  });
  process.on("exit", () => {
    killQuiet(drv);
    cleanupCfg();
  });
  let drvLog = "";
  drv.on("error", () => null);
  drv.stdout.on("data", (d) => { drvLog += d.toString("utf8"); });
  drv.stderr.on("data", (d) => { drvLog += d.toString("utf8"); });
  return { drv, telnetPort, getLog: () => drvLog };
}

async function waitForClose(proc, timeoutMs) {
  if (proc.exitCode !== null) {
    return proc.exitCode;
  }
  let code = null;
  proc.once("close", (c) => { code = c; });
  await waitFor(() => proc.exitCode !== null || code !== null, timeoutMs);
  return code !== null ? code : proc.exitCode;
}

async function runLiveInteractiveSuite(dbgPort, telnetPort) {
  const fixLines = fs.readFileSync("clone/dap_fixture.lpc", "utf8").split("\n");
  const bpCallerLine = findMarkerLine(fixLines, "DAP_CALLER_LINE");
  const stepLine = findMarkerLine(fixLines, "DAP_STEP_INTO_TARGET");

  const dbg = childProcess.spawn(
    lpcdbgPath,
    ["-H", "127.0.0.1", "-p", String(dbgPort), "--local-root", suiteDir],
    {
      cwd: suiteDir,
      env: { ...process.env, LPCDBG_TOKEN: DEBUGGER_PASSWORD },
      stdio: ["pipe", "pipe", "pipe"],
    }
  );
  const ctx = { dbg, telnet: null, dbgOut: "", dbgErr: "", mudOut: "" };
  dbg.on("error", () => null);
  dbg.stdout.on("data", (d) => { ctx.dbgOut += d.toString("utf8"); });
  dbg.stderr.on("data", (d) => { ctx.dbgErr += d.toString("utf8"); });

  let telnet = null;
  try {
    check(
      "interactive lpcdbg attaches",
      await waitFor(() => ctx.dbgOut.includes("connected to 127.0.0.1:" + dbgPort), 10000),
      ctx.dbgOut + ctx.dbgErr
    );

    telnet = net.connect(telnetPort, "127.0.0.1");
    ctx.telnet = telnet;
    telnet.on("error", () => null);
    telnet.on("data", (d) => { ctx.mudOut += d.toString("latin1"); });
    await waitFor(() => ctx.mudOut.length > 0, 10000);

    await testInteractiveSession(ctx, bpCallerLine, stepLine);
    await testAsyncCoroutine(ctx);

    dbg.stdin.write("q\n");
    const exitCode = await waitForClose(dbg, 5000);
    check("lpcdbg exits 0 on quit", exitCode === 0, "code=" + exitCode);
  } finally {
    if (telnet) {
      runSilent(() => telnet.destroy());
    }
    killQuiet(dbg);
  }
}

function reportAndExit() {
  const failed = checks.filter((c) => !c.ok);
  const summary = `${checks.length - failed.length}/${checks.length} lpcdbg smoke checks passed\n`;
  process.stdout.write("\n" + summary);
  process.exit(failed.length ? 1 : 0);
}

async function main() {
  process.chdir(suiteDir);
  const dbgPort = await pickFreePort();
  const { drv, telnetPort, getLog } = startDriver(dbgPort);
  const onSig = () => {
    killQuiet(drv);
    cleanupCfg();
    process.exit(130);
  };
  process.once("SIGINT", onSig);
  process.once("SIGTERM", onSig);

  try {
    const booted = await waitFor(
      () => getLog().includes("Initializations complete") &&
            getLog().includes(`127.0.0.1:${dbgPort}`),
      45000
    );
    check("driver boots with DAP listener", booted, getLog().slice(-400));
    if (booted) {
      await testBadToken(dbgPort);
      await testRunningIntrospection(dbgPort);
      await runLiveInteractiveSuite(dbgPort, telnetPort);
    }
  } finally {
    process.removeListener("SIGINT", onSig);
    process.removeListener("SIGTERM", onSig);
    killQuiet(drv);
    await waitFor(() => drv.exitCode !== null || drv.signalCode !== null, 5000);
    cleanupCfg();
  }

  reportAndExit();
}

main().catch((err) => {
  process.stderr.write("lpcdbg-smoke fatal: " + String(err) + "\n");
  process.exit(2);
});
