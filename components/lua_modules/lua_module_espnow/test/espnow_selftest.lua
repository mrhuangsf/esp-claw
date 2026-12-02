-- ESP-NOW smoke test.
-- Initialises ESP-NOW, prints the local MAC, sends a broadcast ping, and
-- prints every received frame for a short while.

local espnow = require("espnow")

local ok, err = espnow.init({ ifidx = "sta" })
if not ok then
    ok, err = espnow.init({ ifidx = "ap" })
end
assert(ok, err)

local local_mac = assert(espnow.mac())
print("espnow local MAC", local_mac)

assert(espnow.add_peer("ff:ff:ff:ff:ff:ff"))
espnow.on_recv(function(mac, data)
    print("espnow rx", mac, #data, data)
end)
espnow.on_send(function(mac, delivered)
    print("espnow tx", mac, delivered)
end)

assert(espnow.send("ff:ff:ff:ff:ff:ff", "espnow-ping"))

for i = 1, 20 do
    espnow.process_events(100)
end

local stats = espnow.stats()
print("espnow stats", stats.received, stats.sent_ok, stats.sent_fail, stats.dropped)

espnow.on_recv(nil)
espnow.on_send(nil)
espnow.deinit()
