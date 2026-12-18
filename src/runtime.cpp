// SPDX-License-Identifier: Apache-2.0
#include "runtime.h"
#include "mailbox.hpp"
#include "map_store.hpp"
#include "diagnostics.hpp"
#include <algorithm>
#include <atomic>
#include <thread>
#ifdef _WIN32
# include <windows.h>
#endif

namespace peer {
namespace {
constexpr uint64_t rotate_after=60*86400;
constexpr uint64_t refresh_after=24*3600;
constexpr size_t incoming_limit=128+Mailbox::batch*Job::encoded_size;
constexpr size_t outgoing_limit=128+Mailbox::batch*2*Change::encoded_size;
// A different hello prevents incompatible peers exchanging any state, even
// when their initial snapshots would both be empty.
enum Message : Byte { Hello=20, Ready, Image, Request, Response, Rotate,
                      MapHello=30, MapRequest, MapReply };
constexpr size_t map_batch=8;
// Restrict high-resolution timing to the link thread. Never change the
// host-wide timer resolution to reduce idle replication latency.
struct IdleTimer {
#ifdef _WIN32
    HANDLE timer=CreateWaitableTimerExW(nullptr,nullptr,0x00000002,
                                       TIMER_MODIFY_STATE|SYNCHRONIZE);
    ~IdleTimer() { if (timer) CloseHandle(timer); }
#endif
    void pause() {
#ifdef _WIN32
        LARGE_INTEGER due;
        due.QuadPart=-50000;
        if (timer && SetWaitableTimer(timer,&due,0,nullptr,nullptr,FALSE) &&
                WaitForSingleObject(timer,40)==WAIT_OBJECT_0) return;
#endif
        std::this_thread::sleep_for(Millis(5));
    }
};
Deadline deadline(int ms=800) { return Clock::now()+Millis(ms); }
void header(Writer& w, Message m,uint64_t when=utc()) {
    w.integer(m,1);
    w.integer(when);
}
uint64_t expect(Reader& r,Message m) {
    require(r.integer(1)==m,"unexpected message");
    auto when=r.integer();
    require(valid_time(when,utc()),"clock skew");
    return when;
}
template<class Store> void sync_image(Channel& ch,Store& ledger,Cursor other,bool primary) {
    auto here=ledger.cursor();
    require(here.empty() || other.empty() || here.epoch==other.epoch,"inconsistent epochs");
    // The sole writer can be behind only after losing its entire in-memory
    // copy. Never promote a mirror in a partition.
    bool send=primary ? !here.empty() || other.empty() : other.empty() && !here.empty();
    auto until=deadline(Store::image_limit==max_frame ? 5000 : 15000);
    if (send) {
        if (here.empty()) ledger.start();
        Writer w;
        header(w,Image);
        ledger.snapshot(w,utc());
        ch.write(w.data,until);
    } else {
        auto frame=ch.read(until,Store::image_limit);
        Reader r(frame);
        expect(r,Image);
        if (other.empty()) {
            require(here.empty() && !primary,"unexpected initial image");
            Reader preview=r;
            other=Cursor::read(preview);
            require(other.sequence==0,"invalid initial cursor");
        }
        ledger.recover(r,other,utc());
    }
    Writer ready;
    header(ready,Ready);
    ledger.cursor().write(ready);
    ch.write(ready.data,until);
    auto data=ch.read(until,64);
    Reader r(data);
    expect(r,Ready);
    require(Cursor::read(r)==ledger.cursor(),"recovery not confirmed");
    r.finish();
}
void stage(Profile& p) {
    auto now=utc();
    require(p.created<=now+clock_tolerance,"invalid identity age");
    if (now<p.created+rotate_after || p.staged_pin!=Pin{} || p.retired!=Pin{}) return;
    auto name=random_nonce();
    auto id=Identity::create(p.directory,hex(name));
    p.staged_name=name;
    p.staged_pin=id.pin;
    try {
        p.save();
    } catch (...) {
        // A directory sync error may arrive after the atomic rename.
        // Only remove a newly generated key when no committed record uses it.
        auto current=Profile::load(p.directory);
        if (current.key_name!=name && current.staged_name!=name)
            Identity::remove(p.directory,hex(name));
        throw;
    }
}
// Confirm the successor key on an already authenticated channel. Either
// endpoint may lose power at any step. A pending peer key is persisted before
// acknowledging it, and the old pin stops working after proof of possession.
template<class Store> bool negotiate(Channel& ch,Profile& p,Store& ledger,const Id& policy={}) {
    Writer w;
    auto hello=policy==Id{} ? Hello : MapHello;
    header(w,hello);
    if (hello==MapHello) w.id(policy);
    w.integer(p.primary,1);
    w.id(p.cluster);
    ledger.cursor().write(w);
    w.id(p.staged_pin);
    auto until=deadline(3000);
    ch.write(w.data,until);
    auto data=ch.read(until,208);
    Reader r(data);
    expect(r,hello);
    if (hello==MapHello) require(r.id()==policy,"different map programs");
    require(r.integer(1)==!p.primary && r.id<Pin>()==p.cluster,"wrong role or cluster");
    auto other=Cursor::read(r);
    auto next=r.id<Pin>();
    r.finish();
    if (p.remote_next!=Pin{} && ch.remote()==p.remote_next) {
        p.remote_pin=p.remote_next;
        p.remote_next={};
        p.save();
    }
    if (next!=Pin{}) {
        require(next!=p.local_pin && next!=p.remote_pin &&
                (p.remote_next==Pin{} || p.remote_next==next),"conflicting rollover");
        if (p.remote_next==Pin{}) {
            p.remote_next=next;
            p.save();
        }
    }
    if (p.staged_pin!=Pin{} || next!=Pin{}) {
        Writer ack;
        header(ack,Rotate);
        ack.id(next);
        ch.write(ack.data,until);
        auto message=ch.read(until,64);
        Reader confirm(message);
        expect(confirm,Rotate);
        require(confirm.id<Pin>()==p.staged_pin,"rollover not acknowledged");
        confirm.finish();
        if (p.staged_pin!=Pin{}) {
            auto check=Identity::open(p.directory,hex(p.staged_name));
            require(check.pin==p.staged_pin,"missing successor");
            p.retired=p.key_name;
            p.key_name=p.staged_name;
            p.local_pin=p.staged_pin;
            p.created=utc();
            p.staged_name=p.staged_pin={};
            p.save();
        }
        return false;
    }
    sync_image(ch,ledger,other,p.primary);
    if (p.retired!=Pin{}) {
        Identity::remove(p.directory,hex(p.retired));
        p.retired={};
        p.save();
    }
    return true;
}

class Link {
    Diagnostics& log;
    void publish(uint64_t sequence,size_t entries) {
        queue.link(true,sequence,entries);
        if (!program) return;
        log.expired.store(records.expired,std::memory_order_relaxed);
        log.rejected.store(records.rejected,std::memory_order_relaxed);
        log.bytes.store(records.used(),std::memory_order_relaxed);
    }
    Ledger ledger;
    MapStore records;
    const MapProgram* program;
    Mailbox& queue;
    const std::atomic<bool>& stopped;
    std::string directory;

