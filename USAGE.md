# UDP mouse control

## Start and connect

Build and start the Pi proxy as shown in [DEPLOYMENT.md](DEPLOYMENT.md). UDP listens on port **12345** only with `--enable_injection`. `USB_PROXY_BIND` selects the local IPv4 address (default `0.0.0.0`). `USB_PROXY_PEER` optionally restricts control to one source IPv4 address. The protocol is unauthenticated; use it only on a trusted LAN.

Move the physical mouse once after enumeration. `+state` returns `not_ready` until a supported descriptor and matching physical report have been observed. Unsupported physical reports continue through the proxy without modification.

One controller owns the endpoint for 250 ms, identified only by source IP and UDP source port. Keep one socket open. Valid UPX1 traffic, accepted UPC1 commands, and exact UPC1 retries from that endpoint renew the lease. A changed client session on the same UDP endpoint does not create a second owner. Other endpoints receive `busy`; telemetry and state queries do not acquire or renew ownership.

The proxy keeps three independent button masks:

```text
final_buttons = physical_buttons | persistent_injected_buttons | scheduled_click_buttons
```

Only real HID reports update `physical_buttons`. `UPX1` and ASCII button commands update `persistent_injected_buttons`. The Pi click scheduler alone updates `scheduled_click_buttons`. Clearing either synthetic mask therefore cannot release a button that the physical mouse still holds.

## Python client

Copy [client.py](client.py) to the controller. It uses only the Python standard library.

```python
from client import MouseProxy

with MouseProxy('192.168.1.20') as mouse:
    mouse.move(12, -6)
    mouse.button(1, True)       # persistent injected hold
    mouse.move(8, 0)
    mouse.button(1, False)

    result = mouse.schedule_clicks(
        button=1,
        count=25,
        press_ms=8,
        interval_ms=12,        # v2: release completion to next press
        protocol_version=2,
        timeout=2.0,
    )
    print(result['accepted_clicks'], result['completed_clicks'])
```

`dx` and `dy` are signed relative HID counts. They are not absolute positions or guaranteed pixels. Apply sensitivity and acceleration calibration on the controller PC. Video capture, YOLO, and CUDA processing are outside this repository.

`schedule_clicks()` retries one immutable request with the same IDs and waits for completion by default. Those retries also renew the 250 ms lease. If `wait_complete=False` is used for a sequence longer than 250 ms, the caller must send accepted commands or same-ID retries frequently enough to keep the lease alive.

## UPX1 movement and persistent holds

`UPX1` remains the original 16-byte datagram in network byte order:

| Offset | Bytes | Field |
|---:|---:|---|
| 0 | 4 | ASCII `UPX1` |
| 4 | 4 | Unsigned sequence number |
| 8 | 2 | Signed relative X |
| 10 | 2 | Signed relative Y |
| 12 | 1 | Signed wheel |
| 13 | 1 | Signed horizontal pan |
| 14 | 1 | Complete persistent injected button mask |
| 15 | 1 | Reserved; must be zero |

Python encoding:

```python
struct.pack('!4sIhhbbBB', b'UPX1', sequence, dx, dy, wheel, pan, buttons, 0)
```

The button byte is a complete persistent synthetic-hold snapshot. It never owns the Pi scheduler's temporary click state. A new `UPX1` snapshot can change a persistent hold while a scheduled click is active, but cannot cancel that click's press or release edge.

Sequence numbers advance modulo 2^32. The Pi keeps the highest accepted sequence separately for each source IPv4 address and UDP source port. Duplicate, older, and exactly half-range-ambiguous packets are ignored both during and after the 250 ms ownership lease. Watchdog cleanup, ReleaseAll, layout changes, and writer failures do not erase this movement replay history.

Replay history holds at most 256 peers in least-recently-accepted order. An entry expires 10 minutes after that peer's last accepted `UPX1`; admitting a 257th peer evicts the least recently accepted entry. Only a successfully accepted packet creates or refreshes an entry. Stale, malformed, unsupported, and failed-to-enqueue packets do not alter replay history. A Receiver restart using a new source port establishes an independent baseline, so its first valid packet may use any sequence. Reuse of the same source IP and port within retention continues the prior sequence space and must send a sequence that is newer under modulo-2^32 ordering. If a restarted Receiver cannot continue that sequence, it must use a new source port or wait for retention to expire.

