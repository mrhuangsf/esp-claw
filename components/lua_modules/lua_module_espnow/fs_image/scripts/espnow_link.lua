-- Resident ESP-NOW link service for ESP-Claw.
--
-- Started at boot by the "startup_run_espnow_link" router rule (async,
-- timeout_ms = 0), or manually:
--   lua --run --path /system/scripts/espnow_link.lua
--
-- What it does:
--   * waits for Wi-Fi, then initializes ESP-NOW on STA (falls back to AP)
--   * broadcasts "<hello_prefix> <mac> up=<seconds>" every heartbeat_ms
--   * learns every peer that announces itself, answers "ping" with "pong"
--   * publishes router trigger events on peer online/offline and on data:
--       espnow.ready / espnow.peer_online / espnow.peer_offline / espnow.data
--
-- Optional args (router rule input.args):
--   hello_prefix, heartbeat_ms, poll_ms, peer_timeout_ms, init_retry_ms,
--   reply_ping

local delay = require("delay")
local espnow = require("espnow")
local event_publisher = require("event_publisher")

local cfg = (type(args) == "table") and args or {}

local SOURCE_CAP = "espnow_link"
local BROADCAST = "ff:ff:ff:ff:ff:ff"
local HELLO_PREFIX = cfg.hello_prefix or "claw-hello"
local HEARTBEAT_MS = cfg.heartbeat_ms or 5000
local POLL_MS = cfg.poll_ms or 500
local PEER_TIMEOUT_MS = cfg.peer_timeout_ms or 15000
local INIT_RETRY_MS = cfg.init_retry_ms or 2000
local REPLY_PING = cfg.reply_ping ~= false

local peers = {}
local my_mac = nil
local started_at = os.time()
local last_hello = 0

local function log(fmt, ...)
    print("[espnow_link] " .. string.format(fmt, ...))
end

local function publish(event_key, payload)
    local ok, err = pcall(event_publisher.publish_trigger, {
        source_cap = SOURCE_CAP,
        event_type = "trigger",
        event_key = event_key,
        payload = payload or {},
    })
    if not ok then
        log("publish %s failed: %s", event_key, tostring(err))
    end
end

local function is_hello(text)
    return text:match("^[%w_]+%-hello") ~= nil
end

local function on_recv(mac, data)
    local peer = peers[mac]
    if not peer then
        peer = { online = false, last_seen = os.time() }
        peers[mac] = peer
    end
    local was_online = peer.online
    peer.last_seen = os.time()
    peer.online = true

    if not was_online then
        -- Learn the peer so we can send unicast frames back to it.
        espnow.add_peer(mac)
        log("peer online %s", mac)
        publish("espnow.peer_online", { mac = mac, text = data })
    end

    if REPLY_PING and data == "ping" then
        espnow.send(mac, "pong")
        return
    end
    if data == "who" then
        espnow.send(mac, "iam " .. tostring(my_mac))
        return
    end
    if not is_hello(data) then
        publish("espnow.data", { mac = mac, text = data })
    end
end

local function heartbeat()
    if not my_mac then
        return
    end
    local up = os.time() - started_at
    espnow.send(BROADCAST, string.format("%s %s up=%d", HELLO_PREFIX, my_mac, up))
end

local function expire_peers()
    local now = os.time()
    for mac, peer in pairs(peers) do
        if peer.online and (now - peer.last_seen) * 1000 >= PEER_TIMEOUT_MS then
            peer.online = false
            log("peer offline %s", mac)
            publish("espnow.peer_offline", { mac = mac })
        end
    end
end

local function try_init()
    local ok, err = espnow.init({ ifidx = "sta" })
    if not ok then
        ok, err = espnow.init({ ifidx = "ap" })
    end
    if not ok then
        return false, err
    end
    my_mac = espnow.mac()
    if not my_mac then
        espnow.deinit()
        return false, "failed to read MAC"
    end
    espnow.add_peer(BROADCAST)
    espnow.on_recv(on_recv)
    log("started mac=%s hello=%s", my_mac, HELLO_PREFIX)
    publish("espnow.ready", { mac = my_mac })
    return true
end

local initialized = false
local init_fail_count = 0
local heartbeat_s = math.max(1, HEARTBEAT_MS // 1000)

while true do
    if not initialized then
        local ok, err = try_init()
        if ok then
            initialized = true
            init_fail_count = 0
            last_hello = os.time()
        else
            init_fail_count = init_fail_count + 1
            if init_fail_count <= 3 or init_fail_count % 15 == 0 then
                log("init failed (%s), retry #%d in %d ms", tostring(err), init_fail_count, INIT_RETRY_MS)
            end
            delay.delay_ms(INIT_RETRY_MS)
        end
    else
        espnow.process_events(POLL_MS)

        local now = os.time()
        if now - last_hello >= heartbeat_s then
            last_hello = now
            heartbeat()
        end
        expire_peers()
    end
end
