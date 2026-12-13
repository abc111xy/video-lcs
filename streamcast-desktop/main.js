const {
  app, BrowserWindow, session, desktopCapturer, shell, Menu, Tray, nativeImage,
  globalShortcut, ipcMain, screen,
} = require('electron');
const path = require('path');
const { spawn, execFile } = require('child_process');
const fs = require('fs');

// 单实例：重复打开时聚焦已有窗口，避免两个进程抢占同一房间
const gotLock = app.requestSingleInstanceLock();
if (!gotLock) app.quit();
// 自动化验证用：允许注入假摄像头与调试端口（生产环境不会设置这些变量）
if (process.env.STREAMCAST_FAKE_MEDIA === '1') {
  app.commandLine.appendSwitch('use-fake-ui-for-media-stream');
  app.commandLine.appendSwitch('use-fake-device-for-media-stream');
}
if (process.env.STREAMCAST_DEBUG_PORT) {
  app.commandLine.appendSwitch('remote-debugging-port', process.env.STREAMCAST_DEBUG_PORT);
}
// Linux 下 WebCodecs 默认会尝试 VAAPI 硬件编码，失败自动回退 OpenH264 软编

let win = null;          // 主窗口
let overlayWin = null;   // 悬浮窗
let tray = null;
let quitting = false;

const state = {
  live: false,
  selectedSourceId: '',
  audioProc: null,
  audioDevice: '',
};

// ---------------------------------------------------------------- 主窗口
function createWindow() {
  win = new BrowserWindow({
    width: 1060,
    height: 740,
    minWidth: 900,
    minHeight: 620,
    backgroundColor: '#0b0e14',
    title: 'StreamCast · 桌面开播',
    autoHideMenuBar: true,
    icon: path.join(__dirname, 'build', 'icon.png'),
    webPreferences: {
      preload: path.join(__dirname, 'preload.js'),
      contextIsolation: true,
      nodeIntegration: false,
    },
  });

  win.loadFile(path.join(__dirname, 'app', 'index.html'));

  // 调试：STREAMCAST_LOG=1 时把渲染进程日志打到终端
  if (process.env.STREAMCAST_LOG === '1') {
    win.webContents.on('console-message', (e, level, msg) => {
      const text = (e && e.message) ? e.message : msg;
      process.stdout.write('[renderer] ' + text + '\n');
    });
  }

  // 外链走系统浏览器，不在应用内开新窗口
  win.webContents.setWindowOpenHandler(({ url }) => {
    if (/^https?:/.test(url)) shell.openExternal(url);
    return { action: 'deny' };
  });

  // 直播中关闭窗口 → 收进托盘，避免误触中断直播
  win.on('close', (e) => {
    if (!quitting && state.live) {
      e.preventDefault();
      win.hide();
      notify('StreamCast 仍在直播', '已最小化到托盘，点击托盘图标可恢复窗口。');
    }
  });
}

function notify(title, body) {
  try {
    const { Notification } = require('electron');
    if (Notification.isSupported()) new Notification({ title, body, icon: path.join(__dirname, 'build', 'icon.png') }).show();
  } catch (e) { /* ignore */ }
}

// ---------------------------------------------------------------- 悬浮窗
function createOverlay() {
  if (overlayWin && !overlayWin.isDestroyed()) return overlayWin;

  const area = screen.getPrimaryDisplay().workArea;
  const W = 320, H = 212, M = 18;

  overlayWin = new BrowserWindow({
    width: W,
    height: H,
    x: area.x + area.width - W - M,
    y: area.y + M,
    frame: false,
    transparent: true,
    backgroundColor: '#00000000',
    hasShadow: false,
    resizable: false,
    movable: true,
    minimizable: false,
    maximizable: false,
    fullscreenable: false,
    skipTaskbar: true,
    alwaysOnTop: true,
    show: false,
    webPreferences: {
      preload: path.join(__dirname, 'overlay-preload.js'),
      contextIsolation: true,
      nodeIntegration: false,
      backgroundThrottling: false,
    },
  });

  overlayWin.setAlwaysOnTop(true, 'screen-saver');
  overlayWin.setVisibleOnAllWorkspaces(true, { visibleOnFullScreen: true });
  overlayWin.loadFile(path.join(__dirname, 'app', 'overlay.html'));

  overlayWin.once('ready-to-show', () => overlayWin.showInactive());
  overlayWin.on('closed', () => { overlayWin = null; });
  return overlayWin;
}