This protection exists only within the current Pi server process and retained peer entry. After server restart, 10-minute expiry, or LRU eviction, the first valid packet for that endpoint establishes a new baseline. A delayed packet sent from a different source port is indistinguishable from a legitimate restarted Receiver. `UPX1` also has no session or ordering relationship with `UPC1`, so ReleaseAll alone cannot prove that a later-arriving, sequence-newer `UPX1` was created earlier. Send a newer zero-button snapshot after ReleaseAll; while its peer entry remains retained, preceding delayed movement and button snapshots are then stale. Successful `UPX1` packets have no acknowledgment, and stale or invalid packets remain silent for compatibility.

Only consecutive, unsent `UPX1` movement-only reports with an identical persistent button snapshot may replace earlier movement. This is a newest-correction policy: successful UDP transmission does not guarantee that every movement packet reaches USB. The proxy never coalesces or moves a report across:

- a persistent button transition;
- a scheduled click press or release;
- wheel or pan input;
- an ASCII command; or
- a physical HID report.

Movement older than 25 ms since it entered the Pi queue is zeroed before USB submission, while its button snapshots are still applied. This expiry does not measure network age and cannot cancel a report already submitted to Raw Gadget.

## UPC1 reliable click requests

`UPC1` is a 40-byte request in network byte order. All reserved fields must be zero.

| Offset | Bytes | Field |
|---:|---:|---|
| 0 | 4 | ASCII `UPC1` |
| 4 | 1 | Protocol version: `1` or `2` |
| 5 | 1 | Operation: `1` schedule, `2` release all |
| 6 | 1 | HID button usage 1–8; zero for release all |
| 7 | 1 | Reserved |
| 8 | 8 | Nonzero client session ID |
| 16 | 8 | Nonzero, monotonically increasing command ID |
| 24 | 4 | Click count |
| 28 | 4 | Press duration in microseconds |
| 32 | 4 | v1 press-to-press interval; v2 release-completion-to-next-press gap, in microseconds |
| 36 | 4 | Reserved |

Python encoding:

```python
struct.pack('!4sBBBBQQIIII', b'UPC1', 1, operation, button, 0,
            session_id, command_id, count, press_us, interval_us, 0)
```

Use version byte `2` for release-gap timing. The Python helper selects it with `protocol_version=2`.

For operation 1 in both versions, count must be 1–10,000 and the button must exist in the selected HID report. Press duration must be at least the endpoint's advertised polling interval and no more than 5 seconds. Timing starts only after successful USB-writer completion of the press report, and a click completes only after successful writer completion of its release.

Version 1 is unchanged: the interval is press-to-press, must be at least `press_us + poll_interval_us`, and may not exceed 60 seconds. Version 2 treats the interval as a gap after successful release completion. Its range is 0 through 60 seconds. A zero v2 gap can queue the next press only after the previous release has completed, so writer ordering and destination polling still separate the edges.

The Pi executes one click sequence at a time and keeps up to 64 accepted sequences. Genuine physical reports remain in their ordered 32-report FIFO. Synthetic work uses a separate eight-item overlay queue, and completion/failure feedback uses a bounded 32-event queue. If bounded capacity is unavailable, the command receives `queue_full`; accepted click edges are not silently discarded.

If the requested button is physically held or persistently injected before admission, the request is rejected with `button_active`, `accepted=0`, and `completed=0`. If the conflict appears after admission, the accepted command terminates with `button_active` while retaining its original accepted count and the number of press/release pairs already completed. Completed counts include only pairs whose reports both completed in the USB writer.

Operation 2 is release all. Button, count, and both timing fields must be zero. It clears persistent holds, cancels queued or active click sequences, invalidates stale synthetic reports, and creates a pending final merged-release obligation. Physical holds remain in that report. Temporary loss of a usable report template, endpoint replacement, a layout-generation change, watchdog activity, or a writer failure leaves the accepted ReleaseAll pending. It becomes `completed` only after the full release report succeeds in the USB writer.

An exact retry of a pending ReleaseAll returns `duplicate`; an exact retry after completion returns the cached `completed` result. A higher command ID in the same session may replace the pending ReleaseAll. The old command then becomes terminal `cancelled`, and delayed packets for that old ID replay `cancelled` rather than creating another release. A new session from the current owner can also replace the fence. Lower uncached IDs remain stale.

## UPA1 acknowledgments

