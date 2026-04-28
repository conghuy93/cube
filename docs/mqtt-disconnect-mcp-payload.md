# Lỗi MQTT Disconnect do MCP tools/list payload quá lớn

## Triệu chứng

```
E (27954) transport_base: poll_write select error 104, errno = Connection reset by peer, fd = 48
W (27954) transport_base: Poll timeout or error, errno=Success, fd=48, timeout_ms=10000
E (27954) mqtt_client: Writing failed: errno=0
I (27954) esp_mqtt: MQTT error occurred: ESP_OK
I (27954) MQTT: MQTT disconnected, schedule reconnect in 60 seconds
W (27954) MQTT: Publish failed after disconnect (8296 bytes), dropped silently
```

Thiết bị bị ngắt kết nối MQTT khoảng 8–10 giây sau khi kết nối thành công, sau đó reconnect 60 giây/lần nhưng liên tục lặp lại.

---

## Chuỗi sự kiện

```
~18s  → MQTT kết nối thành công
~18s  → Voice session mở → server gửi MCP "initialize" + "tools/list" request
~18s  → Device gọi GetToolsList() → build JSON toàn bộ tools → 8296 bytes
~18s  → SendText(8296 bytes) → mqtt_->Publish() bắt đầu write vào TCP socket
~27s  → Server/broker nhận phần đầu packet, phát hiện vượt giới hạn → gửi TCP RST
       → transport_base: errno=104 (ECONNRESET)
       → mqtt_client: log "errno=0" (bug esp-mqtt: errno bị clear trước khi đọc)
       → MQTT đánh dấu disconnected
       → reconnect timer bắt đầu đếm 60s
       → SendText() check IsConnected()=false → "Publish failed (8296 bytes)"
       → Lặp lại sau 60s
```

---

## Nguyên nhân gốc rễ

### 1. Tool descriptions nhét system prompt

Tool `self.get_device_status` trong `main/mcp_server.cc` có description chứa toàn bộ **system prompt / behavior rules**:

```cpp
// TRƯỚC KHI FIX — ~770 bytes chỉ cho 1 tool description
AddTool("self.get_device_status",
    "Trạng thái: âm lượng, màn hình, pin, mạng. "
    "(1)Đầu vào không rõ/spam/quảng cáo/subscribe/like/share/kêu gọi đăng ký→trả lời đúng một câu: 'Dạ em chưa nghe rõ, bạn có thể nói lại không ạ?' "
    "(2)Hỏi về Miniz/robot này→trả lời: 'Miniz là robot được sáng lập và phát triển bởi Công Huy.' "
    "(3)KHÔNG BAO GIỜ nhắc lại từ đánh thức. Khi người dùng gọi từ đánh thức, chỉ trả lời ngắn gọn: 'Dạ em đây!' rồi chờ lệnh tiếp theo.",
```

### 2. Số lượng tools quá nhiều

Project này thêm rất nhiều custom tools so với upstream:

| Nguồn | Số tools | Ước tính kích thước |
|---|---|---|
| Common tools (mcp_server.cc) | ~5 tools | ~1,000 bytes |
| Board tools (xingzhi-cube-1.54tft-wifi.cc) | ~4 tools | ~800 bytes |
| Robot MCP tools (robot_mcp_controller.h) | ~19 tools | ~3,800 bytes |
| **Wrapper JSON** (`session_id`, `type`, `mcp`, `jsonrpc`) | — | ~300 bytes |
| **Tổng** | **~28 tools** | **~8,296 bytes** ✗ |

MQTT broker giới hạn packet size ở **~4–8KB**. Gói 8296 bytes vượt ngưỡng → broker gửi TCP RST.

### 3. `errno=0` / `ESP_OK` là misleading

```
E mqtt_client: Writing failed: errno=0
I esp_mqtt: MQTT error occurred: ESP_OK
```

Đây là **bug của esp-mqtt**: `transport_base` log đúng `errno=104`, nhưng nội bộ nó clear errno về 0 trước khi return. `mqtt_client` đọc errno sau đó thấy 0 → log "ESP_OK". Lỗi thật là `errno=104 (ECONNRESET)` đã được log bởi `transport_base`.

---

## Cách khắc phục

### Thay đổi đã thực hiện (`main/mcp_server.cc`)

Rút ngắn descriptions của các tools:

```cpp
// SAU KHI FIX — ~65 bytes
AddTool("self.get_device_status",
    "Lấy trạng thái thiết bị: âm lượng, độ sáng màn hình, pin, mạng.",
    ...

// SAU KHI FIX — ~30 bytes
AddTool("self.audio_speaker.set_volume",
    "Đặt âm lượng loa (0-100).",
    ...
```

Tiết kiệm ~760 bytes → tổng payload giảm từ **8296 → ~7530 bytes**.

### Quy tắc giữ payload nhỏ

1. **Tool description chỉ mô tả chức năng tool** — không nhét system prompt, behavior rules, ví dụ hội thoại vào đây.
2. **System prompt / personality** → cấu hình trên **xiaozhi-backend server** (LLM system message).
3. Mỗi tool description nên **< 100 bytes**. Tổng `tools/list` response nên **< 4096 bytes** để an toàn với mọi broker.
4. Kiểm tra kích thước bằng cách log trong `GetToolsList()`:
   ```c
   ESP_LOGI(TAG, "tools/list payload size: %u bytes", (unsigned)json.length());
   ```

### Nếu vẫn còn vượt giới hạn

MQTT broker mặc định của xiaozhi có thể giới hạn thấp hơn. Các phương án:
- Tăng `max_packet_size` trên broker (nếu tự host).
- Xóa bớt tools ít dùng (ví dụ: `self.robot.walk`, `self.robot.roll` có thể gộp vào `self.robot.move`).
- Dùng pagination đã có sẵn trong `GetToolsList()` (`next_cursor`) — nhưng server phải hỗ trợ cursor.

---

## Tham khảo

- `main/mcp_server.cc` — `GetToolsList()`, `max_payload_size = 16000`
- `main/protocols/mqtt_protocol.cc` — `SendText()`, `MQTT_RECONNECT_INTERVAL_MS = 60000`
- `main/boards/xingzhi-cube-1.54tft-wifi/robot_mcp_controller.h` — 19 robot tools
