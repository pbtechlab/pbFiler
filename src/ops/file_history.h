#pragma once

#include "platform/platform_actions.h"
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace pbfiler {

// One history per application window. Transactions may run concurrently, but
// overlapping paths and replay are excluded. Files kept for replay are private
// to this session; no user path is used as a cache or removed during cleanup.
class FileHistory : public std::enable_shared_from_this<FileHistory> {
public:
    struct State { bool can_undo = false, can_redo = false, busy = false;
        std::string undo_action, redo_action; };
    class Transaction;
    explicit FileHistory(std::filesystem::path cache, std::size_t limit = 100);
    ~FileHistory();
    std::shared_ptr<Transaction> begin(std::string action);
    State state() const;
    platform::OperationResult replay(bool redo, std::stop_token stop = {});
    void created(const std::filesystem::path &path);
    void renamed(const std::filesystem::path &source, const std::filesystem::path &target);
    void renamed(const std::vector<std::pair<std::filesystem::path,std::filesystem::path>> &items);
    bool can_modify(const std::filesystem::path &path) const;
    void invalidate();
    void seal_creation();

private:
    struct Version;
    struct PathState;
    struct Entry;
    friend class Transaction;
    void commit(std::shared_ptr<Entry> entry);
    static void persist(const Entry &entry, const std::filesystem::path &from = {},
                        const std::filesystem::path &to = {});
    mutable std::mutex mutex_;
    std::filesystem::path cache_;
    std::size_t limit_, active_ = 0;
    std::uint64_t serial_ = 0;
    bool replaying_ = false;
    bool retain_cache_ = false;
    bool invalidation_pending_ = false;
    std::vector<std::shared_ptr<Entry>> undo_, redo_;
    std::vector<std::pair<const Transaction *, std::filesystem::path>> reserved_;
};

class FileHistory::Transaction {
public:
    ~Transaction();
    // Must precede the corresponding filesystem mutation. Back up paths that
    // may be replaced/deleted or partially changed; a rename can reuse its
    // result instead of copying the source's contents.
    void capture(const std::filesystem::path &path, bool backup = true, bool deep = true);
    void output(const std::filesystem::path &source, const std::filesystem::path &target,
                bool moved);
    void trashed(const std::filesystem::path &source, const std::filesystem::path &target);
    void finish();
private:
    friend class FileHistory;
    Transaction(std::shared_ptr<FileHistory> owner, std::shared_ptr<Entry> entry);
    std::shared_ptr<FileHistory> owner_;
    std::shared_ptr<Entry> entry_;
    bool finished_ = false;
};

} // namespace pbfiler
