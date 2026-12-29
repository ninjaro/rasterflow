#ifndef RASTERFLOW_QT_IMAGE_SOURCE_HPP
#define RASTERFLOW_QT_IMAGE_SOURCE_HPP

#include <QByteArray>
#include <QRectF>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <memory>
#include <string>

namespace rasterflow::qt {
class image_service;
struct source_snapshot;
struct source_content_data;

/// A thread-neutral immutable value. Construction isolates caller-owned buffers
/// and hashes once on the calling thread; registration does neither operation.
class source_content {
public:
    source_content() = default;
    explicit source_content(QByteArray bytes);
    [[nodiscard]] bool is_valid() const;
    [[nodiscard]] std::string content_id() const;
    [[nodiscard]] std::uint64_t byte_size() const;

private:
    std::shared_ptr<const source_content_data> data_;
    friend class image_service;
};

/// Shares a source snapshot. A valid handle alone does not imply that
/// preparation, element inspection or catalog enumeration has completed.
class source_handle {
public:
    source_handle() = default;
    [[nodiscard]] bool is_valid() const;
    [[nodiscard]] bool is_ready() const;
    /// Reading metadata never schedules work. Unknown geometry must be
    /// requested through a consumer; catalogue availability is scoped to
    /// current demand.
    [[nodiscard]] bool is_inspected(const QString& element_id) const;
    [[nodiscard]] bool is_catalog_ready() const;
    [[nodiscard]] QString error() const;
    [[nodiscard]] std::string content_id() const;
    [[nodiscard]] QStringList list_element_ids() const;
    [[nodiscard]] QRectF bounds(const QString& element_id = {}) const;
    [[nodiscard]] bool contains(const QString& element_id) const;
    bool operator==(const source_handle&) const = default;

private:
    std::shared_ptr<const source_snapshot> snapshot_;
    explicit source_handle(std::shared_ptr<const source_snapshot> snapshot);
    friend class image_service;
};

} // namespace rasterflow::qt

#endif
