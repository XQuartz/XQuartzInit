/* SPDX-License-Identifier: MIT */

/*
 * Wire protocol between launchd_startx and libXQuartzInit. Both ship in the same package, so this protocol is private
 * and may change with the package. Apps call libXQuartzInit and should not include this header directly.
 */

#ifndef XQI_PROTOCOL_H
#define XQI_PROTOCOL_H

#define XQI_PROTOCOL_VERSION 1

/* Check-in Mach service name shared by launchd_startx and libXQuartzInit. Requires config.h for BUNDLE_ID_PREFIX. */
#define XQI_CHECKIN_SERVICE BUNDLE_ID_PREFIX ".startx"

/* The check-in protocol is described in PROTOCOL.md. */

/* Protocol keys, private to launchd_startx and libXQuartzInit. */
#define XQI_KEY_VERSION "version"
#define XQI_KEY_OP "op"
#define XQI_KEY_ERROR "error"
#define XQI_KEY_ERROR_MESSAGE "error_message"
#define XQI_KEY_HAS_SOCKETS "has_sockets"
#define XQI_KEY_WANT "want"
#define XQI_KEY_SOCKETS "sockets"
#define XQI_KEY_PATHS "paths"
#define XQI_KEY_LAUNCHED_FOR "launched_for"
#define XQI_OP_CHECKIN "checkin"
#define XQI_SOCKET_DISPLAY "DISPLAY"
#define XQI_LAUNCHED_FOR_CLIENT "client"
#define XQI_LAUNCHED_FOR_CHECKIN "checkin"

/*
 * App Info.plist integer key declaring the launch protocol level. Values >= XQI_APP_PROTOCOL_MIN opt into XPC check-in;
 * lower or missing values use the legacy startup flow.
 */
#define XQI_APP_PROTOCOL_KEY "XQuartzInitProtocol"
#define XQI_APP_PROTOCOL_MIN 1

#endif
