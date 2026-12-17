"""Bounded subprocess IPC fixture. No sleeps, no graceful release on success."""
from concurrent.futures import ThreadPoolExecutor
import os
import signal
import subprocess
import tempfile


def kill_at_barrier(argv, marker, ack=None):
    """Kill a live child only after its exact flushed control marker.

    The test child waits on the parent's open stdin pipe. A complete expected
    acknowledgement (if applicable) must precede the marker. File-backed
    stderr prevents a blocked stderr pipe; the single stdout read is bounded.
    """
    with tempfile.TemporaryFile() as errors:
        child = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                 stderr=errors)
        pool = ThreadPoolExecutor(max_workers=1)
        try:
            def read_one():
                # No unbounded line accumulation; fixture protocol is tiny.
                return child.stdout.readline(512)

            if ack is not None:
                actual = pool.submit(read_one).result(timeout=10)
                assert actual == ack, (actual, ack)
            actual = pool.submit(read_one).result(timeout=10)
            assert actual == marker, (actual, marker)
            assert child.poll() is None, "child exited instead of waiting at barrier"
            child.kill()  # SIGKILL on POSIX, TerminateProcess on Windows.
            code = child.wait(timeout=10)
            if os.name == "posix":
                assert code == -signal.SIGKILL, code
            else:
                assert code != 0, code
            # No extra reply may leak after a barrier without an ack.
            assert child.stdout.read(1) == b"", "unexpected output after barrier"
        except BaseException:
            if child.poll() is None:
                child.kill()
                child.wait(timeout=10)
            errors.seek(0)
            diagnostic = errors.read(4096)
            if diagnostic:
                print("child diagnostic:", diagnostic)
            raise
        finally:
            if child.poll() is None:
                child.kill()
                child.wait(timeout=10)
            # Killing/closing child releases blocked read before joining.
            pool.shutdown(wait=True, cancel_futures=True)
            child.stdin.close()
            child.stdout.close()
