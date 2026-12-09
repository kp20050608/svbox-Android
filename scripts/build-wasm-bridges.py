#!/usr/bin/env python3
"""Generate verified Wasm32 Source-Compiled L2-B bridge module:
  hap/entry/src/main/resources/rawfile/wasm_libs/libsvbox_wasm_codec.wasm

Imports:
  env.ram (WebAssembly.Memory, aliased zero-copy to guest shared memfd arena)

Exports (matching HybridL2bSymId 1..7 in hybrid_rpc_proto.h):
  1. crc32(crc: i32, ptr: i32, len: i32) -> i32
  2. adler32(adler: i32, ptr: i32, len: i32) -> i32
  3. lz4_decompress_safe(src: i32, dst: i32, compSize: i32, maxDstSize: i32) -> i32
  4. xxh64(ptr: i32, len: i32, seedLo: i32, seedHi: i32, outPtr: i32) -> i32
  5. xxh32(ptr: i32, len: i32, seed: i32) -> i32
  6. fnv1a64(ptr: i32, len: i32, seedLo: i32, seedHi: i32, outPtr: i32) -> i32
  7. svbox_wasm_bench_mix(ptr: i32, len: i32, rounds: i32, outPtr: i32) -> i32

Zero external Wasm toolchain required; validated directly by HarmonyOS OH_JSVM
(TurboFan FORT JIT + WasmDiskCache).
"""
from pathlib import Path
import struct

REPO = Path(__file__).resolve().parents[1]
OUT_PATH = REPO / "hap/entry/src/main/resources/rawfile/wasm_libs/libsvbox_wasm_codec.wasm"

I32 = 0x7F
I64 = 0x7E
VOID = 0x40


