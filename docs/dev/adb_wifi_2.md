# How ADB Wi-Fi v2 works

ADB Wi-Fi v2 is a new Wi-Fi stack, shipping with Android 17, ADB 37.0.0, and Android Studio Panda 4 | 2025.3.4. It considerably improves the ADB Wi-Fi v1 experience. This article dives into the details of how it works.

## ADB Wireless

Accessing an Android device wirelessly is something that has been possible for nearly two decades. With the command `adb tcpip <PORT>`, introduced in 2010, users can trigger `adbd` to restart and listen on a TCP/IP port. It is observable via the command-line by monitoring what wireless services are advertised.

```
$ adb mdns track-services --proto-text
Services:
```

By default, no adb services are running, so the list is empty. Let's see what happens when restarting the daemon running on the Android device, `adbd`, telling it to open a TCP/IP socket on port 5555.

```
$ adb tcpip 5555
```

As soon as `adbd` restarts, it opens a TCP port and advertises it via mDNS.

```
$ adb mdns track-services --proto-text
Services:
tcp {
  service {
    instance: "adb-43081FDAS000VS-lsFZbm"
    service: "_adb._tcp"
    ipv4: "192.168.86.36"
    ipv6: "fe80:0:0:0:2495:dfff:fe7b:5a13"
    port: 5555
    product_model: "Pixel 9 Pro XL"
    build_version_sdk_full: "37.0"
    given_name: "Pixel 9 Pro XL"
    serial: "43081FDAS000VS"
    mdns_service_version: "2.0"
    hostname: "Android_1VLI9OVF.local"
  }
}
```

Note: An mDNS service has a type, in this case `_adb._tcp` and each instance of a service has a name, in this case `adb-43081FDAS000VS-lsFZbm`.

With the IP and port, the adb server can be instructed to connect to `adbd` using either the IPv4 address, IPv6 address, or even the `.local` name.

```
$ adb connect 192.168.86.44:5555
$ adb devices
List of devices attached
192.168.86.44:5555 device
```

If the device was also connected to the workstation via USB, the command would have returned two rows, including `43081FDAS000VS device`. In this case, the user could now unplug the USB cable and work with the device wirelessly. 

The one obvious problem is that there is no encryption. Any attacker can eavesdrop on the traffic. Another problem is that as soon as the user closes their laptop, restarts `adbd`, or restarts their phone, the TCP connection is severed. It will be up to the user to manually repeat the steps above in order to restore the wireless connection.

## The problems ADB Wi-Fi solves

1. ADB Wi-Fi uses TLS encryption. The traffic cannot be eavesdropped by an attacker.
2. ADB Wi-Fi monitors services advertised by Android systems and automatically connects to paired devices.

## ADB Wi-Fi v2

With ADB Wi-Fi v2, all three components in the stack (`adbd` daemon, adb server, and Android Studio) have been reworked to solve the problems of v1.

* The `adbd` daemon automatically turns off ADB Wi-Fi when running on an untrusted network and automatically re-enables itself when users have allowed it.
* The `adbd` service published is now NsdManager, an mDNS stack written by Android with goals aligned with ADB Wi-Fi needs.
* The adb server has also been provided with a brand new mDNS stack, `libadbmdns`, to replace both Bonjour and openscreen. This switch allowed the team to fix all problems related to dropped service and lack of network monitoring.
* Android Studio has also been updated to include a new connection wizard to ensure basic problems (such as a workstation not being on the same network as the device) are avoided.

## ADB Wi-Fi v2 auto-connect

The feature that makes (or breaks!) ADB Wi-Fi is "auto-connect". Let's take an Android 17 device and enable ADB Wi-Fi via Developer Options > Wireless Debugging and toggle "Use wireless debugging." As soon as we do that, we see that a new service (type `_adb-tls-connect._tcp`) is being advertised by our device.

