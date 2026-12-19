// Persistence and reliability tests for the storage layer (owner: Ibrahim).
// Covers repeated updates/deletes, restart persistence, torn writes, bit rot,
// storage errors, disk I/O counters and the single-writer file lock.
// No STL containers are used as data structures: model oracles are plain arrays.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "../src/app/clock.hpp"
#include "../src/cache/cache_manager.hpp"
#include "../src/cache/lru_cache.h"
#include "../src/storage/backing_store.h"

#ifndef _WIN32
#include <signal.h>
#include <sys/resource.h>
#endif

using namespace std;
using storage::BackingStore;
using storage::Status;

static int failures = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static const char *DB = "test_persistence.db";
static const char *DB2 = "test_persistence_copy.db";

class TestClock : public Clock {
public:
    uint64_t t;
    explicit TestClock(uint64_t s) : t(s) {}
    uint64_t now() const override { return t; }
};

static uint64_t rngState = 12345;
static uint32_t rnd() {
    rngState = rngState * 6364136223846793005ULL + 1442695040888963407ULL;
    return (uint32_t)(rngState >> 33);
}

static string slurp(const char *path) {
    string s;
    FILE *f = fopen(path, "rb");
    if (!f) return s;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}

static void spit(const char *path, const string &data) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    if (!data.empty()) fwrite(data.data(), 1, data.size(), f);
    fclose(f);
}

static void testRepeatedUpdates() {
    remove(DB);
    BackingStore s;
    CHECK(s.open(DB) == Status::Ok);
    uint64_t expected = s.fileSize();
    string last;
    for (int i = 0; i < 200; ++i) {
        last = "value-" + to_string(i);
        CHECK(s.put("k", last) == Status::Ok);
        expected += 13 + 1 + last.size();
    }
    CHECK(s.count() == 1);
    CHECK(s.fileSize() == expected);   // every update appends; nothing is rewritten in place
    s.close();

    CHECK(s.open(DB) == Status::Ok);   // clean log: no recovery needed
    string out;
    CHECK(s.get("k", out) == Status::Ok && out == last);
    CHECK(s.count() == 1 && s.fileSize() == expected && s.discardedBytes() == 0);
    s.close();
    remove(DB);
}

static void testRepeatedDeleteAndReadd() {
    remove(DB);
    BackingStore s;
    CHECK(s.open(DB) == Status::Ok);
    string out;
    for (int i = 0; i < 100; ++i) {
        CHECK(s.put("a", "x" + to_string(i)) == Status::Ok);
        CHECK(s.contains("a"));
        CHECK(s.remove("a") == Status::Ok);
        CHECK(!s.contains("a") && s.get("a", out) == Status::NotFound);
        if (i % 25 == 24) {
            s.close();
            CHECK(s.open(DB) == Status::Ok);
            CHECK(!s.contains("a") && s.count() == 0);
        }
    }
    CHECK(s.remove("never-existed") == Status::NotFound);
    CHECK(s.put("a", "final") == Status::Ok);
    s.close();
    CHECK(s.open(DB) == Status::Ok && s.get("a", out) == Status::Ok && out == "final");
    s.close();
    remove(DB);
}

static void testRandomModelWithRestarts() {
    enum { NKEYS = 40, OPS = 4000 };
    bool present[NKEYS] = {false};
    string value[NKEYS];
    remove(DB);
    BackingStore s;
    CHECK(s.open(DB) == Status::Ok);
    rngState = 777;
    for (int op = 0; op < OPS; ++op) {
        int k = rnd() % NKEYS;
        string key = "key" + to_string(k);
        int what = rnd() % 10;
        if (what < 6) {
            string v(rnd() % 50, 'a' + (char)(rnd() % 26));
            CHECK(s.put(key, v) == Status::Ok);
            present[k] = true; value[k] = v;
        } else if (what < 8) {
            Status r = s.remove(key);
            CHECK(r == (present[k] ? Status::Ok : Status::NotFound));
            present[k] = false;
        } else {
            string out;
            Status r = s.get(key, out);
            CHECK(present[k] ? (r == Status::Ok && out == value[k]) : r == Status::NotFound);
        }
        if (op % 97 == 96) {
            s.close();
            CHECK(s.open(DB) == Status::Ok);
        }
    }
    size_t live = 0;
    for (int k = 0; k < NKEYS; ++k) if (present[k]) ++live;
    s.close();
    CHECK(s.open(DB) == Status::Ok && s.count() == live);
    for (int k = 0; k < NKEYS; ++k) {
        string out;
        Status r = s.get("key" + to_string(k), out);
        CHECK(present[k] ? (r == Status::Ok && out == value[k]) : r == Status::NotFound);
    }
    s.close();
    remove(DB);
}