class WasmBuf:
    def __init__(self) -> None:
        self.b = bytearray()

    def u8(self, v: int) -> None:
        self.b.append(v & 0xFF)

    def u32(self, v: int) -> None:
        v &= 0xFFFFFFFF
        while True:
            c = v & 0x7F
            v >>= 7
            if v:
                c |= 0x80
            self.b.append(c)
            if not v:
                break

    def s32(self, v: int) -> None:
        if v >= 0x80000000:
            v -= 0x100000000
        while True:
            c = v & 0x7F
            v >>= 7
            if (v == 0 and (c & 0x40) == 0) or (v == -1 and (c & 0x40) != 0):
                self.b.append(c)
                break
            self.b.append(c | 0x80)

    def s64(self, v: int) -> None:
        if v >= (1 << 63):
            v -= (1 << 64)
        while True:
            c = v & 0x7F
            v >>= 7
            if (v == 0 and (c & 0x40) == 0) or (v == -1 and (c & 0x40) != 0):
                self.b.append(c)
                break
            self.b.append(c | 0x80)

    def string(self, s: str) -> None:
        raw = s.encode("utf-8")
        self.u32(len(raw))
        self.b.extend(raw)

    def section(self, sec_id: int, body: "WasmBuf") -> None:
        self.u8(sec_id)
        self.u32(len(body.b))
        self.b.extend(body.b)

    # Instructions
    def block(self, bt: int = VOID) -> None: self.u8(0x02); self.u8(bt)
    def loop(self, bt: int = VOID) -> None: self.u8(0x03); self.u8(bt)
    def if_(self, bt: int = VOID) -> None: self.u8(0x04); self.u8(bt)
    def else_(self) -> None: self.u8(0x05)
    def end(self) -> None: self.u8(0x0B)
    def br(self, d: int) -> None: self.u8(0x0C); self.u32(d)
    def br_if(self, d: int) -> None: self.u8(0x0D); self.u32(d)
    def ret(self) -> None: self.u8(0x0F)
    def drop(self) -> None: self.u8(0x1A)
    def select(self) -> None: self.u8(0x1B)

    def lget(self, i: int) -> None: self.u8(0x20); self.u32(i)
    def lset(self, i: int) -> None: self.u8(0x21); self.u32(i)
    def ltee(self, i: int) -> None: self.u8(0x22); self.u32(i)

    def i32_load(self, off: int = 0) -> None: self.u8(0x28); self.u8(0); self.u32(off)
    def i64_load(self, off: int = 0) -> None: self.u8(0x29); self.u8(0); self.u32(off)
    def i32_load8_u(self, off: int = 0) -> None: self.u8(0x2D); self.u8(0); self.u32(off)
    def i32_load16_u(self, off: int = 0) -> None: self.u8(0x2F); self.u8(0); self.u32(off)
    def i64_load8_u(self, off: int = 0) -> None: self.u8(0x31); self.u8(0); self.u32(off)
    def i64_load32_u(self, off: int = 0) -> None: self.u8(0x35); self.u8(0); self.u32(off)
    def i32_store8(self, off: int = 0) -> None: self.u8(0x3A); self.u8(0); self.u32(off)
    def i64_store(self, off: int = 0) -> None: self.u8(0x37); self.u8(0); self.u32(off)

    def i32c(self, v: int) -> None: self.u8(0x41); self.s32(v)
    def i64c(self, v: int) -> None: self.u8(0x42); self.s64(v)

    def i32_eqz(self) -> None: self.u8(0x45)
    def i32_eq(self) -> None: self.u8(0x46)
    def i32_ne(self) -> None: self.u8(0x47)
    def i32_lt_s(self) -> None: self.u8(0x48)
    def i32_lt_u(self) -> None: self.u8(0x49)
    def i32_gt_s(self) -> None: self.u8(0x4A)
    def i32_gt_u(self) -> None: self.u8(0x4B)
    def i32_le_s(self) -> None: self.u8(0x4C)
    def i32_le_u(self) -> None: self.u8(0x4D)
    def i32_ge_s(self) -> None: self.u8(0x4E)
    def i32_ge_u(self) -> None: self.u8(0x4F)

    def i64_eqz(self) -> None: self.u8(0x50)

    def i32_add(self) -> None: self.u8(0x6A)
    def i32_sub(self) -> None: self.u8(0x6B)
    def i32_mul(self) -> None: self.u8(0x6C)
    def i32_rem_u(self) -> None: self.u8(0x70)
    def i32_and(self) -> None: self.u8(0x71)
    def i32_or(self) -> None: self.u8(0x72)
    def i32_xor(self) -> None: self.u8(0x73)
    def i32_shl(self) -> None: self.u8(0x74)
    def i32_shr_u(self) -> None: self.u8(0x76)
    def i32_rotl(self) -> None: self.u8(0x77)

    def i64_add(self) -> None: self.u8(0x7C)
    def i64_sub(self) -> None: self.u8(0x7D)
    def i64_mul(self) -> None: self.u8(0x7E)
    def i64_and(self) -> None: self.u8(0x83)
    def i64_or(self) -> None: self.u8(0x84)
    def i64_xor(self) -> None: self.u8(0x85)
    def i64_shl(self) -> None: self.u8(0x86)
    def i64_shr_u(self) -> None: self.u8(0x88)
    def i64_rotl(self) -> None: self.u8(0x89)
    def i64_ext_u(self) -> None: self.u8(0xAD)

    def mem_copy(self) -> None: self.u8(0xFC); self.u32(10); self.u8(0); self.u8(0)


def make_func_body(locals_decl: list[tuple[int, int]], emit_fn) -> WasmBuf:
    b = WasmBuf()
    b.u32(len(locals_decl))
    for cnt, ty in locals_decl:
        b.u32(cnt)
        b.u8(ty)
    emit_fn(b)
    b.end()
    return b


def emit_crc32(c: WasmBuf) -> None:
    # params: 0=crc(i32), 1=ptr(i32), 2=len(i32)
    # locals: 3=end(i32), 4=cur(i32)
    c.lget(1); c.i32_eqz()
    c.if_(); c.i32c(0); c.ret(); c.end()
    c.lget(2); c.i32_eqz()
    c.if_(); c.lget(0); c.ret(); c.end()

    c.lget(1); c.lget(2); c.i32_add(); c.lset(3)  # end = ptr + len
    c.lget(0); c.i32c(-1); c.i32_xor(); c.lset(4)  # cur = ~crc

    c.loop()
    c.lget(4); c.lget(1); c.i32_load8_u(); c.i32_xor(); c.lset(4)
    # 8x unrolled branchless bit step -> TurboFan compiles to straight TST+CSEL!
    for _ in range(8):
        c.lget(4); c.i32c(1); c.i32_shr_u()
        c.i32c(0xEDB88320); c.i32c(0)
        c.lget(4); c.i32c(1); c.i32_and()
        c.select()
        c.i32_xor()
        c.lset(4)
    c.lget(1); c.i32c(1); c.i32_add(); c.ltee(1)
    c.lget(3); c.i32_lt_u(); c.br_if(0)
    c.end()

    c.lget(4); c.i32c(-1); c.i32_xor()


