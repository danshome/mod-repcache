// SPDX-License-Identifier: Apache-2.0
// A snapshot is a complete set. Replacing it also drops deleted keys.
// All integers are big endian. Never transmit a native struct or unused bytes.
namespace {
struct Writer {
    unsigned char* p;
    uint32_t left;
    void number(uint64_t value,unsigned size) {
        if (size>left) throw RC_ERROR;
        for (unsigned i=size;i>0;--i) *p++=static_cast<unsigned char>(value>>((i-1)*8));
        left-=size;
    }
    void field(const char* text) {
        const auto size=static_cast<uint32_t>(std::strlen(text));
        number(size,2);
        if (size>left) throw RC_ERROR;
        std::memcpy(p,text,size);
        p+=size; left-=size;
    }
};
struct Reader {
    const unsigned char* p;
    uint32_t left;
    uint64_t number(unsigned size) {
        if (size>left) throw RC_ERROR;
        uint64_t result=0;
        for (unsigned i=0;i<size;++i) result=(result<<8)|*p++;
        left-=size;
        return result;
    }
    template<size_t N> void field(char (&dest)[N],bool allow_empty=false) {
        const auto n=static_cast<uint32_t>(number(2));
        if (n>=N || (!allow_empty && !n) || n>left || std::memchr(p,0,n)) throw RC_ERROR;
        std::memcpy(dest,p,n);
        dest[n]=0; p+=n; left-=n;
    }
};
}
int rc_revision_v1(rc_store* s,uint64_t* revision) try {
    if (!s || !revision) return RC_ERROR;
    std::lock_guard<std::mutex> lock(s->local);
    rc_store::Guard guard(*s);
    if (!guard.ok || s->area->dirty) return RC_ERROR;
    *revision=s->area->revision;
    return 1;
} catch (...) { return RC_ERROR; }

int rc_snapshot_v1(rc_store* s,unsigned char* out,uint32_t capacity,
                   uint32_t* length,uint64_t* revision) try {
    if (!s || !out || !length || !revision || capacity>RC_MAX_IMAGE) return RC_ERROR;
    std::lock_guard<std::mutex> lock(s->local);
    rc_store::Guard guard(*s);
    if (!guard.ok || s->area->dirty) return RC_ERROR;
    const auto now=std::time(nullptr);
    if (now<0) return RC_ERROR;
    Writer w{out,capacity};
    w.number(schema,4);
    w.number(s->area->revision,8);
    unsigned count=0;
    for (const auto& e:s->area->entries)
        if (e.item.version && e.item.expires>now) ++count;
    w.number(count,2);
    for (const auto& e:s->area->entries) {
        if (!e.item.version || e.item.expires<=now) continue;
        w.number(e.item.version,4);
        w.number(e.item.expires,8);
        w.field(e.context); w.field(e.key); w.field(e.item.data);
    }
    *length=capacity-w.left;
    *revision=s->area->revision;
    return 1;
} catch (...) { return RC_ERROR; }

int rc_restore_v1(rc_store* s,const unsigned char* in,uint32_t length,
                  uint64_t local,uint64_t source) try {
    if (!s || !in || length>RC_MAX_IMAGE || !source || local==UINT64_MAX) return RC_ERROR;
    Reader r{in,length};
    if (r.number(4)!=schema) return RC_ERROR;
    if (r.number(8)!=source) return RC_CONFLICT;
    const auto count=r.number(2);
    if (count>512) return RC_ERROR;
    auto next=std::make_unique<Area>();
    for (unsigned i=0;i<count;++i) {
        auto& e=next->entries[i];
        auto version=r.number(4), expires=r.number(8);
        if (!version || version>INT_MAX || !expires || expires>INT64_MAX) return RC_ERROR;
        e.item.version=static_cast<int>(version);
        e.item.expires=static_cast<int64_t>(expires);
        r.field(e.context); r.field(e.key); r.field(e.item.data,true);
        for (unsigned j=0;j<i;++j)
            if (!strcmp(next->entries[j].context,e.context) && !strcmp(next->entries[j].key,e.key))
                return RC_ERROR;
    }
    if (r.left) return RC_ERROR;
    std::lock_guard<std::mutex> lock(s->local);
    rc_store::Guard guard(*s);
    if (!guard.ok || s->area->dirty) return RC_ERROR;
    if (local!=s->area->revision) return RC_CONFLICT;
    auto now=std::time(nullptr);
    if (now<0) return RC_ERROR;
    s->area->dirty=1;
    for (unsigned i=0;i<512;++i) {
        if (i<count && next->entries[i].item.expires>now) s->area->entries[i]=next->entries[i];
        else discard(s->area->entries[i]);
    }
    ++s->area->revision;
    s->area->dirty=0;
    return 1;
} catch (...) { return RC_ERROR; }
