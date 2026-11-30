#include "core/path.h"
#include "core/scan_worker.h"
#include "ops/search_engine.h"
#include "ops/grep_engine.h"
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <stdexcept>

using Clock = std::chrono::steady_clock;

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "Usage: pbfiler_benchmark DIRECTORY [CONTENT [NAME_FILTER]]\n";
        return 2;
    }
    try {
        const auto directory = pbfiler::path::from_utf8(argv[1]);
        const std::string content = argc > 2 ? argv[2] : "benchmark needle";
        const std::string filter = argc > 3 ? argv[3] : "*.txt";
        std::cout << "operation,workers,items,first_batch_ms,total_ms\n";
        std::mutex mutex;
        std::condition_variable ready;
        bool done;
        std::size_t items;
        double first;
        Clock::time_point start;
        std::string error;
        const auto reset = [&] { done=false;items=0;first=-1;error.clear();start=Clock::now(); };
        const auto batch = [&](std::size_t count) {
            std::lock_guard lock(mutex);
            if (first < 0) first = std::chrono::duration<double,std::milli>(Clock::now()-start).count();
            items += count;
        };
        const auto complete = [&](std::string failure) {
            { std::lock_guard lock(mutex);done=true;error=std::move(failure); }
            ready.notify_one();
        };
        const auto report = [&](const char *name,unsigned workers) {
            std::unique_lock lock(mutex);
            if (!ready.wait_for(lock,std::chrono::minutes(10),[&]{return done;})) throw std::runtime_error("benchmark timed out");
            if (!error.empty()) throw std::runtime_error(error);
            std::cout << name << ',' << workers << ',' << items << ',' << first << ','
                      << std::chrono::duration<double,std::milli>(Clock::now()-start).count() << '\n';
        };
        pbfiler::ScanWorker scan;
        reset();
        scan.scan(directory,{},[&](auto,auto entries){batch(entries.size());},[&](auto,auto failure){complete(failure);});
        report("directory",1);
        pbfiler::SearchEngine search;
        pbfiler::GrepEngine grep;
        for (unsigned workers : {1u,8u}) {
            for (bool contents : {false,true}) {
                pbfiler::SearchRequest request;
                request.root=directory;request.name_filter=filter;request.include_directories=false;
                request.content=contents ? content : "";request.worker_limit=workers;
                reset();
                search.start(request,[&](auto,auto entries){batch(entries.size());},[&](auto,auto failure){complete(failure);});
                report(contents ? "content" : "filename",workers);
            }
            pbfiler::GrepRequest request;
            request.root=directory;request.name_filter=filter;request.pattern=content;request.worker_limit=workers;
            reset();
            grep.start(request,[&](auto,auto matches){batch(matches.size());},[&](auto,auto summary){complete(summary.error);});
            report("grep",workers);
        }
        return 0;
    } catch (const std::exception &failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
