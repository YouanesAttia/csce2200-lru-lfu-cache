/*
    web_bridge: line-oriented JSON front door to the real cache engine.

    This file is an adapter only. All cache, indexing, eviction, and expiry
    behavior remains in CacheManager, LRUCache, LFUCache, and ExpirationManager.

    Protocol: one request per stdin line and one JSON response per stdout line.
      SNAPSHOT                          return the current state
      REPLAY <capacity> <key> ...       compare LRU and LFU on the same sequence
      Other commands                    use the grammar in cli.h

    Data-structure restriction:
      No STL container (vector, set, map, list, queue, etc.) is used here.
      StringArray below is a small manually managed dynamic array of strings.
      std::string is used for text. iostream/sstream are used only for the
      existing line-oriented input and JSON serialization interface.

    Eviction names come directly from CacheManager's optional string output;
    they are not inferred by diffing cache state.
*/
#include "cli.h"
#include "clock.hpp"
#include "../cache/cache_manager.hpp"
#include "../cache/lru_cache.h"
#include "../cache/lfu_cache.hpp"
#include "../storage/backing_store.h"

#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>

using namespace std;

// ---------------------------------------------------------------------------
// StringArray: project-local dynamic array; no STL container is involved.
// append: amortized O(1); contains: O(n); indexed access: O(1).
// The array owns its storage and copies strings by value.
class StringArray
{
private:
    string *items_;
    size_t size_;
    size_t capacity_;

    void grow()
    {
        size_t nextCapacity = (capacity_ == 0) ? 8 : capacity_ * 2;
        string *next = new string[nextCapacity];
        for (size_t i = 0; i < size_; ++i)
            next[i] = items_[i];
        delete[] items_;
        items_ = next;
        capacity_ = nextCapacity;
    }

public:
    StringArray() : items_(0), size_(0), capacity_(0) {}

    ~StringArray() { delete[] items_; }

    StringArray(const StringArray &) = delete;
    StringArray &operator=(const StringArray &) = delete;

    void append(const string &value)
    {
        if (size_ == capacity_)
            grow();
        items_[size_++] = value;
    }

    bool contains(const string &value) const
    {
        for (size_t i = 0; i < size_; ++i)
            if (items_[i] == value)
                return true;
        return false;
    }

    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    const string &at(size_t index) const { return items_[index]; }
};

// ---------------------------------------------------------------------------
// JSON helpers
static string jstr(const string &s)
{
    string out = "\"";
    for (size_t i = 0; i < s.size(); ++i)
    {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '"')
            out += "\\\"";
        else if (c == '\\')
            out += "\\\\";
        else if (c == '\n')
            out += "\\n";
        else if (c == '\r')
            out += "\\r";
        else if (c == '\t')
            out += "\\t";
        else if (c < 0x20)
        {
            char buffer[8];
            snprintf(buffer, sizeof buffer, "\\u%04x", c);
            out += buffer;
        }
        else
            out += static_cast<char>(c);
    }
    return out + "\"";
}

static string jnum(uint64_t value)
{
    char buffer[32];
    snprintf(buffer, sizeof buffer, "%llu", static_cast<unsigned long long>(value));
    return buffer;
}

static string jdbl(double value)
{
    char buffer[32];
    snprintf(buffer, sizeof buffer, "%.6f", value);
    return buffer;
}

static string jbool(bool value) { return value ? "true" : "false"; }

// ---------------------------------------------------------------------------
struct Tally
{
    uint64_t hits, misses, evictions, expirations;
    Tally() : hits(0), misses(0), evictions(0), expirations(0) {}
};

struct LFUBucketJsonContext
{
    ostringstream *out;
    bool firstBucket;
    explicit LFUBucketJsonContext(ostringstream *stream)
        : out(stream), firstBucket(true) {}
};

struct LFUEntriesJsonContext
{
    ostringstream *out;
    const ExpirationManager *expiry;
    bool first;
    LFUEntriesJsonContext(ostringstream *stream, const ExpirationManager *manager)
        : out(stream), expiry(manager), first(true) {}
};

struct KeySnapshotContext
{
    StringArray *keys;
    explicit KeySnapshotContext(StringArray *target) : keys(target) {}
};

static void writeLFUBucketEntry(size_t frequency, const string &key,
                                bool firstInBucket, bool lastInBucket,
                                void *rawContext)
{
    LFUBucketJsonContext *context = static_cast<LFUBucketJsonContext *>(rawContext);
    ostringstream &out = *context->out;
    if (firstInBucket)
    {
        if (!context->firstBucket)
            out << "},";
        out << "{\"frequency\":" << jnum(frequency) << ",\"keys\":[";
        context->firstBucket = false;
    }
    else
        out << ",";
    out << jstr(key);
    if (lastInBucket)
        out << "]";
}

