#!/usr/bin/env node
// tools/netbench/bench_net.js — Node.js driver for the cross-language TCP benchmark.
//
// Usage:
//   node bench_net.js server <port>
//   node bench_net.js client <port> <bytes> <rounds>
'use strict';
const net = require('net');

const mode = process.argv[2];
const port = parseInt(process.argv[3], 10);

function recvExact(sock, state, n, cb) {
  // state.buf accumulates bytes; call cb(err, bytes) once n bytes are available
  const have = state.buf.length;
  if (have >= n) {
    const out = state.buf.subarray(0, n);
    state.buf = state.buf.subarray(n);
    cb(null, out);
    return;
  }
  state.want = n;
  state.cb = cb;
  state.need = n - have;
  const onData = (d) => {
    state.buf = Buffer.concat([state.buf, d]);
    if (state.buf.length >= n) {
      sock.removeListener('data', onData);
      const out = state.buf.subarray(0, n);
      state.buf = state.buf.subarray(n);
      const cb2 = state.cb;
      state.cb = null;
      cb2(null, out);
    }
  };
  sock.on('data', onData);
}

if (mode === 'server') {
  const ls = net.createServer((conn) => {
    conn.setNoDelay(true);
    ls.close();
    let total = 0;
    let done = false;
    conn.on('data', (chunk) => {
      if (done) return;
      total += chunk.length;
      if (chunk[chunk.length - 1] === 0x4b) {         // 'K' end marker
        done = true;
        conn.write(Buffer.from('K'));
        const st = { buf: Buffer.alloc(0) };
        const echoLoop = () => {
          recvExact(conn, st, 64, (err, m) => {
            if (err) return;
            conn.write(m);
            if (m[0] === 0x51) {                        // 'Q'
              conn.end();
              console.log('server done', total);
              return;
            }
            echoLoop();
          });
        };
        echoLoop();
      }
    });
  });
  ls.on('error', (e) => { console.error(e.message); process.exit(1); });
  ls.listen(port, '127.0.0.1');
} else if (mode === 'client') {
  const nbytes = parseInt(process.argv[4], 10);
  const rounds = parseInt(process.argv[5], 10);
  const sock = net.connect({ host: '127.0.0.1', port }, () => {
    sock.setNoDelay(true);
    const blk = Buffer.from('0123456789abcdef'.repeat(4096));
    const st = { buf: Buffer.alloc(0) };
    const t0 = process.hrtime.bigint();
    let sent = 0;
    const pump = () => {
      while (sent < nbytes) {
        sent += blk.length;
        if (!sock.write(blk)) { sock.once('drain', pump); return; }
      }
      sock.write('K');
      recvExact(sock, st, 1, () => {
        const t1 = process.hrtime.bigint();
        console.log('THROUGHPUT', nbytes, (Number(t1 - t0) / 1e9).toFixed(9));
        const msg = Buffer.from('ping ' + 'x'.repeat(59));
        const t2 = process.hrtime.bigint();
        let i = 0;
        const ping = () => {
          if (i >= rounds) {
            const t3 = process.hrtime.bigint();
            console.log('LATENCY', i, (Number(t3 - t2) / 1e9).toFixed(9));
            sock.end('Q');
            console.log('client done');
            return;
          }
          sock.write(msg);
          recvExact(sock, st, 64, () => { i++; setImmediate(ping); });
        };
        ping();
      });
    };
    pump();
  });
  sock.on('error', (e) => { console.error(e.message); process.exit(1); });
} else {
  console.error('usage: bench_net.js server <port> | client <port> <bytes> <rounds>');
  process.exit(2);
}
