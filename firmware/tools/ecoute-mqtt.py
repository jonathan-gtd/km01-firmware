#!/usr/bin/env python3
"""Écoute MQTT minimale (3.1.1, sans dépendance) : affiche chaque message de km01/#.
Usage : ecoute-mqtt.py [fichier mqtt.conf]   (par défaut ../secrets/mqtt.conf ; identifiant <TOPIC>-ecoute)"""
import socket, struct, sys, time
import os
conf = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'secrets', 'mqtt.conf')
c = dict(l.split('=', 1) for l in open(conf).read().split())
def s(x): x = x.encode(); return struct.pack('>H', len(x)) + x
def rlen(n):
    out = b''
    while True:
        d = n % 128; n //= 128
        out += bytes([d | (0x80 if n else 0)])
        if not n: return out
k = socket.create_connection((c['HOST'], int(c['PORT'])), 10)
body = s('MQTT') + bytes([4, 0xC2]) + struct.pack('>H', 60) + s(c.get('TOPIC', 'km01') + '-ecoute') + s(c['USER']) + s(c['PASS'])
k.send(bytes([0x10]) + rlen(len(body)) + body)
assert k.recv(4)[3] == 0, 'connexion refusée'
sub = struct.pack('>H', 1) + s(c.get('TOPIC', 'km01') + '/#') + b'\x00'
k.send(bytes([0x82]) + rlen(len(sub)) + sub)
k.settimeout(30); buf = b''
print('écoute de', c.get('TOPIC', 'km01') + '/#', flush=True)
while True:
    try:
        d = k.recv(4096)
        if not d: break
        buf += d
    except socket.timeout:
        k.send(b'\xc0\x00'); continue          # PINGREQ
    while len(buf) >= 2:
        n, m, i = 0, 1, 1
        while buf[i] & 0x80: n += (buf[i] & 0x7f) * m; m *= 128; i += 1
        n += (buf[i] & 0x7f) * m; i += 1
        if len(buf) < i + n: break
        t, p = buf[0], buf[i:i + n]; buf = buf[i + n:]
        if t >> 4 == 3:
            tl = struct.unpack('>H', p[:2])[0]; off = 2 + tl + (2 if (t >> 1) & 3 else 0)
            print(time.strftime('%H:%M:%S'), p[2:2 + tl].decode(), p[off:].decode(errors='replace'), flush=True)
