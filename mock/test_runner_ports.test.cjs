const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');

const script = fs.readFileSync(path.join(__dirname, 'run_mock_test.ps1'), 'utf8');

test('mock runner forwards custom HTTP port to service and keepalive', () => {
  assert.match(script, /\$env:PORT\s*=\s*\[string\]\$HttpPort/);
  assert.match(script, /\$env:BOUNDARY_PUBLIC_HTTP_PORT\s*=\s*\[string\]\$HttpPort/);
  assert.match(script, /'-Meta',\s*\('http:\/\/127\.0\.0\.1:'\s*\+\s*\$HttpPort\)/);
});

test('mock runner restores inherited service environment', () => {
  for (const name of ['PORT', 'BOUNDARY_PUBLIC_HTTP_PORT', 'RPC_PORT', 'MATCHMAKING_PORT', 'BOUNDARY_BIND_HOST', 'BOUNDARY_PUBLIC_HOST']) {
    assert.match(script, new RegExp(`\\$env:${name}\\s*=\\s*\\$previous`));
  }
});
