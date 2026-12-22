# BÁO CÁO THỰC HÀNH THIẾT KẾ HỆ THỐNG NHÚNG
## LAB 3.1: HỆ THỐNG QUẢN LÝ NÔNG TRẠI THÔNG MINH (SMART FARM - HTTP POLLING)

---

## 1. Kiến trúc tổng thể hệ thống

Hệ thống kết hợp xử lý tự động tại biên trên **ESP32 (Wokwi)** với giám sát và điều khiển từ xa qua **Web Dashboard**, giao tiếp bằng **HTTPS Polling** (không dùng MQTT):

```text
┌───────────────────────┐   HTTPS POST /api/esp/sync   ┌───────────────────────┐
│   ESP32 DevKit-C V4   │ ◄──────────────────────────► │   Pinggy Tunnel       │
│  (Wokwi - Cảm biến    │   (Chu kỳ 1.5s + X-Device-   │   (IPv4 -> :3000)     │
│   & Chấp hành)        │    Key, nhận lệnh trong res) └───────────┬───────────┘
└───────────────────────┘                                          │ HTTP
                                                                   ▼
┌───────────────────────┐     Socket.IO / REST API     ┌───────────────────────┐
│    Web Dashboard      │ ◄──────────────────────────► │   Node.js + Express   │
│  (PC & Điện thoại)    │   Real-time state & chart    │   + Socket.IO (:3000) │
└───────────────────────┘                              └───────────────────────┘
```

* **ESP32 (Wokwi):** Đọc cảm biến, hiển thị LCD 20x4, điều khiển tự động theo ngưỡng, định kỳ `1.5s` gửi `HTTPS POST /api/esp/sync` để đồng bộ trạng thái và nhận lệnh.
* **Tunnel (Pinggy IPv4):** Đưa server cục bộ (`localhost:3000`) ra địa chỉ HTTPS công khai để Wokwi kết nối được.
* **Backend (`server.js`):** Xác thực `X-Device-Key`, lưu trạng thái & 50 mẫu lịch sử trong RAM, quản lý hàng đợi lệnh (`pendingCmd`) và đồng bộ real-time xuống Web qua Socket.IO.
* **Frontend (`public/index.html`):** Giao diện responsive hiển thị cảm biến, biểu đồ, công tắc điều khiển thiết bị, 4 mức mái che và thanh trượt chỉnh ngưỡng.

---

## 2. Sơ đồ phần cứng & phân chân ESP32

* **Phân tách nguồn:** `3.3V` cấp cho khối cảm biến (`DHT22`, `LDR`, chiết áp đất/bể nước); `5V` cấp cho khối chấp hành & hiển thị (`3 Relay`, `Servo`, `LCD 20x4`), dùng chung `GND`.
* **Nhóm chân `ADC1` (`GPIO 32, 34, 35`):** Được chọn cho cảm biến analog vì `ADC2` bị xung đột khi ESP32 bật Wi-Fi.

| Khối chức năng | Linh kiện Wokwi | Giao tiếp | Chân ESP32 | Chức năng / Quy đổi |
| :--- | :--- | :--- | :--- | :--- |
| Nhiệt độ & ẩm KK | `DHT22` | 1-Wire | `GPIO 15` | Đọc trực tiếp °C và %RH |
| Độ ẩm đất | Potentiometer | Analog (`ADC1`) | `GPIO 34` | `0–4095` → `0–100%` |
| Ánh sáng | Photoresistor (`LDR`) | Analog (`ADC1`) | `GPIO 35` | Đảo dải `4095→0` sang `0→2000 lux` |
| Mực nước bể | Slide Pot | Analog (`ADC1`) | `GPIO 32` | `0–4095` → `0–100%` |
| Cảm biến mưa | Slide Switch | DI (`PULLUP`) | `GPIO 4` | `LOW` = Đang mưa, `HIGH` = Tạnh |
| Nút đổi chế độ | Pushbutton | DI (`PULLUP`) | `GPIO 5` | Đổi `AUTO` / `MANUAL` (chống dội `400 ms`) |
| Bơm / Đèn / Quạt | 3× Relay + LED + R `220Ω` | DO | `GPIO 25, 26, 27` | `HIGH` đóng tiếp điểm `NO` bật tải |
| Mái che | Servo | PWM (`50 Hz`) | `GPIO 13` | `0°` (Mở), `45°` (Mở 1/2), `60°` (Mở hé), `90°` (Đóng) |
| Cảnh báo | Buzzer | DO | `GPIO 14` | Kêu khi cạn nước / quá nóng / đất quá khô |
| Hiển thị | LCD 20x4 I2C (`0x27`) | I2C (`400 kHz`) | `GPIO 21, 22` | Xoay vòng 3 trang mỗi `2.5s` |

---

## 3. Firmware ESP32 (`wowki/sketch.ino`)

Tổ chức theo mô hình **non-blocking** dùng `millis()` (không dùng `delay()` trong `loop()`):

