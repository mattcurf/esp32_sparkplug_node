# SPDX-License-Identifier: Apache-2.0
"""Exercise the native runner against a minimal loopback MQTT peer, not the TCK."""
import select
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

    def handshake(self, conn, stream, version, host=False):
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
        for i in range(3 if host else 2):  # NCMD, DCMD and optional STATE
            header, subscribe = packet(stream)
            self.assertEqual(header, b'\x82')
            if i == 2:
                self.assertIn(b'spBv1.0/STATE/host-1', subscribe)
            if version == 5:
                conn.sendall(b'\x90\x04' + subscribe[:2] + b'\x00\x01')
            else:
                conn.sendall(b'\x90\x03' + subscribe[:2] + b'\x01')

        return connect

    def check_session(self, node, conn, stream, version):
        self.handshake(conn, stream, version)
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

    def test_invalid_ports(self):
        with tempfile.TemporaryDirectory() as cwd:
            for ports in ('', '0', '1883,', ',1883', '1,,2', '1,65536', '1,x', '1,2,3,4,5,6,7,8,9'):
                self.assertEqual(subprocess.run([NODE, ports], cwd=cwd, timeout=2).returncode, 2)

    def test_broker_walk(self):
        for version in (4, 5):
            with self.subTest(version=version), socket.socket() as a, socket.socket() as b, \
                    socket.socket() as refused, tempfile.TemporaryDirectory() as cwd:
                for peer in (refused, a, b):
                    peer.bind(('127.0.0.1', 0))
                    if peer is not refused:
                        peer.listen()
                        peer.settimeout(5)
                # The first endpoint refuses TCP, so it should not consume a bdSeq.
                ports = ','.join(str(s.getsockname()[1]) for s in (refused, a, b))
                args = ['--mqtt5'] if version == 5 else []
                node = subprocess.Popen([NODE, *args, ports, 'lab', 'dev', 'host-1'], cwd=cwd)
                try:
                    for seq, peer in enumerate((a, b, a, b)):
                        conn, _ = peer.accept()
                        with conn, conn.makefile('rb') as stream:
                            conn.settimeout(8)
                            connect = self.handshake(conn, stream, version, host=True)
                            # Int64 datatype followed by the protobuf long_value field.
                            self.assertIn(b'bdSeq\x20\x04\x58' + bytes([seq]), connect)
                            if seq == 2:
                                self.send_state(conn, version, 'true', 99)  # stale on A; wait for timeout
                                self.assertIn(b'/NDEATH/', packet(stream)[1])
                                self.assertEqual(packet(stream)[0], b'\xe0')
                                continue
                            self.assertFalse(select.select([conn, a, b], [], [], 0.15)[0])
                            # B's retained online message predates A's offline message.
                            self.send_state(conn, version, 'true', 100 if peer is a else 50)
                            birth = packet(stream)[1]
                            self.assertIn(b'/NBIRTH/', birth)
                            self.assertIn(b'\x20\x04\x58' + bytes([seq]), birth)
                            self.assertIn(b'/DBIRTH/', packet(stream)[1])
                            if seq == 1:
                                continue  # lose TCP on B
                            if seq == 0:
                                self.send_state(conn, version, 'false', 101)
                            else:
                                node.terminate()
                            deaths = []
                            while True:
                                header, body = packet(stream)
                                if header == b'\xe0':
                                    break
                                if b'DEATH/' in body:
                                    deaths.append(body.split(b'/')[2])
                            self.assertEqual(deaths, [b'DDEATH', b'NDEATH'])
                            self.assertEqual(stream.read(1), b'')
                    self.assertEqual(node.wait(timeout=5), 0)
                    key = Path(cwd) / f'.bdseq-{refused.getsockname()[1]}-lab'
                    self.assertEqual(key.read_bytes(), b'\x04')
                finally:
                    if node.poll() is None:
                        node.kill()
                        node.wait()

    @staticmethod
    def send_state(conn, version, online, timestamp):
        topic = b'spBv1.0/STATE/host-1'
        body = len(topic).to_bytes(2, 'big') + topic + (b'\x00' if version == 5 else b'')
        body += f'{{"online":{online},"timestamp":{timestamp}}}'.encode()
        conn.sendall(bytes([0x31, len(body)]) + body)


if __name__ == '__main__':
    unittest.main()
