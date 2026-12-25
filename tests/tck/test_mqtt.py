# SPDX-License-Identifier: Apache-2.0
"""Exercise the native runner against a minimal loopback MQTT peer, not the TCK."""
import socket
import subprocess
import tempfile
import unittest
from pathlib import Path


NODE = Path(__file__).resolve().parents[2] / 'build/tck/linux-node'


def packet(stream):
    header = stream.read(1)
    length = 0
    for shift in range(0, 28, 7):
        byte = stream.read(1)[0]
        length |= (byte & 127) << shift
        if byte < 128:
            return header, stream.read(length)
    raise ValueError('invalid MQTT remaining length')


class SessionTest(unittest.TestCase):
    def test_session(self):
        for version in (4, 5):
            with self.subTest(version=version), socket.socket() as listener, tempfile.TemporaryDirectory() as cwd:
                listener.bind(('127.0.0.1', 0))
                listener.listen()
                listener.settimeout(5)
                args = ['--mqtt5'] if version == 5 else []
                node = subprocess.Popen([NODE, *args, str(listener.getsockname()[1]), 'lab', 'dev'], cwd=cwd)
                try:
                    conn, _ = listener.accept()
                    with conn, conn.makefile('rb') as stream:
                        conn.settimeout(5)
                        self.check_session(node, conn, stream, version)
                    self.assertEqual(node.wait(timeout=5), 0)
                finally:
                    if node.poll() is None:
                        node.kill()
                        node.wait()

    def check_session(self, node, conn, stream, version):
        header, connect = packet(stream)
        self.assertEqual(header, b'\x10')
        # Clean session/start, QoS 1 non-retained Will.
        self.assertEqual(connect[:8], b'\x00\x04MQTT' + bytes([version, 0x0e]))
        self.assertIn(b'spBv1.0/home/NDEATH/lab', connect)
        if version == 5:
            # libmosquitto may add Receive Maximum; omitted Session Expiry means zero.
            properties = connect[11:11 + connect[10]]
            self.assertRegex(properties, rb'\A(?:\x21[\s\S]{2})?\Z')
            conn.sendall(b'\x20\x03\x00\x00\x00')
        else:
            conn.sendall(b'\x20\x02\x00\x00')
        for _ in range(2):  # NCMD and DCMD
            header, subscribe = packet(stream)
            self.assertEqual(header, b'\x82')
            if version == 5:
                conn.sendall(b'\x90\x04' + subscribe[:2] + b'\x00\x01')
            else:
                conn.sendall(b'\x90\x03' + subscribe[:2] + b'\x01')

        deaths = []
        for _ in range(16):
            header, body = packet(stream)
            if header == b'\xe0':
                break
            self.assertEqual(header, b'\x30')
            topic = body[2:2 + int.from_bytes(body[:2], 'big')]
            kind = topic.split(b'/')[2]
            if kind == b'DBIRTH':
                node.terminate()
            if kind in (b'DDEATH', b'NDEATH'):
                deaths.append(kind)
        self.assertEqual(header, b'\xe0')
        self.assertEqual(deaths, [b'DDEATH', b'NDEATH'])
        if version == 5:
            self.assertIn(body, (b'\x04', b'\x04\x00'))
        else:
            self.assertEqual(body, b'')


if __name__ == '__main__':
    unittest.main()
