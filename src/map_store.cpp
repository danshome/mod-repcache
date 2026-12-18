// SPDX-License-Identifier: Apache-2.0
#include "map_store.hpp"
#include <algorithm>

namespace peer {
namespace {
constexpr size_t max_writes=512;
size_t cost(const std::string& key,const Value& value) {
    return 192+key.size()*2+value.data.size();
}
void string_field(Writer& out,const std::string& text,unsigned width) {
    out.integer(text.size(),width);
    out.data.insert(out.data.end(),text.begin(),text.end());
}
std::string string_field(Reader& in,unsigned width,size_t maximum) {
    size_t len=static_cast<size_t>(in.integer(width));
    require(len<=maximum && len<=in.left(),"invalid map field");
    std::string value(in.bytes.begin()+in.pos,in.bytes.begin()+in.pos+len);
    in.pos+=len;
    return value;
}
void write_rows(Writer& out,const Updates& rows) {
    out.integer(rows.size(),4);
    for (const auto& entry:rows) {
        string_field(out,entry.first,1);
        const auto& v=entry.second;
        out.integer(v.expires);
        out.integer(v.weight,4);
        string_field(out,v.data,4);
    }
}
Updates read_rows(Reader& r,size_t limit,size_t budget) {
    Updates rows;
    size_t n=static_cast<size_t>(r.integer(4));
    require(n<=limit && n<=r.left()/18,"invalid record count");
    for (size_t i=0;i<n;++i) {
        auto key=string_field(r,1,96);
        Value value;
        value.expires=r.integer();
        value.weight=static_cast<unsigned>(r.integer(4));
        value.data=string_field(r,4,max_map_value);
        const auto amount=cost(key,value);
        require(valid_map_key(key) && budget>=amount &&
                rows.emplace(std::move(key),std::move(value)).second,"invalid record");
        budget-=amount;
    }
    return rows;
}
}
bool valid_input(const std::string& input) {
    return !input.empty() && input.size()<=max_map_input &&
           std::all_of(input.begin(),input.end(),[](unsigned char c){return c>=33 && c<=126;});
}
bool valid_map_key(const std::string& key) {
    return !key.empty() && key.size()<=96 &&
        key.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ:.-_")==std::string::npos;
}
const Value* MapStore::get(const std::string& key) const {
    auto it=values.find(key);
    return it==values.end()?nullptr:&it->second;
}
void MapStore::erase(Updates::iterator it) {
    const auto& key=it->first;
    const auto& value=it->second;
    auto& group=usage[static_cast<Byte>(key[0])];
    --group.count;
    group.weight-=value.weight;
    bytes-=cost(key,value);
    values.erase(it);
}
void MapStore::expire(uint64_t stamp) {
    require(stamp && stamp>=last,"map clock regressed");
    while (!timers.empty() && timers.begin()->first<=stamp) {
        auto it=values.find(timers.begin()->second);
        require(it!=values.end() && it->second.expires==timers.begin()->first,"invalid expiration");
        erase(it);
        ++expired;
        timers.erase(timers.begin());
    }
    last=stamp;
}
void MapStore::start() {
    require(head.empty(),"map already started");
    head.epoch=random_id();
    require(!head.empty(),"invalid epoch");
}
void MapStore::commit(Updates& changes,uint64_t stamp) {
    // Allocate all indexes before changing live data. Moving map nodes and
    // erasing by iterator do not allocate on the commit path.
    Timers next;
    std::vector<std::pair<Updates::iterator,Timers::iterator>> old;
    size_t projected=bytes;
    for (auto it=changes.begin();it!=changes.end();) {
        auto& key=it->first;
        auto& value=it->second;
        require(valid_map_key(key) && value.weight<=65536 && value.data.size()<=max_map_value,
                "invalid map value");
        auto prev=values.find(key);
        if (prev!=values.end()) {
            auto timer=timers.find({prev->second.expires,key});
            require(timer!=timers.end(),"map timer missing");
            old.emplace_back(prev,timer);
            projected-=cost(prev->first,prev->second);
        }
        if (!value.expires) {
            require(value.data.empty() && !value.weight,"invalid removal");
            it=changes.erase(it);
        } else {
            require(value.expires>stamp && value.expires-stamp<=max_lifetime,"invalid map expiry");
            projected+=cost(key,value);
            next.emplace(value.expires,key);
            ++it;
        }
    }
    if (projected>budget) ++rejected;
    require(projected<=budget,"map capacity");
    for (auto p:old) { timers.erase(p.second); erase(p.first); }
    for (const auto& change:changes) {
        auto& group=usage[static_cast<Byte>(change.first[0])];
        ++group.count;
        group.weight+=change.second.weight;
    }
    values.merge(changes);
    timers.merge(next);
    bytes=projected;
}
void MapStore::snapshot(Writer& w,uint64_t seconds) {
    require(!head.empty() && last/1000<=seconds+clock_tolerance,"invalid map clock");
    expire(std::max(seconds*1000,last));
    head.write(w);
    w.integer(last);
    write_rows(w,values);
}
void MapStore::recover(Reader& r,Cursor expected,uint64_t seconds) {
    MapStore next;
    next.head=Cursor::read(r);
    next.last=r.integer();
    require(!next.head.empty() && next.head==expected && next.last &&
            (head.empty() || (head.epoch==next.head.epoch && head.sequence<=next.head.sequence)) &&
            next.last>=last && valid_time(next.last/1000,seconds),"invalid map snapshot");
    auto changes=read_rows(r,budget/192,budget);
    r.finish();
    require(next.head.sequence || changes.empty(),"unsequenced records");
    const auto n=changes.size();
    next.commit(changes,next.last);
    require(next.size()==n,"snapshot contains deletion");
    *this=std::move(next);
}
Byte MapStore::run(const MapProgram& program,const std::string& input,uint64_t stamp,Writer& reply) {
    require(!head.empty() && stamp==last && head.sequence<UINT64_MAX,"invalid map writer");
    Writer wire;
    try {
        Updates changes;
        require(valid_input(input),"invalid map input");
        Byte code=program.evaluate(*this,input,stamp,changes);
        require(code!=map_error && changes.size()<=max_writes,"map evaluation failed");
        wire.integer(code,1);
        write_rows(wire,changes);
        require(wire.data.size()<=max_delta,"excessive map changes");
        commit(changes,stamp);
        ++head.sequence;
    } catch (const Error&) {
        reply.integer(map_error,1);
        return map_error;
    }
    reply.data.insert(reply.data.end(),wire.data.begin(),wire.data.end());
    return wire.data.front();
}
Byte MapStore::apply(Reader& in,uint64_t stamp) {
    require(!head.empty() && stamp==last && head.sequence<UINT64_MAX,"invalid map mirror");
    auto start=in.pos;
    Byte code=static_cast<Byte>(in.integer(1));
    if (code!=map_error) {
        auto changes=read_rows(in,max_writes,max_delta*2);
        require(in.pos-start<=max_delta,"excessive map changes");
        commit(changes,stamp);
        ++head.sequence;
    }
    return code;
}
} // namespace peer
