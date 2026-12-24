// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct ArcStream ArcStream;
typedef struct ArcHostKey {
    const char *fingerprint, *display, *short_id;
} ArcHostKey;
typedef enum ArcSignInOption {
    ARC_HOST_ACCOUNT = 1,
    ARC_PAIRED_DEVICE = 2,
    ARC_ATTENDED_APPROVAL = 3
} ArcSignInOption;
typedef enum ArcSignInFailure {
    ARC_LOGIN_UNSPECIFIED,
    ARC_WRONG_CREDENTIALS,
    ARC_PASSWORD_CHANGE_REQUIRED,
    ARC_EMPTY_PASSWORD,
    ARC_TOO_MANY_ATTEMPTS,
    ARC_METHOD_DISABLED,
    ARC_NOT_PAIRED,
    ARC_RESUME_EXPIRED,
    ARC_HOST_ERROR,
    ARC_COMPUTER_IN_USE,
    ARC_DECLINED,
    ARC_NO_ONE_PRESENT,
    ARC_NOT_ANSWERED,
    ARC_BUSY
} ArcSignInFailure;
typedef struct ArcSignInCallbacks {
    void *context;
    // The first TLS connection has closed. No client identity or application
    // data was sent. Confirm this exact fingerprint or stop the session.
    void (*compare_key)(void *, const ArcHostKey *);
    void (*ready)(void *, const ArcHostKey *, const char *name, bool mac, const ArcSignInOption *,
                  size_t count);
    void (*awaiting_approval)(void *);
    void (*failed)(void *, ArcSignInFailure, const char *message, uint32_t retry_seconds);
} ArcSignInCallbacks;

// Commands may be called from the callback itself or from the UI thread.
// The worker accepts one advertised method at a time after ready or failed.
bool arc_stream_confirm_key(ArcStream *, const char *fingerprint);
bool arc_stream_sign_in(ArcStream *, const char *user_name, const char *password, bool pair_device);
bool arc_stream_sign_in_paired(ArcStream *);
bool arc_stream_sign_in_attended(ArcStream *, const char *requester_name, bool control);

#ifdef __cplusplus
}
#endif
