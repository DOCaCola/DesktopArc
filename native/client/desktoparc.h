// SPDX-License-Identifier: MPL-2.0
#ifndef DESKTOPARC_CLIENT_H
#define DESKTOPARC_CLIENT_H
#include "arc_stream.h"
#include "arc_nearby.h"
#include "arc_enrollment.h"

#ifdef __APPLE__
#ifdef __cplusplus
extern "C"
#endif
void arc_client_start_logging(void);
#endif
#endif
