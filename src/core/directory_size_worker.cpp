#include "core/directory_size_worker.h"
#include "core/path.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>

#if defined(__APPLE__)
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace pbfiler {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr int channel_count = 4;
constexpr std::size_t maximum_results = 128;
constexpr std::size_t active_roots = 8;
#if defined(__APPLE__)
constexpr int lane_count = 2;
#else
constexpr int lane_count = 1;
#endif

struct Total {
    std::uintmax_t bytes = 0;
    bool complete = true;

    void add(std::uintmax_t amount) {
        const auto room = std::numeric_limits<std::uintmax_t>::max() - bytes;
        if (amount > room) complete = false;
        bytes += std::min(amount, room);
    }
};

using Paths = std::vector<std::filesystem::path>;

#if defined(__APPLE__)
// One open directory per cursor. Descendants are opened lazily so a wide or
// very deep tree does not pin a descriptor for every discovered directory.
struct Cursor {
    std::filesystem::path path;
    int fd;
    DIR *fallback = nullptr;
    bool bulk_started = false;
    int remaining = 0;
    std::size_t offset = 0;
    alignas(8) std::array<char, 16384> buffer;

    Cursor(std::filesystem::path dir, Total &total) : path(std::move(dir)),
        fd(open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC)) {
        if (fd < 0) total.complete = false;
    }
    ~Cursor() {
        if (fallback) closedir(fallback);
        if (fd >= 0) close(fd);
    }

    void inspect(const char *name, Paths &children, Total &total) {
        if (!strcmp(name, ".") || !strcmp(name, "..")) return;
        struct stat st{};
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) total.complete = false;
        else if (S_ISDIR(st.st_mode)) children.push_back(path / name);
        else if (S_ISREG(st.st_mode)) total.add(st.st_size);
    }

    bool step(Paths &children, Total &total) {
        if (fd < 0) return false;
        if (!remaining && !fallback) {
            struct attrlist attrs{};
            attrs.bitmapcount = ATTR_BIT_MAP_COUNT;
            attrs.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_ERROR | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE;
            attrs.fileattr = ATTR_FILE_DATALENGTH;
            remaining = getattrlistbulk(fd, &attrs, buffer.data(), buffer.size(), 0);
            if (remaining == 0) return false;
            if (remaining < 0) {
                if (!bulk_started && (errno == ENOTSUP || errno == EINVAL || errno == ENOSYS)) {
                    const int other = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                    if (other >= 0 && !(fallback = fdopendir(other))) close(other);
                }
                if (!fallback) { total.complete = false; return false; }
            }
            bulk_started = true;
            offset = 0;
        }
        if (fallback) {
            errno = 0;
            const auto *entry = readdir(fallback);
            if (!entry) { if (errno) total.complete = false; return false; }
            inspect(entry->d_name, children, total);
            return true;
        }

        // Attributes are packed on four-byte boundaries; off_t can be unaligned.
        const char *record = buffer.data() + offset;
        uint32_t length;
        memcpy(&length, record, sizeof(length));
        const char *field = record + sizeof(length);
        const auto read = [&](auto &value) {
            memcpy(&value, field, sizeof(value));
            field += sizeof(value);
        };
        attribute_set_t returned;
        read(returned);
        uint32_t error = 0;
        if (returned.commonattr & ATTR_CMN_ERROR) read(error);
        const char *name = nullptr;
        if (returned.commonattr & ATTR_CMN_NAME) {
            attrreference_t ref;
            const auto *base = field;
            read(ref);
            name = base + ref.attr_dataoffset;
        }
        fsobj_type_t type = VNON;
        if (returned.commonattr & ATTR_CMN_OBJTYPE) read(type);
        if (!name) total.complete = false;
        else if (error || type == VNON || (type == VREG && !(returned.fileattr & ATTR_FILE_DATALENGTH)))
            inspect(name, children, total);
        else if (type == VDIR) children.push_back(path / name);
        else if (type == VREG) {
            off_t bytes;
            read(bytes);
            total.add(bytes);
        }
        offset += length;
        --remaining;
        return true;
    }
};
#elif defined(_WIN32)
struct Cursor {
    std::filesystem::path path;
    HANDLE handle = INVALID_HANDLE_VALUE;
    WIN32_FIND_DATAW data{};
    bool first = true;

