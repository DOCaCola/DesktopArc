// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct ArcEnrollment ArcEnrollment;
typedef void (*ArcApprovalCode)(void *context, const char *origin, const char *code, uint32_t seconds);
typedef void (*ArcEnrolled)(void *context, const char *device_id, const char *email,
                            const char *display_name);

ArcEnrollment *arc_enrollment_create(void);
// Run once off the UI thread. Callbacks are synchronous and borrow their
// string arguments until they return. The error belongs to this handle.
// Cancellation interrupts the wait and needs no browser response.
const char *arc_enrollment_run(ArcEnrollment *, const char *url, const char *proxy, const char *key_path,
                               const char *device_name, void *context, ArcApprovalCode, ArcEnrolled);
void arc_enrollment_cancel(ArcEnrollment *);
// Destroy after run and any cancellation call have returned.
void arc_enrollment_destroy(ArcEnrollment *);

#ifdef __cplusplus
}
#endif
