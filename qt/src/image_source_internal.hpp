#pragma once

#include "rasterflow/qt/image_source.hpp"

#include <QHash>

#include <mutex>

namespace rasterflow::qt {
struct source_content_data {
    QByteArray bytes;
    std::string content_id;
};

struct source_metadata {
    QRectF document_bounds;
    QHash<QString, QRectF> elements;
    QStringList catalog;
    bool catalog_ready {};
    QString error;
};

// libc++ (Apple clang) has no std::atomic<std::shared_ptr>; a guarded slot
// keeps the same load/store contract on every standard library.
class metadata_slot {
public:
    [[nodiscard]] std::shared_ptr<const source_metadata> load() const {
        const std::lock_guard lock(mutex_);
        return value_;
    }

    void store(std::shared_ptr<const source_metadata> value) {
        const std::lock_guard lock(mutex_);
        value_ = std::move(value);
    }

private:
    mutable std::mutex mutex_;
    std::shared_ptr<const source_metadata> value_;
};

struct source_snapshot {
    QByteArray bytes;
    std::string content_id;
    mutable metadata_slot metadata;
    mutable bool
        explicit_preparation {}; // Owner-thread registration intent only.
};

} // namespace rasterflow::qt
