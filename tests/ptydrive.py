#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""ptydrive.py SCENARIO COMMAND...: runs COMMAND with a terminal of its own (a pty this program holds the near end
of), plays the person at the keyboard for one scenario, and prints what came out, the command's status, and
whether the terminal was left as it was found. For tests/tty-gate.sh."""
import fcntl, os, pty, select, signal, struct, sys, termios, time

scenario, cmd = sys.argv[1], sys.argv[2:]
m, s = pty.openpty()
fcntl.ioctl(m, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 100, 0, 0))
before = termios.tcgetattr(s)
pid = os.fork()
if pid == 0:
    os.setsid()
    fcntl.ioctl(s, termios.TIOCSCTTY, 0)
    for fd in (0, 1, 2):
        os.dup2(s, fd)
    os.close(m)
    os.execvp(cmd[0], cmd)
out, step, status, t0 = b'', 0, None, time.time()


def pump(wait=0.1):
    global out
    r, _, _ = select.select([m], [], [], wait)
    if r:
        try:
            out += os.read(m, 4096)
        except OSError:
            return False
    return True


while time.time() - t0 < 25:
    alive = pump()
    if scenario == 'basic' and step == 0 and b'ready' in out:
        fcntl.ioctl(m, termios.TIOCSWINSZ, struct.pack('HHHH', 50, 120, 0, 0))
        time.sleep(0.3)
        os.write(m, b'\x03')
        step = 1
    if scenario == 'raw' and step == 0 and b'ready' in out:
        time.sleep(0.3)
        os.write(m, b'x')
        step = 1
    if scenario == 'eof' and step == 0:
        time.sleep(0.8)
        os.write(m, b'abc\n')
        time.sleep(0.3)
        os.write(m, b'\x04')
        step = 1
    if scenario == 'stop':
        if step == 0 and b'started' in out:
            time.sleep(0.3)
            os.write(m, b'\x1a')
            step = 1
        elif step == 1:
            p, st = os.waitpid(pid, os.WUNTRACED | os.WNOHANG)
            if p == pid and os.WIFSTOPPED(st):
                print('client-stopped')
                print('while-stopped-cooked %s' % bool(termios.tcgetattr(s)[3] & termios.ICANON))
                os.kill(pid, signal.SIGCONT)
                time.sleep(0.8)
                os.write(m, b'hello\n')
                step = 2
    if step != 1 or scenario != 'stop':
        p, st = os.waitpid(pid, os.WNOHANG)
        if p == pid:
            status = st
            for _ in range(5):
                pump(0.1)
            break
    if not alive:
        time.sleep(0.05)
if status is None:
    os.kill(pid, signal.SIGKILL)
    print('TIMEOUT')
print(out.decode(errors='replace').replace('\r', ''))
print('status %s' % (os.WEXITSTATUS(status) if status is not None and os.WIFEXITED(status) else status))
print('left-as-found %s' % (termios.tcgetattr(s)[3] == before[3]))