def emit_adler32(c: WasmBuf) -> None:
    # params: 0=adler(i32), 1=ptr(i32), 2=len(i32)
    # locals: 3=s1, 4=s2, 5=chunk, 6=end
    c.lget(1); c.i32_eqz()
    c.if_(); c.i32c(1); c.ret(); c.end()

    c.lget(0); c.i32c(0xFFFF); c.i32_and(); c.lset(3)
    c.lget(0); c.i32c(16); c.i32_shr_u(); c.i32c(0xFFFF); c.i32_and(); c.lset(4)

    c.block()
    c.loop()
    c.lget(2); c.i32_eqz(); c.br_if(1)
    # chunk = min(len, 5552)
    c.i32c(5552); c.lget(2); c.lget(2); c.i32c(5552); c.i32_gt_u(); c.select(); c.lset(5)
    c.lget(2); c.lget(5); c.i32_sub(); c.lset(2)
    c.lget(1); c.lget(5); c.i32_add(); c.lset(6)
    c.loop()
    c.lget(3); c.lget(1); c.i32_load8_u(); c.i32_add(); c.ltee(3)
    c.lget(4); c.i32_add(); c.lset(4)
    c.lget(1); c.i32c(1); c.i32_add(); c.ltee(1)
    c.lget(6); c.i32_lt_u(); c.br_if(0)
    c.end()
    c.lget(3); c.i32c(65521); c.i32_rem_u(); c.lset(3)
    c.lget(4); c.i32c(65521); c.i32_rem_u(); c.lset(4)
    c.br(0)
    c.end()
    c.end()

    c.lget(4); c.i32c(16); c.i32_shl(); c.lget(3); c.i32_or()


