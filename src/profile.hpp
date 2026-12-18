// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "peer.hpp"
namespace peer {
struct Profile {
    bool primary=false;
    std::string directory;
    std::string local;
    std::string remote;
    Pin cluster{}, key_name{}, local_pin{}, remote_pin{};
    uint64_t created=0;
    Pin staged_name{}, staged_pin{}, remote_next{}, retired{};
    static Profile load(const std::string& dir);
    void save(bool first=false) const;
    void validate() const;
};
class Instance {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    explicit Instance(const std::string& dir);
    ~Instance();
    Instance(const Instance&)=delete;
    Instance& operator=(const Instance&)=delete;
};
void prepare_directory(const std::string& path, bool create);
void enroll(bool primary, const std::string& dir,const std::string& local,
            const std::string& other);
} // namespace peer
