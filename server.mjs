import http from 'node:http';
import fs from 'node:fs/promises';
import { createWriteStream } from 'node:fs';
import { createHash, randomUUID, timingSafeEqual } from 'node:crypto';
import { Transform } from 'node:stream';
import { pipeline } from 'node:stream/promises';
import path from 'node:path';
import { tmpdir } from 'node:os';
import { fileURLToPath } from 'node:url';
import { put } from '@vercel/blob';

const directory = path.dirname(fileURLToPath(import.meta.url));
const onVercel = process.env.VERCEL === '1';
const recordings = path.join(directory, 'recordings');
const maxBytes = (onVercel ? 4 : 5) * 1024 * 1024;

function validWav(header, size) {
  return header.toString('ascii', 0, 4) === 'RIFF'
    && header.readUInt32LE(4) === size - 8
    && header.toString('ascii', 8, 16) === 'WAVEfmt '
    && header.readUInt32LE(16) === 16
    && header.readUInt16LE(20) === 1
    && header.readUInt16LE(22) === 1
    && header.readUInt32LE(24) === 16000
    && header.readUInt32LE(28) === 32000
    && header.readUInt16LE(32) === 2
    && header.readUInt16LE(34) === 16
    && header.toString('ascii', 36, 40) === 'data'
    && header.readUInt32LE(40) === size - 44
    && size % 2 === 0;
}

function reply(res, status, message, headers = {}) {
  res.writeHead(status, { 'Content-Type': 'text/plain', ...headers });
  res.end(message + '\n');
}

async function upload(req, res, name, length) {
  const temporary = path.join(onVercel ? tmpdir() : recordings, '.' + randomUUID() + '.part');
  const hash = createHash('sha256');
  let size = 0;
  try {
    const measure = new Transform({
      transform(chunk, encoding, callback) {
        size += chunk.length;
        if (size > length) {
          callback(new Error('Request exceeded its declared length'));
          return;
        }
        hash.update(chunk);
        callback(null, chunk);
      }
    });
    await pipeline(req, measure, createWriteStream(temporary, { flags: 'wx', mode: 0o600 }));
    const file = await fs.open(temporary, 'r+');
    try {
      const header = Buffer.alloc(44);
      const { bytesRead } = await file.read(header, 0, header.length, 0);
      if (size !== length || bytesRead !== header.length || !validWav(header, size)) {
        return reply(res, 422, 'Invalid recorder WAV');
      }
      if (!onVercel) await file.sync();
    } finally {
      await file.close();
    }

    const finalName = name.slice(0, -4) + '-' + hash.digest('hex') + '.wav';
    if (onVercel) {
      await put('recordings/' + finalName, await fs.readFile(temporary), {
        access: 'private',
        contentType: 'audio/wav',
        // Retries write identical bytes to the same content-addressed pathname.
        allowOverwrite: true,
      });
      console.log('Saved %s (%d bytes)', finalName, size);
      return reply(res, 200, 'Recording saved', { 'X-Recording-Saved': '1' });
    }

    const destination = path.join(recordings, finalName);
    let status = 201;
    try {
      await fs.link(temporary, destination);
    } catch (error) {
      if (error.code !== 'EEXIST') throw error;
      status = 200;
    }
    await fs.unlink(temporary);
    const directory = await fs.open(recordings, 'r');
    try {
      await directory.sync();
    } finally {
      await directory.close();
    }

    if (status === 201) console.log('Saved %s (%d bytes)', finalName, size);
    reply(res, status, 'Recording saved', { 'X-Recording-Saved': '1' });
  } finally {
    await fs.rm(temporary, { force: true });
  }
}

async function main() {
  const token = (process.env.UPLOAD_TOKEN
    ?? (onVercel ? '' : await fs.readFile(path.join(directory, '.upload-token'), 'utf8'))).trim();
  if (!/^[a-f0-9]{64}$/.test(token)) throw new Error('Set UPLOAD_TOKEN to 64 lowercase hex digits');
  if (onVercel && !process.env.BLOB_READ_WRITE_TOKEN) {
    throw new Error('Connect a private Vercel Blob store and set BLOB_READ_WRITE_TOKEN');
  }
  const expected = Buffer.from('Bearer ' + token);
  const port = Number(process.env.PORT || 8080);
  const host = process.env.HOST || '0.0.0.0';
  if (!onVercel) await fs.mkdir(recordings, { recursive: true, mode: 0o700 });

  const server = http.createServer({ requestTimeout: 30_000, headersTimeout: 10_000 }, (req, res) => {
    if (req.method === 'GET' && req.url === '/health') {
      return reply(res, 200, 'Recording server ready');
    }

    const route = /^\/recordings\/([a-f0-9]{12}-REC\d{5,10}\.WAV)$/.exec(req.url);
    if (req.method !== 'PUT' || !route) return reply(res, 404, 'Not found');
    const authorization = Buffer.from(req.headers.authorization || '');
    if (authorization.length !== expected.length || !timingSafeEqual(authorization, expected)) {
      return reply(res, 401, 'Unauthorized');
    }
    if (req.headers['content-type'] !== 'audio/wav') {
      return reply(res, 415, 'Expected audio/wav');
    }
    const length = Number(req.headers['content-length']);
    if (!Number.isSafeInteger(length) || length < 46 || length > maxBytes) {
      return reply(res, 400, 'Invalid Content-Length');
    }

    upload(req, res, route[1], length).catch((error) => {
      console.error('Upload failed: %s', error.message);
      if (!res.headersSent && !res.destroyed) reply(res, 500, 'Could not save recording');
    });
  });
  server.on('error', (error) => {
    console.error('Server error on %s:%d: %s', host, port, error.message);
    process.exitCode = 1;
  });
  server.listen(port, host, () => console.log('Listening on %s:%d', host, server.address().port));
}

main().catch((error) => {
  console.error(error.message);
  process.exitCode = 1;
});
