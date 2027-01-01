import fs from 'node:fs';
import path from 'node:path';
import crypto from 'node:crypto';
import { fileURLToPath } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const root = path.resolve(here, '..');
const wasmBytes = fs.readFileSync(path.join(here, 'core.wasm'));
const { instance } = await WebAssembly.instantiate(wasmBytes, {});
const ex = instance.exports;
const mem = () => new Uint8Array(ex.memory.buffer);
const dec = new TextDecoder();
const err = () => dec.decode(mem().subarray(ex.get_error_ptr(), ex.get_error_ptr() + ex.get_error_len()));

let failures = 0;
function check(cond, msg) {
  if (!cond) { failures++; console.error('FAIL:', msg); }
  else console.log('ok  :', msg);
}
function putInput(bytes) {
  const p = ex.get_input_ptr();
  mem().set(bytes, p);
}
function putText(s) {
  const b = new TextEncoder().encode(s);
  mem().set(b, ex.get_text_ptr());
  return b.length;
}
const hex32 = (n) => '0x' + (n >>> 0).toString(16).toUpperCase().padStart(8, '0');

check(WebAssembly.Module.imports(new WebAssembly.Module(wasmBytes)).length === 0, 'wasm has no imports');
check(ex.get_input_cap() === 2097152 && ex.get_io_cap() === 4096, 'buffer capacities');

// memory map parsing (code4fukui-style descriptor)
const desc = '@Internal Flash   /0x08000000/04*016Kg,01*064Kg,03*128Kg';
check(ex.set_memory_map(putText(desc)) === 0, 'parse F411 descriptor: ' + (ex.get_segment_count() === 0 ? err() : 'ok'));
check(ex.get_segment_count() === 3, '3 memory segments');
check(ex.get_segment_start(0) === 0x08000000 && ex.get_segment_end(0) === 0x08010000 && ex.get_segment_sector_size(0) === 0x4000, 'segment 0 = 4x16K');
check(ex.get_segment_start(1) === 0x08010000 && ex.get_segment_sector_size(1) === 0x10000, 'segment 1 = 1x64K');
check(ex.get_segment_start(2) === 0x08020000 && ex.get_segment_end(2) === 0x08080000 && ex.get_segment_sector_size(2) === 0x20000, 'segment 2 = 3x128K');
check(ex.get_segment_flags(0) === 7, 'g properties = readable|erasable|writable');

// option bytes descriptor and non-writable/erasable flags
check(ex.set_memory_map(putText('@Option Bytes      /0x1FFFF800/01*016Be')) === 0, 'parse option bytes descriptor');
check(ex.get_segment_count() === 1 && ex.get_segment_sector_size(0) === 16 && ex.get_segment_flags(0) === 5, 'option segment = 16 bytes, flags 5');
check(ex.set_memory_map(putText('garbage')) !== 0 && err().length > 0, 'reject invalid descriptor: ' + err());
check(ex.set_memory_map(putText(desc)) === 0, 'restore F411 descriptor');

// support B / K / M units and comma spacing
check(ex.set_memory_map(putText('@X /0x08000000/1*1M g')) === 0 && ex.get_segment_sector_size(0) === 1048576, 'unit M test map');
check(ex.set_memory_map(putText(desc)) === 0, 'restore F411 descriptor after unit test');

// ---- firmware files ----
const fullHex = fs.readFileSync(path.join(root, 'v595', 'FULL.hex'));
putInput(fullHex);
check(ex.load_hex(fullHex.length) === 0, 'load FULL.hex: ' + (ex.get_image_size() ? 'ok' : err()));
check(ex.get_image_base() === 0x08000000, 'FULL.hex base 0x08000000');
check(ex.get_image_size() === 0x3ada4, 'FULL.hex size 0x3ada4');
const fullImg = mem().slice(ex.get_image_ptr(), ex.get_image_ptr() + ex.get_image_size());
check(crypto.createHash('sha256').update(fullImg).digest('hex') === '62712e49c8f31daa691c215e83661e4269c36b65acfc5db175a89bd58239a7ca', 'FULL.hex image SHA-256 matches Python conversion');
const dv = new DataView(fullImg.buffer, fullImg.byteOffset);
check(dv.getUint32(0, true) === 0x2000EEB0 && dv.getUint32(4, true) === 0x08000275, 'FULL.hex vector SP/Reset');
check(ex.build_erase_plan() === 0, 'build FULL.hex plan: ' + err());
const fullErase = Array.from({ length: ex.get_erase_count() }, (_, i) => ex.get_erase_addr(i));
check(JSON.stringify(fullErase.map(hex32)) === JSON.stringify(['0x08000000', '0x08004000', '0x08008000', '0x0800C000', '0x08010000', '0x08020000'].map(hex32)), 'FULL.hex erase sectors: ' + fullErase.map(hex32).join(','));
check(ex.get_block_count() === 118, 'FULL.hex blocks = 118');
check(ex.get_block_addr(0) === 0x08000000 && ex.get_block_addr(117) === 0x08000000 + 117 * 2048 && ex.get_block_len(117) === 1444, 'FULL.hex block addresses/lengths');
check(ex.get_block_ptr(0) === ex.get_image_ptr() && ex.get_block_ptr(117) === ex.get_image_ptr() + 117 * 2048, 'FULL.hex block pointers');

