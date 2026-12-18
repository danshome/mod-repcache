// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "ledger.hpp"
#include <set>

namespace peer {
constexpr size_t max_map_input=256, max_map_value=65536, max_delta=192*1024;
constexpr uint64_t max_lifetime=86400000;
constexpr Byte map_error=255;
inline uint64_t utc_ms() {
    auto t=std::chrono::system_clock::now().time_since_epoch();
    auto n=std::chrono::duration_cast<Millis>(t).count();
    require(n>0,"invalid clock");
    return static_cast<uint64_t>(n);
}
bool valid_input(const std::string&);
bool valid_map_key(const std::string&);
struct Value {
    std::string data;
    uint64_t expires=0;
    unsigned weight=0;
};
using Updates=std::map<std::string,Value>;
struct Usage {
    size_t count=0,weight=0;
};

class MapStore;
class MapProgram {
    Bytes chunk;
    Id digest{};
public:
    explicit MapProgram(const std::string& file);
    Id identity() const { return digest; }
    Byte evaluate(const MapStore&,const std::string&,uint64_t now,Updates&) const;
};

// The writer evaluates one operation at a time. An authenticated mirror receives
// only a bounded set of changes and the result. It never executes remote code.
class MapStore {
    using Timers=std::set<std::pair<uint64_t,std::string>>;
    Updates values;
    Timers timers;
    std::array<Usage,256> usage{};
    Cursor head{};
    size_t bytes=0;
    uint64_t last=0;
    void erase(Updates::iterator it);
    void commit(Updates& changes,uint64_t stamp);
public:
    uint64_t expired=0,rejected=0;
    size_t used() const { return bytes; }
    static constexpr size_t image_limit=max_snapshot;
    static constexpr size_t budget=64*1024*1024;
    Cursor cursor() const { return head; }
    size_t size() const { return values.size(); }
    void start();
    void expire(uint64_t stamp);
    const Value* get(const std::string& key) const;
    Usage total(Byte prefix) const { return usage[prefix]; }
    void snapshot(Writer&,uint64_t seconds);
    void recover(Reader&,Cursor,uint64_t seconds);
    Byte run(const MapProgram&,const std::string&,uint64_t stamp,Writer&);
    Byte apply(Reader&,uint64_t stamp);
};
} // namespace peer
