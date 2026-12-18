# USB Proxy UDP

[![Build and tests](https://github.com/tyoueenn2/usb-proxy-udp/actions/workflows/build.yml/badge.svg)](https://github.com/tyoueenn2/usb-proxy-udp/actions/workflows/build.yml)

Use a Raspberry Pi 4 to combine a physical USB mouse with movement and click commands from a LAN controller. The target PC sees a USB HID mouse. The Pi can also record USB enumeration and replay a supported mouse profile without the original device attached.

[Deployment](DEPLOYMENT.md) · [UDP and Python API](USAGE.md) · [Recording and replay](ENUMERATION.md) · [Troubleshooting](DEPLOYMENT.md#troubleshooting)

```text
Physical mouse ── USB host ──┐
                             ├─ Raspberry Pi 4 ── USB-C data ── Target PC
Controller PC ── Ethernet ───┘
```

The controller and target can be the same PC. [Receiver](https://github.com/tyoueenn2/Receiver) can act as the controller, or you can use the included [Python client](client.py).

> [!IMPORTANT]
> UDP control is unauthenticated. Use a trusted LAN and set `USB_PROXY_PEER` to the controller’s IPv4 address. The proxy listens on UDP **12345** when you enable injection.

## Start a live proxy

### 1. Prepare the Pi

Enable `dwc2` device mode and load the Raw Gadget kernel module using the [Pi setup guide](DEPLOYMENT.md#prepare-the-pi). Connect the mouse to a USB host port and the target PC to the Pi’s USB-C port with a data cable. Ensure the Pi has adequate power.

```sh
sudo apt-get install git build-essential libusb-1.0-0-dev libjsoncpp-dev python3 usbutils
git clone https://github.com/tyoueenn2/usb-proxy-udp.git
cd usb-proxy-udp
make -j4
make test
```

### Check configuration

Run ./usb-proxy --help to see the grouped options. Add --check-config to
your normal command to review device filters, UDP mode and enabled JSON files.

    ./usb-proxy --enable_injection --check-config

This checks USB_PROXY_BIND and USB_PROXY_PEER IPv4 values when set, then
exits before opening USB, binding UDP or creating output files. Enabled JSON
files are checked for syntax, duplicate keys and field types. Errors identify
the file and affected rule or setting. Use --enable_customized_config to also
check config.json. Remove --check-config to start the proxy.

Content rules require nonempty patterns. Replacements are applied once per
non-overlapping match. Inserted text is skipped during that pattern’s pass,
so replacing a string with itself cannot stall the proxy.

### 2. Identify the hardware and start forwarding

```sh
ls /dev/raw-gadget
ls /sys/class/udc/
lsusb
```

Use the Pi’s USB device controller name and driver for `UDC_NAME` and `UDC_DRIVER`. Replace `VID` and `PID` with the mouse vendor and product IDs from `lsusb`, and `CONTROLLER_IP` with the controller PC’s IPv4 address. Run from the checkout so the proxy can load [injection.json](injection.json).

```sh
sudo env USB_PROXY_PEER=CONTROLLER_IP ./usb-proxy \
  --device=UDC_NAME --driver=UDC_DRIVER \
  --vendor_id=VID --product_id=PID \
  --enable_injection --debug_level=0
```

### 3. Verify the connection

Wait for the target to recognize the mouse, then move it once. Confirm that the pointer moves on the target PC. The proxy needs a supported HID descriptor and a matching physical report before it accepts movement commands.

- **Receiver** — Stop the session and choose **Setup → Mouse output → Find Raspberry Pi**. Discovery can succeed while USB is still initializing.
- **Python** — Run this read-only check on the controller, replacing `PI_ETHERNET_IP` with the Pi’s address. A ready proxy replies with `state` followed by button masks and axis limits.

```python
import socket

with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
    sock.settimeout(2)
    sock.connect(("PI_ETHERNET_IP", 12345))
    sock.send(b"+state")
    print(sock.recv(1024).decode("ascii"))
```

If the proxy reports `not_ready`, check enumeration and physical input. For timeouts, check the peer address and firewall. See [troubleshooting](DEPLOYMENT.md#troubleshooting).

## Choose an operating mode

| Mode | Command | Physical mouse |
|---|---|---|
| Live proxy | `usb-proxy --enable_injection` | Required |
| Enumeration recording | `usb-proxy --record_usb=mouse.jsonl` | Required while recording |
| Standalone replay | `usb-replay mouse.jsonl UDC_NAME UDC_DRIVER` | Not required after capture |

The table shows the mode flags. See [recording and replay](ENUMERATION.md) for complete commands and profile requirements.

## How input is combined

Physical buttons, persistent injected holds and scheduled clicks each have their own button mask. The Pi combines them with a bitwise OR, so a synthetic release cannot cancel a physical hold.

The USB writer preserves physical report order and button edges. It can combine compatible movement corrections. The Pi schedules clicks locally and tracks actual displacement for ordered move, click and return operations. It also supports paced outward movement for Receiver’s offline Flick Aim and Silent Aim modes.

Keep one UDP socket open per controller. The watchdog expires after 250 ms without qualifying traffic. While holding a button, send a movement snapshot at least every 100 ms, even if movement is zero. [State queries do not renew ownership](USAGE.md#start-and-connect).

## Protocols

| Protocol | Purpose |
|---|---|
| `UPQ1` / `UPI1` | Discovery and capabilities |
| `UPM1` / `UPR1` | Ordered movement requests and responses |
| `UPX1` | Stable 16-byte movement packet with wheel, pan, and the complete persistent injected-button mask |
| `UPC1` / `UPA1` | Versioned, idempotent click scheduling and acknowledgments with accepted and completed counts |
| `UPS3` / `UPT3` | Primary request/telemetry pair, including queue, writer, scheduler, and physical-only motion state |
| `UPS2` / `UPT2` | Canonical compatibility telemetry format |
| ASCII | Movement, buttons, clicks, release-all, and state commands, including a MAKCU-style subset |

Exact layouts, status codes, limits, retry behavior, and Python examples are in [USAGE.md](USAGE.md). Existing `UPX1` packets and ASCII commands remain supported.

## Hardware support and limits

- Live translation supports standard relative HID mouse layouts, boot protocol, packed 1–16-bit axes, and up to eight declared buttons.
- Replay supports one HID-only configuration, alternate setting zero, and one interrupt IN endpoint per supported mouse interface.
- Replay does not emulate Logitech HID++, feature reports, firmware operations, keyboard input, or proprietary output effects. Use live mode when the host requires these behaviors.
- Simulated 10, 25, and 50 clicks-per-second tests verify scheduler logic only. A supported physical rate must be measured on a Raspberry Pi 4 with the actual USB hardware and target PC.

[Automated checks](https://github.com/tyoueenn2/usb-proxy-udp/actions/workflows/build.yml) cover GCC and Clang builds, transaction handling, UDP, the Python client and sanitizer tests.

Based on [AristoChen/usb-proxy](https://github.com/AristoChen/usb-proxy) and [xairy/raw-gadget](https://github.com/xairy/raw-gadget). The [original license](LICENSE) is retained.