// verify_block
const b0 = mem().slice(ex.get_block_ptr(0), ex.get_block_ptr(0) + 2048);
mem().set(b0, ex.get_io_ptr());
check(ex.verify_block(0, 2048) === 0, 'verify block 0 match');
mem()[ex.get_io_ptr() + 7] ^= 0x5A;
check(ex.verify_block(0, 2048) === 8, 'verify block 0 mismatch at 1-based offset 8');
check(ex.verify_block(0, 2047) === -1, 'verify rejects short read');
check(ex.verify_block(118, 2048) === -2, 'verify rejects bad block index');
const lastLen = ex.get_block_len(117);
const last = mem().slice(ex.get_block_ptr(117), ex.get_block_ptr(117) + lastLen);
mem().set(last, ex.get_io_ptr());
check(ex.verify_block(117, lastLen) === 0, 'verify last partial block match');

// All-In-One_V5.hex
const aioHex = fs.readFileSync(path.join(root, 'v595', 'All-In-One_V5.hex'));
putInput(aioHex);
check(ex.load_hex(aioHex.length) === 0, 'load All-In-One_V5.hex: ' + err());
check(ex.get_image_base() === 0x08020000 && ex.get_image_size() === 0x1a4d8, 'All-In-One base 0x08020000 size 0x1a4d8');
const aioImg = mem().slice(ex.get_image_ptr(), ex.get_image_ptr() + ex.get_image_size());
check(crypto.createHash('sha256').update(aioImg).digest('hex') === 'f33868f0553792b5fe03240ddb8e8da791a2f2b2a63cdfffe88e0cb4c5a6daa8', 'All-In-One image SHA-256 matches');
check(ex.build_erase_plan() === 0 && ex.get_erase_count() === 1 && ex.get_erase_addr(0) === 0x08020000, 'All-In-One erase plan = 0x08020000 only');
check(ex.get_block_count() === 53 && ex.get_block_len(52) === 107736 - 52 * 2048, 'All-In-One blocks = 53');

// raw FULL.bin
const fullBin = fs.readFileSync(path.join(root, 'v595', 'FULL.bin'));
putInput(fullBin);
check(ex.load_bin(fullBin.length, 0x08000000) === 0, 'load FULL.bin: ' + err());
const binImg = mem().slice(ex.get_image_ptr(), ex.get_image_ptr() + ex.get_image_size());
check(Buffer.compare(Buffer.from(binImg), fullImg) === 0, 'FULL.bin identical to FULL.hex image');
check(ex.build_erase_plan() === 0 && ex.get_erase_count() === 6 && ex.get_block_count() === 118, 'FULL.bin plan identical');

// bad loads
putInput(new Uint8Array([1, 2, 3]));
check(ex.load_bin(3, 0x08000000) === 0, 'load 3-byte bin');
check(ex.build_erase_plan() === 0 && ex.get_erase_count() === 1 && ex.get_block_count() === 1, 'tiny bin plan = sector 0, 1 block');
check(ex.load_bin(3, 0x0807FFFE) !== 0, 'reject bin crossing flash end: ' + err());
check(ex.load_bin(3, 0x20000000) !== 0, 'reject bin outside flash: ' + err());
check(ex.load_bin(3, 0x08000000) === 0, 'reload tiny bin after rejected loads');

// HEX error handling: corrupt checksum
const badHex = Buffer.from(':\x020000040800F2\r\n:0400000011223344BB\r\n:00000001FF\r\n'.replace('\x02', '02'));
putInput(badHex);
check(ex.load_hex(badHex.length) !== 0 && err().includes('checksum'), 'reject bad HEX checksum: ' + err());
// 04 0000 04 0800 F2 sets ext=0x08000000; data record at 0x08000000 is valid; no EOF record.
const noEof = Buffer.from(':020000040800F2\n:040000001122334452\n');
putInput(noEof);
check(ex.load_hex(noEof.length) !== 0 && err().includes('end-of-file'), 'reject HEX without EOF: ' + err());
const outRange = Buffer.from(':020000040900F1\n:0400000000000000FC\n:00000001FF\n');
putInput(outRange);
check(ex.load_hex(outRange.length) !== 0 && err().includes('outside'), 'reject HEX outside internal flash: ' + err());

// command frames
const cp = ex.get_cmd_ptr();
check(ex.cmd_set_address(0x08020000) === 5 && Buffer.from(mem().slice(cp, cp + 5)).toString('hex') === '2100000208', 'SET_ADDRESS frame 21 00 00 02 08');
check(ex.cmd_erase_sector(0x08010000) === 5 && Buffer.from(mem().slice(cp, cp + 5)).toString('hex') === '4100000108', 'ERASE_SECTOR frame 41 00 00 01 08');
check(ex.cmd_erase_mass() === 1 && mem()[ex.get_cmd_ptr()] === 0x41, 'mass erase frame 41');
check(ex.cmd_get_commands() === 1 && mem()[ex.get_cmd_ptr()] === 0x00, 'GET_COMMANDS frame 00');

// status classification
check(ex.status_classify(0, 2) === 0 && ex.status_classify(0, 5) === 0 && ex.status_classify(0, 6) === 0 && ex.status_classify(0, 7) === 0, 'complete states 2/5/6/7');
check(ex.status_classify(0, 4) === 1 && ex.status_classify(0, 3) === 1 && ex.status_classify(0, 9) === 1, 'busy states 3/4/9');
check(ex.status_classify(1, 2) === 2 && ex.status_classify(0, 10) === 2 && ex.status_classify(0x0a, 10) === 2, 'error status / dfuERROR');

// fallback map
check(ex.use_f411_map() === 0 && ex.get_segment_count() === 8, 'F411 fallback map = 8 sectors');
check(ex.get_segment_sector_size(4) === 0x10000 && ex.get_segment_sector_size(5) === 0x20000 && ex.get_segment_sector_size(7) === 0x20000, 'fallback sector sizes');

console.log(failures === 0 ? '\nALL TESTS PASSED' : `\n${failures} TEST(S) FAILED`);
process.exit(failures === 0 ? 0 : 1);
