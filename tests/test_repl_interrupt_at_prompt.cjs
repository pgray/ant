// A Ctrl-C sent the moment a prompt appears must answer that prompt, not get
// lost while the line reader starts up.
const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

if (process.platform === 'win32') {
  console.log('skipping REPL pty test on win32');
  process.exit(0);
}

const script = `
import os, select, signal, sys, time

ROUNDS = 20
pid, master = os.forkpty()
if pid == 0:
    os.execv(sys.argv[1], [sys.argv[1], '--no-color'])

prompt = b'\\xe2\\x9d\\xaf\\x1b[0m '
buf = bytearray()
sent = 0
exit_code = None
deadline = time.time() + 15.0

while time.time() < deadline:
    done, status = os.waitpid(pid, os.WNOHANG)
    if done == pid:
        exit_code = os.waitstatus_to_exitcode(status)
        break
    if master in select.select([master], [], [], 0.05)[0]:
        try:
            buf.extend(os.read(master, 4096))
        except OSError:
            continue
    # Echoed input repaints the prompt, so count a prompt only at the end of the output.
    if sent < ROUNDS and buf.count(b'press Ctrl+C again') == sent and bytes(buf).endswith(prompt):
        os.kill(pid, signal.SIGINT)
        sent += 1
        while buf.count(b'press Ctrl+C again') < sent and time.time() < deadline:
            if master in select.select([master], [], [], 0.05)[0]:
                buf.extend(os.read(master, 4096))
        while not bytes(buf).endswith(prompt) and time.time() < deadline:
            if master in select.select([master], [], [], 0.05)[0]:
                buf.extend(os.read(master, 4096))
        os.write(master, b'.exit\\r' if sent == ROUNDS else b'0\\r')

if exit_code is None:
    os.kill(pid, signal.SIGKILL)
    os.waitpid(pid, 0)
print(sent, buf.count(b'press Ctrl+C again'), exit_code)
`;

const home = fs.mkdtempSync(path.join(os.tmpdir(), 'ant-repl-sigint-'));
const env = { ...process.env, HOME: home, XDG_STATE_HOME: home, XDG_DATA_HOME: home, NO_COLOR: '1' };
const result = spawnSync('python3', ['-c', script, process.execPath], { encoding: 'utf8', timeout: 20000, env });
fs.rmSync(home, { recursive: true, force: true });

if (result.error && result.error.code === 'ENOENT') {
  console.log('skipping REPL pty test because `python3` is unavailable');
  process.exit(0);
}
assert.strictEqual(result.stdout.trim(), '20 20 0', result.stderr);
console.log('REPL interrupts at the prompt ok');
