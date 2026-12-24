// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct ArcStream ArcStream;
typedef struct ArcStrings {
    const char *const *values;
    size_t count;
} ArcStrings;
typedef struct ArcClipboardEntry {
    const char *mime;
    const uint8_t *bytes;
    size_t count;
} ArcClipboardEntry;
typedef enum ArcCopyKind { ARC_COPY_CHANGED, ARC_COPY_ONCE, ARC_COPY_TYPES, ARC_COPY_READ } ArcCopyKind;
typedef enum ArcSharingKind {
    ARC_CLIP_OFFER,
    ARC_CLIP_DATA,
    ARC_CLIP_READ,
    ARC_CLIP_FILES,
    ARC_CLIP_PROGRESS,
    ARC_CLIP_FINISHED,
    ARC_CLIP_CANCELLED,
    ARC_FILE_STARTED,
    ARC_FILE_PROGRESS,
    ARC_FILE_FINISHED,
    ARC_FILE_CANCELLED,
    ARC_FILE_FAILED,
    ARC_FILE_UNAVAILABLE,
    ARC_SHARING_ERROR
} ArcSharingKind;
// Borrowed through the callback only. Incoming clipboard progress counts
// received bytes. Outgoing clipboard progress counts bytes drained from the
// local send queue. File completion requires peer verification of each digest.
typedef struct ArcSharingEvent {
    ArcSharingKind kind;
    bool receiving, sensitive;
    uint64_t number, bytes, total, request, list;
    uint32_t entry_count;
    ArcStrings names, skipped;
    ArcClipboardEntry format;
    const char *message;
} ArcSharingEvent;

// Both directions start disabled. Settings persist over a reconnect.
void arc_stream_clipboard_settings(ArcStream *, bool send, bool receive, uint64_t limit, bool sensitive);
void arc_stream_file_settings(ArcStream *, bool send, bool receive, const char *folder);
// All input is copied. Pass the original sequence for a read and zero
// otherwise. A types-only offer carries names without data. File lists are
// constructed from paths on the transfer worker.
bool arc_stream_copy(ArcStream *, ArcCopyKind kind, uint64_t sequence, const ArcClipboardEntry *entries,
                     size_t count, ArcStrings paths, bool sensitive);
bool arc_stream_get_clipboard(ArcStream *);
bool arc_stream_need_format(ArcStream *, uint64_t sequence, const char *mime);
bool arc_stream_send_files(ArcStream *, ArcStrings paths);
bool arc_stream_cancel_file(ArcStream *, uint64_t number, bool receiving);
// Zero means no request was accepted. A nonzero request receives a started
// or unavailable event, including when input control or the connection ends.
uint64_t arc_stream_fetch_files(ArcStream *, uint64_t list, const uint32_t *entries, size_t count,
                                const char *folder);
#ifdef __cplusplus
}
#endif
