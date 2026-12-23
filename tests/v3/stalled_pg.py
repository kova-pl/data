"""Run the cursor suite with a loopback peer that stops reading after startup."""
import os
import socket
import struct
import subprocess
import threading
import sys
from concurrent.futures import ThreadPoolExecutor


def serve(listener, done):
    listener.settimeout(0.25)
    while not done.is_set():
        try:
            stream, _ = listener.accept()
            break
        except socket.timeout:
            continue
    else:
        raise AssertionError("stalled peer test did not connect")

    with stream:
        stream.settimeout(5)
        size, = struct.unpack("!I", stream.recv(4, socket.MSG_WAITALL))
        assert len(stream.recv(size - 4, socket.MSG_WAITALL)) == size - 4
        # AuthenticationOk, BackendKeyData, ReadyForQuery
        stream.sendall(b"R" + struct.pack("!II", 8, 0) +
                       b"K" + struct.pack("!III", 12, 1, 2) +
                       b"Z" + struct.pack("!I", 5) + b"I")
        # Confirm Parse started, then leave the receive window full.
        assert stream.recv(1, socket.MSG_PEEK) == b"P"
        listener.settimeout(4)
        cancel, _ = listener.accept()
        with cancel:
            cancel.settimeout(2)
            assert cancel.recv(16, socket.MSG_WAITALL) == struct.pack("!IIII", 16, 80877102, 1, 2)


def main():
    with socket.socket() as listener, ThreadPoolExecutor(1) as workers:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        done = threading.Event()
        peer = workers.submit(serve, listener, done)
        env = dict(os.environ, KOVA_STALLED_PG_PORT=str(listener.getsockname()[1]))
        try:
            result = subprocess.run(sys.argv[1:], env=env)
        finally:
            done.set()
        if result.returncode:
            return result.returncode
        peer.result()
        return 0


if __name__ == "__main__":
    sys.exit(main())
