-- claw 侧 ESP-NOW 双机测试
--
-- 前提：claw 和 C3 连在同一个 Wi-Fi（同一信道），C3 已刷 selftest-1.23 或更新。
-- C3 每 5 秒广播 "c3-hello <mac> up=<秒>"，收到单播会自动回 "c3-pong <消息>"。
local espnow = require("espnow")

assert(espnow.init({ ifidx = "sta" }))
print("claw MAC:", assert(espnow.mac()))

-- 广播 peer 用于接收 C3 心跳
assert(espnow.add_peer("ff:ff:ff:ff:ff:ff"))

local c3_mac = nil

espnow.on_recv(function(mac, data)
  print("RX", mac, data)
  if not c3_mac and data:sub(1, 8) == "c3-hello" then
    c3_mac = mac
    print("learned C3 MAC:", c3_mac)
    assert(espnow.add_peer(c3_mac))
    assert(espnow.send(c3_mac, "ping"))
  elseif data:sub(1, 7) == "c3-pong" then
    print("PONG OK:", data)
  end
end)

espnow.on_send(function(mac, ok)
  print("TX", mac, ok)
end)

-- 等 15 秒（心跳间隔 5 秒）
for _ = 1, 30 do
  espnow.process_events(500)
end

local st = espnow.stats()
print(string.format("stats rx=%d tx_ok=%d tx_fail=%d", st.received, st.sent_ok, st.sent_fail))

espnow.on_recv(nil)
espnow.on_send(nil)
espnow.deinit()