function toggleOverlay(force) {
  const want = typeof force === 'boolean' ? force : !(overlayWin && overlayWin.isVisible());
  if (want) {
    createOverlay();
    overlayWin.showInactive();
    if (state.lastState) overlayWin.webContents.send('overlay:state', state.lastState);
    if (state.lastThumb) overlayWin.webContents.send('overlay:thumb', state.lastThumb);
  } else if (overlayWin && !overlayWin.isDestroyed()) {
    overlayWin.hide();
  }
  return want;
}

// ---------------------------------------------------------------- 托盘
function createTray() {
  try {
    const img = nativeImage.createFromPath(path.join(__dirname, 'build', 'icon.png')).resize({ width: 22, height: 22 });
    tray = new Tray(img);
    tray.setToolTip('StreamCast');
    tray.setContextMenu(Menu.buildFromTemplate([
      { label: '显示主界面', click: () => { if (win) { win.show(); win.focus(); } } },
      { label: '悬浮窗', click: () => toggleOverlay() },
      { type: 'separator' },
      { label: '退出', click: () => { quitting = true; app.quit(); } },
    ]));
    tray.on('click', () => { if (win) { win.show(); win.focus(); } });
  } catch (e) {
    // Wayland 无 StatusNotifier 宿主时托盘不可用，不影响主功能
    tray = null;
  }
}

// ---------------------------------------------------------------- 屏幕源列表
ipcMain.handle('sources:list', async () => {
  try {
    const sources = await desktopCapturer.getSources({
      types: ['screen', 'window'],
      thumbnailSize: { width: 320, height: 180 },
      fetchWindowIcons: false,
    });
    return sources.map((s) => ({
      id: s.id,
      name: s.name || (s.id.startsWith('screen') ? '屏幕' : '窗口'),
      kind: s.id.startsWith('screen') ? 'screen' : 'window',
      thumb: s.thumbnail && !s.thumbnail.isEmpty() ? s.thumbnail.toDataURL() : '',
    }));
  } catch (e) {
    return [];
  }
});

ipcMain.on('sources:select', (e, id) => { state.selectedSourceId = id || ''; });

// ---------------------------------------------------------------- 音频（PulseAudio monitor → ADTS）
function which(cmd) {
  return new Promise((resolve) => {
    execFile('sh', ['-c', `command -v ${cmd}`], (err, stdout) => resolve(err ? '' : String(stdout).trim()));
  });
}

function getMonitorSource() {
  return new Promise((resolve) => {
    execFile('pactl', ['get-default-sink'], (err, stdout) => {
      if (!err && String(stdout).trim()) return resolve(String(stdout).trim() + '.monitor');
      execFile('pactl', ['info'], (e2, out2) => {
        if (e2) return resolve('');
        const m = String(out2).match(/Default Sink:\s*(\S+)/);
        resolve(m ? m[1] + '.monitor' : '');
      });
    });
  });
}

/** 把 ffmpeg stdout 的 ADTS 流按帧切开：每帧 0xFFF 同步 + 13 位长度 */
function makeAdtsSplitter(onFrame) {
  let buf = Buffer.alloc(0);
  return (chunk) => {
    buf = buf.length ? Buffer.concat([buf, chunk]) : chunk;
    for (;;) {
      if (buf.length < 7) return;
      // 找同步字
      let i = 0;
      while (i + 1 < buf.length && !(buf[i] === 0xFF && (buf[i + 1] & 0xF0) === 0xF0)) i++;
      if (i > 0) buf = buf.subarray(i);
      if (buf.length < 7) return;
      const len = ((buf[3] & 0x03) << 11) | (buf[4] << 3) | (buf[5] >> 5);
      if (len < 7) { buf = buf.subarray(1); continue; }   // 伪同步，跳过
      if (buf.length < len) return;
      const frame = buf.subarray(0, len);
      buf = buf.subarray(len);
      onFrame(frame);
    }
  };
}

