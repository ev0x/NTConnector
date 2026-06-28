// ============================================================================
//  NTConnector monitor webapp - server.js
//
//  A tiny, dependency-free Node server (core modules only) that:
//    * connects to NTBridge as a client over TCP (the same line protocol the
//      Sierra study uses),
//    * tracks position / market data / account / connection health,
//    * streams it to the browser via Server-Sent Events (SSE),
//    * exposes Flatten (CLOSEPOSITION) and Flatten-Everything buttons.
//
//  It does NOT talk to NinjaTrader's ATI directly (that needs the Windows-only
//  managed NinjaTrader.Client.dll) - it goes through NTBridge, which must be
//  started with bind=0.0.0.0 (or a LAN IP) so this app can reach it.
//
//  Config via environment variables:
//    BRIDGE_HOST  (default host.docker.internal)  where NTBridge listens
//    BRIDGE_PORT  (default 36999)
//    NT_ACCOUNT   (default Sim101)                 account to monitor/flatten
//    NT_SYMBOL    (default "FGBL 09-26")           NT instrument to monitor
//    PORT         (default 8080)                   web UI port
// ============================================================================

'use strict';

const http = require('http');
const net = require('net');
const fs = require('fs');
const path = require('path');

const BRIDGE_HOST = process.env.BRIDGE_HOST || 'host.docker.internal';
const BRIDGE_PORT = parseInt(process.env.BRIDGE_PORT || '36999', 10);
const NT_ACCOUNT  = process.env.NT_ACCOUNT  || 'Sim101';
const NT_SYMBOL   = process.env.NT_SYMBOL   || 'FGBL 09-26';
const WEB_PORT    = parseInt(process.env.PORT || '8080', 10);

// ----- shared state -----
const state = {
  bridgeConnected: false,   // TCP link to NTBridge is up
  bridgeHealthy: false,     // heartbeat recent
  ntConnected: false,       // NTBridge reports NT ATI connected
  account: NT_ACCOUNT,
  symbol: NT_SYMBOL,
  posQty: 0,
  posAvg: 0,
  rpnl: 0,
  last: 0, bid: 0, ask: 0,
  // position levels reported by the Sierra study (relayed by the bridge):
  avg: 0,          // average entry price
  openPnl: 0,      // open (unrealized) P&L
  sl: 0,           // stop-loss price
  tp: 0,           // take-profit price
  side: 'FLAT',
  dec: 2,          // price display decimals (from instrument tick size)
  tick: 0,
  lastHeartbeatMs: 0,
  updatedMs: 0,
};

const HB_TIMEOUT_MS = 5000;

// ----- SSE clients -----
const sseClients = new Set();

function broadcast() {
  state.bridgeHealthy = state.bridgeConnected &&
    state.lastHeartbeatMs !== 0 && (Date.now() - state.lastHeartbeatMs) < HB_TIMEOUT_MS;
  state.updatedMs = Date.now();
  const payload = 'data: ' + JSON.stringify(state) + '\n\n';
  for (const res of sseClients) {
    try { res.write(payload); } catch (_) { /* dropped */ }
  }
}

// ----- TCP client to NTBridge -----
let bridgeSock = null;
let rxBuffer = '';

function bridgeSend(line) {
  if (bridgeSock && !bridgeSock.destroyed && state.bridgeConnected) {
    try { bridgeSock.write(line + '\n'); return true; } catch (_) { return false; }
  }
  return false;
}

function num(fields, key, def) {
  const v = fields[key];
  if (v === undefined) return def;
  const n = parseFloat(v);
  return Number.isFinite(n) ? n : def;
}

function handleBridgeLine(line) {
  const parts = line.split('|');
  const type = parts[0];
  const f = {};
  for (let i = 1; i < parts.length; i++) {
    const eq = parts[i].indexOf('=');
    if (eq >= 0) f[parts[i].slice(0, eq)] = parts[i].slice(eq + 1);
  }
  switch (type) {
    case 'HB':
      state.lastHeartbeatMs = Date.now();
      if (f.ntup !== undefined) state.ntConnected = f.ntup === '1';
      break;
    case 'NTCONN':
      state.ntConnected = f.connected === '1';
      break;
    case 'POS':
      state.posQty = num(f, 'qty', state.posQty);
      state.posAvg = num(f, 'avg', state.posAvg);
      break;
    case 'ACCT':
      state.rpnl = num(f, 'rpnl', state.rpnl);
      break;
    case 'MKT':
      state.last = num(f, 'last', state.last);
      state.bid = num(f, 'bid', state.bid);
      state.ask = num(f, 'ask', state.ask);
      break;
    case 'LVL':
      state.avg = num(f, 'avg', state.avg);
      state.openPnl = num(f, 'opnl', state.openPnl);
      state.sl = num(f, 'sl', state.sl);
      state.tp = num(f, 'tp', state.tp);
      if (f.side !== undefined) state.side = f.side;
      if (f.dec !== undefined) { const d = parseInt(f.dec, 10); if (Number.isFinite(d)) state.dec = d; }
      state.tick = num(f, 'tick', state.tick);
      break;
    default:
      return; // ORD / ACK / ERR ignored for the monitor
  }
  broadcast();
}

