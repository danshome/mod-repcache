#define RC_BUILD
#include "repcache.h"
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <memory>
#include <string>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
constexpr unsigned schema=0x52504302;
struct Entry {
    char context[256], key[256];
    rc_record item;
};
struct Area {
    unsigned signature, dirty;
    uint64_t revision;
    Entry entries[512];
};
bool valid(const char* s, size_t limit) {
    return s && *s && std::strlen(s)<=limit;
}
void discard(Entry& entry) { std::memset(&entry,0,sizeof(entry)); }
}

struct rc_store {
    Area* area=nullptr;
    std::mutex local;
#ifdef _WIN32
    HANDLE mapping=nullptr, mutex=nullptr;
    ~rc_store() {
        if (area) UnmapViewOfFile(area);
        if (mapping) CloseHandle(mapping);
        if (mutex) CloseHandle(mutex);
    }
    bool acquire() {
        DWORD state=WaitForSingleObject(mutex,2000);
        return state==WAIT_OBJECT_0 || state==WAIT_ABANDONED;
    }
    void release() { ReleaseMutex(mutex); }
#else
    int fd=-1, lockfd=-1;
    ~rc_store() {
        if (area) munmap(area,sizeof(Area));
        if (fd>=0) close(fd);
        if (lockfd>=0) close(lockfd);
    }
    bool acquire() { return flock(lockfd,LOCK_EX)==0; }
    void release() { flock(lockfd,LOCK_UN); }
#endif
    struct Guard {
        rc_store& owner;
        bool ok;
        explicit Guard(rc_store& s):owner(s),ok(s.acquire()) {}
        ~Guard() { if (ok) owner.release(); }
    };
    bool open(const char* name) {
        if (!valid(name,12) ||
            std::strspn(name,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")!=strlen(name))
            return false;
#ifdef _WIN32
        std::string base=std::string("Local\\repcache1_")+name;
        mutex=CreateMutexA(nullptr,FALSE,(base+"_mutex").c_str());
        if (!mutex) return false;
        Guard guard(*this);
        if (!guard.ok) return false;
        mapping=CreateFileMappingA(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(Area),base.c_str());
        if (!mapping) return false;
        bool fresh=GetLastError()!=ERROR_ALREADY_EXISTS;
        area=static_cast<Area*>(MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(Area)));
        if (!area) return false;
#else
        std::string base="/rc1_"+std::to_string(geteuid())+"_"+name;
        std::string path="/tmp"+base+".lock";
        lockfd=::open(path.c_str(),O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
        struct stat st{};
        if (lockfd<0 || fstat(lockfd,&st) || !S_ISREG(st.st_mode) ||
            st.st_uid!=geteuid() || (st.st_mode&077) || st.st_nlink!=1) return false;
        Guard guard(*this);
        if (!guard.ok) return false;
        fd=shm_open(base.c_str(),O_RDWR|O_CREAT|O_EXCL,0600);
        bool fresh=fd>=0;
        if (!fresh) fd=shm_open(base.c_str(),O_RDWR,0600);
        if (fd<0 || fstat(fd,&st) || st.st_uid!=geteuid() || (st.st_mode&077)) return false;
        // Darwin reports the mapping length rounded up to a VM page. Use
        // that length explicitly for creation and for subsequent attaches.
        long page=sysconf(_SC_PAGESIZE);
        if (page<=0) return false;
        auto bytes=static_cast<off_t>(((sizeof(Area)+page-1)/page)*page);
        if (fresh ? ftruncate(fd,bytes)!=0 : st.st_size!=bytes) return false;
        void* view=mmap(nullptr,sizeof(Area),PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
        if (view==MAP_FAILED) return false;
        area=static_cast<Area*>(view);
#endif
        if (fresh) { area->signature=schema; area->revision=1; }
        return area->signature==schema && !area->dirty;
    }
};

rc_store* rc_open_v1(const char* name) {
    rc_store* s=nullptr;
    try {
        s=new rc_store;
        if (s->open(name)) return s;
    } catch (...) {}
    delete s;
    return nullptr;
}
void rc_close_v1(rc_store* s) { delete s; }

int rc_apply_v1(rc_store* s, int op, const char* context, const char* key,
                const char* value, int64_t expires, int version, rc_record* out) try {
    bool group=op==RC_REAP || op==RC_TOUCH_CONTEXT || op==RC_DELETE_CONTEXT;
    if (!s || op<RC_READ || op>RC_INCREMENT || (!valid(context,255) && !(op==RC_REAP && !context)) ||
        (!group && !valid(key,255)) || version<0 || expires<0 ||
        (value && strlen(value)>RC_MAX_VALUE) || (op==RC_CREATE && !value)) return RC_ERROR;
    std::lock_guard<std::mutex> serial(s->local);
    rc_store::Guard guard(*s);
    if (!guard.ok || s->area->dirty || s->area->revision==UINT64_MAX) return RC_ERROR;
    const int64_t now=std::time(nullptr);
    if (now<0 || ((op==RC_CREATE || op==RC_INCREMENT) && expires<=now)) return RC_ERROR;
    Entry *hit=nullptr,*free_slot=nullptr;
    if (op==RC_READ) {
        for (const auto& e:s->area->entries) {
            if (e.item.version && e.item.expires>now && !strcmp(e.context,context) && !strcmp(e.key,key)) {
                if (out) *out=e.item;
                return e.item.version;
            }
        }
        return RC_MISSING;
    }
    struct Change {
        Area& a;
        explicit Change(Area& area):a(area) { a.dirty=1; }
        ~Change() { ++a.revision; a.dirty=0; }
    } change(*s->area);
    for (auto& e:s->area->entries) {
        if (e.item.version && e.item.expires<=now) discard(e);
        if (!e.item.version) { if (!free_slot) free_slot=&e; continue; }
        if (!context || strcmp(e.context,context)) continue;
        if (group) {
            if (op==RC_DELETE_CONTEXT || (op==RC_TOUCH_CONTEXT && expires<=now)) discard(e);
            else if (op==RC_TOUCH_CONTEXT) e.item.expires=expires;
        } else if (!strcmp(e.key,key)) { hit=&e; break; }
    }
    if (group) return 1;
    if (op==RC_CREATE && hit) return RC_MISSING;
    if (!hit) {
        if (op!=RC_CREATE && op!=RC_INCREMENT) return RC_MISSING;
        if (!free_slot) return RC_ERROR;
        hit=free_slot;
        std::strcpy(hit->context,context);
        std::strcpy(hit->key,key);
    }
    auto& r=hit->item;
    if (op==RC_DELETE) { discard(*hit); return 1; }
    if (op==RC_UPDATE && version && version!=r.version) return RC_CONFLICT;
    if (op!=RC_READ) {
        if (r.version==INT_MAX) return RC_ERROR;
        if (op==RC_INCREMENT) {
            char* end=nullptr;
            long long n=std::strtoll(r.data,&end,10);
            if (*end || n<0 || n==LLONG_MAX) return RC_ERROR;
            std::snprintf(r.data,sizeof(r.data),"%lld",n+1);
        } else if (value) std::strcpy(r.data,value);
        if (expires) r.expires=expires;
        ++r.version;
    }
    if (out) *out=r;
    return r.version;
} catch (...) { return RC_ERROR; }

#include "recovery.inc"
