// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "ledger.hpp"
#include "profile.hpp"
namespace peer {
struct Job {
    static constexpr size_t encoded_size=65;
    uint64_t token=0;
    Id key{};
    Id context{};
    bool lookup=false;
    std::array<char,257> input{};
    void write(Writer& w) const {
        w.id(key); w.id(context); w.integer(lookup,1);
    }
    static Job read(Reader& r) {
        Job job{0,r.id(),r.id()};
        auto flag=r.integer(1);
        require(flag<=1 && (!flag || job.context==Id{}),"invalid request mode");
        job.lookup=flag!=0;
        return job;
    }
};
// A bounded hand-off between request threads and the elected network owner.
// Tokens are never reused while a late reply might exist.
class Mailbox {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    static constexpr size_t batch=128;
    explicit Mailbox(const Profile&,const Id& program={});
    ~Mailbox();
    void link(bool ready,uint64_t sequence=0,size_t active=0);
    bool health(uint64_t& sequence,uint64_t& active,uint64_t& age);
    std::vector<Job> take(size_t limit=batch);
    void answer(const Job&,Result);
    Result submit(Job job,Millis limit,const char*& reason);
};
} // namespace peer