Every valid or recognizable `UPC1` request receives a 48-byte `UPA1` response:

| Offset | Bytes | Field |
|---:|---:|---|
| 0 | 4 | ASCII `UPA1` |
| 4 | 1 | Same supported protocol version as the request: `1` or `2` |
| 5 | 1 | Status code |
| 6 | 1 | Button usage |
| 7 | 1 | Reserved |
| 8 | 8 | Client session ID |
| 16 | 8 | Command ID |
| 24 | 4 | Accepted click count for this command |
| 28 | 4 | Completed click count for this command |
| 32 | 8 | Pi server epoch |
| 40 | 2 | Current scheduler queue depth |
| 42 | 2 | Reserved |
| 44 | 4 | Reserved |

| Code | Name | Meaning |
|---:|---|---|
| 1 | `accepted` | Command admitted and stored as one operation |
| 2 | `duplicate` | Same accepted command is still active or queued |
| 3 | `completed` | Every accepted click release, or the ReleaseAll report, completed in the USB writer |
| 4 | `busy` | Another source IP/UDP-port endpoint owns the lease |
| 5 | `queue_full` | A bounded scheduler, cache, session, or report queue cannot accept work |
| 6 | `unsupported_button` | Usage is outside 1–8 or absent from the HID descriptor |
| 7 | `invalid` | Version, reserved bytes, operation, count, or timing is invalid |
| 8 | `cancelled` | Accepted work was stopped by release, timeout, reset, failure, or shutdown |
| 9 | `button_active` | A physical or persistent hold prevents a host-visible click |
| 10 | `not_ready` | No supported mouse report layout is active |
| 11 | `stale_command` | Command ID is not greater than the retained session high-water mark and is no longer cached |

Generate a random nonzero session ID when the client starts and increase its command ID for every new request. Retransmit the exact request after an ACK loss. Reusing a retained `(session ID, command ID)` with a different version, operation, button, count, or timing payload returns `invalid` without changing the original command. Exact active and recent results are cached in up to 256 command records.

The session tracker keeps 32 active session high-water marks. When a new Receiver session arrives, the least-recently-used session with no nonterminal command is retired; its high-water mark remains in a bounded 256-entry tombstone set for 10 minutes. A safety ReleaseAll may retire the least-recently-used active entry even when every slot owns pending work, because the release cancels that work. Within retained cache/high-water state, a retry cannot schedule twice. After a retired tombstone expires or is evicted by more than 256 newer retired sessions, an old datagram is outside the replay-protection window and must be treated as unsafe by the network/controller. Use random session IDs, keep delayed traffic below this window, and use `USB_PROXY_PEER` on a trusted LAN.

`queue_full` is transient: it creates no cache record and does not advance the session high-water mark, so the same exact ID may be retried later. An accepted ReleaseAll does advance the high-water mark; delayed lower Schedule IDs then return `stale_command` rather than recreating cancelled work.

The Pi generates a random nonzero epoch whenever its UDP server starts. Cache, high-water, and tombstone state do not cross a restart. After observing a different epoch, create a new random session ID and reconcile application state before issuing new clicks.

The result levels have distinct meanings:

- **Submitted locally:** the client sent a UDP datagram; this does not prove Pi acceptance.
- **Accepted by Pi:** an `accepted` or active `duplicate` response proves the command is stored idempotently in the current retained server state.
- **Completed by USB writer:** `completed` proves the required release write returned its full report length.
- **Observed by the destination USB stack:** software simulation and a successful local writer call do not prove this; verify it with the actual Pi, Raw Gadget endpoint, and target host.

## Watchdog, reset, and shutdown

After 250 ms without valid UPX1 traffic, an accepted controller command, or an exact same-ID retry, the proxy releases ownership, cancels click work, clears the desired synthetic masks, invalidates queued synthetic reports, and keeps a final merged release pending until an endpoint can accept it. Movement replay history remains independent and retained as described above. The same synthetic cleanup runs for endpoint/layout generation changes, USB writer errors, release all, and shutdown. Physical state is read only from physical HID reports and is preserved while the physical endpoint remains present. A successful physical report that was queued or submitted before a synthetic reset still updates ordered host-visible physical completion state; a failed physical write does not.

UPT3 applied masks change only after a full successful USB write. UPT2 intentionally has no synthetic-mask fields. If a layout change temporarily removes the usable report template, the release remains pending and is merged after the next matching physical report establishes the new layout. This avoids reporting a release as applied while no endpoint could receive it.