def emit_lz4_decompress_safe(c: WasmBuf) -> None:
    # params: 0=src, 1=dst, 2=compSize, 3=maxDstSize
    # locals: 4=ip, 5=iend, 6=op, 7=oend, 8=tok, 9=litLen, 10=s, 11=offset, 12=matchLen, 13=mptr
    c.lget(2); c.i32c(0); c.i32_lt_s()
    c.lget(3); c.i32c(0); c.i32_lt_s(); c.i32_or()
    c.if_(); c.i32c(-1); c.ret(); c.end()
    c.lget(2); c.i32_eqz()
    c.if_(); c.i32c(0); c.ret(); c.end()

    c.lget(0); c.lset(4)
    c.lget(0); c.lget(2); c.i32_add(); c.lset(5)
    c.lget(1); c.lset(6)
    c.lget(1); c.lget(3); c.i32_add(); c.lset(7)

    c.block()
    c.loop()
    # if (ip >= iend) break
    c.lget(4); c.lget(5); c.i32_ge_u(); c.br_if(1)
    c.lget(4); c.i32_load8_u(); c.lset(8)
    c.lget(4); c.i32c(1); c.i32_add(); c.lset(4)

    # litLen = tok >>> 4
    c.lget(8); c.i32c(4); c.i32_shr_u(); c.ltee(9)
    c.i32c(15); c.i32_eq()
    c.if_()
    c.loop()
    c.lget(4); c.lget(5); c.i32_ge_u()
    c.if_(); c.i32c(-1); c.ret(); c.end()
    c.lget(4); c.i32_load8_u(); c.lset(10)
    c.lget(4); c.i32c(1); c.i32_add(); c.lset(4)
    c.lget(9); c.lget(10); c.i32_add(); c.lset(9)
    c.lget(10); c.i32c(255); c.i32_eq(); c.br_if(0)
    c.end()
    c.end()

    # Bounds check literal copy
    c.lget(9); c.lget(5); c.lget(4); c.i32_sub(); c.i32_gt_u()
    c.lget(9); c.lget(7); c.lget(6); c.i32_sub(); c.i32_gt_u(); c.i32_or()
    c.if_(); c.i32c(-1); c.ret(); c.end()

    c.lget(9); c.i32c(0); c.i32_gt_u()
    c.if_()
    c.lget(6); c.lget(4); c.lget(9); c.mem_copy()
    c.lget(4); c.lget(9); c.i32_add(); c.lset(4)
    c.lget(6); c.lget(9); c.i32_add(); c.lset(6)
    c.end()

    # End of block after final literals?
    c.lget(4); c.lget(5); c.i32_ge_u(); c.br_if(1)

    # Read 16-bit LE match offset
    c.lget(4); c.i32c(2); c.i32_add(); c.lget(5); c.i32_gt_u()
    c.if_(); c.i32c(-1); c.ret(); c.end()
    c.lget(4); c.i32_load16_u(); c.lset(11)
    c.lget(4); c.i32c(2); c.i32_add(); c.lset(4)

    c.lget(11); c.i32_eqz()
    c.lget(11); c.lget(6); c.lget(1); c.i32_sub(); c.i32_gt_u(); c.i32_or()
    c.if_(); c.i32c(-1); c.ret(); c.end()

    # matchLen = (tok & 15) + 4
    c.lget(8); c.i32c(15); c.i32_and(); c.ltee(12)
    c.i32c(15); c.i32_eq()
    c.if_()
    c.loop()
    c.lget(4); c.lget(5); c.i32_ge_u()
    c.if_(); c.i32c(-1); c.ret(); c.end()
    c.lget(4); c.i32_load8_u(); c.lset(10)
    c.lget(4); c.i32c(1); c.i32_add(); c.lset(4)
    c.lget(12); c.lget(10); c.i32_add(); c.lset(12)
    c.lget(10); c.i32c(255); c.i32_eq(); c.br_if(0)
    c.end()
    c.end()
    c.lget(12); c.i32c(4); c.i32_add(); c.lset(12)

    c.lget(12); c.lget(7); c.lget(6); c.i32_sub(); c.i32_gt_u()
    c.if_(); c.i32c(-1); c.ret(); c.end()

    # Match copy: non-overlapping -> bulk memory.copy; overlapping -> byte loop
    c.lget(6); c.lget(11); c.i32_sub(); c.lset(13)
    c.lget(11); c.lget(12); c.i32_ge_u()
    c.if_()
    c.lget(6); c.lget(13); c.lget(12); c.mem_copy()
    c.lget(6); c.lget(12); c.i32_add(); c.lset(6)
    c.else_()
    c.loop()
    c.lget(6); c.lget(13); c.i32_load8_u(); c.i32_store8()
    c.lget(6); c.i32c(1); c.i32_add(); c.lset(6)
    c.lget(13); c.i32c(1); c.i32_add(); c.lset(13)
    c.lget(12); c.i32c(1); c.i32_sub(); c.ltee(12)
    c.br_if(0)
    c.end()
    c.end()

    c.br(0)
    c.end()
    c.end()

    c.lget(6); c.lget(1); c.i32_sub()


P64_1 = 0x9E3779B185EBCA87
P64_2 = 0xC2B2AE3D27D4EB4F
P64_3 = 0x165667B19E3779F9
P64_4 = 0x85EBCA77C2B2AE63
P64_5 = 0x27D4EB2F165667C5


