const express = require('express');
const http = require('http');
const path = require('path');
const os = require('os');
const cors = require('cors');
const compression = require('compression');
const { Server } = require('socket.io');

// ====== CẤU HÌNH SERVER ======
const PORT       = process.env.PORT || 3000;
const DEVICE_KEY = process.env.DEVICE_KEY || 'smartfarm-hieu-2026'; // Khóa xác thực đơn giản với ESP32

const app = express();
const server = http.createServer(app);
const io = new Server(server, {
  cors: { origin: '*' },
  transports: ['websocket', 'polling'],
  pingInterval: 10000,
  pingTimeout: 5000
});

app.use(cors());
app.use(compression());
app.use(express.json());
app.use(express.static(path.join(__dirname, 'public')));

// ====== TRẠNG THÁI HỆ THỐNG TRONG RAM ======
const state = {
  online: false,
  updatedAt: null,
  sensors: { temp: 0, humi: 0, soil: 0, lux: 0, tank: 0, rain: false },
  mode: 'auto',
  dev: { pump: false, light: false, fan: false, roof: 0 },
  cfg: { soilMin: 40, tempMax: 33, luxMin: 300, luxMax: 1500, tankMin: 20 },
  alarm: ''
};

const history = [];
const MAX_HISTORY = 50;
let lastPacketTs = 0;

// ====== HÀNG ĐỢI LỆNH CHO HTTP POLLING ======
let pendingCmd = null;      // Lệnh đang chờ ESP32 đến lấy
let currentCmdSeq = 0;      // Số thứ tự lệnh mới nhất
let waitingAckSeq = 0;      // Chờ ESP32 xác nhận đã thực thi xong lệnh này
let waitingAckUntil = 0;    // Thời hạn chờ xác nhận (tránh kẹt vĩnh viễn)

// Đẩy lệnh vào hàng đợi khi người dùng thao tác trên Web / Postman
function dispatchCommand(rawCmd = {}) {
  const payload = {};

  if (rawCmd.mode === 'auto' || rawCmd.mode === 'manual') {
    payload.mode = rawCmd.mode;
    state.mode = rawCmd.mode;
  }

  const hasDeviceCmd =
    rawCmd.pump !== undefined ||
    rawCmd.light !== undefined ||
    rawCmd.fan !== undefined ||
    rawCmd.roof !== undefined;

  if (hasDeviceCmd && state.mode === 'auto' && !payload.mode) {
    payload.mode = 'manual';
    state.mode = 'manual';
  }

  if (rawCmd.pump !== undefined) {
    payload.pump = rawCmd.pump ? 1 : 0;
    state.dev.pump = Boolean(rawCmd.pump);
  }
  if (rawCmd.light !== undefined) {
    payload.light = rawCmd.light ? 1 : 0;
    state.dev.light = Boolean(rawCmd.light);
  }
  if (rawCmd.fan !== undefined) {
    payload.fan = rawCmd.fan ? 1 : 0;
    state.dev.fan = Boolean(rawCmd.fan);
  }
  if (rawCmd.roof !== undefined) {
    const angle = Math.max(0, Math.min(180, Math.round(Number(rawCmd.roof))));
    payload.roof = angle;
    state.dev.roof = angle;
  }

  let hasCfg = false;
  for (const key of ['soilMin', 'tempMax', 'luxMin', 'luxMax', 'tankMin']) {
    if (rawCmd[key] !== undefined && !Number.isNaN(Number(rawCmd[key]))) {
      const val = Math.round(Number(rawCmd[key]));
      payload[key] = val;
      state.cfg[key] = val;
      hasCfg = true;
    }
  }

  if (Object.keys(payload).length === 0) {
    return { ok: false, error: 'Không có thay đổi nào để gửi.' };
  }

  // Gộp lệnh nếu người dùng bấm nhiều nút liên tiếp trước khi ESP32 kịp hỏi
  pendingCmd = { ...(pendingCmd || {}), ...payload };
  currentCmdSeq++;
  waitingAckSeq = currentCmdSeq;
  waitingAckUntil = Date.now() + 5000;

  console.log(`[QUEUE #${currentCmdSeq}] Chờ ESP32 lấy lệnh:`, JSON.stringify(pendingCmd));

  if (hasCfg) {
    io.emit('cfg_sync', state.cfg);
  }
  // Đồng bộ trạng thái mới ngay tới các trình duyệt khác
  io.emit('state_sync', state);

  return { ok: true, seq: currentCmdSeq, queued: pendingCmd };
}

