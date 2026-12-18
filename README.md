<div align="center">

# USB Proxy UDP

**Network-controlled USB mouse passthrough for Raspberry Pi.**

[![Build](https://github.com/tyoueenn2/usb-proxy-udp/actions/workflows/build.yml/badge.svg)](https://github.com/tyoueenn2/usb-proxy-udp/actions/workflows/build.yml)
![Raspberry Pi](https://img.shields.io/badge/Raspberry_Pi-4-A22846?logo=raspberrypi)
![Linux](https://img.shields.io/badge/Linux-Supported-FCC624?logo=linux&logoColor=black)
![C++](https://img.shields.io/badge/C++-17-00599C?logo=cplusplus)
![License](https://img.shields.io/badge/License-Apache_2.0-green)

[**Getting Started**](#getting-started) · [Documentation](#documentation) · [Receiver](https://github.com/tyoueenn2/Receiver) · [Report an Issue](https://github.com/tyoueenn2/usb-proxy-udp/issues)

</div>

## About

USB Proxy UDP is a Raspberry Pi-based USB mouse proxy that combines physical mouse input with movement and button commands received over a local network.

Developed as a companion to [Receiver](https://github.com/tyoueenn2/Receiver), it provides an external hardware option for users who require configurable mouse assistance while retaining control of their physical mouse.

The Raspberry Pi sits between the physical mouse and the target computer, processing incoming USB reports and network commands before forwarding the combined input.

USB Proxy UDP can also operate independently through its included Python client and documented UDP interface.

## Features

### USB passthrough

- Real-time physical mouse passthrough.
- USB HID report descriptor parsing.
- Support for wired mice and compatible wireless receivers.
- Automatic mouse report layout detection.
- Support for multiple mouse button and axis configurations.
- Physical movement and button state monitoring.

### Mouse control

- Relative mouse movement.
- Independent physical and software-controlled button states.
- Persistent button holds and releases.
- Configurable click duration and intervals.
- Raspberry Pi-based click scheduling.
- Vertical and horizontal scrolling.
- Ordered movement, click, and return operations.

### Receiver integration

- Automatic Raspberry Pi discovery over the local network.
- Device capability and readiness reporting.
- Physical mouse movement feedback.
- Movement calibration support.
- Real-time device telemetry.
- Configurable controller network restrictions.

### Reliability and diagnostics

- Automatic controller timeout and release handling.
- Duplicate command protection.
- USB report ordering and queue management.
- Configuration validation before startup.
- USB enumeration recording and standalone replay.
- Included Python client and automated tests.

## How it works

USB Proxy UDP uses the Raspberry Pi's USB host ports to communicate with a physical mouse and its USB-C device port to communicate with the target computer.

Receiver sends mouse commands to the Raspberry Pi over the local network. The proxy combines these commands with physical mouse input and forwards the resulting USB reports to the target computer.

Physical mouse input remains independent of software-controlled button states. Releasing a software-controlled button will not release a button that the user is physically holding.

### Hardware connection

```text
┌─────────────────────┐
│   Physical Mouse    │
│  or USB Receiver    │
└──────────┬──────────┘
           │ USB
           ▼
┌─────────────────────┐          ┌─────────────────────┐
│                     │          │    Processing PC    │
│   Raspberry Pi 4    │◀──LAN───▶│                     │
│    USB Proxy UDP    │          │      Receiver       │
│                     │          │                     │
└──────────┬──────────┘          └─────────────────────┘
           │ USB-C
           ▼
┌─────────────────────┐
│      Gaming PC      │
│                     │
│   USB Mouse Input   │
└─────────────────────┘
```

The processing computer and target computer can also be the same machine.

### Complete dual-PC configuration

When used alongside Receiver and FrameSender, each component has a dedicated role.

```text
┌─────────────────────┐          ┌─────────────────────┐
│      Gaming PC      │          │    Processing PC    │
│                     │          │                     │
│    FrameSender      │──Video──▶│      Receiver       │
└──────────▲──────────┘          └──────────┬──────────┘
           │                                │
           │ USB                            │ UDP
           │                                │
           │     ┌────────────────────┐     │
           └─────│   Raspberry Pi 4   │◀────┘
                 │   USB Proxy UDP    │
                 └─────────▲──────────┘
                           │ USB
                 ┌─────────┴──────────┐
                 │   Physical Mouse   │
                 └────────────────────┘
```

Video capture and AI processing run on the respective computers. The Raspberry Pi handles USB communication and mouse input.

## Hardware requirements

| Component | Requirement |
|---|---|
| Raspberry Pi | Raspberry Pi 4 Model B |
| Operating system | Linux with USB Raw Gadget support |
| Storage | microSD card or compatible boot storage |
| Network | Wired Ethernet recommended |
| USB connection | USB-C data cable |
| Mouse | Compatible USB HID mouse or wireless receiver |
| Power | Adequate power for the Pi and connected peripherals |
| Controller | Receiver or a compatible UDP client |

> [!IMPORTANT]
> The Raspberry Pi's USB-C port is used for USB device communication with the target computer. Ensure your cable supports data transfer and your power configuration can reliably supply the Raspberry Pi and connected peripherals.

## Compatibility

### Mouse support

| Feature | Support |
|---|:---:|
| Standard USB HID mice | ✅ |
| Compatible wireless USB receivers | ✅ |
| Relative X/Y movement | ✅ |
| Left, right, and middle buttons | ✅ |
| Additional mouse buttons | Up to 8 total |
| Vertical scrolling | ✅ |
| Horizontal scrolling | Device-dependent |
| HID boot protocol | ✅ |
| Packed 1–16-bit movement axes | ✅ |

Compatibility depends on the connected device's USB descriptors and HID report layout.

Vendor-specific functionality, proprietary configuration software, and advanced device features may require additional support.

### Operating modes

| Mode | Description | Physical mouse |
|---|---|---|
| **Live proxy** | Forwards physical mouse input and combines it with network commands | Required |
| **Passthrough** | Forwards physical USB input without network control | Required |
| **Enumeration recording** | Records USB enumeration data for diagnostics and replay | Required during recording |
| **Standalone replay** | Presents a previously recorded compatible HID mouse profile | Optional after recording |

Live proxy mode is recommended for regular use with Receiver.

Standalone replay supports compatible HID mouse configurations. It does not reproduce proprietary firmware functionality, vendor-specific configuration protocols, or unsupported USB interfaces.

See the [enumeration and replay guide](ENUMERATION.md) for detailed compatibility information.

## Getting started

### 1. Prepare your Raspberry Pi

Install a compatible Linux distribution and ensure the Raspberry Pi has network access.

The following components are required.

- USB device mode through `dwc2`.
- Linux USB Raw Gadget support.
- A working USB Device Controller (UDC).
- Required build dependencies.

Follow the [Raspberry Pi deployment guide](DEPLOYMENT.md) to configure USB device mode and Raw Gadget support before continuing.

### 2. Install dependencies

On a Debian-based Raspberry Pi installation, run

```bash
sudo apt-get update
sudo apt-get install git build-essential libusb-1.0-0-dev libjsoncpp-dev python3 usbutils
```

### 3. Download and build

Clone the repository and compile both applications.

```bash
git clone https://github.com/tyoueenn2/usb-proxy-udp.git
cd usb-proxy-udp
make -j4
```

Run the included test suite to verify the build.

```bash
make test
```

The build produces two executables.

| Executable | Purpose |
|---|---|
| `usb-proxy` | Live USB passthrough, network control, and enumeration recording |
| `usb-replay` | Standalone HID mouse replay |

### 4. Connect your hardware

1. Connect your physical mouse or wireless receiver to a Raspberry Pi USB host port.
2. Connect the Raspberry Pi to your local network.
3. Connect the Raspberry Pi's USB-C device port to the target computer using a data-capable cable.
4. Ensure the Raspberry Pi has adequate power.

### 5. Identify your devices

Verify that Raw Gadget and the USB device controller are available.

```bash
ls /dev/raw-gadget
ls /sys/class/udc/
```

List connected USB devices.

```bash
lsusb
```

Locate your mouse or wireless receiver and note its vendor ID and product ID.

For example, a device listed with the following identifier

```text
ID 046d:c539
```

would have these values.

| Parameter | Value |
|---|---|
| Vendor ID | `046d` |
| Product ID | `c539` |

Use the identifiers reported by your own hardware.

### 6. Validate your configuration

Before opening USB devices or starting network communication, check the configuration.

```bash
./usb-proxy --enable_injection --check-config
```

The configuration checker validates enabled configuration files, network settings, and applicable rules.

![Terminal showing a successful configuration check with UDP port 12345 and a restricted controller address](docs/images/configuration-check.png)

This example sets `USB_PROXY_PEER` to `192.168.1.10`. The check validates settings without opening a USB device or testing network connectivity.

To view all available command-line options, run

```bash
./usb-proxy --help
```

### 7. Start USB Proxy UDP

Run the following command from the repository directory, replacing the placeholders with your actual configuration.

```bash
sudo env USB_PROXY_PEER=CONTROLLER_IP ./usb-proxy \
  --device=UDC_NAME \
  --driver=UDC_DRIVER \
  --vendor_id=VID \
  --product_id=PID \
  --enable_injection \
  --debug_level=0
```

| Parameter | Description |
|---|---|
| `CONTROLLER_IP` | IPv4 address of the computer running Receiver |
| `UDC_NAME` | Raspberry Pi USB device controller name |
| `UDC_DRIVER` | Corresponding USB gadget driver |
| `VID` | Mouse vendor ID |
| `PID` | Mouse product ID |
| `--enable_injection` | Enables network mouse control |
| `--debug_level` | Controls diagnostic output |

Wait for the target computer to recognize the connected mouse, then move the physical mouse once to initialize the report layout.

Confirm that physical mouse movement works before enabling additional mouse assistance.

## Connecting to Receiver

Once USB Proxy UDP is running, Receiver can discover the Raspberry Pi automatically.

1. Launch [Receiver](https://github.com/tyoueenn2/Receiver).
2. Open **Setup**.
3. Navigate to **Mouse output**.
4. Select **Raspberry Pi**.
5. Click **Find Raspberry Pi**.
6. Select the detected device.
7. Start a session with mouse control disabled.
8. Verify the device connection and readiness.

If automatic discovery is unavailable, enter the Raspberry Pi's IPv4 address manually.

Discovery can succeed before the physical mouse has finished initializing. Always verify device readiness before enabling mouse assistance.

## Network configuration

USB Proxy UDP communicates over UDP using the Raspberry Pi's local network interface.

### Default settings

| Setting | Default |
|---|---|
| Transport protocol | UDP |
| Network port | `12345` |
| Bind address | `0.0.0.0` |
| Controller timeout | 250 ms |
| Active controllers | 1 |

### Environment variables

| Variable | Description |
|---|---|
| `USB_PROXY_BIND` | Restricts the local IPv4 address used by the UDP server |
| `USB_PROXY_PEER` | Restricts accepted traffic to a specified controller IPv4 address |

> [!WARNING]
> UDP communication is unauthenticated. Use USB Proxy UDP only on a trusted private network. Restrict access to the intended controller using `USB_PROXY_PEER` and appropriate firewall rules. Do not expose the UDP port to the internet.

## Safety and reliability

USB Proxy UDP maintains separate states for physical mouse buttons, software-controlled holds, and scheduled clicks.

This allows physical input to remain independent of network-controlled actions.

The application includes several safeguards.

- Automatic release of software-controlled buttons following a controller timeout.
- Cancellation of pending software-controlled actions when the controller connection expires.
- Preservation of physically held mouse buttons.
- Protection against duplicate movement and click commands.
- Controller ownership management.
- USB endpoint readiness monitoring.

### Stopping the proxy

Disable mouse assistance and stop the active Receiver session before shutting down the proxy.

When using a custom controller, send a release-all command and wait for its completion acknowledgment.

Press **Ctrl+C** once in the Raspberry Pi terminal to stop the application.

## Python integration

USB Proxy UDP includes a Python client for custom applications, accessibility projects, and hardware testing.

Copy [client.py](client.py) to your controller computer and import the `MouseProxy` class.

```python
from client import MouseProxy

with MouseProxy("192.168.1.50") as mouse:
    print(mouse.state())
```

Replace `192.168.1.50` with the Raspberry Pi's IPv4 address.

The Python client supports mouse movement, button control, scheduled clicks, and device state queries.

See the [Python client and UDP documentation](USAGE.md) for additional examples and controller requirements.

## Troubleshooting

| Problem | Suggested solution |
|---|---|
| `/dev/raw-gadget` is missing | Verify kernel support and load the Raw Gadget module. |
| No USB device controller is listed | Check the `dwc2` configuration and reboot the Raspberry Pi. |
| Mouse is not detected | Verify the USB connection and check the device IDs using `lsusb`. |
| Target computer does not recognize the mouse | Check the USB-C data cable, available power, and controller settings. |
| Receiver cannot discover the Raspberry Pi | Verify network connectivity, firewall settings, and `USB_PROXY_PEER`. |
| Device reports `not_ready` | Wait for USB enumeration and move the physical mouse once. |
| Controller reports `busy` | Stop other active controllers and allow the ownership timeout to expire. |
| Mouse disconnects unexpectedly | Check power stability, USB cables, and diagnostic output. |

For additional troubleshooting and hardware validation procedures, see the [deployment guide](DEPLOYMENT.md).

## Companion applications

| Project | Description |
|---|---|
| [Receiver](https://github.com/tyoueenn2/Receiver) | AI-powered object detection, tracking, and accessibility assistance |
| [FrameSender](https://github.com/tyoueenn2/Sender) | Windows desktop capture and network video streaming |
| [USB Proxy UDP](https://github.com/tyoueenn2/usb-proxy-udp) | Raspberry Pi-based USB mouse proxy |

## Documentation

| Guide | Description |
|---|---|
| [Deployment Guide](DEPLOYMENT.md) | Raspberry Pi configuration, installation, and operation |
| [UDP and Python API](USAGE.md) | Network commands, packet formats, and Python integration |
| [Enumeration and Replay](ENUMERATION.md) | USB recording, replay, and device compatibility |
| [Python Client](client.py) | Reference Python implementation |
| [Receiver Integration](https://github.com/tyoueenn2/Receiver/blob/main/docs/technical/PI_COMPATIBILITY.md) | Compatibility with Receiver |
| [Automated Tests](https://github.com/tyoueenn2/usb-proxy-udp/actions) | Build and validation results |

## Support

If you encounter a problem, please [open an issue](https://github.com/tyoueenn2/usb-proxy-udp/issues) and include the following information where applicable.

- Raspberry Pi model.
- Operating system and kernel version.
- Mouse manufacturer and model.
- USB vendor and product IDs.
- USB Proxy UDP and Receiver versions.
- Relevant configuration and startup arguments.
- Error messages and diagnostic logs.

Remove sensitive information, device serial numbers, and private network details before submitting logs or configuration files.

## Responsible use

USB Proxy UDP was developed to support accessible mouse control, hardware experimentation, and USB interoperability.

Users are responsible for ensuring that their hardware configurations and use of the software comply with applicable laws and the rules of the applications and platforms they interact with.

## Credits and acknowledgements

USB Proxy UDP builds upon the work of the following open-source projects.

- [AristoChen/usb-proxy](https://github.com/AristoChen/usb-proxy) — Original USB proxy implementation.
- [xairy/raw-gadget](https://github.com/xairy/raw-gadget) — Linux USB Raw Gadget interface and supporting resources.
- [libusb](https://github.com/libusb/libusb) — Userspace USB communication.
- [JsonCpp](https://github.com/open-source-parsers/jsoncpp) — JSON configuration handling.

Special thanks to the original authors and contributors for making their work available to the open-source community.

## License

This project is distributed under the [Apache License 2.0](LICENSE).

---

<div align="center">

**USB Proxy UDP**

[Getting Started](#getting-started) · [Documentation](#documentation) · [Issues](https://github.com/tyoueenn2/usb-proxy-udp/issues)

</div>
