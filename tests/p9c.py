#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""p9c.py SOCKET [aname=NAME] COMMAND...: a 9P2000 client for the gates, one
connection, the commands in order:
  ls PATH | cat PATH | write PATH TEXT | rwrite PATH TEXT (open for reading, then write) | post TEXT (write "new", read the ID on
  the same open) | mkdir PATH | rm PATH | wait PATH SECONDS (a read that waits)
Prints each result on a line; an error as "ERR text"."""
import socket
import struct
import sys


class C:
    def __init__(self, path, aname):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(path)
        self.next = 1
        self.rpc(100, struct.pack('<I', 65536) + self.st('9P2000'))
        self.rpc(104, struct.pack('<II', 0, 0xffffffff) + self.st('sg') + self.st(aname))

    @staticmethod
    def st(s):
        b = s.encode() if isinstance(s, str) else s
        return struct.pack('<H', len(b)) + b

    def rpc(self, t, body, timeout=5):
        self.s.settimeout(timeout)
        self.s.sendall(struct.pack('<IBH', 7 + len(body), t, 1) + body)
        buf = b''
        while len(buf) < 4 or len(buf) < struct.unpack('<I', buf[:4])[0]:
            got = self.s.recv(70000)
            if not got:
                raise OSError('connection closed')
            buf += got
        if buf[4] == 107:
            raise OSError(buf[9:9 + struct.unpack('<H', buf[7:9])[0]].decode())
        return buf[7:]

    def walk(self, path):
        names = [n for n in path.split('/') if n]
        fid = self.next
        self.next += 1
        r = self.rpc(110, struct.pack('<IIH', 0, fid, len(names)) + b''.join(self.st(n) for n in names))
        if struct.unpack('<H', r[:2])[0] != len(names):
            raise OSError('not found')
        return fid

    def clunk(self, fid):
        self.rpc(120, struct.pack('<I', fid))

    def read(self, fid, off=0, count=60000, timeout=5):
        r = self.rpc(116, struct.pack('<IQI', fid, off, count), timeout)
        return r[4:4 + struct.unpack('<I', r[:4])[0]]

    def write(self, fid, data, off=0):
        for i in range(0, max(len(data), 1), 60000):   # (a message holds so much)
            part = data[i:i + 60000]
            self.rpc(118, struct.pack('<IQI', fid, off + i, len(part)) + part)


def main():
    args = sys.argv[2:]
    aname = ''
    if args and args[0].startswith('aname='):
        aname = args.pop(0)[6:]
    try:
        c = C(sys.argv[1], aname)
    except OSError as e:
        print('ERR connect: %s' % e)
        return
    while args:
        cmd = args.pop(0)
        try:
            if cmd == 'ls':
                fid = c.walk(args.pop(0))
                c.rpc(112, struct.pack('<IB', fid, 0))
                data, names = c.read(fid), []
                while data:
                    size = struct.unpack('<H', data[:2])[0]
                    n = struct.unpack('<H', data[41:43])[0]
                    names.append(data[43:43 + n].decode())
                    data = data[2 + size:]
                c.clunk(fid)
                print(' '.join(sorted(names)))
            elif cmd == 'cat':
                fid = c.walk(args.pop(0))
                c.rpc(112, struct.pack('<IB', fid, 0))
                print(c.read(fid).decode(errors='replace').rstrip('\n').replace('\n', '|'))
                c.clunk(fid)
            elif cmd == 'write':
                fid = c.walk(args.pop(0))
                c.rpc(112, struct.pack('<IB', fid, 0x11))
                c.write(fid, args.pop(0).encode().decode('unicode_escape').encode('latin-1'))
                c.clunk(fid)
                print('ok')
            elif cmd == 'rwrite':   # opened for READING, then written: must be refused
                fid = c.walk(args.pop(0))
                c.rpc(112, struct.pack('<IB', fid, 0))
                c.write(fid, args.pop(0).encode())
                c.clunk(fid)
                print('written')
            elif cmd == 'post':
                fid = c.walk('new')
                c.rpc(112, struct.pack('<IB', fid, 2))
                c.write(fid, args.pop(0).encode().decode('unicode_escape').encode('latin-1'))
                print(c.read(fid).decode().strip())
                c.clunk(fid)
            elif cmd == 'mkdir':
                path = args.pop(0)
                fid = c.walk(path.rsplit('/', 1)[0] if '/' in path else '')
                c.rpc(114, struct.pack('<I', fid) + c.st(path.rsplit('/', 1)[-1]) + struct.pack('<IB', 0x80000000 | 0o700, 0))
                c.clunk(fid)
                print('ok')
            elif cmd == 'rm':
                c.rpc(122, struct.pack('<I', c.walk(args.pop(0))))
                print('ok')
            elif cmd == 'wait':
                fid = c.walk(args.pop(0))
                c.rpc(112, struct.pack('<IB', fid, 0))
                if args and args[0] == 'after':   # wait PATH after CMD... : the read is open before the rest runs
                    args.pop(0)
                    import subprocess
                    subprocess.run(args.pop(0), shell=True, check=False)
                print(c.read(fid, timeout=float(args.pop(0))).decode().rstrip('\n').replace('\n', '|'))
        except (OSError, socket.timeout) as e:
            print('ERR %s' % (e or 'timeout'))


main()
