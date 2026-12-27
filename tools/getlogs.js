#!/usr/bin/env node
'use strict';
/**
 * Decrypt a sealed Prism log bundle uploaded via Settings -> About -> Report a bug / Share logs.
 *
 * Usage:
 *   node tools/getlogs.js <CODE> [--key <path>] [--out <file>] [--days <n>]
 *   node tools/getlogs.js <CODE> --payload <base64> [--key <path>] [--out <file>]
 *   node tools/getlogs.js <CODE> --file <path> [--key <path>] [--out <file>]
 *
 * Private key lookup order: --key <path>, PRISM_LOG_KEY env var (base64), <repo>/prism-logs.key.
 */

const crypto = require('crypto');
const fs = require('fs');
const https = require('https');
const path = require('path');
const zlib = require('zlib');

function usage() {
  console.error(
    'Usage:\n' +
    '  node tools/getlogs.js <CODE> [--key <path>] [--out <file>] [--days <n>]\n' +
    '  node tools/getlogs.js <CODE> --payload <base64> [--key <path>] [--out <file>]\n' +
    '  node tools/getlogs.js <CODE> --file <path> [--key <path>] [--out <file>]'
  );
  process.exit(1);
}

function parseArgs(argv) {
  const opts = { code: '', keyPath: '', outPath: '', payload: '', filePath: '', days: 7 };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--key' && i + 1 < argv.length) opts.keyPath = argv[++i];
    else if (a === '--out' && i + 1 < argv.length) opts.outPath = argv[++i];
    else if (a === '--payload' && i + 1 < argv.length) opts.payload = argv[++i];
    else if (a === '--file' && i + 1 < argv.length) opts.filePath = argv[++i];
    else if (a === '--days' && i + 1 < argv.length) opts.days = Math.max(0, parseInt(argv[++i], 10) || 7);
    else if (a === '-h' || a === '--help') usage();
    else if (!opts.code && !a.startsWith('-')) opts.code = a;
    else usage();
  }
  if (!opts.code) usage();
  opts.code = String(opts.code).toUpperCase().replace(/[^0-9A-Z]/g, '');
  if (opts.code.length !== 4) {
    console.error('Error: log code must be 4 alphanumeric characters.');
    process.exit(1);
  }
  return opts;
}

function loadPrivateKeyB64(keyPath) {
  if (keyPath) return fs.readFileSync(keyPath, 'utf8').trim();
  if (process.env.PRISM_LOG_KEY && process.env.PRISM_LOG_KEY.trim()) {
    return process.env.PRISM_LOG_KEY.trim();
  }
  const defaultPath = path.resolve(__dirname, '..', 'prism-logs.key');
  if (!fs.existsSync(defaultPath)) {
    console.error(`Error: private key not found at ${defaultPath}. Pass --key <path> or set PRISM_LOG_KEY.`);
    process.exit(1);
  }
  return fs.readFileSync(defaultPath, 'utf8').trim();
}

function openSealed(code, pageB64, privB64) {
  const b = Buffer.from(String(pageB64).trim(), 'base64');
  if (b.length < 97 || b.slice(0, 4).toString('ascii') !== 'SBL3') {
    throw new Error('not a valid SBL3 sealed log page');
  }
  const eph = b.slice(4, 69);
  const iv = b.slice(69, 81);
  const tag = b.slice(81, 97);
  const ct = b.slice(97);

  const ec = crypto.createECDH('prime256v1');
  ec.setPrivateKey(Buffer.from(privB64, 'base64'));
  const shared = ec.computeSecret(eph);
  const key = crypto
    .createHash('sha256')
    .update(`prism-logs-v1|${code}|`, 'utf8')
    .update(eph)
    .update(shared)
    .digest();

  const decipher = crypto.createDecipheriv('aes-256-gcm', key, iv);
  decipher.setAAD(Buffer.from(`SBL3|${code}`, 'utf8'));
  decipher.setAuthTag(tag);
  const gz = Buffer.concat([decipher.update(ct), decipher.final()]);
  return zlib.gunzipSync(gz).toString('utf8');
}

function getJson(url) {
  return new Promise((resolve, reject) => {
    https
      .get(url, { timeout: 15000 }, (res) => {
        let body = '';
        res.setEncoding('utf8');
        res.on('data', (chunk) => { body += chunk; });
        res.on('end', () => {
          try {
            resolve(JSON.parse(body));
          } catch (err) {
            reject(err);
          }
        });
      })
      .on('error', reject)
      .on('timeout', function () {
        this.destroy(new Error('request timed out'));
      });
  });
}

function extractText(nodes) {
  if (!Array.isArray(nodes)) return '';
  let out = '';
  for (const n of nodes) {
    if (typeof n === 'string') out += n;
    else if (n && Array.isArray(n.children)) out += extractText(n.children);
  }
  return out;
}

async function fetchFromTelegraph(code, privB64, days) {
  const now = new Date();
  const slugCode = code.toLowerCase();
  const suffixes = ['', '-2', '-3'];
  for (let d = 0; d <= days; d++) {
    const dt = new Date(Date.UTC(now.getUTCFullYear(), now.getUTCMonth(), now.getUTCDate() - d));
    const mm = String(dt.getUTCMonth() + 1).padStart(2, '0');
    const dd = String(dt.getUTCDate()).padStart(2, '0');
    for (const suf of suffixes) {
      const pagePath = `prism-${slugCode}-${mm}-${dd}${suf}`;
      const url = `https://api.telegra.ph/getPage/${pagePath}?return_content=true`;
      try {
        const j = await getJson(url);
        if (!j || !j.ok || !j.result || !j.result.content) continue;
        const payload = extractText(j.result.content).trim();
        if (!payload) continue;
        const text = openSealed(code, payload, privB64);
        return { text, source: `https://telegra.ph/${pagePath}` };
      } catch {
        // Not a matching page or wrong code; keep trying candidates
      }
    }
  }
  throw new Error(`No decryptable Prism log found for code ${code} in the last ${days + 1} day(s).`);
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  const privB64 = loadPrivateKeyB64(opts.keyPath);

  let text;
  let source = '';
  if (opts.payload) {
    text = openSealed(opts.code, opts.payload, privB64);
    source = 'inline payload';
  } else if (opts.filePath) {
    text = openSealed(opts.code, fs.readFileSync(opts.filePath, 'utf8'), privB64);
    source = opts.filePath;
  } else {
    const res = await fetchFromTelegraph(opts.code, privB64, opts.days);
    text = res.text;
    source = res.source;
  }

  if (opts.outPath) {
    fs.writeFileSync(opts.outPath, text, 'utf8');
    console.error(`Decrypted ${source} -> ${opts.outPath} (${text.length} bytes)`);
  } else {
    if (source) console.error(`# Decrypted from ${source}`);
    process.stdout.write(text);
    if (!text.endsWith('\n')) process.stdout.write('\n');
  }
}

main().catch((err) => {
  console.error(`Error: ${err.message}`);
  process.exit(1);
});
