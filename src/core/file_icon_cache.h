#pragma once

#include "core/thumbnail_worker.h"
#include "core/path.h"

#include <algorithm>
#include <cctype>
#include <deque>
#include <mutex>
#include <unordered_map>

namespace pbfiler {
// File-class artwork is shared across paths and folders. Resolve it on scan
// workers before publishing rows, without extracting a preview for every file.
class FileIconCache {
public:
    explicit FileIconCache(ThumbnailProvider provider) : provider_(std::move(provider)) {}

    static std::string key(std::string extension)
    {
        for (auto &ch : extension)
            if (static_cast<unsigned char>(ch) < 128)
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return extension;
    }

    std::shared_ptr<const ThumbnailPixels> get(std::string extension,
                                              std::stop_token stop = {})
    {
        if (stop.stop_requested()) return {};
        extension = key(std::move(extension));
        std::lock_guard lock(mutex_);
        if (const auto found = images_.find(extension); found != images_.end()) return found->second;
        if (stop.stop_requested()) return {};
        auto pixels = provider_(path::from_utf8(extension), {32, 32}, stop);
        if (!pixels.valid() || stop.stop_requested()) return {};
        auto image = std::make_shared<const ThumbnailPixels>(std::move(pixels));
        images_.emplace(extension, image);
        order_.push_back(extension);
        while (images_.size() > 1024) {
            images_.erase(order_.front());
            order_.pop_front();
        }
        return image;
    }

private:
    ThumbnailProvider provider_;
    std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<const ThumbnailPixels>> images_;
    std::deque<std::string> order_;
};
}
