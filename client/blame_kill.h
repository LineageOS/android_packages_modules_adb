/*
 * Copyright (C) 2026 The Android Open Source Project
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

#pragma once

// Some test environments can share the same ADB server. We have encountered
// cases where a test harness would only run devices in fastboot mode, while
// another harness could consider zero adb devices as an anomaly, resulting in
// kill-server every 20s. To help diagnose situations where we don't know who is
// killing the server, we have added this blame method.
//
// On Linux, log information about the process that sent a kill-server request.
// Other platforms are no-ops.
void blame_kill(int fd);
