#include "image_service_internal.hpp"

#include <QSet>

#include <algorithm>

namespace rasterflow::qt {

void image_service::implementation::reclaim_sources() {
    for (auto source = sources.begin(); source != sources.end();) {
        if (source->second.expired()) {
            policy.forget_source(source->first);
            source = sources.erase(source);
        } else {
            ++source;
        }
    }
    for (auto alias = identities.begin(); alias != identities.end();) {
        if (!sources.contains(alias.value()))
            alias = identities.erase(alias);
        else
            ++alias;
    }
}

void image_service::implementation::reclaim_failures() {
    std::erase_if(failed_resources, [this](const auto& entry) {
        return std::ranges::none_of(desired, [&entry](const auto& consumer) {
            return std::ranges::any_of(
                consumer.second, [&entry](const auto& request) {
                    return request.resource() == entry.first;
                }
            );
        });
    });
    std::erase_if(failed_inspections, [this](const auto& entry) {
        const auto& [operation, id] = entry.first;
        return std::ranges::none_of(
                   inspections,
                   [&](const auto& consumer) {
                       return std::ranges::any_of(
                           consumer.second, [&](const auto& request) {
                               return request.operation == operation
                                   && request.resource() == id;
                           }
                       );
                   }
               )
            && std::ranges::none_of(desired, [&](const auto& consumer) {
                   return operation == job_operation::inspect_element
                       && std::ranges::any_of(
                              consumer.second, [&](const auto& request) {
                                  return request.source.content_id()
                                      == id.source_id
                                      && request.element_id.toStdString()
                                      == id.element_id;
                              }
                       );
               });
    });
}

void image_service::implementation::reclaim_metadata() {
    std::map<std::string, QSet<QString>> wanted;
    std::set<std::string> catalogs;
    for (const auto& [handle, requests] : desired) {
        static_cast<void>(handle);
        for (const auto& request : requests)
            wanted[request.source.content_id()].insert(request.element_id);
    }
    for (const auto& [handle, requests] : inspections) {
        static_cast<void>(handle);
        for (const auto& request : requests)
            if (request.operation == job_operation::enumerate_elements)
                catalogs.insert(request.source.content_id());
            else
                wanted[request.source.content_id()].insert(request.element_id);
    }
    for (const auto& [id, image] : images) {
        static_cast<void>(image);
        wanted[id.source_id].insert(QString::fromStdString(id.element_id));
    }
    for (const auto& [id, weak] : sources) {
        const auto source = weak.lock();
        const auto metadata = source ? source->metadata.load() : nullptr;
        if (!metadata || catalogs.contains(id))
            continue;
        const auto keep = wanted.find(id);
        const auto retained = [&](const QString& key) {
            return keep != wanted.end() && keep->second.contains(key);
        };
        bool reduce = metadata->catalog_ready;
        for (auto entry = metadata->elements.cbegin();
             !reduce && entry != metadata->elements.cend(); ++entry)
            reduce = !retained(entry.key());
        if (!reduce)
            continue;
        auto reduced = std::make_shared<source_metadata>(*metadata);
        if (metadata->catalog_ready && keep != wanted.end())
            for (const auto& key : keep->second)
                if (!key.isEmpty() && !reduced->elements.contains(key))
                    reduced->elements.insert(key, {});
        reduced->catalog_ready = false;
        reduced->catalog.clear();
        for (auto entry = reduced->elements.begin();
             entry != reduced->elements.end();)
            if (!retained(entry.key()))
                entry = reduced->elements.erase(entry);
            else
                ++entry;
        source->metadata.store(std::move(reduced));
    }
}

void image_service::implementation::reclaim_costs() {
    std::erase_if(costs, [this](const auto& entry) {
        const auto& [operation, id] = entry.first;
        const auto found = sources.find(id.source_id);
        const auto source
            = found == sources.end() ? nullptr : found->second.lock();
        if (operation == job_operation::prepare_source)
            return !source;
        if (operation == job_operation::rasterize && images.contains(id))
            return false;
        if (source && operation != job_operation::rasterize) {
            const auto metadata = source->metadata.load();
            if (metadata
                && (operation == job_operation::enumerate_elements
                        ? metadata->catalog_ready
                        : metadata->elements.contains(
                              QString::fromStdString(id.element_id)
                          )))
                return false;
        }
        if (std::ranges::any_of(running, [&](const auto& item) {
                return item.second.job.operation == operation
                    && item.second.job.resource == id;
            }))
            return false;
        if (std::ranges::any_of(desired, [&](const auto& consumer) {
                return std::ranges::any_of(
                    consumer.second, [&](const auto& request) {
                        return operation == job_operation::rasterize
                            ? request.resource() == id
                            : operation == job_operation::inspect_element
                                && request.source.content_id() == id.source_id
                                && request.element_id.toStdString()
                                    == id.element_id;
                    }
                );
            }))
            return false;
        return std::ranges::none_of(inspections, [&](const auto& consumer) {
            return std::ranges::any_of(
                consumer.second, [&](const auto& request) {
                    return request.operation == operation
                        && request.resource() == id;
                }
            );
        });
    });
}

} // namespace rasterflow::qt
