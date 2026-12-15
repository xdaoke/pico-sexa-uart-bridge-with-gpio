'use strict';
/**
 * door_monitor.js — 门禁门磁监控上位机（对应 Pico GPIO 命令口 CDC）
 *
 * 硬件接法（NC 常闭门磁 + 长线）：
 *   门磁一端接 GND，另一端接 GPIO19；Pico 端外部 4.7k 上拉 + RC + TVS。
 *   门关 = 磁铁靠近 = 触点闭合 = 低电平(0)
 *   门开 = 磁铁离开 = 触点断开 = 上拉为高(1)
 *   断线 = 线路被剪 = 上拉为高(1)  → 与"门开"同态，按 fail-safe 处理为告警
 *
 * 注意：数字 GPIO 无法区分"门开"与"断线"（都读到高）。
 *       若要真正区分，需改用 EOL 线尾电阻 + ADC 测电压（本固件暂无 ADC 命令）。
 *
 * 失联与复位：
 *   - 串口断开 / 心跳连续失败 → emit offline → 自动重连（指数退避 1s~15s）
 *   - 重连后自动重新 PING/PULL/MON/READ，恢复门磁监控并 READ 复核状态
 *   - 收到固件补发的 RST WDT（看门狗复位）→ emit reset + 重新下发配置
 *
 * 依赖：npm install serialport
 * 运行：node door_monitor.js [串口路径]
 *       不传路径则自动探测（VID 3171 / PID 0060，逐个 PING 找命令口）
 */
const { SerialPort } = require('serialport');
const EventEmitter = require('events');

// ---------------- 配置 ----------------
const CFG = {
  vid: '3171',
  pid: '0060',
  baud: 115200,
  pin: 14,                 // 门磁所接 GPIO
  pull: 1,                 // 1=上拉（配合 NC 接 GND）
  debounceMs: 120,         // 软件去抖窗口：边沿安静这么久才确认为有效
  verifyRead: true,        // 去抖后发 READ 复核真实电平（抗干扰，强烈建议开）
  heldOpenMs: 30 * 1000,   // 开门超时告警阈值；0 = 禁用
  heartbeatMs: 2000,       // 心跳周期（PING），同时复核在线
  hbMissLimit: 3,          // 连续 N 次无 PONG 判定离线
  stormLimit: 15,          // 抖动风暴：窗口内边沿数超此值 → 判为线路异常
  stormWindowMs: 1000,
  cmdTimeoutMs: 1000,
  closedLevel: 0,          // 门关对应的电平（NC=0）
  // 失联 / 自动重连
  autoReconnect: true,      // 失联后自动重连并重新配置
  reconnectDelayMs: 1000,   // 首次重连等待；失败后翻倍
  maxReconnectDelayMs: 15000,
  resetDedupeMs: 5000,      // RST WDT 去重窗口（固件每秒重发，持续 30s）
};

// 'OPEN' = 门开/异常, 'CLOSED' = 门关
const openOf = level => (level === CFG.closedLevel ? 'CLOSED' : 'OPEN');

class DoorMonitor extends EventEmitter {
  constructor(cfg = {}) {
    super();
    this.cfg = { ...CFG, ...cfg };
    this.port = null;
    this.rxBuf = '';
    this.pending = [];       // 命令请求-响应匹配
    this.state = null;       // 已确认的稳定状态
    this.debounceTimer = null;
    this.heldOpenTimer = null;
    this.hbTimer = null;
    this.hbMiss = 0;
    this.edges = [];         // 抖动风暴统计
    this.closed = false;
    this.lastPath = null;        // 记住端口路径，重连优先复用
    this.wasOffline = false;
    this.reconnecting = false;
    this.reconnectTimer = null;
    this.reconnectDelay = this.cfg.reconnectDelayMs;
    this.lastResetAt = 0;        // RST WDT 去重
  }

