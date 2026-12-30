"""A second process keeps items/lock until after Stop or shutdown."""
import fcntl
from http.server import BaseHTTPRequestHandler, HTTPServer
import threading
import json
from pathlib import Path
import signal
from socketserver import TCPServer
import subprocess
import sys
import tempfile
import time
import unittest

BINARY = sys.argv.pop(1)


class LoopbackServer(HTTPServer):
    def server_bind(self):
        # HTTPServer normally does a reverse DNS lookup even for 127.0.0.1.
        TCPServer.server_bind(self)
        self.server_name, self.server_port = self.server_address


class Pages(BaseHTTPRequestHandler):
    def do_POST(self):
        msg = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        result = {'tools': []} if msg['method'] == 'tools/list' else {}
        body = json.dumps(dict(jsonrpc='2.0', id=msg['id'], result=result)).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)
        self.server.called.set()

    def log_message(self, *_):
        pass


class ListLock(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.proc = subprocess.Popen([BINARY, 'gecko', 'local', tmp.name],
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.addCleanup(self.close)
        self.assertEqual(self.proc.stdout.readline().strip(), 'skink-agent 0.2.0')
        self.send(1, 'initialize', protocolVersion=1,
                  _meta={'skink': {'severalTasks': self._testMethodName.endswith('_several')}})
        self.reply(1)['result']
        server = LoopbackServer(('127.0.0.1', 0), Pages)
        self.called = server.called = threading.Event()
        thread = threading.Thread(target=server.serve_forever, args=(0.02,))
        thread.start()
        self.addCleanup(server.server_close)
        self.addCleanup(thread.join)
        self.addCleanup(server.shutdown)
        pages = dict(name='pages', url=f'http://127.0.0.1:{server.server_port}/mcp',
                     headers=[dict(name='Authorization', value='Bearer fixture')])
        self.send(2, 'session/new', cwd=tmp.name, mcpServers=[pages])
        self.sid = self.reply(2)['result']['sessionId']
        self.send(3, 'skink/suggestions')
        self.idea = self.reply(3)['result']['suggestions'][0]['identifier']

        def timeout(*_):
            self.fail('still waiting for the lock holder')

        previous = signal.signal(signal.SIGALRM, timeout)
        self.addCleanup(signal.signal, signal.SIGALRM, previous)
        signal.alarm(6)
        self.addCleanup(signal.alarm, 0)

    def close(self):
        self.proc.stdin.close()
        try:
            self.assertEqual(self.proc.wait(timeout=5), 0)
        finally:
            if self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait()
            self.proc.stdout.close()

    def send(self, number, method, **params):
        print(json.dumps(dict(jsonrpc='2.0', method=method, id=number, params=params)),
              file=self.proc.stdin, flush=True)

    def reply(self, number):
        for line in self.proc.stdout:
            msg = json.loads(line)
            if 'method' not in msg:
                self.assertEqual(msg['id'], number, msg)
                return msg
        self.fail('agent exited before reply')

    def hold(self):
        lock = (self.root / 'items/lock').open('a')
        self.addCleanup(lock.close)
        fcntl.flock(lock, fcntl.LOCK_EX)
        return lock

    def prompt(self):
        self.called.clear()
        self.send(4, 'session/prompt', sessionId=self.sid,
                  prompt=[{'type': 'text', 'text': 'wait-please'}])
        # The reader has handed the prompt to a worker.
        self.send(5, 'initialize', protocolVersion=1)
        self.reply(5)
        self.assertTrue(self.called.wait(2), 'worker never listed page tools')
        time.sleep(0.1)  # let it reach the archive check after tools/list

    def test_stop(self):
        with self.hold():
            self.prompt()
            self.send(None, 'session/cancel', sessionId=self.sid)
            self.assertEqual(self.reply(4)['result']['stopReason'], 'cancelled')

    test_stop_several = test_stop

    def test_refuse(self):
        self.send(6, 'skink/items', action='add', text='keep')
        item = self.reply(6)['result']['item']['identifier']
        self.prompt()
        with self.hold():
            start = time.monotonic()
            for n in range(40):
                self.send(10+n, 'skink/drafts')
            for n in range(40):
                self.assertEqual(self.reply(10+n)['error']['data']['reason'], 'items_unreadable')
            self.assertLess(time.monotonic() - start, 1.5)
            print('{"jsonrpc":"2.0","id":50,"method":"skink/items","params":[]}',
                  file=self.proc.stdin, flush=True)
            self.assertIn('error', self.reply(50))
            self.send(51, 'skink/items', action='remove', id=item)
            self.assertIn('error', self.reply(51))
            self.send(52, 'skink/items', action='update', id=item, page=None, closedPage=True)
            self.assertEqual(self.reply(52)['error']['data']['reason'], 'items_unreadable')
            self.send(53, 'skink/suggestions', action='accept', id=self.idea)
            self.assertIn('error', self.reply(53))
            self.send(None, 'session/cancel', sessionId=self.sid)
            self.assertEqual(self.reply(4)['result']['stopReason'], 'cancelled')
        self.send(54, 'skink/items')
        self.assertEqual([i['identifier'] for i in self.reply(54)['result']['items']], [item])

    def test_quit(self):
        with self.hold():
            self.send(6, 'skink/items')
            self.proc.stdin.close()
            self.assertEqual(self.proc.wait(timeout=2), 0)

    def test_interrupted_accept(self):
        path = self.root / 'items/suggestions.json'
        before = path.read_bytes()
        self.send(6, 'skink/suggestions', action='accept', id=self.idea)
        item = self.reply(6)['result']['item']
        path.write_bytes(before)  # item committed; pick did not reach disk
        self.send(7, 'skink/suggestions', action='accept', id=self.idea)
        self.assertIn('error', self.reply(7))  # never tell the window to run twice
        self.send(8, 'skink/items')
        self.assertEqual(self.reply(8)['result']['items'], [item])


if __name__ == '__main__':
    unittest.main()