## Poll-aware HID mixing

The physical reader puts every received report into a bounded ordered FIFO and backpressures at 32 reports. It never intentionally coalesces physical reports. The mixer copies each physical report, including its report ID and unknown/vendor bytes, and changes only fields identified by the active HID layout.

The next eligible synthetic movement, wheel, pan, or button state is fused into the oldest compatible physical report when all sums fit their native HID ranges. If any movement component would overflow, the physical movement is sent unchanged and synthetic movement stays pending. A button transition or release in the same item can still be applied while that movement waits. Synthetic state is committed only after the USB writer returns the full report length.

When no compatible physical report is ready, the mixer creates a standalone report from the last successful physical template. If physical input is queued, standalone synthetic output has a burst limit of one and receives at most one of every four successful output opportunities. A physical queue depth of two or more always sends physical next. Fusion does not consume this standalone budget.

The endpoint polling period comes from the forwarded descriptor: high speed uses `125 µs << (bInterval - 1)` and full/low speed uses `bInterval × 1000 µs`. Raw Gadget and destination host polling remain authoritative. Under a responsive endpoint and sustainable simulated load, the policy target is p99 physical FIFO residence within two polling periods. An unresponsive endpoint or source rate above destination capacity causes visible queue growth/backpressure and can exceed the target; the software does not claim losslessness outside sustainable load.

## Telemetry subscriptions

Use `UPS3`/`UPT3` as the primary telemetry protocol. The canonical `UPS2`/`UPT2` format is the compatibility fallback used by the audited Receiver parser; `UPS1`/`UPT1` also remains unchanged. A subscription is a 24-byte packet:

| Offset | Bytes | `UPS1` / `UPS2` / `UPS3` field |
|---:|---:|---|
| 0 | 4 | ASCII `UPS1`, `UPS2`, or `UPS3` |
| 4 | 4 | Reserved; must be zero |
| 8 | 8 | Nonzero receiver session ID |
| 16 | 8 | Increasing nonzero subscription token |

Refresh a subscription within 100 ms. Changed telemetry is sent immediately and unchanged telemetry is refreshed at up to 100 Hz.

`UPT1` remains 56 bytes:

| Offset | Bytes | Field |
|---:|---:|---|
| 0 | 4 | ASCII `UPT1` |
| 4 | 1 | Ready flag |
| 5 | 1 | Physical button mask only |
| 6 | 2 | Reserved |
| 8 | 8 | Receiver session ID |
| 16 | 8 | Pi server epoch |
| 24 | 8 | Subscription token |
| 32 | 4 | Telemetry sequence |
| 36 | 4 | Signed X minimum |
| 40 | 4 | Signed X maximum |
| 44 | 4 | Signed Y minimum |
| 48 | 4 | Signed Y maximum |
| 52 | 4 | Reserved |

`UPT2` is exactly 80 bytes. Its first 56 bytes are UPT1-compatible, including zero reserved fields:

| Offset | Bytes | Field |
|---:|---:|---|
| 0 | 4 | ASCII `UPT2` |
| 4 | 1 | Ready flag |
| 5 | 1 | Physical button mask only |
| 6 | 2 | Reserved, zero |
| 8 | 8 | Receiver session ID |
| 16 | 8 | Pi server epoch |
| 24 | 8 | Subscription token |
| 32 | 4 | Telemetry sequence |
| 36 | 16 | Signed X/Y minimum and maximum |
| 52 | 4 | Reserved, zero |
| 56 | 8 | Mouse endpoint/layout generation |
| 64 | 8 | Pi monotonic sample time in nanoseconds |
| 72 | 2 | Last physical X delta, signed |
| 74 | 2 | Last physical Y delta, signed |
| 76 | 4 | Microseconds since last nonzero physical motion, saturated; `0xffffffff` if none |

Physical direction and physical button fields come only from real HID reports. Injected movement and synthetic button masks never contaminate those fields.

`UPT3` is exactly 128 bytes and extends telemetry without changing UPT1 or the public 80-byte UPT2:

