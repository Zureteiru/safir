// Safir fix server (Cloudflare Worker + KV). See server/README.md.
//
//   GET  /v1/fix/<title id>   the title's signed fix file (text), 404 when there is none
//   POST /v1/report           a debug report from Safir (opt-in on the console), text, <= 4 KB
//   GET  /                    a short note
//
// Fixes are signed on the owner's PC (tools/fixes/safir_fixes.js); this Worker only stores and
// serves them, so it never holds a key. Reports keep no IP address; each expires after 90 days.
// Plain HTTP is served on purpose: the console has no TLS, and fixes are checked by signature.

const REPORT_MAX = 4096;
// The free plan allows 1000 KV writes a day; a report takes 2 (counter + report), so 300 a day
// leaves room for publishing fixes.
const REPORTS_PER_DAY = 300;
const REPORT_TTL = 90 * 24 * 3600;

function text(body, status = 200, extra = {}) {
  return new Response(body, {
    status,
    headers: { 'content-type': 'text/plain; charset=utf-8', 'cache-control': 'no-store', ...extra },
  });
}

async function getFix(env, tid) {
  if (!/^[0-9A-F]{16}$/.test(tid)) return text('bad title id\n', 400);
  const fix = await env.FIXES.get('fix:' + tid);
  if (fix === null) return text('no fix\n', 404);
  return text(fix);
}

async function postReport(request, env) {
  const len = Number(request.headers.get('content-length') || '0');
  if (len > REPORT_MAX) return text('too long\n', 413);
  const body = await request.text();
  if (body.length === 0 || body.length > REPORT_MAX) return text('bad size\n', 400);
  const m = /^title ([0-9A-F]{16})$/m.exec(body);
  if (!m) return text('no title line\n', 400);
  const day = new Date().toISOString().slice(0, 10);
  const countKey = 'count:' + day;
  const count = Number((await env.FIXES.get(countKey)) || '0');
  if (count >= REPORTS_PER_DAY) return text('daily limit\n', 429);
  await env.FIXES.put(countKey, String(count + 1), { expirationTtl: 3 * 24 * 3600 });
  const id = new Date().toISOString().replace(/[:.]/g, '-') + '-' + crypto.randomUUID().slice(0, 8);
  await env.FIXES.put('report:' + m[1] + ':' + id, body, { expirationTtl: REPORT_TTL });
  return text('ok\n');
}

// Only mirror the fixed dictionary assets. The console verifies the signed
// manifest and every hash. Never forward caller headers or arbitrary URLs.
async function dictionary(file) {
  const tag = 'dictionaries-2026121301';
  const src = 'https://github.com/Zureteiru/safir/releases/download/' + tag + '/' + file;
  const result = await fetch(src, { redirect: 'follow', cf: {cacheEverything: true, cacheTtl: 3600} });
  if (result.status !== 200) return text('dictionary unavailable\n', 503);
  return new Response(result.body, { headers: {
    'content-type': 'application/octet-stream', 'cache-control': 'no-store, no-transform',
  }});
}

// Software updates. The manifest comes from the latest GitHub release (short cache, so a new
// release reaches consoles within a minute); the overlay itself from its fixed app-<version> tag.
// The console checks the signed manifest and the overlay's SHA-256.
async function app(version) {
  const base = 'https://github.com/Zureteiru/safir/releases/';
  const src = version ? base + 'download/app-' + version + '/safir.ovl' : base + 'latest/download/safir-manifest.bin';
  const result = await fetch(src, { redirect: 'follow', cf: {cacheEverything: true, cacheTtl: version ? 3600 : 60} });
  if (result.status !== 200) return text('update unavailable\n', 503);
  return new Response(result.body, { headers: {
    'content-type': 'application/octet-stream', 'cache-control': 'no-store, no-transform',
  }});
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const asset = /^\/v1\/dictionaries\/(manifest\.bin|dict\.bin|pitch\.bin|credits\.txt)$/.exec(url.pathname);
    if (request.method === 'GET' && asset) return dictionary(asset[1]);
    const update = /^\/v1\/app\/(?:manifest\.bin|(20\d{8})\/safir\.ovl)$/.exec(url.pathname);
    if (request.method === 'GET' && update) return app(update[1]);
    const fix = /^\/v1\/fix\/([0-9A-Fa-f]{16})$/.exec(url.pathname);
    if (request.method === 'GET' && fix) return getFix(env, fix[1].toUpperCase());
    if (request.method === 'POST' && url.pathname === '/v1/report') return postReport(request, env);
    if (request.method === 'GET' && url.pathname === '/') return text('Safir hook fix server.\n');
    return text('not found\n', 404);
  },
};
