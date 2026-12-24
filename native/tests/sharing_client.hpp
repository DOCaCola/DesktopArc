// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "arc_stream.h"
#include "temp.hpp"
#include <atomic>

namespace arc::test {
struct SharingClient {
    Temp temp;
    ArcStream *session = nullptr;
    fs::path source = temp.root / "Folder", downloads = temp.root / "downloads", cache = temp.root / "cache";
    uint64_t request = 0;
    bool valid = true, offered = false, sent = false, received = false;
    unsigned formats = 0, finished = 0;
    std::atomic_bool progress{false}, aborted{false};

    void prepare(ArcStream *stream) {
        session = stream;
        fs::create_directory(source);
        std::ofstream(source / "sample.bin", std::ios::binary) << std::string(135000, 'a');
        arc_stream_clipboard_settings(session, true, true, 200000, false);
        arc_stream_file_settings(session, true, true, downloads.c_str());
        ArcClipboardEntry types[] = {{"text/plain", nullptr, 0},
                                     {"application/x-desktoparc-file-list", nullptr, 0}};
        ArcStrings empty{};
        valid &= arc_stream_copy(session, ARC_COPY_CHANGED, 0, types, 1, empty, false);
        valid &= arc_stream_copy(session, ARC_COPY_TYPES, 0, types, 2, empty, false);
        const char *path = source.c_str();
        valid &= !arc_stream_send_files(session, {&path, 1});
    }
    void event(const ArcSharingEvent &e) {
        switch (e.kind) {
        case ARC_CLIP_READ: {
            valid &= e.names.count == 2;
            std::string text = "Mac\r\nclipboard\r";
            ArcClipboardEntry format{"text/plain", reinterpret_cast<const uint8_t *>(text.data()),
                                     text.size()};
            const char *path = source.c_str();
            valid &= arc_stream_copy(session, ARC_COPY_READ, e.number, &format, 1, {&path, 1}, false);
            text.assign(text.size(), 'x');
            break;
        }
        case ARC_CLIP_OFFER:
            offered = e.names.count == 5 && !e.sensitive;
            break;
        case ARC_CLIP_DATA: {
            valid &= offered;
            auto &f = e.format;
            std::string_view mime = f.mime;
            std::string_view bytes{reinterpret_cast<const char *>(f.bytes), f.count};
            if (mime == "text/plain" && bytes == "host\n")
                formats |= 1;
            if (mime == "text/html" && bytes == "<p>host</p>")
                formats |= 2;
            if (mime == "text/rtf" && bytes == "{\\rtf1 host}")
                formats |= 4;
            if (mime == "image/png" && bytes == std::string(144999, '\0') + 'z')
                formats |= 8;
            break;
        }
        case ARC_CLIP_FILES: {
            valid &= offered && e.names.count == 1 && std::string_view(e.names.values[0]) == "Folder" &&
                     e.entry_count == 2 && e.total == 135000;
            uint32_t all[] = {0, 1};
            request = arc_stream_fetch_files(session, e.list, all, 2, cache.c_str());
            valid &= request != 0;
            break;
        }
        case ARC_CLIP_PROGRESS:
            valid &= e.bytes <= e.total;
            break;
        case ARC_CLIP_FINISHED:
            (e.receiving ? received : sent) = true;
            break;
        case ARC_FILE_STARTED:
            if (e.receiving)
                valid &= e.request ? e.request == request : e.total == 1048577;
            else
                valid &= e.request == 11;
            break;
        case ARC_FILE_PROGRESS:
            if (e.receiving && e.bytes == 1048576 && e.total == 1048577)
                progress = true;
            break;
        case ARC_FILE_FINISHED:
            if (e.receiving)
                valid &= e.names.count == 1 && fs::path(e.names.values[0]) == cache / "Folder";
            ++finished;
            break;
        case ARC_FILE_FAILED:
            valid &= e.receiving && progress && *e.message;
            aborted = true;
            break;
        default:
            valid = false;
        }
    }
    bool verify() const {
        const char *path = source.c_str();
        return valid && sent && received && offered && formats == 15 && finished == 2 && aborted &&
               read(cache / "Folder" / "sample.bin") == std::string(135000, 'a') && fs::is_empty(downloads) &&
               !arc_stream_send_files(session, {&path, 1}) && !arc_stream_get_clipboard(session);
    }
};
} // namespace arc::test
