#!/usr/bin/env node
// Zero-dependency static server + /api/* proxy for the IronBus (dev-can-pci) CAN Bus & IRQ Latency Analyzer.
// Usage: QNX_URL=http://127.0.0.1:8080 PORT=3000 node web/server.mjs

import http from 'node:http';
import https from 'node:https';
import { readFile } from 'node:fs/promises';
import { extname, join, normalize, resolve } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const DEFAULT_ROOT = fileURLToPath(new URL('.', import.meta.url));

const MIME_TYPES = {
  '.html': 'text/html; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.svg': 'image/svg+xml',
  '.png': 'image/png',
  '.ico': 'image/x-icon',
};

export function createAnalyzerServer({
  targetUrl = process.env.QNX_URL || 'http://127.0.0.1:8080',
  rootDir = DEFAULT_ROOT,
  proxyTimeoutMs = 8000,
} = {}) {
  const target = new URL(targetUrl);
  const root = resolve(rootDir);
  const client = target.protocol === 'https:' ? https : http;

  return http.createServer(async (req, res) => {
    const reqUrl = req.url || '/';

    if (reqUrl.startsWith('/api/')) {
      if (req.method === 'OPTIONS') {
        res.writeHead(204, {
          'access-control-allow-origin': '*',
          'access-control-allow-methods': 'GET, POST, OPTIONS',
          'access-control-allow-headers': 'Content-Type',
          'cache-control': 'no-store',
        });
        res.end();
        return;
      }

      const upstreamOpts = {
        hostname: target.hostname,
        port: target.port || (target.protocol === 'https:' ? 443 : 80),
        path: reqUrl,
        method: req.method || 'GET',
        headers: {
          accept: 'application/json',
          connection: 'close',
        },
        timeout: proxyTimeoutMs,
      };

      const up = client.request(upstreamOpts, (upRes) => {
        res.writeHead(upRes.statusCode || 502, {
          'content-type': upRes.headers['content-type'] || 'application/json; charset=utf-8',
          'cache-control': 'no-store',
          'access-control-allow-origin': '*',
        });
        upRes.on('error', () => {
          if (!res.destroyed) res.destroy();
        });
        upRes.pipe(res);
      });

      up.on('timeout', () => {
        up.destroy(new Error(`gateway timed out after ${proxyTimeoutMs}ms`));
      });

      up.on('error', (err) => {
        if (res.headersSent || res.destroyed) {
          if (!res.destroyed) res.destroy();
          return;
        }
        res.writeHead(502, {
          'content-type': 'application/json; charset=utf-8',
          'cache-control': 'no-store',
        });
        res.end(
          JSON.stringify({
            ok: false,
            offline: true,
            error: 'QNX can_gateway unreachable',
            detail: err.message,
            target: target.href,
          }),
        );
      });

      req.pipe(up);
      return;
    }

    if (req.method !== 'GET' && req.method !== 'HEAD') {
      res.writeHead(405, { 'content-type': 'text/plain; charset=utf-8' });
      res.end('Method Not Allowed');
      return;
    }

    let rawPath;
    try {
      rawPath = decodeURIComponent(reqUrl.split('?')[0]);
    } catch {
      res.writeHead(400, { 'content-type': 'text/plain; charset=utf-8' });
      res.end('Bad Request');
      return;
    }

    const rel = rawPath === '/' ? 'index.html' : rawPath.replace(/^\/+/, '');
    const normalized = normalize(rel);
    const fullPath = resolve(root, normalized);

    if (
      !fullPath.startsWith(root + '/') &&
      fullPath !== root
    ) {
      res.writeHead(404, { 'content-type': 'text/plain; charset=utf-8' });
      res.end('Not Found');
      return;
    }

    if (fullPath.endsWith('.mjs')) {
      res.writeHead(404, { 'content-type': 'text/plain; charset=utf-8' });
      res.end('Not Found');
      return;
    }

    try {
      const body = await readFile(fullPath);
      const ext = extname(fullPath).toLowerCase();
      res.writeHead(200, {
        'content-type': MIME_TYPES[ext] || 'application/octet-stream',
        'cache-control': 'no-store',
      });
      if (req.method === 'HEAD') {
        res.end();
      } else {
        res.end(body);
      }
    } catch {
      res.writeHead(404, { 'content-type': 'text/plain; charset=utf-8' });
      res.end('Not Found');
    }
  });
}

const isMain =
  process.argv[1] && import.meta.url === pathToFileURL(resolve(process.argv[1])).href;

if (isMain) {
  const host = process.env.HOST || '127.0.0.1';
  const port = Number(process.env.PORT || 3000);
  const targetUrl = process.env.QNX_URL || 'http://127.0.0.1:8080';
  const server = createAnalyzerServer({ targetUrl });
  server.listen(port, host, () => {
    console.log(`IronBus (dev-can-pci) CAN Analyzer listening on http://${host}:${port} -> ${targetUrl}`);
  });
}