static void testManagerSurvivesRestart() {
    remove(DB);
    TestClock clock(100);
    {
        BackingStore s;
        ExpirationManager ex;
        CHECK(s.open(DB) == Status::Ok);
        CacheManager m(new LRUCache(3), s, ex, clock);
        for (int i = 0; i < 20; ++i) CHECK(m.set("k" + to_string(i), "v" + to_string(i), 0) == Status::Ok);
        CHECK(m.set("ttl", "short", 50) == Status::Ok);     // deadline 150
        CHECK(m.set("ttl2", "long", 5000) == Status::Ok);   // deadline 5100
        CHECK(m.del("k3") == Status::Ok);
        CHECK(m.set("k4", "v4-new", 0) == Status::Ok);
    }   // capacity 3 << 23 keys: eviction happened and must not have lost anything
    {
        BackingStore s;
        ExpirationManager ex;
        CHECK(s.open(DB) == Status::Ok);
        CacheManager m(new LRUCache(3), s, ex, clock);
        string out;
        for (int i = 0; i < 20; ++i) {
            Status r = m.get("k" + to_string(i), out);
            if (i == 3) CHECK(r == Status::NotFound);
            else if (i == 4) CHECK(r == Status::Ok && out == "v4-new");
            else CHECK(r == Status::Ok && out == "v" + to_string(i));
        }
        CHECK(m.get("ttl", out) == Status::Ok && out == "short");        // still before 150
        clock.t = 200;
        CHECK(m.get("ttl", out) == Status::NotFound);                    // deadline survived the restart
        CHECK(m.get("ttl2", out) == Status::Ok && out == "long");
        clock.t = 6000;
        CHECK(m.get("ttl2", out) == Status::NotFound);
    }
    {
        BackingStore s;
        ExpirationManager ex;
        CHECK(s.open(DB) == Status::Ok);
        CacheManager m(new LRUCache(3), s, ex, clock);
        string out;
        CHECK(m.get("ttl", out) == Status::NotFound);   // expiry removal was itself persisted
    }
    remove(DB);
}

// Operations used by the torn-write and bit-flip sweeps.
struct Op { int key; bool del; const char *val; };
static const Op OPS6[] = {
    {0, false, "alpha"}, {1, false, "beta"}, {0, false, "alpha2"},
    {1, true, ""}, {2, false, "gamma-gamma"}, {1, false, "beta-again"}, {2, true, ""},
};
enum { NOPS6 = 7 };
static const char *KEYS3[] = {"k0", "k1", "k2"};

static void replay(int upto, bool present[3], string val[3]) {
    for (int i = 0; i < 3; ++i) { present[i] = false; val[i].clear(); }
    for (int i = 0; i <= upto; ++i) {
        present[OPS6[i].key] = !OPS6[i].del;
        val[OPS6[i].key] = OPS6[i].del ? "" : OPS6[i].val;
    }
}