def emit_xxh64(c: WasmBuf) -> None:
    # params: 0=ptr(i32), 1=len(i32), 2=seedLo(i32), 3=seedHi(i32), 4=outPtr(i32)
    # locals: 5=p(i32), 6=end(i32), 7=limit(i32)
    #         8=seed(i64), 9=h64(i64), 10=v1, 11=v2, 12=v3, 13=v4, 14=k1
    c.lget(2); c.i64_ext_u()
    c.lget(3); c.i64_ext_u(); c.i64c(32); c.i64_shl(); c.i64_or(); c.lset(8)
    c.lget(0); c.lset(5)
    c.lget(0); c.lget(1); c.i32_add(); c.lset(6)

    def round64(acc_loc: int, load_off: int) -> None:
        c.lget(acc_loc)
        c.lget(5); c.i64_load(load_off); c.i64c(P64_2); c.i64_mul(); c.i64_add()
        c.i64c(31); c.i64_rotl()
        c.i64c(P64_1); c.i64_mul()
        c.lset(acc_loc)

    def merge_round64(v_loc: int) -> None:
        c.lget(v_loc); c.i64c(P64_2); c.i64_mul(); c.i64c(31); c.i64_rotl(); c.i64c(P64_1); c.i64_mul(); c.lset(14)
        c.lget(9); c.lget(14); c.i64_xor(); c.i64c(P64_1); c.i64_mul(); c.i64c(P64_4); c.i64_add(); c.lset(9)

    c.lget(1); c.i32c(32); c.i32_ge_u()
    c.if_()
    c.lget(8); c.i64c(P64_1); c.i64_add(); c.i64c(P64_2); c.i64_add(); c.lset(10)
    c.lget(8); c.i64c(P64_2); c.i64_add(); c.lset(11)
    c.lget(8); c.lset(12)
    c.lget(8); c.i64c(P64_1); c.i64_sub(); c.lset(13)
    c.lget(6); c.i32c(32); c.i32_sub(); c.lset(7)
    c.loop()
    round64(10, 0)
    round64(11, 8)
    round64(12, 16)
    round64(13, 24)
    c.lget(5); c.i32c(32); c.i32_add(); c.ltee(5)
    c.lget(7); c.i32_le_u(); c.br_if(0)
    c.end()

    c.lget(10); c.i64c(1); c.i64_rotl()
    c.lget(11); c.i64c(7); c.i64_rotl(); c.i64_add()
    c.lget(12); c.i64c(12); c.i64_rotl(); c.i64_add()
    c.lget(13); c.i64c(18); c.i64_rotl(); c.i64_add()
    c.lset(9)
    merge_round64(10)
    merge_round64(11)
    merge_round64(12)
    merge_round64(13)
    c.else_()
    c.lget(8); c.i64c(P64_5); c.i64_add(); c.lset(9)
    c.end()

    c.lget(9); c.lget(1); c.i64_ext_u(); c.i64_add(); c.lset(9)

    # 8-byte tail
    c.block()
    c.loop()
    c.lget(5); c.i32c(8); c.i32_add(); c.lget(6); c.i32_gt_u(); c.br_if(1)
    c.lget(5); c.i64_load(0); c.i64c(P64_2); c.i64_mul(); c.i64c(31); c.i64_rotl(); c.i64c(P64_1); c.i64_mul(); c.lset(14)
    c.lget(9); c.lget(14); c.i64_xor(); c.i64c(27); c.i64_rotl(); c.i64c(P64_1); c.i64_mul(); c.i64c(P64_4); c.i64_add(); c.lset(9)
    c.lget(5); c.i32c(8); c.i32_add(); c.lset(5)
    c.br(0)
    c.end()
    c.end()

    # 4-byte tail
    c.lget(5); c.i32c(4); c.i32_add(); c.lget(6); c.i32_le_u()
    c.if_()
    c.lget(9); c.lget(5); c.i64_load32_u(0); c.i64c(P64_1); c.i64_mul(); c.i64_xor()
    c.i64c(23); c.i64_rotl(); c.i64c(P64_2); c.i64_mul(); c.i64c(P64_3); c.i64_add(); c.lset(9)
    c.lget(5); c.i32c(4); c.i32_add(); c.lset(5)
    c.end()

    # 1-byte tail
    c.block()
    c.loop()
    c.lget(5); c.lget(6); c.i32_ge_u(); c.br_if(1)
    c.lget(9); c.lget(5); c.i64_load8_u(0); c.i64c(P64_5); c.i64_mul(); c.i64_xor()
    c.i64c(11); c.i64_rotl(); c.i64c(P64_1); c.i64_mul(); c.lset(9)
    c.lget(5); c.i32c(1); c.i32_add(); c.lset(5)
    c.br(0)
    c.end()
    c.end()

    # Avalanche
    c.lget(9); c.lget(9); c.i64c(33); c.i64_shr_u(); c.i64_xor(); c.i64c(P64_2); c.i64_mul(); c.lset(9)
    c.lget(9); c.lget(9); c.i64c(29); c.i64_shr_u(); c.i64_xor(); c.i64c(P64_3); c.i64_mul(); c.lset(9)
    c.lget(9); c.lget(9); c.i64c(32); c.i64_shr_u(); c.i64_xor(); c.lset(9)

    c.lget(4); c.lget(9); c.i64_store(0)
    c.i32c(0)


P32_1 = 0x9E3779B1
P32_2 = 0x85EBCA77
P32_3 = 0xC2B2AE3D
P32_4 = 0x27D4EB2F
P32_5 = 0x165667B1


