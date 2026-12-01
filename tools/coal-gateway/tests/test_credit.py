"""Credit-paced sends (recorded sessions) must not stop the reader thread.

The gateway sends a request in small pieces and waits for the guest's "rx" credit after each. If the thread that sends holds a
lock the reader needs, any other message that arrives first (a job.exit event, a response) blocks the reader, the credit
that follows it in the stream is never seen, and the send fails after its timeout. This test plays the guest: it answers
every piece with an event and then the credit, which is the order a guest that has just ended a job produces."""
import json
import os
import socket
import struct
import sys
import tempfile
import threading
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from coal_gateway.agent import AgentClient  # noqa: E402
from coal_gateway.frames import Decoder  # noqa: E402
from coal_gateway.transport import parse_address  # noqa: E402


def frame(msg):
    b = json.dumps(msg).encode()
    return struct.pack("<I", len(b)) + b


class FakeGuest(threading.Thread):
    def __init__(self, path):
        super().__init__(daemon=True)
        self.srv = socket.socket(socket.AF_UNIX)
        self.srv.bind(path)
        self.srv.listen(1)

    def run(self):
        conn, _ = self.srv.accept()
        dec = Decoder()
        while True:
            d = conn.recv(4096)
            if not d:
                return
            conn.sendall(frame({"event": "job.exit", "job_id": 1}) + frame({"event": "rx", "n": len(d)}))
            for msg in dec.feed(d):
                conn.sendall(frame({"id": msg["id"], "ok": True, "pong": True}))


class CreditSend(unittest.TestCase):
    def test_an_event_ahead_of_the_credit_does_not_stall_the_send(self):
        d = tempfile.mkdtemp(prefix="credit-test-")
        path = os.path.join(d, "link.sock")
        FakeGuest(path).start()
        seen = []
        c = AgentClient(parse_address("unix:" + path))
        c.transport.credit = 12
        c.transport.credit_timeout = 5.0
        c.add_listener(seen.append)
        c.connect()
        for _ in range(3):
            self.assertTrue(c.request("ping", timeout=20)["pong"])
        self.assertGreaterEqual(len(seen), 3)
        c.close()


if __name__ == "__main__":
    import quiet
    quiet.main()
