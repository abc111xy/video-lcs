'use strict';

/**
 * 分享码
 * ---------------------------------------------------------------
 * 用途：部分平台会拦截/折叠站外链接，链接发不出去。分享码把
 * 「中继地址 + 房间号」压缩成 6 位短码，口头、短信、微信里都能传。
 *
 * 设计要点：
 *  - 字母表去掉 0 O 1 I L，避免手抄混淆；展示成 ABC-123 三段式；
 *  - 强制至少含 1 个字母，这样「6 位纯数字」仍可视为房间号，不会歧义；
 *  - 不落库：分享码与房间同生命周期，进程重启即失效，避免脏数据；
 *  - 查询按 IP 限流，防止把 32^6 的空间逐个试出来。
 */

const crypto = require('crypto');

const ALPHABET = '23456789ABCDEFGHJKMNPQRSTUVWXYZ'; // 32 个字符
const CODE_LEN = 6;
const TTL_MS = 24 * 60 * 60 * 1000;          // 分享码最长有效 24 小时
const OFFLINE_GRACE_MS = 30 * 60 * 1000;     // 下播后保留 30 分钟，便于观众看到「已结束」
const MAX_CODES = 20000;                     // 内存上限，超出按最久未用淘汰
const LOOKUP_WINDOW_MS = 60 * 1000;
const LOOKUP_PER_WINDOW = 30;                // 单 IP 每分钟最多查 30 次

/** code -> { code, display, room, live, title, owner, createdAt, expiresAt, lastAt } */
const byCode = new Map();
/** room -> code */
const byRoom = new Map();
/** ip -> { count, resetAt } */
const hits = new Map();

function normalize(raw) {
  return String(raw == null ? '' : raw)
    .toUpperCase()
    .replace(/[^0-9A-Z]/g, '');
}

/** 是否长得像分享码（6 位、字符合法、且至少一个字母） */
function isCode(raw) {
  const s = normalize(raw);
  if (s.length !== CODE_LEN) return false;
  if (!/[A-Z]/.test(s)) return false;
  for (const ch of s) if (!ALPHABET.includes(ch)) return false;
  return true;
}

function format(code) {
  return code.slice(0, 3) + '-' + code.slice(3);
}

function randomCode() {
  const bytes = crypto.randomBytes(CODE_LEN);
  let s = '';
  // 用取模而不是位与：码表长度改动时不会越界（越界会拼出 "undefined"）
  for (let i = 0; i < CODE_LEN; i++) s += ALPHABET[bytes[i] % ALPHABET.length];
  return s;
}

function uniqueCode() {
  for (let i = 0; i < 16; i++) {
    const c = randomCode();
    // 至少一个字母：与纯数字房间号区分开
    if (!/[A-Z]/.test(c)) continue;
    if (!byCode.has(c)) return c;
  }
  return randomCode();
}

function purgeIfNeeded() {
  const now = Date.now();
  for (const [code, rec] of byCode) {
    if (rec.expiresAt <= now) {
      byCode.delete(code);
      if (byRoom.get(rec.room) === code) byRoom.delete(rec.room);
    }
  }
  if (byCode.size <= MAX_CODES) return;
  // 仍然超限：按最后使用时间淘汰最旧的一批
  const list = [...byCode.values()].sort((a, b) => a.lastAt - b.lastAt);
  for (const rec of list.slice(0, byCode.size - MAX_CODES)) {
    byCode.delete(rec.code);
    if (byRoom.get(rec.room) === rec.code) byRoom.delete(rec.room);
  }
}

/**
 * 为主播签发（或复用）分享码。
 * 同一个房间反复开播沿用同一个码，观众不用每次重新要；
 * 只有超时被回收后才会换新码。
 */
function issue(room, meta) {
  const roomId = String(room || '').trim();
  if (!roomId) return null;
  const now = Date.now();

  const existing = byRoom.get(roomId);
  if (existing) {
    const rec = byCode.get(existing);
    if (rec && rec.expiresAt > now) {
      rec.live = true;
      rec.expiresAt = now + TTL_MS;
      rec.lastAt = now;
      if (meta) {
        if (meta.title != null) rec.title = String(meta.title).slice(0, 40);
        if (meta.owner != null) rec.owner = String(meta.owner).slice(0, 20);
      }
      return rec;
    }
    byRoom.delete(roomId);
  }

  const code = uniqueCode();
  const rec = {
    code,
    display: format(code),
    room: roomId,
    live: true,
    title: meta && meta.title ? String(meta.title).slice(0, 40) : '',
    owner: meta && meta.owner ? String(meta.owner).slice(0, 20) : '',
    createdAt: now,
    lastAt: now,
    expiresAt: now + TTL_MS,
  };
  byCode.set(code, rec);
  byRoom.set(roomId, code);
  purgeIfNeeded();
  return rec;
}

/** 解析分享码；不存在或过期返回 null */
function resolve(raw) {
  if (!isCode(raw)) return null;
  const code = normalize(raw);
  const rec = byCode.get(code);
  if (!rec) return null;
  if (rec.expiresAt <= Date.now()) {
    byCode.delete(code);
    if (byRoom.get(rec.room) === code) byRoom.delete(rec.room);
    return null;
  }
  rec.lastAt = Date.now();
  return rec;
}

/** 主播下播：码继续保留一段时间，但标记为未开播，观众能看到明确提示 */
function release(room) {
  const roomId = String(room || '').trim();
  if (!roomId) return;
  const code = byRoom.get(roomId);
  if (!code) return;
  const rec = byCode.get(code);
  if (!rec) return;
  rec.live = false;
  rec.lastAt = Date.now();
  rec.expiresAt = Math.min(rec.expiresAt, Date.now() + OFFLINE_GRACE_MS);
}

/** 查询限流：单 IP 每分钟 30 次，超出直接拒绝，避免穷举 */
function allowLookup(ip) {
  const key = String(ip || 'unknown');
  const now = Date.now();
  let h = hits.get(key);
  if (!h || h.resetAt <= now) {
    h = { count: 0, resetAt: now + LOOKUP_WINDOW_MS };
    hits.set(key, h);
  }
  h.count++;
  if (hits.size > 5000) {
    for (const [k, v] of hits) if (v.resetAt <= now) hits.delete(k);
  }
  return h.count <= LOOKUP_PER_WINDOW;
}

function stats() {
  return { total: byCode.size, live: [...byCode.values()].filter((r) => r.live).length };
}

// 定期清理，避免长期运行后 Map 里全是过期码
const timer = setInterval(purgeIfNeeded, 10 * 60 * 1000);
if (timer.unref) timer.unref();

module.exports = { issue, resolve, release, allowLookup, isCode, normalize, format, stats };