function connectBridge() {
  bridgeSock = net.connect({ host: BRIDGE_HOST, port: BRIDGE_PORT }, () => {
    state.bridgeConnected = true;
    rxBuffer = '';
    console.log(`[web] connected to NTBridge ${BRIDGE_HOST}:${BRIDGE_PORT}`);
    bridgeSend(`HELLO|account=${NT_ACCOUNT}|ntsym=${NT_SYMBOL}|proto=1`);
    broadcast();
  });

  bridgeSock.setEncoding('ascii');

  bridgeSock.on('data', (chunk) => {
    rxBuffer += chunk;
    let nl;
    while ((nl = rxBuffer.indexOf('\n')) >= 0) {
      let line = rxBuffer.slice(0, nl);
      rxBuffer = rxBuffer.slice(nl + 1);
      if (line.endsWith('\r')) line = line.slice(0, -1);
      if (line.length) handleBridgeLine(line);
    }
  });

  let dropped = false;
  const drop = (why) => {
    if (dropped) return;            // idempotent: error+close both fire
    dropped = true;
    console.log('[web] NTBridge connection lost: ' + why);
    state.bridgeConnected = false;
    state.bridgeHealthy = false;
    state.ntConnected = false;
    broadcast();
    try { if (bridgeSock) bridgeSock.destroy(); } catch (_) {}
    bridgeSock = null;
    setTimeout(connectBridge, 2000); // auto-reconnect
  };

  bridgeSock.on('error', (e) => drop(e.message));
  bridgeSock.on('close', () => drop('closed'));
}

// Keep the link warm and detect a dead bridge quickly.
setInterval(() => { bridgeSend('PING'); broadcast(); }, 1000);
connectBridge();

// ----- HTTP server -----
const INDEX = fs.readFileSync(path.join(__dirname, 'public', 'index.html'));

function readBody(req, cb) {
  let b = '';
  req.on('data', (d) => { b += d; if (b.length > 1e4) req.destroy(); });
  req.on('end', () => cb(b));
}

const server = http.createServer((req, res) => {
  if (req.method === 'GET' && (req.url === '/' || req.url === '/index.html')) {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
    return res.end(INDEX);
  }

  if (req.method === 'GET' && req.url === '/state') {
    res.writeHead(200, { 'Content-Type': 'application/json' });
    return res.end(JSON.stringify(state));
  }

  if (req.method === 'GET' && req.url === '/events') {
    res.writeHead(200, {
      'Content-Type': 'text/event-stream',
      'Cache-Control': 'no-cache',
      'Connection': 'keep-alive',
    });
    res.write('retry: 2000\n\n');
    res.write('data: ' + JSON.stringify(state) + '\n\n');
    sseClients.add(res);
    req.on('close', () => sseClients.delete(res));
    return;
  }

  if (req.method === 'POST' && req.url === '/api/flatten') {
    // CLOSEPOSITION for the configured account+instrument.
    const ok = bridgeSend('CLOSE');
    res.writeHead(ok ? 200 : 503, { 'Content-Type': 'application/json' });
    return res.end(JSON.stringify({ ok, action: 'CLOSE' }));
  }

  if (req.method === 'POST' && req.url === '/api/flatten-all') {
    const ok = bridgeSend('FLATTEN');
    res.writeHead(ok ? 200 : 503, { 'Content-Type': 'application/json' });
    return res.end(JSON.stringify({ ok, action: 'FLATTEN' }));
  }

  res.writeHead(404, { 'Content-Type': 'text/plain' });
  res.end('not found');
});

server.listen(WEB_PORT, '0.0.0.0', () => {
  console.log(`[web] NTConnector monitor on http://0.0.0.0:${WEB_PORT}`);
  console.log(`[web] monitoring account='${NT_ACCOUNT}' symbol='${NT_SYMBOL}' via ${BRIDGE_HOST}:${BRIDGE_PORT}`);
});
