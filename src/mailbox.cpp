// SPDX-License-Identifier: Apache-2.0
#include "mailbox.hpp"
#include <thread>
#include <algorithm>
#ifdef _WIN32
# include <windows.h>
#else
# include <fcntl.h>
# include <unistd.h>
# include <sys/file.h>
# include <sys/mman.h>
# include <sys/stat.h>
#endif

namespace peer {
namespace {
constexpr size_t slots=512;
constexpr uint64_t signature=0x5243503100010004ULL;
enum Phase : unsigned { Free, Pending, Working, Finished };
struct Slot {
    Job request;
    Result answer;
    uint64_t deadline;
    Phase phase;
};
struct Shared {
    uint64_t magic,heartbeat,issued,first,sequence,active;
    Slot slot[slots];
};
uint64_t ticks() {
    return static_cast<uint64_t>(std::chrono::duration_cast<Millis>(Clock::now().time_since_epoch()).count());
}
}
struct Mailbox::Impl {
    Shared* ring=nullptr;
    std::timed_mutex local;
    // Wake a waiting request directly on this child. Other MPM children
    // still see the response through the shared mailbox on their next poll.
    struct Notice {
        std::mutex mutex;
        std::condition_variable changed;
        uint64_t finished=0;
    };
    std::array<Notice,slots> notice;
#ifdef _WIN32
    HANDLE lock=nullptr,view=nullptr;
    ~Impl() {
        if (ring) UnmapViewOfFile(ring);
        if (view) CloseHandle(view);
        if (lock) CloseHandle(lock);
    }
#else
    int lock=-1,view=-1;
    ~Impl() {
        if (ring) munmap(ring,sizeof(Shared));
        if (view>=0) close(view);
        if (lock>=0) close(lock);
    }
#endif
    struct Guard {
        Impl& self;
        std::unique_lock<std::timed_mutex> guard;
        explicit Guard(Impl& owner):self(owner),guard(owner.local,std::defer_lock) {
            auto end=Clock::now()+Millis(75);
            require(guard.try_lock_until(end),"mailbox busy");
#ifdef _WIN32
            DWORD state=WaitForSingleObject(self.lock,25);
            require(state==WAIT_OBJECT_0 || state==WAIT_ABANDONED,"mailbox busy");
            if (state==WAIT_ABANDONED && self.ring) self.ring->heartbeat=0;
#else
            while (flock(self.lock,LOCK_EX|LOCK_NB)) {
                require((errno==EWOULDBLOCK || errno==EINTR) && Clock::now()<end,"mailbox busy");
                // Let the process holding the file lock run on busy machines.
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
#endif
        }
        ~Guard(){
#ifdef _WIN32
            ReleaseMutex(self.lock);
#else
            flock(self.lock,LOCK_UN);
#endif
        }
    };
    void open(const Profile& p,const Id& program) {
        Writer w;
        w.integer(signature);
        w.id(p.cluster); w.integer(p.primary,1);
        if (program!=Id{}) w.id(program);
        auto name=hex(sha256(w.data));
#ifdef _WIN32
        std::string prefix="Local\\rcp-"+name;
        lock=CreateMutexA(nullptr,FALSE,(prefix+"-lock").c_str());
        require(lock!=nullptr,"cannot open mailbox lock");
        Guard guard(*this);
        view=CreateFileMappingA(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(Shared),prefix.c_str());
        require(view!=nullptr,"cannot open mailbox");
        bool fresh=GetLastError()!=ERROR_ALREADY_EXISTS;
        ring=static_cast<Shared*>(MapViewOfFile(view,FILE_MAP_ALL_ACCESS,0,0,sizeof(Shared)));
        require(ring!=nullptr,"cannot map mailbox");
#else
        lock=::open((p.directory+"/claim.lock").c_str(),O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0600);
        require(lock>=0,"cannot open mailbox lock");
        Guard guard(*this);
        std::string path="/rc2_"+name.substr(0,24);
        view=shm_open(path.c_str(),O_RDWR|O_CREAT|O_EXCL,0600);
        bool fresh=view>=0;
        if (!fresh) view=shm_open(path.c_str(),O_RDWR,0600);
        struct stat st{};
        require(view>=0 && fstat(view,&st)==0 && st.st_uid==geteuid() && !(st.st_mode&077),
                "unsafe mailbox");
        long page=sysconf(_SC_PAGESIZE);
        require(page>0,"unknown page size");
        auto bytes=static_cast<off_t>(((sizeof(Shared)+page-1)/page)*page);
        require(fresh ? ftruncate(view,bytes)==0 : st.st_size==bytes,"invalid mailbox size");
        void* m=mmap(nullptr,sizeof(Shared),PROT_READ|PROT_WRITE,MAP_SHARED,view,0);
        require(m!=MAP_FAILED,"cannot map mailbox");
        ring=static_cast<Shared*>(m);
#endif
        if (fresh) {
            new(ring) Shared{};
            ring->magic=signature;
        }
        require(ring->magic==signature,"wrong mailbox version");
    }
};
Mailbox::Mailbox(const Profile& p,const Id& program):impl(std::make_unique<Impl>()) { impl->open(p,program); }
Mailbox::~Mailbox()=default;
bool Mailbox::health(uint64_t& sequence,uint64_t& active,uint64_t& age) {
    Impl::Guard guard(*impl);
    auto& state=*impl->ring;
    auto now=ticks();
    if (!state.heartbeat || now<state.heartbeat || now-state.heartbeat>500) return false;
    sequence=state.sequence;
    active=state.active;
    age=now-state.heartbeat;
    return true;
}
void Mailbox::link(bool ready,uint64_t sequence,size_t active) {
    Impl::Guard guard(*impl);
    auto& state=*impl->ring;
    state.heartbeat=ready?ticks():0;
    state.sequence=sequence;
    state.active=active;
    if (!ready) {
        for (auto& s:state.slot)
            if (s.phase!=Finished) s=Slot{};
    }
}
std::vector<Job> Mailbox::take(size_t limit) {
    std::vector<Job> jobs;
    jobs.reserve(limit);
    Impl::Guard guard(*impl);
    auto& state=*impl->ring;
    auto now=ticks();
    for (auto& s:state.slot) {
        if (s.phase!=Free && s.deadline<=now) s=Slot{};
    }
    // A single pass in issue order prevents hot clients starving older slots.
    for (size_t i=0;i<slots && jobs.size()<limit;++i) {
        auto token=state.first+i;
        if (token>state.issued) break;
        auto& s=state.slot[token%slots];
        if (s.phase!=Pending || s.request.token!=token) continue;
        jobs.push_back(s.request);
        s.phase=Working;
    }
    if (!jobs.empty()) state.first=jobs.back().token+1;
    return jobs;
}
void Mailbox::answer(const Job& job,Result response) {
    auto index=job.token%slots;
    {
        Impl::Guard guard(*impl);
        auto& s=impl->ring->slot[index];
        if (s.phase!=Working || s.request.token!=job.token) return;
        s.answer=response;
        s.phase=Finished;
    }
    auto& n=impl->notice[index];
    {
        std::lock_guard<std::mutex> notify(n.mutex);
        n.finished=job.token;
    }
    n.changed.notify_all();
}
Result Mailbox::submit(Job job,Millis limit,const char*& reason) {
    const auto end=ticks()+limit.count();
    uint64_t token;
    {
        Impl::Guard guard(*impl);
        auto& state=*impl->ring;
        auto now=ticks();
        if (!state.heartbeat || now<state.heartbeat || now-state.heartbeat>500) {
            reason="offline"; return {};
        }
        if (state.issued==UINT64_MAX) { reason="exhausted"; return {}; }
        token=state.issued+1;
        auto& s=state.slot[token%slots];
        if (s.phase!=Free && s.deadline>now) { reason="full"; return {}; }
        state.issued=token;
        if (!state.first) state.first=token;
        else if (token-state.first>=slots) state.first=token-slots+1;
        job.token=token;
        s={job,{},end,Pending};
    }
    auto& n=impl->notice[token%slots];
    for (;;) {
        {
            std::unique_lock<std::mutex> notice(n.mutex);
            n.changed.wait_for(notice,Millis(1),[&]{ return n.finished==token; });
        }
        Impl::Guard guard(*impl);
        auto& s=impl->ring->slot[token%slots];
        if (s.request.token!=token) {
            reason=ticks()>=end?"timeout":"interrupted"; return {};
        }
        if (s.phase==Finished || ticks()>=end) {
            Result result=s.phase==Finished?s.answer:Result{};
            if (s.phase!=Finished) reason="timeout";
            s=Slot{};
            return result;
        }
    }
}
} // namespace peer