static void writeLFUEntry(size_t frequency, const string &key,
                          bool firstInBucket, bool lastInBucket,
                          void *rawContext)
{
    (void)firstInBucket;
    (void)lastInBucket;
    LFUEntriesJsonContext *context = static_cast<LFUEntriesJsonContext *>(rawContext);
    ostringstream &out = *context->out;
    out << (context->first ? "" : ",")
        << "{\"key\":" << jstr(key)
        << ",\"value\":null,\"freq\":" << jnum(frequency)
        << ",\"expiry\":"
        << (context->expiry->contains(key)
                ? jnum(context->expiry->expiryOf(key))
                : string("null"))
        << "}";
    context->first = false;
}

static void collectLFUKey(size_t frequency, const string &key,
                          bool firstInBucket, bool lastInBucket,
                          void *rawContext)
{
    (void)frequency;
    (void)firstInBucket;
    (void)lastInBucket;
    KeySnapshotContext *context = static_cast<KeySnapshotContext *>(rawContext);
    context->keys->append(key);
}

class Bridge
{
public:
    Bridge(const Options &options, storage::BackingStore &store,
           storage::Status opened, Clock &clock, FakeClock *fake)
        : opts_(options), store_(store), opened_(opened), clock_(clock), fake_(fake),
          policyName_(options.policy), manager_(makeCache(options.policy, options.capacity),
                                                store, expiry_, clock)
    {
        last_ = manager_.stats();
    }

    bool handle(const string &line, string &out)
    {
        size_t begin = line.find_first_not_of(" \t\r\n");
        if (begin == string::npos)
            return true;
        string trimmed = line.substr(begin);
        while (!trimmed.empty() &&
               (trimmed[trimmed.size() - 1] == '\r' || trimmed[trimmed.size() - 1] == ' '))
            trimmed.erase(trimmed.size() - 1);

        if (trimmed == "SNAPSHOT")
        {
            out = "{\"event\":{\"op\":\"SNAPSHOT\",\"ok\":true,\"result\":\"SNAPSHOT\"},\"state\":" + state() + "}";
            return true;
        }
        if (trimmed.compare(0, 7, "REPLAY ") == 0)
        {
            out = replay(trimmed.substr(7));
            return true;
        }

        Command command = parseLine(trimmed);
        if (command.type == CommandType::Empty)
            return true;
        if (command.type == CommandType::Exit)
        {
            out = "{\"event\":{\"op\":\"EXIT\",\"ok\":true,\"result\":\"BYE\"},\"state\":" + state() + "}";
            return false;
        }
        out = execute(command);
        return true;
    }

private:
    Options opts_;
    storage::BackingStore &store_;
    storage::Status opened_;
    Clock &clock_;
    FakeClock *fake_;
    string policyName_;
    ExpirationManager expiry_;
    CacheManager manager_;
    CacheStats last_;
    Tally tally_[2]; // [0] LRU, [1] LFU

    static ICache *makeCache(const string &policy, size_t capacity)
    {
        if (policy == "lfu")
            return new LFUCache(capacity);
        return new LRUCache(capacity);
    }

    // Take a snapshot by traversing the actual active data structure.
    void cachedKeys(StringArray &keys) const
    {
        const ICache *cache = manager_.policy();
        const LRUCache *lru = dynamic_cast<const LRUCache *>(cache);
        const LFUCache *lfu = dynamic_cast<const LFUCache *>(cache);
        if (lru)
        {
            for (DoublyLinkedList::Node *node = lru->order().head(); node; node = node->next)
                keys.append(node->key);
        }
        else if (lfu)
        {
            KeySnapshotContext context(&keys);
            lfu->inspectBuckets(collectLFUKey, &context);
        }
    }

    void scheduledKeys(StringArray &keys) const
    {
        const ExpiryHeap &heap = expiry_.heap();
        for (size_t i = 0; i < heap.size(); ++i)
            keys.append(heap.at(i).key);
    }