  async connect(portPath) {
    this._stopHeartbeat();               // 防止重连时定时器叠加
    if (portPath) {
      this.lastPath = portPath;
      this.port = new SerialPort({ path: portPath, baudRate: this.cfg.baud, autoOpen: false });
      await this._open();
      if (!await this._probe(this.port)) {
        try { this.port.close(); } catch (_) {}
        this.port = null;
        throw new Error(`${portPath} 不是 GPIO 命令口（无 PONG 应答）`);
      }
    } else {
      this.port = await this._autoFind();
      this.lastPath = this.port.path;
    }

    this._bindPort(this.port);
    await this._configure();
    await this._refreshState();          // 读取初始状态
    this._startHeartbeat();
    this.reconnectDelay = this.cfg.reconnectDelayMs;   // 连上即重置退避
    this.emit('online', this.port.path);
    return this.port.path;
  }

  // 绑定端口事件：断线触发自动重连
  _bindPort(port) {
    port.on('data', c => this._onData(c));
    port.on('error', e => this.emit('error', e));
    port.on('close', () => {
      if (!this.closed) {
        this._goOffline();
        this._scheduleReconnect();
      }
    });
  }

  // 拆除端口：停心跳、清缓冲/待答、摘监听器并关闭
  _detachPort() {
    this._stopHeartbeat();
    if (this.debounceTimer) { clearTimeout(this.debounceTimer); this.debounceTimer = null; }
    this._cancelHeldOpen();
    this.rxBuf = '';
    for (const req of this.pending) {
      clearTimeout(req.timer);
      try { req.reject(new Error('连接已断开')); } catch (_) {}
    }
    this.pending = [];
    if (this.port) {
      try { this.port.removeAllListeners(); } catch (_) {}
      if (this.port.isOpen) { try { this.port.close(); } catch (_) {} }
      this.port = null;
    }
  }

  // ---------- 失联 / 自动重连 ----------
  _goOffline() {
    if (!this.wasOffline) {
      this.wasOffline = true;
      this.state = 'OFFLINE';
      this.emit('offline');
    }
  }

  _scheduleReconnect() {
    if (!this.cfg.autoReconnect || this.closed || this.reconnecting || this.reconnectTimer) return;
    this.reconnectTimer = setTimeout(() => {
      this.reconnectTimer = null;
      this._reconnect();
    }, this.reconnectDelay);
  }

  async _reconnect() {
    if (this.closed || this.reconnecting) return;
    this.reconnecting = true;
    this.emit('reconnecting', this.reconnectDelay);
    try {
      this._detachPort();
      let ok = false;
      if (this.lastPath) {
        try { await this.connect(this.lastPath); ok = true; } catch (_) {}
      }
      if (!ok) await this.connect();       // 原路径失效则重新扫描
      this.wasOffline = false;
      this.reconnecting = false;
      this.emit('reconnected', this.port.path);
    } catch (e) {
      this.reconnecting = false;
      this.reconnectDelay = Math.min(this.reconnectDelay * 2, this.cfg.maxReconnectDelayMs);
      this.emit('error', e);
      this._scheduleReconnect();
    }
  }

  // 固件看门狗复位后重新下发配置，恢复监控（RST WDT 每秒重发，需去重）
  async _onReset() {
    const now = Date.now();
    if (now - this.lastResetAt < this.cfg.resetDedupeMs) return;
    if (!this.port || !this.port.isOpen) return;   // 端口在重连中，交给重连流程恢复
    this.lastResetAt = now;
    try {
      await this._configure();
      await this._refreshState();
      this.emit('resetConfigured', this.state);
    } catch (e) {
      this.emit('error', e);
      this._goOffline();
      this._scheduleReconnect();
    }
  }

  // ---------- 端口探测 ----------
  async _autoFind() {
    const list = await SerialPort.list();
    const hit = list.filter(p =>
      (p.vendorId || '').toLowerCase() === this.cfg.vid &&
      (p.productId || '').toLowerCase() === this.cfg.pid);
    for (const info of hit) {
      const p = new SerialPort({ path: info.path, baudRate: this.cfg.baud, autoOpen: false });
      try {
        await new Promise((res, rej) => p.open(err => err ? rej(err) : res()));
        if (await this._probe(p)) return p;   // 探测成功，保留此端口
        p.close();
      } catch (_) { try { p.close(); } catch (_) {} }
    }
    throw new Error('未找到 GPIO 命令口：请确认设备已插入，或显式传入串口路径');
  }