static void testTornWriteSweep() {
    remove(DB);
    uint64_t end[NOPS6];
    {
        BackingStore s;
        CHECK(s.open(DB) == Status::Ok);
        for (int i = 0; i < NOPS6; ++i) {
            const Op &o = OPS6[i];
            CHECK((o.del ? s.remove(KEYS3[o.key]) : s.put(KEYS3[o.key], o.val)) == Status::Ok);
            end[i] = s.fileSize();
        }
    }
    string full = slurp(DB);
    CHECK(full.size() == end[NOPS6 - 1]);
    for (size_t len = 8; len <= full.size(); ++len) {
        spit(DB2, full.substr(0, len));
        int upto = -1;
        for (int i = 0; i < NOPS6; ++i) if (end[i] <= len) upto = i;
        bool boundary = (len == 8) || (upto >= 0 && end[upto] == len);
        BackingStore s;
        Status st = s.open(DB2);
        CHECK(st == (boundary ? Status::Ok : Status::Recovered));
        bool present[3]; string val[3];
        replay(upto, present, val);
        for (int k = 0; k < 3; ++k) {
            string out;
            Status r = s.get(KEYS3[k], out);
            CHECK(present[k] ? (r == Status::Ok && out == val[k]) : r == Status::NotFound);
        }
        // The recovered store must accept new writes and keep them across a reopen.
        CHECK(s.put("after", "crash") == Status::Ok);
        s.close();
        CHECK(s.open(DB2) == Status::Ok);
        string out;
        CHECK(s.get("after", out) == Status::Ok && out == "crash");
        s.close();
    }
    remove(DB);
    remove(DB2);
}

static bool everWritten(int key, const string &v) {
    for (int i = 0; i < NOPS6; ++i)
        if (OPS6[i].key == key && !OPS6[i].del && v == OPS6[i].val) return true;
    return false;
}

static void testBitFlipSweep() {
    remove(DB);
    {
        BackingStore s;
        CHECK(s.open(DB) == Status::Ok);
        for (int i = 0; i < NOPS6; ++i) {
            const Op &o = OPS6[i];
            if (o.del) s.remove(KEYS3[o.key]); else s.put(KEYS3[o.key], o.val);
        }
    }
    string full = slurp(DB);
    for (size_t pos = 8; pos < full.size(); ++pos) {
        string bad = full;
        bad[pos] = (char)(bad[pos] ^ 0x40);
        spit(DB2, bad);
        BackingStore s;
        Status st = s.open(DB2);
        CHECK(st == Status::Ok || st == Status::Recovered);
        if (st != Status::Ok && st != Status::Recovered) continue;
        for (int k = 0; k < 3; ++k) {
            string out;
            Status r = s.get(KEYS3[k], out);
            // Damage may hide data (tail discarded) but must never return a value that was not written.
            CHECK(r == Status::NotFound || r == Status::ErrCorrupt || (r == Status::Ok && everWritten(k, out)));
        }
    }
    string badHeader = full;
    badHeader[0] = 'X';
    spit(DB2, badHeader);
    BackingStore s;
    CHECK(s.open(DB2) == Status::ErrBadHeader);
    remove(DB);
    remove(DB2);
}