| Offset | Bytes | Field |
|---:|---:|---|
| 0 | 4 | ASCII `UPT3` |
| 4 | 1 | Ready flag |
| 5 | 1 | Physical button mask only |
| 6 | 1 | Applied persistent injected mask |
| 7 | 1 | Applied scheduled-click mask |
| 8 | 8 | Receiver session ID |
| 16 | 8 | Pi server epoch shared with UPA1 |
| 24 | 8 | Echoed subscription token |
| 32 | 4 | Telemetry sequence modulo 2^32 |
| 36 | 4 | Native X minimum, signed |
| 40 | 4 | Native X maximum, signed |
| 44 | 4 | Native Y minimum, signed |
| 48 | 4 | Native Y maximum, signed |
| 52 | 4 | Destination endpoint polling interval in microseconds |
| 56 | 8 | Mouse endpoint/layout generation |
| 64 | 8 | Pi monotonic snapshot time in nanoseconds |
| 72 | 8 | Cumulative physical X counts, signed |
| 80 | 8 | Cumulative physical Y counts, signed |
| 88 | 4 | Microseconds since last nonzero physical motion, saturated; `0xffffffff` if none |
| 92 | 4 | Total accepted clicks this epoch, saturated |
| 96 | 4 | Total completed clicks this epoch, saturated |
| 100 | 2 | Active click-sequence count |
| 102 | 2 | Queued click-sequence count |
| 104 | 4 | Matching physical reports received, saturated |
| 108 | 4 | Matching physical reports successfully submitted, saturated |
| 112 | 2 | Physical endpoint/output FIFO depth, saturated |
| 114 | 2 | Pending synthetic-item depth, saturated |
| 116 | 4 | Superseded synthetic movement count, saturated |
| 120 | 4 | USB writer failure count, saturated |
| 124 | 4 | Reserved, zero |

The physical mask, UPT2 deltas, UPT3 cumulative counts, and physical report counters are captured before UDP overlays are applied. A fused output increments the successfully submitted physical count once. The UDP thread takes snapshots and sends telemetry; the USB writer performs no network I/O.

## ASCII compatibility

Existing ASCII and MAKCU-inspired spellings remain available:

| Command | Meaning |
|---|---|
| `+move X Y` | Ordered relative movement |
| `+wheel N` | Vertical wheel |
| `+pan N` | Horizontal pan |
| `+mousedown [B]` | Set one persistent injected hold |
| `+mouseup [B]` | Clear one persistent injected hold |
| `+click [B]` | Schedule one 10 ms click on the Pi |
| `+release` | Cancel click work and release all synthetic holds |
| `+state` | Query applied physical/synthetic state and axis limits |

Button numbers are HID usages 1–8, usually left, right, middle, side 1, and side 2. `+state` keeps its existing format; its synthetic field is the union of persistent and scheduled masks:

```text
state PHYSICAL_MASK SYNTHETIC_MASK COMBINED_MASK X_MIN X_MAX Y_MIN Y_MAX
```

MAKCU-inspired aliases include `km.move(10,-5)`, `km.wheel(1)`, `km.left(1)`, `km.right(0)`, `km.click(1)`, and `km.release()`. This is a command-spelling subset, not MAKCU framing or complete API compatibility.

The 10, 25, and 50 clicks-per-second checks in `make test` use a simulated USB writer. They verify scheduler ordering and accepted edge accounting, not Raspberry Pi hardware throughput. No physical click rate is claimed until it is measured on a Raspberry Pi 4 with an actual USB host and Raw Gadget endpoint.

## Raspberry Pi 4 hardware validation

Run this procedure for each physical mouse or wireless-receiver mode before calling it supported:

