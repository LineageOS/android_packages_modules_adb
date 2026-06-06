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

use core::ffi::c_void;
use log::warn;
use std::ptr;
use windows_sys::Win32::Foundation::HANDLE;
use windows_sys::Win32::Foundation::{ERROR_SUCCESS, TRUE};
use windows_sys::Win32::NetworkManagement::WiFi::{
    L2_NOTIFICATION_DATA, WLAN_API_VERSION_2_0, WLAN_NOTIFICATION_SOURCE_ACM,
};

type WlanOpenHandleFn = unsafe extern "system" fn(
    dwclientversion: u32,
    preserved: *const c_void,
    pdwnegotiatedversion: *mut u32,
    phclienthandle: *mut HANDLE,
) -> u32;

type WlanCloseHandleFn =
    unsafe extern "system" fn(hclienthandle: HANDLE, preserved: *const c_void) -> u32;

type WlanRegisterNotificationFn = unsafe extern "system" fn(
    hclienthandle: HANDLE,
    dwnotificationsource: u32,
    bignoreduplicate: i32,
    func_callback: Option<
        unsafe extern "system" fn(
            pnotificationdata: *mut L2_NOTIFICATION_DATA,
            pcontext: *mut c_void,
        ),
    >,
    pcontext: *const c_void,
    preserved: *const c_void,
    pdwprevnotificationsource: *mut u32,
) -> u32;

struct WlanApiInternal {
    _library: libloading::Library,
    open_handle: WlanOpenHandleFn,
    close_handle: WlanCloseHandleFn,
    register_notification: WlanRegisterNotificationFn,
}

// A Wrapper for `wlanapi.dll` functions
//
// We call functions from `wlanapi.dll` but on some systems, `wlanapi.dll` is not installed and
// `adb` fails to load due to a link error. The wrapper loads the dll in runtime and resolves
// pointers to functions.
// If the dll is not found or the functions fail to resolve, the wrapper functions are nops.
pub struct WlanApi {
    dll: Option<WlanApiInternal>,
}

impl WlanApi {
    pub fn new() -> Self {
        Self { dll: Self::load_internal() }
    }

    /// Helper to encapsulate the unsafe DLL loading logic
    fn load_internal() -> Option<WlanApiInternal> {
        // SAFETY: Loading a DLL is unsafe because Rust cannot verify the integrity or
        // safety of the external code. We assume wlanapi.dll is a trusted Windows component.
        let lib = match unsafe { libloading::Library::new("wlanapi.dll") } {
            Ok(lib) => lib,
            Err(e) => {
                warn!(
                    "Windows FATAL: Failed to load wlanapi.dll: {:?}, Network events monitor CANNOT BE installed. This may result in ADB Wifi auto-connect not working",
                    e
                );
                return None;
            }
        };

        // SAFETY: Loading symbols from a DLL is unsafe because Rust cannot verify the
        // type signature or safety of the external functions.
        let (open, close, register) = unsafe {
            (
                get_fn::<WlanOpenHandleFn>(&lib, b"WlanOpenHandle"),
                get_fn::<WlanCloseHandleFn>(&lib, b"WlanCloseHandle"),
                get_fn::<WlanRegisterNotificationFn>(&lib, b"WlanRegisterNotification"),
            )
        };

        match (open, close, register) {
            (Some(o), Some(c), Some(r)) => Some(WlanApiInternal {
                _library: lib,
                open_handle: o,
                close_handle: c,
                register_notification: r,
            }),
            _ => {
                warn!(
                    "Windows FATAL: Failed to find one or more WLAN API entry points in wlanapi.dll, Network events monitor CANNOT BE installed. This may result in ADB Wifi auto-connect not working"
                );
                None
            }
        }
    }

    pub fn open_handle(&self, phclienthandle: *mut HANDLE) -> u32 {
        let Some(api) = &self.dll else {
            return ERROR_SUCCESS;
        };

        let mut negotiated_version = 0;
        // SAFETY: This is a call to a Windows API function.
        unsafe {
            (api.open_handle)(
                WLAN_API_VERSION_2_0,
                ptr::null_mut(),
                &mut negotiated_version,
                phclienthandle,
            )
        }
    }

    pub fn close_handle(&self, hclienthandle: HANDLE) -> u32 {
        let Some(api) = &self.dll else {
            return ERROR_SUCCESS;
        };

        // SAFETY: This is a call to a Windows API function.
        unsafe { (api.close_handle)(hclienthandle, ptr::null()) }
    }

    /// # Safety
    /// * `func_callback` may assume that it is passed `pcontext` as its second parameter, and its
    ///   first parameter will be readable for the duration of the call.
    /// * `func_callback` does not need to remain safe to call on `pcontext` if 0 is returned.
    /// * `func_callback` must remain safe to be called on `pcontext` until the returned handle is
    ///   released if successful.
    /// * `func_callback` may not have any safety requirements not resolved by the above.
    pub unsafe fn register_callback(
        &self,
        hclienthandle: HANDLE,
        func_callback: Option<
            unsafe extern "system" fn(
                pnotificationdata: *mut L2_NOTIFICATION_DATA,
                pcontext: *mut c_void,
            ),
        >,
        pcontext: *const c_void,
    ) -> u32 {
        let Some(api) = &self.dll else {
            return ERROR_SUCCESS;
        };

        // SAFETY: register_notification will only ever call `func_callback` with the provided
        // context pointer and valid notification data, and the caller guaranteed it will maintain
        // these properties until unregistered.
        unsafe {
            (api.register_notification)(
                hclienthandle,
                WLAN_NOTIFICATION_SOURCE_ACM,
                TRUE, /* ignore duplicates */
                func_callback,
                pcontext,
                ptr::null_mut(), /* reserved */
                ptr::null_mut(), /* previous source */
            )
        }
    }
}

/// Helper to extract a function pointer from a library.
unsafe fn get_fn<T: Copy>(lib: &libloading::Library, symbol: &[u8]) -> Option<T> {
    // SAFETY: Loading symbols from a DLL is unsafe because Rust cannot verify the
    // type signature or safety of the external functions.
    unsafe { lib.get::<T>(symbol).ok().map(|s| *s) }
}
