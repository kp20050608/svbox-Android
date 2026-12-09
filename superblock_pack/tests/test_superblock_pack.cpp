/* SPDX-License-Identifier: MIT */
/* Host-side equivalence & OTA hot-update unit tests for superblock_pack.
 * Compiles directly against superblock_pack/src/ sources on native aarch64! */
#include "superblock_abi.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

extern "C" const SvboxSuperblockPackV1* _start_superblocks(const SvboxSbHostApiV1* host);

static long hostRawSyscall(long nr, long a1, long a2, long a3, long a4, long a5, long a6) {
    return syscall(nr, a1, a2, a3, a4, a5, a6);
}

static uint32_t crc32_ieee(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1u));
    }
    return ~crc;
}

static void testOtaAndRegNat(const SvboxSuperblockPackV1* pack) {
    // Built-in denylist should block NetEase Protect StubApp & anonymous memory,
    // while allowing normal Unity/Bilibili libraries!
    assert(pack->should_skip_register_natives("/data/app/hs/lib/arm64/libStubApp.so") == 1);
    assert(pack->should_skip_register_natives("/data/app/hs/lib/arm64/libnesec.so") == 1);
    assert(pack->should_skip_register_natives("") == 1);
    assert(pack->should_skip_register_natives("/data/app/hs/lib/arm64/libil2cpp.so") == 0);
    assert(pack->should_skip_register_natives("/data/app/hs/lib/arm64/libunity.so") == 0);
    assert(pack->should_skip_register_natives("/data/app/bili/lib/arm64/libbili.so") == 0);

    // Build an OTA rules.sbpack in /tmp that denies "libcustomguard" and allows "libStubAppTest"
    const char* otaPath = "/tmp/test_sb_rules.sbpack";
    const char* armPath = "/tmp/test_sb_rules.sbpack.arm";
    unlink(otaPath);
    unlink(armPath);

    std::vector<uint8_t> payload;
    auto pushRec = [&](uint16_t type, const void* d, uint16_t len) {
        size_t pos = payload.size();
        size_t pad = (-static_cast<int>(len)) & 3;
        payload.resize(pos + 4 + len + pad, 0);
        std::memcpy(payload.data() + pos, &type, 2);
        std::memcpy(payload.data() + pos + 2, &len, 2);
        std::memcpy(payload.data() + pos + 4, d, len);
    };
    pushRec(SVBOX_SB_OTA_REC_REGNAT_DENY, "libcustomguard", 14);
    pushRec(SVBOX_SB_OTA_REC_REGNAT_ALLOW, "stubapp_allow", 13);
    uint32_t kv[2] = { SVBOX_SB_TUNE_MAX_CHAIN_BLOCKS, 24u };
    pushRec(SVBOX_SB_OTA_REC_TUNING_U32, kv, 8);

    SvboxSbOtaHeader hdr{};
    hdr.magic = SVBOX_SB_OTA_MAGIC;
    hdr.abi_version = SVBOX_SB_ABI_VERSION;
    hdr.pack_version = 42u;
    hdr.crc32 = crc32_ieee(payload.data(), payload.size());
    hdr.num_records = 3u;

    int fd = open(otaPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    assert(write(fd, &hdr, sizeof(hdr)) == static_cast<ssize_t>(sizeof(hdr)));
    assert(write(fd, payload.data(), payload.size()) == static_cast<ssize_t>(payload.size()));
    close(fd);

    assert(pack->reload_ota_rules(otaPath) == 0);
    assert(pack->should_skip_register_natives("/data/app/x/libcustomguard.so") == 1);
    assert(pack->should_skip_register_natives("/data/app/x/stubapp_allow.so") == 0);

    SvboxSbStatsV1 st{};
    st.struct_size = sizeof(st);
    pack->get_stats(&st);
    assert(st.ota_pack_version == 42u);

    // Corrupt CRC must be rejected
    hdr.crc32 ^= 0x12345678u;
    fd = open(otaPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    write(fd, &hdr, sizeof(hdr));
    write(fd, payload.data(), payload.size());
    close(fd);
    assert(pack->reload_ota_rules(otaPath) < 0);

    // Stale .arm sentinel must trigger crash-safe rollback
    fd = open(armPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    close(fd);
    assert(pack->reload_ota_rules(otaPath) == -2);

    unlink(otaPath);
    unlink(armPath);
    std::printf("[PASS] OTA rules.sbpack CRC32, rollback guard, and RegisterNatives denylist\n");
}

static void testMusttailEngine(const SvboxSuperblockPackV1* pack) {
    // 4 KiB page containing:
    //  [0] lsr  w1, w0, #5          (0x53057C01)
    //  [1] bfi  w1, w0, #3, #5      (0x331D1001)  -> rotate-right 8-bit by 5!
    //  [2] eor  w1, w1, #55         (0x52000421? use reg eor w1, w1, w2: 0x4A020021)
    //  [3] fmul v0.4s, v1.4s, v2.s[1] (0x4FA29020: Q=1,U=0,01111,size=10,L=1,M=0,Rm=2,opc=1001,H=0,0,Rn=1,Rd=0)
    //  [4] fmla v0.4s, v3.4s, v2.s[2] (0x4F821860: L=0,H=1 -> lane=2, opc=0001, Rn=3, Rd=0)
    //  [5] add  x4, x4, #1          (0x91000484)
    //  [6] subs x5, x5, #1          (0xF10004A5)
    //  [7] b.ne -28 (back to [0]!)  (0x54FFFF21)
    alignas(4096) uint32_t codePage[1024] = {};
    codePage[0] = 0x53057C01u; // lsr  w1, w0, #5
    codePage[1] = 0x331D1001u; // bfi  w1, w0, #3, #5
    codePage[2] = 0x4A020021u; // eor  w1, w1, w2
    codePage[3] = 0x4FA29020u; // fmul v0.4s, v1.4s, v2.s[1]
    codePage[4] = 0x4F821860u; // fmla v0.4s, v3.4s, v2.s[2]
    codePage[5] = 0x91000484u; // add  x4, x4, #1
    codePage[6] = 0xF10004A5u; // subs x5, x5, #1
    codePage[7] = 0x54FFFF21u; // b.ne -28 -> index 0

    SvboxSbIrInsn insns[1025] = {};
    for (int i = 0; i < 8; ++i) insns[i].asmOp = 0u; // IR_FALLBACK
    insns[8].asmOp = 1u; // IR_PAGE_END

    uint64_t pageVa = reinterpret_cast<uint64_t>(codePage);
    pack->optimize_page(insns, 8, pageVa, pageVa, pageVa + 32);
    assert(insns[0].asmOp == 204u /* op_ext_superblock */);

    uint64_t reg[34] = {};
    alignas(16) uint8_t vregs[32][16] = {};
    reg[0] = 0xA7u;
    reg[2] = 55u;
    reg[4] = 0u;
    reg[5] = 10u; // 10 chained iterations in a single musttail call!

    float v1[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    float v2[4] = {10.0f, 2.5f, 3.0f, 99.0f};
    float v3[4] = {0.5f, 1.0f, 1.5f, 2.0f};
    std::memcpy(vregs[1], v1, 16);
    std::memcpy(vregs[2], v2, 16);
    std::memcpy(vregs[3], v3, 16);

    SvboxSbExecCtx ctx{};
    ctx.reg = reg;
    ctx.curPc = pageVa;
    ctx.vregs = &vregs[0][0];
    ctx.pageBase = pageVa;
    ctx.pageIr = insns;

    int rc = pack->exec_ext_superblock(&ctx, &insns[0]);
    assert(rc == SVBOX_SB_EXEC_BRANCH_PC);
    assert(ctx.curPc == pageVa + 32);
    assert(reg[4] == 10u);
    assert(reg[5] == 0u);
    uint8_t expectByte = static_cast<uint8_t>(((0xA7u >> 5) | ((0xA7u << 3) & 0xFFu)) ^ 55u);
    assert((reg[1] & 0xFFu) == expectByte);

    float outV0[4];
    std::memcpy(outV0, vregs[0], 16);
    for (int k = 0; k < 4; ++k) {
        float expectF = v1[k] * v2[1] + v3[k] * v2[2];
        assert(std::fabs(outV0[k] - expectF) < 1e-5f);
    }

    SvboxSbStatsV1 st{};
    st.struct_size = sizeof(st);
    pack->get_stats(&st);
    assert(st.musttail_blocks_built >= 1u);
    assert(st.musttail_block_hits >= 1u);
    assert(st.musttail_insns_exec == 80u); // 10 iterations x 8 insns in 1 call!
    std::printf("[PASS] musttail engine: BFI + NEON FMLA.4S[e] + 10x self-loop chaining (%llu insns in 1 call)\n",
                static_cast<unsigned long long>(st.musttail_insns_exec));
}

static void testRotXorLoopKernel(const SvboxSuperblockPackV1* pack) {
    alignas(4096) uint32_t codePage[1024] = {};
    // Exact Clang-generated rotated-XOR byte decrypt loop:
    //  [0] ldrb w8, [x0, x2]
    //  [1] lsr  w9, w8, #5
    //  [2] bfi  w9, w8, #3, #5
    //  [3] eor  w9, w9, w3
    //  [4] strb w9, [x0, x2]
    //  [5] add  x2, x2, #1
    //  [6] cmp  x2, x1; b.ne [0] (fused IR_SB_CMP_REG64_BCOND)
    codePage[0] = 0x38626808u;
    codePage[1] = 0x53057D09u;
    codePage[2] = 0x331D1109u;
    codePage[3] = 0x4A030129u;
    codePage[4] = 0x38226809u;
    codePage[5] = 0x91000442u;
    codePage[6] = 0xEB01005Fu;
    codePage[7] = 0x54FFFF21u;

    uint64_t pageVa = reinterpret_cast<uint64_t>(codePage);
    SvboxSbIrInsn insns[1025] = {};
    insns[0] = { 100u /* ldr8_reg */, 8, 0, 2, 0, 0, 0, 0 };
    insns[1] = { 0u, 9, 8, 32, 0, 0, 0, 0 };
    insns[2] = { 0u, 9, 8, 32, 0, 0, 0, 0 };
    insns[3] = { 0u, 9, 9, 3, 0, 0, 0, 0 };
    insns[4] = { 101u /* str8_reg */, 9, 0, 2, 0, 0, 0, 0 };
    insns[5] = { 21u /* add_imm64 */, 2, 2, 32, 0, 0, 0, 1 };
    insns[6] = { 168u /* sb_cmp_reg64_bcond */, 33, 2, 1, 1 /* NE */, 0, 0, static_cast<int64_t>(pageVa) };

    pack->optimize_page(insns, 8, pageVa, pageVa, pageVa + 32);
    assert(insns[0].asmOp == 204u /* op_ext_superblock */);

    std::vector<uint8_t> buf(4099), ref(4099);
    for (size_t i = 0; i < buf.size(); ++i) {
        uint8_t v = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
        buf[i] = v;
        ref[i] = static_cast<uint8_t>(((v >> 5) | ((v << 3) & 0xFFu)) ^ 55u);
    }

    uint64_t reg[34] = {};
    alignas(16) uint8_t vregs[32][16] = {};
    reg[0] = reinterpret_cast<uint64_t>(buf.data());
    reg[1] = buf.size();
    reg[2] = 0u;
    reg[3] = 55u;

    SvboxSbExecCtx ctx{};
    ctx.reg = reg;
    ctx.curPc = pageVa;
    ctx.vregs = &vregs[0][0];
    ctx.pageBase = pageVa;
    ctx.pageIr = insns;

    int rc = pack->exec_ext_superblock(&ctx, &insns[0]);
    assert(rc == SVBOX_SB_EXEC_BRANCH_PC);
    assert(ctx.curPc == pageVa + 32);
    assert(reg[2] == buf.size());
    assert(std::memcmp(buf.data(), ref.data(), buf.size()) == 0);
    std::printf("[PASS] ROT_XOR8 NEON 16B/iter whole-loop kernel (4099 bytes exact match)\n");
}

static void testMusttailMemAndPac(const SvboxSuperblockPackV1* pack) {
    // Test:
    //  [0] paciasp                    (0xD503233F)
    //  [1] stp x29, x30, [sp, #-16]!  (0xA9BF7BFD)
    //  [2] ldrb w8, [x20], #1         (0x38401688)  <- post-index byte load
    //  [3] strb w8, [x19], #1         (0x38001668)  <- exact live #1 IR_FALLBACK in Bilibili!
    //  [4] subs x21, x21, #1          (0xF10006B5)
    //  [5] b.ne -12 (back to [2]!)    (0x54FFFFA1)
    //  [6] add v0.2d, v0.2d, v1.2d    (0x4EE18400)  <- exact live #3 IR_FALLBACK in Bilibili!
    //  [7] ldp x29, x30, [sp], #16    (0xA8C17BFD)
    //  [8] autiasp                    (0xD50323BF)
    //  [9] ldp x0, x1, [x0, #0]       (0xA9400400)  <- aliasing LDP (Rt == Rn)!
    // [10] ldr q2, [x22, #0]          (0x3DC002C2)
    // [11] str q2, [x23, #16]         (0x3D8006E2)
    alignas(4096) uint32_t codePage[1024] = {};
    codePage[0]  = 0xD503233Fu; // paciasp
    codePage[1]  = 0xA9BF7BFDu; // stp x29, x30, [sp, #-16]!
    codePage[2]  = 0x38401688u; // ldrb w8, [x20], #1
    codePage[3]  = 0x38001668u; // strb w8, [x19], #1
    codePage[4]  = 0xF10006B5u; // subs x21, x21, #1
    codePage[5]  = 0x54FFFFA1u; // b.ne [2]
    codePage[6]  = 0x4EE18400u; // add v0.2d, v0.2d, v1.2d
    codePage[7]  = 0xA8C17BFDu; // ldp x29, x30, [sp], #16
    codePage[8]  = 0xD50323BFu; // autiasp
    codePage[9]  = 0xA9400400u; // ldp x0, x1, [x0, #0]
    codePage[10] = 0x3DC002C2u; // ldr q2, [x22, #0]
    codePage[11] = 0x3D8006E2u; // str q2, [x23, #16]

    SvboxSbIrInsn insns[1025] = {};
    for (int i = 0; i < 12; ++i) insns[i].asmOp = 0u;
    insns[12].asmOp = 1u;

    uint64_t pageVa = reinterpret_cast<uint64_t>(codePage);
    pack->optimize_page(insns, 12, pageVa, pageVa, pageVa + 48);
    // Block 0: [0..1] (fallthrough-chained to [2] because [2] is branch leader!)
    // Block 1: [2..5] (self-loop chained to [2], fallthrough-chained to [6]!)
    // Block 2: [6..11]
    assert(insns[0].asmOp == 204u);
    assert(insns[2].asmOp == 204u);
    assert(insns[6].asmOp == 204u);

    alignas(16) uint8_t fakeStack[64] = {};
    uint8_t srcBytes[20];
    uint8_t dstBytes[20] = {};
    for (int i = 0; i < 20; ++i) srcBytes[i] = static_cast<uint8_t>(0x30 + i);
    uint64_t pairMem[2] = { 0x1122334455667788ULL, 0xAABBCCDDEEFF0011ULL };
    alignas(16) uint8_t qSrc[16];
    alignas(16) uint8_t qDst[32] = {};
    for (int i = 0; i < 16; ++i) qSrc[i] = static_cast<uint8_t>(0xA0 + i);

    uint64_t reg[34] = {};
    alignas(16) uint8_t vregs[32][16] = {};
    reg[0]  = reinterpret_cast<uint64_t>(pairMem);
    reg[19] = reinterpret_cast<uint64_t>(dstBytes);
    reg[20] = reinterpret_cast<uint64_t>(srcBytes);
    reg[21] = 20u;
    reg[22] = reinterpret_cast<uint64_t>(qSrc);
    reg[23] = reinterpret_cast<uint64_t>(qDst);
    reg[29] = 0xCAFEBABE12345678ULL;
    reg[30] = 0x0000007F12345678ULL;
    reg[31] = reinterpret_cast<uint64_t>(fakeStack + 48); // SP

    uint64_t v0Init[2] = { 100ULL, 200ULL };
    uint64_t v1Init[2] = { 55ULL,  77ULL };
    std::memcpy(vregs[0], v0Init, 16);
    std::memcpy(vregs[1], v1Init, 16);

    SvboxSbExecCtx ctx{};
    ctx.reg = reg;
    ctx.curPc = pageVa;
    ctx.vregs = &vregs[0][0];
    ctx.pageBase = pageVa;
    ctx.pageIr = insns;

    // Executes ALL 3 blocks (including 20-iteration byte copy loop!) in a SINGLE musttail call!
    int rc = pack->exec_ext_superblock(&ctx, &insns[0]);
    assert(rc == SVBOX_SB_EXEC_BRANCH_PC);
    assert(ctx.curPc == pageVa + 48);
    assert(std::memcmp(dstBytes, srcBytes, 20) == 0);
    assert(reg[21] == 0u);
    assert(reg[29] == 0xCAFEBABE12345678ULL);
    assert(reg[30] == 0x0000007F12345678ULL);
    assert(reg[31] == reinterpret_cast<uint64_t>(fakeStack + 48));
    assert(reg[0] == 0x1122334455667788ULL);
    assert(reg[1] == 0xAABBCCDDEEFF0011ULL);
    uint64_t v0Out[2];
    std::memcpy(v0Out, vregs[0], 16);
    assert(v0Out[0] == 155ULL && v0Out[1] == 277ULL);
    assert(std::memcmp(qDst + 16, qSrc, 16) == 0);
    std::printf("[PASS] musttail full-block memory + PAC + NEON ADD.2D + fallthrough/loop chaining\n");

    // Verify SB_MEM_GUARD exact-PC bailout on NULL, TBI-tagged NULL, and non-canonical addresses
    // without mutating base or dest registers!
    const uint64_t badAddrs[3] = {
        0x0000000000000018ULL, // NULL + 0x18
        0xB400000000000018ULL, // TBI-tagged NULL + 0x18
        0x0040000012345678ULL, // non-canonical (bits 55:48 non-zero)
    };
    for (int t = 0; t < 3; ++t) {
        reg[19] = badAddrs[t];
        reg[20] = reinterpret_cast<uint64_t>(srcBytes);
        reg[21] = 5u;
        ctx.curPc = pageVa + 8;
        rc = pack->exec_ext_superblock(&ctx, &insns[2]);
        assert(rc == SVBOX_SB_EXEC_BRANCH_PC);
        assert(ctx.curPc == pageVa + 12); // exact PC of [3] strb w8, [x19], #1!
        assert(reg[19] == badAddrs[t]);   // post-index base NOT mutated before guard!
        assert(reg[20] == reinterpret_cast<uint64_t>(srcBytes) + 1u); // [2] already committed cleanly
    }
    std::printf("[PASS] SB_MEM_GUARD TBI-safe exact-PC bailout (NULL, tagged-NULL, non-canonical)\n");
}

static void testAtomicsAndNeon8B(const SvboxSuperblockPackV1* pack) {
    // Exact live opcodes from Bilibili & Hearthstone PROF_FB:
    //  [0] ldar w0, [x22]           (0x88dffec0)
    //  [1] ldaddal x1, x2, [x23]    (0xf8e102e2) -> old=[x23], [x23]+=x1, x2=old
    //  [2] swpal w3, w4, [x22]      (0xb8e382c4) -> old=[x22], [x22]=w3, w4=old
    //  [3] casal x5, x6, [x23]      (0xc8e5fee6) -> if [x23]==x5: [x23]=x6; x5=old
    //  [4] stlr w7, [x22]           (0x889ffec7)
    //  [5] dmb ish                  (0xd5033bbf)
    //  [6] movi v3.8b, #0x7a        (0x0f03e743) -> Hearthstone live #2!
    //  [7] eor  v1.8b, v2.8b, v3.8b (0x2e231c41) -> Hearthstone live #1!
    alignas(4096) uint32_t codePage[1024] = {};
    codePage[0] = 0x88DFFEC0u;
    codePage[1] = 0xF8E102E2u;
    codePage[2] = 0xB8E382C4u;
    codePage[3] = 0xC8E5FEE6u;
    codePage[4] = 0x889FFEC7u;
    codePage[5] = 0xD5033BBFu;
    codePage[6] = 0x0F03E743u;
    codePage[7] = 0x2E231C41u;

    SvboxSbIrInsn insns[1025] = {};
    for (int i = 0; i < 8; ++i) insns[i].asmOp = 0u;
    insns[8].asmOp = 1u;

    uint64_t pageVa = reinterpret_cast<uint64_t>(codePage);
    pack->optimize_page(insns, 8, pageVa, pageVa, pageVa + 32);
    assert(insns[0].asmOp == 204u);

    alignas(8) uint32_t cell32 = 100u;
    alignas(8) uint64_t cell64 = 1000ULL;
    uint64_t reg[34] = {};
    alignas(16) uint8_t vregs[32][16] = {};
    reg[22] = reinterpret_cast<uint64_t>(&cell32);
    reg[23] = reinterpret_cast<uint64_t>(&cell64);
    reg[1]  = 23ULL;   // ldaddal delta
    reg[3]  = 777u;    // swpal new val
    reg[5]  = 1023ULL; // casal expected (matches 1000+23!)
    reg[6]  = 9999ULL; // casal desired
    reg[7]  = 555u;    // stlr final val

    uint64_t v2Init[2] = { 0x0102030405060708ULL, 0xDEADBEEFDEADBEEFULL };
    std::memcpy(vregs[2], v2Init, 16);

    SvboxSbExecCtx ctx{};
    ctx.reg = reg;
    ctx.curPc = pageVa;
    ctx.vregs = &vregs[0][0];
    ctx.pageBase = pageVa;
    ctx.pageIr = insns;

    int rc = pack->exec_ext_superblock(&ctx, &insns[0]);
    assert(rc == SVBOX_SB_EXEC_BRANCH_PC);
    assert(ctx.curPc == pageVa + 32);
    assert(reg[0] == 100u);      // ldar
    assert(reg[2] == 1000ULL);   // ldaddal old
    assert(reg[4] == 100u);      // swpal old
    assert(reg[5] == 1023ULL);   // casal old (matched!)
    assert(cell64 == 9999ULL);   // casal stored
    assert(cell32 == 555u);      // stlr stored
    uint64_t v1Out[2];
    std::memcpy(v1Out, vregs[1], 16);
    assert(v1Out[0] == (0x0102030405060708ULL ^ 0x7A7A7A7A7A7A7A7AULL));
    assert(v1Out[1] == 0ULL);    // 64-bit .8B zeros upper 64 bits!
    std::printf("[PASS] LDAR/STLR + ARMv8.1 LSE LDADDAL/SWPAL/CASAL + DMB + NEON EOR.8B/MOVI.8B\n");

    // Verify Hearthstone 5.2M-hit #1 (SHL.4S 0x4f385442) + Bilibili remaining top-3 (MOVI.2S, INS.D, DUP.2D)
    alignas(4096) uint32_t code2[1024] = {};
    code2[0] = 0x4F385442u; // shl  v2.4s, v2.4s, #24
    code2[1] = 0x6F280442u; // ushr v2.4s, v2.4s, #24 (immh=5, immb=0 -> 64-40=24)
    code2[2] = 0x0F000421u; // movi v1.2s, #1
    code2[3] = 0x4E080D00u; // dup  v0.2d, x8
    code2[4] = 0x6E180420u; // ins  v0.d[1], v1.d[0]

    SvboxSbIrInsn insns2[1025] = {};
    for (int i = 0; i < 5; ++i) insns2[i].asmOp = 0u;
    insns2[5].asmOp = 1u;
    uint64_t p2 = reinterpret_cast<uint64_t>(code2);
    pack->optimize_page(insns2, 5, p2, p2, p2 + 20);
    assert(insns2[0].asmOp == 204u);

    uint32_t v2in[4] = { 0x12345678u, 0xAABBCCDDu, 0x000000FFu, 0x80000001u };
    std::memcpy(vregs[2], v2in, 16);
    reg[8] = 0x1122334455667788ULL;
    ctx.curPc = p2;
    ctx.pageBase = p2;
    ctx.pageIr = insns2;
    rc = pack->exec_ext_superblock(&ctx, &insns2[0]);
    assert(rc == SVBOX_SB_EXEC_BRANCH_PC && ctx.curPc == p2 + 20);
    uint32_t v2out[4];
    std::memcpy(v2out, vregs[2], 16);
    assert(v2out[0] == 0x78u && v2out[1] == 0xDDu && v2out[2] == 0xFFu && v2out[3] == 0x01u);
    uint64_t v0out[2];
    std::memcpy(v0out, vregs[0], 16);
    assert(v0out[0] == 0x1122334455667788ULL);
    assert(v0out[1] == 0x0000000100000001ULL);
    std::printf("[PASS] NEON SHL.4S / USHR.4S / MOVI.2S / DUP.2D / INS.D elem\n");
}

static void testCodecCryptoNeon(const SvboxSuperblockPackV1* pack) {
    // Exact live Bilibili 434M-fallback Top-3 + Hearthstone 6.96M-hit UXTL + LD1/ST1/LD1R + Crypto!
    //  [0] adcs x17, x12, x22        (0xBA160191) -> Bilibili fb_top2 (6.81M hits!)
    //  [1] clz  x9, x8               (0xDAC01109) -> Bilibili fb_top3 (2.89M hits!)
    //  [2] movi d0, #0x000000000000ffff (0x2F00E460) -> Bilibili fb_top1 (23.36M hits!)
    //  [3] uxtl v5.4s, v5.4h         (0x2F10A4A5) -> Hearthstone fb_top1 (6.96M hits!)
    //  [4] ld1  {v6.16b, v7.16b}, [x10], #32 (0x4CDFAA46? 0x4CDFA946: Q=1,post=1,L=1,Rm=31,opc=10,sz=0,Rn=10,Rt=6)
    //  [5] st1  {v6.16b}, [x11], #16 (0x4C9F7966: Q=1,post=1,L=0,Rm=31,opc=7,sz=0,Rn=11,Rt=6)
    //  [6] ld1r {v8.4s}, [x12]       (0x4D40C988: Q=1,post=0,L=1,Rm=0,1100,sz=2,Rn=12,Rt=8)
    //  [7] umov w13, v6.b[3]         (0x0E073CCDu) -> Hearthstone 27.8M-hit op!
    //  [8] ins  v9.b[2], w13         (0x4E051DA9u) -> Hearthstone 20.9M-hit op!
    //  [9] aese v10.16b, v11.16b     (0x4E28496Au)
    // [10] ucvtf d12, w13            (0x1E6301ACu) -> Bilibili 90K-hit op!
    alignas(4096) uint32_t code[1024] = {};
    code[0]  = 0xBA160191u;
    code[1]  = 0xDAC01109u;
    code[2]  = 0x2F00E460u;
    code[3]  = 0x2F10A4A5u;
    code[4]  = 0x4CDFA946u; // ld1 {v6.16b, v7.16b}, [x10], #32
    code[5]  = 0x4C9F7966u; // st1 {v6.16b}, [x11], #16
    code[6]  = 0x4D40C988u; // ld1r {v8.4s}, [x12]
    code[7]  = 0x0E073CCDu; // umov w13, v6.b[3] (imm5 = 00111 -> byte 3)
    code[8]  = 0x4E051DA9u; // ins v9.b[2], w13 (imm5 = 00101 -> byte 2)
    code[9]  = 0x4E28496Au; // aese v10.16b, v11.16b
    code[10] = 0x1E6301ACu; // ucvtf d12, w13

    SvboxSbIrInsn insns[1025] = {};
    for (int i = 0; i < 11; ++i) insns[i].asmOp = 0u;
    insns[11].asmOp = 1u;
    uint64_t pageVa = reinterpret_cast<uint64_t>(code);
    pack->optimize_page(insns, 11, pageVa, pageVa, pageVa + 44);
    assert(insns[0].asmOp == 204u);

    alignas(16) uint8_t src32[32];
    for (int i = 0; i < 32; ++i) src32[i] = static_cast<uint8_t>(i + 1);
    alignas(16) uint8_t dst16[16] = {};
    uint32_t repVal = 0xCAFEBABEu;

    uint64_t reg[34] = {};
    alignas(16) uint8_t vregs[32][16] = {};
    reg[8]  = 0x0000000000010000ULL; // CLZ = 47
    reg[10] = reinterpret_cast<uint64_t>(src32);
    reg[11] = reinterpret_cast<uint64_t>(dst16);
    reg[12] = reinterpret_cast<uint64_t>(&repVal);
    reg[22] = 100ULL;

    uint16_t v5in[4] = { 10, 20, 300, 65000 };
    std::memcpy(vregs[5], v5in, 8);

    SvboxSbExecCtx ctx{};
    ctx.reg = reg;
    ctx.curPc = pageVa;
    ctx.nzcv = (1u << 29); // C = 1!
    ctx.vregs = &vregs[0][0];
    ctx.pageBase = pageVa;
    ctx.pageIr = insns;

    int rc = pack->exec_ext_superblock(&ctx, &insns[0]);
    assert(rc == SVBOX_SB_EXEC_BRANCH_PC && ctx.curPc == pageVa + 44);
    assert(reg[17] == reinterpret_cast<uint64_t>(&repVal) + 100ULL + 1ULL); // ADCS with C=1!
    assert(reg[9] == 47ULL); // CLZ!
    uint64_t d0[2]; std::memcpy(d0, vregs[0], 16);
    assert(d0[0] == 0x000000000000FFFFULL && d0[1] == 0ULL); // MOVI D0!
    uint32_t v5out[4]; std::memcpy(v5out, vregs[5], 16);
    assert(v5out[0] == 10u && v5out[1] == 20u && v5out[2] == 300u && v5out[3] == 65000u); // UXTL!
    assert(reg[10] == reinterpret_cast<uint64_t>(src32) + 32u); // LD1 post-imm!
    assert(reg[11] == reinterpret_cast<uint64_t>(dst16) + 16u); // ST1 post-imm!
    assert(std::memcmp(dst16, src32, 16) == 0);
    uint32_t v8out[4]; std::memcpy(v8out, vregs[8], 16);
    assert(v8out[0] == repVal && v8out[3] == repVal); // LD1R!
    assert(reg[13] == 4ULL); // UMOV v6.b[3] == src32[3] == 4!
    assert(vregs[9][2] == 4u); // INS v9.b[2], w13!
    double d12 = 0.0; std::memcpy(&d12, vregs[12], 8);
    assert(std::fabs(d12 - 4.0) < 1e-9); // UCVTF d12, w13!
    std::printf("[PASS] Codec/Crypto/NEON: ADCS + CLZ + MOVI D0 + UXTL + LD1/ST1/LD1R + UMOV.B + INS.B + AESE + UCVTF D\n");
}

static void testCrossPageBlRetAndNewOps(const SvboxSuperblockPackV1* pack) {
    // Part 1: Verify ADD.2S, REV64.4S, EXT.16B, SHA1H/SHA1SU1, LDAXR/STLXR + CLREX
    alignas(4096) uint32_t rawOps[1024];
    for (int i = 0; i < 1024; ++i) rawOps[i] = 0xD503201Fu;
    // 0: ADD V2.2S, V0.2S, V1.2S     -> 0x0EA18402
    rawOps[0] = 0x0EA18402u;
    // 1: REV64 V3.4S, V0.4S          -> 0x4EA00803
    rawOps[1] = 0x4EA00803u;
    // 2: EXT V4.16B, V0.16B, V1.16B, #4 -> 0x6E012004
    rawOps[2] = 0x6E012004u;
    // 3: SHA1H S5, S0                -> 0x5E280805
    rawOps[3] = 0x5E280805u;
    // 4: SHA1SU1 V6.4S, V1.4S        -> 0x5E281826
    rawOps[4] = 0x5E281826u;
    // 5: LDAXR X9, [X10]             -> 0xC85FFD49
    rawOps[5] = 0xC85FFD49u;
    // 6: ADD X9, X9, #7              -> 0x91001D29
    rawOps[6] = 0x91001D29u;
    // 7: STLXR W11, X9, [X10]        -> 0xC80BFD49
    rawOps[7] = 0xC80BFD49u;
    // 8: LDAXR X12, [X10]            -> 0xC85FFD4C
    rawOps[8] = 0xC85FFD4Cu;
    // 9: CLREX                       -> 0xD5033F5F
    rawOps[9] = 0xD5033F5Fu;
    // 10: STLXR W13, X9, [X10]       -> 0xC80DFD49 (must fail -> W13=1!)
    rawOps[10] = 0xC80DFD49u;
    // 11: RET                        -> 0xD65F03C0
    rawOps[11] = 0xD65F03C0u;

    SvboxSbIrInsn page0[1025] = {};
    for (int i = 0; i < 12; ++i) page0[i].asmOp = 0u;
    page0[12].asmOp = 1u;
    const uint64_t page0Va = reinterpret_cast<uint64_t>(rawOps);
    pack->optimize_page(page0, 12u, page0Va, page0Va, page0Va + 48u);
    assert(page0[0].asmOp == 204u);

    uint64_t reg[34] = {};
    alignas(16) uint8_t vregs[32][16] = {};
    alignas(8) uint64_t exclMem = 100ULL;
    reg[10] = reinterpret_cast<uint64_t>(&exclMem);
    reg[30] = page0Va + 0x9000ULL; // unmapped return PC so RET cleanly exits with BRANCH_PC

    uint32_t v0init[4] = {0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u};
    uint32_t v1init[4] = {10u, 20u, 30u, 40u};
    uint32_t v6init[4] = {0x10203040u, 0x50607080u, 0x90A0B0C0u, 0xD0E0F000u};
    std::memcpy(vregs[0], v0init, 16);
    std::memcpy(vregs[1], v1init, 16);
    std::memcpy(vregs[6], v6init, 16);

    alignas(16) uint8_t fakeCpu[512] = {};

    SvboxSbExecCtx ctx{};
    ctx.reg = reg;
    ctx.vregs = &vregs[0][0];
    ctx.curPc = page0Va;
    ctx.pageBase = page0Va;
    ctx.curRangeLo = page0Va;
    ctx.curRangeHi = page0Va + 0x10000ULL;
    ctx.stopSentinel = 0xDEADBEEFULL;
    ctx.pageIr = page0;
    ctx.cpu = fakeCpu;

    int rc = pack->exec_ext_superblock(&ctx, &page0[0]);
    assert(rc == SVBOX_SB_EXEC_BRANCH_PC && ctx.curPc == page0Va + 0x9000ULL);
    // Verify ADD.2S (lower 2 lanes added, upper 2 lanes zeroed)
    uint32_t v2out[4]; std::memcpy(v2out, vregs[2], 16);
    assert(v2out[0] == v0init[0] + v1init[0] && v2out[1] == v0init[1] + v1init[1]);
    assert(v2out[2] == 0u && v2out[3] == 0u);
    // Verify REV64.4S (swaps pairs of 32-bit elements within each 64-bit half)
    uint32_t v3out[4]; std::memcpy(v3out, vregs[3], 16);
    assert(v3out[0] == v0init[1] && v3out[1] == v0init[0]);
    assert(v3out[2] == v0init[3] && v3out[3] == v0init[2]);
    // Verify EXT.16B #4
    uint32_t v4out[4]; std::memcpy(v4out, vregs[4], 16);
    assert(v4out[0] == v0init[1] && v4out[1] == v0init[2] && v4out[2] == v0init[3] && v4out[3] == v1init[0]);
    // Verify SHA1H (ROTL32(v0[0], 30))
    uint32_t v5out[4]; std::memcpy(v5out, vregs[5], 16);
    uint32_t expectSha1h = (v0init[0] << 30) | (v0init[0] >> 2);
    assert(v5out[0] == expectSha1h && v5out[1] == 0u && v5out[2] == 0u && v5out[3] == 0u);
    // Verify LDAXR/STLXR success (W11==0, exclMem==107) and CLREX->STLXR fail (W13==1)
    assert(reg[9] == 107ULL && reg[11] == 0ULL && exclMem == 107ULL);
    assert(reg[12] == 107ULL && reg[13] == 1ULL);

    // Part 2: Cross-page BL + RET direct [[clang::musttail]] chaining!
    alignas(4096) uint32_t codeAB[2048];
    for (int i = 0; i < 2048; ++i) codeAB[i] = 0xD503201Fu;
    uint32_t* codeA = &codeAB[0];
    uint32_t* codeB = &codeAB[1024];
    // Page A:
    codeA[0] = 0x91002800u; // ADD X0, X0, #10
    codeA[1] = 0x94000400u; // BL +0x1000 (sets X30=codeA[2], jumps to codeB[1]!)
    codeA[2] = 0x91019000u; // ADD X0, X0, #100  <- return site (leader in g_pc_map!)
    codeA[3] = 0xD65F0260u; // RET X19           -> exits to stopSentinel (in X19)
    // Page B:
    codeB[0] = 0xD503201Fu; // NOP
    codeB[1] = 0x91005000u; // ADD X0, X0, #20   <- target of BL
    codeB[2] = 0x91000C00u; // ADD X0, X0, #3
    codeB[3] = 0xD65F03C0u; // RET               -> chains directly back to Page A[2]!

    SvboxSbIrInsn pageA[1025] = {}, pageB[1025] = {};
    for (int i = 0; i < 4; ++i) { pageA[i].asmOp = 0u; pageB[i].asmOp = 0u; }
    pageA[4].asmOp = 1u;
    pageB[4].asmOp = 1u;

    const uint64_t pageAVa = reinterpret_cast<uint64_t>(codeA);
    const uint64_t pageBVa = reinterpret_cast<uint64_t>(codeB);
    assert(pageBVa == pageAVa + 4096ULL);
    pack->optimize_page(pageB, 4u, pageBVa, pageAVa, pageBVa + 16u);
    pack->optimize_page(pageA, 4u, pageAVa, pageAVa, pageBVa + 16u);
    assert(pageA[0].asmOp == 204u && pageA[2].asmOp == 204u && pageB[1].asmOp == 204u);

    std::memset(reg, 0, sizeof(reg));
    reg[0] = 5ULL;
    reg[19] = 0xDEADBEEFULL; // saved caller return PC (stopSentinel)!
    SvboxSbExecCtx ctx2{};
    ctx2.reg = reg;
    ctx2.vregs = &vregs[0][0];
    ctx2.curPc = pageAVa;
    ctx2.pageBase = pageAVa;
    ctx2.curRangeLo = pageAVa;
    ctx2.curRangeHi = pageBVa + 4096ULL;
    ctx2.stopSentinel = 0xDEADBEEFULL;
    ctx2.pageIr = pageA;
    ctx2.cpu = fakeCpu;

    // Single exec_ext_superblock call must execute PageA[0..1] -> BL PageB[1..3] -> RET PageA[2..3] -> stopSentinel!
    int rc2 = pack->exec_ext_superblock(&ctx2, &pageA[0]);
    assert(rc2 == SVBOX_SB_EXEC_BRANCH_PC);
    assert(ctx2.curPc == 0xDEADBEEFULL);
    assert(reg[0] == 5ULL + 10ULL + 20ULL + 3ULL + 100ULL);
    assert(ctx2.pageBase == pageAVa);
    std::printf("[PASS] Cross-page BL+RET musttail chaining + ADD.2S/REV64/EXT/SHA1H/LDAXR/STLXR/CLREX\n");
}

int main() {
    SvboxSbHostApiV1 host{};
    host.abi_version = SVBOX_SB_ABI_VERSION;
    host.struct_size = sizeof(host);
    host.raw_syscall = hostRawSyscall;
    host.ops.op_ext_superblock = 204u;
    host.ops.op_fallback = 0u;
    host.ops.op_page_end = 1u;
    host.ops.op_add_imm64 = 21u;
    host.ops.op_ldr8_reg = 100u;
    host.ops.op_str8_reg = 101u;
    host.ops.op_sb_cmp_reg64_bcond = 168u;

    const SvboxSuperblockPackV1* pack = _start_superblocks(&host);
    assert(pack != nullptr);
    assert(pack->abi_version == SVBOX_SB_ABI_VERSION);

    testOtaAndRegNat(pack);
    testMusttailEngine(pack);
    testRotXorLoopKernel(pack);
    testMusttailMemAndPac(pack);
    testAtomicsAndNeon8B(pack);
    testCodecCryptoNeon(pack);
    testCrossPageBlRetAndNewOps(pack);
    std::printf("ALL SUPERBLOCK_PACK UNIT TESTS PASSED!\n");
    return 0;
}