1. Record `lsusb` and `lsusb -v -d VID:PID` for the exact device. Start the live proxy with those IDs, the actual name from `/sys/class/udc/`, and `USB_PROXY_PEER` restricted to the Receiver PC. Confirm the target PC reports the captured VID/PID and a HID mouse. Do not assume a universal Logitech receiver ID.
2. Move and click every physical button with UDP idle. Confirm press and release on the target, including a queued physical right-button release immediately followed by `+release` and by a 250 ms controller timeout. No button may reappear or remain stuck. Repeat the delayed-UPX1 reproduction with a held sequence 2, ReleaseAll, zero-button sequences 3–5, a 300 ms timeout, and delayed delivery of sequence 2; the old hold must not reappear. Repeat with a delayed movement-only packet behind a newer snapshot; its movement must not be written after timeout.
3. Hold each physical button while applying and releasing a different UPX1 persistent hold. Repeat with both sources using the same button. The target must keep the button down until both contributing masks are released.
4. Run single and multi-click UPC1 v2 commands at a conservative rate. Capture `accepted` and `completed` separately. Introduce a physical hold before admission and midway through a sequence; verify zero-count and partial-progress `button_active` responses respectively.
5. Add sustained physical motion while sending newest-correction movement and scheduled clicks. Monitor UPT3 physical received/submitted counts, output depth, synthetic depth, superseded movement, writer failures, and direction fields. Verify click edges remain ordered and physical traffic remains responsive under congestion.
6. Accept a ReleaseAll, then temporarily disconnect/reconnect or reconfigure the target USB link before its completion. Retry the same ID until it reports `completed`; repeat with an induced writer failure and with a higher-ID replacement release.
7. Restart Receiver more than 32 times without restarting the Pi server. Each new random session must still schedule and release. Send delayed lower IDs from retired sessions during the 10-minute retention window and confirm `stale_command`; retry a terminal exact request from a new UDP source port after the 250 ms ownership lease expires.
8. Before stopping the proxy, send ReleaseAll and wait for `completed`, then stop it with one Ctrl+C. Reconnect the physical receiver and target cable, repeat enumeration, and confirm neutral synthetic state. Exercise target suspend/resume and Pi reboot separately.

Record the Pi kernel, Raw Gadget revision, mouse/receiver firmware and mode, USB descriptor capture, endpoint interval, target OS, packet-loss setup, and USB observation method with the results. A successful local writer return is not proof that the target observed an edge; use target-side event logging or USB capture for that distinction.

## Ordered move, action, and return

The updated proxy accepts one indivisible synthetic operation that moves out,
settles, optionally clicks, and returns the synthetic counts actually written.
Pixel coordinates must be calibrated and converted by Receiver or the controller.
Existing UPX1 newest-correction packets must not be used for its individual stages.

```python
from client import MouseProxy

with MouseProxy('192.168.1.20') as mouse:
    print(mouse.capabilities())
    result = mouse.move_action_return(300, -120, button=1,
                                     settle_ms=2, press_ms=10, return_ms=0)
    print(result['status'], result['remaining'], result['uncertain'])
    # Movement-only probe, no click:
    mouse.move_action_return(20, 0, button=0)
```

`on_midpoint=callback` requests a bounded wait at the intermediate position. Use
external cursor/image feedback in the callback and return False to skip the click
and request the return. Callback exceptions also cancel and return before being
re-raised. Finish callbacks in less than one second. Retries keep one command ID
and immutable payload; a lost completion acknowledgment cannot repeat the click.

`completed` proves full successful USB-writer completion of all stages. The target
computer still receives the movements. Application input timing and display
refresh determine whether the action is consumed at the intermediate position or
looks stationary. Actual landing/return precision requires position/image feedback.

### Capability negotiation

Send 24 bytes `UPQ1 | version:u8=1 | feature:u8 | reserved:2=0 | session:u64 | token:u64`.
Both IDs must be nonzero. The 80-byte `UPI1` reply has version at 4, ready at 5,
supported-button mask at 6, acknowledged feature at 7, echoed session/token at 8/16, server epoch at
24, endpoint generation at 32, polling microseconds at 40, signed X min/max and Y
min/max at 44/48/52/56, zero at 60, stable HID-layout fingerprint at 64, maximum
segments per direction (32) at 72, and zero at 76. Multibyte fields use network
byte order. This query does not acquire controller ownership.

Feature values are 0 for legacy transactions, 1 for timed flicks, 2 for
timed flicks with pixel steps, and 3 for guidance and hold. The Proxy echoes a supported feature in its
reply. Older proxies ignore queries for features they lack. A controller can
probe lower feature values using separate tokens to detect compatible support.

### UPM1 request