async function startAudio() {
  if (state.audioProc) return { ok: true, device: state.audioDevice };

  const ffmpeg = await which('ffmpeg');
  if (!ffmpeg) return { ok: false, error: '未找到 ffmpeg，无法采集系统声音（sudo apt install ffmpeg）' };

  const monitor = await getMonitorSource();
  if (!monitor) return { ok: false, error: '未检测到 PulseAudio / PipeWire 默认输出设备' };

  return new Promise((resolve) => {
    const args = [
      '-nostdin', '-hide_banner', '-loglevel', 'error',
      '-f', 'pulse', '-i', monitor,
      '-ac', '2', '-ar', '48000',
      '-c:a', 'aac', '-profile:a', 'aac_low', '-b:a', '128k',
      '-f', 'adts', 'pipe:1',
    ];
    let proc;
    try {
      proc = spawn(ffmpeg, args, { stdio: ['ignore', 'pipe', 'pipe'] });
    } catch (e) {
      return resolve({ ok: false, error: '启动 ffmpeg 失败：' + e.message });
    }

    let settled = false;
    let errBuf = '';
    const split = makeAdtsSplitter((frame) => {
      if (win && !win.isDestroyed()) win.webContents.send('audio:chunk', frame);
    });

    proc.stdout.on('data', (d) => split(d));
    proc.stderr.on('data', (d) => {
      errBuf += d.toString();
      if (errBuf.length > 4000) errBuf = errBuf.slice(-2000);
    });
    proc.on('error', (e) => {
      if (!settled) { settled = true; resolve({ ok: false, error: 'ffmpeg 启动失败：' + e.message }); }
      else if (win && !win.isDestroyed() && !state.audioStopping) win.webContents.send('audio:error', '系统声音中断');
    });
    proc.on('exit', (code) => {
      if (state.audioProc === proc) state.audioProc = null;
      if (!settled) {
        settled = true;
        const msg = errBuf.trim().split('\n').slice(-2).join(' ') || ('ffmpeg 退出码 ' + code);
        resolve({ ok: false, error: '系统声音采集失败：' + msg });
      } else if (win && !win.isDestroyed() && state.live && !state.audioStopping) {
        win.webContents.send('audio:error', '系统声音采集中断');
      }
    });

    state.audioProc = proc;
    state.audioDevice = monitor;

    // ffmpeg 抓流约 200~400ms 才出首帧，稍等确认没立即报错
    setTimeout(() => {
      if (!settled && proc.exitCode === null) {
        settled = true;
        resolve({ ok: true, device: monitor });
      }
    }, 450);
  });
}

function stopAudio() {
  state.audioStopping = true;
  if (state.audioProc) {
    try { state.audioProc.kill('SIGTERM'); } catch (e) { /* ignore */ }
    state.audioProc = null;
  }
  state.audioDevice = '';
  setTimeout(() => { state.audioStopping = false; }, 400);
}

ipcMain.handle('audio:start', () => startAudio());
ipcMain.handle('audio:stop', () => { stopAudio(); return true; });
ipcMain.handle('audio:probe', async () => {
  const ffmpeg = await which('ffmpeg');
  if (!ffmpeg) return { ok: false, error: '需要 ffmpeg 才能共享系统声音' };
  const monitor = await getMonitorSource();
  if (!monitor) return { ok: false, error: '未检测到默认音频输出设备' };
  return { ok: true, device: monitor };
});