  _probe(port) {
    return new Promise(resolve => {
      let buf = '';
      const done = ok => { clearTimeout(t); port.off('data', onData); resolve(ok); };
      const onData = chunk => {
        buf += chunk.toString('utf8');
        if (buf.includes('PONG')) done(true);
      };
      const t = setTimeout(() => done(false), 600);
      port.on('data', onData);
      port.write('PING\n');
    });
  }

  _open() {
    return new Promise((res, rej) =>
      this.port.open(err => err ? rej(err) : res()));
  }

  // ---------- 配置 ----------
  async _configure() {
    const pin = this.cfg.pin;
    await this._cmd(`PULL ${pin} ${this.cfg.pull}`, l => /^OK/.test(l));
    await this._cmd(`MON ${pin} 3`, l => /^OK/.test(l));   // 3 = 双边沿
  }

  // ---------- 命令请求-响应 ----------
  _cmd(text, matcher, timeout = this.cfg.cmdTimeoutMs) {
    return new Promise((resolve, reject) => {
      const req = { matcher, resolve, reject };
      req.timer = setTimeout(() => {
        this.pending = this.pending.filter(x => x !== req);
        reject(new Error(`命令超时: ${text.trim()}`));
      }, timeout);
      this.pending.push(req);
      this.port.write(text + '\n', err => {
        if (err) {
          clearTimeout(req.timer);
          this.pending = this.pending.filter(x => x !== req);
          reject(err);
        }
      });
    });
  }

  async _readLevel() {
    const r = await this._cmd(`READ ${this.cfg.pin}`, l => /^[01]$/.test(l.trim()));
    return Number(r.trim());
  }

  async _refreshState() {
    const level = await this._readLevel();
    this._applyState(openOf(level));
  }

  // ---------- 串口数据解析 ----------
  _onData(chunk) {
    this.rxBuf += chunk.toString('utf8');
    // console.log(chunk.toString("utf8"))
    let idx;
    while ((idx = this.rxBuf.search(/\r?\n/)) !== -1) {
      const line = this.rxBuf.slice(0, idx).trim();
      this.rxBuf = this.rxBuf.slice(idx).replace(/^\r?\n/, '');
      if (line) this._onLine(line);
    }
  }

  _onLine(line) {
    // 固件看门狗复位后的补发通知：RST WDT（不与任何命令请求匹配，单独处理）
    if (/^RST\s+WDT\b/.test(line)) {
      this.emit('reset', 'watchdog');
      this._onReset();
      return;
    }
    // 主动上报：EVT <pin> <level> <ms>
    const m = /^EVT\s+(\d+)\s+(\d+)\s+(\d+)$/.exec(line);
    if (m) {
      if (Number(m[1]) === this.cfg.pin) this._onEdge(Number(m[2]));
      return;
    }
    // 其余视为命令回复，交给第一个匹配的请求
    const i = this.pending.findIndex(r => r.matcher(line));
    if (i !== -1) {
      const req = this.pending.splice(i, 1)[0];
      clearTimeout(req.timer);
      req.resolve(line);
    }
  }

  // ---------- 边沿 + 去抖 ----------
  _onEdge(level) {
    this.hbMiss = 0;                    // 有数据说明设备在线
    this._trackStorm();                 // 抖动风暴检测
    if (this.debounceTimer) clearTimeout(this.debounceTimer);
    this.debounceTimer = setTimeout(() => this._settle(level), this.cfg.debounceMs);
  }

  async _settle(fallbackLevel) {
    this.debounceTimer = null;
    let level = fallbackLevel;
    if (this.cfg.verifyRead) {
      try { level = await this._readLevel(); }   // 以稳定后的真实电平为准
      catch (e) { this.emit('error', e); return; }
    }
    this._applyState(openOf(level));
  }

  _applyState(next) {
    if (next === this.state) return;
    const prev = this.state;
    this.state = next;
    const at = Date.now();
    this.emit('state', next, prev, at);
    if (next === 'OPEN') {
      this.emit('open', at);
      this._armHeldOpen();
    } else {
      this.emit('close', at);
      this._cancelHeldOpen();
    }
  }

