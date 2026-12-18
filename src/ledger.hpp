// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "peer.hpp"
#include <list>
#include <map>
#include <iterator>

namespace peer {
struct Result {
    uint64_t count=0;
    unsigned sources=0;
    unsigned contexts=0;
    bool confirmed=false;
};
struct Change {
    static constexpr size_t encoded_size=82;
    Id key{};
    uint64_t sequence=0;
    uint64_t when=0;
    unsigned source=0;
    Id context{};
    bool lookup=false;
    void write(Writer& w) const {
        w.id(key); w.integer(sequence); w.integer(when); w.integer(source,1);
        w.id(context); w.integer(lookup,1);
    }
    static Change read(Reader& r) {
        Change op{r.id(),r.integer(),r.integer(),static_cast<unsigned>(r.integer(1)),r.id()};
        auto flag=r.integer(1);
        require(flag<=1 && (!flag || op.context==Id{}),"invalid operation");
        op.lookup=flag!=0;
        return op;
    }
};

struct Cursor {
    Id epoch{};
    uint64_t sequence=0;
    bool empty() const { return epoch==Id{}; }
    void write(Writer& w) const { w.id(epoch); w.integer(sequence); }
    static Cursor read(Reader& r) {
        Cursor c{r.id(),r.integer()};
        require(!c.empty() || !c.sequence,"invalid cursor");
        return c;
    }
    bool operator==(const Cursor& rhs) const {
        return epoch==rhs.epoch && sequence==rhs.sequence;
    }
};

// One writer owns the sequence. A mirror can restore a cold writer but never
// promotes itself. The worker serializes changes and recovery on one stream.
class Ledger {
    struct Entry {
        Result value;
        Id first;
        uint64_t touched;
        std::list<Id>::iterator position;
    };
    std::list<Id> order;
    std::map<Id,Entry> rows;
    Cursor head{};
    uint64_t last=0;
    void prune(uint64_t now) {
        while (!order.empty()) {
            auto it=rows.find(order.front());
            require(it!=rows.end(),"corrupt index");
            if (it->second.touched>now || now-it->second.touched<idle_seconds) break;
            order.pop_front();
            rows.erase(it);
        }
    }
    void add(const Id& key,Result result,const Id& first,uint64_t touched) {
        order.push_back(key);
        try {
            require(rows.emplace(key,Entry{result,first,touched,std::prev(order.end())}).second,
                    "duplicate entry");
        } catch (...) { order.pop_back(); throw; }
    }
public:
    static constexpr size_t image_limit=max_frame;
    Ledger()=default;
    Ledger(const Ledger&)=delete;
    Ledger& operator=(const Ledger&)=delete;
    Cursor cursor() const { return head; }
    size_t size() const { return rows.size(); }
    void expire(uint64_t watermark) {
        require(watermark && watermark>=last,"clock regressed");
        prune(watermark);
    }
    void start() {
        require(head.empty(),"already started");
        head.epoch=random_id();
        require(!head.empty(),"invalid epoch");
    }
    Result apply(const Change& op,uint64_t now) {
        require(!head.empty() && (op.lookup ? op.sequence==head.sequence && op.context==Id{} :
                    head.sequence<UINT64_MAX && op.sequence==head.sequence+1) &&
                (op.source==1 || op.source==2) && op.when>=last && valid_time(op.when,now),
                "invalid change or clock");
        prune(op.when);
        auto it=rows.find(op.key);
        // A lookup is ordered with mutations but never creates, increments or
        // refreshes a key. A confirmed miss differs from a failed observation.
        if (op.lookup) return it==rows.end() ? Result{0,0,0,true} : it->second.value;
        Result result{1,op.source,op.context==Id{} ? 0u : 1u,true};
        if (it==rows.end()) {
            if (rows.size()>=max_keys) return {};
            add(op.key,result,op.context,op.when);
        } else {
            auto& entry=it->second;
            ++entry.value.count;
            entry.value.sources|=op.source;
            // Keep only one context until a distinct one appears. Then discard
            // both digests and retain only the saturated indicator until expiry.
            if (op.context!=Id{} && entry.value.contexts<2 && entry.first!=op.context) {
                ++entry.value.contexts;
                entry.first=entry.value.contexts==1 ? op.context : Id{};
            }
            entry.touched=op.when;
            order.splice(order.end(),order,entry.position);
            result=entry.value;
        }
        head.sequence=op.sequence;
        last=op.when;
        return result;
    }
    void snapshot(Writer& w,uint64_t now) {
        require(!head.empty() && now>=last,"clock regressed");
        prune(now);
        head.write(w);
        w.integer(last);
        w.integer(rows.size(),4);
        for (const auto& key:order) {
            const Entry& row=rows.at(key);
            w.id(key);
            w.integer(row.value.count);
            w.integer(row.touched);
            w.integer(row.value.sources,1);
            w.id(row.first);
            w.integer(row.value.contexts,1);
        }
    }
    void recover(Reader& r,Cursor expected,uint64_t now) {
        Ledger stage;
        stage.head=Cursor::read(r);
        stage.last=r.integer();
        require(!stage.head.empty() && stage.head==expected &&
                (head.empty() || (stage.head.epoch==head.epoch && stage.head.sequence>=head.sequence)) &&
                stage.last<=now+clock_tolerance && stage.last>=last &&
                (stage.last==0)==(stage.head.sequence==0),"snapshot cursor mismatch");
        auto n=r.integer(4);
        require(n<=max_keys && r.left()==n*82,"invalid snapshot length");
        uint64_t prev=0,budget=stage.head.sequence;
        for (uint64_t i=0;i<n;++i) {
            auto key=r.id();
            auto count=r.integer(),touched=r.integer();
            auto mask=static_cast<unsigned>(r.integer(1));
            auto first=r.id();
            auto contexts=static_cast<unsigned>(r.integer(1));
            require(touched && touched>=prev && touched<=stage.last && count && count<=budget &&
                    contexts<=2 && contexts<=count && (contexts==1)==(first!=Id{}) &&
                    mask && mask<=3 && (mask!=3 || count>1),"invalid snapshot entry");
            budget-=count;
            prev=touched;
            stage.add(key,{count,mask,contexts,true},first,touched);
        }
        r.finish();
        // Use the writer's time for expiry. A faster mirror clock cannot
        // discard a row the next ordered operation still needs.
        rows.swap(stage.rows);
        order.swap(stage.order);
        head=stage.head;
        last=stage.last;
    }
};
} // namespace peer