```
Services:
tcp {
  service {
    instance: "adb-43081FDAS000VS-lsFZbm"
    service: "_adb._tcp"
    ipv4: "192.168.86.36"
    ipv6: "fe80:0:0:0:2495:dfff:fe7b:5a13"
    port: 5555
    product_model: "Pixel 9 Pro XL"
    build_version_sdk_full: "37.0"
    given_name: "Pixel 9 Pro XL"
    serial: "43081FDAS000VS"
    mdns_service_version: "2.0"
    hostname: "Android_1VLI9OVF.local"
  }
}
tls {
  service {
    instance: "adb-43081FDAS000VS-lsFZbm"
    service: "_adb-tls-connect._tcp"
    ipv4: "192.168.86.36"
    ipv6: "fe80:0:0:0:2495:dfff:fe7b:5a13"
    port: 46757
    product_model: "Pixel 9 Pro XL"
    build_version_sdk_full: "37.0"
    given_name: "Pixel 9 Pro XL"
    serial: "43081FDAS000VS"
    mdns_service_version: "2.0"
    hostname: "Android_1VLI9OVF.local"
  }
}
```

If you click on "Always trust this network", you can see that the Wi-Fi network has been added to the list of trusted networks for ADB Wi-Fi.

```
$ adb shell abx2xml /data/misc/adb/adb_temp_keys.xml -
<?xml version='1.0' encoding='UTF-8' standalone='yes' ?>
<keyStore version="1">
  <adbKey key=".." lastConnection="1775098773493" />
  <wifiAP bssid="88:3d:24:6d:8b:e6" ssid='"Fabien&apos;s WiFi Network"' />
</keyStore>
```

That service is started by `adbd` to accept any connection attempt from any workstation. We can try to connect, but since the device and the workstation are not paired, it will fail.

```
$ adb connect 192.168.86.36:46757
$ Error: Connection refused
```

## ADB Wi-Fi v2 pairing

Pairing means the device trusts the workstation and the workstation knows the device. In more technical terms, it means the public key of the workstation is in the Android device's keystore at `/data/misc/adb/adb_keys` and that the workstation considers the device a known host.

We can find out the path where ADB stores its pairing information on the workstation by using the command `adb server-status`.

```
$ adb server-status
usb_backend: NATIVE
mdns_backend: LIBADBMDNS
version: "37.0.0"
build: "14910828"
executable_absolute_path: "/Users/sanglardf/Library/Android/sdk/platform-tools/adb"
log_absolute_path: "/var/folders/r_/bt89rq_j26z407l17gpch80c0081rm/T//adb.263956.log"
os: "Darwin 24.6.0 (arm64)"
trace_level: ""
burst_mode: false
mdns_enabled: true
keystore_path: "/Users/sanglardf/.android/adbkey"
known_hosts_path: "/Users/sanglardf/.android/adb_known_hosts.pb"
```

Let's peek into the content of `known_hosts_path`. Since we have not paired any device, this file should be empty.

```
$ cat /Users/sanglardf/.android/adb_known_hosts.pb
```

### Pairing

Let's pair the workstation and the device. In Developer Options > Wireless Debugging, let's click on "Pair device with pairing code." As soon as we click, we see yet another service starting up.

```
Services:
tcp {
  service {
    instance: "adb-43081FDAS000VS-lsFZbm"
    service: "_adb._tcp"
    ipv4: "192.168.86.36"
    ipv6: "fe80:0:0:0:2495:dfff:fe7b:5a13"
    port: 5555
    product_model: "Pixel 9 Pro XL"
    build_version_sdk_full: "37.0"
    given_name: "Pixel 9 Pro XL"
    serial: "43081FDAS000VS"
    mdns_service_version: "2.0"
    hostname: "Android_1VLI9OVF.local"
  }
}
tls {
  service {
    instance: "adb-43081FDAS000VS-lsFZbm"
    service: "_adb-tls-connect._tcp"
    ipv4: "192.168.86.36"
    ipv6: "fe80:0:0:0:2495:dfff:fe7b:5a13"
    port: 46757
    product_model: "Pixel 9 Pro XL"
    build_version_sdk_full: "37.0"
    given_name: "Pixel 9 Pro XL"
    serial: "43081FDAS000VS"
    mdns_service_version: "2.0"
    hostname: "Android_1VLI9OVF.local"
  }
}
pair {
  service {
    instance: "adb-43081FDAS000VS-lsFZbm"
    service: "_adb-tls-pairing._tcp"
    ipv4: "192.168.86.36"
    ipv6: "fe80:0:0:0:2495:dfff:fe7b:5a13"
    port: 44629
    product_model: "Pixel 9 Pro XL"
    build_version_sdk_full: "37.0"
    given_name: "Pixel 9 Pro XL"
    serial: "43081FDAS000VS"
    mdns_service_version: "2.0"
    hostname: "Android_1VLI9OVF.local"
  }
}
```

