"""A small synchronous client for the engine protocol over the Unix socket.

Used by `enginectl` and the protocol integration tests. Needs Python protos
generated from proto/ (enginectl does that on first run into build/py).
"""
import os
import socket
import struct
import time


def default_socket():
    return os.environ.get("ENGINE_SOCKET") or os.path.expanduser(
        "~/Library/Application Support/PresentationEngine/engine.sock")


class EngineError(Exception):
    def __init__(self, error):
        super().__init__(f"{error.code}: {error.message} ({error.field_path})" if error.field_path else
                         f"{error.code}: {error.message}")
        self.error = error


class Client:
    def __init__(self, pb, path=None, timeout=5.0):
        self.pb = pb  # module: engine.v1.envelope_pb2 plus friends via attributes
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(path or default_socket())
        self.next_id = 1
        self.inbox = []
        self.buf = b""
        self.welcome = None

    # ---- framing ----
    def send(self, msg):
        data = msg.SerializeToString()
        self.sock.sendall(struct.pack(">I", len(data)) + data)

    def _read_one(self, timeout):
        self.sock.settimeout(timeout)
        while True:
            if len(self.buf) >= 4:
                n = struct.unpack(">I", self.buf[:4])[0]
                if len(self.buf) >= 4 + n:
                    m = self.pb.EngineMessage()
                    m.ParseFromString(self.buf[4:4 + n])
                    self.buf = self.buf[4 + n:]
                    return m
            chunk = self.sock.recv(1 << 20)
            if not chunk:
                raise ConnectionError("engine closed the connection")
            self.buf += chunk

    def next(self, timeout=5.0, where=None):
        """Next message (optionally the first matching `where`), keeping others queued."""
        deadline = time.monotonic() + timeout
        for i, m in enumerate(self.inbox):
            if where is None or where(m):
                return self.inbox.pop(i)
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("no matching message from the engine")
            m = self._read_one(left)
            if where is None or where(m):
                return m
            self.inbox.append(m)

    def wait_for(self, field, timeout=5.0, where=lambda m: True):
        return self.next(timeout, lambda m: m.WhichOneof("body") == field and where(m))

    def request(self, timeout=10.0, **body):
        rid = self.next_id
        self.next_id += 1
        msg = self.pb.ClientMessage(request_id=rid, **body)
        self.send(msg)
        reply = self.next(timeout, lambda m: m.reply_to == rid)
        if reply.WhichOneof("body") == "reply" and reply.reply.WhichOneof("result") == "error":
            raise EngineError(reply.reply.error)
        return reply

    # ---- session ----
    def hello(self, kind=None, name="enginectl", capabilities=("thumbnails.png", "document.patch",
                                                                "media.local_path", "preview.iosurface"),
              resume_token=b""):
        pb = self.pb
        h = pb.Hello(protocol=pb.ProtocolVersion(major=1, minor=0), kind=kind or pb.CLIENT_KIND_TOOL,
                     client_name=name, client_version="0.1", display_name=name,
                     capabilities=list(capabilities), resume_token=resume_token)
        self.welcome = self.request(hello=h).welcome
        return self.welcome

    def close(self, goodbye=True):
        try:
            if goodbye:
                self.send(self.pb.ClientMessage(goodbye=self.pb.Goodbye(reason="done")))
            self.sock.close()
        except OSError:
            pass
