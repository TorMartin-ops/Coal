"""MCP over stdio: one JSON-RPC message per line on stdin, one per line on stdout."""
import json
import queue
import sys
import threading

from .mcp import INVALID_REQUEST, PARSE_ERROR, error_response


class Pool:
    """Up to `workers` threads that run submitted calls, started when no idle one is there: what ThreadPoolExecutor did
    here, without concurrent.futures and the logging package it imports (about 2.4 MiB of every gateway process)."""

    def __init__(self, workers):
        self.workers, self.q, self.threads = workers, queue.SimpleQueue(), []
        self.idle = threading.Semaphore(0)
        self.lock = threading.Lock()

    def submit(self, fn, *args):
        self.q.put((fn, args))
        if self.idle.acquire(blocking=False):           # an idle worker takes it
            return
        with self.lock:
            if len(self.threads) < self.workers:
                t = threading.Thread(target=self._work, name="stdio-%d" % len(self.threads))
                self.threads.append(t)
                t.start()

    def _work(self):
        while True:
            item = self.q.get()
            if item is None:
                return
            fn, args = item
            try:
                fn(*args)
            except Exception:                               # noqa: BLE001 - as an executor's future would: the call's own business
                pass
            item = fn = args = None
            self.idle.release()

    def shutdown(self):
        """Calls that have not started are dropped; running ones finish; the threads end."""
        while True:
            try:
                self.q.get_nowait()
            except queue.Empty:
                break
        with self.lock:
            for _ in self.threads:
                self.q.put(None)


class StdioServer:
    def __init__(self, gateway, stdin=None, stdout=None):
        self.gateway = gateway
        self.stdin = stdin or sys.stdin.buffer
        self.stdout = stdout or sys.stdout
        self.out_lock = threading.Lock()
        self.pool = Pool(8)

    def send(self, msg):
        # A file name that is no UTF-8 has lone surrogates in it; written as \udcXX they are still JSON.
        data = json.dumps(msg, separators=(",", ":"), ensure_ascii=False).encode("utf-8", "backslashreplace").decode() + "\n"
        with self.out_lock:
            self.stdout.write(data)
            self.stdout.flush()

    def handle(self, msg):
        response = self.gateway.handle(msg)
        if response is not None:
            self.send(response)

    def serve(self):
        for raw in self.stdin:
            raw = raw.strip()
            if not raw:
                continue
            try:
                msg = json.loads(raw)
            except ValueError:
                self.send(error_response(None, PARSE_ERROR, "Parse error"))
                continue
            if isinstance(msg, list):
                self.send(error_response(None, INVALID_REQUEST, "Batches are not supported"))
            elif not isinstance(msg, dict):
                self.send(error_response(None, INVALID_REQUEST, "Invalid Request"))
            else:
                self.pool.submit(self.handle, msg)
        self.pool.shutdown()