static void testStorageErrors() {
    BackingStore s;
    string out;
    CHECK(s.put("a", "b") == Status::ErrNotOpen);
    CHECK(s.get("a", out) == Status::ErrNotOpen);
    CHECK(s.remove("a") == Status::ErrNotOpen);
    CHECK(s.open(nullptr) == Status::ErrInvalidArg);
    CHECK(s.open("no_such_dir_xyz/db.bin") == Status::ErrOpenFailed);
    remove(DB);
    CHECK(s.open(DB, false) == Status::ErrOpenFailed);   // missing and not allowed to create
    CHECK(s.open(DB) == Status::Ok);
    CHECK(s.put("", "v") == Status::ErrInvalidArg);
    CHECK(s.put(string(storage::MAX_KEY_LEN + 1, 'k'), "v") == Status::ErrTooLarge);
    CHECK(s.put("k", string(storage::MAX_VALUE_LEN + 1, 'v')) == Status::ErrTooLarge);
    CHECK(s.count() == 0);
    CHECK(s.put("k", string(storage::MAX_VALUE_LEN, 'v')) == Status::Ok);   // exact limit is accepted
    CHECK(s.get("k", out) == Status::Ok && out.size() == (size_t)storage::MAX_VALUE_LEN);
    s.close();
    remove(DB);
    FILE *f = fopen(DB, "wb");
    if (f) { fwrite("NOTASTORE", 1, 9, f); fclose(f); }
    CHECK(s.open(DB) == Status::ErrBadHeader);
    remove(DB);

#ifdef __linux__
    // Disk-full style failure: cap the file size so a write fails part-way.
    CHECK(s.open(DB) == Status::Ok);
    CHECK(s.put("k1", "one") == Status::Ok && s.put("k2", "two") == Status::Ok);
    uint64_t good = s.fileSize();
    signal(SIGXFSZ, SIG_IGN);
    struct rlimit old, lim;
    getrlimit(RLIMIT_FSIZE, &old);
    lim = old; lim.rlim_cur = good + 10;
    setrlimit(RLIMIT_FSIZE, &lim);
    CHECK(s.put("k3", "three-three-three") == Status::ErrIo);
    setrlimit(RLIMIT_FSIZE, &old);
    CHECK(s.count() == 2 && !s.contains("k3") && s.fileSize() == good);   // index and logical end unchanged
    CHECK(s.get("k1", out) == Status::Ok && out == "one");
    CHECK(s.put("k4", "four") == Status::Ok);                              // store keeps working once space returns
    s.close();
    Status st = s.open(DB);
    CHECK(st == Status::Ok || st == Status::Recovered);                    // stale bytes are discarded, not trusted
    CHECK(s.get("k1", out) == Status::Ok && out == "one");
    CHECK(s.get("k2", out) == Status::Ok && out == "two");
    CHECK(s.get("k4", out) == Status::Ok && out == "four");
    CHECK(s.get("k3", out) == Status::NotFound);
    s.close();
    remove(DB);
#endif
}

static void testDiskCounters() {
    remove(DB);
    BackingStore s;
    string out;
    CHECK(s.open(DB) == Status::Ok);
    CHECK(s.diskReads() == 0 && s.diskWrites() == 0);
    CHECK(s.put("a", "1") == Status::Ok && s.diskWrites() == 1 && s.diskReads() == 0);
    CHECK(s.put("a", "2") == Status::Ok && s.diskWrites() == 2);        // update = one more append
    CHECK(s.get("a", out) == Status::Ok && s.diskReads() == 1);
    CHECK(s.get("a", out) == Status::Ok && s.diskReads() == 2);         // no read cache in the store itself
    CHECK(s.get("zzz", out) == Status::NotFound && s.diskReads() == 2); // a miss is answered by the index, no I/O
    CHECK(s.contains("a") && s.diskReads() == 2 && s.diskWrites() == 2);
    CHECK(s.remove("a") == Status::Ok && s.diskWrites() == 3);          // tombstone append
    CHECK(s.remove("a") == Status::NotFound && s.diskWrites() == 3);    // nothing to delete, nothing written
    s.close();
    CHECK(s.open(DB) == Status::Ok);
    CHECK(s.diskReads() == 0 && s.diskWrites() == 0);                   // counters are per open; the recovery scan is not counted
    s.close();
    remove(DB);
}

static void testSingleWriterLock() {
#ifndef _WIN32
    remove(DB);
    BackingStore a, b;
    CHECK(a.open(DB) == Status::Ok);
    CHECK(a.put("from-a", "1") == Status::Ok);
    CHECK(b.open(DB) == Status::ErrLocked);      // a second writer is refused instead of corrupting the log
    CHECK(!b.isOpen());
    CHECK(a.put("from-a-2", "2") == Status::Ok);
    a.close();
    CHECK(b.open(DB) == Status::Ok && b.count() == 2);   // lock is released on close
    string out;
    CHECK(b.get("from-a", out) == Status::Ok && out == "1");
    b.close();
    remove(DB);
#endif
}

int main() {
    testRepeatedUpdates();
    testRepeatedDeleteAndReadd();
    testRandomModelWithRestarts();
    testManagerSurvivesRestart();
    testTornWriteSweep();
    testBitFlipSweep();
    testStorageErrors();
    testDiskCounters();
    testSingleWriterLock();
    printf("test_persistence: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
