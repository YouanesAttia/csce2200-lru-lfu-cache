"""Persistence tests for the browser UI workflow (owner: Ibrahim).

The UI talks to a long-lived C++ engine that owns the backing store. These
tests restart the server, kill the engine, and damage the database file to
check that what the user saved in the UI is still there afterwards.

Run:  make test-web
"""
import os
import re
import signal
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_web_integration import BRIDGE, ROOT, Server  # noqa: E402

POSIX = os.name == "posix"


def engine_pids(server):
    out = subprocess.run(["pgrep", "-P", str(server.proc.pid)], capture_output=True, text=True).stdout
    return [int(p) for p in out.split()]


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.db = os.path.join(self.tmp.name, "ui.db")
        self.servers = []

    def tearDown(self):
        for s in self.servers:
            try:
                s.stop()
            except Exception:
                pass
        self.tmp.cleanup()

    def start(self, **kw):
        kw.setdefault("db", self.db)
        s = Server(**kw)
        self.servers.append(s)
        return s

    def restart(self, s, **kw):
        s.stop()
        self.servers.remove(s)
        return self.start(**kw)


@unittest.skipUnless(BRIDGE.exists(), "run `make web-bridge` first")
class RestartPersistence(Base):
    def test_set_survives_clean_restart(self):
        a = self.start()
        a.ev(op="SET", key="persist", value="me")
        b = self.restart(a)
        ev, st = b.ev(op="GET", key="persist")
        self.assertEqual(ev["result"], "MISS_STORE")       # cache starts cold, store answers
        self.assertEqual(ev["value"], "me")
        self.assertEqual(st["store"]["openStatus"], "Ok")
        self.assertEqual(st["store"]["discardedBytes"], 0)

    def test_repeated_updates_keep_latest_and_grow_log(self):
        a = self.start()
        _, st = a.ev(op="SET", key="k", value="v0")
        size = st["store"]["fileSize"]
        for i in range(1, 30):
            _, st = a.ev(op="SET", key="k", value="v%d" % i)
            self.assertGreater(st["store"]["fileSize"], size)   # append-only: every update grows the file
            size = st["store"]["fileSize"]
        self.assertEqual(st["store"]["records"], 1)
        b = self.restart(a)
        ev, st = b.ev(op="GET", key="k")
        self.assertEqual(ev["value"], "v29")
        self.assertEqual(st["store"]["records"], 1)
        self.assertEqual(st["store"]["fileSize"], size)

    def test_delete_persists(self):
        a = self.start()
        a.ev(op="SET", key="gone", value="x")
        a.ev(op="SET", key="kept", value="y")
        a.ev(op="DEL", key="gone")
        b = self.restart(a)
        ev, _ = b.ev(op="GET", key="gone")
        self.assertEqual(ev["result"], "NOT_FOUND")
        ev, _ = b.ev(op="GET", key="kept")
        self.assertEqual(ev["value"], "y")

    def test_delete_then_readd_persists(self):
        a = self.start()
        for i in range(5):
            a.ev(op="SET", key="k", value="round%d" % i)
            a.ev(op="DEL", key="k")
        a.ev(op="SET", key="k", value="final")
        b = self.restart(a)
        ev, _ = b.ev(op="GET", key="k")
        self.assertEqual(ev["value"], "final")

    def test_eviction_loses_no_data_across_restart(self):
        a = self.start(capacity=3)
        for i in range(12):
            a.ev(op="SET", key="k%d" % i, value="v%d" % i)
        b = self.restart(a, capacity=3)
        for i in range(12):
            ev, _ = b.ev(op="GET", key="k%d" % i)
            self.assertEqual(ev["value"], "v%d" % i)

    def test_policy_switch_then_restart_keeps_data(self):
        a = self.start(capacity=3, policy="lru")
        for i in range(8):
            a.ev(op="SET", key="k%d" % i, value="v%d" % i)
        code, _ = a.op(op="POLICY", policy="lfu")
        if code != 200:
            self.skipTest("policy switch op not exposed with this name")
        b = self.restart(a, capacity=3, policy="lfu")
        for i in range(8):
            ev, _ = b.ev(op="GET", key="k%d" % i)
            self.assertEqual(ev["value"], "v%d" % i)

    def test_ttl_deadline_survives_restart_real_clock(self):
        a = self.start(fake=False)
        a.ev(op="SET", key="short", value="s", ttl=2)
        a.ev(op="SET", key="long", value="l", ttl=3600)
        b = self.restart(a, fake=False)
        ev, _ = b.ev(op="GET", key="short")
        self.assertEqual(ev["value"], "s")                  # restart was well inside the 2 s window
        time.sleep(2.5)
        ev, _ = b.ev(op="GET", key="short")
        self.assertEqual(ev["result"], "NOT_FOUND")         # an expired value is never served
        ev, _ = b.ev(op="GET", key="long")
        self.assertEqual(ev["value"], "l")

    def test_store_counters_are_per_process(self):
        a = self.start()
        _, st = a.ev(op="SET", key="a", value="1")
        self.assertEqual(st["stats"]["storeWrites"], 1)
        a.ev(op="SET", key="a", value="2")
        _, st = a.ev(op="GET", key="a")                     # cache hit: no store read
        self.assertEqual(st["stats"]["storeWrites"], 2)
        self.assertEqual(st["stats"]["storeReads"], 0)
        b = self.restart(a)
        _, st = b.ev(op="GET", key="a")                     # cold cache: one store read
        self.assertEqual(st["stats"]["storeReads"], 1)
        self.assertEqual(st["stats"]["storeWrites"], 0)


