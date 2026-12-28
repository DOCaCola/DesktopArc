// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "clipboard.hpp"
#include <utility>

namespace arc::agent {
// EmptyClipboard synchronously destroys our *previous* Windows ownership.
// A replacement may already have received data during WM_RENDERFORMAT.
struct ClipboardContent {
    struct Owned {
        uint64_t sequence;
        clipboard::Formats formats;
        bool receiving = true;
    };
    struct Waiting {
        clipboard::PlaceDelayed offer;
        Owned content;
    };
    std::optional<Owned> owned;
    std::optional<Waiting> pending;
    std::optional<uint64_t> files;

    void disconnect() {
        pending.reset();
        files.reset();
        if (owned)
            owned->receiving = false;
    }
    void begin(clipboard::PlaceDelayed offer, bool file_list) {
        disconnect();
        auto sequence = offer.sequence;
        if (file_list)
            files = sequence;
        else
            pending.emplace(std::move(offer), Owned{sequence, {}});
    }
    void ready(clipboard::FormatReady data) {
        auto target = pending ? &pending->content : owned ? &*owned : nullptr;
        if (target && target->receiving && target->sequence == data.sequence)
            target->formats[data.mime] = std::move(data.data);
    }
    void cancel(uint64_t sequence) {
        if (files == sequence)
            files.reset();
        if (pending && pending->content.sequence == sequence) {
            if (pending->content.formats.empty())
                pending.reset();
            else
                pending->content.receiving = false;
        }
        if (owned && owned->sequence == sequence)
            owned->receiving = false;
    }
    clipboard::PlaceDelayed publish() {
        auto staged = std::move(*std::exchange(pending, {}));
        owned = std::move(staged.content);
        return std::move(staged.offer);
    }
    bool receiving(uint64_t sequence) const {
        return owned && owned->sequence == sequence && owned->receiving;
    }
};
} // namespace arc::agent