def emit_xxh32(c: WasmBuf) -> None:
    # params: 0=ptr, 1=len, 2=seed
    # locals: 3=p, 4=end, 5=limit, 6=h32, 7=v1, 8=v2, 9=v3, 10=v4
    c.lget(0); c.lset(3)
    c.lget(0); c.lget(1); c.i32_add(); c.lset(4)

    def round32(acc: int, off: int) -> None:
        c.lget(acc); c.lget(3); c.i32_load(off); c.i32c(P32_2); c.i32_mul(); c.i32_add()
        c.i32c(13); c.i32_rotl(); c.i32c(P32_1); c.i32_mul(); c.lset(acc)

    c.lget(1); c.i32c(16); c.i32_ge_u()
    c.if_()
    c.lget(2); c.i32c(P32_1); c.i32_add(); c.i32c(P32_2); c.i32_add(); c.lset(7)
    c.lget(2); c.i32c(P32_2); c.i32_add(); c.lset(8)
    c.lget(2); c.lset(9)
    c.lget(2); c.i32c(P32_1); c.i32_sub(); c.lset(10)
    c.lget(4); c.i32c(16); c.i32_sub(); c.lset(5)
    c.loop()
    round32(7, 0); round32(8, 4); round32(9, 8); round32(10, 12)
    c.lget(3); c.i32c(16); c.i32_add(); c.ltee(3)
    c.lget(5); c.i32_le_u(); c.br_if(0)
    c.end()
    c.lget(7); c.i32c(1); c.i32_rotl()
    c.lget(8); c.i32c(7); c.i32_rotl(); c.i32_add()
    c.lget(9); c.i32c(12); c.i32_rotl(); c.i32_add()
    c.lget(10); c.i32c(18); c.i32_rotl(); c.i32_add()
    c.lset(6)
    c.else_()
    c.lget(2); c.i32c(P32_5); c.i32_add(); c.lset(6)
    c.end()

    c.lget(6); c.lget(1); c.i32_add(); c.lset(6)

    c.block()
    c.loop()
    c.lget(3); c.i32c(4); c.i32_add(); c.lget(4); c.i32_gt_u(); c.br_if(1)
    c.lget(6); c.lget(3); c.i32_load(0); c.i32c(P32_3); c.i32_mul(); c.i32_add()
    c.i32c(17); c.i32_rotl(); c.i32c(P32_4); c.i32_mul(); c.lset(6)
    c.lget(3); c.i32c(4); c.i32_add(); c.lset(3)
    c.br(0)
    c.end()
    c.end()

    c.block()
    c.loop()
    c.lget(3); c.lget(4); c.i32_ge_u(); c.br_if(1)
    c.lget(6); c.lget(3); c.i32_load8_u(0); c.i32c(P32_5); c.i32_mul(); c.i32_add()
    c.i32c(11); c.i32_rotl(); c.i32c(P32_1); c.i32_mul(); c.lset(6)
    c.lget(3); c.i32c(1); c.i32_add(); c.lset(3)
    c.br(0)
    c.end()
    c.end()

    c.lget(6); c.lget(6); c.i32c(15); c.i32_shr_u(); c.i32_xor(); c.i32c(P32_2); c.i32_mul(); c.lset(6)
    c.lget(6); c.lget(6); c.i32c(13); c.i32_shr_u(); c.i32_xor(); c.i32c(P32_3); c.i32_mul(); c.lset(6)
    c.lget(6); c.lget(6); c.i32c(16); c.i32_shr_u(); c.i32_xor()


def emit_fnv1a64(c: WasmBuf) -> None:
    # params: 0=ptr, 1=len, 2=seedLo, 3=seedHi, 4=outPtr
    # locals: 5=end(i32), 6=h(i64)
    c.lget(2); c.i64_ext_u()
    c.lget(3); c.i64_ext_u(); c.i64c(32); c.i64_shl(); c.i64_or(); c.ltee(6)
    c.i64_eqz()
    c.if_(); c.i64c(0xCBF29CE484222325); c.lset(6); c.end()

    c.lget(0); c.lget(1); c.i32_add(); c.lset(5)
    c.block()
    c.loop()
    c.lget(0); c.lget(5); c.i32_ge_u(); c.br_if(1)
    c.lget(6); c.lget(0); c.i64_load8_u(0); c.i64_xor()
    c.i64c(0x100000001B3); c.i64_mul(); c.lset(6)
    c.lget(0); c.i32c(1); c.i32_add(); c.lset(0)
    c.br(0)
    c.end()
    c.end()

    c.lget(4); c.lget(6); c.i64_store(0)
    c.i32c(0)


