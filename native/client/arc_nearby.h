// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct ArcNearby ArcNearby;
typedef enum ArcNearbyChange { ARC_NEARBY_FOUND, ARC_NEARBY_UPDATED, ARC_NEARBY_LOST } ArcNearbyChange;
typedef enum ArcNearbyOS { ARC_NEARBY_UNKNOWN, ARC_NEARBY_WINDOWS, ARC_NEARBY_MAC } ArcNearbyOS;
typedef struct ArcNearbyHost {
    const char *name, *hostname, *id;
    ArcNearbyOS platform;
    uint16_t port;
    bool has_version;
    uint32_t version;
    const char *const *addresses;
    size_t address_count;
    const char *const *adapters;
    size_t adapter_count;
} ArcNearbyHost;

typedef void (*ArcNearbyEvent)(void *context, ArcNearbyChange change, const ArcNearbyHost *host);
uint32_t arc_protocol_major(void);
ArcNearby *arc_nearby_create(void);
// Run once off the main thread. The event and its members are borrowed
// until the callback returns. Stop can be called from any thread.
void arc_nearby_run(ArcNearby *, void *context, ArcNearbyEvent);
void arc_nearby_stop(ArcNearby *);
// Release after run and any calls to stop return.
void arc_nearby_destroy(ArcNearby *);
bool arc_wake_host(const char *const *adapters, size_t count, char *error, size_t capacity);

#ifdef __cplusplus
}
#endif
