// SPDX-License-Identifier: Apache-2.0
Channel::~Channel()=default;
void Channel::write(const Bytes& data,Deadline until) {
    require(!data.empty() && data.size()<=max_snapshot,"invalid frame size");
    Writer header;
    header.integer(0x52435002,4);
    header.integer(data.size(),4);
    if (data.size()<=16384-8) {
        header.data.insert(header.data.end(),data.begin(),data.end());
        impl->send(header.data.data(),header.data.size(),until);
    } else {
        impl->send(header.data.data(),header.data.size(),until);
        impl->send(data.data(),data.size(),until);
    }
}
Bytes Channel::read(Deadline until,size_t maximum) {
    Bytes header(8);
    impl->receive(header.data(),header.size(),until);
    Reader r(header);
    require(r.integer(4)==0x52435002,"unknown protocol");
    auto n=static_cast<size_t>(r.integer(4));
    require(n && n<=maximum && n<=max_snapshot,"invalid frame length");
    Bytes data(n);
    impl->receive(data.data(),data.size(),until);
    return data;
}
