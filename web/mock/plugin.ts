/* Vite plugin: serves the mock device (device.ts) under /api and /ws, in the dev server
   (`npm run dev:mock`) and in the preview server (`npm run preview:mock`, used by the browser
   tests). While the mock "reboots" it answers nothing, as the real one. */
import { readdirSync, readFileSync } from 'node:fs';
import type { IncomingMessage, Server as HttpServer } from 'node:http';
import type { Http2SecureServer } from 'node:http2';
import type { Duplex } from 'node:stream';
import type { Connect, Plugin } from 'vite';
import { WebSocketServer, type WebSocket } from 'ws';
import { hostAllowed, MockDevice } from './device.ts';

/** The built-in charge profiles: the files in profiles/ at the top of the repository, as the
    firmware builds them in. */
function loadProfiles(): unknown[] {
  const dir = new URL('../../profiles/', import.meta.url);
  try {
    return readdirSync(dir)
      .filter((f) => f.endsWith('.json'))
      .sort()
      .map((f) => JSON.parse(readFileSync(new URL(f, dir), 'utf8')) as unknown);
  } catch (e) {
    console.warn(`mock: the charge profiles could not be read (${String(e)})`);
    return [];
  }
}

/** The built-in example programs: the files in programs/ at the top of the repository, as the
    firmware builds them in, with the id "builtin:<file name>". */
function loadPrograms(): { id: string; program: unknown }[] {
  const dir = new URL('../../programs/', import.meta.url);
  try {
    return readdirSync(dir)
      .filter((f) => f.endsWith('.json'))
      .sort()
      .map((f) => ({ id: `builtin:${f.replace(/\.json$/, '')}`, program: JSON.parse(readFileSync(new URL(f, dir), 'utf8')) as unknown }));
  } catch (e) {
    console.warn(`mock: the example programs could not be read (${String(e)})`);
    return [];
  }
}

function readBody(req: IncomingMessage): Promise<Buffer> {
  return new Promise((resolve, reject) => {
    const parts: Buffer[] = [];
    req.on('data', (c: Buffer) => parts.push(c));
    req.on('end', () => resolve(Buffer.concat(parts)));
    req.on('error', reject);
  });
}

function attach(middlewares: Connect.Server, httpServer: HttpServer | Http2SecureServer | null, dev: MockDevice): void {
  middlewares.use((req, res, next) => {
    const url = new URL(req.url ?? '/', 'http://mock');
    if (!url.pathname.startsWith('/api/')) return next();
    if (dev.isDown()) {
      // rebooting: no answer at all
      req.socket.destroy();
      return;
    }
    const host = req.headers.host ?? '';
    const csrf = req.headers['x-rd6024'] === '1';
    if (req.method === 'POST' && url.pathname === '/api/ota/upload') {
      // like the firmware: host, header, admin and the 409 checks answer before the file is read
      const pre = !hostAllowed(host) || !csrf ? dev.handle({ method: 'POST', path: url.pathname, query: {}, host, csrf }) : dev.otaPrecheck(req.headers.cookie);
      if (pre) {
        res.statusCode = pre.status;
        res.setHeader('Content-Type', 'application/json');
        res.setHeader('Cache-Control', 'no-store');
        res.setHeader('Connection', 'close');
        res.end(JSON.stringify(pre.body));
        return;
      }
    }
    void readBody(req).then((raw) => {
      let body: unknown;
      const json = (req.headers['content-type'] ?? '').includes('application/json');
      if (json && raw.length) {
        try {
          body = JSON.parse(raw.toString('utf8'));
        } catch {
          res.statusCode = 400;
          res.setHeader('Content-Type', 'application/json');
          res.end(JSON.stringify({ error: 'The request was not valid JSON.' }));
          return;
        }
      }
      const r = dev.handle({
        method: req.method ?? 'GET',
        path: url.pathname,
        query: Object.fromEntries(url.searchParams),
        body,
        rawLength: json ? undefined : raw.length,
        cookie: req.headers.cookie,
        csrf,
        host,
      });
      res.statusCode = r.status;
      if (r.bin !== undefined) {
        for (const [k, v] of Object.entries(r.headers ?? {})) res.setHeader(k, v);
        res.end(Buffer.from(r.bin));
        return;
      }
      if (r.text !== undefined) {
        // a file (the result CSV): its own Content-Type and Content-Disposition
        for (const [k, v] of Object.entries(r.headers ?? {})) res.setHeader(k, v);
        res.end(r.text);
        return;
      }
      for (const [k, v] of Object.entries(r.headers ?? {})) res.setHeader(k, v);
      res.setHeader('Content-Type', 'application/json');
      res.end(r.body === undefined ? '' : JSON.stringify(r.body));
    });
  });

  if (!httpServer) return;
  const wss = new WebSocketServer({ noServer: true });
  const clients = new Set<WebSocket>();
  (httpServer as HttpServer).on('upgrade', (req: IncomingMessage, socket: Duplex, head: Buffer) => {
    const path = new URL(req.url ?? '/', 'http://mock').pathname;
    if (path !== '/ws') return; // Vite's own HMR socket
    if (dev.isDown() || !hostAllowed(req.headers.host ?? '')) {
      socket.destroy();
      return;
    }
    wss.handleUpgrade(req, socket, head, (ws) => {
      clients.add(ws);
      ws.send(JSON.stringify(dev.snapshot()));
      ws.on('message', (data) => {
        let m: { type?: string };
        try {
          m = JSON.parse(String(data)) as { type?: string };
        } catch {
          return;
        }
        if (m.type === 'stop') dev.stop('web page (WebSocket)');
        else if (m.type === 'ping') ws.send(JSON.stringify({ type: 'pong' }));
      });
      ws.on('close', () => clients.delete(ws));
    });
  });

  const timer = setInterval(() => {
    dev.tick();
    if (dev.isDown()) {
      for (const c of clients) c.terminate();
      clients.clear();
      return;
    }
    const msgs = dev.drain();
    if (!msgs.length) return;
    const texts = msgs.map((m) => JSON.stringify(m));
    for (const c of clients) if (c.readyState === c.OPEN) for (const t of texts) c.send(t);
  }, 200);
  timer.unref?.();
  httpServer.on('close', () => clearInterval(timer));
}

export function mockDevicePlugin(): Plugin {
  // Like a new controller the PIN is off (D17); the browser tests run with it on (MOCK_PIN=on), since
  // they exercise the PIN prompts.
  const dev = new MockDevice({ profiles: loadProfiles(), programs: loadPrograms(), pinRequired: process.env.MOCK_PIN === 'on' });
  return {
    name: 'rd6024-mock-device',
    configureServer(server) {
      attach(server.middlewares, server.httpServer, dev);
    },
    configurePreviewServer(server) {
      attach(server.middlewares, server.httpServer, dev);
    },
  };
}