// ====== ENDPOINT HTTP POLLING CHÍNH CHO ESP32 ======
app.post('/api/esp/sync', (req, res) => {
  // 1. Kiểm tra khóa thiết bị
  const key = req.headers['x-device-key'];
  if (key !== DEVICE_KEY) {
    return res.status(401).json({ ok: false, error: 'Sai khóa thiết bị (X-Device-Key)' });
  }

  const d = req.body || {};
  const nowStr = new Date().toLocaleTimeString('vi-VN');
  const ackSeq = Number(d.ackSeq || 0);

  lastPacketTs = Date.now();
  state.online = true;
  state.updatedAt = nowStr;

  // 2. Luôn cập nhật dữ liệu cảm biến & cảnh báo
  state.sensors = {
    temp: Number(d.temp ?? state.sensors.temp),
    humi: Number(d.humi ?? state.sensors.humi),
    soil: Number(d.soil ?? state.sensors.soil),
    lux:  Number(d.lux  ?? state.sensors.lux),
    tank: Number(d.tank ?? state.sensors.tank),
    rain: Boolean(d.rain)
  };
  state.alarm = d.alarm ?? '';

  // 3. Nếu ESP32 đã xác nhận thực thi xong lệnh chờ -> mở khóa cập nhật thiết bị
  if (ackSeq >= waitingAckSeq) {
    waitingAckSeq = 0;
  }

  // Chỉ ghi đè trạng thái thiết bị khi KHÔNG có lệnh mới hơn đang chờ ESP32 thực thi
  const isWaitingForAck = (pendingCmd !== null) || (waitingAckSeq > 0 && Date.now() < waitingAckUntil);
  if (!isWaitingForAck) {
    if (d.mode) state.mode = d.mode;
    if (d.dev) {
      state.dev = {
        pump:  Boolean(d.dev.pump),
        light: Boolean(d.dev.light),
        fan:   Boolean(d.dev.fan),
        roof:  Number(d.dev.roof ?? 0)
      };
    }
  }

  // 4. Lưu điểm lịch sử vẽ biểu đồ (nếu không phải gói xác nhận nhanh)
  const isAckPacket = Boolean(d.isAck);
  if (!isAckPacket) {
    const point = {
      t: nowStr,
      temp: state.sensors.temp,
      humi: state.sensors.humi,
      soil: state.sensors.soil,
      tank: state.sensors.tank
    };
    history.push(point);
    if (history.length > MAX_HISTORY) history.shift();
    io.emit('telemetry', { state, point });
  } else {
    io.emit('state_ack', { state });
  }

  // 5. Lấy lệnh chờ (nếu có) gửi kèm về cho ESP32 trong chính HTTP Response
  let cmdToSend = null;
  let seqToSend = 0;
  if (pendingCmd !== null) {
    cmdToSend = pendingCmd;
    seqToSend = currentCmdSeq;
    pendingCmd = null;
    console.log(`[HTTP -> ESP32] Đã giao lệnh #${seqToSend}:`, JSON.stringify(cmdToSend));
  }

  return res.json({
    ok: true,
    cmdSeq: seqToSend,
    cmd: cmdToSend
  });
});

// Kiểm tra heartbeat: quá 7 giây không thấy ESP32 gọi HTTP lên -> đánh dấu Offline
setInterval(() => {
  if (state.online && lastPacketTs > 0 && Date.now() - lastPacketTs > 7000) {
    state.online = false;
    io.emit('state_sync', state);
    console.log('[STATUS] ESP32 ngắt kết nối (quá 7s không nhận HTTP sync)');
  }
}, 2000);

// ====== REST API & SOCKET.IO CHO FRONTEND ======
app.get('/api/state', (_req, res) => res.json(state));
app.get('/api/history', (_req, res) => res.json(history));
app.post('/api/cmd', (req, res) => {
  const result = dispatchCommand(req.body);
  res.status(result.ok ? 200 : 400).json(result);
});

io.on('connection', (socket) => {
  socket.emit('init', { state, history });

  socket.on('cmd', (cmd, ackCb) => {
    const res = dispatchCommand(cmd);
    if (typeof ackCb === 'function') ackCb(res);
  });
});

function getLanIP() {
  for (const list of Object.values(os.networkInterfaces())) {
    for (const net of list) {
      if (net.family === 'IPv4' && !net.internal) return net.address;
    }
  }
  return 'localhost';
}

server.listen(PORT, '0.0.0.0', () => {
  console.log('=====================================================');
  console.log('Smart Farm Server (Chế độ HTTP Polling - Không MQTT)');
  console.log(`PC Web     : http://localhost:${PORT}`);
  console.log(`Mobile LAN : http://${getLanIP()}:${PORT}`);
  console.log(`ESP32 API  : POST /api/esp/sync`);
  console.log('=====================================================');
});