    Cursor(std::filesystem::path dir, Total &total) : path(std::move(dir)) {
        const auto attrs = GetFileAttributesW(pbfiler::path::for_io(path).c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)
            || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
            total.complete = false;
            return;
        }
        const auto pattern = pbfiler::path::for_io(path / L"*");
        handle = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data,
                                  FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (handle == INVALID_HANDLE_VALUE) {
            const auto error = GetLastError();
            if (error == ERROR_INVALID_PARAMETER || error == ERROR_NOT_SUPPORTED)
                handle = FindFirstFileW(pattern.c_str(), &data);
            if (handle == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_NOT_FOUND)
                total.complete = false;
        }
    }
    ~Cursor() { if (handle != INVALID_HANDLE_VALUE) FindClose(handle); }
    bool step(Paths &children, Total &total) {
        if (handle == INVALID_HANDLE_VALUE) return false;
        if (!first && !FindNextFileW(handle, &data)) {
            if (GetLastError() != ERROR_NO_MORE_FILES) total.complete = false;
            return false;
        }
        first = false;
        const std::wstring_view name(data.cFileName);
        if (name == L"." || name == L"..") return true;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!(data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                children.push_back(path / data.cFileName);
        } else if (!(data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                   || data.dwReserved0 != IO_REPARSE_TAG_SYMLINK) {
            total.add((static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow);
        }
        return true;
    }
};
#else
struct Cursor {
    std::filesystem::directory_iterator iter;
    Cursor(const std::filesystem::path &dir, Total &total) {
        std::error_code ec;
        if (std::filesystem::is_directory(std::filesystem::symlink_status(dir, ec)))
            iter = std::filesystem::directory_iterator(dir, ec);
        else total.complete = false;
        if (ec) total.complete = false;
    }
    bool step(Paths &children, Total &total) {
        if (iter == std::filesystem::directory_iterator{}) return false;
        const auto entry = *iter;
        std::error_code ec;
        iter.increment(ec);
        if (ec) total.complete = false;
        const auto type = entry.symlink_status(ec);
        if (std::filesystem::is_directory(type)) children.push_back(entry.path());
        else if (std::filesystem::is_regular_file(type)) {
            const auto size = entry.file_size(ec);
            if (!ec) total.add(size);
        }
        if (ec) total.complete = false;
        return true;
    }
};
#endif

struct Walk {
    Paths pending;
    std::unique_ptr<Cursor> cursor;

    bool unfinished() const { return cursor || !pending.empty(); }

    void step(Total &delta) {
        if (!cursor) {
            auto path = std::move(pending.back());
            pending.pop_back();
            cursor = std::make_unique<Cursor>(std::move(path), delta);
        }
        if (!cursor->step(pending, delta)) cursor.reset();
    }
};

struct Root {
    explicit Root(DirectorySizeJob entry) : job(std::move(entry)) {
        walks.emplace_back().pending.push_back(job.path);
    }
    DirectorySizeJob job;
    std::deque<Walk> walks;
    std::atomic<bool> cancelled{false};
    int busy = 0;
    Total total;
};

struct Budget {
    int entries;
    std::chrono::milliseconds burst;
    std::chrono::milliseconds rest;
};
Budget budget_for(ScanSpeed speed) {
    switch (speed) {
    case ScanSpeed::Low: return {64, 2ms, 20ms};
    case ScanSpeed::Fast: return {1024, 8ms, 0ms};
    default: return {256, 4ms, 2ms};
    }
}
} // namespace

struct DirectorySizeWorker::Impl {
    struct Channel {
        uint64_t generation = 0;
        ScanSpeed speed = ScanSpeed::Standard;
        std::atomic<bool> paused{false};
        Clock::time_point next_run{};
        Clock::duration used_time{};
        int used_entries = 0;
        std::deque<DirectorySizeJob> waiting;
        std::deque<std::shared_ptr<Root>> roots;
        std::deque<DirectorySizeResult> results;
        int busy = 0;
    };
    std::mutex mutex;
    std::condition_variable ready;
    std::atomic<bool> stopping{false};
    std::array<Channel, channel_count> channels;
    std::deque<std::shared_ptr<Root>> retired;
    int next_channel = 0;

    uint64_t replace(int index, std::vector<DirectorySizeJob> jobs, ScanSpeed speed, bool resume) {
        std::lock_guard lock(mutex);
        auto &channel = channels[index];
        ++channel.generation;
        channel.speed = speed;
        channel.next_run = {};
        channel.used_time = {};
        channel.used_entries = 0;
        channel.results.clear();
        auto previous = std::move(channel.roots);
        channel.roots.clear();
        channel.waiting.clear();
        for (auto &job : jobs) {
            const auto match = resume ? std::find_if(previous.begin(), previous.end(),
                [&](const auto &root) { return root->job.entry_index == job.entry_index
                                            && root->job.path == job.path; }) : previous.end();
            if (match == previous.end()) channel.waiting.push_back(std::move(job));
            else {
                channel.roots.push_back(std::move(*match));
                previous.erase(match);
            }
        }
        for (auto &root : previous) {
            root->cancelled = true;
            retired.push_back(std::move(root)); // close filesystem handles off the UI thread
        }
        ready.notify_all();
        return channel.generation;
    }

