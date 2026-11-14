#include "rasterflow/qt/image_source.hpp"
#include "image_source_internal.hpp"

#include <QCryptographicHash>

#include <stdexcept>
#include <utility>

namespace rasterflow::qt {
source_content::source_content(QByteArray bytes) {
    if (bytes.isEmpty())
        throw std::invalid_argument("source requires nonempty immutable bytes");
    // detach also copies fromRawData buffers. A uniquely owned moved buffer
    // needs no further full-size copy and has no mutable external alias.
    bytes.detach();
    auto data = std::make_shared<source_content_data>();
    data->bytes = std::move(bytes);
    data->content_id
        = QCryptographicHash::hash(data->bytes, QCryptographicHash::Sha256)
              .toHex()
              .toStdString();
    data_ = std::move(data);
}

bool source_content::is_valid() const { return static_cast<bool>(data_); }

std::string source_content::content_id() const {
    return data_ ? data_->content_id : std::string {};
}

std::uint64_t source_content::byte_size() const {
    return data_ ? static_cast<std::uint64_t>(data_->bytes.size()) : 0;
}

source_handle::source_handle(std::shared_ptr<const source_snapshot> snapshot)
    : snapshot_(std::move(snapshot)) { }

bool source_handle::is_valid() const { return static_cast<bool>(snapshot_); }

bool source_handle::is_ready() const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    return metadata && metadata->error.isEmpty();
}

bool source_handle::is_inspected(const QString& element_id) const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    return metadata && metadata->error.isEmpty()
        && (element_id.isEmpty() || metadata->catalog_ready
            || metadata->elements.contains(element_id));
}

bool source_handle::is_catalog_ready() const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    return metadata && metadata->error.isEmpty() && metadata->catalog_ready;
}

QString source_handle::error() const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    return metadata ? metadata->error : QString {};
}

std::string source_handle::content_id() const {
    return snapshot_ ? snapshot_->content_id : std::string {};
}

QStringList source_handle::list_element_ids() const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    return metadata && metadata->catalog_ready ? metadata->catalog
                                               : QStringList {};
}

QRectF source_handle::bounds(const QString& element_id) const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    if (!metadata)
        return {};
    return element_id.isEmpty() ? metadata->document_bounds
                                : metadata->elements.value(element_id);
}

bool source_handle::contains(const QString& element_id) const {
    const auto metadata = snapshot_ ? snapshot_->metadata.load() : nullptr;
    return metadata && metadata->error.isEmpty()
        && (element_id.isEmpty()
            || !metadata->elements.value(element_id).isEmpty());
}

} // namespace rasterflow::qt