// ---------------------------------------------------------------- 悬浮窗 IPC
ipcMain.on('overlay:state', (e, s) => {
  state.lastState = s;
  state.live = !!(s && s.live);
  if (overlayWin && !overlayWin.isDestroyed()) overlayWin.webContents.send('overlay:state', s);
});

ipcMain.on('overlay:thumb', (e, dataUrl) => {
  state.lastThumb = dataUrl;
  if (overlayWin && !overlayWin.isDestroyed() && overlayWin.isVisible()) {
    overlayWin.webContents.send('overlay:thumb', dataUrl);
  }
});

ipcMain.on('overlay:toggle', (e, force) => { toggleOverlay(force); });

ipcMain.on('overlay:resize', (e, { w, h }) => {
  if (!overlayWin || overlayWin.isDestroyed()) return;
  const b = overlayWin.getBounds();
  const area = screen.getDisplayMatching(b).workArea;
  const W = Math.max(120, Math.min(420, Math.round(w)));
  const H = Math.max(34, Math.min(300, Math.round(h)));
  // 以右上角为锚点收缩，避免折叠时窗口跳到屏幕外
  let x = b.x + (b.width - W);
  let y = b.y;
  x = Math.max(area.x, Math.min(area.x + area.width - W, x));
  y = Math.max(area.y, Math.min(area.y + area.height - H, y));
  overlayWin.setBounds({ x, y, width: W, height: H });
});

ipcMain.on('overlay:moveby', (e, { dx, dy }) => {
  if (!overlayWin || overlayWin.isDestroyed()) return;
  const b = overlayWin.getBounds();
  overlayWin.setBounds({ x: Math.round(b.x + dx), y: Math.round(b.y + dy), width: b.width, height: b.height });
});

ipcMain.on('overlay:action', (e, action) => {
  if (action === 'main') {
    if (win) { win.show(); win.focus(); }
  } else if (action === 'stop') {
    if (win) { win.show(); win.focus(); win.webContents.send('app:stop'); }
  } else if (action === 'close') {
    toggleOverlay(false);
  }
});

ipcMain.on('tray:tooltip', (e, text) => {
  if (tray) { try { tray.setToolTip(String(text || 'StreamCast').slice(0, 120)); } catch (e2) {} }
});

// ---------------------------------------------------------------- 生命周期
app.whenReady().then(() => {
  Menu.setApplicationMenu(null);

  // 摄像头权限：桌面端默认放行本应用自己的页面
  session.defaultSession.setPermissionRequestHandler((wc, permission, callback) => {
    const allowed = ['media', 'display-capture', 'audioCapture', 'videoCapture'];
    callback(allowed.includes(permission));
  });

  // 屏幕共享：用渲染进程选中的源，缺省主屏
  session.defaultSession.setDisplayMediaRequestHandler(async (request, callback) => {
    try {
      const sources = await desktopCapturer.getSources({ types: ['screen', 'window'] });
      if (!sources.length) return callback({});
      const pick = sources.find((s) => s.id === state.selectedSourceId) || sources[0];
      callback({ video: pick });
    } catch (e) {
      callback({});
    }
  }, { useSystemPicker: false });

  createWindow();
  createTray();

  // 全局快捷键：F9 开/停，F10 悬浮窗（Wayland 下可能被系统拦截）
  try {
    globalShortcut.register('F9', () => {
      if (win) { win.show(); win.focus(); win.webContents.send('app:toggle'); }
    });
    globalShortcut.register('F10', () => { toggleOverlay(); });
  } catch (e) { /* ignore */ }

  app.on('activate', () => {
    if (BrowserWindow.getAllWindows().length === 0) createWindow();
  });
});

app.on('second-instance', () => {
  if (win) {
    if (win.isMinimized()) win.restore();
    win.show();
    win.focus();
  }
});

app.on('before-quit', () => { quitting = true; stopAudio(); });

app.on('will-quit', () => {
  globalShortcut.unregisterAll();
  stopAudio();
});

app.on('window-all-closed', () => {
  if (process.platform !== 'darwin') app.quit();
});