    void run() {
#if defined(_WIN32)
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
#elif defined(__APPLE__)
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
        std::unique_lock lock(mutex);
        while (!stopping) {
            if (!retired.empty()) {
                auto old = std::move(retired);
                retired.clear();
                lock.unlock();
                old.clear();
                lock.lock();
                continue;
            }
            auto wake = Clock::time_point::max();
            std::shared_ptr<Root> root;
            int index = next_channel;
            for (int n = 0; n < channel_count; ++n, index = (index + 1) % channel_count) {
                auto &ch = channels[index];
                if (ch.paused || ch.results.size() + ch.busy >= maximum_results
                    || (ch.speed == ScanSpeed::Low && ch.busy)) continue;
                while (!ch.waiting.empty() && ch.roots.size() < active_roots) {
                    ch.roots.push_back(std::make_shared<Root>(std::move(ch.waiting.front())));
                    ch.waiting.pop_front();
                }
                auto it = std::find_if(ch.roots.begin(), ch.roots.end(),
                    [](const auto &r) { return !r->walks.empty(); });
                if (it == ch.roots.end()) continue;
                if (Clock::now() < ch.next_run) { wake = std::min(wake, ch.next_run); continue; }
                root = *it;
                ch.roots.erase(it);
                ch.roots.push_back(root);
                break;
            }
            if (!root) {
                if (wake == Clock::time_point::max()) ready.wait(lock);
                else ready.wait_until(lock, wake);
                continue;
            }
            next_channel = (index + 1) % channel_count;
            auto &ch = channels[index];
            Walk walk = std::move(root->walks.front());
            root->walks.pop_front();
            ++root->busy;
            ++ch.busy;
            const auto budget = budget_for(ch.speed);
            lock.unlock();

            Total delta;
            int visited = 0;
            const auto started = Clock::now();
            const auto deadline = started + budget.burst;
            while (walk.unfinished() && !root->cancelled && !stopping && !ch.paused
                   && visited < budget.entries && Clock::now() < deadline) {
                walk.step(delta);
                ++visited;
            }
            const auto elapsed = Clock::now() - started;
            lock.lock();
            --ch.busy;
            --root->busy;
            if (!root->cancelled) {
                root->total.add(delta.bytes);
                root->total.complete &= delta.complete;
                // Short roots share the same budget as long walks.
                ch.used_entries += visited;
                ch.used_time += elapsed;
                if (ch.used_entries >= budget.entries || ch.used_time >= budget.burst) {
                    ch.next_run = Clock::now() + budget.rest;
                    ch.used_time = {};
                    ch.used_entries = 0;
                }
                if (lane_count > 1 && ch.speed != ScanSpeed::Low && !walk.pending.empty()
                    && (walk.cursor || walk.pending.size() > 1)
                    && root->walks.empty() && !root->busy) {
                    Walk branch;
                    branch.pending.push_back(std::move(walk.pending.back()));
                    walk.pending.pop_back();
                    root->walks.push_back(std::move(branch));
                }
                if (walk.unfinished()) root->walks.push_back(std::move(walk));
                if (root->walks.empty() && !root->busy) {
                    ch.results.push_back({index, ch.generation, root->job.entry_index,
                                          root->total.bytes, root->total.complete});
                    std::erase(ch.roots, root);
                }
            }
            ready.notify_all();
            // A cancelled cursor and its final file descriptor can block on close.
            lock.unlock();
            walk = {};
            root.reset();
            lock.lock();
        }
    }
};

DirectorySizeWorker::DirectorySizeWorker() : impl_(std::make_shared<Impl>()) {
    for (int i = 0; i < lane_count; ++i)
        std::thread([state = impl_] { state->run(); }).detach();
}

DirectorySizeWorker::~DirectorySizeWorker() {
    std::lock_guard lock(impl_->mutex);
    impl_->stopping = true;
    impl_->ready.notify_all();
}

std::uint64_t DirectorySizeWorker::start(int channel, std::vector<DirectorySizeJob> jobs,
                                         ScanSpeed speed, bool resume) {
    if (channel < 0 || channel >= channel_count) return 0;
    return impl_->replace(channel, std::move(jobs), speed, resume);
}

void DirectorySizeWorker::cancel(int channel) {
    if (channel >= 0 && channel < channel_count)
        impl_->replace(channel, {}, ScanSpeed::Standard, false);
}

void DirectorySizeWorker::set_paused(int channel, bool paused) {
    if (channel < 0 || channel >= channel_count) return;
    std::lock_guard lock(impl_->mutex);
    impl_->channels[channel].paused = paused;
    impl_->ready.notify_all();
}

std::vector<DirectorySizeResult> DirectorySizeWorker::take_results() {
    std::vector<DirectorySizeResult> output;
    std::lock_guard lock(impl_->mutex);
    for (auto &ch : impl_->channels) {
        output.insert(output.end(), ch.results.begin(), ch.results.end());
        ch.results.clear();
    }
    impl_->ready.notify_all();
    return output;
}
} // namespace pbfiler
