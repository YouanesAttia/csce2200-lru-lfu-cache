
#include "../src/cache/lfu_cache.hpp"

#include <cassert>
#include <cstddef>
#include <iostream>
#include <string>
#include <vector>

using namespace std;

struct InspectedEntry
{
    size_t frequency;
    string key;
    bool first;
    bool last;
};

static void collectBucketEntry(size_t frequency, const string &key,
                               bool firstInBucket, bool lastInBucket,
                               void *context)
{
    vector<InspectedEntry> *entries = static_cast<vector<InspectedEntry> *>(context);
    InspectedEntry entry = {frequency, key, firstInBucket, lastInBucket};
    entries->push_back(entry);
}

static vector<InspectedEntry> inspect(const LFUCache &cache)
{
    vector<InspectedEntry> entries;
    cache.inspectBuckets(collectBucketEntry, &entries);
    return entries;
}

int main()
{
    LFUCache cache(5);
    string value;
    string evicted;

    for (const char *key : {"A", "B", "C", "D", "E"})
        cache.put(key, key);

    // Produce three non-empty buckets, with two entries in frequency 2.
    assert(cache.get("A", value));
    assert(cache.get("A", value));
    assert(cache.get("B", value));
    assert(cache.get("C", value));

    vector<InspectedEntry> entries = inspect(cache);
    assert(entries.size() == 5);

    // Buckets must be reported in ascending frequency order.
    assert(entries[0].frequency == 1 && entries[1].frequency == 1);
    assert(entries[2].frequency == 2 && entries[3].frequency == 2);
    assert(entries[4].frequency == 3);

    // Each bucket is reported MRU-to-LRU.
    assert(entries[0].key == "E" && entries[1].key == "D");
    assert(entries[2].key == "C" && entries[3].key == "B");
    assert(entries[4].key == "A");
    assert(entries[0].first && !entries[0].last);
    assert(!entries[1].first && entries[1].last);
    assert(entries[2].first && !entries[2].last);
    assert(!entries[3].first && entries[3].last);
    assert(entries[4].first && entries[4].last);

    // Minimum frequency and eviction candidate must agree with the first bucket's LRU end.
    assert(cache.minFrequency() == 1);
    cache.put("F", "F", &evicted);
    assert(evicted == "D");
    assert(cache.minFrequency() == 1);
    assert(cache.validate());

    cout << "All LFU bucket inspection tests passed!" << endl;
    return 0;
}
