const { contextBridge, ipcRenderer } = require('electron');

contextBridge.exposeInMainWorld('ov', {
  onState: (cb) => ipcRenderer.on('overlay:state', (e, s) => cb(s)),
  onThumb: (cb) => ipcRenderer.on('overlay:thumb', (e, d) => cb(d)),
  resize: (w, h) => ipcRenderer.send('overlay:resize', { w, h }),
  moveBy: (dx, dy) => ipcRenderer.send('overlay:moveby', { dx, dy }),
  action: (a) => ipcRenderer.send('overlay:action', a),
});
