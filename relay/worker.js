// WASD Launcher push relay: a Cloudflare Worker with one Durable Object per launcher ("device").
//
// A site's push subscription made in the launcher points here:
//   https://<relay>/p/<device>.<subscription>
// A site's server sends its Web Push message there as to any push service (RFC 8030, VAPID, aes128gcm).
// The relay keeps the message until the launcher connects (WebSocket /ws) and hands it over.
// It sees only encrypted bytes, the keys stay in the launcher.
//
// Deployed by deploy.ps1 next to this file.
import { DurableObject } from 'cloudflare:workers';

const ID = /^[A-Za-z0-9_-]{16,64}$/;          // device id, device key, subscription id: random base64url
const VAPID_KEY = /^[A-Za-z0-9_-]{80,100}$/;  // the site's public key (65 bytes, base64url)
const MAX_BODY = 4096 + 512;                  // a push message is at most 4096 bytes, plus the encryption header
const MAX_TTL = 7 * 86400;                    // seconds a message waits for the launcher at most
const MAX_QUEUE = 200;                        // waiting messages per launcher, the oldest are dropped
const MAX_SUBS = 200;                         // subscriptions per launcher
const IDLE_DAYS = 90;                         // a launcher not seen for this long is forgotten

const b64 = bytes => { let s = ''; for (const b of bytes) s += String.fromCharCode(b); return btoa(s).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, ''); };
const unb64 = text => Uint8Array.from(atob(text.replace(/-/g, '+').replace(/_/g, '/')), c => c.charCodeAt(0));
const sha256 = async text => b64(new Uint8Array(await crypto.subtle.digest('SHA-256', new TextEncoder().encode(text))));

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const push = /^\/p\/([^./]+)\.([^./]+)$/.exec(url.pathname);
    if (push && ID.test(push[1]) && ID.test(push[2])) {
      if (request.method !== 'POST') return new Response('Method not allowed\n', { status: 405, headers: { Allow: 'POST' } });
      if (Number(request.headers.get('Content-Length') || 0) > MAX_BODY) return new Response('Payload too large\n', { status: 413 });
      return env.DEVICE.get(env.DEVICE.idFromName(push[1])).fetch(request);
    }
    if (url.pathname === '/ws') {
      const device = url.searchParams.get('device') || '', key = url.searchParams.get('key') || '';
      if (!ID.test(device) || !ID.test(key) || (request.headers.get('Upgrade') || '').toLowerCase() !== 'websocket') return new Response('Bad request\n', { status: 400 });
      return env.DEVICE.get(env.DEVICE.idFromName(device)).fetch(request);
    }
    if (url.pathname === '/') return new Response('WASD Launcher push relay\n', { headers: { 'Content-Type': 'text/plain; charset=utf-8' } });
    return new Response('Not found\n', { status: 404 });
  },
};

// The site's server proves it owns the key the subscription was made with (RFC 8292).
async function vapidOk(request, key, audience) {
  try {
    let token = '', sent = '';
    const auth = request.headers.get('Authorization') || '';
    const vapid = /^vapid\s+(.+)$/i.exec(auth), old = /^WebPush\s+(\S+)$/i.exec(auth);
    if (vapid) for (const part of vapid[1].split(',')) { const i = part.indexOf('='); const name = part.slice(0, i).trim(), value = part.slice(i + 1).trim(); if (name === 't') token = value; if (name === 'k') sent = value; }
    else if (old) { token = old[1]; sent = (/p256ecdsa=([A-Za-z0-9_-]+)/.exec(request.headers.get('Crypto-Key') || '') || [])[1] || ''; }
    if (!token || sent.replace(/=+$/, '') !== key) return false;
    const [head, claims, sign] = token.split('.');
    const c = JSON.parse(new TextDecoder().decode(unb64(claims))), now = Date.now() / 1000;
    if (c.aud !== audience || !(c.exp > now) || c.exp > now + 86400 + 300) return false;
    const pub = await crypto.subtle.importKey('raw', unb64(key), { name: 'ECDSA', namedCurve: 'P-256' }, false, ['verify']);
    return await crypto.subtle.verify({ name: 'ECDSA', hash: 'SHA-256' }, pub, unb64(sign), new TextEncoder().encode(head + '.' + claims));
  } catch (e) { return false; }
}

// Storage of one launcher: "key" = hash of its key, "s:<id>" = a subscription { key: the site's VAPID key or '' },
// "m:<number>" = a waiting message { sub, body, exp }, "n" = the last message number.
export class Device extends DurableObject {
  constructor(ctx, env) {
    super(ctx, env);
    ctx.setWebSocketAutoResponse(new WebSocketRequestResponsePair('ping', 'pong'));   // keep-alive without waking the object
  }

