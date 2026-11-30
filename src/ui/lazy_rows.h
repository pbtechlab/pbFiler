#pragma once
#include <slint.h>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <unordered_map>
#include <utility>

namespace pbfiler {
// Slint asks only for the rows needed by its virtual ListView. Formatting the
// entire directory on every batch, selection or thumbnail update is unnecessary.
template<class Row> class LazyRowsModel final : public slint::Model<Row> {
public:
    using Provider = std::function<Row(std::size_t)>;
    explicit LazyRowsModel(Provider provider) : provider_(std::move(provider)) {}
    std::size_t row_count() const override { return count_; }
    std::optional<Row> row_data(std::size_t row) const override {
        if (row >= count_) return {};
        if (const auto cached = cache_.find(row); cached != cache_.end()) return cached->second;
        auto value = provider_(row);
        cache_.emplace(row, value);
        order_.push_back(row);
        while (cache_.size() > 256) { cache_.erase(order_.front()); order_.pop_front(); }
        return value;
    }
    void set_refresh_deferred(bool deferred) {
        if (refresh_deferred_ == deferred) return;
        refresh_deferred_ = deferred;
        if (!refresh_deferred_ && pending_refresh_) {
            const auto [count, revision] = *pending_refresh_;
            pending_refresh_.reset();
            apply_refresh(count, revision);
        }
    }
    void refresh(std::size_t count, std::uint64_t layout_revision) {
        if (refresh_deferred_) {
            pending_refresh_ = std::pair(count, layout_revision);
            return;
        }
        apply_refresh(count, layout_revision);
    }
    void invalidate_row(std::size_t row) {
        if (row >= count_ || !cache_.erase(row)) return;
        std::erase(order_, row);
        this->notify_row_changed(row);
    }
    std::size_t cached_rows() const { return cache_.size(); }
private:
    void apply_refresh(std::size_t count, std::uint64_t layout_revision) {
        const auto old_count = count_;
        count_ = count;
        if (layout_revision != layout_revision_ || count < old_count) {
            layout_revision_ = layout_revision;
            cache_.clear(); order_.clear();
            this->notify_reset();
        } else if (count > old_count) {
            this->notify_row_added(old_count, count - old_count);
        } else {
            auto changed = std::move(order_);
            order_.clear(); cache_.clear();
            for (const auto row : changed) if (row < count) this->notify_row_changed(row);
        }
    }
    Provider provider_;
    std::size_t count_ = 0;
    std::uint64_t layout_revision_ = 0;
    mutable std::unordered_map<std::size_t, Row> cache_;
    mutable std::deque<std::size_t> order_;
    bool refresh_deferred_ = false;
    std::optional<std::pair<std::size_t, std::uint64_t>> pending_refresh_;
};
}