    string execute(const Command &command)
    {
        StringArray beforeCache;
        StringArray beforeScheduled;
        cachedKeys(beforeCache);
        scheduledKeys(beforeScheduled);

        const CacheStats beforeStats = manager_.stats();
        string op, result = "OK", errName, value, evictedKey;
        bool ok = true;
        bool hasValue = false;
        uint64_t sweepCount = 0;

        switch (command.type)
        {
        case CommandType::Set:
        {
            op = "SET";
            storage::Status status = manager_.set(command.key, command.value,
                                                  command.hasTtl ? command.ttl : 0, &evictedKey);
            if (status != storage::Status::Ok)
            {
                ok = false;
                errName = storage::statusName(status);
                result = "ERROR";
            }
            break;
        }
        case CommandType::Get:
        {
            op = "GET";
            string fetched;
            storage::Status status = manager_.get(command.key, fetched, &evictedKey);
            if (status == storage::Status::Ok)
            {
                hasValue = true;
                value = fetched;
                result = (manager_.stats().hits > beforeStats.hits) ? "HIT" : "MISS_STORE";
            }
            else if (status == storage::Status::NotFound)
                result = "NOT_FOUND";
            else
            {
                ok = false;
                errName = storage::statusName(status);
                result = "ERROR";
            }
            break;
        }
        case CommandType::Del:
        {
            op = "DEL";
            storage::Status status = manager_.del(command.key);
            if (status == storage::Status::Ok)
                result = "DELETED";
            else if (status == storage::Status::NotFound)
                result = "NOT_FOUND";
            else
            {
                ok = false;
                errName = storage::statusName(status);
                result = "ERROR";
            }
            break;
        }
        case CommandType::Policy:
            op = "POLICY";
            manager_.switchPolicy(makeCache(command.policy, opts_.capacity));
            policyName_ = command.policy;
            result = "POLICY";
            value = command.policy;
            hasValue = true;
            break;
        case CommandType::Sweep:
            op = "SWEEP";
            sweepCount = manager_.sweep();
            result = "EXPIRED";
            break;
        case CommandType::Advance:
            op = "ADVANCE";
            if (!fake_)
            {
                ok = false;
                errName = "NotFakeClock";
                result = "ERROR";
            }
            else
            {
                fake_->advance(command.seconds);
                result = "TIME";
            }
            break;
        case CommandType::Stats:
            op = "STATS";
            result = "STATS";
            break;
        case CommandType::Run:
            op = "RUN";
            ok = false;
            errName = "RunNotSupportedInBridge";
            result = "ERROR";
            break;
        case CommandType::Help:
            op = "HELP";
            result = "HELP";
            break;
        case CommandType::Invalid:
            op = "INVALID";
            ok = false;
            errName = command.errorName;
            result = "ERROR";
            break;
        default:
            break;
        }

        const CacheStats afterStats = manager_.stats();
        Tally &activeTally = tally_[(policyName_ == "lfu") ? 1 : 0];
        activeTally.hits += afterStats.hits - beforeStats.hits;
        activeTally.misses += afterStats.misses - beforeStats.misses;
        activeTally.evictions += afterStats.evictions - beforeStats.evictions;
        activeTally.expirations += afterStats.expirations - beforeStats.expirations;

        StringArray afterCache;
        StringArray afterScheduled;
        cachedKeys(afterCache);
        scheduledKeys(afterScheduled);

        // CacheManager identifies a single eviction directly. Do not infer it.
        StringArray expiredKeys;
        if (afterStats.expirations > beforeStats.expirations)
        {
            for (size_t i = 0; i < beforeCache.size(); ++i)
            {
                const string &key = beforeCache.at(i);
                if (!afterCache.contains(key) && key != evictedKey &&
                    !(command.type == CommandType::Del && key == command.key) &&
                    !expiredKeys.contains(key))
                    expiredKeys.append(key);
            }

            // The heap may contain a key whose cache entry was already absent.
            // Include removed schedules only when this command did not explicitly
            // set/delete that key; avoid duplicating keys found above.
            if (command.type != CommandType::Set && command.type != CommandType::Del)
            {
                for (size_t i = 0; i < beforeScheduled.size(); ++i)
                {
                    const string &key = beforeScheduled.at(i);
                    if (!afterScheduled.contains(key) && !afterCache.contains(key) &&
                        key != evictedKey && !expiredKeys.contains(key))
                        expiredKeys.append(key);
                }
            }
        }

        ostringstream event;
        event << "{\"op\":" << jstr(op) << ",\"ok\":" << jbool(ok)
              << ",\"result\":" << jstr(result);
        if (command.type == CommandType::Set || command.type == CommandType::Get || command.type == CommandType::Del)
            event << ",\"key\":" << jstr(command.key);
        if (command.type == CommandType::Set)
            event << ",\"value\":" << jstr(command.value)
                  << ",\"ttl\":" << (command.hasTtl ? jnum(command.ttl) : string("null"));
        if (command.type == CommandType::Get || command.type == CommandType::Policy)
            event << ",\"value\":" << (hasValue ? jstr(value) : string("null"));
        if (command.type == CommandType::Sweep)
            event << ",\"count\":" << jnum(sweepCount);

        event << ",\"evictedKeys\":[";
        if (!evictedKey.empty())
            event << jstr(evictedKey);
        event << "],\"evictionCount\":" << jnum(afterStats.evictions - beforeStats.evictions);
        event << ",\"expiredKeys\":[";
        for (size_t i = 0; i < expiredKeys.size(); ++i)
            event << (i ? "," : "") << jstr(expiredKeys.at(i));
        event << "],\"expirationCount\":" << jnum(afterStats.expirations - beforeStats.expirations)
              << ",\"error\":" << (ok ? string("null") : jstr(errName))
              << ",\"clock\":" << jnum(clock_.now()) << "}";

        return "{\"event\":" + event.str() + ",\"state\":" + state() + "}";
    }

