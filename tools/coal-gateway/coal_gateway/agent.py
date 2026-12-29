"""Client for the agent protocol: multiplexed requests over one Transport."""
import os
import threading
import time

from .errors import AgentError, ToolError
from .frames import Decoder, FrameError, encode


def scaled(seconds):
    """A wall-clock wait stretched by $COAL_TIMEOUT_SCALE (default 1): coaltest sets it from the host load so a busy
    host makes the gateway wait longer instead of reporting a lost connection."""
    try:
        return seconds * max(1.0, float(os.environ.get("COAL_TIMEOUT_SCALE", "1")))
    except ValueError:
        return seconds


def checked_hello(msg):
    """agentd's hello with its two sizes in the range that works. The guest sent it: any program there can write to the link."""
    out = dict(msg)
    for key, low, high in (("fs_chunk", 1 << 10, 192 << 10), ("max_frame", 4 << 10, 256 << 10)):
        if type(out.get(key)) is int:
            out[key] = min(max(out[key], low), high)
        else:
            out.pop(key, None)                 # absent: its readers have defaults
    return out


class _Pending:
    __slots__ = ("done", "response")

    def __init__(self):
        self.done = threading.Event()
        self.response = None


class AgentClient:
    """Sends requests with fresh ids and hands each response to its caller, whatever the order.

    Any number of threads may call request() at the same time; agentd answers slow requests (exec,
    job.wait) when they finish and the fast ones in between. Unsolicited events (hello, job.exit,
    rlimit, link_error) go to the listeners.
    """

    def __init__(self, transport):
        self.transport = transport
        self.lock = threading.Lock()           # guards the fields below; never held while waiting for the guest
        self.wlock = threading.RLock()         # serialises frame writes (a write may wait for flow-control credit); a freeze holds it
        self.upload_lock = threading.Lock()    # one chunked upload at a time: agentd holds one, a second would end the first
        self.read_ahead = False                # True: the link holds guest output back for a slow reader, so several replies
                                               # may be on their way at once (a QEMU virtconsole drops what does not fit)
        self.connected = False
        self.next_id = 1
        self.pending = {}
        self.listeners = []
        self.hello = {}                        # last hello event
        self.boot_seq = 0                      # counts hello events (for the run log)
        self.life = os.urandom(4).hex()        # names this run of agentd, or this copy of one: agentd counts its jobs from 1 in each
        self.top_job = 0                       # the highest job id given out under that name
        self.inherited = {}                    # name -> highest job id: the lives this one was copied from, up to the copy
        self.end_reason = ""                   # why the last connection ended
        self.explain = None                    # optional callable: more about the other end (QEMU's fate)
        self.cond = threading.Condition(self.lock)

    # -- connection ---------------------------------------------------------

    def connect(self, timeout=5.0):
        with self.lock:
            if self.connected:
                return
        self.transport.connect(timeout)
        with self.lock:
            self.connected = True
        threading.Thread(target=self._reader, daemon=True).start()

    def close(self):
        with self.lock:
            was, self.connected = self.connected, False
        if was:
            self.transport.close()
        self._fail_pending()

    def _fail_pending(self):
        with self.lock:
            waiting = list(self.pending.values())
            self.pending.clear()
        for p in waiting:
            p.done.set()                       # response stays None: "connection lost"

    def _reader(self):
        decoder = Decoder()
        reason = "end of stream: the other end closed the connection"
        try:
            while True:
                data = self.transport.recv()
                if not data:
                    break
                for msg in decoder.feed(data):
                    self._dispatch(msg)
        except FrameError as e:
            reason = "bad frame from agentd: %s" % e
        except OSError as e:
            reason = "read failed: %s" % e
        except AttributeError:
            reason = "connection closed locally"
        except Exception as e:                 # noqa: BLE001 - whatever the guest sent, the callers must hear that the link ended
            reason = "bad message from agentd: %s: %s" % (type(e).__name__, str(e)[:200])
        with self.lock:
            self.end_reason = reason
            self.connected = False
        self.transport.close()
        self._fail_pending()
        with self.cond:
            self.cond.notify_all()

    def _dispatch(self, msg):
        if msg.get("event") == "rx":               # flow-control credit of a recorded link: not an event for anybody else
            credited = getattr(self.transport, "credited", None)
            if credited:
                credited(int(msg.get("n", 0)))
            return
        if "event" in msg:
            with self.cond:
                if msg["event"] == "hello":
                    self.hello = checked_hello(msg)
                    self.boot_seq += 1
                    self.life, self.top_job, self.inherited = os.urandom(4).hex(), 0, {}
                    self.cond.notify_all()
                listeners = list(self.listeners)
            for fn in listeners:
                try:
                    fn(msg)
                except Exception:              # a listener must not kill the reader
                    pass
            return
        with self.lock:
            p = self.pending.pop(msg.get("id"), None)
        if p:
            p.response = msg
            p.done.set()

    def add_listener(self, fn):
        with self.lock:
            self.listeners.append(fn)

    # -- job handles --------------------------------------------------------

    def job_handle(self, n):
        """The handle of job n for a client."""
        with self.lock:
            self.top_job = max(self.top_job, n)
            return "j%s-%d" % (self.life, n)

    def lives(self):
        """What a copy of the guest made now inherits. Jobs that start later, here or there, are others with the same numbers."""
        with self.lock:
            return dict(self.inherited, **{self.life: self.top_job})

    def has_job(self, life, n):
        with self.lock:
            return life == self.life or n <= self.inherited.get(life, 0)

    # -- requests -----------------------------------------------------------

    def lost(self):
        """The message for a request that was cut off: why the link ended and what became of the guest."""
        text = "connection to Coal was lost: %s" % (self.end_reason or "closed locally")
        try:
            extra = self.explain() if self.explain else ""
        except Exception as e:                  # noqa: BLE001 - diagnostics must not hide the error
            extra = "(no diagnosis: %s)" % e
        return text + ("\n" + extra if extra else "")

    def _send(self, op, fields):
        # A send on a flow-controlled link waits for the guest to take each piece, and the credit arrives on the reader
        # thread behind whatever else the guest sent first (an event, a response). So the reader must never wait for a lock
        # that a sender holds across that wait: self.lock is released before the write, and writes take their own lock.
        with self.lock:
            rid = self.next_id
            self.next_id += 1
            p = self.pending[rid] = _Pending()
            data = encode(dict(id=rid, op=op, **fields), self.hello.get("max_frame", 256 * 1024))
        try:
            with self.wlock:
                self.transport.send(data)
        except (OSError, AttributeError):
            with self.lock:
                self.pending.pop(rid, None)
            raise
        return rid, p

    def request(self, op, timeout=15.0, cancel=None, **fields):
        """Sends one request and returns the response fields; raises ToolError / AgentError.

        If the threading.Event `cancel` is set while waiting, agentd is asked to cancel the request
        (exec only) and the call keeps waiting for its answer.
        """
        return self.result(self.send(op, **fields), timeout, cancel)

    def send(self, op, **fields):
        """The first half of request(): sends and returns a handle for result(). Several requests may be sent before
        their results are collected; agentd runs them in the order sent."""
        try:
            self.connect()
        except OSError as e:
            raise ToolError("cannot reach agentd on its link (%s). Is Coal booted?" % e)
        try:
            return self._send(op, fields)
        except FrameError as e:
            raise ToolError(str(e))
        except (OSError, AttributeError):
            self.close()
            raise ToolError(self.lost() + "\nretry or call coal_boot")

    def forget(self, sent):
        """Drops requests whose results nobody will collect (their answers, if any come, are discarded)."""
        with self.lock:
            for rid, _ in sent:
                self.pending.pop(rid, None)

    def result(self, sent, timeout=15.0, cancel=None):
        """The second half of request(): waits for the answer to a request made with send()."""
        rid, p = sent
        timeout = scaled(timeout)
        deadline = time.monotonic() + timeout
        cancelled = False
        while not p.done.wait(0.05 if cancel is not None else max(0.0, deadline - time.monotonic())):
            if cancel is not None and cancel.is_set() and not cancelled:
                cancelled = True
                deadline = min(deadline, time.monotonic() + 10)
                try:
                    self._send("cancel", {"target": rid})
                except (OSError, FrameError):
                    pass
            if time.monotonic() >= deadline:
                break
        if not p.done.is_set():
            with self.lock:
                self.pending.pop(rid, None)
            extra = self.explain() if self.explain else ""
            raise ToolError("no answer from agentd within %.0fs (is it running? see coal_kernel_log)%s"
                            % (timeout, "\n" + extra if extra else ""))
        resp = p.response
        if resp is None:
            raise ToolError(self.lost())
        if not resp.get("ok"):
            raise AgentError(resp.get("error"))
        return resp

    def wait_ready(self, timeout, alive=lambda: True):
        """Pings until agentd answers; returns True on success."""
        return wait_any_ready([self], timeout, alive) is self