This is the pairing server. It is an ephemeral service whose only purpose is to verify a "shared secret" (the PIN displayed by the device or the PIN contained in the QR code) and write the workstation key in `/data/misc/adb/adb_keys`.

```
$ adb pair 192.168.86.36:44629
Enter pairing code: XXXXXX
Successfully paired to 192.168.86.36:44629 [guid=adb-43081FDAS000VS-lsFZbm]
```

As soon as the pairing is over, the pairing server is shut down (and it disappears from the list of services). The adb server should also have auto-connected and appear in the list of devices.

```
$ adb devices
List of devices attached
adb-43081FDAS000VS-lsFZbm._adb-tls-connect._tcp device
```

Note: Some networks can be configured to block mDNS. If you don't see anything when you run `adb mdns track-services --proto-text`, it is either because the computer and the Android device are not on the same network, or mDNS is blocked by your network administrator.

Since we are now paired, we can verify that the key was written where it should be.

```
$ adb shell cat /data/misc/adb/adb_keys
<VERY LONG INTEGER>= sanglardf@sanglardf-mac.roam.internal
```

We can also verify that the device is known by the workstation.

```
$ cat /Users/sanglardf/.android/adb_known_hosts.pb
adb-43081FDAS000VS-lsFZbm
```

Note: What is that identifier (`43081FDAS000VS-lsFZbm`) in the known devices? It is a unique GUID that is generated the first time ADB Wi-Fi is used on a device. It is generated and persisted by `adbd`. This is how auto-connect is triggered from the workstation. When it sees a TLS service with a service instance that it "knows" (in this case `adb-43081FDAS000VS-lsFZbm._adb-tls-connect._tcp`), the workstation automatically attempts to connect to it.

Once a device has been paired, it will accept TLS connection from a workstation. The workstation will also monitor TLS services and automatically connect to "known" instances.

## ADB Wi-Fi v2 Network monitoring

A flaw in ADB Wi-Fi v1 was that it did not respond well to network changes. Every time a laptop was closed, or when a developer arrived at work in the morning, services had to be probed by the ADB server. This problem is now addressed in ADB Wi-Fi v2.

Try it if you get a chance. Enable ADB Wi-Fi, and see the adb server automatically connect. Then restart the phone. After booting, adb services should be re-advertised automatically, and auto-connect should trigger. Likewise, if you close your laptop, wait a few minutes, and re-open it, its network reconfiguration will be detected by adb and device services will be probed again automatically.

## ADB Wi-Fi v2 auto-enabling

Another weakness of ADB Wi-Fi v1 was that it turned itself off whenever the wind blew weird or the network configuration of the Android device changed. With ADB Wi-Fi v2, once the user has marked a network as "trusted," ADB Wi-Fi will always re-enable itself when that network is encountered. Try it yourself. After enabling ADB Wi-Fi, switch to another Wi-Fi network, or disconnect. You will see the TLS service being unpublished. Likewise, when reconnecting to the Wi-Fi network, the service will automatically come back online.

## How ADB Wi-Fi leverages device's "Wi-Fi Name"

ADB Wi-Fi v2 is able to leverage a device's Wi-Fi name in order to help differentiate devices during pairing. In Developer Options > Wireless Debugging, one can click on Device Name and change it. The new name is immediately reflected in the service and Android Studio UI.

If we rename our phone to "Fabien's awesome Pixel 9", we can see `given_name` being updated.

```
Services:
tls {
  service {
    instance: "adb-43081FDAS000VS-lsFZbm"
    service: "_adb-tls-connect._tcp"
    ipv4: "192.168.86.36"
    ipv6: "fe80:0:0:0:2495:dfff:fe7b:5a13"
    port: 40505
    product_model: "Pixel 9 Pro XL"
    build_version_sdk_full: "37.0"
    given_name: "Fabien\'s awesome Pixel 9"
    serial: "43081FDAS000VS"
    mdns_service_version: "2.0"
    hostname: "Android_1VLI9OVF.local"
  }
  known_device: true
}
```
