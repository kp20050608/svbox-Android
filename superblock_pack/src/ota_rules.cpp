/* SPDX-License-Identifier: MIT */
/* Pure-data OTA hot-update rules loader (rules.sbpack) + RegisterNatives policy.
 * Zero libc, freestanding, CRC32-verified, with crash-safe rollback guard. */
#include "sb_internal.h"

namespace svbox_sb {

namespace {

constexpr uint32_t kMaxRules = 64u;
constexpr uint32_t kMaxSubstrLen = 48u;
constexpr uint32_t kMaxOtaFileBytes = 64u * 1024u;

struct SubstrRule {
    char text[kMaxSubstrLen];
};

static SbLock g_ota_lock{};
static SubstrRule g_deny_rules[kMaxRules];
static uint32_t   g_deny_count = 0u;
static SubstrRule g_allow_rules[kMaxRules];
static uint32_t   g_allow_count = 0u;
static uint8_t    g_ota_buf[kMaxOtaFileBytes];

// Known commercial anti-tamper / protector / packer SDKs that verify ArtMethod
// RegisterNatives fnPtrs against their own ELF .text bounds.
static const char* const kBuiltinDenySubstrs[] = {
    "stubapp",
    "libnesec",
    "libneprotect",
    "libunisec",
    "libandroidmainruns",
    "libngmodules",
    "hearthstone",
    "libusdk",
    "libjiagu",
    "dexhelper",
    "txshield",
    "secneo",
    "libexecmain",
    "libtersafe",
    "libanogs",
    "libmsaoaidsec",
};

static uint32_t crc32_ieee(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static void addRule(SubstrRule* arr, uint32_t& count, const char* s, size_t len) {
    if (!s || len == 0 || count >= kMaxRules) return;
    if (len >= kMaxSubstrLen) len = kMaxSubstrLen - 1u;
    sb_memcpy(arr[count].text, s, len);
    arr[count].text[len] = '\0';
    count++;
}

static void resetDefaultsLocked() {
    g_deny_count = 0u;
    g_allow_count = 0u;
    for (const char* s : kBuiltinDenySubstrs) {
        addRule(g_deny_rules, g_deny_count, s, sb_strlen(s));
    }
    g_tuning.enable_musttail  = 1u;
    g_tuning.enable_loops     = 1u;
    g_tuning.max_chain_blocks = 8192u;
    g_tuning.min_block_insns  = 3u;
    g_stats.ota_pack_version  = 0u;
    g_stats.ota_rules_loaded  = g_deny_count;
}

static void buildArmPath(const char* base, char out[256]) {
    size_t n = sb_strlen(base);
    if (n > 250u) n = 250u;
    sb_memcpy(out, base, n);
    out[n] = '.';
    out[n + 1] = 'a';
    out[n + 2] = 'r';
    out[n + 3] = 'm';
    out[n + 4] = '\0';
}

} // namespace

void otaInitDefaults() {
    sb_lock(&g_ota_lock);
    resetDefaultsLocked();
    sb_unlock(&g_ota_lock);
}

int otaReloadRules(const char* rulesPath) {
    if (!rulesPath || !rulesPath[0] || !g_host.raw_syscall) return -1;

    // Crash-safe rollback check: if a stale .arm marker exists from a previous
    // aborted load, skip the OTA pack and keep built-in defaults.
    char armPath[256];
    buildArmPath(rulesPath, armPath);
    long armCheck = g_host.raw_syscall(__NR_openat, -100 /* AT_FDCWD */,
                                       reinterpret_cast<long>(armPath),
                                       0x80000 /* O_RDONLY|O_CLOEXEC */, 0, 0, 0);
    if (armCheck >= 0) {
        g_host.raw_syscall(__NR_close, armCheck, 0, 0, 0, 0, 0);
        if (g_host.log_event) {
            g_host.log_event("SB_OTA_ROLLBACK", rulesPath, 0, 0);
        }
        return -2;
    }

    long fd = g_host.raw_syscall(__NR_openat, -100, reinterpret_cast<long>(rulesPath),
                                 0x80000 /* O_RDONLY|O_CLOEXEC */, 0, 0, 0);
    if (fd < 0) return -3; // No OTA pack installed yet (normal)

    // Write .arm sentinel while parsing; unlink immediately on success
    long armFd = g_host.raw_syscall(__NR_openat, -100, reinterpret_cast<long>(armPath),
                                    0x80241 /* O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC */, 0644, 0, 0);
    if (armFd >= 0) {
        g_host.raw_syscall(__NR_close, armFd, 0, 0, 0, 0, 0);
    }

    sb_lock(&g_ota_lock);
    size_t total = 0;
    while (total < kMaxOtaFileBytes) {
        long r = g_host.raw_syscall(__NR_read, fd, reinterpret_cast<long>(g_ota_buf + total),
                                    static_cast<long>(kMaxOtaFileBytes - total), 0, 0, 0);
        if (r == -4 /* EINTR */) continue;
        if (r <= 0) break;
        total += static_cast<size_t>(r);
    }
    g_host.raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);

