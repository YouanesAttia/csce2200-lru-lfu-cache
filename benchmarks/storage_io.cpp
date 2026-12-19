// Disk I/O measurements for the backing store.
// Build: g++ -std=c++11 -O2 -o bin/storage_io benchmarks/storage_io.cpp src/storage/backing_store.cpp
// Run:   ./bin/storage_io
#include <chrono>
#include <cstdio>
#include <string>

#include "../src/storage/backing_store.h"

using namespace std;
using storage::BackingStore;
typedef chrono::steady_clock Clk;

static double ms(Clk::time_point a, Clk::time_point b) {
    return chrono::duration<double, milli>(b - a).count();
}

int main() {
    const char *db = "storage_io.db";
    const int sizes[] = {1000, 10000, 100000};
    const size_t VAL = 64;

    printf("one operation = one record read or write (counters from BackingStore)\n\n");
    printf("%-9s %-10s %-9s %-9s %-10s %-10s %-10s\n", "records", "file KiB", "writes", "reads", "put ms", "get ms", "open ms");
    for (int n : sizes) {
        remove(db);
        BackingStore s;
        s.open(db);
        string v(VAL, 'x');
        auto t0 = Clk::now();
        for (int i = 0; i < n; ++i) s.put("key" + to_string(i), v);
        auto t1 = Clk::now();
        string out;
        for (int i = 0; i < n; ++i) s.get("key" + to_string(i), out);
        auto t2 = Clk::now();
        uint64_t w = s.diskWrites(), r = s.diskReads(), bytes = s.fileSize();
        s.close();
        auto t3 = Clk::now();
        s.open(db);
        auto t4 = Clk::now();
        printf("%-9d %-10llu %-9llu %-9llu %-10.1f %-10.1f %-10.1f\n", n, (unsigned long long)(bytes / 1024),
               (unsigned long long)w, (unsigned long long)r, ms(t0, t1), ms(t1, t2), ms(t3, t4));
        s.close();
    }

    printf("\nupdate churn: 1000 keys, each rewritten R times (live data stays 1000 records)\n");
    printf("%-9s %-10s %-10s %-12s\n", "rewrites", "file KiB", "live KiB", "dead share");
    const int rounds[] = {1, 5, 20, 100};
    for (int R : rounds) {
        remove(db);
        BackingStore s;
        s.open(db);
        string v(VAL, 'x');
        for (int r = 0; r < R; ++r)
            for (int i = 0; i < 1000; ++i) s.put("key" + to_string(i), v);
        uint64_t file = s.fileSize();
        uint64_t live = 8 + (file - 8) / R;   // every round writes identical records, so one round is the live set
        printf("%-9d %-10llu %-10llu %.1f%%\n", R, (unsigned long long)(file / 1024), (unsigned long long)(live / 1024),
               100.0 * (double)(file - live) / (double)file);
        s.close();
    }
    remove(db);
    return 0;
}
