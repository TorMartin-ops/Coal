"""Frames of the agent protocol: a u32 little-endian length, then that many bytes of JSON (a request may carry raw bytes behind it).

Pure functions and one incremental decoder; no I/O. See docs/agent-vm/protocol.md.
"""
import json
import struct

MAX_FRAME = 256 * 1024          # what agentd accepts; its hello event announces the real limit
_HEADER = struct.Struct("<I")


class FrameError(Exception):
    """The byte stream cannot be a sequence of frames (length beyond the limit)."""


class Base64(bytes):
    """A field value that is base64 text already (bytes): encode() puts it between quotes as it is. Its alphabet needs no
    escaping, and json.dumps scanning 128 KiB of it for characters to escape was most of the host's cost of an upload."""


class Raw(bytes):
    """A `data` field that travels as it is, behind the JSON object and a NUL; "raw" gives its length. Only for an agentd that
    announces it for the operation (fs_write_raw)."""


def encode(msg, max_frame=MAX_FRAME):
    if isinstance(msg.get("data"), Raw):
        data = msg["data"]
        head = json.dumps(dict({k: v for k, v in msg.items() if k != "data"}, raw=len(data)), separators=(",", ":")).encode("ascii")
        length = len(head) + 1 + len(data)
        if length > max_frame:
            raise FrameError("frame of %d bytes exceeds the limit of %d" % (length, max_frame))
        return b"".join((_HEADER.pack(length), head, b"\0", data))
    raw = [k for k, v in msg.items() if isinstance(v, Base64)]
    body = json.dumps({k: v for k, v in msg.items() if k not in raw} if raw else msg,
                      separators=(",", ":")).encode("ascii")     # ASCII keeps lone surrogates harmless
    if raw:
        tail = b",".join(b'"' + k.encode("ascii") + b'":"' + msg[k] + b'"' for k in raw)
        body = body[:-1] + (b"," if len(body) > 2 else b"") + tail + b"}"
    if len(body) > max_frame:
        raise FrameError("frame of %d bytes exceeds the limit of %d" % (len(body), max_frame))
    return _HEADER.pack(len(body)) + body


class Decoder:
    """Feed it bytes as they arrive; it returns the messages completed so far.

    A frame whose body is not a JSON object is dropped and counted in `dropped`: the length prefix
    already told where it ends, so the stream stays in step.
    """

    def __init__(self, max_frame=MAX_FRAME):
        self.max_frame = max_frame
        self.buf = bytearray()
        self.dropped = 0

    def feed(self, data):
        self.buf += data
        out = []
        while len(self.buf) >= 4:
            (length,) = _HEADER.unpack_from(self.buf)
            if length > self.max_frame:
                raise FrameError("frame of %d bytes exceeds the limit of %d (first bytes: %s)"
                                 % (length, self.max_frame, bytes(self.buf[:16]).hex(" ")))
            if len(self.buf) < 4 + length:
                break
            body = bytes(self.buf[4:4 + length])
            del self.buf[:4 + length]
            if not length:
                continue                                    # an empty frame is a no-op
            try:
                msg = json.loads(body.decode("utf-8", "replace"))
            except ValueError:
                msg = None
            if isinstance(msg, dict):
                out.append(msg)
            else:
                self.dropped += 1
        return out