  // ---------- 抖动风暴 / 防拆 ----------
  _trackStorm() {
    const now = Date.now();
    this.edges = this.edges.filter(t => now - t < this.cfg.stormWindowMs);
    this.edges.push(now);
    if (this.edges.length > this.cfg.stormLimit) {
      this.emit('tamper', '线路边沿异常密集：疑似干扰或门磁被破坏');
      this.edges = [];
    }
  }

  // ---------- 开门超时 ----------
  _armHeldOpen() {
    this._cancelHeldOpen();
    if (!this.cfg.heldOpenMs) return;
    this.heldOpenTimer = setTimeout(() => {
      if (this.state === 'OPEN') this.emit('heldOpen', this.cfg.heldOpenMs);
    }, this.cfg.heldOpenMs);
  }

  _cancelHeldOpen() {
    if (this.heldOpenTimer) { clearTimeout(this.heldOpenTimer); this.heldOpenTimer = null; }
  }

  // ---------- 心跳 ----------
  _startHeartbeat() {
    this._stopHeartbeat();               // 防止重连后定时器叠加
    this.hbMiss = 0;
    this.hbTimer = setInterval(async () => {
      if (this.closed || this.reconnecting || !this.port || !this.port.isOpen) return;
      try {
        await this._cmd('PING', l => /^PONG/.test(l));
        this.hbMiss = 0;
        if (this.wasOffline) {           // 设备自行恢复（尚未走到重连）
          this.wasOffline = false;
          this.emit('online', this.port.path);
        }
      } catch (_) {
        if (++this.hbMiss >= this.cfg.hbMissLimit) {
          this._goOffline();
          this._scheduleReconnect();
        }
      }
    }, this.cfg.heartbeatMs);
  }

  _stopHeartbeat() {
    if (this.hbTimer) { clearInterval(this.hbTimer); this.hbTimer = null; }
  }

  // ---------- 关闭 ----------
  close() {
    this.closed = true;
    if (this.reconnectTimer) { clearTimeout(this.reconnectTimer); this.reconnectTimer = null; }
    this._detachPort();
  }
}

// ---------------- 主程序：按需改这里的业务 ----------------
function ts() { return new Date().toLocaleString('zh-CN'); }

// 仅当直接运行时执行；被 require 嵌入业务时不自动连串口、不注册信号、不 process.exit
if (require.main === module) {
  (async () => {
    const mon = new DoorMonitor();

    mon.on('online', path => console.log(`[${ts()}] 在线: ${path}, 初始状态: ${mon.state}`));
    mon.on('state', (now, prev) => console.log(`[${ts()}] 状态: ${prev} -> ${now}`));
    mon.on('open', () => console.log(`[${ts()}] ⚠ 门开 / 线路异常`));
    mon.on('close', () => console.log(`[${ts()}] 门关`));
    mon.on('heldOpen', ms => console.log(`[${ts()}] 🚨 开门超时: ${ms / 1000}s`));
    mon.on('tamper', msg => console.log(`[${ts()}] 🚨 防拆告警: ${msg}`));
    mon.on('offline', () => console.log(`[${ts()}] 🚨 设备离线`));
    mon.on('reconnecting', delay => console.log(`[${ts()}] 重连中（${delay}ms 后尝试）...`));
    mon.on('reconnected', path => console.log(`[${ts()}] ✅ 已重连: ${path}, 状态: ${mon.state}`));
    mon.on('reset', why => console.log(`[${ts()}] 🚨 固件复位: ${why}`));
    mon.on('resetConfigured', st => console.log(`[${ts()}] 复位后配置已恢复, 状态: ${st}`));
    mon.on('error', e => console.error(`[${ts()}] 错误: ${e.message}`));

    try {
      await mon.connect(process.argv[2]);   // 可传 '/dev/ttyACM6' 或 'COM9'
    } catch (e) {
      console.error('连接失败:', e.message);
      process.exit(1);
    }

    const shutdown = () => { mon.close(); process.exit(0); };
    process.on('SIGINT', shutdown);
    process.on('SIGTERM', shutdown);
  })();
}

module.exports = { DoorMonitor, CFG };
