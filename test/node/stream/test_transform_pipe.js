// TransformStream / CompressionStream / pipeTo / pipeThrough conformance.
// Modeled on nx.js (TooTallNate/nx.js v0.0.70) source/compression.c +
// packages/runtime stream polyfills: real writable->transform->readable wiring.
const assert = require('assert');

function collect(rs) {
  const reader = rs.getReader();
  const chunks = [];
  return (async () => {
    while (true) {
      const { done, value } = await reader.read();
      if (done) break;
      chunks.push(value);
    }
    return chunks;
  })();
}

function concat(chunks) {
  const total = chunks.reduce((a, c) => a + c.length, 0);
  const out = new Uint8Array(total);
  let off = 0;
  for (const c of chunks) {
    out.set(c, off);
    off += c.length;
  }
  return out;
}

async function testTransformStreamIdentity() {
  const ts = new TransformStream({
    transform(chunk, ctrl) {
      ctrl.enqueue(chunk);
    },
  });
  const writer = ts.writable.getWriter();
  const reader = ts.readable.getReader();
  await writer.write('hello');
  await writer.close();
  const res = await reader.read();
  assert.strictEqual(res.value, 'hello');
  const end = await reader.read();
  assert.strictEqual(end.done, true);
}

async function testTransformStreamDefaultPassthrough() {
  // No transformer: identity pass-through (spec default).
  const ts = new TransformStream();
  const writer = ts.writable.getWriter();
  const reader = ts.readable.getReader();
  await writer.write(42);
  await writer.close();
  const res = await reader.read();
  assert.strictEqual(res.value, 42);
}

async function testTransformStreamFlush() {
  const ts = new TransformStream({
    transform(chunk, ctrl) {
      ctrl.enqueue(chunk * 2);
    },
    flush(ctrl) {
      ctrl.enqueue('flushed');
    },
  });
  const writer = ts.writable.getWriter();
  const reader = ts.readable.getReader();
  await writer.write(21);
  await writer.close();
  assert.strictEqual((await reader.read()).value, 42);
  assert.strictEqual((await reader.read()).value, 'flushed');
  assert.strictEqual((await reader.read()).done, true);
}

async function testTransformStreamErrorPropagation() {
  const ts = new TransformStream({
    transform(chunk, ctrl) {
      ctrl.error(new Error('transform failure'));
    },
  });
  const writer = ts.writable.getWriter();
  await writer.write('x');
  await writer.close();
  const reader = ts.readable.getReader();
  await assert.rejects(() => reader.read(), /transform failure/);
}

async function testCompressionRoundTrip() {
  const text = 'nx.js-style compression roundtrip 中文测试 aGk=';
  const src = new TextEncoder().encode(text);
  for (const fmt of ['gzip', 'deflate', 'deflate-raw']) {
    const cs = new CompressionStream(fmt);
    const writer = cs.writable.getWriter();
    writer.write(src);
    writer.close();
    const comp = concat(await collect(cs.readable));
    assert.ok(comp.length > 0, `${fmt}: compressed output empty`);

    const ds = new DecompressionStream(fmt);
    const w2 = ds.writable.getWriter();
    w2.write(comp); // single concatenated buffer
    w2.close();
    const dec = await collect(ds.readable);
    assert.strictEqual(new TextDecoder().decode(concat(dec)), text, `${fmt}: roundtrip mismatch`);
  }
}

async function testCompressionInvalidFormat() {
  assert.throws(() => new CompressionStream('brotli'), /unsupported format/);
  assert.throws(() => new DecompressionStream('zstd'), /unsupported format/);
}

