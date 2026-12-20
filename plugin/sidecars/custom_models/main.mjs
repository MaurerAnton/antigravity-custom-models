// SPDX-License-Identifier: AGPL-3.0-only
import { readFileSync, statSync } from 'node:fs';
import { SidecarApp, Response } from 'sidecar_sdk';

const GATEWAY = (process.env.AGYCM_URL || 'http://127.0.0.1:24190').replace(/\/+$/, '');

async function proxyGateway(path, opts = {}, timeoutMs = 20000) {
  try {
    const res = await fetch(`${GATEWAY}${path}`, {
      ...opts,
      headers: { 'Content-Type': 'application/json', ...(opts.headers || {}) },
      signal: AbortSignal.timeout(timeoutMs),
    });
    const text = await res.text();
    let data;
    try { data = JSON.parse(text); } catch { data = { raw: text }; }
    return new Response(JSON.stringify(data), {
      status: res.status,
      contentType: 'application/json; charset=utf-8',
    });
  } catch (err) {
    return new Response(JSON.stringify({ offline: true, error: String(err?.message || err) }), {
      status: 503,
      contentType: 'application/json; charset=utf-8',
    });
  }
}

const HTML_PATH = new URL('./ui.html', import.meta.url);
let cache = { mtimeMs: -1, html: null };
function loadHtml() {
  const m = statSync(HTML_PATH).mtimeMs;
  if (cache.html === null || m !== cache.mtimeMs) {
    cache = { mtimeMs: m, html: readFileSync(HTML_PATH, 'utf8') };
  }
  return cache.html;
}

const app = new SidecarApp();
app.page('/', () => new Response(loadHtml(), {
  contentType: 'text/html; charset=utf-8',
  headers: { 'Cache-Control': 'no-store' },
}));

function register(route, handler, method = 'GET') {
  app.api(`/api${route}`, handler, method);
  app.api(`/api/v1${route}`, handler, method);
}

register('/overview', () => proxyGateway('/api/v1/overview'), 'GET');
register('/monitor', (data) => {
  const chat = data && typeof data.chat === 'string' ? data.chat : '';
  return proxyGateway('/api/v1/monitor' + (chat ? '?chat=' + encodeURIComponent(chat) : ''), {}, 5000);
}, 'GET');
register('/presets', () => proxyGateway('/api/v1/presets'), 'GET');
register('/config', () => proxyGateway('/api/v1/config'), 'GET');
register('/config', (data) => proxyGateway('/api/v1/config?sync=1', { method: 'PUT', body: JSON.stringify(data || {}) }), 'PUT');
register('/providers/test', (data) => proxyGateway('/api/v1/providers/test', { method: 'POST', body: JSON.stringify(data || {}) }, 45000), 'POST');
register('/providers/models', (data) => proxyGateway('/api/v1/providers/models', { method: 'POST', body: JSON.stringify(data || {}) }, 45000), 'POST');
register('/antigravity/sync', (data) => proxyGateway('/api/v1/antigravity/sync', { method: 'POST', body: JSON.stringify(data || {}) }), 'POST');
register('/metrics/reset', () => proxyGateway('/api/v1/metrics/reset', { method: 'POST', body: '{}' }), 'POST');
register('/breaker/reset', () => proxyGateway('/api/v1/breaker/reset', { method: 'POST', body: '{}' }), 'POST');
app.run();
