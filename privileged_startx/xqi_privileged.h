/* SPDX-License-Identifier: MIT */

#ifndef XQI_PRIVILEGED_H
#define XQI_PRIVILEGED_H

/* Wire protocol between the privileged_startx client and the LaunchDaemon. PROTOCOL.md describes it. */

#define XQI_PRIVILEGED_SERVICE BUNDLE_ID_PREFIX ".privileged_startx"

#define XQI_PRIVILEGED_PROTOCOL_VERSION 1

#define XQI_PRIVILEGED_KEY_VERSION "version"
#define XQI_PRIVILEGED_KEY_OP "op"
#define XQI_PRIVILEGED_KEY_ERROR "error"
#define XQI_PRIVILEGED_KEY_ERROR_MESSAGE "error_message"

#define XQI_PRIVILEGED_OP_RUN "run"
#define XQI_PRIVILEGED_OP_PING "ping"

#endif
