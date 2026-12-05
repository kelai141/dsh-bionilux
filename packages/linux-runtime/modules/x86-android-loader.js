const CHECK = Buffer.from('4c8d3500000000be040000004c89f7e80000000085c00f84', 'hex');
const ACCESS_WRAPPER = Buffer.from('b8150000000f05483d00f0ffff', 'hex');
const NO_SYSTEM_PRELOAD = Buffer.from('b8ffffffff', 'hex'); // mov eax, -1
const SYSTEM_PRELOAD = Buffer.from('/etc/ld.so.preload\0');
const CALL_OFFSET = 15;
const SKIP_TLS_SYSCALLS = [
  {
    name: 'set_robust_list',
    from: 'b81101000066480f6ec7660f6cc00f1182d80200000f05',
    // The loader ignores this return value. Preserve the TLS initialization between mov and syscall.
    to: 'b8daffffff66480f6ec7660f6cc00f1182d80200006690',
  },
  {
    name: 'rseq',
    from: 'b84e0100000f053d00f0ffff',
    to: '48c7c0daffffff3d00f0ffff',
  },
];

function loadSegments(buffer) {
  if (buffer.length < 64 || buffer.readUInt32BE(0) !== 0x7f454c46 ||
      buffer[4] !== 2 || buffer[5] !== 1 || buffer.readUInt16LE(18) !== 62) {
    throw new Error('Expected a little-endian x86_64 loader ELF');
  }
  const programHeaders = Number(buffer.readBigUInt64LE(32));
  const entrySize = buffer.readUInt16LE(54);
  const count = buffer.readUInt16LE(56);
  if (entrySize !== 56 || programHeaders + entrySize * count > buffer.length) {
    throw new Error('Invalid x86_64 loader program headers');
  }
  const segments = [];
  for (let i = 0; i < count; i += 1) {
    const header = programHeaders + i * entrySize;
    if (buffer.readUInt32LE(header) !== 1) continue; // PT_LOAD
    const offset = Number(buffer.readBigUInt64LE(header + 8));
    const address = Number(buffer.readBigUInt64LE(header + 16));
    const size = Number(buffer.readBigUInt64LE(header + 32));
    if (offset + size > buffer.length) throw new Error('Invalid x86_64 loader segment');
    segments.push({ offset, address, size, executable: (buffer.readUInt32LE(header + 4) & 1) !== 0 });
  }
  return segments;
}

function rewriteSites(buffer, output, segments, { name, syscall, from, to, count }) {
  const before = Buffer.from(from, 'hex');
  const after = Buffer.from(to, 'hex');
  const sites = [];
  for (const text of segments.filter(segment => segment.executable)) {
    for (const [pattern, already] of [[before, false], [after, true]]) {
      for (let offset = buffer.indexOf(pattern, text.offset);
        offset >= 0 && offset + pattern.length <= text.offset + text.size;
        offset = buffer.indexOf(pattern, offset + 1)) {
        sites.push({ offset, already, name, syscall });
      }
    }
  }
  if (sites.length !== count) throw new Error(`Expected ${count} x86_64 ${name} site(s), found ${sites.length}`);
  for (const site of sites) after.copy(output, site.offset);
  return sites;
}

/** Skip the loader's host-wide preload-file check; the launcher passes its own preload explicitly. */
export function patchX86AndroidLoader(buffer) {
  const segments = loadSegments(buffer);
  const fileOffset = address => {
    const segment = segments.find(item => address >= item.address && address < item.address + item.size);
    return segment ? segment.offset + address - segment.address : -1;
  };

  const sites = [];
  for (const text of segments.filter(segment => segment.executable)) {
    const end = text.offset + text.size;
    for (let start = buffer.indexOf(CHECK.subarray(0, 3), text.offset);
      start >= 0 && start + CHECK.length <= end;
      start = buffer.indexOf(CHECK.subarray(0, 3), start + 1)) {
      if (!buffer.subarray(start + 7, start + CALL_OFFSET).equals(CHECK.subarray(7, CALL_OFFSET)) ||
          !buffer.subarray(start + 20, start + CHECK.length).equals(CHECK.subarray(20))) continue;
      const base = text.address + start - text.offset;
      const pathname = fileOffset(base + 7 + buffer.readInt32LE(start + 3));
      if (pathname < 0 || !buffer.subarray(pathname, pathname + SYSTEM_PRELOAD.length).equals(SYSTEM_PRELOAD)) continue;
      const call = start + CALL_OFFSET;
      if (buffer.subarray(call, call + NO_SYSTEM_PRELOAD.length).equals(NO_SYSTEM_PRELOAD)) {
        sites.push({ offset: call, name: 'host-preload-file', already: true });
        continue;
      }
      if (buffer[call] !== 0xe8) continue;
      const target = fileOffset(base + CALL_OFFSET + 5 + buffer.readInt32LE(call + 1));
      if (target >= 0 && buffer.subarray(target, target + ACCESS_WRAPPER.length).equals(ACCESS_WRAPPER)) {
        sites.push({ offset: call, name: 'host-preload-file', already: false });
      }
    }
  }
  if (sites.length !== 1) throw new Error(`Expected one x86_64 host preload check, found ${sites.length}`);
  const patched = Buffer.from(buffer);
  NO_SYSTEM_PRELOAD.copy(patched, sites[0].offset);
  for (const sequence of SKIP_TLS_SYSCALLS) {
    sites.push(...rewriteSites(buffer, patched, segments, { ...sequence, count: 1 }));
  }
  return { buffer: patched, sites };
}

/** The same optional TLS calls also live in glibc's thread initialization. */
export function patchX86AndroidLibc(buffer) {
  const segments = loadSegments(buffer);
  const patched = Buffer.from(buffer);
  const robust = rewriteSites(buffer, patched, segments, {
    name: 'set_robust_list', syscall: 273, count: 2, from: 'b8110100000f05', to: 'b8daffffff4898',
  });
  const rseq = rewriteSites(buffer, patched, segments, {
    ...SKIP_TLS_SYSCALLS[1], syscall: 334, count: 1,
  });
  return { buffer: patched, sites: [...robust, ...rseq] };
}