    void serve(Channel& ch,Deadline refresh) {
        std::vector<std::pair<Job,Result>> waiting;
        while (!stopped && Clock::now()<refresh) {
            auto until=deadline();
            auto data=ch.read(until,incoming_limit);
            Reader r(data);
            expect(r,Request);
            require(Cursor::read(r)==ledger.cursor(),"out of sequence");
            auto n=r.integer(2);
            require(n<=Mailbox::batch && r.left()==n*Job::encoded_size,"invalid request batch");
            // This request confirms that the full preceding batch was applied.
            for (auto& item:waiting) queue.answer(item.first,item.second);
            waiting.clear();
            // Both replicas expire idle records on the same heartbeat even
            // when no HTTP request is updating the ledger.
            auto now=utc();
            ledger.expire(now);
            publish(ledger.cursor().sequence,ledger.size());
            auto local=queue.take();
            Writer reply;
            header(reply,Response,now);
            ledger.cursor().write(reply);
            reply.integer(n+local.size(),2);
            auto record=[&](const Job& job,unsigned source) {
                auto sequence=ledger.cursor().sequence+(job.lookup ? 0 : 1);
                Change op{job.key,sequence,now,source,job.context,job.lookup};
                auto value=ledger.apply(op,now);
                if (!value.confirmed) op.sequence=0;
                op.write(reply);
                return value;
            };
            for (size_t i=0;i<n;++i) record(Job::read(r),2);
            r.finish();
            for (const auto& job:local) waiting.emplace_back(job,record(job,1));
            ch.write(reply.data,until);
        }
    }
    void follow(Channel& ch,Deadline refresh) {
        IdleTimer idle;
        while (!stopped && Clock::now()<refresh) {
            auto local=queue.take();
            auto until=deadline();
            Writer request;
            header(request,Request);
            ledger.cursor().write(request);
            request.integer(local.size(),2);
            for (const auto& job:local) job.write(request);
            ch.write(request.data,until);
            auto data=ch.read(until,outgoing_limit);
            Reader r(data);
            auto now=expect(r,Response);
            require(Cursor::read(r)==ledger.cursor(),"out of sequence");
            auto n=r.integer(2);
            require(n>=local.size() && n<=local.size()+Mailbox::batch && r.left()==n*Change::encoded_size,
                    "invalid response batch");
            ledger.expire(now);
            std::vector<Result> results;
            for (size_t i=0;i<n;++i) {
                auto op=Change::read(r);
                require(op.when==now && (i<local.size() ? op.source==2 && op.key==local[i].key &&
                        op.context==local[i].context && op.lookup==local[i].lookup : op.source==1),
                        "wrong response key");
                Result result{};
                if (op.sequence || op.lookup) {
                    result=ledger.apply(op,utc());
                    require(result.confirmed,"inconsistent mirror");
                }
                if (i<local.size()) results.push_back(result);
            }
            r.finish();
            publish(ledger.cursor().sequence,ledger.size());
            for (size_t i=0;i<local.size();++i) queue.answer(local[i],results[i]);
            if (!n) idle.pause();
        }
    }
    #include "map_link.inc"
    void session(Profile& p,Socket socket) {
        log.stage="identity";
        auto identity=Identity::open(directory,hex(p.key_name));
        require(identity.pin==p.local_pin,"missing enrolled identity");
        log.stage="tls";
        Channel ch(std::move(socket),identity,p.primary,Channel::Purpose::Data,
                   p.remote_pin,deadline(2500),p.remote_next);
        ++log.handshakes;
        log.stage="synchronize";
        if (program) {
            if (!negotiate(ch,p,records,program->identity())) return;
        } else if (!negotiate(ch,p,ledger)) return;
        log.stage="replicate";
        auto refresh=Clock::now()+std::chrono::seconds(refresh_after);
        if (program) {
            if (p.primary) serve_map(ch,refresh); else follow_map(ch,refresh);
        } else if (p.primary) serve(ch,refresh); else follow(ch,refresh);
    }
    void own() {
        log.stage="ownership";
        Instance lock(directory);
        log.stage="enrollment";
        queue.link(false);
        auto p=Profile::load(directory);
        Socket listener;
        log.stage="listen";
        if (p.primary) listener=Socket::listen_on(Address(p.local));
        while (!stopped) {
            try {
                log.stage="enrollment";
                p=Profile::load(directory);
                stage(p);
                log.stage=p.primary?"accept":"connect";
                Address remote(p.remote);
                if (p.primary) {
                    std::string ip;
                    auto socket=listener.accept_one(deadline(400),&ip);
                    require(ip==remote.ip,"unexpected peer");
                    session(p,std::move(socket));
                } else {
                    session(p,Socket::connect_to(Address(p.local),remote,deadline(400)));
                }
            } catch (const Error& e) {
                if (!stopped) log.failed(e.what());
            } catch (...) {
                if (!stopped) log.failed();
            }
            queue.link(false);
            if (!stopped) std::this_thread::sleep_for(Millis(100));
        }
    }
public:
    Link(Diagnostics& diagnostics,Mailbox& q,const std::atomic<bool>& stop,const std::string& path,const MapProgram* map)
        :log(diagnostics),program(map),queue(q),stopped(stop),directory(path) {}
    void run() noexcept {
        while (!stopped) {
            try { own(); }
            catch (...) {
                if (std::strcmp(log.stage.load(),"ownership")) log.failed();
                // Another child may own the link. Take over when it leaves
                // and recover from the peer before publishing readiness.
                std::this_thread::sleep_for(Millis(200));
            }
        }
    }
};
} // namespace
} // namespace peer