* **Cấu trúc dữ liệu:** `Sensors sv` (6 cảm biến), `Devices dev` (bơm, đèn, quạt, góc mái che), `Config cfg` (5 ngưỡng: `soilMin`, `tempMax`, `luxMin`, `luxMax`, `tankMin`).
* **`connectWiFi()`:** Đặt `WiFi.mode(WIFI_STA)`, `WiFi.disconnect(false)`, `delay(100)` rồi kết nối `Wokwi-GUEST` trên kênh cố định `6` để bắt sóng nhanh và tránh treo radio Wi-Fi.
* **`autoControl()` (Hysteresis):** Chỉ chạy khi `autoMode == true`, có vùng trễ chống bật/tắt liên tục (bơm bật khi `soil < soilMin`, tắt khi `>= soilMin + 10`; quạt trễ `2°C`; đèn trễ `100 lux`; mái che đóng `90°` khi mưa hoặc `lux >= luxMax`, mở `0°` khi tạnh và `lux <= luxMax - 150`).
* **`checkAlarm()`:** Cảnh báo còi theo ưu tiên: `tank < tankMin`, `temp > tempMax + 5`, `soil < 10`.
* **`syncWithServer(isAckPacket)`:**
  * Dùng `WiFiClientSecure` (`setInsecure()`) và `HTTPClient` (`setReuse(true)` để tái sử dụng kết nối TLS, timeout `4s`).
  * Gửi `POST` kèm header `X-Device-Key` và JSON chứa cảm biến, trạng thái thiết bị, `ackSeq`, `isAck`.
  * Nếu HTTP `200` trả về `cmd` khác `null`, gọi `applyCommandFromServer()` thực thi ngay, lưu `lastAckSeq = cmdSeq` và bật `needQuickSync = true` để gửi gói xác nhận ngược lên Server tức thì.
* **`loop()`:** Quét nút nhấn cứng; đọc cảm biến + `autoControl()` + `checkAlarm()` mỗi `300 ms` (gạt mưa sẽ kích `needQuickSync`); đồng bộ định kỳ mỗi `1500 ms`; đổi trang LCD mỗi `2500 ms`.

---

## 4. Server Backend (`smartfarm-lab31/server.js`)

* **Endpoint chính `POST /api/esp/sync`:**
  * Kiểm tra header `x-device-key` khớp `DEVICE_KEY` (sai trả `401`).
  * Cập nhật `state.sensors`, `state.alarm`, `lastPacketTs`, `state.online = true`.
  * **Chống ghi đè trạng thái lệnh:** Chỉ nhận `mode`/`dev` từ ESP32 khi không có lệnh mới hơn đang chờ xác nhận (`pendingCmd == null` và `ackSeq >= waitingAckSeq` hoặc hết hạn `5s`).
  * Lưu tối đa `50` điểm vào `history` (với gói không phải `isAck`) và phát `telemetry` hoặc `state_ack` qua Socket.IO.
  * Đính kèm `pendingCmd` + `currentCmdSeq` ngay trong JSON response trả về cho ESP32, sau đó xóa `pendingCmd`.
* **Hàng đợi lệnh `dispatchCommand(rawCmd)`:** Nếu đang ở `auto` mà người dùng bật/tắt thiết bị trên Web, tự động chèn `"mode": "manual"` và gộp nhiều lệnh liên tiếp vào `pendingCmd`, tăng `currentCmdSeq` và phát `state_sync` / `cfg_sync` tới mọi trình duyệt.
* **Heartbeat Watchdog:** Kiểm tra mỗi `2s`; nếu quá `7s` không có request từ ESP32 thì đánh dấu `state.online = false`.
* **API & Socket.IO cho Web:** `GET /api/state`, `GET /api/history`, `POST /api/cmd`; sự kiện Socket.IO `init`, `cmd`, `telemetry`, `state_ack`, `state_sync`, `cfg_sync`.

---

## 5. Luồng tương tác hai chiều

* **Wokwi → Server → Web:** ESP32 đọc cảm biến (`300 ms`), nếu có thay đổi (như gạt mưa / đổi trạng thái thiết bị) sẽ bật `needQuickSync` gửi ngay `POST /api/esp/sync` (hoặc theo chu kỳ `1.5s`) → Server cập nhật `state`, `history` và phát `telemetry` qua Socket.IO → Web cập nhật giao diện & biểu đồ.
* **Web → Server → Wokwi:** Người dùng thao tác trên Web → gửi `socket.emit('cmd', ...)` → Server xếp vào `pendingCmd` và tăng `currentCmdSeq` → ở lượt `POST /api/esp/sync` tiếp theo (≤ `1.5s`), Server trả `cmd` trong response → ESP32 thực thi ra Relay/Servo và gửi ngay gói `isAck: true` kèm `ackSeq` để xác nhận đồng bộ.

---

## 6. Cách chạy nhanh

1. **Chạy Server:**
   ```bash
   cd smartfarm-lab31
   node server.js
   ```
2. **Mở Pinggy Tunnel (ép IPv4 để ESP32 phân giải được):**
   ```bash
   ssh -4 -p 443 -R0:localhost:3000 -T a.pinggy.io
   ```
3. **Cập nhật Wokwi:** Dán link `https://<subdomain>.run.pinggy-free.link/api/esp/sync` vào `SERVER_SYNC_URL` trong `wowki/sketch.ino` và chạy mô phỏng.
4. **Mở giao diện Web:** Truy cập `http://localhost:3000` (hoặc IP LAN in trên terminal).
