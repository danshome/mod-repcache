// SPDX-License-Identifier: Apache-2.0
#include "map_store.hpp"
#include <cstdlib>
#include <fstream>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#if LUA_VERSION_NUM != 504 || LUA_VERSION_RELEASE_NUM != 50409
#error "Use the pinned embedded Lua headers"
#endif
#ifdef LUA_USE_LONGJMP
#error "Embedded Lua must use C++ exception handling"
#endif

namespace peer {
namespace {
constexpr size_t program_limit=128*1024;
constexpr size_t memory_limit=4*1024*1024;
struct Call {
    const MapStore* store=nullptr;
    Updates* edits=nullptr;
    const Bytes* chunk=nullptr;
    const std::string* input=nullptr;
    uint64_t now=0;
    size_t allocated=0,requested=0;
    int steps=0;
};
Call& context(lua_State* L) {
    return **static_cast<Call**>(lua_getextraspace(L));
}
void* allocate(void* arg,void* ptr,size_t capacity,size_t size) {
    auto& call=*static_cast<Call*>(arg);
    if (!ptr) capacity=0;
    if (!size) {
        std::free(ptr);
        call.allocated-=capacity;
        return nullptr;
    }
    if (size>memory_limit-call.allocated+capacity) return nullptr;
    auto result=std::realloc(ptr,size);
    if (result) call.allocated=call.allocated-capacity+size;
    return result;
}
void instruction_limit(lua_State* L,lua_Debug*) {
    if (++context(L).steps>2000) luaL_error(L,"instruction budget");
}
int read_value(lua_State* L) {
    size_t n;
    auto raw=luaL_checklstring(L,1,&n);
    auto& call=context(L);
    const Value* result=nullptr;
    bool ok=false;
    try {
        std::string key(raw,n);
        if (call.store && valid_map_key(key)) {
            auto it=call.edits->find(key);
            result=it==call.edits->end()?call.store->get(key):&it->second;
            ok=true;
        }
    } catch (...) {}
    if (!ok) return luaL_error(L,"invalid read");
    if (!result || !result->expires) { lua_pushnil(L); return 1; }
    lua_pushlstring(L,result->data.data(),result->data.size());
    lua_pushinteger(L,static_cast<lua_Integer>(result->expires));
    return 2;
}
int write_value(lua_State* L) {
    size_t n,m=0;
    auto raw=luaL_checklstring(L,1,&n);
    bool remove=lua_isnil(L,2);
    auto text=remove?"":luaL_checklstring(L,2,&m);
    auto ttl=remove?0:luaL_checkinteger(L,3);
    auto weight=remove?0:luaL_optinteger(L,4,1);
    auto& call=context(L);
    if (!call.edits || (!remove && (ttl<1 || ttl>static_cast<lua_Integer>(max_lifetime))) ||
        weight<0 || weight>65536 || n>96 || m>max_map_value ||
        (call.requested+=n+m+17)>max_delta) return luaL_error(L,"invalid write");
    bool ok=false;
    try {
        std::string key(raw,n);
        if (valid_map_key(key)) {
            Value value{std::string(text,m),remove?0:call.now+static_cast<uint64_t>(ttl),
                        static_cast<unsigned>(weight)};
            call.edits->insert_or_assign(key,std::move(value));
            ok=call.edits->size()<=512;
        }
    } catch (...) {}
    if (!ok) return luaL_error(L,"map write rejected");
    return 0;
}
int total_values(lua_State* L) {
    size_t n;
    auto prefix=luaL_checklstring(L,1,&n);
    auto& call=context(L);
    if (!call.store || n!=1) return luaL_error(L,"namespace prefix required");
    auto total=call.store->total(static_cast<Byte>(prefix[0]));
    for (const auto& p:*call.edits) {
        if (p.first[0]!=prefix[0]) continue;
        if (const auto* old=call.store->get(p.first)) { --total.count; total.weight-=old->weight; }
        if (p.second.expires) { ++total.count; total.weight+=p.second.weight; }
    }
    lua_pushinteger(L,static_cast<lua_Integer>(total.count));
    lua_pushinteger(L,static_cast<lua_Integer>(total.weight));
    return 2;
}
// Each transaction has a fresh interpreter. Only locally configured text is
// compiled. No loaders, system APIs, I/O, callbacks or persistent globals.
int invoke(lua_State* L) {
    auto& call=context(L);
    lua_sethook(L,instruction_limit,LUA_MASKCOUNT,1000);
    luaL_requiref(L,"_G",luaopen_base,1);
    lua_pop(L,1);
    for (const char* remove:{"collectgarbage","dofile","load","loadfile","pcall","xpcall",
                              "print","warn","setmetatable","getmetatable"}) {
        lua_pushnil(L); lua_setglobal(L,remove);
    }
    luaL_requiref(L,LUA_STRLIBNAME,luaopen_string,1);
    lua_pushnil(L); lua_setfield(L,-2,"dump");
    lua_pop(L,1);
    luaL_requiref(L,LUA_TABLIBNAME,luaopen_table,1);
    lua_pop(L,1);
    lua_newtable(L);
    lua_pushcfunction(L,read_value); lua_setfield(L,-2,"get");
    lua_pushcfunction(L,write_value); lua_setfield(L,-2,"put");
    lua_pushcfunction(L,total_values); lua_setfield(L,-2,"total");
    lua_setglobal(L,"cache");
    if (luaL_loadbufferx(L,reinterpret_cast<const char*>(call.chunk->data()),
                        call.chunk->size(),"map","b")!=LUA_OK) return lua_error(L);
    lua_call(L,0,1);
    if (!lua_isfunction(L,-1)) return luaL_error(L,"expected map function");
    if (!call.input) return 0;
    lua_pushlstring(L,call.input->data(),call.input->size());
    lua_pushinteger(L,static_cast<lua_Integer>(call.now));
    lua_call(L,2,1);
    return 1;
}
using State=std::unique_ptr<lua_State,decltype(&lua_close)>;
State state(Call& call) {
    State result(lua_newstate(allocate,&call),lua_close);
    require(bool(result),"map interpreter unavailable");
    *static_cast<Call**>(lua_getextraspace(result.get()))=&call;
    return result;
}
int save_bytes(lua_State*,const void* data,size_t length,void* arg) try {
    auto& output=*static_cast<Bytes*>(arg);
    auto ptr=static_cast<const Byte*>(data);
    if (length>2*program_limit-output.size()) return 1;
    if (length) output.insert(output.end(),ptr,ptr+length);
    return 0;
} catch (...) { return 1; }
}
MapProgram::MapProgram(const std::string& file) {
    std::ifstream input(file,std::ios::binary|std::ios::ate);
    const auto length=static_cast<std::streamoff>(input.tellg());
    require(length>0 && length<=static_cast<std::streamoff>(program_limit),"invalid map file size");
    Bytes source(static_cast<size_t>(length));
    input.seekg(0);
    require(bool(input.read(reinterpret_cast<char*>(source.data()),length)),"cannot read map");
    digest=sha256(source);
    require(digest!=Id{},"invalid map digest");
    Call call;
    call.chunk=&chunk;
    auto L=state(call);
    require(luaL_loadbufferx(L.get(),reinterpret_cast<const char*>(source.data()),source.size(),
                            "map","t")==LUA_OK && lua_dump(L.get(),save_bytes,&chunk,1)==0,
            "cannot compile map");
    lua_settop(L.get(),0);
    lua_pushcfunction(L.get(),invoke);
    require(lua_pcall(L.get(),0,0,0)==LUA_OK,"map must return a function");
}
Byte MapProgram::evaluate(const MapStore& store,const std::string& input,uint64_t now,Updates& edits) const {
    Call call{&store,&edits,&chunk,&input,now};
    auto L=state(call);
    lua_pushcfunction(L.get(),invoke);
    require(lua_pcall(L.get(),0,1,0)==LUA_OK && lua_isinteger(L.get(),-1),"invalid map result");
    auto code=lua_tointeger(L.get(),-1);
    require(code>=0 && code<map_error,"invalid map code");
    return static_cast<Byte>(code);
}
} // namespace peer