@unittest.skipUnless(BRIDGE.exists(), "run `make web-bridge` first")
@unittest.skipUnless(POSIX, "needs pgrep and POSIX signals")
class CrashRecovery(Base):
    def test_sigkill_of_engine_keeps_acknowledged_writes(self):
        a = self.start()
        for i in range(10):
            a.ev(op="SET", key="k%d" % i, value="v%d" % i)
        for pid in engine_pids(a):
            os.kill(pid, signal.SIGKILL)
        time.sleep(0.2)
        ev, st = a.ev(op="GET", key="k9")                   # adapter restarts the engine and reopens the store
        self.assertEqual(ev["value"], "v9")
        self.assertIn(st["store"]["openStatus"], ("Ok", "Recovered"))
        for i in range(10):
            ev, _ = a.ev(op="GET", key="k%d" % i)
            self.assertEqual(ev["value"], "v%d" % i)

    def test_sigkill_of_server_then_new_server_reads_data(self):
        a = self.start()
        a.ev(op="SET", key="durable", value="yes")
        a.proc.send_signal(signal.SIGKILL)
        a.proc.wait()
        time.sleep(0.2)
        b = self.start()
        ev, _ = b.ev(op="GET", key="durable")
        self.assertEqual(ev["value"], "yes")

    def test_torn_tail_is_recovered_and_reported(self):
        a = self.start()
        for k in ("a", "b", "c"):
            a.ev(op="SET", key=k, value=k * 5)
        a.stop()
        self.servers.remove(a)
        size = os.path.getsize(self.db)
        with open(self.db, "r+b") as f:
            f.truncate(size - 3)                            # cut the last record in half
        b = self.start()
        ev, st = b.ev(op="GET", key="a")
        self.assertEqual(ev["value"], "aaaaa")
        self.assertEqual(st["store"]["openStatus"], "Recovered")
        self.assertGreater(st["store"]["discardedBytes"], 0)
        ev, _ = b.ev(op="GET", key="b")
        self.assertEqual(ev["value"], "bbbbb")
        ev, _ = b.ev(op="GET", key="c")
        self.assertEqual(ev["result"], "NOT_FOUND")         # the damaged record is gone, not guessed
        b.ev(op="SET", key="c", value="again")              # and the store still accepts writes
        c = self.restart(b)
        ev, st = c.ev(op="GET", key="c")
        self.assertEqual(ev["value"], "again")
        self.assertEqual(st["store"]["openStatus"], "Ok")

    def test_corrupted_record_is_discarded_not_misread(self):
        a = self.start()
        a.ev(op="SET", key="first", value="AAAA")
        a.ev(op="SET", key="second", value="BBBB")
        a.stop()
        self.servers.remove(a)
        with open(self.db, "r+b") as f:
            data = bytearray(f.read())
            data[-6] ^= 0xFF                                # inside the last record
            f.seek(0)
            f.write(data)
        b = self.start()
        ev, st = b.ev(op="GET", key="first")
        self.assertEqual(ev["value"], "AAAA")
        self.assertEqual(st["store"]["openStatus"], "Recovered")
        ev, _ = b.ev(op="GET", key="second")
        self.assertEqual(ev["result"], "NOT_FOUND")

    def _run_expecting_failure(self):
        args = [sys.executable, "-u", str(ROOT / "frontend" / "server.py"), "--port", "0", "--db", self.db, "--fake-clock"]
        p = subprocess.run(args, capture_output=True, text=True, timeout=30, env=dict(os.environ, CACHEUI_QUIET="1"))
        return p.returncode, p.stdout + p.stderr

    def test_bad_header_makes_server_refuse_to_start(self):
        with open(self.db, "wb") as f:
            f.write(b"this is not a store file")
        code, out = self._run_expecting_failure()
        self.assertNotEqual(code, 0)
        self.assertIn("ErrBadHeader", out)
        with open(self.db, "rb") as f:
            self.assertEqual(f.read(), b"this is not a store file")   # a foreign file is never overwritten

    def test_second_server_on_same_db_is_refused(self):
        s = self.start()
        s.ev(op="SET", key="still", value="works")
        code, out = self._run_expecting_failure()
        self.assertNotEqual(code, 0)
        self.assertIn("ErrLocked", out)
        ev, _ = s.ev(op="GET", key="still")                 # the first server is unaffected
        self.assertEqual(ev["value"], "works")


if __name__ == "__main__":
    unittest.main()
