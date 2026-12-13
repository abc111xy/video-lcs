const { contextBridge, ipcRenderer } = require('electron');

contextBridge.exposeInMainWorld('desktop', {
  platform: process.platform,
  versions: {
    electron: process.versions.electron,
    chrome: process.versions.chrome,
    node: process.versions.node,
  },

  // 采集源
  listSources: () => ipcRenderer.invoke('sources:list'),
  selectSource: (id) => ipcRenderer.send('sources:select', id),

  // 系统声音（PulseAudio monitor → ffmpeg → ADTS）
  audio: {
    probe: () => ipcRenderer.invoke('audio:probe'),
    start: () => ipcRenderer.invoke('audio:start'),
    stop: () => ipcRenderer.invoke('audio:stop'),
    onChunk: (cb) => ipcRenderer.on('audio:chunk', (e, buf) => cb(new Uint8Array(buf))),
    onError: (cb) => ipcRenderer.on('audio:error', (e, msg) => cb(msg)),
  },

  // 悬浮窗
  overlay: {
    toggle: (force) => ipcRenderer.send('overlay:toggle', force),
    sendState: (s) => ipcRenderer.send('overlay:state', s),
    sendThumb: (dataUrl) => ipcRenderer.send('overlay:thumb', dataUrl),
  },

  // 托盘提示
  setTrayTip: (text) => ipcRenderer.send('tray:tooltip', text),

  // 快捷键 / 悬浮窗按钮回调
  onToggleKey: (cb) => ipcRenderer.on('app:toggle', () => cb()),
  onStopRequest: (cb) => ipcRenderer.on('app:stop', () => cb()),
});
