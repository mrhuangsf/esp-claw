# Lua ESP-NOW

The `espnow` module exposes ESP-NOW peer-to-peer Wi-Fi messaging to Lua. It
uses the Wi-Fi driver already started by the firmware: initialise it only after
Wi-Fi is up, and keep every peer on the same primary channel as the local
interface.

```lua
local espnow = require("espnow")
```

All functions return `true` on success. Functions that can fail return
`nil, error_message` instead. `espnow.init()` must succeed before any other
peer or send call.

## Channel and interface rules

- ESP-NOW is not a separate radio. The local STA and AP interfaces can use
  different MAC addresses, so choose the interface whose peers you want to
  reach (`"sta"` when the device is a Wi-Fi client, `"ap"` when it is the
  access point).
- Every peer must use the same primary channel as the sending interface.
  When the device is an AP, the channel is the AP channel. When it is a STA,
  the channel is the channel of the connected AP.
- One payload is limited to 250 bytes.

## espnow.init([options])

Initialises ESP-NOW and registers the internal receive and send callbacks.
Calling it again while already initialised is a no-op that returns `true`.

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `ifidx` | string or integer | auto | `"sta"` / `0` or `"ap"` / `1`. Auto prefers STA when it is connected, otherwise AP. |
| `channel` | integer | `0` | Force a primary channel from 1 to 14. `0` keeps the current channel. |

```lua
assert(espnow.init({ ifidx = "ap" }))
```

## espnow.deinit()

Unregisters callbacks, removes all peers, and releases the internal event
queue. The receive and send Lua callbacks are also cleared.

## espnow.mac([ifidx])

Returns the local MAC address as `"aa:bb:cc:dd:ee:ff"`. `ifidx` accepts the
same values as `espnow.init()`. Defaults to the interface selected at init.

```lua
local mac = assert(espnow.mac())
print("local MAC", mac)
```

## espnow.add_peer(mac[, options])

Adds or updates a peer. `mac` accepts `"aa:bb:cc:dd:ee:ff"`, 12 hex digits, or
a 6-byte binary Lua string. Adding an existing peer replaces its options.

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `ifidx` | string or integer | init interface | Interface used to reach this peer. |
| `channel` | integer | `0` | Peer channel from 0 to 14. `0` uses the current interface channel. |
| `encrypt` | boolean | `false` | Enable ESP-NOW link-layer encryption. |
| `lmk` | string | none | Required when `encrypt` is `true`; exactly 16 bytes. |

To send to every peer on the channel, add the broadcast address
`"ff:ff:ff:ff:ff:ff"`.

```lua
assert(espnow.add_peer("ff:ff:ff:ff:ff:ff"))
assert(espnow.add_peer("24:0a:c4:01:02:03", { channel = 6 }))
```

## espnow.del_peer(mac)

Removes a peer. Removing a peer that is not present returns `true`.

## espnow.send(mac, payload)

Queues one payload of at most 250 bytes to an added peer. The return value only
means the packet was queued; delivery is reported through `espnow.on_send()`
or `espnow.process_events()`.

```lua
assert(espnow.send("24:0a:c4:01:02:03", '{"cmd":"led","on":true}'))
```

## espnow.on_recv(callback)

Registers `callback(mac, data)` and returns `true`. `mac` is the source MAC as
text, `data` is the received payload as a Lua string. Pass `nil` to remove the
callback. The callback runs only while `espnow.process_events()` or
`espnow.run()` is executing.

## espnow.on_send(callback)

Registers `callback(mac, ok)` and returns `true`. `ok` is `true` when the peer
acknowledged the frame, `false` when the Wi-Fi driver reported a send failure.
Pass `nil` to remove the callback.

## espnow.process_events([timeout_ms[, max_events]])

Polls the internal queue and invokes registered callbacks. Returns the number
of events processed. `timeout_ms` defaults to `0` (do not block) and
`max_events` defaults to 8 (range 1 to 64).

```lua
espnow.on_recv(function(mac, data)
    print("rx", mac, data)
end)

while true do
    espnow.process_events(100)
end
```

## espnow.run([options])

Polls events until the Lua runtime is asked to stop. `options.poll_ms` is the
receive timeout for each iteration, defaults to 200, and must be in 10 to 10000.

```lua
espnow.on_recv(function(mac, data)
    print("rx", mac, #data)
    espnow.send(mac, "pong")
end)

espnow.run({ poll_ms = 200 })
```

## espnow.channel([channel])

With no argument, returns the current primary channel. With an argument from 1
to 14, changes the primary channel first and then returns it. Changing the
channel also moves the Wi-Fi interfaces, so only do it when no AP client or
STA connection is active.

```lua
local channel = assert(espnow.channel())
```

## espnow.stats()

Returns a table with the following fields.

| Field | Description |
| --- | --- |
| `initialized` | Whether ESP-NOW is currently initialised. |
| `ifidx` | `"sta"` or `"ap"` interface selected at init. |
| `channel` | Current primary channel when Wi-Fi is started. |
| `received` | Number of received frames. |
| `sent_ok` | Number of frames acknowledged by a peer. |
| `sent_fail` | Number of frames the driver failed to deliver. |
| `dropped` | Number of events dropped because the event queue was full. |
| `queued` | Number of events waiting in the queue. |

## Resource cleanup

Call `espnow.deinit()` when the script no longer needs ESP-NOW. The Lua module
also unregisters callbacks and deinitialises ESP-NOW when the Lua runtime is
torn down.

## Resident link service

`/system/scripts/espnow_link.lua` is a ready-made resident service. It waits for
Wi-Fi, initialises ESP-NOW on STA (AP fallback), broadcasts a
`claw-hello <mac> up=<s>` heartbeat every 5 seconds, learns every peer that
announces itself, answers `ping` with `pong`, and publishes router trigger
events:

| Event key | Payload |
| --- | --- |
| `espnow.ready` | `mac` |
| `espnow.peer_online` | `mac`, `text` |
| `espnow.peer_offline` | `mac` |
| `espnow.data` | `mac`, `text` (non-heartbeat payloads only) |

The default router rule `startup_run_espnow_link` starts it asynchronously on
`app_claw/startup/boot_completed`. To start it by hand:

```lua
thread.start("/system/scripts/espnow_link.lua", {}, { name = "espnow_link", timeout_ms = 0 })
```

On an already-provisioned device the DATA `router_rules/router_rules.json` is
not reseeded, so add the rule once through the router manager capability.