struct peer_runtime {
    std::unique_ptr<peer::MapProgram> program;
    peer::Mailbox queue;
    std::atomic<bool> stopping{false};
    peer::Diagnostics log;
    peer::Link link;
    std::thread worker;
    peer_runtime(const peer::Profile& p,const char* file)
        :program(file?std::make_unique<peer::MapProgram>(file):nullptr),
         queue(p,program?program->identity():peer::Id{}),log(queue),link(log,queue,stopping,p.directory,program.get()),
         worker([this]{ link.run(); }) {}
    ~peer_runtime() {
        stopping=true;
        if (worker.joinable()) worker.join();
    }
};

int peer_map_valid(const char* path) try {
    if (!path) return 0;
    peer::MapProgram program(path);
    return 1;
} catch (...) { return 0; }
peer_runtime* peer_start(const char* directory,const char* map,const char* prefix,const char* control,
                         void (*warning)(void*),void* server) try {
    if (!directory) return nullptr;
    auto profile=peer::Profile::load(directory);
    auto id=peer::Identity::open(directory,peer::hex(profile.key_name));
    peer::require(id.pin==profile.local_pin,"wrong key");
    auto* runtime=new peer_runtime(profile,map);
    runtime->log.start(prefix,control,profile.primary,warning,server);
    return runtime;
} catch (...) { return nullptr; }
void peer_stop(peer_runtime* runtime) { delete runtime; }
int peer_health(peer_runtime* rt,uint64_t* sequence,uint64_t* entries,uint64_t* age_ms) try {
    return rt && sequence && entries && age_ms && rt->queue.health(*sequence,*entries,*age_ms);
} catch (...) { return 0; }
const char* peer_observe(peer_runtime* rt,const char* digest,const char* context,int lookup,
                         uint64_t* count,unsigned* sources,unsigned* contexts) try {
    if (!rt || rt->program || !digest || !count || !sources || !contexts) return "inactive";
    peer::Job job{0,peer::parse_id(digest),context ? peer::parse_id(context) : peer::Id{},lookup!=0};
    if (context && (job.lookup || job.context==peer::Id{})) {
        if (rt->log.enabled()) rt->log.record("invalid",peer::Clock::now());
        return "invalid";
    }
    const char* reason="capacity";
    auto start=rt->log.enabled()?peer::Clock::now():peer::Deadline{};
    auto result=rt->queue.submit(job,peer::Millis(250),reason);
    if (rt->log.enabled()) rt->log.record(result.confirmed?nullptr:reason,start);
    if (!result.confirmed) return reason;
    *count=result.count;
    *sources=result.sources;
    *contexts=result.contexts;
    return nullptr;
} catch (...) {
    if (rt && rt->log.enabled()) rt->log.record("busy",peer::Clock::now());
    return "busy";
}
const char* peer_map(peer_runtime* rt,const char* input,int* code) try {
    if (!rt || !rt->program || !input || !code) return "inactive";
    if (!peer::valid_input(input)) {
        if (rt->log.enabled()) rt->log.record("invalid",peer::Clock::now());
        return "invalid";
    }
    peer::Job job{};
    std::memcpy(job.input.data(),input,std::strlen(input));
    const char* reason="map";
    auto start=rt->log.enabled()?peer::Clock::now():peer::Deadline{};
    auto result=rt->queue.submit(job,peer::Millis(250),reason);
    if (rt->log.enabled()) rt->log.record(result.confirmed?nullptr:reason,start);
    if (!result.confirmed) return reason;
    *code=static_cast<int>(result.count);
    return nullptr;
} catch (...) {
    if (rt && rt->log.enabled()) rt->log.record("busy",peer::Clock::now());
    return "busy";
}
