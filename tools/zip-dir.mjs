#!/usr/bin/env node
/**
 * Minimal dependency-free zip writer (deflate) used to package build outputs.
 * Preserves file modes (exec bits matter for macOS bundles) and UTF-8 names.
 *
 * Usage: node tools/zip-dir.mjs <dir> <out.zip>
 */
import fs from 'node:fs';
import path from 'node:path';
import zlib from 'node:zlib';

const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n += 1) {
    let c = n;
    for (let k = 0; k < 8; k += 1) c = (c & 1) ? (0xEDB88320 ^ (c >>> 1)) : (c >>> 1);
    t[n] = c >>> 0;
  }
  return t;
})();

function crc32(buf) {
  let c = 0xFFFFFFFF;
  for (let i = 0; i < buf.length; i += 1) c = CRC_TABLE[(c ^ buf[i]) & 0xFF] ^ (c >>> 8);
  return (c ^ 0xFFFFFFFF) >>> 0;
}

function dosDateTime(date) {
  const d = date || new Date();
  const year = Math.max(1980, d.getFullYear());
  const time = ((d.getHours() & 0x1F) << 11) | ((d.getMinutes() & 0x3F) << 5) | ((d.getSeconds() >> 1) & 0x1F);
  const day = (((year - 1980) & 0x7F) << 9) | (((d.getMonth() + 1) & 0x0F) << 5) | (d.getDate() & 0x1F);
  return { time, day };
}

function collect(dir, rel, out) {
  for (const e of fs.readdirSync(path.join(dir, rel), { withFileTypes: true })) {
    const r = rel ? `${rel}/${e.name}` : e.name;
    const abs = path.join(dir, r);
    const st = fs.statSync(abs); // follows symlinks so bundles contain real files
    if (st.isDirectory()) {
      out.push({ name: `${r}/`, abs, dir: true, stat: st });
      collect(dir, r, out);
    } else if (st.isFile()) {
      out.push({ name: r, abs, dir: false, stat: st });
    }
  }
}

function main() {
  const [dirArg, zipArg] = process.argv.slice(2);
  if (!dirArg || !zipArg) {
    console.error('usage: node tools/zip-dir.mjs <dir> <out.zip>');
    process.exit(1);
  }
  const root = path.resolve(dirArg);
  const zipPath = path.resolve(zipArg);
  if (!fs.existsSync(root) || !fs.statSync(root).isDirectory()) {
    console.error(`zip-dir: not a directory: ${root}`);
    process.exit(1);
  }
  fs.mkdirSync(path.dirname(zipPath), { recursive: true });

  const entries = [];
  collect(root, '', entries);
  entries.sort((a, b) => (a.name < b.name ? -1 : a.name > b.name ? 1 : 0));

  const chunks = [];
  const central = [];
  let offset = 0;

  for (const e of entries) {
    const nameBuf = Buffer.from(e.name, 'utf8');
    const { time, day } = dosDateTime(e.stat.mtime);
    let data = Buffer.alloc(0);
    let method = 0;
    let comp = data;
    let crc = 0;
    let uncompSize = 0;
    if (!e.dir) {
      data = fs.readFileSync(e.abs);
      crc = crc32(data);
      uncompSize = data.length;
      const deflated = zlib.deflateRawSync(data, { level: 9 });
      if (deflated.length < data.length) {
        method = 8;
        comp = deflated;
      } else {
        comp = data;
      }
    }
    const mode = e.dir ? 0o040755 : (e.stat.mode & 0o111 ? 0o100755 : 0o100644);

    const local = Buffer.alloc(30);
    local.writeUInt32LE(0x04034b50, 0);
    local.writeUInt16LE(20, 4); // version needed
    local.writeUInt16LE(0x0800, 6); // UTF-8 names
    local.writeUInt16LE(method, 8);
    local.writeUInt16LE(time, 10);
    local.writeUInt16LE(day, 12);
    local.writeUInt32LE(crc, 14);
    local.writeUInt32LE(comp.length, 18);
    local.writeUInt32LE(uncompSize, 22);
    local.writeUInt16LE(nameBuf.length, 26);
    local.writeUInt16LE(0, 28);
    chunks.push(local, nameBuf, comp);

    const cd = Buffer.alloc(46);
    cd.writeUInt32LE(0x02014b50, 0);
    cd.writeUInt16LE((3 << 8) | 30, 4); // made by: unix, 3.0
    cd.writeUInt16LE(20, 6);
    cd.writeUInt16LE(0x0800, 8);
    cd.writeUInt16LE(method, 10);
    cd.writeUInt16LE(time, 12);
    cd.writeUInt16LE(day, 14);
    cd.writeUInt32LE(crc, 16);
    cd.writeUInt32LE(comp.length, 20);
    cd.writeUInt32LE(uncompSize, 24);
    cd.writeUInt16LE(nameBuf.length, 28);
    cd.writeUInt16LE(0, 30); // extra
    cd.writeUInt16LE(0, 32); // comment
    cd.writeUInt16LE(0, 34); // disk
    cd.writeUInt16LE(0, 36); // internal attrs
    cd.writeUInt32LE((mode << 16) >>> 0, 38); // external attrs
    cd.writeUInt32LE(offset, 42);
    central.push(cd, nameBuf);

    offset += local.length + nameBuf.length + comp.length;
  }

  const centralBuf = Buffer.concat(central);
  const eocd = Buffer.alloc(22);
  eocd.writeUInt32LE(0x06054b50, 0);
  eocd.writeUInt16LE(0, 4);
  eocd.writeUInt16LE(0, 6);
  eocd.writeUInt16LE(entries.length, 8);
  eocd.writeUInt16LE(entries.length, 10);
  eocd.writeUInt32LE(centralBuf.length, 12);
  eocd.writeUInt32LE(offset, 16);
  eocd.writeUInt16LE(0, 20);

  const zip = Buffer.concat([...chunks, centralBuf, eocd]);
  if (entries.length > 0xFFFF || offset > 0xFFFFFFFF) {
    console.error('zip-dir: too many entries / archive too large (zip64 not supported)');
    process.exit(1);
  }
  fs.writeFileSync(zipPath, zip);
  const total = entries.filter((e) => !e.dir).reduce((a, e) => a + e.stat.size, 0);
  console.log(`zip-dir: wrote ${zipPath} (${entries.length} entries, ${total} bytes of files -> ${zip.length} bytes)`);
}

main();