  async fetch(request) {
    const url = new URL(request.url);
    return url.pathname === '/ws' ? this.connect(url.searchParams.get('key')) : this.push(request, url);
  }

  // The launcher connects. The first launcher that subscribes with a device id owns it, another key is refused.
  async connect(key) {
    const st = this.ctx.storage, hash = await sha256(key), owner = await st.get('key');
    if (owner && owner !== hash) return new Response('Forbidden\n', { status: 403 });
    for (const old of this.ctx.getWebSockets()) try { old.close(1000, 'replaced'); } catch (e) {}
    const pair = new WebSocketPair();
    this.ctx.acceptWebSocket(pair[1]);
    pair[1].serializeAttachment({ hash });
    if (owner) {
      await st.setAlarm(Date.now() + IDLE_DAYS * 86400000);
      const now = Date.now();
      for (const [name, m] of await st.list({ prefix: 'm:' })) {
        if (m.exp < now) await st.delete(name); else pair[1].send(JSON.stringify({ t: 'push', n: name.slice(2), sub: m.sub, body: m.body }));
      }
    }
    return new Response(null, { status: 101, webSocket: pair[0] });
  }

  // From the launcher: { t: 'sub', id, key } a new subscription, { t: 'unsub', id }, { t: 'ack', n } a message arrived.
  async webSocketMessage(ws, text) {
    let m;
    try { m = JSON.parse(typeof text === 'string' ? text : ''); } catch (e) { return; }
    if (!m) return;
    const st = this.ctx.storage, hash = (ws.deserializeAttachment() || {}).hash, owner = await st.get('key');
    if (owner && owner !== hash) return;
    if (m.t === 'ack' && typeof m.n === 'string' && /^\d{1,16}$/.test(m.n)) await st.delete('m:' + m.n);
    else if (m.t === 'sub' && ID.test(m.id) && (m.key === '' || VAPID_KEY.test(m.key))) {
      const subs = await st.list({ prefix: 's:' });
      if (subs.size >= MAX_SUBS && !subs.has('s:' + m.id)) { ws.send(JSON.stringify({ t: 'no', id: m.id })); return; }
      if (!owner) await st.put('key', hash);
      await st.put('s:' + m.id, { key: m.key });
      await st.setAlarm(Date.now() + IDLE_DAYS * 86400000);
      ws.send(JSON.stringify({ t: 'ok', id: m.id }));
    } else if (m.t === 'unsub' && ID.test(m.id)) {
      await st.delete('s:' + m.id);
      ws.send(JSON.stringify({ t: 'ok', id: m.id }));
    }
  }

  webSocketClose(ws, code) { try { ws.close(code === 1005 || code === 1006 ? 1000 : code, ''); } catch (e) {} }

  // A site's server sends a push message.
  async push(request, url) {
    const st = this.ctx.storage, subId = url.pathname.split('.').pop();
    const sub = await st.get('s:' + subId);
    if (!sub) return new Response('Gone\n', { status: 410 });   // the server drops the subscription
    const body = new Uint8Array(await request.arrayBuffer());
    if (body.length > MAX_BODY) return new Response('Payload too large\n', { status: 413 });
    if (body.length && (request.headers.get('Content-Encoding') || '').toLowerCase() !== 'aes128gcm') return new Response('Content-Encoding must be aes128gcm\n', { status: 415 });
    if (sub.key && !(await vapidOk(request, sub.key, url.origin))) return new Response('VAPID check failed\n', { status: 403 });
    const asked = parseInt(request.headers.get('TTL') || '', 10);
    const ttl = Math.min(isNaN(asked) || asked < 0 ? 86400 : asked, MAX_TTL);
    const sockets = this.ctx.getWebSockets();
    if (ttl || sockets.length) {   // TTL 0 = only if the launcher is connected now
      const n = ((await st.get('n')) || 0) + 1, name = 'm:' + String(n).padStart(12, '0'), text = b64(body);
      await st.put({ n, [name]: { sub: subId, body: text, exp: Date.now() + Math.max(ttl, 60) * 1000 } });
      const all = await st.list({ prefix: 'm:' });
      if (all.size > MAX_QUEUE) await st.delete([...all.keys()].slice(0, all.size - MAX_QUEUE));
      for (const ws of sockets) try { ws.send(JSON.stringify({ t: 'push', n: name.slice(2), sub: subId, body: text })); } catch (e) {}
    }
    return new Response(null, { status: 201, headers: { Location: url.origin + '/m/' + Date.now(), TTL: String(ttl) } });
  }

  async alarm() {
    if (this.ctx.getWebSockets().length) await this.ctx.storage.setAlarm(Date.now() + IDLE_DAYS * 86400000);
    else await this.ctx.storage.deleteAll();
  }
}