    string state()
    {
        const ICache *cache = manager_.policy();
        const CacheStats &stats = manager_.stats();
        const LRUCache *lru = dynamic_cast<const LRUCache *>(cache);
        const LFUCache *lfu = dynamic_cast<const LFUCache *>(cache);
        ostringstream out;

        out << "{\"policy\":" << jstr(policyName_)
            << ",\"capacity\":" << jnum(cache->capacity())
            << ",\"size\":" << jnum(cache->size());
        out << ",\"clock\":{\"mode\":" << jstr(fake_ ? "fake" : "system")
            << ",\"now\":" << jnum(clock_.now()) << "}";
        out << ",\"stats\":{\"hits\":" << jnum(stats.hits)
            << ",\"misses\":" << jnum(stats.misses)
            << ",\"hitRate\":" << jdbl(stats.hitRate())
            << ",\"evictions\":" << jnum(stats.evictions)
            << ",\"expirations\":" << jnum(stats.expirations)
            << ",\"storeReads\":" << jnum(store_.diskReads())
            << ",\"storeWrites\":" << jnum(store_.diskWrites()) << "}";

        out << ",\"perPolicy\":{";
        for (int i = 0; i < 2; ++i)
        {
            const Tally &tally = tally_[i];
            uint64_t total = tally.hits + tally.misses;
            out << (i ? "," : "") << (i ? "\"lfu\":" : "\"lru\":")
                << "{\"hits\":" << jnum(tally.hits)
                << ",\"misses\":" << jnum(tally.misses)
                << ",\"hitRate\":" << jdbl(total ? static_cast<double>(tally.hits) / total : 0.0)
                << ",\"evictions\":" << jnum(tally.evictions)
                << ",\"expirations\":" << jnum(tally.expirations) << "}";
        }
        out << "}";
        out << ",\"store\":{\"path\":" << jstr(opts_.dbPath)
            << ",\"openStatus\":" << jstr(storage::statusName(opened_))
            << ",\"records\":" << jnum(store_.count())
            << ",\"fileSize\":" << jnum(store_.fileSize())
            << ",\"discardedBytes\":" << jnum(store_.discardedBytes()) << "}";

        // LRU entries are listed MRU-first; LFU entries follow real bucket order.
        out << ",\"entries\":[";
        if (lru)
        {
            size_t rank = 0;
            for (DoublyLinkedList::Node *node = lru->order().head(); node; node = node->next, ++rank)
            {
                out << (rank ? "," : "")
                    << "{\"key\":" << jstr(node->key)
                    << ",\"value\":" << jstr(node->data)
                    << ",\"rank\":" << jnum(rank)
                    << ",\"expiry\":"
                    << (expiry_.contains(node->key) ? jnum(expiry_.expiryOf(node->key)) : string("null"))
                    << "}";
            }
        }
        else if (lfu)
        {
            LFUEntriesJsonContext context(&out, &expiry_);
            lfu->inspectBuckets(writeLFUEntry, &context);
        }
        out << "]";
        out << ",\"lru\":" << (lru ? "{\"valid\":" + jbool(lru->validate()) + "}" : string("null"));

        out << ",\"lfu\":";
        if (lfu)
        {
            out << "{\"valid\":" << jbool(lfu->validate())
                << ",\"minFrequency\":" << jnum(lfu->minFrequency())
                << ",\"buckets\":[";
            LFUBucketJsonContext context(&out);
            lfu->inspectBuckets(writeLFUBucketEntry, &context);
            if (!context.firstBucket)
                out << "}";
            out << "]}";
        }
        else
            out << "null";

        const ExpiryHeap &heap = expiry_.heap();
        out << ",\"heap\":{\"valid\":" << jbool(expiry_.validate())
            << ",\"size\":" << jnum(heap.size()) << ",\"nodes\":[";
        for (size_t i = 0; i < heap.size(); ++i)
            out << (i ? "," : "") << "{\"index\":" << jnum(i)
                << ",\"key\":" << jstr(heap.at(i).key)
                << ",\"expiry\":" << jnum(heap.at(i).expiry) << "}";
        out << "]}}";
        return out.str();
    }