def wait_any_ready(clients, timeout, alive=lambda: True):
    """Pings every client until agentd answers on one of them and returns that client, or None after `timeout` seconds or
    when alive() turns false. A guest's agentd serves one link, chosen when it starts (the virtio console, or the serial
    port when the guest has no console); the host cannot know which before it answers. Each round pings all the links at
    once, so the second link costs the first no time."""
    end = time.monotonic() + scaled(timeout)
    while time.monotonic() < end and alive():
        sent = []
        for c in clients:
            try:
                c.connect()
                sent.append((c,) + c._send("ping", {}))
            except (OSError, AttributeError, FrameError):
                c.close()
        round_end = time.monotonic() + scaled(0.3)
        winner = None
        while sent and winner is None and time.monotonic() < round_end:
            for c, _, p in sent:
                if p.done.is_set() and p.response and p.response.get("ok"):
                    winner = c
                    break
            else:
                if all(p.done.is_set() for _, _, p in sent):   # every link ended (connection lost): try again
                    break
                time.sleep(0.002)
        for c, rid, _ in sent:
            with c.lock:
                c.pending.pop(rid, None)
        if winner is not None:
            try:
                if not winner.hello:                   # its hello event went out before this end was connected
                    described = winner.request("hello", timeout=2.0)
                    with winner.lock:
                        winner.hello = winner.hello or checked_hello({k: v for k, v in described.items() if k not in ("id", "ok")})
                return winner
            except ToolError:
                pass
        time.sleep(0.05)
    return None
