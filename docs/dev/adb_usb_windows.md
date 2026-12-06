# ADB, USB, and Windows

Here is a primer on how ADB interacts with USB on Windows.

## USB 101

When a USB device is plugged into a host, the host needs to bind a driver so that it can communicate with the USB device's endpoints. Via a combination of VID, PID, and interface class, the OS tries to find a suitable driver. This is how mouse/keyboard/webcam/etc. are exposed to userspace (as the OS ships with default drivers for common device classes).

Most OSes ship with support for HID drivers and well-known peripherals. When the OS does not recognize the device, the behavior varies. Linux and macOS load a default driver that gives userspace processes access to the device (Linux loads usbfs, macOS loads IOKit). Windows does not load a driver by default, leaving the device labeled as "unrecognized".

Composite devices exposing multiple interfaces are handled differently depending on the OS. On Linux and macOS, each interface is exposed as a separate node. On Windows, the root device is bound to the composite driver (`usbccgp.sys`). This composite driver breaks down the device into individual interfaces and loads separate drivers for each of them.

### GUIDs

Windows uses GUIDs to identify device interfaces. When an Android device with `adbd` enabled is plugged in, it exposes three device paths:

```
Device Path 1            : \\?\USB#VID_18D1&PID_4EE7#33201FDJH0004E#{a5dcbf10-6530-11d2-901f-00c04fb951ed} (GUID_DEVINTERFACE_USB_DEVICE)
Device Path 2            : \\?\USB#VID_18D1&PID_4EE7#33201FDJH0004E#{f72fe0d4-cbcb-407d-8814-9ed673d0dd6b} (ANDROID_USB_CLASS_ID)
Device Path 3            : \\?\USB#VID_18D1&PID_4EE7#33201FDJH0004E#{dee824ef-729b-4a0e-9c14-b7117d33a817} (GUID_DEVINTERFACE_WINUSB)
```

Opening `GUID_DEVINTERFACE_USB_DEVICE` and passing the handle to `WinUsb_Initialize` will fail because `usbccgp.sys` (not `winusb.sys`) is the active driver for that node. Opening a handle to either `ANDROID_USB_CLASS_ID` or `GUID_DEVINTERFACE_WINUSB` will work.

## WinUSB

On Windows, the API used to access USB interface endpoints from userspace is called WinUSB. When ADB was originally written in 2008 (supporting Windows XP and Windows Vista), WinUSB did not come pre-installed. It was distributed as part of the Windows Driver Development Kit (DDK).

This was the reason for the "OEM Android Driver". Installing it placed `winusb.sys` on the system, alongside a custom bridge library (`AdbWinApi` in `development/host/windows/usb/winusb`) and an INF configuration file. The `android_winusb.inf` file provides a mapping of VID/PID values to bind `winusb.sys` and define the custom interface GUID for the ADB interface.

## MOD (Microsoft OS Descriptors)

With Android 10 (API 29), support for Microsoft OS Descriptors ([MOD](https://learn.microsoft.com/en-us/windows-hardware/drivers/usbcon/microsoft-defined-usb-descriptors)) was introduced. With MOD, when a USB device is connected, Windows queries the device to automatically determine which driver to load and which GUID to assign. `adbd` uses this mechanism to request WinUSB and specify the custom GUID historically defined in `android_winusb.inf`: `{f72fe0d4-cbcb-407d-8814-9ed673d0dd6b}`.

## Examples

### ADB

When only ADB is exposed by `adbd` (via FunctionFS), the composite driver is not loaded. Instead, the entire USB device is bound directly to WinUSB.
See details in [adb.md](adb.md).

```
WinUSB.SYS (GUID_DEVINTERFACE_USB_DEVICE: {a5dcbf10-6530-11d2-901f-00c04fb951ed})
 ├── ANDROID_USB_CLASS_ID: {f72fe0d4-cbcb-407d-8814-9ed673d0dd6b} (Accesses Interface 0 - ADB Interface)
 └── GUID_DEVINTERFACE_WINUSB: {dee824ef-729b-4a0e-9c14-b7117d33a817} (Accesses Interface 0 - ADB Interface)
```

### ADB + PTP

See details in [adb_ptp.md](adb_ptp.md).

```
usbccgp.sys (GUID_DEVINTERFACE_USB_DEVICE: {a5dcbf10-6530-11d2-901f-00c04fb951ed})
 ├── WUDFRd.sys (MI_00)
 │    ├── GUID_DEVINTERFACE_WPD: {6ac27878-a6fa-4155-ba85-f98f491d4f33}
 │    └── GUID_DEVINTERFACE_IMAGE: {6bdd1fc6-810f-11d0-bec7-08002be2092f}
 └── WinUSB.SYS (MI_02)
      ├── ANDROID_USB_CLASS_ID: {f72fe0d4-cbcb-407d-8814-9ed673d0dd6b}
      └── GUID_DEVINTERFACE_WINUSB: {dee824ef-729b-4a0e-9c14-b7117d33a817}
```

### ADB + Webcam

See details in [adb_webcam.md](adb_webcam.md).

```
usbccgp.sys (GUID_DEVINTERFACE_USB_DEVICE: {a5dcbf10-6530-11d2-901f-00c04fb951ed})
 ├── usbvideo.sys (MI_00)
 │    ├── AM_KSCATEGORY_CAPTURE: {65e8773d-8f56-11d0-a3b9-00a0c9223196}
 │    ├── KSCATEGORY_VIDEO_CAMERA: {e5323777-f976-4f5b-9b55-b94699c46e44}
 │    └── AM_KSCATEGORY_VIDEO: {6994ad05-93ef-11d0-a3cc-00a0c9223196}
 └── WinUSB.SYS (MI_02)
      ├── ANDROID_USB_CLASS_ID: {f72fe0d4-cbcb-407d-8814-9ed673d0dd6b}
      └── GUID_DEVINTERFACE_WINUSB: {dee824ef-729b-4a0e-9c14-b7117d33a817}
```

### ADB + AOA

The case where both ADB and Android Open Accessory (AOA) are enabled is the most interesting one. Because of MOD, WinUSB is loaded for the entire device. There is only one path to WinUSB (technically two, but they are equivalent).

```
Device Path 2            : \\?\USB#VID_18D1&PID_4EE7#43081FDAS000VS#{dee824ef-729b-4a0e-9c14-b7117d33a817} (GUID_DEVINTERFACE_WINUSB)
Device Path 3            : \\?\USB#VID_18D1&PID_4EE7#43081FDAS000VS#{f72fe0d4-cbcb-407d-8814-9ed673d0dd6b} (ANDROID_USB_CLASS_ID)
```

When WinUsb_Initialize is called, the handle returns the primary interface (in this case interface 0 is "Android Control Interface"). To get access to the ADB interface, WinUSB function
WinUsb_GetAssociatedInterface must be called until the returned interface is the one we are looking for.

See details in [adb_aoa.md](adb_aoa.md).

```
WinUSB.SYS (GUID_DEVINTERFACE_USB_DEVICE: {a5dcbf10-6530-11d2-901f-00c04fb951ed})
 ├── ANDROID_USB_CLASS_ID: {f72fe0d4-cbcb-407d-8814-9ed673d0dd6b}
 └── GUID_DEVINTERFACE_WINUSB: {dee824ef-729b-4a0e-9c14-b7117d33a817}
```