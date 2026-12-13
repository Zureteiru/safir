// Read-only mirror for manual updates. No KV binding or upload routes.
function text(body, status = 200, extra = {}) {
  return new Response(body, {
    status,
    headers: { 'content-type': 'text/plain; charset=utf-8', 'cache-control': 'no-store', ...extra },
  });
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
// release reaches consoles within a minute); the overlay itself from its fixed release tag.
// The console checks the signed manifest and the overlay's SHA-256.
async function app(version) {
  const base = 'https://github.com/Zureteiru/safir/releases/';
  const tag = version === '2026121304' ? 'v0.4' : 'app-' + version;
  const src = version ? base + 'download/' + tag + '/safir.ovl' : base + 'latest/download/safir-manifest.bin';
  const result = await fetch(src, { redirect: 'follow', cf: {cacheEverything: true, cacheTtl: version ? 3600 : 60} });
  if (result.status !== 200) return text('update unavailable\n', 503);
  return new Response(result.body, { headers: {
    'content-type': 'application/octet-stream', 'cache-control': 'no-store, no-transform',
  }});
}

export default {
  async fetch(request) {
    const url = new URL(request.url);
    const asset = /^\/v1\/dictionaries\/(manifest\.bin|dict\.bin|pitch\.bin|credits\.txt)$/.exec(url.pathname);
    if (request.method === 'GET' && asset) return dictionary(asset[1]);
    const update = /^\/v1\/app\/(?:manifest\.bin|(20\d{8})\/safir\.ovl)$/.exec(url.pathname);
    if (request.method === 'GET' && update) return app(update[1]);
    return text('not found\n', 404);
  },
};
