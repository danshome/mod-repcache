// SPDX-License-Identifier: Apache-2.0
// Test-only, never installed. Feed synthetic "<milliseconds> <key>" lines.
// Timestamp zero is relative to a fixed positive clock, just like every row.
#include "map_store.hpp"
#include <charconv>
#include <iostream>

int main(int argc,char** argv) try {
    if (argc!=2) return 2;
    peer::MapProgram program(argv[1]);
    peer::MapStore writer,mirror;
    writer.start();
    peer::Writer initial;
    writer.snapshot(initial,1000000);
    peer::Reader r(initial.data);
    mirror.recover(r,writer.cursor(),1000000);
    std::string line;
    while (std::getline(std::cin,line)) {
        auto pos=line.find(' ');
        if (pos==std::string::npos || !pos || pos>15) return 3;
        uint64_t stamp=0;
        auto parsed=std::from_chars(line.data(),line.data()+pos,stamp);
        if (parsed.ec!=std::errc{} || parsed.ptr!=line.data()+pos) return 4;
        stamp+=1000000000;
        writer.expire(stamp);
        mirror.expire(stamp);
        peer::Writer reply;
        auto code=writer.run(program,line.substr(pos+1),stamp,reply);
        peer::Reader delta(reply.data);
        if (mirror.apply(delta,stamp)!=code || !(mirror.cursor()==writer.cursor())) return 5;
        delta.finish();
        if (code==peer::map_error) std::cout<<"E\n";
        else std::cout<<static_cast<unsigned>(code)<<'\n';
    }
    return 0;
} catch (...) {
    std::cerr<<"Map test failed\n";
    return 1;
}