    int rc = -4;
    if (total >= sizeof(SvboxSbOtaHeader)) {
        SvboxSbOtaHeader hdr;
        sb_memcpy(&hdr, g_ota_buf, sizeof(hdr));
        if (hdr.magic == SVBOX_SB_OTA_MAGIC && hdr.abi_version == SVBOX_SB_ABI_VERSION) {
            size_t payloadLen = total - sizeof(SvboxSbOtaHeader);
            uint32_t calcCrc = crc32_ieee(g_ota_buf + sizeof(SvboxSbOtaHeader), payloadLen);
            if (calcCrc == hdr.crc32) {
                resetDefaultsLocked();
                size_t off = sizeof(SvboxSbOtaHeader);
                uint32_t applied = 0;
                for (uint32_t i = 0; i < hdr.num_records && off + 4u <= total; ++i) {
                    uint16_t rtype = reinterpret_cast<const UnalignedU16*>(g_ota_buf + off)->v;
                    uint16_t rlen  = reinterpret_cast<const UnalignedU16*>(g_ota_buf + off + 2u)->v;
                    off += 4u;
                    if (off + rlen > total) break;
                    const uint8_t* p = g_ota_buf + off;
                    if (rtype == SVBOX_SB_OTA_REC_REGNAT_DENY && rlen > 0) {
                        addRule(g_deny_rules, g_deny_count, reinterpret_cast<const char*>(p), rlen);
                        applied++;
                    } else if (rtype == SVBOX_SB_OTA_REC_REGNAT_ALLOW && rlen > 0) {
                        addRule(g_allow_rules, g_allow_count, reinterpret_cast<const char*>(p), rlen);
                        applied++;
                    } else if (rtype == SVBOX_SB_OTA_REC_TUNING_U32 && rlen >= 8u) {
                        uint32_t key = reinterpret_cast<const UnalignedU32*>(p)->v;
                        uint32_t val = reinterpret_cast<const UnalignedU32*>(p + 4u)->v;
                        if (key == SVBOX_SB_TUNE_ENABLE_MUSTTAIL) {
                            g_tuning.enable_musttail = val ? 1u : 0u;
                        } else if (key == SVBOX_SB_TUNE_ENABLE_LOOPS) {
                            g_tuning.enable_loops = val ? 1u : 0u;
                        } else if (key == SVBOX_SB_TUNE_MAX_CHAIN_BLOCKS && val >= 1u && val <= 32u) {
                            g_tuning.max_chain_blocks = val;
                        } else if (key == SVBOX_SB_TUNE_MIN_BLOCK_INSNS && val >= 2u && val <= 16u) {
                            g_tuning.min_block_insns = val;
                        }
                        applied++;
                    }
                    off += (static_cast<size_t>(rlen) + 3u) & ~3u;
                }
                g_stats.ota_pack_version = hdr.pack_version;
                g_stats.ota_rules_loaded = g_deny_count + g_allow_count + applied;
                rc = 0;
                if (g_host.log_event) {
                    g_host.log_event("SB_OTA_OK", rulesPath, hdr.pack_version, applied);
                }
            }
        }
    }
    sb_unlock(&g_ota_lock);

    // Clear .arm sentinel now that parsing completed without crashing
    g_host.raw_syscall(__NR_unlinkat, -100, reinterpret_cast<long>(armPath), 0, 0, 0, 0);
    return rc;
}

int otaShouldSkipRegisterNatives(const char* soPath) {
    if (!soPath || !soPath[0]) {
        // Anonymous / unnamed code region (often decrypted protector shellcode): skip to be safe
        __atomic_fetch_add(&g_stats.regnat_denied_count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }
    sb_lock(&g_ota_lock);
    for (uint32_t i = 0; i < g_allow_count; ++i) {
        if (sb_contains_ci(soPath, g_allow_rules[i].text)) {
            sb_unlock(&g_ota_lock);
            __atomic_fetch_add(&g_stats.regnat_allowed_count, 1ULL, __ATOMIC_RELAXED);
            return 0;
        }
    }
    for (uint32_t i = 0; i < g_deny_count; ++i) {
        if (sb_contains_ci(soPath, g_deny_rules[i].text)) {
            sb_unlock(&g_ota_lock);
            __atomic_fetch_add(&g_stats.regnat_denied_count, 1ULL, __ATOMIC_RELAXED);
            return 1;
        }
    }
    sb_unlock(&g_ota_lock);
    __atomic_fetch_add(&g_stats.regnat_allowed_count, 1ULL, __ATOMIC_RELAXED);
    return 0;
}

} // namespace svbox_sb
