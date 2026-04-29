/*
 * Copyright (C) 2014 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef __ADB_TRACE_H
#define __ADB_TRACE_H

#include <string>

#include <android-base/logging.h>
#include <android-base/stringprintf.h>

/* IMPORTANT: if you change the following list, don't
 * forget to update the corresponding 'tags' table in
 * the setup_trace_mask() function implemented in adb_trace.cpp.
 */
enum AdbTrace {
    ADB = 0, /* 0x001 */
    SOCKETS,
    PACKETS,
    TRANSPORT,
    RWX, /* 0x010 */
    USB,
    SYNC,
    SYSDEPS,
    JDWP, /* 0x100 */
    SERVICES,
    AUTH,
    FDEVENT,
    SHELL,
    INCREMENTAL,
    MDNS,
    MDNS_STACK,
    NUM_TRACES,
};

#define ADB_TRACE_IS_ON(TAG, SEVERITY) \
    (((adb_trace_mask & (1 << (TAG))) != 0) && (SEVERITY >= adb_trace_severity[TAG]))

// TODO(b/502622527): Refactor TLOG and VLOG after demoting the too verbose logs.
#define TLOG(TAG)                                              \
    if (LIKELY(!ADB_TRACE_IS_ON(TAG, android::base::VERBOSE))) \
        ;                                                      \
    else                                                       \
        LOG(VERBOSE)

#define VLOG(TAG)                                            \
    if (LIKELY(!ADB_TRACE_IS_ON(TAG, android::base::DEBUG))) \
        ;                                                    \
    else                                                     \
        LOG(DEBUG)

#define ILOG(TAG)                                             \
    if (UNLIKELY(!ADB_TRACE_IS_ON(TAG, android::base::INFO))) \
        ;                                                     \
    else                                                      \
        LOG(INFO)

#define WLOG(TAG)                                                \
    if (UNLIKELY(!ADB_TRACE_IS_ON(TAG, android::base::WARNING))) \
        ;                                                        \
    else                                                         \
        LOG(WARNING)

#define ELOG(TAG)                                              \
    if (UNLIKELY(!ADB_TRACE_IS_ON(TAG, android::base::ERROR))) \
        ;                                                      \
    else                                                       \
        LOG(ERROR)

// You must define TRACE_TAG before using this macro.
// TODO(b/502622527) deprecate D.
#define D(...) \
    VLOG(TRACE_TAG) << android::base::StringPrintf(__VA_ARGS__)

extern int adb_trace_mask;
extern android::base::LogSeverity adb_trace_severity[NUM_TRACES];
void adb_trace_init(char**);
// TODO this method is only used for keygen command. We should output the key
// differently and remove this method.
void adb_trace_enable(AdbTrace trace_tag,
                      android::base::LogSeverity severity = android::base::DEBUG);
std::string get_trace_setting();

#endif /* __ADB_TRACE_H */