| Offset | Bytes | Field |
| --- | --- | --- |
| 0 | 4 | ASCII `UPM1` |
| 4 | 1 | Version 1, or 2 with explicit pixel steps |
| 5 | 1 | Operation: execute 1, continue 2, cancel 3, query 4 |
| 6 | 1 | Flags: bit 0 requests midpoint wait, bit 1 selects a timed flick |
| 7 | 1 | Button usage 1–8, or 0 for movement only |
| 8 | 8 | Nonzero client session |
| 16 | 8 | Nonzero monotonically increasing command ID |
| 24 | 8 | Expected server epoch |
| 32 | 8 | Expected endpoint generation |
| 40 | 4 | Signed relative X counts, -32767 through 32767 |
| 44 | 4 | Signed relative Y counts, -32767 through 32767 |
| 48 | 4 | Settle time after outward writer completion, microseconds |
| 52 | 4 | Press duration after press writer completion, microseconds |
| 56 | 4 | Delay after release before return, microseconds |
| 60 | 4 | Whole execution budget, 1000–5000000 microseconds |
| 64 | 4 | Midpoint wait limit, up to 2000000 microseconds |
| 68 | 4 | Timed flick outward duration in microseconds, 0–200000 |
| 72 | 8 | Timed flick latest admission time, nanoseconds on the Proxy monotonic clock |
| 80 | 4 | Version 2 only. Nonzero outward stride as a fraction of the whole path, scaled by 4294967295 |

Settle, press and return delay are each limited to one second. A click press must
span at least one endpoint polling interval. Midpoint requests need a positive
wait limit. Continue/cancel/query must resend every immutable field of the original
request, changing only operation. Continue is effective only while waiting;
repeated controls never initiate another click. An expired midpoint wait skips
the click and attempts the return. The total budget still applies during waits.

With bit 1 clear, bytes 68–79 remain zero and all legacy behavior applies. A timed
flick with button 0 completes at the target and uses neither midpoint wait nor a
return stage. Button 1 selects the same outward path followed by one left-button
click and an inverse of the written outward counts. It supports the existing
settle, midpoint verification, hold, and return delay stages. Other button usages
are invalid with bit 1 set. A nonzero duration paces the outward path across up to
32 integer HID steps. The first report is eligible immediately and the last
paced step is due one duration after the first writer completion. Short paths
that fit in one count use one report. A zero duration uses normal HID splitting.
Writer backpressure can extend any path, bounded by the transaction budget.

After negotiating feature 2, send an 84-byte request with version 2 and the
timed flick flag to choose an explicit outward stride. The controller converts
its requested pixel spacing into a fraction of the calibrated outward path.
The Proxy advances by that fraction until the endpoint, rounding each
cumulative position to HID counts and shortening the last step as needed.
Up to 1024 logical steps are allowed. Each step waits for the preceding write
and is paced at the greater of the endpoint poll interval or the movement
duration divided by the number of gaps. Continue, cancel, query, and retry
packets carry the same version and stride. Version 1 requests remain 80 bytes.

Set the admission deadline from a matching UPT3 snapshot. Add the remaining
capture freshness interval, measured from local telemetry receipt, to the Proxy
snapshot's `snapshot_ns`. A fresh Execute must arrive within 250 ms before that
deadline and no later than the deadline. After admission, the execution budget
applies. Exact retries and controls for an already admitted ID return the same
cached state even after the freshness deadline. A timed Cancel that overtakes an
Execute records a cancelled terminal result for the ID, preventing later
execution after packet reordering.

Admission requires an idle synthetic queue, no persistent holds, a released click
button, matching endpoint/epoch, and adequate segment/time budgets. Other held
physical buttons may remain held for an action; movement-only probes require all
buttons released. Physical motion, wheel/pan, or a button change interrupts the
transaction. Physical reports retain their ordering and priority.

Transactions share controller ownership, cached command IDs and retained session
high-water marks with UPC1. Cross-protocol ID reuse is invalid. ReleaseAll fences
earlier transaction commands. New movement/click commands are rejected/dropped
while a transaction owns synthetic output; zero-button, zero-motion UPX1 heartbeat
packets remain accepted without changing the transaction. Exact retries renew the
250 ms ownership lease, including while waiting for external verification.

### UPR1 reply

The 96-byte reply has version at 4, status at 5, stage at 6, and flags at 7.
Flags indicate uncertain in-flight displacement (1), successful press (2), and
successful release (4). Session, command, epoch and endpoint generation occupy
8/16/24/32. Six signed i32 fields at 40–60 contain outward X/Y, actual return X/Y,
and residual X/Y. Return fields have the sign of the return movement; residual is
outward plus return. Pi monotonic progress time is at 64. Bytes 72–95 are zero.
A completed timed movement-only flick reports its full outward vector as
residual, with zero return counts and no click flags.

