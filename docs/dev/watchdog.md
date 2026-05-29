# ADB watchdog

A consistent problem that automated test labs have is that devices will
gradually fall offline and require manual recovery. For automated testing
labs and similar other uses, adbd contains a watchdog that can be enabled
to reboot the device if no client is connected for a configurable duration.

To enable it, set the system property `persist.adb.watchdog` to "1".
The timeout can be configured by `persist.adb.watchdog.timeout_secs`,
with a default of 600 seconds.

Additionally, the watchdog is automatically enabled when the device is in
test harness mode (THM) (https://source.android.com/compatibility/cts/harness).
Note that if `persist.adb.watchdog` is set, it will override the default
in THM, and `persist.adb.watchdog.timeout_secs` isn't preserved across factory
reset.

Note that enabling the watchdog requires root.  But the timeout itself can be
modified via the shell without root. This allows for automated (non-root) tests
that need to turn off adb for extended periods of time to run within THM without
triggering the watchdog.
