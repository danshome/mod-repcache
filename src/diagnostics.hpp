// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "mailbox.hpp"
#include "map_store.hpp"
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <condition_variable>
#include <mutex>

namespace peer {
// Only fixed labels and numeric aggregates cross into the log. Neither the
// request thread nor the network owner performs diagnostic filesystem I/O.
class Diagnostics {
    enum Level { Errors, Warnings, Info, Debug, Trace };
    enum Outcome { Confirmed, Offline, Timeout, Full, Interrupted, Capacity,
                   MapFailure, Invalid, Busy, Exhausted, Other, Count };
    static constexpr const char* labels[Count]={"replicated","offline","timeout","full",
        "interrupted","capacity","map","invalid","busy","exhausted","other"};
    std::atomic<uint64_t> counts[Count]{};
    std::atomic<uint64_t> slowest{0};
    std::atomic<bool> done{false};
    std::mutex mutex;
    std::condition_variable wake;
    std::thread writer;

    static Level level(const std::string& path) {
        namespace fs=std::filesystem;
        std::error_code ec;
        auto modified=fs::last_write_time(path,ec);
        if (ec || !fs::is_regular_file(path,ec)) return Info;
        if (fs::file_size(path,ec)>16 || ec) return Info;
        std::ifstream file(path);
        char data[17]{};
        file.read(data,sizeof data);
        if (!file.eof()) return Info;
        std::string setting(data,static_cast<size_t>(file.gcount()));
        if (!setting.empty() && setting.back()=='\n') setting.pop_back();
        if (!setting.empty() && setting.back()=='\r') setting.pop_back();
        if (setting=="error") return Errors;
        if (setting=="warn") return Warnings;
        auto age=fs::file_time_type::clock::now()-modified;
        if (age<decltype(age)::zero() || age>=std::chrono::minutes(15)) return Info;
        if (setting=="debug") return Debug;
        if (setting=="trace") return Trace;
        return Info;
    }