Stages are idle 0, outward 1, settle 2, midpoint wait 3, press 4, hold 5, release 6,
return delay 7, return 8, and done 9. Statuses are accepted 1, active 2, completed 3,
busy 4, queue_full 5, invalid 6, not_ready 7, stale 8, button_active 9, interrupted
10, cancelled 11, timeout 12, writer_failed 13, endpoint_changed 14, and range 15.
Only accepted/active are nonterminal. Busy/queue_full reject before admission and
can be retried unchanged. Terminal results are cached under the existing bounded
session/cache retention rules.

Normal Cancel skips an unstarted click, releases any synthetic press, and attempts
a bounded return on the same endpoint for operations with a return stage. A timed
movement-only flick stops at its written position. ReleaseAll, watchdog, physical interruption,
writer failure, layout change and shutdown stop further transaction movement and
leave the existing final-release obligation active. They may report a residual or
uncertain return. Never treat writer completion as observed desktop position or
replay displacement after an endpoint change.

`make test` reports simulated UDP send-to-final-writer latency from the fake HID
writer. The same test verifies zero landing and completed-return count error,
stage ordering, duplicate delivery, delayed admission, reordered cancellation,
overlap rejection, watchdog recovery, and cleanup after a failed release write.

### Live physical movement history

An active UPT3 subscriber can request the most recent 164 complete 1 ms
intervals of physical XY input for live movement assistance. The proxy keeps
the window in memory and clears it when the endpoint layout changes. The
endpoint must support a polling interval of 1 ms or faster. Genuine physical
reports are summed within each interval, and quiet intervals carry zero.

The 24-byte request preserves the usual subscription session and token fields.
Bytes 0–7 are `UPS3HIS1`. Older proxy versions ignore the nonzero reserved
field. The reply starts with `UPH1` and four reserved zero bytes, followed by the
session, token, server epoch, endpoint generation, and monotonic end time in
milliseconds as five unsigned big-endian 64-bit values. The payload contains
164 oldest-first pairs of signed big-endian 16-bit XY counts. The interval
containing the end time is still open and excluded. A history query has no
effect on the controller lease or telemetry renewal.

### Live movement steering

`UPJ1` sets a short-lived direction for physical XY reports. Only the active
UPT3 subscriber may send it. The proxy verifies the server epoch and endpoint
generation, and rejects replayed sequence tokens. A steering update renews
the controller lease only when the proxy can use it.

The 64-byte network-order packet starts with `UPJ1`, a 16-bit angle in
hundredths of a degree, an 8-bit mode, and one reserved zero byte. It then carries six
unsigned 64-bit values in order: session, sequence token, epoch, generation,
history end time in monotonic milliseconds, and expiry time in the same clock.
Four signed 16-bit values encode aim X/Y and desired tangent X/Y as direction
components scaled by 10,000. The permitted angle is 0.50–90.00 degrees. To
cancel, set the mode, angle, both timestamps, and all direction components to zero.

The expiry may be at most 20 ms after the history end time. Receiver selects
the mode from its current detection. Mode 0 checks the original physical
direction before steering each report. The mixer cancels when the hand leaves
the configured angle and passes the out-of-cone report through. Mode 1 redirects
the magnitude of every physical movement along the targetward tangent even if
the physical direction is reversed. Mode 2 holds XY at zero while centered and
requires zero direction components. All modes preserve report count, output
pacing, wheel, and physical buttons. Synthetic output takes priority.

### Guidance and hold

Capability 3 enables `UPG1` for the active UPT3 subscriber. Each 64-byte
packet starts with `UPG1`, version 1, the physical activation mask, and the
approach and effective hold percentages. Six big-endian unsigned 64-bit values
carry the session, sequence token, server epoch, endpoint generation, engagement
ID, and expiry in the Pi's monotonic nanoseconds. The final eight bytes are
signed 16-bit target direction X/Y scaled by 10,000, an unsigned 16-bit
target-cone sine scaled by 1,000, and signed 8-bit idle X/Y counts.

The mixer verifies the current endpoint and accepts at most 30 ms of advice.
Approach is limited to 25%, hold to 40%, and idle steps to two counts per axis.
A fresh update replaces the previous idle step. Physical movement clears it.
Sustained outward hand movement or physical activation release yields locally
for that engagement. A higher engagement ID enables guidance again. In
continuous mode the activation mask is zero. To cancel an update, send a higher
token with the same session, epoch and generation and zero in all other fields
except the magic and version.