async function testMultiWriteLargePayload() {
  // Multiple writes + payload spanning several 16KB zlib output chunks.
  const parts = ['part1-', 'part2-', 'part3'];
  const cs = new CompressionStream('gzip');
  const writer = cs.writable.getWriter();
  for (const p of parts) writer.write(new TextEncoder().encode(p));
  writer.close();
  const comp = await collect(cs.readable);

  const ds = new DecompressionStream('gzip');
  const w2 = ds.writable.getWriter();
  for (const c of comp) w2.write(c);
  w2.close();
  const dec = concat(await collect(ds.readable));
  assert.strictEqual(new TextDecoder().decode(dec), parts.join(''));

  const big = new TextEncoder().encode('x'.repeat(256 * 1024));
  const cs2 = new CompressionStream('deflate-raw');
  const w3 = cs2.writable.getWriter();
  w3.write(big);
  w3.close();
  const comp2 = await collect(cs2.readable);
  const ds2 = new DecompressionStream('deflate-raw');
  const w4 = ds2.writable.getWriter();
  for (const c of comp2) w4.write(c);
  w4.close();
  const dec2 = await collect(ds2.readable);
  assert.strictEqual(dec2.reduce((a, c) => a + c.length, 0), big.length);
}

async function testTextDecoderStreamSplitChar() {
  // A multi-byte UTF-8 char split across two writes must decode cleanly.
  const tds = new TextDecoderStream('utf-8');
  const writer = tds.writable.getWriter();
  const reader = tds.readable.getReader();
  const enc = new TextEncoder().encode('中文测试');
  writer.write(enc.slice(0, 2));
  writer.write(enc.slice(2));
  writer.close();
  let out = '';
  while (true) {
    const { done, value } = await reader.read();
    if (done) break;
    out += value;
  }
  assert.strictEqual(out, '中文测试');
}

async function testTextDecoderStreamFatalInvalid() {
  const tds = new TextDecoderStream('utf-8', { fatal: true });
  const writer = tds.writable.getWriter();
  writer.write(new Uint8Array([0xff, 0xfe]));
  writer.close();
  const reader = tds.readable.getReader();
  await assert.rejects(() => reader.read(), /not valid/);
}

async function testPipeThroughCompressionChain() {
  const text = 'pipe-through chain 中文测试 hello hello hello';
  const compressed = [];
  await new ReadableStream({
    start(c) {
      c.enqueue(text);
      c.close();
    },
  })
    .pipeThrough(new TextEncoderStream())
    .pipeThrough(new CompressionStream('gzip'))
    .pipeTo(
      new WritableStream({
        write(c) {
          compressed.push(c);
        },
      })
    );
  assert.ok(compressed.reduce((a, c) => a + c.length, 0) > 0);

  let out = '';
  await new ReadableStream({
    start(c) {
      for (const c2 of compressed) c.enqueue(c2);
      c.close();
    },
  })
    .pipeThrough(new DecompressionStream('gzip'))
    .pipeThrough(new TextDecoderStream('utf-8'))
    .pipeTo(
      new WritableStream({
        write(s) {
          out += s;
        },
      })
    );
  assert.strictEqual(out, text);
}

async function testPipeToErrorPropagation() {
  const bad = new ReadableStream({
    start(c) {
      c.error(new Error('boom'));
    },
  });
  await assert.rejects(() => bad.pipeTo(new WritableStream()), /boom/);
}

async function main() {
  await testTransformStreamIdentity();
  console.log('ok TransformStream identity');
  await testTransformStreamDefaultPassthrough();
  console.log('ok TransformStream default passthrough');
  await testTransformStreamFlush();
  console.log('ok TransformStream flush');
  await testTransformStreamErrorPropagation();
  console.log('ok TransformStream error propagation');
  await testCompressionRoundTrip();
  console.log('ok Compression/Decompression roundtrip (gzip/deflate/deflate-raw)');
  await testCompressionInvalidFormat();
  console.log('ok CompressionStream invalid format throws');
  await testMultiWriteLargePayload();
  console.log('ok multi-write + 256KB payload');
  await testTextDecoderStreamSplitChar();
  console.log('ok TextDecoderStream split multi-byte char');
  await testTextDecoderStreamFatalInvalid();
  console.log('ok TextDecoderStream fatal mode');
  await testPipeThroughCompressionChain();
  console.log('ok pipeThrough compression chain end-to-end');
  await testPipeToErrorPropagation();
  console.log('ok pipeTo error propagation');
  console.log('ALL PASS');
}

main().catch((e) => {
  console.error('FAIL:', e && e.message);
  process.exit(1);
});