    template <typename CacheType>
    static void runReplay(size_t capacity, const StringArray &keys, ostringstream &out)
    {
        CacheType cache(capacity);
        string value, evicted;
        uint64_t hits = 0, evictions = 0;
        string trace;
        for (size_t i = 0; i < keys.size(); ++i)
        {
            if (cache.get(keys.at(i), value))
            {
                ++hits;
                if (trace.size() < 400)
                    trace += 'H';
            }
            else
            {
                evicted.clear();
                cache.put(keys.at(i), "v", &evicted);
                if (!evicted.empty())
                    ++evictions;
                if (trace.size() < 400)
                    trace += 'M';
            }
        }
        out << "{\"hits\":" << jnum(hits)
            << ",\"misses\":" << jnum(keys.size() - hits)
            << ",\"hitRate\":" << jdbl(keys.empty() ? 0.0 : static_cast<double>(hits) / keys.size())
            << ",\"evictions\":" << jnum(evictions)
            << ",\"finalSize\":" << jnum(cache.size())
            << ",\"trace\":" << jstr(trace) << "}";
    }

    string replay(const string &args)
    {
        istringstream input(args);
        size_t capacity = 0;
        string token;
        StringArray keys;
        if (!(input >> capacity) || capacity == 0 || capacity > 100000)
            return "{\"event\":{\"op\":\"REPLAY\",\"ok\":false,\"result\":\"ERROR\",\"error\":\"BadReplayCapacity\"},\"state\":" + state() + "}";
        while (input >> token)
        {
            keys.append(token);
            if (keys.size() >= 50000)
                break;
        }
        if (keys.empty())
            return "{\"event\":{\"op\":\"REPLAY\",\"ok\":false,\"result\":\"ERROR\",\"error\":\"EmptyReplay\"},\"state\":" + state() + "}";

        ostringstream out;
        out << "{\"event\":{\"op\":\"REPLAY\",\"ok\":true,\"result\":\"REPLAY\",\"error\":null},\"replay\":{\"capacity\":"
            << jnum(capacity) << ",\"operations\":" << jnum(keys.size()) << ",\"lru\":";
        runReplay<LRUCache>(capacity, keys, out);
        out << ",\"lfu\":";
        runReplay<LFUCache>(capacity, keys, out);
        out << "},\"state\":" << state() << "}";
        return out.str();
    }
};

int main(int argc, char **argv)
{
    Options options = parseArgs(argc, argv);
    if (!options.ok)
    {
        cout << "{\"fatal\":" << jstr(options.errorName) << "}" << endl;
        return 1;
    }
    if (options.capacity == 0 || options.capacity > 1000000)
    {
        cout << "{\"fatal\":\"CapacityOutOfRange\"}" << endl;
        return 1;
    }

    storage::BackingStore store;
    storage::Status opened = store.open(options.dbPath.c_str());
    if (opened != storage::Status::Ok && opened != storage::Status::Recovered)
    {
        cout << "{\"fatal\":" << jstr(storage::statusName(opened)) << "}" << endl;
        return 1;
    }

    SystemClock systemClock;
    FakeClock fakeClock(1000);
    Clock *clock = options.fakeClock ? static_cast<Clock *>(&fakeClock) : static_cast<Clock *>(&systemClock);
    FakeClock *fake = options.fakeClock ? &fakeClock : 0;
    Bridge bridge(options, store, opened, *clock, fake);

    cout << "{\"ready\":true}" << endl;
    string line, output;
    while (getline(cin, line))
    {
        output.clear();
        bool keepGoing = bridge.handle(line, output);
        if (!output.empty())
            cout << output << endl;
        if (!keepGoing)
            break;
    }
    store.close();
    return 0;
}
