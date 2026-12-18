// SPDX-License-Identifier: Apache-2.0
    static Result map_result(Byte code) {
        return Result{code,0,0,code!=map_error};
    }
    void serve_map(Channel& ch,Deadline refresh) {
        std::vector<std::pair<Job,Result>> waiting;
        while (!stopped && Clock::now()<refresh) {
            auto until=deadline();
            auto data=ch.read(until,96+map_batch*(2+max_map_input));
            Reader r(data);
            expect(r,MapRequest);
            require(Cursor::read(r)==records.cursor(),"unexpected map cursor");
            const auto n=r.integer(1);
            require(n<=map_batch,"excessive map requests");
            std::vector<std::string> requests;
            for (size_t i=0;i<n;++i) {
                auto len=r.integer(2);
                require(len && len<=max_map_input && len<=r.left(),"invalid map request");
                requests.emplace_back(data.begin()+r.pos,data.begin()+r.pos+len);
                require(valid_input(requests.back()),"invalid map payload");
                r.pos+=len;
            }
            r.finish();
            // No local answer is published until the other server acknowledges
            // the entire preceding transaction boundary.
            for (auto& item:waiting) queue.answer(item.first,item.second);
            waiting.clear();
            uint64_t stamp=utc_ms();
            records.expire(stamp);
            publish(records.cursor().sequence,records.size());
            auto local=queue.take(map_batch);
            Writer reply;
            header(reply,MapReply,stamp/1000);
            reply.integer(stamp);
            records.cursor().write(reply);
            reply.integer(n+local.size(),1);
            for (const auto& input:requests) records.run(*program,input,stamp,reply);
            for (const auto& job:local) {
                auto code=records.run(*program,job.input.data(),stamp,reply);
                waiting.emplace_back(job,map_result(code));
            }
            records.cursor().write(reply);
            ch.write(reply.data,until);
        }
    }
    void follow_map(Channel& ch,Deadline refresh) {
        IdleTimer idle;
        while (!stopped && Clock::now()<refresh) {
            auto local=queue.take(map_batch);
            auto until=deadline();
            Writer request;
            header(request,MapRequest);
            records.cursor().write(request);
            request.integer(local.size(),1);
            for (const auto& job:local) {
                auto end=std::find(job.input.begin(),job.input.end(),'\0');
                require(end!=job.input.end(),"unterminated map input");
                request.integer(end-job.input.begin(),2);
                request.data.insert(request.data.end(),job.input.begin(),end);
            }
            ch.write(request.data,until);
            auto data=ch.read(until,128+2*map_batch*max_delta);
            Reader r(data);
            const auto seconds=expect(r,MapReply);
            auto stamp=r.integer();
            require(stamp/1000==seconds && Cursor::read(r)==records.cursor(),"wrong map response");
            auto n=r.integer(1);
            require(n>=local.size() && n<=local.size()+map_batch,"invalid response count");
            records.expire(stamp);
            std::vector<Result> results;
            for (size_t i=0;i<n;++i) {
                auto code=records.apply(r,stamp);
                if (i<local.size()) results.push_back(map_result(code));
            }
            require(Cursor::read(r)==records.cursor(),"wrong map boundary");
            r.finish();
            publish(records.cursor().sequence,records.size());
            for (size_t i=0;i<local.size();++i) queue.answer(local[i],results[i]);
            if (!n) idle.pause();
        }
    }
