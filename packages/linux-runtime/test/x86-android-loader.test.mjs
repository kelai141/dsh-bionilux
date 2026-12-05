import assert from 'node:assert/strict';
import test from 'node:test';
import { patchX86AndroidLoader } from '../modules/x86-android-loader.js';

function loader() {
  const elf = Buffer.alloc(512);
  elf.writeUInt32BE(0x7f454c46);
  elf[4] = 2;
  elf[5] = 1;
  elf.writeUInt16LE(62, 18);
  elf.writeBigUInt64LE(64n, 32);
  elf.writeUInt16LE(56, 54);
  elf.writeUInt16LE(1, 56);
  elf.writeUInt32LE(1, 64);
  elf.writeUInt32LE(5, 68);
  elf.writeBigUInt64LE(512n, 96);
  Buffer.from('4c8d3579000000be040000004c89f7e82c00000085c00f84', 'hex').copy(elf, 128);
  Buffer.from('b8150000000f05483d00f0ffff', 'hex').copy(elf, 192);
  elf.write('/etc/ld.so.preload\0', 256);
  Buffer.from('b81101000066480f6ec7660f6cc00f1182d80200000f05', 'hex').copy(elf, 300);
  Buffer.from('b84e0100000f053d00f0ffff', 'hex').copy(elf, 350);
  return elf;
}

test('changes only the verified x86_64 system preload call and is idempotent', () => {
  const original = loader();
  const expected = Buffer.from(original);
  Buffer.from('b8ffffffff', 'hex').copy(expected, 143);
  Buffer.from('b8daffffff66480f6ec7660f6cc00f1182d80200006690', 'hex').copy(expected, 300);
  Buffer.from('48c7c0daffffff3d00f0ffff', 'hex').copy(expected, 350);
  const first = patchX86AndroidLoader(original);
  assert.deepEqual(first.buffer, expected);
  assert.equal(first.sites[0].already, false);
  const second = patchX86AndroidLoader(first.buffer);
  assert.deepEqual(second.buffer, first.buffer);
  assert.equal(second.sites[0].already, true);
});

test('rejects a different architecture, pathname or syscall wrapper', () => {
  const arm = loader();
  arm.writeUInt16LE(183, 18);
  assert.throws(() => patchX86AndroidLoader(arm), /x86_64 loader/);
  const wrongPath = loader();
  wrongPath[256] = 0;
  assert.throws(() => patchX86AndroidLoader(wrongPath), /found 0/);
  const wrongSyscall = loader();
  wrongSyscall[193] = 22;
  assert.throws(() => patchX86AndroidLoader(wrongSyscall), /found 0/);
});
