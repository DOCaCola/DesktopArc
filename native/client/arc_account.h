// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct ArcAccount ArcAccount;
typedef enum ArcRouteMode { ARC_ROUTE_AUTOMATIC, ARC_ROUTE_DIRECT, ARC_ROUTE_RELAY } ArcRouteMode;
typedef enum ArcAccountPhase {
    ARC_ACCOUNT_CONNECTING,
    ARC_ACCOUNT_CONNECTED,
    ARC_ACCOUNT_REMOVED,
    ARC_ACCOUNT_FAILED
} ArcAccountPhase;
typedef struct ArcAccountHost {
    const char *device_id, *name, *platform;
    const char *fingerprint, *fingerprint_display, *short_id;
    bool online, has_last_seen;
    uint64_t last_seen;
    const char *const *users;
    size_t names_count;
    uint32_t user_count;
} ArcAccountHost;

// Callbacks run serially on the account worker. Copy borrowed strings and
// arrays before returning. Only Connected carries identity fields. Only
// Failed carries an error message. The host list is a complete snapshot.
typedef void (*ArcAccountStatus)(void *context, ArcAccountPhase phase, const char *device_id,
                                 const char *email, const char *display_name, const char *error);
typedef void (*ArcAccountDirectory)(void *context, const ArcAccountHost *hosts, size_t count);
ArcAccount *arc_account_connect(const char *url, const char *proxy, const char *key_path,
                                const char *device_name, ArcRouteMode mode, void *context, ArcAccountStatus,
                                ArcAccountDirectory, char *error, size_t capacity);
bool arc_account_set_network(ArcAccount *, ArcRouteMode, const char *proxy);
bool arc_account_sign_out(ArcAccount *);
// Destroy from outside the callbacks after all stream calls have returned.
// Joins the worker before releasing the callback context to its owner.
void arc_account_destroy(ArcAccount *);

#ifdef __cplusplus
}
#endif
