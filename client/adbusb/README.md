# libadbusb

## Why this exists?

In its first version, ADB USB stack was made of one specific system for each OS (linux, windows,
and macos). Each of these system implemented all the operations needed (hotplug, discovery, read,
and write) with no shared code.

These "legacy" drivers proved very reliable over the past two decades. However, there were issues.

A lot of code was redundant which meant that any feature had to be implemented three times (once for
each OS). Moreover, the Windows legacy backend, WinAPI, could not be compiled with minGW. It was to
be built with a Visual Studio project and the resulting x86, 32-bit static library was checked-in as
a .a file in the repo. Needless to say this lib was not updated in 10 years and the project was rotten.
Additionally, the whole WinUSB emulation became obsolete when Windows 8 started to ship with WinUSB
by default.

An attempt to solve all these issues was made around 2020 with a migration to libusb. Besides fixing
issues, the appeal was to enter a win-win collaboration with a high-profile open source project that
would be less likely to be broken without us noticing.

In practice, the transition to libusb did not meet our expectations. The many reasons are
documented internally in b/420952997. The move was abandoned and we developed libadbusb.

```
Summary of b/420952997.
- Reliance on netlink has created problems on P620 machines where devices go missing (b/374836475, b/373710155) and we can't link against udev.
- Maintainers seem to have problems agreeing on feature release. Support for Windows hotplug effort has been rebooted numerous times over the past decade (since 2015).
- Testing is manual. There are features which were broken for years (e.g.: Macos ZLP b/208675141 which we fixed).
- Complex async system is deadlock-prone.
- Complex codebase leads to issues where maintainers can't explain what is going on (bug with zero reply about Linux memory leak).
- No longer has windows developers. The Windows sub-sub-systems are extremely difficult pieces of code to navigate due to the varity of APIS
  supports (which may explain issue #2). As of our latest attempt in Nov 2025, the Windows hotplug segfaults when unplugging and plugging the device after a few tries.
```


## Architecture

*libadbusb* is a return to the legacy drivers (for linux and macos) with an abstraction layer on
top to share the common code. This design allows features to be developed once instead of three times.
The Windows implementation is brand new in order to no longer have to rely on WinAPI. It will let us
move to building 64-bit and ARM.

As much as possible should be implemented in the os agnostic layer, `AdbUsbConnection`. The OS specific
`AdbUsbNative` implementations should limit themselves to hotplug, write, and read.