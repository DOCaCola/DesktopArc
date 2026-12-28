// SPDX-License-Identifier: MPL-2.0
#include "stream_observer.hpp"

namespace arc::client {
namespace {
struct View {
    ArcSharingEvent event{};
    std::vector<const char *> names, skipped;
    std::vector<std::string> paths;

    ArcStrings strings(std::vector<const char *> &storage, const std::vector<std::string> &values) {
        for (auto &value : values)
            storage.push_back(value.c_str());
        return {storage.data(), storage.size()};
    }
    void operator()(const clipboard::Action &action) {
        event.receiving = true;
        std::visit(*this, action);
    }
    void operator()(const clipboard::PlaceDelayed &offer) {
        event.kind = ARC_CLIP_OFFER;
        event.number = offer.sequence;
        event.sensitive = offer.sensitive;
        event.names = strings(names, offer.mimes);
    }
    void operator()(const clipboard::FormatReady &data) {
        event.kind = ARC_CLIP_DATA;
        event.number = data.sequence;
        event.format = {data.mime.c_str(), reinterpret_cast<const uint8_t *>(data.data.data()),
                        data.data.size()};
    }
    void operator()(const clipboard::ReadLocal &read) {
        event.kind = ARC_CLIP_READ;
        event.receiving = false;
        event.number = read.sequence;
        event.names = strings(names, read.mimes);
    }
    void operator()(const HostFiles &files) {
        event.kind = ARC_CLIP_FILES;
        event.receiving = true;
        event.number = files.sequence;
        event.names = strings(names, files.names);
        event.list = files.list;
        event.entry_count = files.entries;
        event.total = files.total;
    }
    void progress(const auto &data) {
        event.kind = ARC_CLIP_PROGRESS;
        event.number = data.sequence;
        event.names = strings(names, data.mimes);
        event.bytes = data.bytes;
        event.total = data.total;
    }
    void operator()(const clipboard::Receiving &data) { progress(data); }
    void operator()(const clipboard::Sending &data) { progress(data); }
    void operator()(const clipboard::TransferFinished &done) {
        event.kind = ARC_CLIP_FINISHED;
        event.number = done.sequence;
    }
    void operator()(const clipboard::TransferCancelled &cancelled) {
        event.kind = ARC_CLIP_CANCELLED;
        event.number = cancelled.sequence;
    }
    void operator()(const files::Event &data) { std::visit(*this, data); }
    void transfer(ArcSharingKind kind, files::Id id) {
        event.kind = kind;
        event.number = id.number;
        event.receiving = id.receiving;
    }
    void operator()(const files::Started &start) {
        transfer(ARC_FILE_STARTED, start.id);
        event.names = strings(names, start.names);
        event.skipped = strings(skipped, start.skipped);
        event.total = start.total;
        event.request = start.request;
    }
    void operator()(const files::Progress &update) {
        transfer(ARC_FILE_PROGRESS, update.id);
        event.bytes = update.bytes;
        event.total = update.total;
    }
    void operator()(const files::Finished &done) {
        transfer(ARC_FILE_FINISHED, done.id);
        for (const auto &path : done.paths) {
            auto bytes = path.u8string();
            paths.emplace_back(bytes.begin(), bytes.end());
        }
        event.names = strings(names, paths);
    }
    void operator()(const files::Cancelled &cancelled) { transfer(ARC_FILE_CANCELLED, cancelled.id); }
    void operator()(const files::Failed &failure) {
        transfer(ARC_FILE_FAILED, failure.id);
        event.message = failure.message.c_str();
    }
    void operator()(const files::Unavailable &failure) {
        event.kind = ARC_FILE_UNAVAILABLE;
        event.receiving = true;
        event.request = failure.request;
        event.message = failure.message.c_str();
    }
    void operator()(const SharingError &failure) {
        event.kind = ARC_SHARING_ERROR;
        event.message = failure.message.c_str();
    }
    void operator()(const files::FileMessage &) { throw std::logic_error("unstaged file reply"); }
    void operator()(const clipboard::Message &) { throw std::logic_error("unstaged clipboard reply"); }
};
} // namespace
void StreamObserver::sharing_event(const SharingEvent &event) {
    View view;
    std::visit(view, event);
    callbacks.sharing(callbacks.context, &view.event);
    if (auto *sent = std::get_if<clipboard::Sending>(&event); sent && sent->last) {
        view.event.kind = ARC_CLIP_FINISHED;
        callbacks.sharing(callbacks.context, &view.event);
    }
}
void StreamObserver::sending_cancelled(uint64_t sequence) {
    ArcSharingEvent event{};
    event.kind = ARC_CLIP_CANCELLED;
    event.number = sequence;
    callbacks.sharing(callbacks.context, &event);
}
} // namespace arc::client
