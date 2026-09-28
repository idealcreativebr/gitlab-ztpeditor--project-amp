"""PCSX2 PINE client (session 21): read or write EE memory of a running PCSX2.

Usage: pine.py read32 <addr> | write32 <addr> <value> | wait <addr> <value> [timeout_s]

Needs EnablePINE = true in PCSX2.ini (slot 28011). Messages are [u32 total size][u8 opcode][args];
replies [u32 size][u8 result (0 = ok)][data]. Opcodes: MsgRead32 = 2, MsgWrite32 = 6.
"""
import socket
import struct
import sys
import time

PORT = 28011


def request(payload):
    s = socket.create_connection(('127.0.0.1', PORT), timeout=5)
    try:
        s.sendall(struct.pack('<I', len(payload) + 4) + payload)
        head = b''
        while len(head) < 4:
            head += s.recv(4 - len(head))
        size = struct.unpack('<I', head)[0]
        body = b''
        while len(body) < size - 4:
            body += s.recv(size - 4 - len(body))
        return body
    finally:
        s.close()


def read32(addr):
    body = request(struct.pack('<BI', 2, addr))
    if body[0] != 0:
        raise RuntimeError('PINE read failed')
    return struct.unpack('<I', body[1:5])[0]


def write32(addr, value):
    body = request(struct.pack('<BII', 6, addr, value & 0xFFFFFFFF))
    if body[0] != 0:
        raise RuntimeError('PINE write failed')


def main():
    cmd = sys.argv[1]
    addr = int(sys.argv[2], 0)
    if cmd == 'read32':
        print('0x%08X' % read32(addr))
    elif cmd == 'write32':
        write32(addr, int(sys.argv[3], 0))
        print('wrote 0x%08X = 0x%08X, reads back 0x%08X' % (addr, int(sys.argv[3], 0) & 0xFFFFFFFF, read32(addr)))
    elif cmd == 'wait':
        want = int(sys.argv[3], 0) & 0xFFFFFFFF
        timeout = float(sys.argv[4]) if len(sys.argv) > 4 else 60.0
        end = time.time() + timeout
        while time.time() < end:
            v = read32(addr)
            if v == want:
                print('0x%08X == 0x%08X' % (addr, want))
                return
            time.sleep(0.25)
        print('timeout: 0x%08X = 0x%08X' % (addr, read32(addr)))
        sys.exit(1)


if __name__ == '__main__':
    main()
