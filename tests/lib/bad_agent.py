"""bad_agent.py SOCKET KEY.pub: an ssh-agent that says it has the key, and signs with noise."""
import base64
import os
import socket
import struct
import sys


def string(b):
    return struct.pack(">I", len(b)) + b


path, pub = sys.argv[1:3]
kind, blob = open(pub).read().split()[:2]
blob = base64.b64decode(blob)
server = socket.socket(socket.AF_UNIX)
server.bind(path)
server.listen(4)
while True:
    c, _ = server.accept()
    while True:
        head = c.recv(4, socket.MSG_WAITALL)
        if len(head) < 4:
            break
        msg = c.recv(struct.unpack(">I", head)[0], socket.MSG_WAITALL)
        if msg[0] == 11:        # which keys
            c.sendall(string(b"\x0c" + struct.pack(">I", 1) + string(blob) + string(b"bad")))
        elif msg[0] == 13:      # sign
            c.sendall(string(b"\x0e" + string(string(kind.encode()) + string(os.urandom(64)))))
        else:
            c.sendall(string(b"\x05"))
