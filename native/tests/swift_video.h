// SPDX-License-Identifier: MPL-2.0
#ifndef DESKTOPARC_TEST_SWIFT_VIDEO_H
#define DESKTOPARC_TEST_SWIFT_VIDEO_H
#include <desktoparc.h>
#ifdef __cplusplus
extern "C" {
#endif
ArcNearby *nearby_fixture(bool changed);
bool exercise_video(const char *directory, ArcVideoCallback callback, void *context);
#ifdef __cplusplus
}
#endif
#endif
