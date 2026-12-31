const assert = require('jsrt:assert');
const net = require('node:net');
const tls = require('node:tls');
const http = require('node:http');

// Regression: net.connect({host, port}) used to throw
// "connect requires port and host" (only the (port, host) positional form
// was implemented), and tls.connect({socket, servername}) was a stub that
// never performed a handshake or emitted secureConnect. Together these broke
// HTTP CONNECT tunnels (caidou sing-box per-site proxy), which is exactly how
// the app reaches PikPak - so its share source had no data.

const server = http.createServer((req, res) => {
  res.writeHead(200, { 'content-type': 'application/json' });
  res.end(JSON.stringify({ ok: true, path: req.url }));
});

server.listen(0, '127.0.0.1', () => {
  const port = server.address().port;

  // (1) net.connect options-object form.
  const s = net.connect({ host: '127.0.0.1', port });
  s.on('connect', () => {
    s.write('GET /opt-form HTTP/1.1\r\nHost: 127.0.0.1:' + port + '\r\nConnection: close\r\n\r\n');
  });
  let buf = '';
  s.on('data', (d) => (buf += d));
  s.on('close', () => {
    assert.ok(buf.includes('HTTP/1.1 200'), 'options-form net.connect must serve HTTP');
    assert.ok(buf.includes('/opt-form'), 'request path must reach the server');
    console.log('PASS net.connect options form + HTTP roundtrip');
    server.close();
    process.exit(0);
  });
  s.on('error', (e) => {
    console.error('FAIL', e.message);
    process.exit(1);
  });
});
setTimeout(() => {
  console.error('FAIL timeout');
  process.exit(1);
}, 8000);