    void run(const std::string& prefix,const std::string& control,bool primary) noexcept {
        using namespace std::chrono;
        auto next=steady_clock::now();
        std::array<Clock::time_point,Categories> reminder{};
        int previous=-1;
        bool started=false, wasReady=false, failedWrite=false;
        uint64_t lastSessions=0, lastErrors=0, peak=0;
        std::array<uint64_t,Categories> last{};
#ifdef _WIN32
        auto pid=_getpid();
#else
        auto pid=getpid();
#endif
        while (!done) {
            try {
                auto now=steady_clock::now();
                auto verbosity=level(control);
                auto time=std::time(nullptr);
                std::tm utcTime{};
#ifdef _WIN32
                gmtime_s(&utcTime,&time);
#else
                gmtime_r(&time,&utcTime);
#endif
                char date[16],stamp[32];
                std::strftime(date,sizeof date,"%Y%m%d",&utcTime);
                std::strftime(stamp,sizeof stamp,"%Y-%m-%dT%H:%M:%SZ",&utcTime);
                std::ostringstream lines;
                auto emit=[&](Level severity,const char* event)->std::ostream& {
                    static const char* names[]={"ERROR","WARN","INFO","DEBUG","TRACE"};
                    return lines<<stamp<<" pid="<<pid<<" level="<<names[severity]<<" event="<<event;
                };
                uint64_t sequence=0,entries=0,age=0;
                bool ready=false;
                try { ready=queue.health(sequence,entries,age); }
                catch (...) { ++failures[SharedMemory]; }
                auto sessions=handshakes.load();
                auto phase=stage.load();
                if (failedWrite) emit(Errors,"log_write_restored")<<"\n";
                auto errors=counts[Timeout]+counts[Full]+counts[Capacity]+counts[MapFailure]+counts[Busy];
                if (!started && verbosity>=Info)
                    emit(Info,"startup")<<" version=" REPCACHE_VERSION " role="<<(primary?"primary":"replica")
                        <<" enrollment=verified\n";
                if (previous!=verbosity && verbosity>=Info)
                    emit(Info,"log_level")<<" detail="<<(verbosity==Trace?"trace":verbosity==Debug?"debug":"info")<<"\n";
                if (verbosity>=Info && sessions!=lastSessions)
                    emit(Info,"peer_authenticated")<<" tls=1.3 sessions="<<sessions<<"\n";
                if (verbosity>=Info && ready && !wasReady)
                    emit(Info,"replication_ready")<<" sequence="<<sequence<<"\n";
                if (wasReady && !ready && verbosity>=Warnings)
                    emit(Warnings,"replication_unavailable")<<" stage="<<phase<<"\n";
                auto pending=last;
                {
                    for (int i=0;i<Categories;++i) {
                        if (now<reminder[i] && verbosity<Debug) continue;
                        pending[i]=failures[i].load();
                        auto severity=i<Accept?Errors:Warnings;
                        if (pending[i]!=last[i] && verbosity>=severity)
                            emit(severity,"link_failure")<<" reason="<<causes[i]
                                <<" count="<<pending[i]<<"\n";
                    }
                }
                auto sample=now>=next || previous!=verbosity;
                if (errors!=lastErrors && sample)
                    emit(Errors,"request_failures")<<" total="<<errors<<" timeout="<<counts[Timeout]
                        <<" full="<<counts[Full]<<" capacity="<<counts[Capacity]<<" map="<<counts[MapFailure]
                        <<" busy="<<counts[Busy]<<"\n";
                if (sample) {
                    if (verbosity>=Info) {
                        peak=std::max(peak,slowest.exchange(0));
                        auto& line=emit(verbosity,"statistics");
                        line<<" ready="<<ready<<" stage="<<phase<<" sequence="<<sequence
                            <<" ack_ms="<<(ready?std::to_string(age):"na")<<" entries="<<entries<<" expired="<<expired<<" map_bytes="<<bytes
                            <<" map_limit="<<MapStore::budget<<" capacity_rejects="<<rejected
                            <<" max_wait_us="<<peak;
                        for (int i=0;i<Count;++i) line<<" "<<labels[i]<<"="<<counts[i];
                        line<<"\n";
                    }
                }
                auto data=lines.str();
                if (!data.empty()) {
                    auto path=prefix+"_"+date+"_events.log";
                    auto type=std::filesystem::symlink_status(path).type();
                    if (type!=std::filesystem::file_type::regular && type!=std::filesystem::file_type::not_found)
                        throw std::ios_base::failure("invalid event destination");
                    std::ofstream out(path,std::ios::app);
                    out<<data<<std::flush;
                    if (!out) throw std::ios_base::failure("event log");
                }
                if (sample) {
                    next=now+seconds(verbosity==Trace?1:verbosity==Debug?5:60);
                    lastErrors=errors;
                    peak=0;
                }
                for (int i=0;i<Categories;++i)
                    if (last[i]!=pending[i]) reminder[i]=now+seconds(30);
                last=pending;
                previous=verbosity;
                failedWrite=false;
                started=true;
                wasReady=ready;
                lastSessions=sessions;
            } catch (...) {
                if (!failedWrite) warn(context);
                failedWrite=true;
            }
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait_for(lock,seconds(1),[this]{return done.load();});
        }
    }
    enum Category { Listen, Pin, Certificate, Tls, Skew, Policy, Sync, Enrollment, SharedMemory,
                    Accept, Connect, Replicate, Categories };
    static constexpr const char* causes[Categories]={"listen","pin_mismatch","certificate","tls",
        "clock_skew","policy_mismatch","synchronize","enrollment","mailbox",
        "accept","connect","replicate"};
    std::atomic<uint64_t> failures[Categories]{};
    Mailbox& queue;
    void (*warn)(void*)=nullptr;
    void* context=nullptr;
public:
    explicit Diagnostics(Mailbox& mailbox):queue(mailbox) {}
    bool enabled() const noexcept { return writer.joinable(); }
    std::atomic<const char*> stage{"startup"};
    std::atomic<uint64_t> handshakes{0},expired{0},bytes{0},rejected{0};
    void failed(const char* message="") noexcept {
        const char* phase=stage.load();
        Category index=Enrollment;
        if (!std::strcmp(phase,"listen")) index=Listen;
        else if (!std::strcmp(message,"peer key mismatch")) index=Pin;
        else if (!std::strcmp(message,"invalid peer certificate")) index=Certificate;
        else if (!std::strcmp(message,"clock skew")) index=Skew;
        else if (!std::strcmp(message,"different map programs")) index=Policy;
        else for (int i=0;i<Categories;++i)
            if (!std::strcmp(phase,causes[i])) index=static_cast<Category>(i);
        ++failures[index];
    }
    void record(const char* reason,Clock::time_point start) noexcept {
        int i=0;
        if (reason) for (i=1;i<Other && std::strcmp(reason,labels[i]);++i) {}
        counts[i].fetch_add(1,std::memory_order_relaxed);
        uint64_t elapsed=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
        auto old=slowest.load();
        while (old<elapsed && !slowest.compare_exchange_weak(old,elapsed)) {}
    }
    void start(const char* prefix,const char* control,bool primary,void (*warning)(void*),void* server) noexcept {
        warn=warning;
        context=server;
        if (!prefix || !control) return;
        try { writer=std::thread(&Diagnostics::run,this,std::string(prefix),std::string(control),primary); }
        catch (...) { warn(context); }
    }
    ~Diagnostics() {
        done=true;
        wake.notify_one();
        if (writer.joinable()) writer.join();
    }
};
} // namespace peer