def emit_bench_mix(c: WasmBuf) -> None:
    # params: 0=ptr, 1=len, 2=rounds, 3=outPtr
    # locals: 4=p(i32), 5=end(i32), 6=acc(i64)
    c.i64c(0x9E3779B97F4A7C15); c.lset(6)
    c.lget(0); c.lget(1); c.i32c(~7); c.i32_and(); c.i32_add(); c.lset(5)

    c.block()
    c.loop()
    c.lget(2); c.i32_eqz(); c.br_if(1)
    c.lget(0); c.lset(4)
    c.block()
    c.loop()
    c.lget(4); c.lget(5); c.i32_ge_u(); c.br_if(1)
    c.lget(6); c.lget(4); c.i64_load(0); c.i64_xor()
    c.i64c(13); c.i64_rotl()
    c.i64c(0xBF58476D1CE4E5B9); c.i64_mul()
    c.lset(6)
    c.lget(4); c.i32c(8); c.i32_add(); c.lset(4)
    c.br(0)
    c.end()
    c.end()
    c.lget(2); c.i32c(1); c.i32_sub(); c.lset(2)
    c.br(0)
    c.end()
    c.end()

    c.lget(3); c.lget(6); c.i64_store(0)
    c.i32c(0)


def build_module() -> bytes:
    mod = WasmBuf()
    mod.b.extend(b"\x00asm\x01\x00\x00\x00")

    # Types:
    #   0: (i32, i32, i32) -> (i32)                  crc32, adler32, xxh32
    #   1: (i32, i32, i32, i32) -> (i32)             lz4_decompress_safe, svbox_wasm_bench_mix
    #   2: (i32, i32, i32, i32, i32) -> (i32)        xxh64, fnv1a64
    ts = WasmBuf()
    ts.u32(3)
    for nparams in (3, 4, 5):
        ts.u8(0x60)
        ts.u32(nparams)
        for _ in range(nparams):
            ts.u8(I32)
        ts.u32(1)
        ts.u8(I32)
    mod.section(1, ts)

    # Import: env.ram memory min=1
    imps = WasmBuf()
    imps.u32(1)
    imps.string("env")
    imps.string("ram")
    imps.u8(0x02)
    imps.u8(0x00)
    imps.u32(1)
    mod.section(2, imps)

    # Functions (7)
    fns = WasmBuf()
    fn_types = [0, 0, 1, 2, 0, 2, 1]
    fns.u32(len(fn_types))
    for t in fn_types:
        fns.u32(t)
    mod.section(3, fns)

    # Exports
    exps = WasmBuf()
    names = [
        "crc32",
        "adler32",
        "lz4_decompress_safe",
        "xxh64",
        "xxh32",
        "fnv1a64",
        "svbox_wasm_bench_mix",
    ]
    exps.u32(len(names))
    for idx, name in enumerate(names):
        exps.string(name)
        exps.u8(0x00)
        exps.u32(idx)
    mod.section(7, exps)

    # Code bodies
    bodies = [
        make_func_body([(2, I32)], emit_crc32),
        make_func_body([(4, I32)], emit_adler32),
        make_func_body([(10, I32)], emit_lz4_decompress_safe),
        make_func_body([(3, I32), (7, I64)], emit_xxh64),
        make_func_body([(8, I32)], emit_xxh32),
        make_func_body([(1, I32), (1, I64)], emit_fnv1a64),
        make_func_body([(2, I32), (1, I64)], emit_bench_mix),
    ]
    cs = WasmBuf()
    cs.u32(len(bodies))
    for bd in bodies:
        cs.u32(len(bd.b))
        cs.b.extend(bd.b)
    mod.section(10, cs)
    return bytes(mod.b)


def main() -> None:
    wasm = build_module()
    OUT_PATH.parent.mkdir(parents=True, exist_ok=True)
    OUT_PATH.write_bytes(wasm)
    print(f"Built {OUT_PATH} ({len(wasm)} bytes, 7 L2-B exports)")


if __name__ == "__main__":
    main()
