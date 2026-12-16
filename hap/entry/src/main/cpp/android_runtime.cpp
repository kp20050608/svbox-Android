/* SPDX-License-Identifier: MIT */
/* In-HAP Android 14 container supervisor:
 * Launches svbox-propd, svbox-binderd, servicemanager, hwservicemanager,
 * graphics HALs, SurfaceFlinger, and either BootAnimation demo or full
 * Android 14 (Zygote64 -> system_server) using svbox. */
#include "android_runtime.h"
#include "exec_tier_probe.h"
#include "shared_app_pool.h"
#include "userspace_exec.h"
#include "ohos_bridge/audio_bridge.h"
#include "ohos_bridge/avcodec_bridge.h"
#include "ohos_bridge/gpu_bridge.h"
#include "ohos_bridge/input_bridge.h"
#include "ohos_bridge/sched_qos.h"
#include "ohos_bridge/surface_bridge.h"
#include "ohos_bridge/usb_bridge.h"
#include "net_proto.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <hilog/log.h>
#include <netdb.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sstream>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <unordered_set>
#include <zlib.h>

#undef LOG_TAG
#define LOG_TAG "SvboxRuntime"

namespace {

std::string SanitizeInstanceTag(const std::string& raw) {
    std::string out;
    out.reserve(20);
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
        }
    }
    if (out.empty()) return "inst_0";
    if (out.size() <= 20) return out;
    // Preserve trailing unique digits/suffix when instanceId is long (e.g. inst_1795950841481_3)
    uint32_t h = 2166136261u;
    for (unsigned char c : out) { h ^= c; h *= 16777619u; }
    char hbuf[16];
    snprintf(hbuf, sizeof(hbuf), "i_%08x_", h);
    std::string tail = out.substr(out.size() - 8);
    return std::string(hbuf) + tail;
}

int32_t ComputeInstanceSlot(const std::string& id) {
    if (id.empty() || id == "inst_0") return 0;
    size_t pos = id.find_last_of('_');
    if (pos != std::string::npos && pos + 1 < id.size()) {
        int v = atoi(id.c_str() + pos + 1);
        if (v > 0 && v < 64) return v;
    }
    uint32_t h = 2166136261u;
    for (unsigned char c : id) { h ^= c; h *= 16777619u; }
    return static_cast<int32_t>((h % 15u) + 1u);
}

int32_t ProbeFreeTcpPort(int32_t preferred) {
    int32_t base = (preferred >= 1024 && preferred <= 65400) ? preferred : 5555;
    for (int32_t off = 0; off < 64; ++off) {
        int32_t cand = base + off;
        int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (s < 0) return base;
        int one = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in sin = {};
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sin.sin_port = htons(static_cast<uint16_t>(cand));
        bool freePort = (bind(s, reinterpret_cast<struct sockaddr*>(&sin), sizeof(sin)) == 0);
        close(s);
        if (freePort) return cand;
    }
    return base;
}

std::string JsonEscapeRuntime(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c >= 0x20) out.push_back(static_cast<char>(c));
    }
    return out;
}

constexpr const char* kBootClassPath =
    "/apex/com.android.art/javalib/core-oj.jar:"
    "/apex/com.android.art/javalib/core-libart.jar:"
    "/apex/com.android.art/javalib/okhttp.jar:"
    "/apex/com.android.art/javalib/bouncycastle.jar:"
    "/apex/com.android.art/javalib/apache-xml.jar:"
    "/system/framework/framework.jar:"
    "/system/framework/framework-graphics.jar:"
    "/system/framework/ext.jar:"
    "/system/framework/telephony-common.jar:"
    "/system/framework/voip-common.jar:"
    "/system/framework/ims-common.jar:"
    "/apex/com.android.i18n/javalib/core-icu4j.jar:"
    "/apex/com.android.adservices/javalib/framework-adservices.jar:"
    "/apex/com.android.adservices/javalib/framework-sdksandbox.jar:"
    "/apex/com.android.appsearch/javalib/framework-appsearch.jar:"
    "/apex/com.android.btservices/javalib/framework-bluetooth.jar:"
    "/apex/com.android.configinfrastructure/javalib/framework-configinfrastructure.jar:"
    "/apex/com.android.conscrypt/javalib/conscrypt.jar:"
    "/apex/com.android.devicelock/javalib/framework-devicelock.jar:"
    "/apex/com.android.healthfitness/javalib/framework-healthfitness.jar:"
    "/apex/com.android.ipsec/javalib/android.net.ipsec.ike.jar:"
    "/apex/com.android.media/javalib/updatable-media.jar:"
    "/apex/com.android.mediaprovider/javalib/framework-mediaprovider.jar:"
    "/apex/com.android.ondevicepersonalization/javalib/framework-ondevicepersonalization.jar:"
    "/apex/com.android.os.statsd/javalib/framework-statsd.jar:"
    "/apex/com.android.permission/javalib/framework-permission.jar:"
    "/apex/com.android.permission/javalib/framework-permission-s.jar:"
    "/apex/com.android.scheduling/javalib/framework-scheduling.jar:"
    "/apex/com.android.sdkext/javalib/framework-sdkextensions.jar:"
    "/apex/com.android.tethering/javalib/framework-connectivity.jar:"
    "/apex/com.android.tethering/javalib/framework-connectivity-t.jar:"
    "/apex/com.android.tethering/javalib/framework-tethering.jar:"
    "/apex/com.android.uwb/javalib/framework-uwb.jar:"
    "/apex/com.android.virt/javalib/framework-virtualization.jar:"
    "/apex/com.android.wifi/javalib/framework-wifi.jar";

constexpr const char* kDex2OatBootClassPath =
    "/apex/com.android.art/javalib/core-oj.jar:"
    "/apex/com.android.art/javalib/core-libart.jar:"
    "/apex/com.android.art/javalib/okhttp.jar:"
    "/apex/com.android.art/javalib/bouncycastle.jar:"
    "/apex/com.android.art/javalib/apache-xml.jar:"
    "/system/framework/framework.jar:"
    "/system/framework/framework-graphics.jar:"
    "/system/framework/ext.jar:"
    "/system/framework/telephony-common.jar:"
    "/system/framework/voip-common.jar:"
    "/system/framework/ims-common.jar:"
    "/apex/com.android.i18n/javalib/core-icu4j.jar";

constexpr const char* kSystemServerClassPath =
    "/system/framework/com.android.location.provider.jar:"
    "/system/framework/services.jar:"
    "/apex/com.android.adservices/javalib/service-adservices.jar:"
    "/apex/com.android.adservices/javalib/service-sdksandbox.jar:"
    "/apex/com.android.appsearch/javalib/service-appsearch.jar:"
    "/apex/com.android.art/javalib/service-art.jar:"
    "/apex/com.android.configinfrastructure/javalib/service-configinfrastructure.jar:"
    "/apex/com.android.healthfitness/javalib/service-healthfitness.jar:"
    "/apex/com.android.media/javalib/service-media-s.jar:"
    "/apex/com.android.ondevicepersonalization/javalib/service-ondevicepersonalization.jar:"
    "/apex/com.android.permission/javalib/service-permission.jar:"
    "/apex/com.android.rkpd/javalib/service-rkp.jar";

constexpr const char* kStandaloneSystemServerJars =
    "/apex/com.android.btservices/javalib/service-bluetooth.jar:"
    "/apex/com.android.devicelock/javalib/service-devicelock.jar:"
    "/apex/com.android.os.statsd/javalib/service-statsd.jar:"
    "/apex/com.android.scheduling/javalib/service-scheduling.jar:"
    "/apex/com.android.tethering/javalib/service-connectivity.jar:"
    "/apex/com.android.uwb/javalib/service-uwb.jar:"
    "/apex/com.android.wifi/javalib/service-wifi.jar";

int32_t ComputeDpiForResolution(int32_t w, int32_t h) {
    if (w == 720 && h == 1280) return 320;
    if (w == 1080 && h == 1920) return 420;
    if (w == 1280 && h == 720) return 240;
    if (w == 1600 && h == 900) return 280;
    if (w == 1920 && h == 1080) return 320;
    int32_t shortEdge = (w < h) ? w : h;
    int32_t dpi = (shortEdge * 320) / 720;
    if (dpi < 160) dpi = 160;
    if (dpi > 480) dpi = 480;
    return dpi;
}

void WriteApexInfoListXml(const std::string& apexDir, const std::string& outXmlPath) {
    std::ostringstream oss;
    oss << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<apex-info-list>\n";
    DIR* d = opendir(apexDir.c_str());
    if (d) {
        std::vector<std::string> names;
        while (struct dirent* de = readdir(d)) {
            if (de->d_name[0] == '.') continue;
            struct stat st = {};
            std::string full = apexDir + "/" + de->d_name;
            if (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                names.emplace_back(de->d_name);
            }
        }
        closedir(d);
        for (const std::string& name : names) {
            std::string modName = name;
            uint64_t verCode = 1;
            std::string pbPath = apexDir + "/" + name + "/apex_manifest.pb";
            int fd = open(pbPath.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                uint8_t buf[512];
                ssize_t n = read(fd, buf, sizeof(buf));
                close(fd);
                ssize_t i = 0;
                while (i < n) {
                    uint8_t tag = buf[i++];
                    if (tag == 0x0a && i < n) {
                        uint8_t ln = buf[i++];
                        if (i + ln <= n) {
                            modName.assign(reinterpret_cast<const char*>(buf + i), ln);
                            i += ln;
                        } else {
                            break;
                        }
                    } else if (tag == 0x10) {
                        uint64_t v = 0;
                        int sh = 0;
                        while (i < n && sh < 64) {
                            uint8_t b = buf[i++];
                            v |= static_cast<uint64_t>(b & 0x7fu) << sh;
                            sh += 7;
                            if (!(b & 0x80u)) break;
                        }
                        verCode = v;
                    } else {
                        break;
                    }
                }
            }
            oss << "  <apex-info moduleName=\"" << modName
                << "\" modulePath=\"/system/apex/" << name
                << "\" preinstalledModulePath=\"/system/apex/" << name
                << "\" versionCode=\"" << verCode
                << "\" versionName=\"\" isFactory=\"true\" isActive=\"true\" />\n";
        }
    }
    oss << "</apex-info-list>\n";
    int fd = open(outXmlPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        std::string s = oss.str();
        (void)write(fd, s.data(), s.size());
        close(fd);
        chmod(outXmlPath.c_str(), 0644);
    }
}

bool MkdirP(const std::string& path) {
    if (path.empty()) return false;
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    return mkdir(cur.c_str(), 0755) == 0 || errno == EEXIST;
}

bool FileExists(const std::string& path) {
    struct stat st = {};
    return stat(path.c_str(), &st) == 0;
}

bool EntryExists(const std::string& path) {
    struct stat st = {};
    return lstat(path.c_str(), &st) == 0;
}

bool IsElf32Binary(const std::string& path) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    unsigned char hdr[5] = {};
    ssize_t n = read(fd, hdr, sizeof(hdr));
    close(fd);
    return n == 5 && hdr[0] == 0x7f && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F' && hdr[4] == 1;
}

void WriteFile(const std::string& path, const std::string& content) {
    std::ofstream f(path, std::ios::out | std::ios::trunc);
    if (f) {
        f << content;
    }
}

void WriteEthernetStaticIpConfig(const std::string& path) {
    // Standard AOSP IpConfigStore v3 binary format (DataOutputStream big-endian)
    // configuring private LAN static eth0 (192.168.100.15/24, gw 192.168.100.1, dns 223.5.5.5 & 8.8.8.8).
    std::vector<uint8_t> out;
    auto putBe32 = [&](uint32_t v) {
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
        out.push_back(static_cast<uint8_t>(v & 0xffu));
    };
    auto putUtf = [&](const char* s) {
        uint16_t n = static_cast<uint16_t>(std::strlen(s));
        out.push_back(static_cast<uint8_t>((n >> 8) & 0xffu));
        out.push_back(static_cast<uint8_t>(n & 0xffu));
        out.insert(out.end(), s, s + n);
    };
    putBe32(3); // IPCONFIG_FILE_VERSION = 3
    putUtf("ipAssignment"); putUtf("STATIC");
    putUtf("linkAddress");  putUtf("192.168.100.15"); putBe32(24);
    putUtf("gateway");      putBe32(0); putBe32(1); putUtf("192.168.100.1");
    putUtf("dns");          putUtf("223.5.5.5");
    putUtf("dns");          putUtf("8.8.8.8");
    putUtf("proxySettings"); putUtf("NONE");
    putUtf("id");           putUtf("eth0");
    putUtf("eos");
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        (void)write(fd, out.data(), out.size());
        close(fd);
    }
}

void RemoveDirRecursive(const std::string& path) {
    struct stat st = {};
    if (lstat(path.c_str(), &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path.c_str());
        return;
    }
    DIR* d = opendir(path.c_str());
    if (d) {
        while (struct dirent* de = readdir(d)) {
            if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0) {
                continue;
            }
            RemoveDirRecursive(path + "/" + de->d_name);
        }
        closedir(d);
    }
    rmdir(path.c_str());
}

int CountCpusetCores(const std::string& spec) {
    if (spec.empty()) return 8;
    int count = 0;
    size_t i = 0;
    while (i < spec.size()) {
        while (i < spec.size() && (spec[i] == ',' || spec[i] == ' ' || spec[i] == '\t')) ++i;
        if (i >= spec.size()) break;
        int a = 0;
        bool hasA = false;
        while (i < spec.size() && spec[i] >= '0' && spec[i] <= '9') {
            a = a * 10 + (spec[i] - '0');
            hasA = true;
            ++i;
        }
        if (!hasA) {
            while (i < spec.size() && spec[i] != ',') ++i;
            continue;
        }
        if (i < spec.size() && spec[i] == '-') {
            ++i;
            int b = 0;
            bool hasB = false;
            while (i < spec.size() && spec[i] >= '0' && spec[i] <= '9') {
                b = b * 10 + (spec[i] - '0');
                hasB = true;
                ++i;
            }
            if (hasB && b >= a) {
                count += (b - a + 1);
            } else {
                count += 1;
            }
        } else {
            count += 1;
        }
    }
    if (count < 1) return 8;
    if (count > 32) return 32;
    return count;
}

std::string ReadHostHardwareName() {
    int fd = open("/proc/cpuinfo", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return "ARMv8";
    std::string content;
    char buf[4096];
    ssize_t n = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        content.append(buf, static_cast<size_t>(n));
        if (content.size() > 65536) break;
    }
    close(fd);
    size_t pos = 0;
    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        if (nl == std::string::npos) nl = content.size();
        std::string line = content.substr(pos, nl - pos);
        if (line.rfind("Hardware", 0) == 0) {
            size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string val = line.substr(colon + 1);
                size_t s = val.find_first_not_of(" \t\r\n");
                size_t e = val.find_last_not_of(" \t\r\n");
                if (s != std::string::npos && e != std::string::npos && e >= s) {
                    return val.substr(s, e - s + 1);
                }
            }
        }
        pos = nl + 1;
    }
    return "ARMv8";
}

void StageSyntheticSysCpu(const std::string& sysCpuDir, int cpuCount, const std::string& profile) {
    RemoveDirRecursive(sysCpuDir);
    MkdirP(sysCpuDir);
    if (cpuCount < 1) cpuCount = 1;
    if (cpuCount > 32) cpuCount = 32;
    const std::string range = (cpuCount == 1) ? "0" : ("0-" + std::to_string(cpuCount - 1));
    const std::string rangeNl = range + "\n";
    WriteFile(sysCpuDir + "/possible", rangeNl);
    WriteFile(sysCpuDir + "/present", rangeNl);
    WriteFile(sysCpuDir + "/online", rangeNl);
    WriteFile(sysCpuDir + "/kernel_max", std::to_string(cpuCount - 1) + "\n");

    std::string p;
    p.reserve(profile.size());
    for (unsigned char ch : profile) {
        p.push_back(static_cast<char>(ch >= 'A' && ch <= 'Z' ? (ch - 'A' + 'a') : ch));
    }
    const char* maxKhz = "2320000\n";
    if (p == "balanced") maxKhz = "2010000\n";
    else if (p == "eco") maxKhz = "2050000\n";

    for (int i = 0; i < cpuCount; ++i) {
        const std::string idx = std::to_string(i);
        const std::string cdir = sysCpuDir + "/cpu" + idx;
        MkdirP(cdir + "/topology");
        MkdirP(cdir + "/cpufreq");
        MkdirP(cdir + "/cache/index0");
        MkdirP(cdir + "/cache/index1");
        MkdirP(cdir + "/cache/index2");
        MkdirP(cdir + "/cache/index3");

        WriteFile(cdir + "/online", "1\n");
        WriteFile(cdir + "/topology/physical_package_id", "0\n");
        WriteFile(cdir + "/topology/core_id", idx + "\n");
        WriteFile(cdir + "/topology/core_siblings_list", rangeNl);
        WriteFile(cdir + "/topology/thread_siblings_list", idx + "\n");

        WriteFile(cdir + "/cpufreq/cpuinfo_min_freq", "418000\n");
        WriteFile(cdir + "/cpufreq/scaling_min_freq", "418000\n");
        WriteFile(cdir + "/cpufreq/cpuinfo_max_freq", maxKhz);
        WriteFile(cdir + "/cpufreq/scaling_max_freq", maxKhz);
        WriteFile(cdir + "/cpufreq/scaling_cur_freq", maxKhz);
        WriteFile(cdir + "/cpufreq/scaling_governor", "schedutil\n");
        WriteFile(cdir + "/cpufreq/affected_cpus", idx + "\n");
        WriteFile(cdir + "/cpufreq/related_cpus", rangeNl);
        WriteFile(cdir + "/cpufreq/scaling_available_frequencies",
                  "418000 845000 1248000 1650000 2010000 " + std::string(maxKhz));
        MkdirP(cdir + "/cpufreq/stats");
        WriteFile(cdir + "/cpufreq/stats/time_in_state",
                  "418000 120000\n"
                  "845000 45000\n"
                  "1248000 28000\n"
                  "1650000 19000\n"
                  "2010000 12000\n" +
                  std::string(maxKhz).substr(0, std::string(maxKhz).size() - 1) + " 8500\n");

        // L1d (64K), L1i (64K), L2 (512K per core), L3 (8192K shared)
        WriteFile(cdir + "/cache/index0/level", "1\n");
        WriteFile(cdir + "/cache/index0/type", "Data\n");
        WriteFile(cdir + "/cache/index0/size", "64K\n");
        WriteFile(cdir + "/cache/index0/coherency_line_size", "64\n");
        WriteFile(cdir + "/cache/index0/shared_cpu_list", idx + "\n");

        WriteFile(cdir + "/cache/index1/level", "1\n");
        WriteFile(cdir + "/cache/index1/type", "Instruction\n");
        WriteFile(cdir + "/cache/index1/size", "64K\n");
        WriteFile(cdir + "/cache/index1/coherency_line_size", "64\n");
        WriteFile(cdir + "/cache/index1/shared_cpu_list", idx + "\n");

        WriteFile(cdir + "/cache/index2/level", "2\n");
        WriteFile(cdir + "/cache/index2/type", "Unified\n");
        WriteFile(cdir + "/cache/index2/size", "512K\n");
        WriteFile(cdir + "/cache/index2/coherency_line_size", "64\n");
        WriteFile(cdir + "/cache/index2/shared_cpu_list", idx + "\n");

        WriteFile(cdir + "/cache/index3/level", "3\n");
        WriteFile(cdir + "/cache/index3/type", "Unified\n");
        WriteFile(cdir + "/cache/index3/size", "8192K\n");
        WriteFile(cdir + "/cache/index3/coherency_line_size", "64\n");
        WriteFile(cdir + "/cache/index3/shared_cpu_list", rangeNl);
    }
}

static void StageSyntheticPowerSupply(const std::string& psDir) {
    RemoveDirRecursive(psDir);
    const std::string ac = psDir + "/ac";
    const std::string bat = psDir + "/battery";
    MkdirP(ac);
    MkdirP(bat);

    WriteFile(ac + "/type", "Mains\n");
    WriteFile(ac + "/online", "1\n");

    WriteFile(bat + "/type", "Battery\n");
    WriteFile(bat + "/present", "1\n");
    WriteFile(bat + "/online", "1\n");
    WriteFile(bat + "/status", "Charging\n");
    WriteFile(bat + "/health", "Good\n");
    WriteFile(bat + "/capacity", "88\n");
    WriteFile(bat + "/capacity_level", "Normal\n");
    WriteFile(bat + "/voltage_now", "4210000\n");
    WriteFile(bat + "/voltage_max", "4400000\n");
    WriteFile(bat + "/voltage_max_design", "4400000\n");
    WriteFile(bat + "/current_now", "450000\n");
    WriteFile(bat + "/current_avg", "450000\n");
    WriteFile(bat + "/current_max", "2000000\n");
    WriteFile(bat + "/charge_full", "4500000\n");
    WriteFile(bat + "/charge_full_design", "4500000\n");
    WriteFile(bat + "/charge_counter", "3960000\n");
    WriteFile(bat + "/temp", "285\n");
    WriteFile(bat + "/technology", "Li-ion\n");
    WriteFile(bat + "/cycle_count", "12\n");
}

static void StageSyntheticThermal(const std::string& thDir) {
    RemoveDirRecursive(thDir);
    const std::string z0 = thDir + "/thermal_zone0";
    const std::string z1 = thDir + "/thermal_zone1";
    MkdirP(z0);
    MkdirP(z1);

    WriteFile(z0 + "/type", "soc_thermal\n");
    WriteFile(z0 + "/temp", "36500\n");
    WriteFile(z0 + "/mode", "enabled\n");

    WriteFile(z1 + "/type", "battery\n");
    WriteFile(z1 + "/temp", "28500\n");
    WriteFile(z1 + "/mode", "enabled\n");
}

static void StageSyntheticSysNet(const std::string& netDir, const std::string& ethMac) {
    RemoveDirRecursive(netDir);
    auto stageIface = [&](const std::string& name, int ifindex, int mtu, const char* flags,
                          const char* operstate, const std::string& mac, int type) {
        const std::string d = netDir + "/" + name;
        const std::string st = d + "/statistics";
        MkdirP(st);
        WriteFile(d + "/ifindex", std::to_string(ifindex) + "\n");
        WriteFile(d + "/mtu", std::to_string(mtu) + "\n");
        WriteFile(d + "/flags", std::string(flags) + "\n");
        WriteFile(d + "/operstate", std::string(operstate) + "\n");
        WriteFile(d + "/carrier", "1\n");
        WriteFile(d + "/address", mac + "\n");
        WriteFile(d + "/type", std::to_string(type) + "\n");
        WriteFile(d + "/tx_queue_len", "1000\n");
        for (const char* k : { "rx_bytes", "tx_bytes", "rx_packets", "tx_packets",
                               "rx_errors", "tx_errors", "rx_dropped", "tx_dropped" }) {
            WriteFile(st + "/" + k, "0\n");
        }
    };
    stageIface("lo", 1, 65536, "0x0049", "unknown", "00:00:00:00:00:00", 772);
    stageIface("eth0", 2, 1500, "0x1043", "up", ethMac, 1);
}

static std::string LoadOrCreatePersistentMac(const std::string& path, bool lowercase) {
    std::ifstream in(path);
    std::string existing;
    if (in && std::getline(in, existing)) {
        while (!existing.empty() && (existing.back() == '\n' || existing.back() == '\r'))
            existing.pop_back();
        if (existing.size() == 17 && existing[2] == ':' && existing[5] == ':' &&
            existing[8] == ':' && existing[11] == ':' && existing[14] == ':') {
            if (lowercase) {
                for (char& c : existing) {
                    if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return existing;
        }
    }
    uint8_t b[6] = { 0xa4, 0x5e, 0x60, 0x11, 0x22, 0x33 };
    int ufd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (ufd >= 0) {
        (void)read(ufd, b + 3, 3);
        close(ufd);
    }
    // Locally administered, unicast MAC (bit1=1, bit0=0)
    b[0] = static_cast<uint8_t>((b[0] & 0xfe) | 0x02);
    char mac[24];
    snprintf(mac, sizeof(mac), lowercase ? "%02x:%02x:%02x:%02x:%02x:%02x"
                                         : "%02X:%02X:%02X:%02X:%02X:%02X",
             b[0], b[1], b[2], b[3], b[4], b[5]);
    WriteFile(path, std::string(mac) + "\n");
    return std::string(mac);
}

struct OwnerHdr {
    char magic[8];
    uint32_t capacity;
    uint32_t count;
    uint32_t lock;
    uint32_t version;
    uint32_t symlinks;
    uint32_t reserved[9];
};
struct OwnerRec {
    uint64_t dev;
    uint64_t ino;
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
    uint32_t flags;
};
static_assert(sizeof(OwnerHdr) == 64 && sizeof(OwnerRec) == 32, "ELFOWN1 layout");
constexpr uint32_t kOwnerUsed = 1u;
constexpr uint32_t kOwnerIds = 2u;
constexpr uint32_t kOwnerMode = 4u;
constexpr uint32_t kOwnerDead = 8u;
constexpr uint32_t kOwnerSymlink = 16u;

inline uint64_t OwnerHash(uint64_t dev, uint64_t ino) {
    uint64_t h = ino * 0x9E3779B97F4A7C15ull ^ dev * 0xC2B2AE3D27D4EB4Full;
    return h ^ (h >> 29);
}

void EnsureOwnerDb(const std::string& path) {
    // 1M slots (~32 MiB sparse file, max 917,504 records at 7/8 load) avoids ENOSPC
    // when large Unity/Unreal games create tens of thousands of cached asset files.
    constexpr uint32_t kMinCapacity = 1048576u;
    constexpr uint32_t kMaxCapacity = 16777216u;
    const off_t kMinLegacySize = static_cast<off_t>(sizeof(OwnerHdr) + 65536u * sizeof(OwnerRec));
    int fd = open(path.c_str(), O_RDWR);
    if (fd >= 0) {
        struct stat st = {};
        OwnerHdr hdr = {};
        if (fstat(fd, &st) == 0 && st.st_size >= kMinLegacySize &&
            pread(fd, &hdr, sizeof(hdr), 0) == static_cast<ssize_t>(sizeof(hdr)) &&
            std::memcmp(hdr.magic, "ELFOWN1\0", 8) == 0 && hdr.capacity >= 65536u &&
            (hdr.capacity & (hdr.capacity - 1u)) == 0 &&
            static_cast<uint64_t>(st.st_size) >= sizeof(OwnerHdr) + static_cast<uint64_t>(hdr.capacity) * sizeof(OwnerRec)) {
            // Preserve persistent fake UID/GID records across restarts, while clearing any
            // lock or odd seqlock version left behind if a previous container was SIGKILLed.
            if (hdr.lock != 0 || (hdr.version & 1u) != 0) {
                hdr.lock = 0;
                if (hdr.version & 1u) hdr.version += 1u;
                (void)pwrite(fd, &hdr, sizeof(hdr), 0);
            }
            // Grow legacy small tables or compact/grow before container boot if load > 50%.
            if (hdr.capacity < kMinCapacity || hdr.count > hdr.capacity / 2u) {
                const size_t mapLen = sizeof(OwnerHdr) + static_cast<size_t>(hdr.capacity) * sizeof(OwnerRec);
                void* mem = mmap(nullptr, mapLen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (mem != MAP_FAILED) {
                    auto* h = static_cast<OwnerHdr*>(mem);
                    auto* recs = reinterpret_cast<OwnerRec*>(h + 1);
                    std::vector<OwnerRec> live;
                    live.reserve(h->count);
                    for (uint32_t i = 0; i < h->capacity; ++i) {
                        if (recs[i].flags != 0 && !(recs[i].flags & kOwnerDead)) {
                            live.push_back(recs[i]);
                        }
                    }
                    uint32_t targetCap = h->capacity < kMinCapacity ? kMinCapacity : h->capacity;
                    while (static_cast<uint64_t>(live.size()) * 2ull >= targetCap && targetCap < kMaxCapacity) {
                        targetCap <<= 1u;
                    }
                    if (targetCap > h->capacity) {
                        const uint32_t oldCap = h->capacity;
                        const uint32_t nextVer = (h->version & ~1u) + 2u;
                        munmap(mem, mapLen);
                        close(fd);
                        const std::string tmpPath = path + ".grow.tmp";
                        unlink(tmpPath.c_str());
                        int nfd = open(tmpPath.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
                        if (nfd >= 0) {
                            const size_t newLen = sizeof(OwnerHdr) + static_cast<size_t>(targetCap) * sizeof(OwnerRec);
                            if (ftruncate(nfd, static_cast<off_t>(newLen)) == 0) {
                                void* nmem = mmap(nullptr, newLen, PROT_READ | PROT_WRITE, MAP_SHARED, nfd, 0);
                                if (nmem != MAP_FAILED) {
                                    auto* nh = static_cast<OwnerHdr*>(nmem);
                                    std::memset(nh, 0, sizeof(OwnerHdr));
                                    std::memcpy(nh->magic, "ELFOWN1\0", 8);
                                    nh->capacity = targetCap;
                                    auto* nrecs = reinterpret_cast<OwnerRec*>(nh + 1);
                                    const uint32_t nmask = targetCap - 1u;
                                    uint32_t newCount = 0;
                                    uint32_t newSymlinks = 0;
                                    for (const auto& r : live) {
                                        uint32_t at = static_cast<uint32_t>(OwnerHash(r.dev, r.ino)) & nmask;
                                        for (uint32_t n = 0; n <= nmask; ++n, at = (at + 1u) & nmask) {
                                            if (nrecs[at].flags == 0) {
                                                nrecs[at] = r;
                                                ++newCount;
                                                if (r.flags & kOwnerSymlink) ++newSymlinks;
                                                break;
                                            }
                                        }
                                    }
                                    nh->count = newCount;
                                    nh->symlinks = newSymlinks;
                                    nh->version = nextVer;
                                    munmap(nmem, newLen);
                                    close(nfd);
                                    if (rename(tmpPath.c_str(), path.c_str()) == 0) {
                                        OH_LOG_INFO(LOG_APP, "EnsureOwnerDb: grew %s cap %u -> %u (live=%u)",
                                                    path.c_str(), oldCap, targetCap, newCount);
                                        return;
                                    }
                                    unlink(tmpPath.c_str());
                                    return;
                                }
                            }
                            close(nfd);
                            unlink(tmpPath.c_str());
                        }
                        return;
                    }
                    std::memset(recs, 0, static_cast<size_t>(h->capacity) * sizeof(OwnerRec));
                    const uint32_t mask = h->capacity - 1u;
                    uint32_t newCount = 0;
                    uint32_t newSymlinks = 0;
                    for (const auto& r : live) {
                        uint32_t at = static_cast<uint32_t>(OwnerHash(r.dev, r.ino)) & mask;
                        for (uint32_t n = 0; n <= mask; ++n, at = (at + 1u) & mask) {
                            if (recs[at].flags == 0) {
                                recs[at] = r;
                                ++newCount;
                                if (r.flags & kOwnerSymlink) ++newSymlinks;
                                break;
                            }
                        }
                    }
                    h->count = newCount;
                    h->symlinks = newSymlinks;
                    h->version = (h->version & ~1u) + 2u;
                    munmap(mem, mapLen);
                }
            }
            close(fd);
            return;
        }
        close(fd);
    }
    unlink(path.c_str());
    fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    OwnerHdr hdr = {};
    std::memcpy(hdr.magic, "ELFOWN1\0", 8);
    hdr.capacity = kMinCapacity;
    (void)write(fd, &hdr, sizeof(hdr));
    (void)ftruncate(fd, static_cast<off_t>(sizeof(OwnerHdr) + static_cast<size_t>(kMinCapacity) * sizeof(OwnerRec)));
    close(fd);
}

// One-time lossless migration for app external data that previously landed under
// ephemeral runBase_/mnt/user/0/emulated/0 before /mnt/user/0/emulated was bound
// to persistent dataBase_/data/media. Uses same-filesystem rename() so inodes and
// owner.db entries stay intact and multi-GB game data moves in milliseconds.
int MergeDirMove(const std::string& srcDir, const std::string& dstDir) {
    DIR* d = opendir(srcDir.c_str());
    if (!d) return 0;
    MkdirP(dstDir);
    int moved = 0;
    while (struct dirent* e = readdir(d)) {
        if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
        std::string sp = srcDir + "/" + e->d_name;
        std::string dp = dstDir + "/" + e->d_name;
        struct stat sst = {};
        if (lstat(sp.c_str(), &sst) != 0) continue;
        struct stat dst = {};
        if (lstat(dp.c_str(), &dst) != 0) {
            if (rename(sp.c_str(), dp.c_str()) == 0) {
                ++moved;
            }
        } else if (S_ISDIR(sst.st_mode) && S_ISDIR(dst.st_mode)) {
            moved += MergeDirMove(sp, dp);
            rmdir(sp.c_str());
        } else if (!S_ISDIR(sst.st_mode) && !S_ISDIR(dst.st_mode)) {
            if (rename(sp.c_str(), dp.c_str()) == 0) {
                ++moved;
            }
        }
    }
    closedir(d);
    return moved;
}

// Clear stale (st_dev, st_ino) records in persistent owner.db for host-created
// ephemeral/bind-mounted paths (e.g. /dev/__properties__/*, sockets, inject_layer,
// linkerconfig). Because host temp/ and userdata14/ share the same filesystem st_dev,
// the kernel may recycle an inode that previously belonged to a non-root guest file
// (such as uid=1000 system:system), which causes Bionic libc to reject /dev/__properties__.
int ForgetOwnerDbTree(const std::string& ownerDbPath, const std::vector<std::string>& roots) {
    std::vector<std::pair<uint64_t, uint64_t>> devInos;
    std::vector<std::string> stack;
    for (const auto& r : roots) {
        if (!r.empty()) stack.push_back(r);
    }
    while (!stack.empty()) {
        std::string cur = std::move(stack.back());
        stack.pop_back();
        struct stat st = {};
        if (lstat(cur.c_str(), &st) != 0) continue;
        devInos.emplace_back(static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino));
        if (S_ISDIR(st.st_mode)) {
            DIR* d = opendir(cur.c_str());
            if (!d) continue;
            while (struct dirent* e = readdir(d)) {
                if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
                stack.push_back(cur + "/" + e->d_name);
            }
            closedir(d);
        }
    }
    if (devInos.empty()) return 0;

    int fd = open(ownerDbPath.c_str(), O_RDWR);
    if (fd < 0) return 0;
    struct stat dbSt = {};
    if (fstat(fd, &dbSt) != 0 || dbSt.st_size < static_cast<off_t>(sizeof(OwnerHdr))) {
        close(fd);
        return 0;
    }
    void* mem = mmap(nullptr, static_cast<size_t>(dbSt.st_size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (mem == MAP_FAILED) return 0;

    auto* h = static_cast<OwnerHdr*>(mem);
    int cleared = 0;
    if (std::memcmp(h->magic, "ELFOWN1\0", 8) == 0 && h->capacity > 0 &&
        (h->capacity & (h->capacity - 1u)) == 0 &&
        static_cast<uint64_t>(dbSt.st_size) >= sizeof(OwnerHdr) + static_cast<uint64_t>(h->capacity) * sizeof(OwnerRec)) {
        // Acquire seqlock using the same protocol as svbox container_state.c
        for (unsigned long spins = 0;; ++spins) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(&h->lock, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
                break;
            if (spins > 200000) {
                __atomic_store_n(&h->lock, 1u, __ATOMIC_SEQ_CST);
                break;
            }
            sched_yield();
        }
        uint32_t curVer = __atomic_load_n(&h->version, __ATOMIC_RELAXED);
        __atomic_store_n(&h->version, curVer | 1u, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);

        auto* recs = reinterpret_cast<OwnerRec*>(h + 1);
        const uint32_t mask = h->capacity - 1u;
        for (const auto& di : devInos) {
            uint32_t at = static_cast<uint32_t>(OwnerHash(di.first, di.second)) & mask;
            for (uint32_t n = 0; n <= mask; ++n, at = (at + 1u) & mask) {
                uint32_t fl = recs[at].flags;
                if (fl == 0) break;
                if (fl & kOwnerDead) continue;
                if (recs[at].dev == di.first && recs[at].ino == di.second) {
                    if ((fl & kOwnerSymlink) && h->symlinks > 0) --h->symlinks;
                    recs[at].flags = kOwnerDead;
                    ++cleared;
                    break;
                }
            }
        }

        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&h->version, (curVer | 1u) + 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&h->lock, 0u, __ATOMIC_RELEASE);
    }
    munmap(mem, static_cast<size_t>(dbSt.st_size));
    return cleared;
}

bool LookupOwnerDbUidGid(const std::string& ownerDbPath,
                         const std::string& hostPath,
                         uint32_t& outUid,
                         uint32_t& outGid) {
    struct stat st = {};
    if (lstat(hostPath.c_str(), &st) != 0) return false;
    int fd = open(ownerDbPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat dbSt = {};
    if (fstat(fd, &dbSt) != 0 || dbSt.st_size < static_cast<off_t>(sizeof(OwnerHdr))) {
        close(fd);
        return false;
    }
    void* mem = mmap(nullptr, static_cast<size_t>(dbSt.st_size), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (mem == MAP_FAILED) return false;

    bool found = false;
    const auto* h = static_cast<const OwnerHdr*>(mem);
    if (std::memcmp(h->magic, "ELFOWN1\0", 8) == 0 && h->capacity > 0 &&
        (h->capacity & (h->capacity - 1u)) == 0 &&
        static_cast<uint64_t>(dbSt.st_size) >= sizeof(OwnerHdr) + static_cast<uint64_t>(h->capacity) * sizeof(OwnerRec)) {
        const auto* recs = reinterpret_cast<const OwnerRec*>(h + 1);
        const uint32_t mask = h->capacity - 1u;
        const uint64_t dev = static_cast<uint64_t>(st.st_dev);
        const uint64_t ino = static_cast<uint64_t>(st.st_ino);
        uint32_t at = static_cast<uint32_t>(OwnerHash(dev, ino)) & mask;
        for (uint32_t n = 0; n <= mask; ++n, at = (at + 1u) & mask) {
            uint32_t fl = recs[at].flags;
            if (fl == 0) break;
            if (fl & kOwnerDead) continue;
            if (recs[at].dev == dev && recs[at].ino == ino) {
                if (fl & kOwnerIds) {
                    outUid = recs[at].uid;
                    outGid = recs[at].gid;
                    found = true;
                }
                break;
            }
        }
    }
    munmap(mem, static_cast<size_t>(dbSt.st_size));
    return found;
}

int SetOwnerDbTreeUidGid(const std::string& ownerDbPath,
                         const std::vector<std::string>& roots,
                         uint32_t uid,
                         uint32_t gid) {
    struct EntryMeta {
        uint64_t dev;
        uint64_t ino;
        bool isDir;
    };
    std::vector<EntryMeta> items;
    std::vector<std::string> stack;
    for (const auto& r : roots) {
        if (!r.empty()) stack.push_back(r);
    }
    while (!stack.empty()) {
        std::string cur = std::move(stack.back());
        stack.pop_back();
        struct stat st = {};
        if (lstat(cur.c_str(), &st) != 0) continue;
        const bool isDir = S_ISDIR(st.st_mode);
        chmod(cur.c_str(), isDir ? 0770 : 0660);
        items.push_back({ static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino), isDir });
        if (isDir) {
            DIR* d = opendir(cur.c_str());
            if (!d) continue;
            while (struct dirent* e = readdir(d)) {
                if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
                stack.push_back(cur + "/" + e->d_name);
            }
            closedir(d);
        }
    }
    if (items.empty()) return 0;

    EnsureOwnerDb(ownerDbPath);
    int fd = open(ownerDbPath.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat dbSt = {};
    if (fstat(fd, &dbSt) != 0 || dbSt.st_size < static_cast<off_t>(sizeof(OwnerHdr))) {
        close(fd);
        return 0;
    }
    void* mem = mmap(nullptr, static_cast<size_t>(dbSt.st_size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (mem == MAP_FAILED) return 0;

    auto* h = static_cast<OwnerHdr*>(mem);
    int updated = 0;
    if (std::memcmp(h->magic, "ELFOWN1\0", 8) == 0 && h->capacity > 0 &&
        (h->capacity & (h->capacity - 1u)) == 0 &&
        static_cast<uint64_t>(dbSt.st_size) >= sizeof(OwnerHdr) + static_cast<uint64_t>(h->capacity) * sizeof(OwnerRec)) {
        for (unsigned long spins = 0;; ++spins) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(&h->lock, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
                break;
            if (spins > 200000) {
                __atomic_store_n(&h->lock, 1u, __ATOMIC_SEQ_CST);
                break;
            }
            sched_yield();
        }
        uint32_t curVer = __atomic_load_n(&h->version, __ATOMIC_RELAXED);
        __atomic_store_n(&h->version, curVer | 1u, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);

        auto* recs = reinterpret_cast<OwnerRec*>(h + 1);
        const uint32_t mask = h->capacity - 1u;
        const uint32_t maxCount = (h->capacity / 8u) * 7u;
        for (const auto& item : items) {
            uint32_t at = static_cast<uint32_t>(OwnerHash(item.dev, item.ino)) & mask;
            uint32_t firstDead = UINT32_MAX;
            bool done = false;
            for (uint32_t n = 0; n <= mask; ++n, at = (at + 1u) & mask) {
                uint32_t fl = recs[at].flags;
                if (fl == 0) {
                    if (firstDead != UINT32_MAX) {
                        recs[firstDead].dev = item.dev;
                        recs[firstDead].ino = item.ino;
                        recs[firstDead].uid = uid;
                        recs[firstDead].gid = gid;
                        recs[firstDead].mode = item.isDir ? 0770u : 0660u;
                        recs[firstDead].flags = kOwnerUsed | kOwnerIds | kOwnerMode;
                        ++updated;
                    } else if (h->count < maxCount) {
                        recs[at].dev = item.dev;
                        recs[at].ino = item.ino;
                        recs[at].uid = uid;
                        recs[at].gid = gid;
                        recs[at].mode = item.isDir ? 0770u : 0660u;
                        recs[at].flags = kOwnerUsed | kOwnerIds | kOwnerMode;
                        ++h->count;
                        ++updated;
                    }
                    done = true;
                    break;
                }
                if (fl & kOwnerDead) {
                    if (firstDead == UINT32_MAX) firstDead = at;
                    continue;
                }
                if (recs[at].dev == item.dev && recs[at].ino == item.ino) {
                    recs[at].uid = uid;
                    recs[at].gid = gid;
                    recs[at].mode = item.isDir ? 0770u : 0660u;
                    recs[at].flags = (fl & ~kOwnerDead) | kOwnerUsed | kOwnerIds | kOwnerMode;
                    ++updated;
                    done = true;
                    break;
                }
            }
            (void)done;
        }

        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&h->version, (curVer | 1u) + 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&h->lock, 0u, __ATOMIC_RELEASE);
    }
    munmap(mem, static_cast<size_t>(dbSt.st_size));
    return updated;
}

void ChmodTreeOpen(const std::string& root, mode_t dirMode, mode_t fileMode) {
    struct stat st = {};
    if (lstat(root.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        chmod(root.c_str(), dirMode);
        DIR* d = opendir(root.c_str());
        if (!d) return;
        while (struct dirent* e = readdir(d)) {
            if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
            ChmodTreeOpen(root + "/" + e->d_name, dirMode, fileMode);
        }
        closedir(d);
    } else if (S_ISREG(st.st_mode)) {
        chmod(root.c_str(), fileMode);
    }
}

int RunTarLocal(const std::vector<std::string>& args) {
    const char* tarBin = (access("/usr/bin/tar", X_OK) == 0) ? "/usr/bin/tar"
                       : (access("/bin/tar", X_OK) == 0 ? "/bin/tar" : "/system/bin/tar");
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        std::vector<char*> cargs;
        cargs.push_back(const_cast<char*>(tarBin));
        for (const auto& a : args) cargs.push_back(const_cast<char*>(a.c_str()));
        cargs.push_back(nullptr);
        int devNull = open("/dev/null", O_RDWR);
        if (devNull >= 0) {
            dup2(devNull, 0);
            dup2(devNull, 1);
            dup2(devNull, 2);
            if (devNull > 2) close(devNull);
        }
        execv(tarBin, cargs.data());
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

bool CopyRegularFile(const std::string& src, const std::string& dst);

bool CopyTreeOverwrite(const std::string& src, const std::string& dst) {
    struct stat st = {};
    if (lstat(src.c_str(), &st) != 0) return false;
    if (S_ISDIR(st.st_mode)) {
        MkdirP(dst);
        DIR* d = opendir(src.c_str());
        if (!d) return false;
        bool ok = true;
        while (struct dirent* e = readdir(d)) {
            if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
            if (!CopyTreeOverwrite(src + "/" + e->d_name, dst + "/" + e->d_name)) ok = false;
        }
        closedir(d);
        return ok;
    }
    if (S_ISREG(st.st_mode)) {
        auto slash = dst.find_last_of('/');
        if (slash != std::string::npos) MkdirP(dst.substr(0, slash));
        unlink(dst.c_str());
        return CopyRegularFile(src, dst);
    }
    return true;
}

int MakeListenUnix(const std::string& path, int sockType = SOCK_STREAM, mode_t mode = 0666) {
    unlink(path.c_str());
    int fd = socket(AF_UNIX, sockType, 0); // NOT SOCK_CLOEXEC so child inherits it
    if (fd < 0) return -1;
    struct sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    std::strncpy(sa.sun_path, path.c_str(), sizeof(sa.sun_path) - 1);
    if (bind(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) < 0 || listen(fd, 16) < 0) {
        close(fd);
        return -1;
    }
    chmod(path.c_str(), mode);
    return fd;
}

bool WaitForFile(const std::string& path, int maxMs) {
    for (int elapsed = 0; elapsed < maxMs; elapsed += 25) {
        if (FileExists(path)) return true;
        usleep(25000);
    }
    return FileExists(path);
}

uint64_t ParseOctal(const char* p, size_t n) {
    uint64_t v = 0;
    size_t i = 0;
    while (i < n && (p[i] == ' ' || p[i] == '\0')) ++i;
    while (i < n && p[i] >= '0' && p[i] <= '7') {
        v = (v << 3) | static_cast<uint64_t>(p[i] - '0');
        ++i;
    }
    return v;
}

std::string CleanTarPath(std::string p) {
    while (!p.empty() && p.back() == '\0') p.pop_back();
    while (p.size() >= 2 && p[0] == '.' && p[1] == '/') p.erase(0, 2);
    while (!p.empty() && p[0] == '/') p.erase(0, 1);
    while (!p.empty() && p.back() == '/') p.pop_back();
    if (p == "." || p.find("..") != std::string::npos) return "";
    return p;
}

bool CopyRegularFile(const std::string& src, const std::string& dst) {
    int inFd = open(src.c_str(), O_RDONLY);
    if (inFd < 0) return false;
    struct stat st = {};
    fstat(inFd, &st);
    unlink(dst.c_str());
    int outFd = open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC, (st.st_mode & 0777) | 0600);
    if (outFd < 0) {
        close(inFd);
        return false;
    }
    char buf[65536];
    ssize_t r;
    while ((r = read(inFd, buf, sizeof(buf))) > 0) {
        (void)write(outFd, buf, static_cast<size_t>(r));
    }
    fchmod(outFd, ((st.st_mode & 0755) | 0644) & ~static_cast<mode_t>(0022));
    close(outFd);
    close(inFd);
    return true;
}

std::string ResolveAndroidTarget(const std::string& dstDir,
                                 const std::string& relLink,
                                 const std::string& target) {
    if (target.empty()) return "";
    if (target[0] == '/') {
        if (target.rfind("/apex/com.android.vndk.v34/", 0) == 0) {
            return dstDir + "/system/apex/com.android.vndk.current/" + target.substr(27);
        }
        if (target.rfind("/apex/com.android.vndk.v30/", 0) == 0) {
            return dstDir + "/system/apex/com.android.vndk.current/" + target.substr(27);
        }
        if (target.rfind("/apex/", 0) == 0) {
            return dstDir + "/system/apex/" + target.substr(6);
        }
        return dstDir + target;
    }
    size_t slash = relLink.rfind('/');
    std::string dir = slash != std::string::npos ? (dstDir + "/" + relLink.substr(0, slash)) : dstDir;
    return dir + "/" + target;
}

bool ExtractTarToDir(const std::string& tarPath,
                     const std::string& dstDir,
                     const std::atomic<bool>& running,
                     const std::function<void(int)>& onPercent,
                     std::string& errOut,
                     std::string& diagOut) {
    int fd = open(tarPath.c_str(), O_RDONLY);
    if (fd < 0) {
        errOut = "Cannot open " + tarPath + " (errno=" + std::to_string(errno) + ")";
        return false;
    }
    struct stat st = {};
    fstat(fd, &st);
    const uint64_t totalSize = st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 1;
    uint64_t readTotal = 0;
    int lastPct = -1;

    MkdirP(dstDir);
    std::vector<char> buf(65536);
    std::string nextLongName;
    std::string nextLongLink;
    int64_t nextPaxSize = -1;
    std::vector<std::pair<std::string, std::string>> deferredSymlinks;
    int symlinkOk = 0, symlinkFail = 0, firstSymErr = 0;

    auto readExact = [&](void* dst, size_t n) -> bool {
        char* p = static_cast<char*>(dst);
        size_t got = 0;
        while (got < n) {
            ssize_t r = read(fd, p + got, n - got);
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
            readTotal += static_cast<uint64_t>(r);
        }
        return true;
    };

    auto skipExact = [&](uint64_t n) -> bool {
        if (n == 0) return true;
        if (lseek(fd, static_cast<off_t>(n), SEEK_CUR) >= 0) {
            readTotal += n;
            return true;
        }
        while (n > 0) {
            size_t chunk = n > buf.size() ? buf.size() : static_cast<size_t>(n);
            if (!readExact(buf.data(), chunk)) return false;
            n -= chunk;
        }
        return true;
    };

    char hdr[512];
    while (running.load()) {
        if (!readExact(hdr, 512)) break;
        bool allZero = true;
        for (int i = 0; i < 512; ++i) {
            if (hdr[i] != 0) { allZero = false; break; }
        }
        if (allZero) break;

        char type = hdr[156];
        uint64_t size = nextPaxSize >= 0 ? static_cast<uint64_t>(nextPaxSize) : ParseOctal(hdr + 124, 12);
        nextPaxSize = -1;
        mode_t mode = static_cast<mode_t>(ParseOctal(hdr + 100, 8));
        uint64_t padded = (size + 511u) & ~511ull;

        std::string name;
        if (!nextLongName.empty()) {
            name.swap(nextLongName);
        } else {
            std::string prefix(hdr + 345, strnlen(hdr + 345, 155));
            std::string base(hdr, strnlen(hdr, 100));
            name = prefix.empty() ? base : (prefix + "/" + base);
        }
        std::string linkName;
        if (!nextLongLink.empty()) {
            linkName.swap(nextLongLink);
        } else {
            linkName.assign(hdr + 157, strnlen(hdr + 157, 100));
        }

        if (type == 'L' || type == 'K') {
            std::string payload(size, '\0');
            if (!readExact(payload.data(), size)) { close(fd); return false; }
            if (!skipExact(padded - size)) { close(fd); return false; }
            while (!payload.empty() && payload.back() == '\0') payload.pop_back();
            if (type == 'L') nextLongName = std::move(payload);
            else nextLongLink = std::move(payload);
            continue;
        }
        if (type == 'x' || type == 'g') {
            std::string payload(size, '\0');
            if (!readExact(payload.data(), size)) { close(fd); return false; }
            if (!skipExact(padded - size)) { close(fd); return false; }
            if (type == 'x') {
                size_t pos = 0;
                while (pos < payload.size()) {
                    size_t sp = payload.find(' ', pos);
                    if (sp == std::string::npos) break;
                    size_t recLen = static_cast<size_t>(std::strtoull(payload.c_str() + pos, nullptr, 10));
                    if (recLen == 0 || pos + recLen > payload.size()) break;
                    std::string kv = payload.substr(sp + 1, pos + recLen - sp - 2);
                    size_t eq = kv.find('=');
                    if (eq != std::string::npos) {
                        std::string k = kv.substr(0, eq);
                        std::string v = kv.substr(eq + 1);
                        if (k == "path") nextLongName = v;
                        else if (k == "linkpath") nextLongLink = v;
                        else if (k == "size") nextPaxSize = std::strtoll(v.c_str(), nullptr, 10);
                    }
                    pos += recLen;
                }
            }
            continue;
        }

        std::string rel = CleanTarPath(name);
        if (rel.empty()) {
            if (!skipExact(padded)) { close(fd); return false; }
            continue;
        }
        std::string full = dstDir + "/" + rel;
        size_t slash = full.rfind('/');
        if (slash != std::string::npos) {
            MkdirP(full.substr(0, slash));
        }

        if (type == '5') {
            MkdirP(full);
            if (mode) chmod(full.c_str(), (mode | 0700) & ~static_cast<mode_t>(0022));
            if (!skipExact(padded)) { close(fd); return false; }
        } else if (type == '2') {
            unlink(full.c_str());
            if (symlink(linkName.c_str(), full.c_str()) == 0) {
                symlinkOk++;
            } else {
                if (firstSymErr == 0) firstSymErr = errno;
                symlinkFail++;
                deferredSymlinks.emplace_back(rel, linkName);
            }
            if (!skipExact(padded)) { close(fd); return false; }
        } else if (type == '1') {
            std::string targetRel = CleanTarPath(linkName);
            if (!targetRel.empty()) {
                unlink(full.c_str());
                const std::string targetFull = dstDir + "/" + targetRel;
                if (link(targetFull.c_str(), full.c_str()) != 0) {
                    if (!CopyRegularFile(targetFull, full)) {
                        deferredSymlinks.emplace_back(rel, "/" + targetRel);
                    }
                }
            }
            if (!skipExact(padded)) { close(fd); return false; }
        } else if (type == '0' || type == '\0') {
            unlink(full.c_str());
            int outFd = open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, (mode & 0777) ? (mode & 0777) : 0644);
            uint64_t rem = size;
            while (rem > 0) {
                size_t chunk = rem > buf.size() ? buf.size() : static_cast<size_t>(rem);
                if (!readExact(buf.data(), chunk)) {
                    if (outFd >= 0) close(outFd);
                    close(fd);
                    return false;
                }
                if (outFd >= 0) {
                    (void)write(outFd, buf.data(), chunk);
                }
                rem -= chunk;
            }
            if (outFd >= 0) {
                fchmod(outFd, ((mode & 0755) | 0644) & ~static_cast<mode_t>(0022));
                close(outFd);
            }
            if (!skipExact(padded - size)) { close(fd); return false; }
        } else {
            if (!skipExact(padded)) { close(fd); return false; }
        }

        int pct = static_cast<int>((readTotal * 100ull) / totalSize);
        if (pct > 100) pct = 100;
        if (pct != lastPct && (pct % 5 == 0 || pct == 100)) {
            lastPct = pct;
            onPercent(pct);
        }
    }

    close(fd);
    int matOk = 0, matSkip = 0;
    for (int pass = 0; pass < 3 && !deferredSymlinks.empty(); ++pass) {
        std::vector<std::pair<std::string, std::string>> stillPending;
        for (const auto& kv : deferredSymlinks) {
            std::string dstFull = dstDir + "/" + kv.first;
            std::string srcFull = ResolveAndroidTarget(dstDir, kv.first, kv.second);
            struct stat tst = {};
            if (!srcFull.empty() && stat(srcFull.c_str(), &tst) == 0 && S_ISREG(tst.st_mode)) {
                if (link(srcFull.c_str(), dstFull.c_str()) == 0 || CopyRegularFile(srcFull, dstFull)) {
                    matOk++;
                } else {
                    stillPending.push_back(kv);
                }
            } else {
                stillPending.push_back(kv);
            }
        }
        if (stillPending.size() == deferredSymlinks.size()) break;
        deferredSymlinks.swap(stillPending);
    }
    matSkip = static_cast<int>(deferredSymlinks.size());
    diagOut = "symlinks ok=" + std::to_string(symlinkOk) +
              " fail=" + std::to_string(symlinkFail) +
              " (err=" + std::to_string(firstSymErr) + ")" +
              " materialized=" + std::to_string(matOk) +
              " remaining=" + std::to_string(matSkip);
    return running.load();
}

} // namespace

AndroidRuntime& AndroidRuntime::Instance() {
    static AndroidRuntime inst;
    return inst;
}

void AndroidRuntime::SetStatus(const std::string& s) {
    std::lock_guard<std::mutex> lk(mu_);
    status_ = s;
}

std::string AndroidRuntime::StatusText() const {
    std::lock_guard<std::mutex> lk(mu_);
    return status_;
}

void AndroidRuntime::SetExecutionMode(const std::string& mode) {
    svbox_phone::SetExecutionMode(mode);
}

std::string AndroidRuntime::ExecutionMode() const {
    return svbox_phone::GetExecutionMode();
}

std::string AndroidRuntime::ExecutionTierId() const {
    return svbox_phone::DetectExecutionTier().id;
}

std::string AndroidRuntime::ExecutionTierLabel() const {
    return svbox_phone::DetectExecutionTier().label;
}

std::string AndroidRuntime::ExecutionTierDetail() const {
    return svbox_phone::DetectExecutionTier().detail;
}

bool AndroidRuntime::IsFortAvailable() const {
    return svbox_phone::DetectExecutionTier(true).fortAvailable;
}

bool AndroidRuntime::IsShieldLocked() const {
    return svbox_phone::DetectExecutionTier().shieldLocked;
}

std::string AndroidRuntime::SendAotControlCommand(const std::string& cmd) const {
    if (!hybridJitServer_.IsRunning()) {
        return "{\"ok\":false,\"error\":\"HybridJitServer not running\"}";
    }
    return hybridJitServer_.SendAotControlCommand(cmd);
}

std::string AndroidRuntime::GetHybridJitStatsJson() const {
    if (hybridJitServer_.IsRunning()) {
        return hybridJitServer_.GetStatsJson();
    }
    // Even in strict native / Shield Mode (server not started), still report deny-log events!
    std::string denyPath;
    {
        std::lock_guard<std::mutex> lk(mu_);
        denyPath = execDenyLogPath_;
        if (denyPath.empty() && !sandboxFiles_.empty()) {
            std::string cand = sandboxFiles_ + "/hap_logs/exec_deny.log";
            if (FileExists(cand)) denyPath = cand;
        }
    }
    uint64_t deniedCount = 0;
    std::string lastLib;
    std::vector<std::string> libs;
    svbox_hybrid::HybridJitServer::ParseDenyLog(denyPath, deniedCount, lastLib, libs);
    auto ti = svbox_phone::DetectExecutionTier();
    auto esc = [](const std::string& s) {
        std::string o;
        for (unsigned char c : s) {
            if (c == '\\') o += "\\\\";
            else if (c == '"') o += "\\\"";
            else if (c >= 0x20) o.push_back(static_cast<char>(c));
        }
        return o;
    };
    std::string out = std::string("{\"running\":false,\"fortAvailable\":") +
        (ti.fortAvailable ? "true" : "false") +
        ",\"l2bReady\":false,\"sessionsConnected\":0,\"l2bCalls\":0,\"l2bExecNs\":0,"
        "\"l3CompiledFuncs\":0,\"l3DbtCalls\":0,\"l3CacheHits\":0,\"l3ExecNs\":0,\"l3InterpCalls\":0,"
        "\"deniedCount\":" + std::to_string(deniedCount) +
        ",\"lastDeniedLib\":\"" + esc(lastLib) +
        "\",\"detail\":\"" + esc(ti.detail) + "\",\"deniedLibs\":[";
    for (size_t i = 0; i < libs.size(); ++i) {
        if (i) out.push_back(',');
        out.push_back('"');
        out += esc(libs[i]);
        out.push_back('"');
    }
    out += "]}";
    return out;
}

std::string AndroidRuntime::Profile() const {
    std::lock_guard<std::mutex> lk(mu_);
    return profile_;
}

std::string AndroidRuntime::ActiveCpuset() const {
    std::lock_guard<std::mutex> lk(mu_);
    return activeCpuset_;
}

static uint32_t NormalizeDiskTierGb(uint32_t gb) {
    if (gb == 8 || gb == 16 || gb == 32 || gb == 64 || gb == 128) return gb;
    return 64;
}

static uint32_t TierGbToDataDiskMb(uint32_t gb) {
    // Android StorageManagerService rounds (statfs("/system").total + statfs("/data").total)
    // up to the next decimal power-of-2 GB (8/16/32/64/128 GB). With root_disk_mb = 1900 MiB
    // (~1.992 GB), these MiB caps sit just under each decimal GB boundary so Android reports
    // exact total capacity and realistic ~2 GB System overhead.
    switch (NormalizeDiskTierGb(gb)) {
        case 8:   return 5720;   // 1.992 + 5.998 = 7.990 GB -> 8 GB
        case 16:  return 13350;  // 1.992 + 13.998 = 15.991 GB -> 16 GB
        case 32:  return 28600;  // 1.992 + 29.989 = 31.982 GB -> 32 GB
        case 128: return 120150; // 1.992 + 125.986 = 127.979 GB -> 128 GB
        case 64:
        default:  return 59100;  // 1.992 + 61.971 = 63.963 GB -> 64 GB
    }
}

static uint64_t SumDirBytesQuick(const std::string& root) {
    uint64_t total = 0;
    std::vector<std::string> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        std::string cur = std::move(stack.back());
        stack.pop_back();
        DIR* dp = opendir(cur.c_str());
        if (!dp) continue;
        struct dirent* de = nullptr;
        while ((de = readdir(dp)) != nullptr) {
            if (de->d_name[0] == '.' &&
                (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0'))) {
                continue;
            }
            std::string child = cur + "/" + de->d_name;
            struct stat st = {};
            if (lstat(child.c_str(), &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) {
                stack.push_back(std::move(child));
            } else if (S_ISREG(st.st_mode)) {
                total += static_cast<uint64_t>(st.st_size);
            }
        }
        closedir(dp);
    }
    return total;
}

void AndroidRuntime::SetResourceConfig(const std::string& profile,
                                       const std::string& customCpuset,
                                       uint32_t memLimitMb,
                                       uint32_t diskLimitGb,
                                       uint32_t cpuCores) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!profile.empty()) profile_ = profile;
    customCpuset_ = customCpuset;
    if (memLimitMb >= 512 && memLimitMb <= 32768) {
        memLimitMb_.store(memLimitMb);
    }
    if (diskLimitGb > 0) {
        uint32_t tier = NormalizeDiskTierGb(diskLimitGb);
        diskLimitGb_.store(tier);
        diskLimitMb_.store(TierGbToDataDiskMb(tier));
        rootDiskMb_.store(1900);
    }
    if (cpuCores <= 64) {
        targetCpuCores_.store(cpuCores);
    }
}

void AndroidRuntime::SetGpuMode(const std::string& gpuMode) {
    std::lock_guard<std::mutex> lk(mu_);
    if (gpuMode == "swiftshader" || gpuMode == "gles" || gpuMode == "vulkan") {
        gpuMode_ = gpuMode;
    }
}

std::string AndroidRuntime::GpuMode() const {
    std::lock_guard<std::mutex> lk(mu_);
    return running_.load() ? activeGpuMode_ : gpuMode_;
}

void AndroidRuntime::SetSyscallMode(const std::string& syscallMode) {
    std::lock_guard<std::mutex> lk(mu_);
    if (syscallMode == "adaptive" || syscallMode == "pure_seccomp" ||
        syscallMode == "hybrid" || syscallMode == "inline") {
        syscallMode_ = syscallMode;
    }
}

std::string AndroidRuntime::SyscallMode() const {
    std::lock_guard<std::mutex> lk(mu_);
    return running_.load() ? activeSyscallMode_ : syscallMode_;
}

void AndroidRuntime::SetArm32TranslatorMode(const std::string& mode) {
    std::lock_guard<std::mutex> lk(mu_);
    if (mode == "auto" || mode == "qemu") {
        arm32TranslatorMode_ = mode;
    }
}

std::string AndroidRuntime::Arm32TranslatorMode() const {
    std::lock_guard<std::mutex> lk(mu_);
    return arm32TranslatorMode_;
}

std::string AndroidRuntime::ActiveArm32Translator() const {
    std::lock_guard<std::mutex> lk(mu_);
    return activeArm32Translator_;
}

bool AndroidRuntime::UseGfxstream() const {
    std::lock_guard<std::mutex> lk(mu_);
    const std::string& m = running_.load() ? activeGpuMode_ : gpuMode_;
    return (m == "gles" || m == "vulkan");
}

void AndroidRuntime::SetRefreshRate(int32_t hz) {
    if (hz != 30 && hz != 45 && hz != 60 && hz != 90 && hz != 120) hz = 60;
    refreshRate_.store(hz);
    GfxstreamBridge::Instance().SetRefreshRate(hz);
    if (running_.load()) {
        int32_t cfgIdx = (hz >= 105) ? 2 : ((hz >= 75) ? 1 : 0);
        int32_t w = displayW_.load();
        int32_t h = displayH_.load();
        std::ostringstream cmd;
        cmd << "service call SurfaceFlinger 1035 i32 " << cfgIdx
            << "; settings put system peak_refresh_rate " << hz << ".0"
            << "; settings put system min_refresh_rate " << hz << ".0"
            << "; cmd display set-user-preferred-display-mode " << w << " " << h << " " << hz;
        RunGuestCmd(cmd.str(), androidDir_ + "/hap_logs/refresh_switch.log");
        OH_LOG_INFO(LOG_APP, "Switched Android 14 refresh rate live to %dHz (cfg=%d)", hz, cfgIdx);
    }
}

void AndroidRuntime::OnSurfaceChanged(OHNativeWindow* window, int32_t w, int32_t h) {
    bool useGfx = false;
    bool sameWindow = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        sameWindow = (window != nullptr && window == surfaceWindow_);
        surfaceWindow_ = window;
        surfaceW_ = w;
        surfaceH_ = h;
        useGfx = running_.load() ? (activeGpuMode_ != "swiftshader") : (gpuMode_ != "swiftshader");
    }
    if (useGfx) {
        // When the same OHNativeWindow is merely resized during live window drag,
        // OHOS RenderService scales the attached buffer in hardware at 120Hz.
        // Calling SetWindow() redundantly would tear down & rebuild the Vulkan swapchain
        // on the ArkUI main thread on every drag pixel.
        if (!sameWindow) {
            GfxstreamBridge::Instance().SetWindow(window, w, h);
        }
    } else {
        HwcRenderer::Instance().SetWindow(window, w, h);
    }
}

void AndroidRuntime::OnSurfaceDestroyed(OHNativeWindow* window) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (window != nullptr && surfaceWindow_ != nullptr && window != surfaceWindow_) {
            return;
        }
        surfaceWindow_ = nullptr;
        surfaceW_ = 0;
        surfaceH_ = 0;
    }
    HwcRenderer::Instance().ClearWindow();
    GfxstreamBridge::Instance().ClearWindow();
}

std::string AndroidRuntime::SetPaused(bool paused) {
    if (!running_.load()) return "Not running";
    paused_.store(paused);
    std::vector<pid_t> pidsCopy;
    {
        std::lock_guard<std::mutex> lk(procMu_);
        pidsCopy = pids_;
    }
    const int sig = paused ? SIGSTOP : SIGCONT;
    for (pid_t p : pidsCopy) {
        if (p > 0) {
            kill(-p, sig);
            kill(p, sig);
        }
    }
    if (UseGfxstream()) {
        GfxstreamBridge::Instance().SetVisible(!paused);
    } else {
        HwcRenderer::Instance().SetVisible(!paused);
    }
    SetStatus(paused ? "Paused (SIGSTOP · 0% CPU)" : "Running Android 14");
    return StatusText();
}

void AndroidRuntime::SetVisible(bool visible) {
    SetDisplayVisible(0, visible);
}

void AndroidRuntime::OnDisplaySurfaceChanged(int32_t displaySlot, OHNativeWindow* window,
                                             int32_t w, int32_t h) {
    if (displaySlot == 0) {
        OnSurfaceChanged(window, w, h);
        return;
    }
    if (displaySlot < 1 || displaySlot >= SVBOX_GFX_MAX_DISPLAYS) return;
    bool sameWin = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        sameWin = (window != nullptr && window == secondaryWindow_[displaySlot]);
        secondaryWindow_[displaySlot] = window;
    }
    if (!sameWin) {
        GfxstreamBridge::Instance().SetDisplayWindow(displaySlot, window, w, h);
    }
}

void AndroidRuntime::OnDisplaySurfaceDestroyed(int32_t displaySlot, OHNativeWindow* window) {
    if (displaySlot == 0) {
        OnSurfaceDestroyed(window);
        return;
    }
    if (displaySlot < 1 || displaySlot >= SVBOX_GFX_MAX_DISPLAYS) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (window != nullptr && secondaryWindow_[displaySlot] != nullptr &&
            window != secondaryWindow_[displaySlot]) {
            return;
        }
        secondaryWindow_[displaySlot] = nullptr;
    }
    GfxstreamBridge::Instance().ClearDisplayWindow(displaySlot);
}

void AndroidRuntime::SetDisplayVisible(int32_t displaySlot, bool visible) {
    const bool show = visible && !paused_.load();
    bool stateChanged = true;
    if (displaySlot >= 0 && displaySlot < 16) {
        const uint32_t bit = 1u << static_cast<uint32_t>(displaySlot);
        uint32_t prev = visibleDisplayMask_.load();
        uint32_t next = visible ? (prev | bit) : (prev & ~bit);
        while (!visibleDisplayMask_.compare_exchange_weak(prev, next)) {
            next = visible ? (prev | bit) : (prev & ~bit);
        }
        stateChanged = (((prev & bit) != 0) != visible);
        if (visible) {
            hideSeq_.fetch_add(1);
        } else {
            if (displaySlot == 0) {
                wasHiddenOrBg_.store(true, std::memory_order_release);
            }
            if (prev != 0 && next == 0 && running_.load() && !paused_.load()) {
                const uint64_t seq = hideSeq_.fetch_add(1) + 1;
                std::thread([this, seq]() {
                    for (int i = 0; i < 40 && running_.load(); ++i) {
                        if (hideSeq_.load() != seq || visibleDisplayMask_.load() != 0 || paused_.load()) return;
                        if (!SleepCancelableMs(500)) return;
                    }
                    if (running_.load() && !paused_.load() &&
                        hideSeq_.load() == seq && visibleDisplayMask_.load() == 0) {
                        TrimMemory();
                    }
                }).detach();
            }
        }
    }
    // Avoid synchronous svbox_gfx_repaint() on the ArkUI thread when the display is
    // already visible (e.g. clicking focus back from a side-by-side desktop window).
    if (!stateChanged && show) {
        return;
    }
    if (displaySlot == 0) {
        if (UseGfxstream()) {
            GfxstreamBridge::Instance().SetVisible(show);
        } else {
            HwcRenderer::Instance().SetVisible(show);
        }
        return;
    }
    if (displaySlot < 1 || displaySlot >= SVBOX_GFX_MAX_DISPLAYS) return;
    GfxstreamBridge::Instance().SetDisplayVisible(displaySlot, show);
}

void AndroidRuntime::PulseGuestRefreshRate() {
    if (!running_.load() || paused_.load() || !wmAgentReady_.load()) return;
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    int64_t prev = lastRefreshPulseMs_.load(std::memory_order_relaxed);
    if (prev != 0 && (nowMs - prev) < 2500) return;
    if (!lastRefreshPulseMs_.compare_exchange_strong(prev, nowMs)) return;

    const int32_t hz = refreshRate_.load();
    const int32_t cfgIdx = (hz >= 105) ? 2 : ((hz >= 75) ? 1 : 0);
    const int32_t altCfg = (cfgIdx == 0) ? 1 : 0;
    // Seamlessly toggle Display 0 through an alternate same-group HWC2 refresh config
    // (60/90/120Hz share CONFIG_GROUP=0 in hwcomposer_ranchu) and back to cfgIdx.
    // SurfaceFlinger dispatches AChoreographer refresh-rate callbacks so games using
    // Android GameSDK Swappy immediately rebuild ChoreographerFilter::Timer and reset
    // mAutoSwapInterval/mFrameDurations upon returning from HarmonyOS background throttling.
    std::ostringstream cmd;
    cmd << "service call SurfaceFlinger 1035 i32 " << altCfg
        << "; sleep 0.12; service call SurfaceFlinger 1035 i32 " << cfgIdx;
    bool ok = RunGuestCmd(cmd.str(), androidDir_ + "/hap_logs/refresh_pulse.log");
    OH_LOG_INFO(LOG_APP, "PulseGuestRefreshRate(hz=%{public}d, alt=%{public}d->cfg=%{public}d) -> %{public}d",
                hz, altCfg, cfgIdx, ok ? 1 : 0);
}

void AndroidRuntime::OnWindowActiveChanged(int32_t displaySlot, bool active) {
    if (displaySlot < 0 || displaySlot >= 16) return;
    const uint32_t bit = 1u << static_cast<uint32_t>(displaySlot);
    uint32_t prev = activeDisplayMask_.load();
    uint32_t next = active ? (prev | bit) : (prev & ~bit);
    while (!activeDisplayMask_.compare_exchange_weak(prev, next)) {
        next = active ? (prev | bit) : (prev & ~bit);
    }
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    if (active) {
        const bool wasHidden = (displaySlot == 0)
                                   ? wasHiddenOrBg_.exchange(false, std::memory_order_acq_rel)
                                   : false;
        if (displaySlot == 0) {
            inactiveSinceMs_.store(0, std::memory_order_release);
        }
        // Only trigger the SurfaceFlinger refresh-rate pulse when actually returning from
        // hidden/background state (or when SchedQos detects /key-background -> /top-app
        // cgroup recovery below), NOT on ordinary side-by-side desktop focus clicks
        // (which disrupted Chromium WebView / MinuteMaid 2FA Choreographer cadence).
        if (displaySlot == 0 && wasHidden) {
            pendingRefreshPulse_.store(true, std::memory_order_release);
        }

        SetDisplayVisible(displaySlot, true);
        if (!running_.load() || paused_.load()) return;
        std::string prof, custom;
        {
            std::lock_guard<std::mutex> lk(mu_);
            prof = profile_;
            custom = customCpuset_;
        }
        const uint64_t seq = fgBoostSeq_.fetch_add(1) + 1;
        // Run immediately + at +150ms + +500ms off the UI thread so we catch
        // HarmonyOS CgroupSched's asynchronous /key-background -> /top-app migration
        // that overwrites thread CPU affinity back to 0..N-1 (including slow little cores).
        // Latch pendingRefreshPulse_ across back-to-back onForeground + WINDOW_ACTIVE
        // callbacks so a newer seq never drops the pulse after an earlier seq consumed
        // wasHidden / inactiveSince / wokeFromBg.
        std::thread([this, seq, prof, custom, displaySlot]() {
            bool woke = false;
            SchedQos::NotifyForegroundBurst(true);
            SchedQos::ReassertFastAffinity(prof, custom, true, &woke);
            if (woke) pendingRefreshPulse_.store(true, std::memory_order_release);

            if (!SleepCancelableMs(150)) return;
            if (fgBoostSeq_.load() != seq || !running_.load() || paused_.load()) return;
            SchedQos::ReassertFastAffinity(prof, custom, true, &woke);
            if (woke) pendingRefreshPulse_.store(true, std::memory_order_release);

            bool pulsed = false;
            if (displaySlot == 0 && pendingRefreshPulse_.load(std::memory_order_acquire)) {
                if (!SleepCancelableMs(200)) return;
                if (fgBoostSeq_.load() != seq || !running_.load() || paused_.load()) return;
                SchedQos::ReassertFastAffinity(prof, custom, true, &woke);
                if (pendingRefreshPulse_.exchange(false, std::memory_order_acq_rel)) {
                    PulseGuestRefreshRate();
                    pulsed = true;
                }
            }

            if (!SleepCancelableMs(pulsed ? 150 : 350)) return;
            if (fgBoostSeq_.load() != seq || !running_.load() || paused_.load()) return;
            SchedQos::ReassertFastAffinity(prof, custom, true, &woke);
            if (woke) pendingRefreshPulse_.store(true, std::memory_order_release);
            if (!pulsed && displaySlot == 0 &&
                pendingRefreshPulse_.exchange(false, std::memory_order_acq_rel)) {
                PulseGuestRefreshRate();
            }
        }).detach();
    } else {
        if (displaySlot == 0) {
            int64_t expectedZero = 0;
            inactiveSinceMs_.compare_exchange_strong(expectedZero, nowMs, std::memory_order_acq_rel);
        }
        if (next == 0) {
            SchedQos::NotifyForegroundBurst(false);
        }
    }
}

void AndroidRuntime::MaybeReassertForegroundAffinityAsync() {
    if (!running_.load() || paused_.load() || visibleDisplayMask_.load() == 0) return;
    static std::atomic<int64_t> sLastCheckMs{0};
    static std::atomic<bool> sBusy{false};
    auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now().time_since_epoch())
                     .count();
    int64_t prev = sLastCheckMs.load(std::memory_order_relaxed);
    if ((nowMs - prev) < 1000) return;
    if (!sLastCheckMs.compare_exchange_strong(prev, nowMs)) return;
    bool expected = false;
    if (!sBusy.compare_exchange_strong(expected, true)) return;
    std::string prof, custom;
    {
        std::lock_guard<std::mutex> lk(mu_);
        prof = profile_;
        custom = customCpuset_;
    }
    std::thread([this, prof, custom]() {
        bool wokeFromBg = false;
        SchedQos::ReassertFastAffinity(prof, custom, false, &wokeFromBg);
        if (wokeFromBg) {
            PulseGuestRefreshRate();
        }
        sBusy.store(false, std::memory_order_release);
    }).detach();
}

void AndroidRuntime::ReapBootAnimation() {
    pid_t pid = bootanimPid_.exchange(-1);
    if (pid <= 0) return;
    int st = 0;
    if (waitpid(pid, &st, WNOHANG) == 0) {
        kill(-pid, SIGTERM);
        kill(pid, SIGTERM);
        for (int waited = 0; waited < 250; waited += 25) {
            if (waitpid(pid, &st, WNOHANG) != 0) {
                OH_LOG_INFO(LOG_APP, "Reaped bootanimation pid=%d cleanly (SIGTERM)", static_cast<int>(pid));
                return;
            }
            usleep(25000);
        }
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        waitpid(pid, &st, WNOHANG);
        OH_LOG_INFO(LOG_APP, "Reaped bootanimation pid=%d (SIGKILL)", static_cast<int>(pid));
    }
}

std::string AndroidRuntime::TrimMemory() {
    if (!running_.load()) return "Not running";
    if (paused_.load()) return "Paused";
    if (!wmAgentReady_.load()) return "Booting";
    bool expected = false;
    if (!trimBusy_.compare_exchange_strong(expected, true)) {
        return "Trimming";
    }
    std::thread([this]() {
        struct Guard {
            std::atomic<bool>& flag;
            ~Guard() { flag.store(false); }
        } guard{ trimBusy_ };
        auto before = SchedQos::SampleTelemetry({}, true);
        if (running_.load() && !paused_.load()) {
            std::vector<std::string> argv = BaseSvboxArgs();
            argv.push_back("--");
            argv.push_back("system/bin/sh");
            argv.push_back("-c");
            argv.push_back("am kill-all >/dev/null 2>&1 || true");
            pid_t p = Spawn(argv, true);
            if (p > 0) {
                int st = 0;
                for (int waited = 0; waited < 2500 && running_.load(); waited += 50) {
                    if (waitpid(p, &st, WNOHANG) != 0) break;
                    usleep(50000);
                }
            }
        }
        if (running_.load() && wmAgentReady_.load() && !paused_.load()) {
            (void)WmRpc("TRIM_MEMORY", 2000);
        }
        auto after = SchedQos::SampleTelemetry({}, true);
        OH_LOG_INFO(LOG_APP, "TrimMemory: guestPSS %u->%u MB hostPSS %u->%u MB gfx %u->%u MB",
                    before.containerRssMb, after.containerRssMb,
                    before.hostNativeRssMb, after.hostNativeRssMb,
                    before.graphicsMemMb, after.graphicsMemMb);
    }).detach();
    return "Trimming memory...";
}

std::string AndroidRuntime::IconsHostDir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return iconsHostDir_;
}

pid_t AndroidRuntime::SpawnWmAgentProcess(const std::string& logDir) {
    std::vector<std::string> wmArgv = BaseSvboxArgs();
    // Run SvboxWmAgent as SHELL_UID (2000, com.android.shell) so ClipboardService
    // (READ_CLIPBOARD_IN_BACKGROUND), DisplayManager, InputManager, and ActivityTaskManager
    // grant full scrcpy-equivalent privileges without focus denials.
    for (size_t ui = 0; ui + 1 < wmArgv.size(); ++ui) {
        if (wmArgv[ui] == "-u") {
            wmArgv[ui + 1] = "2000:2000";
            break;
        }
    }
    wmArgv.push_back("-e");
    wmArgv.push_back("CLASSPATH=/data/local/tmp/svbox_wm/svbox-wm-agent.jar");
    wmArgv.push_back("--");
    wmArgv.push_back("system/bin/app_process64");
    wmArgv.push_back("-Xms4m");
    wmArgv.push_back("-Xmx64m");
    wmArgv.push_back("-Xusejit:false");
    wmArgv.push_back("-Dsvbox.jni.dir=/data/local/tmp/svbox_wm");
    wmArgv.push_back("/system/bin");
    wmArgv.push_back("org.svbox.wm.SvboxWmAgent");
    wmArgv.push_back("/ipc/wm_agent.sock");
    wmArgv.push_back("/ipc/gfxstream.sock.present");
    wmArgv.push_back("/ipc/icons");
    pid_t pid = Spawn(wmArgv, false, logDir + "/wm_agent.log");
    wmAgentPid_.store(pid);
    return pid;
}

bool AndroidRuntime::TryRespawnWmAgentIfDead() {
    if (!running_.load() || !wmAgentReady_.load()) return false;
    std::lock_guard<std::mutex> rlk(wmAgentRespawnMu_);
    if (!running_.load()) return false;

    std::string sockPath;
    std::string logDir;
    {
        std::lock_guard<std::mutex> lk(mu_);
        sockPath = wmSockPath_;
        logDir = wmAgentLogDir_;
    }
    if (sockPath.empty() || logDir.empty()) return false;

    // Quick check if another thread already respawned SvboxWmAgent and it's reachable now.
    if (FileExists(sockPath)) {
        int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (probe >= 0) {
            struct sockaddr_un sa = {};
            sa.sun_family = AF_UNIX;
            std::strncpy(sa.sun_path, sockPath.c_str(), sizeof(sa.sun_path) - 1);
            if (connect(probe, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) == 0) {
                close(probe);
                return true;
            }
            close(probe);
        }
    }

    pid_t curPid = wmAgentPid_.load();
    bool dead = (curPid <= 0);
    if (curPid > 0) {
        int st = 0;
        pid_t wr = waitpid(curPid, &st, WNOHANG);
        if (wr == curPid) {
            OH_LOG_WARN(LOG_APP, "SvboxWmAgent (pid=%d, status=0x%x) exited unexpectedly; respawning",
                        static_cast<int>(curPid), st);
            dead = true;
        } else if (kill(curPid, 0) != 0 && errno == ESRCH) {
            OH_LOG_WARN(LOG_APP, "SvboxWmAgent (pid=%d) vanished; respawning", static_cast<int>(curPid));
            dead = true;
        }
    }
    if (!dead) return false;

    int count = wmAgentRespawns_.fetch_add(1) + 1;
    if (count > 8) {
        OH_LOG_ERROR(LOG_APP, "SvboxWmAgent respawn limit reached (%d)", count);
        return false;
    }

    unlink(sockPath.c_str());
    pid_t newPid = SpawnWmAgentProcess(logDir);
    if (newPid <= 0) return false;
    OH_LOG_INFO(LOG_APP, "Respawned SvboxWmAgent pid=%d (#%d)", static_cast<int>(newPid), count);

    for (int i = 0; i < 40 && running_.load(); ++i) {
        if (!SleepCancelableMs(250)) return false;
        if (FileExists(sockPath)) {
            std::string pong = WmRpc("PING", 2000);
            if (pong.find("\"ok\":true") != std::string::npos) {
                OH_LOG_INFO(LOG_APP, "Respawned SvboxWmAgent online (#%d)", count);
                return true;
            }
        }
    }
    return false;
}

std::string AndroidRuntime::WmRpc(const std::string& cmd, int timeoutMs) {
    std::string sockPath;
    {
        std::lock_guard<std::mutex> lk(mu_);
        sockPath = wmSockPath_;
    }
    if (!running_.load() || sockPath.empty()) {
        return "{\"ok\":false,\"error\":\"wm_agent not ready\"}";
    }
    const bool allowRespawn = (cmd != "PING") && wmAgentReady_.load();
    if (!FileExists(sockPath)) {
        if (!allowRespawn || !TryRespawnWmAgentIfDead() || !FileExists(sockPath)) {
            return "{\"ok\":false,\"error\":\"wm_agent not ready\"}";
        }
    }
    int fd = -1;
    for (int attempt = 0; attempt < 2; ++attempt) {
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            return "{\"ok\":false,\"error\":\"socket failed\"}";
        }
        struct timeval tv = { timeoutMs / 1000, (timeoutMs % 1000) * 1000 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        struct sockaddr_un sa = {};
        sa.sun_family = AF_UNIX;
        std::strncpy(sa.sun_path, sockPath.c_str(), sizeof(sa.sun_path) - 1);
        if (connect(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) == 0) {
            break;
        }
        close(fd);
        fd = -1;
        if (attempt == 0 && allowRespawn && TryRespawnWmAgentIfDead()) {
            continue;
        }
        return "{\"ok\":false,\"error\":\"connect wm_agent failed\"}";
    }
    if (fd < 0) {
        return "{\"ok\":false,\"error\":\"connect wm_agent failed\"}";
    }
    std::string line = cmd + "\n";
    size_t sent = 0;
    while (sent < line.size()) {
        ssize_t w = send(fd, line.data() + sent, line.size() - sent, MSG_NOSIGNAL);
        if (w > 0) {
            sent += static_cast<size_t>(w);
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        close(fd);
        return "{\"ok\":false,\"error\":\"send wm_agent failed\"}";
    }
    std::string resp;
    char buf[4096];
    while (true) {
        ssize_t r = recv(fd, buf, sizeof(buf), 0);
        if (r > 0) {
            for (ssize_t i = 0; i < r; ++i) {
                if (buf[i] == '\n') {
                    close(fd);
                    return resp.empty() ? "{\"ok\":false,\"error\":\"empty\"}" : resp;
                }
                if (buf[i] != '\r') resp.push_back(buf[i]);
            }
            if (resp.size() > 512 * 1024) break;
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    close(fd);
    return resp.empty() ? "{\"ok\":false,\"error\":\"timeout\"}" : resp;
}

int32_t AndroidRuntime::AllocDisplaySlotForPkg(const std::string& pkg) {
    std::lock_guard<std::mutex> lk(slotMapMu_);
    if (!pkg.empty()) {
        for (int32_t i = 1; i <= 8; ++i) {
            if (slotPkg_[i] == pkg) return i;
        }
    }
    for (int32_t i = 1; i <= 8; ++i) {
        if (slotPkg_[i].empty()) {
            slotPkg_[i] = pkg.empty() ? ("__slot_" + std::to_string(i)) : pkg;
            return i;
        }
    }
    return -1;
}

int32_t AndroidRuntime::FindDisplaySlotForPkg(const std::string& pkg) const {
    if (pkg.empty()) return -1;
    std::lock_guard<std::mutex> lk(slotMapMu_);
    for (int32_t i = 1; i <= 8; ++i) {
        if (slotPkg_[i] == pkg) return i;
    }
    return -1;
}

void AndroidRuntime::ReleaseDisplaySlot(int32_t slot) {
    if (slot < 1 || slot > 8) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        secondaryWindow_[slot] = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(slotMapMu_);
        slotPkg_[slot].clear();
    }
    GfxstreamBridge::Instance().ClearDisplayWindow(slot);
}

std::string AndroidRuntime::PollWmEventsJson() {
    std::vector<std::string> batch;
    {
        std::lock_guard<std::mutex> lk(wmEventMu_);
        batch.swap(wmEventQueue_);
    }
    std::string out = "[";
    for (size_t i = 0; i < batch.size(); ++i) {
        if (i > 0) out.push_back(',');
        out += batch[i];
    }
    out.push_back(']');
    return out;
}

SvboxGfxDisplayStats AndroidRuntime::GetDisplayStats(int32_t displaySlot) const {
    return GfxstreamBridge::Instance().GetDisplayStats(displaySlot);
}

void AndroidRuntime::WmEventLoop(std::string sockPath) {
    while (running_.load()) {
        if (!FileExists(sockPath)) {
            if (!SleepCancelableMs(250)) return;
            continue;
        }
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            if (!SleepCancelableMs(500)) return;
            continue;
        }
        struct sockaddr_un sa = {};
        sa.sun_family = AF_UNIX;
        std::strncpy(sa.sun_path, sockPath.c_str(), sizeof(sa.sun_path) - 1);
        if (connect(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) < 0) {
            close(fd);
            if (wmAgentReady_.load()) {
                TryRespawnWmAgentIfDead();
            }
            if (!SleepCancelableMs(400)) return;
            continue;
        }
        const char* sub = "SUBSCRIBE_EVENTS\n";
        (void)send(fd, sub, std::strlen(sub), MSG_NOSIGNAL);

        std::string lineBuf;
        char buf[4096];
        while (running_.load()) {
            struct pollfd pfd = { fd, POLLIN, 0 };
            int pr = poll(&pfd, 1, 250);
            if (pr == 0) continue;
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            ssize_t r = recv(fd, buf, sizeof(buf), 0);
            if (r <= 0) break;
            for (ssize_t i = 0; i < r; ++i) {
                if (buf[i] == '\n') {
                    if (!lineBuf.empty() && lineBuf.find("\"event\"") != std::string::npos) {
                        auto parseJsonInt = [](const std::string& s, const char* key, int32_t def) -> int32_t {
                            std::string pat = std::string("\"") + key + "\":";
                            size_t pos = s.find(pat);
                            if (pos == std::string::npos) return def;
                            pos += pat.size();
                            return static_cast<int32_t>(std::strtol(s.c_str() + pos, nullptr, 10));
                        };
                        auto parseJsonStr = [](const std::string& s, const char* key) -> std::string {
                            std::string pat = std::string("\"") + key + "\":\"";
                            size_t pos = s.find(pat);
                            if (pos == std::string::npos) return "";
                            pos += pat.size();
                            size_t end = s.find('"', pos);
                            return end == std::string::npos ? "" : s.substr(pos, end - pos);
                        };
                        if (lineBuf.find("\"IME_FOCUS\"") != std::string::npos) {
                            bool act = lineBuf.find("\"active\":true") != std::string::npos;
                            int32_t sl = parseJsonInt(lineBuf, "slot", 0);
                            int32_t it = parseJsonInt(lineBuf, "inputType", 0);
                            int32_t io = parseJsonInt(lineBuf, "imeOptions", 0);
                            int32_t sv = parseJsonInt(lineBuf, "showView", 0);
                            std::string pk = parseJsonStr(lineBuf, "packageName");
                            std::lock_guard<std::mutex> ilk(imeStateMu_);
                            imeState_.seq++;
                            imeState_.active = act;
                            imeState_.slot = sl;
                            imeState_.inputType = it;
                            imeState_.imeOptions = io;
                            imeState_.showView = sv;
                            imeState_.pkg = pk;
                            if (!act) {
                                imeState_.cursorX = -1;
                                imeState_.cursorY = -1;
                            }
                        } else if (lineBuf.find("\"IME_CURSOR\"") != std::string::npos) {
                            int32_t sl = parseJsonInt(lineBuf, "slot", 0);
                            int32_t cx = parseJsonInt(lineBuf, "x", -1);
                            int32_t cy = parseJsonInt(lineBuf, "y", -1);
                            int32_t ch = parseJsonInt(lineBuf, "h", 24);
                            std::lock_guard<std::mutex> ilk(imeStateMu_);
                            imeState_.cursorSeq++;
                            imeState_.cursorSlot = sl;
                            imeState_.cursorX = cx;
                            imeState_.cursorY = cy;
                            imeState_.cursorH = ch;
                        } else if (lineBuf.find("\"DISPLAY_ROTATION_CHANGED\"") != std::string::npos) {
                            int32_t rot = parseJsonInt(lineBuf, "rotation", 0) & 3;
                            display0Rotation_.store(rot);
                            InputBridge::Instance().SetDisplay0Rotation(rot);
                        } else {
                            std::lock_guard<std::mutex> lk(wmEventMu_);
                            if (wmEventQueue_.size() < 64) {
                                wmEventQueue_.push_back(lineBuf);
                            }
                        }
                    }
                    lineBuf.clear();
                } else if (buf[i] != '\r') {
                    lineBuf.push_back(buf[i]);
                }
            }
        }
        close(fd);
        if (!SleepCancelableMs(500)) return;
    }
}

AndroidRuntime::ImeState AndroidRuntime::GetImeState() const {
    std::lock_guard<std::mutex> lk(imeStateMu_);
    return imeState_;
}

SchedQos::Telemetry AndroidRuntime::GetTelemetry(bool allowRefresh) {
    std::vector<pid_t> pidsCopy;
    if (allowRefresh) {
        std::lock_guard<std::mutex> lk(procMu_);
        pidsCopy = pids_;
    }
    return SchedQos::SampleTelemetry(pidsCopy, false, allowRefresh);
}

bool AndroidRuntime::WaitForConditionMs(int maxMs, const std::function<bool()>& pred) const {
    for (int elapsed = 0; elapsed < maxMs; elapsed += 20) {
        if (!running_.load()) return false;
        if (pred()) return true;
        usleep(20000);
    }
    return running_.load() && pred();
}

std::vector<std::string> AndroidRuntime::BaseSvboxArgs(bool includeStorageSubmounts) const {
    const std::string sockDir = runBase_ + "/sockets";
    std::string cpuset;
    std::string customCpuset;
    int32_t niceVal = 0x7fffffff;
    std::string schedPol;
    std::string syscallMode;
    std::string gmsMode;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cpuset = activeCpuset_;
        customCpuset = customCpuset_;
        niceVal = activeNice_;
        schedPol = activeSched_;
        syscallMode = activeSyscallMode_;
        gmsMode = gmsMode_;
    }
    // Boot Turbo: while Android 14 is cold-booting (!wmAgentReady_), let zygote/
    // system_server/Launcher3 burst across all fast cores at normal priority
    // instead of throttling behind a 1c/2c Eco slice; post-boot settle restores
    // activeCpuset_ once the desktop is up.
    if (!wmAgentReady_.load() && customCpuset.empty()) {
        std::string bootSet = SchedQos::ResolveBootCpuset();
        if (!bootSet.empty()) {
            cpuset = std::move(bootSet);
        }
        niceVal = 0x7fffffff;
        schedPol.clear();
    }
    uint32_t memMb = memLimitMb_.load();
    uint32_t diskMb = diskLimitMb_.load();
    uint32_t rootDiskMb = rootDiskMb_.load();
    uint32_t diskUsedMb = diskUsedMb_.load();

    std::vector<std::string> args = {
        svboxPath_,
        "--root", rootUpper_,
        "--lower", injectLayer_,
    };
    if (gmsMode == "microg" && !microgLayerDir_.empty()) {
        args.push_back("--lower");
        args.push_back(microgLayerDir_);
    } else if (enableGms_.load() && gmsMode != "microg" && !gmsLayerDir_.empty()) {
        args.push_back("--lower");
        args.push_back(gmsLayerDir_);
    }
    if (useSharedApps_.load() && !sharedAppsLayerDir_.empty()) {
        args.push_back("--lower");
        args.push_back(sharedAppsLayerDir_);
    }
    args.insert(args.end(), {
        "--lower", rootfs_,
        "-u", "0:0",
        "--cap-add", "ALL",
        "--seccomp-backstop",
        "--trap-sigsys",
    });
    const bool useSignedHsp = svbox_phone::ShouldUseSignedHspNative();
    if (useSignedHsp || syscallMode == "pure_seccomp") {
        args.push_back("--no-inline-patch");
    } else if (syscallMode != "inline") {
        args.push_back("--no-inline-patch-prefix");
        args.push_back("/data");
        args.push_back("--no-inline-patch-prefix");
        args.push_back("/data_mirror");
    }
    if (useSignedHsp && !signedPayloadPath_.empty()) {
        args.push_back("--payload");
        args.push_back(signedPayloadPath_);
    }
    if (useSignedHsp && !signedRoFileMapPath_.empty()) {
        args.push_back("--ro-file-map");
        args.push_back(signedRoFileMapPath_);
    }
    if (useSignedHsp) {
        const std::string bridgePath = "/data/storage/el1/bundle/libs/arm64/libsvbox_hybrid_bridge.so";
        if (activeHybridJit_.load() && !hybridRpcSockPath_.empty() && FileExists(bridgePath)) {
            args.push_back("--ro-exec-policy");
            args.push_back("hybrid");
            args.push_back("--hybrid-bridge");
            args.push_back(bridgePath);
            args.push_back("--hybrid-rpc-sock");
            args.push_back(hybridRpcSockPath_);
            args.push_back("--hybrid-arena-gb");
            args.push_back("4");
            args.push_back("--hybrid-arena-min-uid");
            args.push_back("10000");
        } else if (activeHybridInterpreterOnly_.load() && FileExists(bridgePath)) {
            // Built-in No-Acceleration mode: run unsigned third-party .so via in-process interpreter only
            // (no FORT Wasm JIT server / no --hybrid-rpc-sock) for direct before/after JIT comparison.
            args.push_back("--ro-exec-policy");
            args.push_back("hybrid");
            args.push_back("--hybrid-bridge");
            args.push_back(bridgePath);
            args.push_back("--hybrid-arena-gb");
            args.push_back("4");
            args.push_back("--hybrid-arena-min-uid");
            args.push_back("10000");
        } else {
            args.push_back("--ro-exec-policy");
            args.push_back("strict");
        }
        if (!execDenyLogPath_.empty()) {
            args.push_back("--exec-deny-log");
            args.push_back(execDenyLogPath_);
        }
    }
    args.insert(args.end(), {
        "--deny-memfd-prefix", "jit-",
        "--kernel-sysname", "Linux",
        "--kernel-release", "5.15.0-android14",
        "--hostname", "localhost",
        "--emulate-mounts",
        "--emulate-bpf",
        "--mount-scratch", runBase_ + "/tmpfs",
        "--glue-dir", runBase_ + "/tmp",
        "--owner-db", dataBase_ + "/owner.db",
        "--proctab", runBase_ + "/proctab.bin",
    });
    if (!instanceTag_.empty()) {
        args.push_back("--abstract-ns");
        args.push_back(instanceTag_);
    }
    if (!procCmdline_.empty()) {
        args.push_back("--proc-cmdline");
        args.push_back(procCmdline_);
    }
    if (FileExists(androidDir_ + "/hap_logs/enable_fault_log")) {
        args.push_back("--fault-log");
        args.push_back(androidDir_ + "/hap_logs/fault.log");
    } else if (!shareHostDir_.empty() && FileExists(shareHostDir_ + "/enable_fault_log")) {
        args.push_back("--fault-log");
        args.push_back(shareHostDir_ + "/fault.log");
    } else if (useSignedHsp) {
        const std::string logBase = FileExists(androidDir_)
            ? (androidDir_ + "/hap_logs")
            : (sandboxFiles_ + "/hap_logs");
        const std::string faultLogDir = (instanceTag_.empty() || instanceTag_ == "inst_0")
            ? logBase
            : (logBase + "/" + instanceTag_);
        args.push_back("--fault-log");
        args.push_back(faultLogDir + "/fault.log");
    }
    if (has32Bit_ && !qemuArmPath_.empty()) {
        args.push_back("--binfmt");
        args.push_back("arm:" + qemuArmPath_ + ":" + arm32BinfmtFlags_);
    }
    if (!cpuset.empty()) {
        args.push_back("--cpuset");
        args.push_back(cpuset);
    }
    if (memMb > 0) {
        args.push_back("--mem-mb");
        args.push_back(std::to_string(memMb));
    }
    if (rootDiskMb > 0) {
        args.push_back("--root-disk-mb");
        args.push_back(std::to_string(rootDiskMb));
    }
    if (diskMb > 0) {
        args.push_back("--disk-mb");
        args.push_back(std::to_string(diskMb));
    }
    if (diskUsedMb > 0) {
        args.push_back("--disk-used-mb");
        args.push_back(std::to_string(diskUsedMb));
    }
    if (niceVal != 0x7fffffff) {
        args.push_back("--nice");
        args.push_back(std::to_string(niceVal));
    }
    if (!schedPol.empty()) {
        args.push_back("--sched");
        args.push_back(schedPol);
    }

    std::vector<std::string> mounts = {
        "-v", "/proc:/proc",
        "-v", "/dev/null:/dev/null",
        "-v", "/dev/zero:/dev/zero",
        "-v", "/dev/urandom:/dev/urandom",
        "-v", "/dev/random:/dev/random",
        "-v", "/dev/ashmem:/dev/ashmem",
        "-v", rootfs_ + "/system/apex:/apex",
        "-v", rootfs_ + "/system/apex/com.android.vndk.current:/apex/com.android.vndk.v34",
        "-v", runBase_ + "/apex-info-list.xml:/apex/apex-info-list.xml",
        "-v", dataBase_ + "/cache/linkerconfig_a14:/linkerconfig",
        "-v", rootfs_ + "/system/etc:/etc",
        "-v", runBase_ + "/resolv.conf:/etc/resolv.conf",
        "-v", rootfs_ + "/system/product:/product",
        "-v", rootfs_ + "/system/system_ext:/system_ext",
        "-v", runBase_ + "/__properties__:/dev/__properties__",
        "-v", sockDir + ":/dev/socket",
        "-v", runBase_ + "/dev_input:/dev/input",
        "-v", runBase_ + "/dev_bus_usb:/dev/bus/usb",
        "-v", runBase_ + "/ipc:/ipc:rw,nomnt",
        "-v", dataBase_ + "/icons:/ipc/icons:rw,nomnt",
        "-v", dataBase_ + "/data:/data",
        "-v", dataBase_ + "/data/data:/data/user/0",
        "-v", dataBase_ + "/data/user:/data_mirror/data_ce/null",
        "-v", dataBase_ + "/data/data:/data_mirror/data_ce/null/0",
        "-v", dataBase_ + "/data/user_de:/data_mirror/data_de/null",
        "-v", dataBase_ + "/data/misc/profiles/cur:/data_mirror/cur_profiles",
        "-v", dataBase_ + "/data/misc/profiles/ref:/data_mirror/ref_profiles",
        "-v", runBase_ + "/cache:/cache",
        "-v", runBase_ + "/acct:/acct",
        "-v", runBase_ + "/cgroup:/sys/fs/cgroup",
        "-v", runBase_ + "/sys_fs_bpf:/sys/fs/bpf",
        "-v", runBase_ + "/sys_power:/sys/power",
        "-v", runBase_ + "/sys_cpu:/sys/devices/system/cpu",
        "-v", runBase_ + "/sys_power_supply:/sys/class/power_supply",
        "-v", runBase_ + "/sys_thermal:/sys/class/thermal",
        "-v", runBase_ + "/sys_net:/sys/class/net",
        "-v", runBase_ + "/cpuset:/dev/cpuset",
        "-v", runBase_ + "/stune:/dev/stune",
        "-v", runBase_ + "/mnt:/mnt",
        "-v", runBase_ + "/storage:/storage",
    };
    if (FileExists(injectLayer_ + "/system/product/etc/build.prop")) {
        mounts.push_back("-v");
        mounts.push_back(injectLayer_ + "/system/product/etc/build.prop:/product/etc/build.prop");
    }
    if (FileExists(injectLayer_ + "/system/system_ext/etc/build.prop")) {
        mounts.push_back("-v");
        mounts.push_back(injectLayer_ + "/system/system_ext/etc/build.prop:/system_ext/etc/build.prop");
    }
    if (FileExists(injectLayer_ + "/system/etc/prop.default")) {
        mounts.push_back("-v");
        mounts.push_back(injectLayer_ + "/system/etc/prop.default:/etc/prop.default");
    }
    if (includeStorageSubmounts) {
        mounts.push_back("-v");
        mounts.push_back(dataBase_ + "/data/media/0:/sdcard");
        mounts.push_back("-v");
        mounts.push_back(dataBase_ + "/data/media/0:/storage/emulated/0");
        mounts.push_back("-v");
        mounts.push_back(dataBase_ + "/data/media/0:/storage/self/primary");
        // Android 14 Zygote MountEmulatedStorage() bind-mounts /mnt/user/0/emulated onto
        // /storage/emulated for every app process; bind all Android 14 scoped-storage views
        // to persistent dataBase_/data/media so app external files never land in ephemeral runBase_.
        mounts.push_back("-v");
        mounts.push_back(dataBase_ + "/data/media:/mnt/user/0/emulated");
        mounts.push_back("-v");
        mounts.push_back(dataBase_ + "/data/media:/mnt/pass_through/0/emulated");
        mounts.push_back("-v");
        mounts.push_back(dataBase_ + "/data/media:/mnt/androidwritable/0/emulated");
        mounts.push_back("-v");
        mounts.push_back(dataBase_ + "/data/media:/mnt/installer/0/emulated");
    }
    if (!shareHostDir_.empty() && FileExists(shareHostDir_)) {
        mounts.push_back("-v");
        mounts.push_back(shareHostDir_ + ":/data/media/0/Download/HarmonyShare:rw,nomnt");
        if (includeStorageSubmounts) {
            mounts.push_back("-v");
            mounts.push_back(shareHostDir_ + ":/sdcard/Download/HarmonyShare:rw,nomnt");
            mounts.push_back("-v");
            mounts.push_back(shareHostDir_ + ":/storage/emulated/0/Download/HarmonyShare:rw,nomnt");
            mounts.push_back("-v");
            mounts.push_back(shareHostDir_ + ":/storage/self/primary/Download/HarmonyShare:rw,nomnt");
            mounts.push_back("-v");
            mounts.push_back(shareHostDir_ + ":/mnt/user/0/emulated/0/Download/HarmonyShare:rw,nomnt");
        }
    }
    // Optional HarmonyOS subdirectory passthroughs (Download/Documents/Desktop) &
    // FILE_ACCESS_PERSIST custom folder mounts written to ${sandboxFiles_}/extra_mounts.conf.
    if (!sandboxFiles_.empty()) {
        std::ifstream emf(sandboxFiles_ + "/extra_mounts.conf");
        std::string line;
        while (std::getline(emf, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
                line.pop_back();
            }
            auto sep = line.find('|');
            if (sep == std::string::npos || sep == 0 || sep + 1 >= line.size()) continue;
            std::string hostDir = line.substr(0, sep);
            std::string guestRel = line.substr(sep + 1);
            if (guestRel.find("..") != std::string::npos || guestRel.find(':') != std::string::npos) continue;
            if (access(hostDir.c_str(), R_OK | X_OK) != 0) continue;
            MkdirP(dataBase_ + "/data/media/0/" + guestRel);
            const char* modeFlag = (access(hostDir.c_str(), W_OK) == 0) ? ":rw,nomnt" : ":ro,nomnt";
            mounts.push_back("-v");
            mounts.push_back(hostDir + ":/data/media/0/" + guestRel + modeFlag);
            if (includeStorageSubmounts) {
                mounts.push_back("-v");
                mounts.push_back(hostDir + ":/sdcard/" + guestRel + modeFlag);
                mounts.push_back("-v");
                mounts.push_back(hostDir + ":/storage/emulated/0/" + guestRel + modeFlag);
                mounts.push_back("-v");
                mounts.push_back(hostDir + ":/storage/self/primary/" + guestRel + modeFlag);
                mounts.push_back("-v");
                mounts.push_back(hostDir + ":/mnt/user/0/emulated/0/" + guestRel + modeFlag);
            }
        }
    }
    args.insert(args.end(), mounts.begin(), mounts.end());

    std::vector<std::string> vdevsAndEnv = {
        "--vdev", "/dev/binder:" + sockDir + "/binder.sock:binder",
        "--vdev", "/dev/hwbinder:" + sockDir + "/hwbinder.sock:binder",
        "--vdev", "/dev/vndbinder:" + sockDir + "/vndbinder.sock:binder",
        "--vdev", "/dev/input/event0:" + sockDir + "/input_touch.sock:chr",
        "--vdev", "/dev/input/event1:" + sockDir + "/input_kbd.sock:chr",
        "--vdev", "/dev/input/event2:" + sockDir + "/input_gamepad.sock:chr",
        "--vdev", "/dev/bus/usb/001/002:" + sockDir + "/usb_001_002.sock:chr",
        "--vdev", "/dev/ttyUSB0:" + sockDir + "/ttyusb0.sock:chr",
    };
    for (int i = 1; i <= InputBridge::kMaxSecondaryDisplays; ++i) {
        vdevsAndEnv.push_back("--vdev");
        vdevsAndEnv.push_back("/dev/input/event" + std::to_string(9 + i) + ":" +
                              sockDir + "/input_touch_" + std::to_string(i) + ".sock:chr");
    }
    if (has32Bit_ && arm32UsesCompat32_) {
        vdevsAndEnv.push_back("--vdev");
        vdevsAndEnv.push_back("/dev/tango32::compat32");
    }
    if (!netSockPath_.empty()) {
        vdevsAndEnv.push_back("--net-sock");
        vdevsAndEnv.push_back(netSockPath_);
        vdevsAndEnv.push_back("--vdev");
        vdevsAndEnv.push_back("/dev/tun:" + netSockPath_ + ":tun");
        vdevsAndEnv.push_back("--vdev");
        vdevsAndEnv.push_back("/dev/net/tun:" + netSockPath_ + ":tun");
    }
    std::vector<std::string> envArgs = {
        "-e", "ANDROID_BOOTLOGO=1",
        "-e", "ANDROID_ROOT=/system",
        "-e", "ANDROID_ASSETS=/system/app",
        "-e", "ANDROID_DATA=/data",
        "-e", "ANDROID_STORAGE=/storage",
        "-e", "ANDROID_ART_ROOT=/apex/com.android.art",
        "-e", "ANDROID_I18N_ROOT=/apex/com.android.i18n",
        "-e", "ANDROID_TZDATA_ROOT=/apex/com.android.tzdata",
        "-e", "ANDROID_RUNTIME_ROOT=/apex/com.android.runtime",
        "-e", "EXTERNAL_STORAGE=/storage/emulated/0",
        "-e", "ASEC_MOUNTPOINT=/mnt/asec",
        "-e", std::string("BOOTCLASSPATH=") + kBootClassPath,
        "-e", std::string("DEX2OATBOOTCLASSPATH=") + kDex2OatBootClassPath,
        "-e", std::string("SYSTEMSERVERCLASSPATH=") + kSystemServerClassPath,
        "-e", std::string("STANDALONE_SYSTEMSERVER_JARS=") + kStandaloneSystemServerJars,
        "-e", "PATH=/product/bin:/apex/com.android.runtime/bin:/apex/com.android.art/bin:/system_ext/bin:/system/bin:/system/xbin:/vendor/bin",
    };
    args.insert(args.end(), vdevsAndEnv.begin(), vdevsAndEnv.end());
    args.insert(args.end(), envArgs.begin(), envArgs.end());
    return args;
}

pid_t AndroidRuntime::Spawn(const std::vector<std::string>& argv,
                            bool nullStdio,
                            const std::string& logPath,
                            const std::vector<int>& keepFds) {
    if (argv.empty()) return -1;
    std::vector<char*> cargs;
    cargs.reserve(argv.size() + 1);
    for (const auto& s : argv) {
        cargs.push_back(const_cast<char*>(s.c_str()));
    }
    cargs.push_back(nullptr);

    // For container processes launched via svbox, pass only the container's
    // explicit -e KEY=VALUE entries to execve() so HarmonyOS host environment
    // variables never enter the kernel's /proc/<pid>/environ.
    bool useCleanEnv = (!svboxPath_.empty() && argv[0] == svboxPath_);
    std::vector<char*> cenv;
    if (useCleanEnv) {
        for (size_t i = 1; i < argv.size(); ++i) {
            if (argv[i] == "--") break;
            if ((argv[i] == "-e" || argv[i] == "--env") && i + 1 < argv.size()) {
                const std::string& kv = argv[++i];
                auto eq = kv.find('=');
                if (eq == std::string::npos) continue;
                size_t klen = eq + 1;
                bool replaced = false;
                for (char*& existing : cenv) {
                    if (std::strncmp(existing, kv.c_str(), klen) == 0) {
                        existing = const_cast<char*>(kv.c_str());
                        replaced = true;
                        break;
                    }
                }
                if (!replaced) {
                    cenv.push_back(const_cast<char*>(kv.c_str()));
                }
            }
        }
        cenv.push_back(nullptr);
    }

    const bool useSignedHsp = svbox_phone::ShouldUseSignedHspNative();

    pid_t pid = -1;
    for (int attempt = 0; attempt < 4; ++attempt) {
        pid = fork();
        if (pid >= 0) break;
        if (errno != ENOMEM && errno != EAGAIN) break;
        usleep(100000);
    }
    if (pid == 0) {
        // Place each container daemon / zygote in its own process group so Stop()
        // and Pause()/Resume() cleanly signal the entire descendant tree.
        setpgid(0, 0);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, 0);
            if (nullStdio || logPath.empty()) {
                dup2(dn, 1);
                dup2(dn, 2);
            }
            if (dn > 2) close(dn);
        }
        if (!nullStdio && !logPath.empty()) {
            int lfd = open(logPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (lfd >= 0) {
                dup2(lfd, 1);
                dup2(lfd, 2);
                if (lfd > 2) close(lfd);
            }
        }
        // Close extra FDs (except 0..2 and keepFds) using strictly async-signal-safe
        // raw syscalls (zero malloc/opendir/std::vector after fork in multithreaded HAP).
        int dirfdNum = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dirfdNum >= 0) {
            struct RawDirent64 {
                uint64_t d_ino;
                int64_t  d_off;
                uint16_t d_reclen;
                uint8_t  d_type;
                char     d_name[1];
            };
            alignas(8) uint8_t dbuf[4096];
            int toClose[1024];
            size_t toCloseN = 0;
            for (;;) {
                long n = syscall(SYS_getdents64, dirfdNum, dbuf, sizeof(dbuf));
                if (n <= 0) break;
                long pos = 0;
                while (pos < n) {
                    auto* de = reinterpret_cast<RawDirent64*>(dbuf + pos);
                    if (de->d_reclen == 0) break;
                    if (de->d_name[0] >= '0' && de->d_name[0] <= '9') {
                        int fd = 0;
                        bool ok = true;
                        for (const char* p = de->d_name; *p; ++p) {
                            if (*p < '0' || *p > '9') { ok = false; break; }
                            fd = fd * 10 + (*p - '0');
                        }
                        if (ok && fd > 2 && fd != dirfdNum) {
                            bool keep = false;
                            for (size_t ki = 0; ki < keepFds.size(); ++ki) {
                                if (keepFds[ki] == fd) { keep = true; break; }
                            }
                            if (!keep && toCloseN < 1024) toClose[toCloseN++] = fd;
                        }
                    }
                    pos += de->d_reclen;
                }
            }
            close(dirfdNum);
            for (size_t i = 0; i < toCloseN; ++i) close(toClose[i]);
        } else {
            for (int fd = 3; fd < 4096; ++fd) {
                bool keep = false;
                for (size_t ki = 0; ki < keepFds.size(); ++ki) {
                    if (keepFds[ki] == fd) { keep = true; break; }
                }
                if (!keep) close(fd);
            }
        }
        extern char** environ;
        char* const* envVec = useCleanEnv ? cenv.data() : environ;
        if (useSignedHsp) {
            // Tier 1S (Zero-WCM Signed-HSP Native 1.0x): built-in host daemons run natively
            // in-lib; svbox loader/payload/guest ELFs map directly from signed HAP/HSP libs.
            svbox_phone::TryExecBuiltinDaemonInChild(argv);
        }
        // Launch static AArch64 ELFs (svbox, svbox-binderd, svbox-propd, svbox-net)
        // directly in userspace without execve(2) — eliminates HNP and code-signing
        // restrictions uniformly across HarmonyOS PC, Tablet, and Phone.
        UserspaceExecStaticElf(cargs[0], cargs.data(), envVec);
        int uerr = errno;
        if (useCleanEnv) {
            execve(cargs[0], cargs.data(), cenv.data());
        } else {
            execv(cargs[0], cargs.data());
        }
        int err = errno;
        char msg[256];
        int n = snprintf(msg, sizeof(msg),
                         "exec(%s) failed: uexec=%d execv=%d (%s)\n",
                         cargs[0], uerr, err, strerror(err));
        if (n > 0) {
            (void)write(2, msg, static_cast<size_t>(n));
        }
        _exit(127);
    }
    if (pid > 0) {
        std::lock_guard<std::mutex> lk(procMu_);
        pids_.push_back(pid);
        RecordSpawnedPgidLocked(pid);
    }
    return pid;
}

void AndroidRuntime::RecordSpawnedPgidLocked(pid_t pid) {
    if (pid <= 1 || pgidFilePath_.empty()) return;
    int fd = open(pgidFilePath_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    char line[64];
    int n = snprintf(line, sizeof(line), "%d %d\n",
                     static_cast<int>(pid), static_cast<int>(getpid()));
    if (n > 0) {
        (void)write(fd, line, static_cast<size_t>(n));
    }
    close(fd);
}

void AndroidRuntime::StartOrphanReaper(const std::string& pgidFile) {
    StopOrphanReaper(true);
    if (pgidFile.empty() || pgidFile.size() >= 500) return;

    {
        std::lock_guard<std::mutex> lk(procMu_);
        pgidFilePath_ = pgidFile;
    }

    int initFd = open(pgidFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (initFd >= 0) {
        char hdr[64];
        int n = snprintf(hdr, sizeof(hdr), "# owner=%d\n", static_cast<int>(getpid()));
        if (n > 0) (void)write(initFd, hdr, static_cast<size_t>(n));
        close(initFd);
    }

    int pfd[2] = { -1, -1 };
    if (pipe2(pfd, O_CLOEXEC) != 0) {
        if (pipe(pfd) != 0) return;
        fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
        fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    }

    char pathBuf[512] = {};
    std::memcpy(pathBuf, pgidFile.c_str(), pgidFile.size());
    pathBuf[pgidFile.size()] = '\0';
    const pid_t parentPid = getpid();
    long maxFd = sysconf(_SC_OPEN_MAX);
    if (maxFd < 64 || maxFd > 4096) maxFd = 4096;

    pid_t rpid = fork();
    if (rpid == 0) {
        // Strictly async-signal-safe reaper child: waits on pipe EOF when parent HAP
        // exits, crashes (SIGSEGV/SIGABRT), or is killed (SIGKILL/killAllProcesses),
        // then SIGKILLs every recorded container process group (including grandchildren).
        setsid();
        close(pfd[1]);
        int rfd = pfd[0];
        if (rfd != 3) {
            if (dup2(rfd, 3) >= 0) {
                close(rfd);
                rfd = 3;
            }
        }
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, 0);
            dup2(dn, 1);
            dup2(dn, 2);
            if (dn > 2 && dn != rfd) close(dn);
        }
        for (int fd = 3; fd < static_cast<int>(maxFd); ++fd) {
            if (fd != rfd) close(fd);
        }

        char cmd = 0;
        ssize_t r = 0;
        for (;;) {
            r = read(rfd, &cmd, 1);
            if (r < 0 && errno == EINTR) continue;
            break;
        }
        close(rfd);

        if (r > 0 && cmd == 'Q') {
            unlink(pathBuf);
            _exit(0);
        }

        const pid_t myPid = getpid();
        auto sweepPgidFile = [&]() {
            int f = open(pathBuf, O_RDONLY);
            if (f < 0) return;
            char buf[16384];
            ssize_t total = 0;
            while (total < static_cast<ssize_t>(sizeof(buf) - 1)) {
                ssize_t got = read(f, buf + total, sizeof(buf) - 1 - static_cast<size_t>(total));
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0) break;
                total += got;
            }
            close(f);
            buf[total] = '\0';

            ssize_t pos = 0;
            while (pos < total) {
                while (pos < total && (buf[pos] == ' ' || buf[pos] == '\t' || buf[pos] == '\r' || buf[pos] == '\n')) {
                    ++pos;
                }
                if (pos >= total) break;
                if (buf[pos] == '#') {
                    while (pos < total && buf[pos] != '\n') ++pos;
                    continue;
                }
                long pgidVal = 0;
                while (pos < total && buf[pos] >= '0' && buf[pos] <= '9') {
                    pgidVal = pgidVal * 10 + (buf[pos] - '0');
                    ++pos;
                }
                while (pos < total && (buf[pos] == ' ' || buf[pos] == '\t')) ++pos;
                long ownerVal = 0;
                while (pos < total && buf[pos] >= '0' && buf[pos] <= '9') {
                    ownerVal = ownerVal * 10 + (buf[pos] - '0');
                    ++pos;
                }
                while (pos < total && buf[pos] != '\n') ++pos;

                pid_t pgid = static_cast<pid_t>(pgidVal);
                if (pgid > 1 && pgid != parentPid && pgid != myPid &&
                    (ownerVal == 0 || static_cast<pid_t>(ownerVal) == parentPid)) {
                    kill(-pgid, SIGCONT);
                    kill(pgid, SIGCONT);
                    kill(-pgid, SIGKILL);
                    kill(pgid, SIGKILL);
                }
            }
        };

        sweepPgidFile();
        struct timespec ts = { 0, 120 * 1000 * 1000 };
        nanosleep(&ts, nullptr);
        sweepPgidFile();
        unlink(pathBuf);
        _exit(0);
    }

    close(pfd[0]);
    if (rpid > 0) {
        reaperWriteFd_ = pfd[1];
        reaperPid_ = rpid;
        OH_LOG_INFO(LOG_APP, "OrphanReaper started (pid=%d, pgidFile=%{public}s)",
                    static_cast<int>(rpid), pgidFile.c_str());
    } else {
        close(pfd[1]);
    }
}

void AndroidRuntime::StopOrphanReaper(bool cleanShutdown) {
    if (reaperWriteFd_ >= 0) {
        if (cleanShutdown) {
            char q = 'Q';
            (void)write(reaperWriteFd_, &q, 1);
        }
        close(reaperWriteFd_);
        reaperWriteFd_ = -1;
    }
    if (reaperPid_ > 0) {
        int st = 0;
        for (int waited = 0; waited < 200; waited += 20) {
            pid_t wr = waitpid(reaperPid_, &st, WNOHANG);
            if (wr == reaperPid_ || wr < 0) break;
            usleep(20000);
        }
        reaperPid_ = -1;
    }
    if (cleanShutdown) {
        std::lock_guard<std::mutex> lk(procMu_);
        if (!pgidFilePath_.empty()) {
            unlink(pgidFilePath_.c_str());
        }
    }
}

int32_t AndroidRuntime::ReapOrphans(const std::string& sandboxFilesDir) {
    if (running_.load()) return 0;

    std::string filesDir = sandboxFilesDir;
    if (filesDir.empty()) {
        filesDir = sandboxFiles_.empty() ? "/data/storage/el2/base/haps/entry/files" : sandboxFiles_;
    }
    const pid_t myPid = getpid();
    const pid_t myPgrp = getpgrp();
    const uid_t myUid = getuid();
    int32_t reaped = 0;
    int32_t liveSiblingOwners = 0;

    // Layer 1: Scan per-instance active_pgids_*.txt (and legacy active_container_pgids.txt).
    // Only reap files whose owning host UIAbility process is dead; NEVER touch live sibling instances!
    std::vector<std::string> pgidFiles;
    if (DIR* fdDir = opendir(filesDir.c_str())) {
        while (struct dirent* de = readdir(fdDir)) {
            std::string nm(de->d_name);
            if (nm == "active_container_pgids.txt" ||
                (nm.rfind("active_pgids_", 0) == 0 && nm.size() > 17 &&
                 nm.substr(nm.size() - 4) == ".txt")) {
                pgidFiles.push_back(filesDir + "/" + nm);
            }
        }
        closedir(fdDir);
    }

    for (const std::string& pfile : pgidFiles) {
        std::vector<pid_t> filePgids;
        bool ownerAlive = false;
        std::ifstream in(pfile);
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream iss(line);
            long pgidVal = 0;
            long ownerVal = 0;
            if (!(iss >> pgidVal)) continue;
            if ((iss >> ownerVal) && ownerVal > 1 && static_cast<pid_t>(ownerVal) != myPid) {
                if (kill(static_cast<pid_t>(ownerVal), 0) == 0) {
                    ownerAlive = true;
                }
            }
            pid_t pgid = static_cast<pid_t>(pgidVal);
            if (pgid > 1 && pgid != myPid && pgid != myPgrp && pgid != reaperPid_) {
                filePgids.push_back(pgid);
            }
        }
        in.close();
        if (ownerAlive) {
            liveSiblingOwners++;
            continue;
        }
        for (pid_t pgid : filePgids) {
            if (kill(-pgid, 0) == 0 || kill(pgid, 0) == 0) {
                kill(-pgid, SIGCONT);
                kill(pgid, SIGCONT);
                kill(-pgid, SIGKILL);
                kill(pgid, SIGKILL);
                reaped++;
            }
        }
        unlink(pfile.c_str());
    }

    // Layer 2: Belt-and-suspenders scan of /proc ONLY when no other live sibling
    // container instances exist (prevents killing concurrent multi-open instances).
    DIR* procDir = (liveSiblingOwners == 0) ? opendir("/proc") : nullptr;
    if (procDir) {
        static const char* kContainerTags[] = {
            "svbox-binderd",
            "svbox-propd",
            "svbox-net",
            "svbox-netd",
            "svbox-audio-service",
            "svbox-cameraserver",
            "svbox-sensors-service",
            "svbox-codec2-service",
            "/bin/svbox",
            "qemu-arm",
            "app_process64",
            "app_process32",
            "surfaceflinger",
            "servicemanager",
            "hwservicemanager",
            "vndservicemanager",
            "bootanimation",
            "system_server",
            "zygote64",
            "zygote32",
            "zygote_secondary",
            "webview_zygote",
            "keystore2",
            "netd",
            "logd",
            "adbd",
        };
        while (struct dirent* de = readdir(procDir)) {
            if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
            pid_t pid = static_cast<pid_t>(atoi(de->d_name));
            if (pid <= 1 || pid == myPid || pid == reaperPid_) continue;

            // Verify UID matches our own app UID
            std::string statusPath = std::string("/proc/") + de->d_name + "/status";
            std::ifstream stIn(statusPath);
            if (!stIn) continue;
            bool uidMatch = false;
            std::string sl;
            while (std::getline(stIn, sl)) {
                if (sl.rfind("Uid:", 0) == 0) {
                    long ruid = -1;
                    std::istringstream iss(sl.substr(4));
                    if (iss >> ruid && static_cast<uid_t>(ruid) == myUid) {
                        uidMatch = true;
                    }
                    break;
                }
            }
            if (!uidMatch) continue;

            bool isContainer = false;
            std::string commPath = std::string("/proc/") + de->d_name + "/comm";
            int mfd = open(commPath.c_str(), O_RDONLY | O_CLOEXEC);
            if (mfd >= 0) {
                char mbuf[64] = {};
                ssize_t mn = read(mfd, mbuf, sizeof(mbuf) - 1);
                close(mfd);
                if (mn > 0) {
                    std::string comm(mbuf, static_cast<size_t>(mn));
                    while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r')) comm.pop_back();
                    if (comm == "g.svbox.android" || comm == "org.svbox.andro") continue;
                    for (const char* tag : kContainerTags) {
                        if (comm.find(tag) != std::string::npos) {
                            isContainer = true;
                            break;
                        }
                    }
                }
            }
            if (!isContainer) {
                std::string cmdPath = std::string("/proc/") + de->d_name + "/cmdline";
                int cfd = open(cmdPath.c_str(), O_RDONLY | O_CLOEXEC);
                if (cfd < 0) continue;
                char cbuf[512] = {};
                ssize_t cn = read(cfd, cbuf, sizeof(cbuf) - 1);
                close(cfd);
                if (cn <= 0) continue;
                for (ssize_t i = 0; i < cn; ++i) {
                    if (cbuf[i] == '\0') cbuf[i] = ' ';
                }
                std::string cmd(cbuf, static_cast<size_t>(cn));
                if (cmd.find("org.svbox.android") != std::string::npos) continue;
                for (const char* tag : kContainerTags) {
                    if (cmd.find(tag) != std::string::npos) {
                        isContainer = true;
                        break;
                    }
                }
            }
            if (!isContainer) continue;

            pid_t pg = getpgid(pid);
            if (pg > 1 && pg != myPgrp && pg != myPid && pg != reaperPid_) {
                kill(-pg, SIGCONT);
                kill(-pg, SIGKILL);
            }
            kill(pid, SIGCONT);
            kill(pid, SIGKILL);
            reaped++;
        }
        closedir(procDir);
    }

    if (reaped > 0) {
        usleep(80000);
        OH_LOG_WARN(LOG_APP, "ReapOrphans: terminated %d leftover container process(es)", reaped);
    }
    return reaped;
}

void AndroidRuntime::FastKillForExit() {
    running_.store(false);
    paused_.store(false);
    wmAgentReady_.store(false);
    wmAgentPid_.store(-1);
    wmAgentRespawns_.store(0);
    bootanimPid_.store(-1);
    zygotePid_.store(-1);
    zygote32Pid_.store(-1);
    visibleDisplayMask_.store(0);
    GfxstreamBridge::Instance().SetVisible(false);

    const pid_t myPid = getpid();
    const pid_t myPgrp = getpgrp();
    std::string pgidFileCopy;

    {
        std::unique_lock<std::mutex> lk(procMu_, std::try_to_lock);
        if (lk.owns_lock()) {
            pgidFileCopy = pgidFilePath_;
            for (auto it = pids_.rbegin(); it != pids_.rend(); ++it) {
                if (*it > 1 && *it != myPid && *it != myPgrp) {
                    kill(-(*it), SIGCONT);
                    kill(*it, SIGCONT);
                    kill(-(*it), SIGKILL);
                    kill(*it, SIGKILL);
                }
            }
            pids_.clear();
        }
    }

    if (pgidFileCopy.empty()) {
        std::string fdir = sandboxFiles_.empty() ? "/data/storage/el2/base/haps/entry/files" : sandboxFiles_;
        pgidFileCopy = fdir + "/active_pgids_" + instanceTag_ + ".txt";
    }
    if (FileExists(pgidFileCopy)) {
        std::ifstream in(pgidFileCopy);
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream iss(line);
            long pgidVal = 0;
            if (!(iss >> pgidVal)) continue;
            pid_t pgid = static_cast<pid_t>(pgidVal);
            if (pgid > 1 && pgid != myPid && pgid != myPgrp && pgid != reaperPid_) {
                kill(-pgid, SIGCONT);
                kill(pgid, SIGCONT);
                kill(-pgid, SIGKILL);
                kill(pgid, SIGKILL);
            }
        }
    }

    // Trigger the orphan reaper's delayed follow-up sweep (without 'Q') so any child
    // forked mid-teardown is also guaranteed to be SIGKILLed 120ms later.
    if (reaperWriteFd_ >= 0) {
        close(reaperWriteFd_);
        reaperWriteFd_ = -1;
    }
    OH_LOG_WARN(LOG_APP, "FastKillForExit completed (<5ms emergency container teardown)");
}

bool AndroidRuntime::SleepCancelableMs(int totalMs) const {
    for (int elapsed = 0; elapsed < totalMs; elapsed += 25) {
        if (!running_.load()) return false;
        usleep(25000);
    }
    return running_.load();
}

void AndroidRuntime::SetInstanceConfig(const std::string& instanceId,
                                       const std::string& dataSubdir,
                                       int32_t customDpi,
                                       bool enableAudio,
                                       bool enableRoot,
                                       const std::string& brand,
                                       const std::string& model,
                                       int32_t adbPort,
                                       bool enableGms,
                                       const std::string& gmsMode,
                                       const std::string& baseImageId,
                                       bool useSharedApps) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!instanceId.empty()) {
        activeInstanceId_ = instanceId;
        instanceTag_ = SanitizeInstanceTag(instanceId);
    }
    if (baseImageId == "redroid14" || baseImageId == "redroid14_3264" || baseImageId == "aosp14_play") {
        baseImageId_ = baseImageId;
    } else if (!baseImageId.empty()) {
        baseImageId_ = "redroid14";
    }
    std::string cleanSubdir = dataSubdir;
    while (!cleanSubdir.empty() && cleanSubdir.front() == '/') cleanSubdir.erase(cleanSubdir.begin());
    if (cleanSubdir.empty() || cleanSubdir.find("..") != std::string::npos) {
        cleanSubdir = "userdata14";
    }
    dataSubdir_ = cleanSubdir;
    customDpi_.store(customDpi >= 120 && customDpi <= 640 ? customDpi : 0);
    enableAudio_.store(enableAudio);
    enableRoot_.store(enableRoot);
    useSharedApps_.store(useSharedApps);
    std::string resolvedGms = gmsMode;
    if (resolvedGms != "none" && resolvedGms != "microg" && resolvedGms != "full") {
        resolvedGms = enableGms ? "full" : "none";
    }
    gmsMode_ = resolvedGms;
    enableGms_.store(resolvedGms != "none");
    deviceBrand_ = brand;
    deviceModel_ = model;
    adbPort_.store((adbPort >= 1024 && adbPort <= 65535) ? adbPort : 5555);
}

std::string AndroidRuntime::GmsMode() const {
    std::lock_guard<std::mutex> lk(mu_);
    return gmsMode_;
}

bool AndroidRuntime::IsGmsAvailable() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!gmsLayerDir_.empty() && FileExists(gmsLayerDir_ + "/system/priv-app/GmsCore/GmsCore.apk")) {
        return true;
    }
    if (!sandboxFiles_.empty() && FileExists(sandboxFiles_ + "/gms_layer14/system/priv-app/GmsCore/GmsCore.apk")) {
        return true;
    }
    std::string base = androidDir_.empty() ? "/storage/Users/currentUser/Workspace/svbox-Android" : androidDir_;
    return FileExists(base + "/gms_layer14/system/priv-app/GmsCore/GmsCore.apk");
}

bool AndroidRuntime::IsMicrogAvailable() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!microgLayerDir_.empty() && FileExists(microgLayerDir_ + "/system/priv-app/GmsCore/GmsCore.apk")) {
        return true;
    }
    if (!sandboxFiles_.empty() && FileExists(sandboxFiles_ + "/microg_layer14/system/priv-app/GmsCore/GmsCore.apk")) {
        return true;
    }
    std::string base = androidDir_.empty() ? "/storage/Users/currentUser/Workspace/svbox-Android" : androidDir_;
    return FileExists(base + "/microg_layer14/system/priv-app/GmsCore/GmsCore.apk");
}

std::string AndroidRuntime::ActiveInstanceId() const {
    std::lock_guard<std::mutex> lk(mu_);
    return activeInstanceId_;
}

std::string AndroidRuntime::DataSubdir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return dataSubdir_;
}

void AndroidRuntime::SetSandboxFiles(const std::string& filesDir) {
    if (filesDir.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    sandboxFiles_ = filesDir;
}

void AndroidRuntime::QueueScrollInject(int displaySlot, float nx, float ny, float vscroll, float hscroll) {
    if (!running_.load() || !wmAgentReady_.load()) return;
    if (displaySlot < 0 || displaySlot > 8) return;
    {
        std::lock_guard<std::mutex> lk(scrollMu_);
        PendingScroll& ps = pendingScroll_[displaySlot];
        ps.nx = nx;
        ps.ny = ny;
        ps.vscroll = std::clamp(ps.vscroll + vscroll, -24.0f, 24.0f);
        ps.hscroll = std::clamp(ps.hscroll + hscroll, -24.0f, 24.0f);
        ps.pending = true;
    }
    scrollCv_.notify_one();
}

void AndroidRuntime::ScrollInjectLoop() {
    while (true) {
        int slot = -1;
        PendingScroll item;
        {
            std::unique_lock<std::mutex> lk(scrollMu_);
            scrollCv_.wait(lk, [this]() {
                if (scrollThreadStop_ || !running_.load()) return true;
                for (int i = 0; i <= 8; ++i) {
                    if (pendingScroll_[i].pending) return true;
                }
                return false;
            });
            if (scrollThreadStop_ || !running_.load()) break;
            for (int i = 0; i <= 8; ++i) {
                if (pendingScroll_[i].pending) {
                    slot = i;
                    item = pendingScroll_[i];
                    pendingScroll_[i] = PendingScroll{};
                    break;
                }
            }
        }
        if (slot < 0 || !running_.load() || !wmAgentReady_.load()) continue;
        char cmdBuf[128];
        std::snprintf(cmdBuf, sizeof(cmdBuf), "INJECT_SCROLL %d %.4f %.4f %.3f %.3f",
                      slot, item.nx, item.ny, item.vscroll, item.hscroll);
        WmRpc(cmdBuf, 350);
    }
}

static std::string ResolveWritableShareDir(const std::string& sandboxFiles) {
    auto tryDir = [](const std::string& p) -> bool {
        if (p.empty()) return false;
        MkdirP(p);
        return access(p.c_str(), W_OK | X_OK) == 0;
    };
    if (access("/storage/Users/currentUser/Download", W_OK | X_OK) == 0 &&
        tryDir("/storage/Users/currentUser/Download/svbox-share")) {
        return "/storage/Users/currentUser/Download/svbox-share";
    }
    if (access("/storage/Users/currentUser/Download/org.svbox.android", W_OK | X_OK) == 0 &&
        tryDir("/storage/Users/currentUser/Download/org.svbox.android/share")) {
        return "/storage/Users/currentUser/Download/org.svbox.android/share";
    }
    const std::string fallback = sandboxFiles.empty()
        ? "/data/storage/el2/base/haps/entry/files/share"
        : (sandboxFiles + "/share");
    MkdirP(fallback);
    return fallback;
}

std::string AndroidRuntime::ShareHostDir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return shareHostDir_.empty() ? ResolveWritableShareDir("") : shareHostDir_;
}

std::string AndroidRuntime::Start(const std::string& sandboxTempDir,
                                  const std::string& svboxPath,
                                  const std::string& androidDir,
                                  const std::string& mode,
                                  int32_t width,
                                  int32_t height) {
    std::lock_guard<std::mutex> stopLk(stopMu_);
    if (running_.load()) {
        return "Container already running";
    }
    if (bootThread_.joinable()) {
        bootThread_.join();
    }
    if (artdThread_.joinable()) {
        artdThread_.join();
    }
    if (swcodecThread_.joinable()) {
        swcodecThread_.join();
    }
    if (hwcodecThread_.joinable()) {
        hwcodecThread_.join();
    }
    if (lmkdThread_.joinable()) {
        lmkdThread_.join();
    }
    if (logdwThread_.joinable()) {
        logdwThread_.join();
    }
    if (dnsThread_.joinable()) {
        dnsThread_.join();
    }

    std::string sandboxFiles = sandboxTempDir;
    if (sandboxFiles.size() >= 5 && sandboxFiles.compare(sandboxFiles.size() - 5, 5, "/temp") == 0) {
        sandboxFiles.replace(sandboxFiles.size() - 5, 5, "/files");
    } else {
        sandboxFiles = "/data/storage/el2/base/haps/entry/files";
    }

    // Extract universal rawfile guest bundle (qemu-arm, guest GPU libs, HALs, wm_agent, HostIME)
    // staged by MyAbilityStage::onCreate() if version changed or not yet extracted.
    {
        auto readTrim = [](const std::string& p) -> std::string {
            int fd = open(p.c_str(), O_RDONLY);
            if (fd < 0) return "";
            char b[128] = {};
            ssize_t n = read(fd, b, sizeof(b) - 1);
            close(fd);
            if (n <= 0) return "";
            std::string s(b, static_cast<size_t>(n));
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
            return s;
        };
        const std::string stagedVer = readTrim(sandboxFiles + "/guest_bundle.ver");
        const std::string installedVer = readTrim(sandboxFiles + "/guest_bundle/.ver");
        const std::string stagedTar = sandboxFiles + "/guest_bundle.tar.gz";
        if (!stagedVer.empty() && stagedVer != installedVer && FileExists(stagedTar)) {
            const std::string tmpDir = sandboxFiles + "/guest_bundle.tmp";
            const std::string dstDir = sandboxFiles + "/guest_bundle";
            RemoveDirRecursive(tmpDir);
            MkdirP(tmpDir);
            std::string extRes = ExtractTarGzSync(stagedTar, tmpDir);
            if (extRes.rfind("OK:", 0) == 0) {
                WriteFile(tmpDir + "/.ver", stagedVer + "\n");
                RemoveDirRecursive(dstDir);
                if (rename(tmpDir.c_str(), dstDir.c_str()) == 0) {
                    unlink(stagedTar.c_str());
                }
            } else {
                RemoveDirRecursive(tmpDir);
            }
        }
    }

    const std::string bundleLibs = "/data/storage/el1/bundle/libs/arm64";
    const std::string guestBin = sandboxFiles + "/guest_bundle/bin";
    const std::string guestGpu64 = sandboxFiles + "/guest_bundle/gpu_guest/lib64";
    const std::string guestGpu32 = sandboxFiles + "/guest_bundle/gpu_guest/lib";
    const std::string hnpBin = "/data/app/svbox.org/svbox_0.1.0/bin";

    auto pickFirst3 = [](const std::string& a, const std::string& b, const std::string& c) -> std::string {
        if (!a.empty() && FileExists(a)) return a;
        if (!b.empty() && FileExists(b)) return b;
        return c;
    };

    const std::string resolvedSvbox =
        pickFirst3(guestBin + "/svbox", hnpBin + "/svbox", svboxPath);
    const std::string binderd =
        pickFirst3(guestBin + "/svbox-binderd", hnpBin + "/svbox-binderd",
                   androidDir + "/binderd/svbox-binderd");
    const std::string propd =
        pickFirst3(guestBin + "/svbox-propd", hnpBin + "/svbox-propd",
                   androidDir + "/propd/svbox-propd");
    const std::string audioHal =
        pickFirst3(guestBin + "/audio.primary.svbox.so", hnpBin + "/audio.primary.svbox.so",
                   androidDir + "/audio_hal/audio.primary.svbox.so");
    const std::string audioHal32 =
        pickFirst3(guestBin + "/audio.primary.svbox.32.so", hnpBin + "/audio.primary.svbox.32.so",
                   androidDir + "/audio_hal/audio.primary.svbox.32.so");
    const std::string audioSvc =
        pickFirst3(guestBin + "/svbox-audio-service", hnpBin + "/svbox-audio-service",
                   androidDir + "/audio_hal/svbox-audio-service");
    const std::string cameraSvc =
        pickFirst3(guestBin + "/svbox-cameraserver", hnpBin + "/svbox-cameraserver",
                   androidDir + "/camera_stub/svbox-cameraserver");
    const std::string sensorsSvc =
        pickFirst3(guestBin + "/svbox-sensors-service", hnpBin + "/svbox-sensors-service",
                   androidDir + "/sensors_hal/svbox-sensors-service");
    const std::string hnpGpuGuest = "/data/app/svbox.org/svbox_0.1.0/gpu_guest/lib64";
    const std::string devGpuGuest = androidDir + "/gpu/build_guest/out/lib64";
    const std::string gpuGuestDir =
        FileExists(guestGpu64 + "/egl/libEGL_emulation.so")
            ? guestGpu64
            : (FileExists(hnpGpuGuest + "/egl/libEGL_emulation.so")
                   ? hnpGpuGuest
                   : (FileExists(devGpuGuest + "/egl/libEGL_emulation.so") ? devGpuGuest : ""));
    const std::string hnpGpuGuest32 = "/data/app/svbox.org/svbox_0.1.0/gpu_guest/lib";
    const std::string devGpuGuest32 = androidDir + "/gpu/build_guest32/out/lib";
    const std::string gpuGuest32Dir =
        FileExists(guestGpu32 + "/egl/libEGL_emulation.so")
            ? guestGpu32
            : (FileExists(hnpGpuGuest32 + "/egl/libEGL_emulation.so")
                   ? hnpGpuGuest32
                   : (FileExists(devGpuGuest32 + "/egl/libEGL_emulation.so") ? devGpuGuest32 : ""));
    const std::string resolvedQemuArm =
        FileExists(guestBin + "/qemu-arm")
            ? (guestBin + "/qemu-arm")
            : (FileExists(hnpBin + "/qemu-arm")
                   ? (hnpBin + "/qemu-arm")
                   : (FileExists(androidDir + "/third_party_build/qemu-arm-static")
                          ? (androidDir + "/third_party_build/qemu-arm-static")
                          : ""));
    const std::string rootfsTar = androidDir + "/rootfs14.tar";
    std::string chosenBaseImage;
    {
        std::lock_guard<std::mutex> lk(mu_);
        chosenBaseImage = baseImageId_.empty() ? "redroid14" : baseImageId_;
    }
    const std::string imgRedroid64 = sandboxFiles + "/images/redroid14/rootfs";
    const std::string imgRedroid3264 = sandboxFiles + "/images/redroid14_3264/rootfs";
    const std::string imgRedroid3264Ready = sandboxFiles + "/images/redroid14_3264/.ready";
    const std::string rootfs3264TarGz = androidDir + "/rootfs14_3264.tar.gz";
    const std::string imgAospPlay = sandboxFiles + "/images/aosp14_play/rootfs";
    const std::string sandboxRootfs = sandboxFiles + "/rootfs14";

    auto hasRootfs = [](const std::string& dir) -> bool {
        return FileExists(dir + "/system/bin/surfaceflinger") || FileExists(dir + "/system/build.prop");
    };
    auto hasUsableSandboxRootfs = [&](const std::string& dir) -> bool {
        return hasRootfs(dir) && EntryExists(dir + "/system/bin/linker64");
    };

    bool useSandboxTar = false;
    bool useSandboxTar3264 = false;
    std::string rootfs;
    if (chosenBaseImage == "redroid14_3264") {
        if (hasUsableSandboxRootfs(imgRedroid3264) && FileExists(imgRedroid3264 + "/system/bin/app_process32")) {
            rootfs = imgRedroid3264;
        } else if (FileExists(rootfs3264TarGz)) {
            useSandboxTar3264 = true;
            rootfs = imgRedroid3264;
        } else {
            return "尚未下载 Android 14 兼容版（32/64位）系统固件，请先下载或导入固件后再启动";
        }
    } else if (chosenBaseImage == "aosp14_play" && hasUsableSandboxRootfs(imgAospPlay)) {
        rootfs = imgAospPlay;
    } else {
        if (hasUsableSandboxRootfs(imgRedroid64)) {
            rootfs = imgRedroid64;
        } else if (hasUsableSandboxRootfs(sandboxRootfs)) {
            rootfs = sandboxRootfs;
        } else if (FileExists(sandboxRootfs + "/.imported_a14_v2") ||
                   FileExists(sandboxRootfs + "/.imported_a14_v1") ||
                   FileExists(rootfsTar)) {
            useSandboxTar = true;
            rootfs = sandboxRootfs;
        } else {
            return "尚未下载 Android 14 系统固件，请先下载或导入固件后再启动";
        }
    }
    (void)imgRedroid3264Ready;

    const auto tierInfo = svbox_phone::DetectExecutionTier();
    const bool useSignedHsp = (tierInfo.tier == svbox_phone::ExecutionTier::kTier1SignedHsp);
    OH_LOG_INFO(LOG_APP, "AndroidRuntime::Start tier=%{public}s temp=%{public}s svbox=%{public}s img=%{public}s rootfs=%{public}s mode=%{public}s %dx%d",
                tierInfo.id.c_str(), sandboxTempDir.c_str(), resolvedSvbox.c_str(), chosenBaseImage.c_str(), rootfs.c_str(), mode.c_str(), width, height);
    if (!useSignedHsp) {
        if (!FileExists(resolvedSvbox)) return "Missing svbox binary: " + resolvedSvbox;
        if (!FileExists(binderd)) return "Missing svbox-binderd: " + binderd;
        if (!FileExists(propd)) return "Missing svbox-propd: " + propd;
    }
    if (!useSandboxTar && !useSandboxTar3264 && !hasRootfs(rootfs)) {
        return "Missing Android 14 rootfs at: " + rootfs;
    }

    sandboxFiles_ = sandboxFiles;
    std::string activeSubdir;
    std::string instTag;
    int32_t instSlot = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        activeSubdir = dataSubdir_.empty() ? "userdata14" : dataSubdir_;
        if (instanceTag_.empty()) instanceTag_ = SanitizeInstanceTag(activeInstanceId_);
        instTag = instanceTag_;
        instSlot = ComputeInstanceSlot(activeInstanceId_);
    }
    runBase_ = sandboxTempDir + "/svbox-inst-" + instTag;
    dataBase_ = sandboxFiles + "/" + activeSubdir;
    rootUpper_ = runBase_ + "/root_upper";
    injectLayer_ = runBase_ + "/inject_layer";
    sharedAppsLayerDir_ = (useSharedApps_.load() && SharedAppPool::HasSharedApps(sandboxFiles))
        ? SharedAppPool::LayerRoot(sandboxFiles) : "";
    adbPort_.store(ProbeFreeTcpPort(adbPort_.load()));
    shareHostDir_ = ResolveWritableShareDir(sandboxFiles);
    signedPayloadPath_.clear();
    signedHspLibsDir_.clear();
    signedManifestSrc_.clear();
    signedRoFileMapPath_.clear();
    if (useSignedHsp) {
        const auto hsp = svbox_phone::GetSignedHspPaths();
        svboxPath_ = hsp.loaderPath;
        signedPayloadPath_ = hsp.payloadPath;
        signedHspLibsDir_ = hsp.hspLibsDir;
        signedManifestSrc_ = sandboxFiles + "/signed_elf_manifest.tsv";
    } else {
        svboxPath_ = resolvedSvbox;
    }
    qemuArmPath_ = resolvedQemuArm;
    arm32BinfmtFlags_ = "H0";
    arm32UsesCompat32_ = false;
    {
        std::string transMode;
        {
            std::lock_guard<std::mutex> lk(mu_);
            transMode = arm32TranslatorMode_;
            activeArm32Translator_ = "qemu";
        }
        if (transMode != "qemu") {
            auto isValidAarch64Elf = [](const std::string& p) -> bool {
                int fd = open(p.c_str(), O_RDONLY);
                if (fd < 0) return false;
                unsigned char hdr[20] = {};
                ssize_t n = read(fd, hdr, sizeof(hdr));
                close(fd);
                return n == 20 && hdr[0] == 0x7f && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F' &&
                       hdr[4] == 2 && hdr[5] == 1 && hdr[18] == 0xb7 && hdr[19] == 0x00;
            };
            const std::string transDir = sandboxFiles + "/translators";
            static const char* kCompat32Names[] = { "tango_translator", "ubt_a32a64" };
            for (const char* name : kCompat32Names) {
                const std::string staged = transDir + "/" + name;
                const std::string sharedSrc = shareHostDir_ + "/" + name;
                if (FileExists(sharedSrc) && isValidAarch64Elf(sharedSrc)) {
                    struct stat stSrc{}, stDst{};
                    bool needCopy = !FileExists(staged) ||
                                    (stat(sharedSrc.c_str(), &stSrc) == 0 &&
                                     (stat(staged.c_str(), &stDst) != 0 ||
                                      stSrc.st_size != stDst.st_size ||
                                      stSrc.st_mtime > stDst.st_mtime));
                    if (needCopy) {
                        MkdirP(transDir);
                        if (CopyRegularFile(sharedSrc, staged)) {
                            chmod(staged.c_str(), 0755);
                        }
                    }
                }
                if (FileExists(staged) && isValidAarch64Elf(staged)) {
                    qemuArmPath_ = staged;
                    arm32BinfmtFlags_ = "HPO";
                    arm32UsesCompat32_ = true;
                    std::lock_guard<std::mutex> lk(mu_);
                    activeArm32Translator_ = (std::string(name) == "ubt_a32a64") ? "exagear" : "tango";
                    break;
                }
            }
        }
    }
    audioHalPath_ = FileExists(audioHal) ? audioHal : "";
    audioHal32Path_ = FileExists(audioHal32) ? audioHal32 : "";
    audioSvcPath_ = FileExists(audioSvc) ? audioSvc : "";
    cameraSvcPath_ = FileExists(cameraSvc) ? cameraSvc : "";
    sensorsSvcPath_ = FileExists(sensorsSvc) ? sensorsSvc : "";
    gpuGuestDir_ = gpuGuestDir;
    gpuGuest32Dir_ = gpuGuest32Dir;
    androidDir_ = androidDir;
    rootfs_ = rootfs;
    has32Bit_ = (!useSignedHsp &&
                 (useSandboxTar3264 || (!useSandboxTar && FileExists(rootfs + "/system/bin/app_process32"))) &&
                 !qemuArmPath_.empty());
    OH_LOG_INFO(LOG_APP, "AndroidRuntime::Start 32-bit support=%{public}d qemu=%{public}s gpu32=%{public}s",
                has32Bit_ ? 1 : 0, qemuArmPath_.c_str(), gpuGuest32Dir_.c_str());
    gmsLayerDir_.clear();
    if (FileExists(sandboxFiles + "/gms_layer14/system/priv-app/GmsCore/GmsCore.apk")) {
        gmsLayerDir_ = sandboxFiles + "/gms_layer14";
    } else if (FileExists(androidDir + "/gms_layer14/system/priv-app/GmsCore/GmsCore.apk")) {
        gmsLayerDir_ = androidDir + "/gms_layer14";
    }
    microgLayerDir_.clear();
    if (FileExists(sandboxFiles + "/microg_layer14/system/priv-app/GmsCore/GmsCore.apk")) {
        microgLayerDir_ = sandboxFiles + "/microg_layer14";
    } else if (FileExists(androidDir + "/microg_layer14/system/priv-app/GmsCore/GmsCore.apk")) {
        microgLayerDir_ = androidDir + "/microg_layer14";
    }
    displayW_.store(width);
    displayH_.store(height);

    // Resolve active cpuset/nice/sched, GPU mode, and syscall interception mode
    std::string chosenGpu;
    {
        std::lock_guard<std::mutex> lk(mu_);
        activeCpuset_ = SchedQos::ResolveCpuset(
            profile_, customCpuset_,
            static_cast<int32_t>(targetCpuCores_.load()),
            &activeNice_, &activeSched_, instSlot);
        activeGpuMode_ = gpuMode_;
        activeSyscallMode_ = syscallMode_;
        chosenGpu = activeGpuMode_;
    }

    // Reap any leftover orphan container processes from dead instances only,
    // then arm this instance's kernel pipe-EOF orphan reaper BEFORE spawning anything.
    ReapOrphans(sandboxFiles);
    StartOrphanReaper(sandboxFiles + "/active_pgids_" + instTag + ".txt");

    paused_.store(false);
    stopRequestedByCtrl_.store(false);
    zygotePid_.store(-1);
    zygote32Pid_.store(-1);
    running_.store(true);
    SetStatus("Booting Android 14 (" + mode + " · " + chosenGpu + " · " +
              std::to_string(width) + "x" + std::to_string(height) + "@" +
              std::to_string(refreshRate_.load()) + "Hz)...");
    StartHostCtrlServer();
    bootThread_ = std::thread(&AndroidRuntime::BootWorker, this, mode, width, height);
    return StatusText();
}

void AndroidRuntime::DnsProxyLoop(int listenFd) {
    SchedQos::SetCurrentThreadQoS(SchedQos::Level::Utility, "dns-proxy");
    if (listenFd < 0) return;

    auto sendAll = [](int fd, const void* p, size_t n) -> bool {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        while (n > 0) {
            ssize_t w = send(fd, b, n, MSG_NOSIGNAL);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                return false;
            }
            b += w;
            n -= static_cast<size_t>(w);
        }
        return true;
    };

    auto recvAll = [](int fd, void* p, size_t n) -> bool {
        uint8_t* b = static_cast<uint8_t*>(p);
        while (n > 0) {
            ssize_t r = recv(fd, b, n, 0);
            if (r <= 0) {
                if (r < 0 && errno == EINTR) continue;
                return false;
            }
            b += r;
            n -= static_cast<size_t>(r);
        }
        return true;
    };

    // Map svbox-net shared state (read-only) so we can detect active TUN routes
    // and check UID bypass rules without per-query IPC overhead.
    std::mutex stateMu;
    std::atomic<int> activeWorkers{0};
    const sv_net_state* netState = nullptr;
    size_t netStateSize = 0;
    auto ensureNetState = [&]() -> const sv_net_state* {
        std::lock_guard<std::mutex> lk(stateMu);
        if (netState || netSockPath_.empty()) return netState;
        int nfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (nfd < 0) return nullptr;
        struct sockaddr_un sa = {};
        sa.sun_family = AF_UNIX;
        std::strncpy(sa.sun_path, netSockPath_.c_str(), sizeof(sa.sun_path) - 1);
        if (connect(nfd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) < 0) {
            close(nfd);
            return nullptr;
        }
        struct vdev_hdr req = {};
        req.magic = VDEV_PROTO_MAGIC;
        req.op = NET_OP_GET_STATE;
        if (!sendAll(nfd, &req, sizeof(req))) { close(nfd); return nullptr; }
        struct vdev_hdr rep = {};
        struct iovec iov = { &rep, sizeof(rep) };
        union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int) * 2)]; } cbuf = {};
        struct msghdr msg = {};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf.data;
        msg.msg_controllen = sizeof(cbuf.data);
        ssize_t rn = recvmsg(nfd, &msg, MSG_CMSG_CLOEXEC);
        close(nfd);
        int mfd = -1;
        if (rn == static_cast<ssize_t>(sizeof(rep)) && rep.magic == VDEV_PROTO_MAGIC && rep.status == 0) {
            for (struct cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
                if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
                    c->cmsg_len >= CMSG_LEN(sizeof(int))) {
                    std::memcpy(&mfd, CMSG_DATA(c), sizeof(int));
                    break;
                }
            }
        }
        if (mfd >= 0) {
            size_t sz = rep.arg0 >= sizeof(sv_net_state) ? static_cast<size_t>(rep.arg0) : sizeof(sv_net_state);
            void* p = mmap(nullptr, sz, PROT_READ, MAP_SHARED, mfd, 0);
            close(mfd);
            if (p != MAP_FAILED) {
                const auto* st = static_cast<const sv_net_state*>(p);
                if (st->magic == SV_NET_STATE_MAGIC && st->version == SV_NET_STATE_VERSION) {
                    netState = st;
                    netStateSize = sz;
                } else {
                    munmap(p, sz);
                }
            }
        }
        return netState;
    };

    auto callerRoutedToTun = [&](int clientFd, const sv_net_state* st) -> bool {
        if (!st || !st->tun_active) return false;
        if (st->uid_mode == 0) return true;
        struct ucred uc = {};
        socklen_t ulen = sizeof(uc);
        if (getsockopt(clientFd, SOL_SOCKET, SO_PEERCRED, &uc, &ulen) != 0 || uc.pid <= 0)
            return true;
        uint32_t fakeUid = 0;
        std::string ppath = runBase_ + "/tmpfs/.pid_ids/" + std::to_string(uc.pid);
        int pfd = open(ppath.c_str(), O_RDONLY | O_CLOEXEC);
        if (pfd >= 0) {
            uint32_t ids[8] = {};
            if (read(pfd, ids, sizeof(ids)) == static_cast<ssize_t>(sizeof(ids))) {
                fakeUid = ids[1]; // effective fake UID
            }
            close(pfd);
        }
        uint32_t cnt = st->uid_rule_count > SV_NET_MAX_UID_RULES ? SV_NET_MAX_UID_RULES : st->uid_rule_count;
        bool matched = false;
        for (uint32_t i = 0; i < cnt; ++i) {
            if (fakeUid >= st->uid_ranges[i].start && fakeUid <= st->uid_ranges[i].stop) {
                matched = true;
                break;
            }
        }
        return (st->uid_mode == 1) ? matched : !matched;
    };

    auto queryRawDnsOverTun = [&](const uint8_t* wire, size_t wlen, std::vector<uint8_t>& ansOut) -> bool {
        if (netSockPath_.empty() || !wire || wlen < 12 || wlen > 4096) return false;
        int nfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (nfd < 0) return false;
        struct timeval tv = { 3, 0 };
        setsockopt(nfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(nfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        struct sockaddr_un sa = {};
        sa.sun_family = AF_UNIX;
        std::strncpy(sa.sun_path, netSockPath_.c_str(), sizeof(sa.sun_path) - 1);
        if (connect(nfd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) < 0) {
            close(nfd);
            return false;
        }
        struct sv_net_dns_query_req qreq = {};
        qreq.server_v4 = 0; // use svbox-net configured TUN DNS or 8.8.8.8
        qreq.port = 53;
        qreq.timeout_ms = 2500;
        struct vdev_hdr hdr = {};
        hdr.magic = VDEV_PROTO_MAGIC;
        hdr.op = NET_OP_DNS_QUERY;
        hdr.payload_len = static_cast<uint32_t>(sizeof(qreq) + wlen);
        bool ok = sendAll(nfd, &hdr, sizeof(hdr)) &&
                  sendAll(nfd, &qreq, sizeof(qreq)) &&
                  sendAll(nfd, wire, wlen);
        struct vdev_hdr rep = {};
        if (ok && recvAll(nfd, &rep, sizeof(rep)) &&
            rep.magic == VDEV_PROTO_MAGIC && rep.status == 0 &&
            rep.payload_len >= 12 && rep.payload_len <= 4096) {
            ansOut.resize(rep.payload_len);
            ok = recvAll(nfd, ansOut.data(), ansOut.size());
        } else {
            ok = false;
        }
        close(nfd);
        return ok;
    };

    auto queryRawDnsDirectUdp = [&](const uint8_t* wire, size_t wlen, std::vector<uint8_t>& ansOut) -> bool {
        if (!wire || wlen < 12 || wlen > 4096) return false;
        const char* servers[] = { "223.5.5.5", "8.8.8.8" };
        for (const char* srv : servers) {
            int ufd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (ufd < 0) continue;
            struct timeval tv = { 2, 0 };
            setsockopt(ufd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            struct sockaddr_in sin = {};
            sin.sin_family = AF_INET;
            sin.sin_port = htons(53);
            inet_pton(AF_INET, srv, &sin.sin_addr);
            if (sendto(ufd, wire, wlen, 0, reinterpret_cast<struct sockaddr*>(&sin), sizeof(sin)) == static_cast<ssize_t>(wlen)) {
                uint8_t rbuf[4096];
                ssize_t r = recv(ufd, rbuf, sizeof(rbuf), 0);
                if (r >= 12) {
                    ansOut.assign(rbuf, rbuf + r);
                    close(ufd);
                    return true;
                }
            }
            close(ufd);
        }
        return false;
    };

    auto queryDnsOverTun = [&](const std::string& host, std::vector<uint32_t>& ipsOut) -> bool {
        if (netSockPath_.empty() || host.empty() || host.size() > 250) return false;
        static std::atomic<uint16_t> sTxId{0x1000};
        uint16_t txid = sTxId.fetch_add(1);
        std::vector<uint8_t> q;
        q.reserve(64 + host.size());
        q.push_back(static_cast<uint8_t>(txid >> 8));
        q.push_back(static_cast<uint8_t>(txid & 0xff));
        q.push_back(0x01); q.push_back(0x00); // RD=1
        q.push_back(0x00); q.push_back(0x01); // QDCOUNT=1
        q.push_back(0x00); q.push_back(0x00);
        q.push_back(0x00); q.push_back(0x00);
        q.push_back(0x00); q.push_back(0x00);
        size_t pos = 0;
        while (pos < host.size()) {
            size_t dot = host.find('.', pos);
            if (dot == std::string::npos) dot = host.size();
            size_t llen = dot - pos;
            if (llen == 0 || llen > 63) return false;
            q.push_back(static_cast<uint8_t>(llen));
            q.insert(q.end(), host.begin() + static_cast<ptrdiff_t>(pos),
                     host.begin() + static_cast<ptrdiff_t>(dot));
            pos = dot + 1;
        }
        q.push_back(0x00);
        q.push_back(0x00); q.push_back(0x01); // QTYPE=A
        q.push_back(0x00); q.push_back(0x01); // QCLASS=IN

        std::vector<uint8_t> ans;
        if (!queryRawDnsOverTun(q.data(), q.size(), ans)) return false;

        auto skipName = [&](size_t off) -> size_t {
            int hops = 0;
            while (off < ans.size() && hops++ < 64) {
                uint8_t b = ans[off];
                if (b == 0) return off + 1;
                if ((b & 0xc0u) == 0xc0u) return off + 2;
                off += 1u + b;
            }
            return ans.size() + 1;
        };
        uint16_t qdc = static_cast<uint16_t>((ans[4] << 8) | ans[5]);
        uint16_t anc = static_cast<uint16_t>((ans[6] << 8) | ans[7]);
        size_t off = 12;
        for (uint16_t i = 0; i < qdc; ++i) {
            off = skipName(off);
            if (off + 4 > ans.size()) return false;
            off += 4;
        }
        for (uint16_t i = 0; i < anc; ++i) {
            off = skipName(off);
            if (off + 10 > ans.size()) break;
            uint16_t rtype = static_cast<uint16_t>((ans[off] << 8) | ans[off + 1]);
            uint16_t rdlen = static_cast<uint16_t>((ans[off + 8] << 8) | ans[off + 9]);
            off += 10;
            if (off + rdlen > ans.size()) break;
            if (rtype == 1 && rdlen == 4) {
                uint32_t ip4 = 0;
                std::memcpy(&ip4, ans.data() + off, 4);
                ipsOut.push_back(ip4);
            }
            off += rdlen;
        }
        return !ipsOut.empty();
    };

    auto handleClient = [&](int cfd) {
        char reqBuf[1024] = {};
        ssize_t rn = recv(cfd, reqBuf, sizeof(reqBuf) - 1, 0);
        if (rn > 0) {
            reqBuf[rn] = '\0';
            std::istringstream iss(reqBuf);
            std::string cmd;
            iss >> cmd;
            if (cmd == "getaddrinfo") {
                std::string host, serv;
                int hFlags = -1, hFam = -1, hSock = -1, hProto = -1;
                iss >> host >> serv >> hFlags >> hFam >> hSock >> hProto;
                if (hFlags < 0) hFlags = 0;
                if (hFam < 0) hFam = 0;
                if (hSock < 0) hSock = 0;
                if (hProto < 0) hProto = 0;
                const char* node = (host.empty() || host == "^") ? nullptr : host.c_str();
                const char* service = (serv.empty() || serv == "^") ? nullptr : serv.c_str();

                // Check if this lookup should go through the active container TUN DNS
                // (enabling FakeIP & domain routing while preventing loops for VPN apps).
                bool isNumeric = false;
                if (node) {
                    struct in_addr a4;
                    struct in6_addr a6;
                    isNumeric = (inet_pton(AF_INET, node, &a4) == 1 || inet_pton(AF_INET6, node, &a6) == 1);
                }
                const sv_net_state* nst = ensureNetState();
                std::vector<uint32_t> tunIps;
                if (node && !isNumeric && hFam != AF_INET6 &&
                    callerRoutedToTun(cfd, nst) && queryDnsOverTun(host, tunIps)) {
                    uint16_t portBe = 0;
                    if (service) {
                        struct addrinfo ph = {}, *pr = nullptr;
                        ph.ai_family = AF_INET;
                        ph.ai_socktype = hSock;
                        ph.ai_protocol = hProto;
                        if (getaddrinfo("127.0.0.1", service, &ph, &pr) == 0 && pr) {
                            portBe = reinterpret_cast<const struct sockaddr_in*>(pr->ai_addr)->sin_port;
                            freeaddrinfo(pr);
                        }
                    }
                    int outSock = hSock ? hSock : SOCK_STREAM;
                    int outProto = hProto ? hProto : (outSock == SOCK_DGRAM ? IPPROTO_UDP : IPPROTO_TCP);
                    const char okHdr[4] = "222";
                    sendAll(cfd, okHdr, 4);
                    for (uint32_t ip4 : tunIps) {
                        struct sockaddr_in sin = {};
                        sin.sin_family = AF_INET;
                        sin.sin_port = portBe;
                        sin.sin_addr.s_addr = ip4;
                        uint32_t rec[5] = {
                            htonl(0),
                            htonl(AF_INET),
                            htonl(static_cast<uint32_t>(outSock)),
                            htonl(static_cast<uint32_t>(outProto)),
                            htonl(static_cast<uint32_t>(sizeof(sin))),
                        };
                        uint32_t mark = htonl(1);
                        uint32_t clen = 0;
                        sendAll(cfd, &mark, 4);
                        sendAll(cfd, rec, sizeof(rec));
                        sendAll(cfd, &sin, sizeof(sin));
                        sendAll(cfd, &clen, 4);
                    }
                    uint32_t endMark = 0;
                    sendAll(cfd, &endMark, 4);
                    close(cfd);
                    return;
                }

                // Translate Android Bionic AI_* flags to HarmonyOS musl AI_* flags
                // (Bionic AI_NUMERICSERV=0x08 vs musl 0x400; Bionic AI_ADDRCONFIG=0x400 vs musl 0x20).
                int muslFlags = 0;
                if (hFlags & 0x01) muslFlags |= AI_PASSIVE;
                if (hFlags & 0x02) muslFlags |= AI_CANONNAME;
                if (hFlags & 0x04) muslFlags |= AI_NUMERICHOST;
                if (hFlags & 0x08) muslFlags |= AI_NUMERICSERV;

                struct addrinfo hints = {};
                hints.ai_flags = muslFlags;
                hints.ai_family = hFam;
                hints.ai_socktype = hSock;
                hints.ai_protocol = hProto;
                struct addrinfo* res = nullptr;
                int gai = getaddrinfo(node, service, &hints, &res);
                if (gai == 0 && res) {
                    const char okHdr[4] = "222";
                    sendAll(cfd, okHdr, 4); // exact 4 bytes: "222\0"
                    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
                        uint32_t rec[5] = {
                            htonl(0u),
                            htonl(static_cast<uint32_t>(ai->ai_family)),
                            htonl(static_cast<uint32_t>(ai->ai_socktype)),
                            htonl(static_cast<uint32_t>(ai->ai_protocol)),
                            htonl(static_cast<uint32_t>(ai->ai_addrlen)),
                        };
                        uint32_t mark = htonl(1);
                        sendAll(cfd, &mark, 4);
                        sendAll(cfd, rec, sizeof(rec));
                        if (ai->ai_addrlen > 0 && ai->ai_addr) {
                            sendAll(cfd, ai->ai_addr, ai->ai_addrlen);
                        }
                        uint32_t clen = ai->ai_canonname ? static_cast<uint32_t>(std::strlen(ai->ai_canonname) + 1) : 0u;
                        uint32_t nclen = htonl(clen);
                        sendAll(cfd, &nclen, 4);
                        if (clen > 0) sendAll(cfd, ai->ai_canonname, clen);
                    }
                    uint32_t endMark = 0;
                    sendAll(cfd, &endMark, 4);
                    freeaddrinfo(res);
                } else {
                    const char errHdr[4] = "401";
                    uint32_t errCode = htonl(7u);
                    sendAll(cfd, errHdr, 4);
                    sendAll(cfd, &errCode, 4);
                }
            } else if (cmd == "resnsend") {
                uint32_t netId = 0, flags = 0;
                std::string b64;
                iss >> netId >> flags >> b64;
                auto b64Dec = [](const std::string& in) -> std::vector<uint8_t> {
                    static const int8_t T[128] = {
                        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
                        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
                        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
                        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
                        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
                        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1
                    };
                    std::vector<uint8_t> out;
                    uint32_t val = 0;
                    int valb = -8;
                    for (unsigned char c : in) {
                        if (c == '=') break;
                        if (c >= 128 || T[c] < 0) continue;
                        val = (val << 6) | static_cast<uint32_t>(T[c]);
                        valb += 6;
                        if (valb >= 0) {
                            out.push_back(static_cast<uint8_t>((val >> valb) & 0xffu));
                            valb -= 8;
                        }
                    }
                    return out;
                };
                std::vector<uint8_t> qwire = b64Dec(b64);
                std::vector<uint8_t> awire;
                const sv_net_state* nst = ensureNetState();
                bool ok = false;
                if (callerRoutedToTun(cfd, nst)) {
                    ok = queryRawDnsOverTun(qwire.data(), qwire.size(), awire);
                }
                if (!ok) {
                    ok = queryRawDnsDirectUdp(qwire.data(), qwire.size(), awire);
                }
                if (ok && awire.size() >= 12) {
                    uint32_t rcodeBe = htonl(static_cast<uint32_t>(awire[3] & 0x0fu));
                    uint32_t lenBe = htonl(static_cast<uint32_t>(awire.size()));
                    sendAll(cfd, &rcodeBe, 4);
                    sendAll(cfd, &lenBe, 4);
                    sendAll(cfd, awire.data(), awire.size());
                } else {
                    int32_t errBe = static_cast<int32_t>(htonl(static_cast<uint32_t>(-ETIMEDOUT)));
                    sendAll(cfd, &errBe, 4);
                }
            } else if (cmd == "gethostbyname") {
                uint32_t netId = 0;
                std::string host;
                int af = AF_INET;
                iss >> netId >> host >> af;
                (void)netId;
                std::vector<std::vector<uint8_t>> addrs;
                const uint32_t addrLen = (af == AF_INET6) ? 16u : 4u;
                if (!host.empty() && host != "^" && (af == AF_INET || af == AF_INET6)) {
                    uint8_t numBuf[16] = {};
                    if (inet_pton(af, host.c_str(), numBuf) == 1) {
                        addrs.emplace_back(numBuf, numBuf + addrLen);
                    } else {
                        const sv_net_state* nst = ensureNetState();
                        std::vector<uint32_t> tunIps;
                        if (af == AF_INET && callerRoutedToTun(cfd, nst) && queryDnsOverTun(host, tunIps)) {
                            for (uint32_t ip4 : tunIps) {
                                uint8_t b[4];
                                std::memcpy(b, &ip4, 4);
                                addrs.emplace_back(b, b + 4);
                            }
                        } else {
                            struct addrinfo hints = {};
                            hints.ai_family = af;
                            hints.ai_socktype = SOCK_STREAM;
                            struct addrinfo* res = nullptr;
                            if (getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res) {
                                for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
                                    const uint8_t* ptr = nullptr;
                                    if (af == AF_INET && ai->ai_family == AF_INET && ai->ai_addrlen >= sizeof(struct sockaddr_in)) {
                                        ptr = reinterpret_cast<const uint8_t*>(&reinterpret_cast<const struct sockaddr_in*>(ai->ai_addr)->sin_addr);
                                    } else if (af == AF_INET6 && ai->ai_family == AF_INET6 && ai->ai_addrlen >= sizeof(struct sockaddr_in6)) {
                                        ptr = reinterpret_cast<const uint8_t*>(&reinterpret_cast<const struct sockaddr_in6*>(ai->ai_addr)->sin6_addr);
                                    }
                                    if (ptr) {
                                        std::vector<uint8_t> a(ptr, ptr + addrLen);
                                        bool dup = false;
                                        for (const auto& ex : addrs) {
                                            if (ex == a) { dup = true; break; }
                                        }
                                        if (!dup) addrs.push_back(std::move(a));
                                    }
                                }
                                freeaddrinfo(res);
                            }
                        }
                    }
                }
                if (!addrs.empty()) {
                    const char okHdr[4] = "222";
                    uint32_t nameLen = static_cast<uint32_t>(host.size() + 1);
                    uint32_t nNameLen = htonl(nameLen);
                    uint32_t zero = 0;
                    uint32_t nAf = htonl(static_cast<uint32_t>(af));
                    uint32_t nAlen = htonl(addrLen);
                    sendAll(cfd, okHdr, 4);
                    sendAll(cfd, &nNameLen, 4);
                    sendAll(cfd, host.c_str(), nameLen);
                    sendAll(cfd, &zero, 4); // 0 aliases
                    sendAll(cfd, &nAf, 4);
                    sendAll(cfd, &nAlen, 4);
                    for (const auto& a : addrs) {
                        sendAll(cfd, &nAlen, 4);
                        sendAll(cfd, a.data(), a.size());
                    }
                    sendAll(cfd, &zero, 4); // end of addresses
                } else {
                    const char errHdr[4] = "401";
                    uint32_t errCode = htonl(1u);
                    sendAll(cfd, errHdr, 4);
                    sendAll(cfd, &errCode, 4);
                }
            } else if (cmd == "getdnsnetid") {
                const char okHdr[4] = "222";
                uint32_t nidBe = htonl(100u);
                sendAll(cfd, okHdr, 4);
                sendAll(cfd, &nidBe, 4);
            } else {
                const char errHdr[4] = "401";
                uint32_t errCode = htonl(7u);
                sendAll(cfd, errHdr, 4);
                sendAll(cfd, &errCode, 4);
            }
        }
        close(cfd);
    };

    while (running_.load()) {
        struct pollfd pfd = { listenFd, POLLIN, 0 };
        if (poll(&pfd, 1, 150) <= 0) continue;
        int cfd = accept4(listenFd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) continue;
        if (activeWorkers.load() < 32) {
            activeWorkers.fetch_add(1);
            std::thread([&, cfd]() {
                handleClient(cfd);
                activeWorkers.fetch_sub(1);
            }).detach();
        } else {
            handleClient(cfd);
        }
    }
    for (int i = 0; i < 300 && activeWorkers.load() > 0; ++i) {
        usleep(10000);
    }
    if (netState && netStateSize > 0) {
        munmap(const_cast<sv_net_state*>(netState), netStateSize);
    }
}

void AndroidRuntime::LmkdLoop(std::string sockPath) {
    SchedQos::SetCurrentThreadQoS(SchedQos::Level::Background, "lmkd");
    unlink(sockPath.c_str());
    int srv = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (srv < 0) return;
    struct sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    std::strncpy(sa.sun_path, sockPath.c_str(), sizeof(sa.sun_path) - 1);
    if (bind(srv, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) < 0 || listen(srv, 8) < 0) {
        close(srv);
        return;
    }
    chmod(sockPath.c_str(), 0666);

    std::vector<int> clients;
    while (running_.load()) {
        std::vector<struct pollfd> pfds;
        pfds.push_back({ srv, POLLIN, 0 });
        for (int c : clients) {
            pfds.push_back({ c, POLLIN, 0 });
        }
        int r = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 100);
        if (r <= 0) continue;
        const size_t polledClients = clients.size();
        for (size_t i = polledClients; i > 0; --i) {
            const short rev = pfds[i].revents;
            if (rev & (POLLHUP | POLLERR | POLLNVAL)) {
                close(clients[i - 1]);
                clients.erase(clients.begin() + static_cast<ptrdiff_t>(i - 1));
                continue;
            }
            if (rev & POLLIN) {
                char sink[256];
                errno = 0;
                ssize_t n = recv(clients[i - 1], sink, sizeof(sink), MSG_DONTWAIT);
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    close(clients[i - 1]);
                    clients.erase(clients.begin() + static_cast<ptrdiff_t>(i - 1));
                }
            }
        }
        if (pfds[0].revents & POLLIN) {
            int c = accept4(srv, nullptr, nullptr, SOCK_CLOEXEC);
            if (c >= 0) clients.push_back(c);
        }
    }
    for (int c : clients) close(c);
    close(srv);
}

void AndroidRuntime::LogdwLoop(std::string sockPath, std::string outPath) {
    SchedQos::SetCurrentThreadQoS(SchedQos::Level::Background, "logdw");
    unlink(sockPath.c_str());
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    struct sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    std::strncpy(sa.sun_path, sockPath.c_str(), sizeof(sa.sun_path) - 1);
    if (bind(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) < 0) {
        close(fd);
        return;
    }
    chmod(sockPath.c_str(), 0666);

    std::ofstream out(outPath, std::ios::out | std::ios::trunc);
    char buf[4096];
    const char prios[] = "??VDIWEF";
    while (running_.load()) {
        struct pollfd pfd = { fd, POLLIN, 0 };
        if (poll(&pfd, 1, 150) <= 0) continue;
        ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
        if (n < 13) continue;
        uint8_t logId = static_cast<uint8_t>(buf[0]);
        if (logId == 2) continue; // binary events
        uint16_t tid = 0;
        std::memcpy(&tid, buf + 1, 2);
        uint8_t prio = static_cast<uint8_t>(buf[11]);
        char pc = (prio < 8) ? prios[prio] : '?';
        buf[n] = '\0';
        const char* tag = buf + 12;
        size_t tagLen = strnlen(tag, static_cast<size_t>(n - 12));
        const char* msg = (12 + tagLen + 1 < static_cast<size_t>(n)) ? (tag + tagLen + 1) : "";
        size_t msgLen = strnlen(msg, static_cast<size_t>(n) - (12 + tagLen + 1));
        while (msgLen > 0 && (msg[msgLen - 1] == '\n' || msg[msgLen - 1] == '\r')) --msgLen;
        if (out) {
            out << "[" << pc << "/" << std::string(tag, tagLen) << "(" << tid << ")] "
                << std::string(msg, msgLen) << "\n";
            out.flush();
        }
        if (prio >= 6 && tagLen > 0) {
            if (svbox_phone::ShouldUseSignedHspNative() ||
                (tagLen == 4 && std::memcmp(tag, "artd", 4) == 0) ||
                (tagLen == 4 && std::memcmp(tag, "libc", 4) == 0) ||
                (tagLen == 6 && std::memcmp(tag, "linker", 6) == 0) ||
                (tagLen >= 7 && std::memcmp(tag, "dex2oat", 7) == 0) ||
                (tagLen == 10 && std::memcmp(tag, "ArtService", 10) == 0) ||
                (tagLen == 8 && std::memcmp(tag, "art_exec", 8) == 0) ||
                (tagLen == 7 && std::memcmp(tag, "profman", 7) == 0) ||
                (tagLen == 6 && std::memcmp(tag, "Zygote", 6) == 0) ||
                (tagLen == 14 && std::memcmp(tag, "AndroidRuntime", 14) == 0) ||
                (tagLen == 12 && std::memcmp(tag, "SystemServer", 12) == 0) ||
                (tagLen == 14 && std::memcmp(tag, "SurfaceFlinger", 14) == 0) ||
                (tagLen == 20 && std::memcmp(tag, "SystemServiceManager", 20) == 0) ||
                (tagLen == 15 && std::memcmp(tag, "ActivityManager", 15) == 0)) {
                std::string tStr(tag, tagLen);
                std::string mStr(msg, std::min<size_t>(msgLen, 480));
                OH_LOG_WARN(LOG_APP, "[logcat %{public}c/%{public}s(%{public}u)] %{public}s",
                            pc, tStr.c_str(), static_cast<unsigned>(tid), mStr.c_str());

                // Auto-recover when Android ActivityManager cancels a launch because a dying
                // ProcessRecord refused to die (otherwise SplashScreenStartingWindow stays frozen
                // on the app's logo forever until the user manually force-stops the package).
                if (tagLen == 15 && std::memcmp(tag, "ActivityManager", 15) == 0 &&
                    mStr.find("refused to die while trying to launch") != std::string::npos) {
                    size_t prPos = mStr.find("ProcessRecord{");
                    size_t spPos = (prPos != std::string::npos) ? mStr.find(' ', prPos + 14) : std::string::npos;
                    size_t colPos = (spPos != std::string::npos) ? mStr.find(':', spPos + 1) : std::string::npos;
                    size_t slPos = (colPos != std::string::npos) ? mStr.find('/', colPos + 1) : std::string::npos;
                    if (spPos != std::string::npos && colPos != std::string::npos &&
                        slPos != std::string::npos && colPos > spPos + 1 && slPos > colPos + 1) {
                        int stalePid = std::atoi(mStr.substr(spPos + 1, colPos - spPos - 1).c_str());
                        if (stalePid <= 1) {
                            size_t brPos = mStr.find("} ", slPos);
                            if (brPos != std::string::npos) {
                                stalePid = std::atoi(mStr.c_str() + brPos + 2);
                            }
                        }
                        std::string procName = mStr.substr(colPos + 1, slPos - colPos - 1);
                        size_t subPos = procName.find(':');
                        std::string pkg = (subPos != std::string::npos) ? procName.substr(0, subPos) : procName;
                        bool pkgValid = !pkg.empty() && pkg.size() <= 160;
                        for (char c : pkg) {
                            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                  (c >= '0' && c <= '9') || c == '.' || c == '_')) {
                                pkgValid = false;
                                break;
                            }
                        }
                        if (pkgValid) {
                            static std::mutex sRecoverMu;
                            static std::unordered_map<std::string, std::chrono::steady_clock::time_point> sLastRecover;
                            const auto nowTp = std::chrono::steady_clock::now();
                            bool shouldRecover = false;
                            {
                                std::lock_guard<std::mutex> lk(sRecoverMu);
                                auto it = sLastRecover.find(pkg);
                                if (it == sLastRecover.end() ||
                                    std::chrono::duration_cast<std::chrono::milliseconds>(nowTp - it->second).count() >= 4000) {
                                    sLastRecover[pkg] = nowTp;
                                    shouldRecover = true;
                                }
                            }
                            if (shouldRecover) {
                                const bool isActivityLaunch =
                                    (mStr.find("activity") != std::string::npos) ||
                                    (mStr.find("Activity") != std::string::npos);
                                OH_LOG_WARN(LOG_APP,
                                            "Auto-recovering wedged process pid=%{public}d pkg=%{public}s after AM refused-to-die",
                                            stalePid, pkg.c_str());
                                std::thread([this, stalePid, pkg, isActivityLaunch]() {
                                    if (!running_.load()) return;
                                    std::string sh;
                                    if (stalePid > 1) {
                                        sh += "kill -9 " + std::to_string(stalePid) + " 2>/dev/null || true; ";
                                    }
                                    sh += "am force-stop " + pkg + " 2>/dev/null || true";
                                    (void)RunGuestCmd(sh, "");
                                    if (!SleepCancelableMs(250) || !running_.load()) return;
                                    int32_t slot = FindDisplaySlotForPkg(pkg);
                                    if (slot >= 1) {
                                        std::string rep = WmRpc("LAUNCH_APP " + std::to_string(slot) + " " + pkg, 8000);
                                        OH_LOG_WARN(LOG_APP, "Auto-relaunch pkg=%{public}s on slot=%{public}d -> %{public}s",
                                                    pkg.c_str(), slot, rep.c_str());
                                    } else if (isActivityLaunch) {
                                        std::string rep = WmRpc("LAUNCH_APP 0 " + pkg, 8000);
                                        OH_LOG_WARN(LOG_APP, "Auto-relaunch pkg=%{public}s on display0 -> %{public}s",
                                                    pkg.c_str(), rep.c_str());
                                    }
                                }).detach();
                            }
                        }
                    }
                }
            }
        } else if (false) {
            if ((tagLen == 6 && std::memcmp(tag, "Zygote", 6) == 0) ||
                (tagLen == 12 && std::memcmp(tag, "SystemServer", 12) == 0) ||
                (tagLen == 20 && std::memcmp(tag, "SystemServiceManager", 20) == 0) ||
                (tagLen == 14 && std::memcmp(tag, "SurfaceFlinger", 14) == 0) ||
                (tagLen == 13 && std::memcmp(tag, "BootAnimation", 13) == 0) ||
                (tagLen == 15 && std::memcmp(tag, "ActivityManager", 15) == 0) ||
                (tagLen == 19 && std::memcmp(tag, "ActivityTaskManager", 19) == 0) ||
                (tagLen == 14 && std::memcmp(tag, "PackageManager", 14) == 0) ||
                (tagLen == 13 && std::memcmp(tag, "WindowManager", 13) == 0) ||
                (tagLen == 8  && std::memcmp(tag, "Watchdog", 8) == 0) ||
                (tagLen == 12 && std::memcmp(tag, "SvboxWmAgent", 12) == 0) ||
                (tagLen == 14 && std::memcmp(tag, "AndroidRuntime", 14) == 0) ||
                (tagLen >= 10 && std::memcmp(tag, "Permission", 10) == 0) ||
                (tagLen >= 16 && std::memcmp(tag, "ServiceConnector", 16) == 0) ||
                (tagLen == 14 && std::memcmp(tag, "ActivityThread", 14) == 0) ||
                (tagLen >= 8  && std::memcmp(tag, "SystemUI", 8) == 0) ||
                (tagLen >= 8  && std::memcmp(tag, "Launcher", 8) == 0) ||
                (tagLen == 9  && std::memcmp(tag, "LoadedApk", 9) == 0) ||
                (tagLen == 11 && std::memcmp(tag, "RoleManager", 11) == 0) ||
                (tagLen == 11 && std::memcmp(tag, "RoleService", 11) == 0) ||
                (tagLen == 14 && std::memcmp(tag, "ActiveServices", 14) == 0) ||
                (tagLen == 21 && std::memcmp(tag, "ContentProviderHelper", 21) == 0) ||
                (tagLen == 16 && std::memcmp(tag, "SettingsProvider", 16) == 0) ||
                (tagLen == 6  && std::memcmp(tag, "Binder", 6) == 0) ||
                (tagLen == 10 && std::memcmp(tag, "JavaBinder", 10) == 0) ||
                (tagLen == 6  && std::memcmp(tag, "Parcel", 6) == 0) ||
                (tagLen == 10 && std::memcmp(tag, "System.err", 10) == 0) ||
                (tagLen == 14 && std::memcmp(tag, "IPCThreadState", 14) == 0) ||
                (tagLen == 11 && std::memcmp(tag, "ContextImpl", 11) == 0) ||
                (tagLen == 12 && std::memcmp(tag, "AssetManager", 12) == 0)) {
                std::string tStr(tag, tagLen);
                std::string mStr(msg, std::min<size_t>(msgLen, 320));
                OH_LOG_WARN(LOG_APP, "[pvm-boot %{public}c/%{public}s(%{public}u)] %{public}s",
                            pc, tStr.c_str(), static_cast<unsigned>(tid), mStr.c_str());
            }
        }
    }
    close(fd);
}

void AndroidRuntime::BootWorker(std::string mode, int32_t width, int32_t height) {
    const std::string guestBin = sandboxFiles_ + "/guest_bundle/bin";
    const std::string hnpBin = "/data/app/svbox.org/svbox_0.1.0/bin";
    auto pickFirst3 = [](const std::string& a, const std::string& b, const std::string& c) -> std::string {
        if (!a.empty() && FileExists(a)) return a;
        if (!b.empty() && FileExists(b)) return b;
        return c;
    };
    const std::string binderd =
        pickFirst3(guestBin + "/svbox-binderd", hnpBin + "/svbox-binderd",
                   androidDir_ + "/binderd/svbox-binderd");
    const std::string propd =
        pickFirst3(guestBin + "/svbox-propd", hnpBin + "/svbox-propd",
                   androidDir_ + "/propd/svbox-propd");
    const std::string netd =
        pickFirst3(guestBin + "/svbox-netd", hnpBin + "/svbox-netd",
                   androidDir_ + "/netd/svbox-netd");
    const std::string svboxNet =
        pickFirst3(guestBin + "/svbox-net", hnpBin + "/svbox-net",
                   "/storage/Users/currentUser/Workspace/svbox/build/svbox-net");
    const std::string sockDir = runBase_ + "/sockets";
    const std::string propDir = runBase_ + "/__properties__";
    const std::string ipcDir = runBase_ + "/ipc";

    // Ephemeral per-boot runtime directories (under sandboxTempDir)
    const char* runDirs[] = {
        "", "/sockets", "/__properties__", "/ipc", "/linkerconfig", "/cache", "/acct", "/cgroup",
        "/sys_fs_bpf", "/sys_fs_bpf/netd_shared", "/sys_fs_bpf/net_shared",
        "/sys_power", "/dev_input", "/dev_bus_usb", "/dev_bus_usb/001", "/cpuset", "/cpuset/foreground", "/cpuset/background",
        "/cpuset/system-background", "/cpuset/top-app", "/stune", "/stune/foreground",
        "/stune/background", "/stune/top-app", "/mnt/user/0", "/mnt/user/0/emulated", "/mnt/expand",
        "/mnt/runtime/default/emulated/0", "/mnt/runtime/read/emulated/0",
        "/mnt/runtime/write/emulated/0", "/mnt/runtime/full/emulated/0",
        "/mnt/pass_through/0/emulated/0", "/mnt/installer/0/emulated/0",
        "/mnt/androidwritable/0/emulated/0",
        "/storage/emulated/0", "/storage/self/primary",
        "/tmpfs", "/tmp"
    };
    for (const char* sub : runDirs) {
        MkdirP(runBase_ + sub);
    }

    // Rebuild ephemeral overlay upper + injection layer + linkerconfig cleanly on every boot
    // so GPU mode switches never leave stale HALs and rootfs stays strictly read-only.
    // Forget any owner.db entries for ephemeral trees before deleting them on the host.
    ForgetOwnerDbTree(dataBase_ + "/owner.db", { rootUpper_, injectLayer_, runBase_ + "/linkerconfig", runBase_ + "/sys_cpu", runBase_ + "/sys_power_supply", runBase_ + "/sys_thermal", runBase_ + "/sys_net" });
    RemoveDirRecursive(rootUpper_);
    MkdirP(rootUpper_);
    RemoveDirRecursive(injectLayer_);
    MkdirP(injectLayer_);
    RemoveDirRecursive(runBase_ + "/linkerconfig");
    MkdirP(runBase_ + "/linkerconfig");

    // Persistent Android 14 /data partition (under sandboxFilesDir/userdata14)
    const char* dataDirs[] = {
        "", "/data", "/data/system/users/0", "/data/system/dropbox", "/data/system/usagestats",
        "/data/system/environ", "/data/system/heapdump",
        "/data/system_de/0", "/data/system_ce/0", "/data/misc/profiles/cur/0",
        "/data/misc/profiles/ref", "/data/misc/apexdata",
        "/data/misc/apexdata/com.android.tethering/misc/ethernet",
        "/data/misc/apexdata/com.android.art",
        "/data/misc/apexdata/com.android.permission",
        "/data/misc/odrefresh",
        "/data/misc/keystore",
        "/data/misc/gatekeeper", "/data/misc/installd", "/data/misc/user/0",
        "/data/misc/media", "/data/misc/credstore", "/data/misc/ethernet",
        "/data/misc/shared_relro",
        "/data/misc/bluetooth", "/data/misc/bluetooth/logs", "/data/misc/bluedroid",
        "/data/misc_ce/0", "/data/misc_de/0", "/data/vendor_ce/0", "/data/vendor_de/0",
        "/data/media/0", "/data/media/0/Download", "/data/media/0/Download/HarmonyShare",
        "/data/media/0/Pictures", "/data/media/0/DCIM", "/data/media/0/DCIM/Camera",
        "/data/media/0/Documents", "/data/media/0/Movies", "/data/media/0/Music",
        "/data/media/0/Android/data", "/data/media/0/Android/obb",
        "/data/user/0", "/data/user_de/0", "/data/app", "/data/app-private",
        "/data/app-ephemeral", "/data/app-asec", "/data/app-lib", "/data/app-staging",
        "/data/data", "/data/dalvik-cache/arm64", "/data/dalvik-cache/arm", "/data/dalvik-cache/profiles",
        "/data/resource-cache", "/data/anr", "/data/tombstones", "/data/local/tmp",
        "/data/property", "/data/apex/active", "/data/rollback", "/data/server_configurable_flags",
        "/data/backup", "/data/cache", "/data/incremental", "/data/ota", "/data/preloads",
        "/data/ss", "/data/vendor"
    };
    for (const char* sub : dataDirs) {
        MkdirP(dataBase_ + sub);
    }
    chmod((dataBase_ + "/data/misc/shared_relro").c_str(), 01777);
    if (!shareHostDir_.empty()) {
        MkdirP(shareHostDir_);
    }
    MkdirP(runBase_ + "/ipc/host_bridge");
    chmod((runBase_ + "/ipc/host_bridge").c_str(), 0777);
    MkdirP(dataBase_ + "/data/media/0/Pictures/HarmonyShare");
    MkdirP(dataBase_ + "/data/media/0/Download/HarmonyShare");
    {
        const std::string legacyEmulated = runBase_ + "/mnt/user/0/emulated/0";
        if (FileExists(legacyEmulated)) {
            int moved = MergeDirMove(legacyEmulated, dataBase_ + "/data/media/0");
            rmdir(legacyEmulated.c_str());
            if (moved > 0) {
                OH_LOG_INFO(LOG_APP, "Migrated %d entries from ephemeral %s to persistent %s/data/media/0",
                            moved, legacyEmulated.c_str(), dataBase_.c_str());
            }
        }
    }

    // Measure actual /data usage on host so svbox --disk-used-mb reflects real storage consumption
    // and supports lossless tier resizing across 8/16/32/64/128 GB without formatting userdata.
    {
        uint32_t tierGb = NormalizeDiskTierGb(diskLimitGb_.load());
        uint32_t dataCapMb = TierGbToDataDiskMb(tierGb);
        diskLimitMb_.store(dataCapMb);
        rootDiskMb_.store(1900);
        uint64_t usedBytes = SumDirBytesQuick(dataBase_ + "/data");
        uint32_t usedMb = static_cast<uint32_t>(usedBytes / (1024ULL * 1024ULL));
        // Always leave at least 256 MiB logical headroom so Android never fails boot on a tight tier.
        if (dataCapMb > 256 && usedMb + 256 > dataCapMb) {
            usedMb = dataCapMb - 256;
        }
        diskUsedMb_.store(usedMb);
        OH_LOG_INFO(LOG_APP, "Storage tier=%uGB (root=1900MiB, data=%uMiB, used=%uMiB)",
                    tierGb, dataCapMb, usedMb);
    }

    EnsureOwnerDb(dataBase_ + "/owner.db");
    WriteEthernetStaticIpConfig(dataBase_ + "/data/misc/ethernet/ipconfig.txt");
    WriteEthernetStaticIpConfig(
        dataBase_ + "/data/misc/apexdata/com.android.tethering/misc/ethernet/ipconfig.txt");

    WriteFile(runBase_ + "/sys_power/wake_lock", "");
    WriteFile(runBase_ + "/sys_power/wake_unlock", "");
    WriteFile(runBase_ + "/sys_power/state", "mem\n");
    WriteFile(runBase_ + "/sys_power/wakeup_count", "0\n");

    // Stage Android 14 BPF map/program descriptors for svbox --emulate-bpf
    // (exact specs parsed from /system/etc/bpf/{gpuMem,gpuWork}.o and
    // com.android.tethering/etc/bpf/{netd,block,clatd,dscpPolicy}.o)
    struct BpfSpec { const char* rel; const char* meta; };
    static const BpfSpec kAndroid14BpfSpecs[] = {
        { "/map_gpuMem_gpu_mem_total_map",                   "bpf-map type=1 key=8 value=8 max=1024\n" },
        { "/prog_gpuMem_tracepoint_gpu_mem_gpu_mem_total",   "bpf-prog type=5\n" },
        { "/map_gpuWork_gpu_work_map",                       "bpf-map type=1 key=8 value=32 max=512\n" },
        { "/map_gpuWork_gpu_work_global_data",               "bpf-map type=2 key=4 value=8 max=1\n" },
        { "/prog_gpuWork_tracepoint_power_gpu_work_period",  "bpf-prog type=5\n" },
        { "/netd_shared/map_netd_configuration_map",         "bpf-map type=2 key=4 value=4 max=2\n" },
        { "/netd_shared/map_netd_cookie_tag_map",            "bpf-map type=1 key=8 value=8 max=10000\n" },
        { "/netd_shared/map_netd_uid_counterset_map",        "bpf-map type=1 key=4 value=1 max=4000\n" },
        { "/netd_shared/map_netd_app_uid_stats_map",         "bpf-map type=1 key=4 value=32 max=10000\n" },
        { "/netd_shared/map_netd_stats_map_A",               "bpf-map type=1 key=16 value=32 max=5000\n" },
        { "/netd_shared/map_netd_stats_map_B",               "bpf-map type=1 key=16 value=32 max=5000\n" },
        { "/netd_shared/map_netd_iface_stats_map",           "bpf-map type=1 key=4 value=32 max=1000\n" },
        { "/netd_shared/map_netd_uid_owner_map",             "bpf-map type=1 key=4 value=8 max=4000\n" },
        { "/netd_shared/map_netd_uid_permission_map",        "bpf-map type=1 key=4 value=1 max=4000\n" },
        { "/netd_shared/map_netd_iface_index_name_map",      "bpf-map type=1 key=4 value=16 max=1000\n" },
        { "/netd_shared/map_netd_packet_trace_enabled_map",  "bpf-map type=2 key=4 value=1 max=1\n" },
        { "/netd_shared/map_netd_packet_trace_ringbuf",      "bpf-map type=27 key=0 value=0 max=32768\n" },
        { "/netd_shared/prog_netd_schedact_ingress_account", "bpf-prog type=3\n" },
        { "/netd_shared/prog_netd_cgroupskb_egress_stats",   "bpf-prog type=8\n" },
        { "/netd_shared/prog_netd_cgroupskb_ingress_stats",  "bpf-prog type=8\n" },
        { "/netd_shared/prog_netd_cgroupsock_inet_create",   "bpf-prog type=9\n" },
        { "/netd_shared/prog_netd_skfilter_allowlist_xtbpf", "bpf-prog type=1\n" },
        { "/netd_shared/prog_netd_skfilter_denylist_xtbpf",  "bpf-prog type=1\n" },
        { "/netd_shared/prog_netd_skfilter_egress_xtbpf",    "bpf-prog type=1\n" },
        { "/netd_shared/prog_netd_skfilter_ingress_xtbpf",   "bpf-prog type=1\n" },
        { "/net_shared/map_block_blocked_ports_map",         "bpf-map type=2 key=4 value=8 max=1024\n" },
        { "/net_shared/prog_block_bind4_block_port",         "bpf-prog type=8\n" },
        { "/net_shared/prog_block_bind6_block_port",         "bpf-prog type=8\n" },
        { "/net_shared/map_clatd_clat_ingress6_map",         "bpf-map type=1 key=36 value=8 max=16\n" },
        { "/net_shared/map_clatd_clat_egress4_map",          "bpf-map type=1 key=8 value=40 max=16\n" },
        { "/net_shared/prog_clatd_schedcls_egress4_clat_rawip",  "bpf-prog type=3\n" },
        { "/net_shared/prog_clatd_schedcls_ingress6_clat_rawip", "bpf-prog type=3\n" },
        { "/net_shared/prog_clatd_schedcls_ingress6_clat_ether", "bpf-prog type=3\n" },
        { "/net_shared/map_dscpPolicy_socket_policy_cache_map",  "bpf-map type=1 key=8 value=44 max=1024\n" },
        { "/net_shared/map_dscpPolicy_ipv4_dscp_policies_map",   "bpf-map type=2 key=4 value=48 max=16\n" },
        { "/net_shared/map_dscpPolicy_ipv6_dscp_policies_map",   "bpf-map type=2 key=4 value=48 max=16\n" },
        { "/net_shared/prog_dscpPolicy_schedcls_set_dscp_ether", "bpf-prog type=3\n" },
    };
    for (const auto& sp : kAndroid14BpfSpecs) {
        std::string p = runBase_ + "/sys_fs_bpf" + sp.rel;
        WriteFile(p, sp.meta);
        chmod(p.c_str(), 0644);
    }

    std::string activeCpusetSnap;
    std::string profileSnap;
    {
        std::lock_guard<std::mutex> lk(mu_);
        activeCpusetSnap = activeCpuset_;
        profileSnap = profile_;
    }
    const int stagedCpuCount = CountCpusetCores(activeCpusetSnap);
    const std::string stagedCpuRange = (stagedCpuCount <= 1) ? "0" : ("0-" + std::to_string(stagedCpuCount - 1));
    const std::string ethMac = LoadOrCreatePersistentMac(dataBase_ + "/eth_mac.txt", true);
    StageSyntheticSysCpu(runBase_ + "/sys_cpu", stagedCpuCount, profileSnap);
    StageSyntheticPowerSupply(runBase_ + "/sys_power_supply");
    StageSyntheticThermal(runBase_ + "/sys_thermal");
    StageSyntheticSysNet(runBase_ + "/sys_net", ethMac);

    for (const char* sub : { "", "/foreground", "/background", "/system-background", "/top-app" }) {
        const std::string base = runBase_ + "/cpuset" + sub;
        WriteFile(base + "/tasks", "");
        WriteFile(base + "/cgroup.procs", "");
        WriteFile(base + "/cpus", stagedCpuRange + "\n");
        WriteFile(base + "/mems", "0\n");
    }

    WriteFile(runBase_ + "/dev_input/event0", "");
    WriteFile(runBase_ + "/dev_input/event1", "");
    WriteFile(runBase_ + "/dev_input/event2", "");
    for (int i = 1; i <= InputBridge::kMaxSecondaryDisplays; ++i) {
        WriteFile(runBase_ + "/dev_input/event" + std::to_string(9 + i), "");
    }
    WriteFile(runBase_ + "/dev_bus_usb/001/002", "");
    WriteFile(runBase_ + "/resolv.conf", "nameserver 223.5.5.5\nnameserver 8.8.8.8\n");

    std::string gpuModeSnap;
    std::string syscallModeSnap;
    OHNativeWindow* winSnap = nullptr;
    int32_t winWSnap = 0, winHSnap = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        gpuModeSnap = activeGpuMode_;
        syscallModeSnap = activeSyscallMode_;
        winSnap = surfaceWindow_;
        winWSnap = surfaceW_;
        winHSnap = surfaceH_;
    }
    const bool useGfx = (gpuModeSnap == "gles" || gpuModeSnap == "vulkan");
    const bool useVk = (gpuModeSnap == "vulkan");

    const int32_t targetHz = refreshRate_.load();
    const int32_t overrideDpi = customDpi_.load();
    const int32_t targetDpi = overrideDpi > 0 ? overrideDpi : ComputeDpiForResolution(width, height);
    const bool allowRoot = enableRoot_.load();
    const int32_t targetAdbPort = adbPort_.load();
    std::string devBrandSnap;
    std::string devModelSnap;
    {
        std::lock_guard<std::mutex> lk(mu_);
        devBrandSnap = deviceBrand_;
        devModelSnap = deviceModel_;
    }
    const std::string buildType = allowRoot ? "userdebug" : "user";
    const std::string buildTags = allowRoot ? "test-keys" : "release-keys";
    const std::string effBrand = devBrandSnap.empty() ? "HUAWEI" : devBrandSnap;
    const std::string effModel = devModelSnap.empty() ? "ALN-AL00" : devModelSnap;
    std::string effDevice;
    for (char c : effModel) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
            effDevice.push_back(c);
        } else if (c >= 'A' && c <= 'Z') {
            effDevice.push_back(static_cast<char>(c - 'A' + 'a'));
        }
    }
    if (effDevice.empty()) effDevice = "aln";
    const std::string buildInc = "11842670";
    const std::string buildFp = effBrand + "/" + effDevice + "/" + effDevice +
                                ":14/UD2A.240505.001.W1/" + buildInc + ":" + buildType + "/" + buildTags;
    const std::string buildDesc = effDevice + "-" + buildType + " 14 UD2A.240505.001.W1 " + buildInc + " " + buildTags;

    const std::string hostHw = ReadHostHardwareName();
    std::string socManuf = "ARM";
    std::string socModel = hostHw;
    {
        size_t sp = hostHw.find(' ');
        if (sp != std::string::npos && sp > 0 && sp + 1 < hostHw.size()) {
            socManuf = hostHw.substr(0, sp);
            socModel = hostHw.substr(sp + 1);
        }
    }
    std::string hwName;
    for (char c : socModel) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
            hwName.push_back(c);
        } else if (c >= 'A' && c <= 'Z') {
            hwName.push_back(static_cast<char>(c - 'A' + 'a'));
        }
    }
    if (hwName.empty()) hwName = effDevice;
    procCmdline_ = "androidboot.hardware=" + hwName +
                   " androidboot.verifiedbootstate=green"
                   " androidboot.vbmeta.device_state=locked"
                   " androidboot.flash.locked=1"
                   " console=ttyS0";

    const std::string btMac = LoadOrCreatePersistentMac(dataBase_ + "/bt_mac.txt", true);

    std::string deviceProps;
    deviceProps += "ro.product.brand=" + effBrand + "\n";
    deviceProps += "ro.product.manufacturer=" + effBrand + "\n";
    deviceProps += "ro.product.model=" + effModel + "\n";
    deviceProps += "ro.product.device=" + effDevice + "\n";
    deviceProps += "ro.product.name=" + effDevice + "\n";
    deviceProps += "ro.build.product=" + effDevice + "\n";
    deviceProps += "ro.build.type=" + buildType + "\n";
    deviceProps += "ro.build.tags=" + buildTags + "\n";
    deviceProps += "ro.build.user=android-build\n";
    deviceProps += "ro.build.host=abfarm-release-2004\n";
    deviceProps += "ro.build.version.incremental=" + buildInc + "\n";
    deviceProps += "ro.build.flavor=" + effDevice + "-" + buildType + "\n";
    deviceProps += "ro.build.description=" + buildDesc + "\n";
    deviceProps += "ro.build.display.id=" + buildDesc + "\n";
    deviceProps += "ro.build.fingerprint=" + buildFp + "\n";
    for (const char* part : { "system", "system_ext", "product", "vendor", "odm" }) {
        const std::string p(part);
        deviceProps += "ro.product." + p + ".brand=" + effBrand + "\n";
        deviceProps += "ro.product." + p + ".manufacturer=" + effBrand + "\n";
        deviceProps += "ro.product." + p + ".model=" + effModel + "\n";
        deviceProps += "ro.product." + p + ".device=" + effDevice + "\n";
        deviceProps += "ro.product." + p + ".name=" + effDevice + "\n";
        deviceProps += "ro." + p + ".build.type=" + buildType + "\n";
        deviceProps += "ro." + p + ".build.tags=" + buildTags + "\n";
        deviceProps += "ro." + p + ".build.version.incremental=" + buildInc + "\n";
        deviceProps += "ro." + p + ".build.fingerprint=" + buildFp + "\n";
    }
    deviceProps += "ro.soc.manufacturer=" + socManuf + "\n";
    deviceProps += "ro.soc.model=" + socModel + "\n";
    deviceProps += "ro.hardware=" + hwName + "\n";
    deviceProps += "ro.boot.hardware=" + hwName + "\n";
    deviceProps += "ro.hardware.chipname=" + hostHw + "\n";
    deviceProps += "ro.board.platform=" + socModel + "\n";
    deviceProps += "ro.product.board=" + socModel + "\n";
    deviceProps += "vendor.bt.rootcanal_mac_address=" + btMac + "\n";
    const std::string overrideProp = runBase_ + "/override.prop";
    std::string gpuProps;
    if (useGfx) {
        gpuProps =
            "ro.hardware.egl=emulation\n"
            "ro.hardware.gralloc=ranchu\n"
            "ro.hardware.hwcomposer=ranchu\n"
            "ro.hardware.vulkan=" + std::string(useVk ? "ranchu" : "pastel") + "\n"
            "ro.opengles.version=196609\n"
            // Keep Android 2D HWUI on skiagl (matching SurfaceFlinger renderengine=gles)
            // even in Vulkan GPU mode: 3D apps/games still use ro.hardware.vulkan=ranchu,
            // while WebViewFunctor::drawGl avoids the GLES<->Vulkan AHardwareBuffer
            // drawVk deadlock on gfxstream without /dev/goldfish_sync.
            "debug.hwui.renderer=skiagl\n"
            "debug.renderengine.backend=gles\n"
            "ro.boot.qemu.gltransport=pipe\n"
            "ro.sf.display.width=" + std::to_string(width) + "\n"
            "ro.sf.display.height=" + std::to_string(height) + "\n"
            "ro.sf.display.fps=" + std::to_string(targetHz) + "\n";
    } else {
        gpuProps =
            "ro.hardware.egl=angle\n"
            "ro.hardware.gralloc=redroid\n"
            "ro.hardware.hwcomposer=redroid\n"
            "ro.hardware.vulkan=pastel\n"
            "ro.opengles.version=196610\n"
            "debug.hwui.renderer=skiagl\n"
            "debug.renderengine.backend=gles\n"
            "ro.boot.use_redroid_stream=1\n"
            "ro.boot.redroid_dpi=" + std::to_string(targetDpi) + "\n"
            "ro.boot.redroid_width=" + std::to_string(width) + "\n"
            "ro.boot.redroid_height=" + std::to_string(height) + "\n"
            "ro.boot.redroid_fps=" + std::to_string(targetHz) + "\n";
    }
    const std::string curGmsMode = GmsMode();
    const bool gmsActive = (curGmsMode == "microg")
        ? !microgLayerDir_.empty()
        : (enableGms_.load() && !gmsLayerDir_.empty());
    std::string gmsProps;
    if (gmsActive) {
        gmsProps =
            "ro.control_privapp_permissions=log\n"
            "ro.setupwizard.mode=DISABLED\n"
            "ro.com.google.gmsversion=14_202405\n"
            "ro.com.google.clientidbase=android-google\n";
    }
    // Scale ART Dalvik heap & eager madvise caps to configured container RAM tier
    // (cuts empty heap slack from 50% -> 25% and stops 100 MB+ cold odex/vdex pre-faulting).
    const uint32_t memTierMb = memLimitMb_.load();
    std::string memProps;
    if (memTierMb <= 2048) {
        memProps =
            "ro.config.low_ram=true\n"
            "dalvik.vm.heapstartsize=8m\n"
            "dalvik.vm.heapgrowthlimit=128m\n"
            "dalvik.vm.heapsize=256m\n"
            "dalvik.vm.heaptargetutilization=0.75\n"
            "dalvik.vm.heapminfree=2m\n"
            "dalvik.vm.heapmaxfree=8m\n";
    } else if (memTierMb <= 4096) {
        memProps =
            "dalvik.vm.heapstartsize=8m\n"
            "dalvik.vm.heapgrowthlimit=256m\n"
            "dalvik.vm.heapsize=512m\n"
            "dalvik.vm.heaptargetutilization=0.75\n"
            "dalvik.vm.heapminfree=4m\n"
            "dalvik.vm.heapmaxfree=16m\n";
    } else if (memTierMb <= 6144) {
        memProps =
            "dalvik.vm.heapstartsize=12m\n"
            "dalvik.vm.heapgrowthlimit=256m\n"
            "dalvik.vm.heapsize=512m\n"
            "dalvik.vm.heaptargetutilization=0.75\n"
            "dalvik.vm.heapminfree=4m\n"
            "dalvik.vm.heapmaxfree=16m\n";
    } else {
        memProps =
            "dalvik.vm.heapstartsize=16m\n"
            "dalvik.vm.heapgrowthlimit=384m\n"
            "dalvik.vm.heapsize=512m\n"
            "dalvik.vm.heaptargetutilization=0.75\n"
            "dalvik.vm.heapminfree=8m\n"
            "dalvik.vm.heapmaxfree=24m\n";
    }
    const bool useSignedHspProps = svbox_phone::ShouldUseSignedHspNative();
    if (useSignedHspProps) {
        // Under Zero-WCM Signed-HSP Native, disable ART runtime JIT
        // (avoids anonymous mprotect(RX) on Phone; system .oat/.odex already run 1.0x natively).
        // Keep pm.dexopt.*=verify and enable pure-data .art App Image (RW only, 0 PROT_EXEC) warmup!
        memProps += "dalvik.vm.usejit=false\n";
        memProps += "dalvik.vm.usejitprofiles=true\n";
        memProps += "dalvik.vm.appimageformat=lz4\n";

        // Self-heal any previously generated unsigned `dex2oat -m speed` .odex (> 1 MiB) on real apps:
        // unsigned app .odex triggers millions of libart.so/boot.oat -> .odex SIGSEGV traps (ANR / white-screen).
        // Removing oversized .odex + .art restores 100% native signed libart.so mterp immediately on boot.
        auto purgeSpeedOdexInAppDir = [&](const std::string& pkgDir, const std::string& dirName) {
            if (dirName.rfind("org.svbox.bench", 0) == 0) return;
            std::string oatDir = pkgDir + "/oat/arm64";
            DIR* od = opendir(oatDir.c_str());
            if (!od) return;
            bool purgedAny = false;
            while (struct dirent* de = readdir(od)) {
                std::string fn = de->d_name;
                if (fn.size() <= 5 || fn.compare(fn.size() - 5, 5, ".odex") != 0) continue;
                std::string full = oatDir + "/" + fn;
                struct stat st{};
                if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > (1024 * 1024)) {
                    (void)unlink(full.c_str());
                    std::string art = oatDir + "/" + fn.substr(0, fn.size() - 5) + ".art";
                    (void)unlink(art.c_str());
                    purgedAny = true;
                    OH_LOG_WARN(LOG_APP, "Self-healed unsigned speed odex (%{public}lld KiB): %{public}s",
                                static_cast<long long>(st.st_size / 1024), full.c_str());
                }
            }
            closedir(od);
            (void)purgedAny;
        };
        std::string appRoot = dataBase_ + "/data/app";
        if (DIR* d1 = opendir(appRoot.c_str())) {
            while (struct dirent* e1 = readdir(d1)) {
                if (e1->d_name[0] == '.') continue;
                std::string p1 = appRoot + "/" + e1->d_name;
                if (std::strncmp(e1->d_name, "~~", 2) == 0) {
                    if (DIR* d2 = opendir(p1.c_str())) {
                        while (struct dirent* e2 = readdir(d2)) {
                            if (e2->d_name[0] == '.') continue;
                            purgeSpeedOdexInAppDir(p1 + "/" + e2->d_name, e2->d_name);
                        }
                        closedir(d2);
                    }
                } else {
                    purgeSpeedOdexInAppDir(p1, e1->d_name);
                }
            }
            closedir(d1);
        }
    } else {
        // Native WCM mode: enable ART JIT + JIT profiles and speed AOT on install
        // so freshly installed APKs immediately reach 100% native ARM64 speed without
        // waiting for cloud profiles or background dexopt.
        memProps += "dalvik.vm.usejit=true\n";
        memProps += "dalvik.vm.usejitprofiles=true\n";
        memProps += "dalvik.vm.appimageformat=lz4\n";
    }
    const char* dexoptFilter = useSignedHspProps ? "verify" : "speed";
    memProps +=
        "dalvik.vm.madvise.artfile.size=33554432\n"
        "dalvik.vm.madvise.odexfile.size=16777216\n"
        "dalvik.vm.madvise.vdexfile.size=16777216\n"
        "dalvik.vm.dex2oat-threads=4\n"
        "dalvik.vm.boot-dex2oat-threads=4\n"
        "dalvik.vm.background-dex2oat-threads=4\n"
        "dalvik.vm.dex2oat-Xms=64m\n"
        "dalvik.vm.dex2oat-Xmx=512m\n"
        "dalvik.vm.dex2oat-resolve-startup-strings=true\n"
        "dalvik.vm.dex2oat-minidebuginfo=false\n"
        "pm.dexopt.install=" + std::string(dexoptFilter) + "\n"
        "pm.dexopt.install-fast=" + std::string(dexoptFilter) + "\n"
        "pm.dexopt.install-bulk=" + std::string(dexoptFilter) + "\n"
        "pm.dexopt.install-bulk-downgraded=verify\n"
        "pm.dexopt.install-bulk-secondary=verify\n"
        "pm.dexopt.install-bulk-secondary-downgraded=verify\n"
        "pm.dexopt.first-boot=verify\n"
        "pm.dexopt.post-boot=verify\n"
        "pm.dexopt.bg-dexopt=" + std::string(dexoptFilter) + "\n"
        "pm.dexopt.cmdline=" + std::string(dexoptFilter) + "\n";

    std::string abiProps;
    if (has32Bit_) {
        abiProps =
            "ro.zygote=zygote64_32\n"
            "ro.product.cpu.abi=arm64-v8a\n"
            "ro.product.cpu.abilist=arm64-v8a,armeabi-v7a,armeabi\n"
            "ro.product.cpu.abilist64=arm64-v8a\n"
            "ro.product.cpu.abilist32=armeabi-v7a,armeabi\n";
    } else {
        abiProps =
            "ro.zygote=zygote64\n"
            "ro.product.cpu.abi=arm64-v8a\n"
            "ro.product.cpu.abilist=arm64-v8a\n"
            "ro.product.cpu.abilist64=arm64-v8a\n"
            "ro.product.cpu.abilist32=\n";
    }

    WriteFile(overrideProp,
        gpuProps +
        deviceProps +
        gmsProps +
        abiProps +
        memProps +
        "ro.sf.lcd_density=" + std::to_string(targetDpi) + "\n"
        "debug.sf.nobootanimation=0\n"
        "debug.stagefright.ccodec=4\n"
        "debug.stagefright.c2-poolmask=917504\n"
        "ro.surface_flinger.use_content_detection_for_refresh_rate=false\n"
        "ro.surface_flinger.set_idle_timer_ms=0\n"
        "ro.surface_flinger.set_touch_timer_ms=0\n"
        "ro.surface_flinger.set_display_power_timer_ms=0\n"
        "ro.zygote.disable_gl_preload=true\n"
        "log.tag.Scheduler=F\n"
        "net.dns1=223.5.5.5\n"
        "net.dns2=8.8.8.8\n"
        "bpf.progs_loaded=1\n"
        "log.tag.libprocessgroup=F\n"
        "sys.use_memfd=false\n"
        "persist.zygote.app_data_isolation=0\n"
        "persist.sys.vold_app_data_isolation_enabled=false\n"
        "persist.sys.fuse=false\n"
        "persist.sys.fuse.transcode_enabled=false\n"
        "sys.fuse.transcode_enabled=false\n"
        "ro.fuse.bpf.enabled=false\n"
        "persist.sys.fuse.bpf.override=false\n"
        "external_storage.sdcardfs.enabled=false\n"
        "ro.sys.sdcardfs=false\n"
        "ro.secure=" + std::string(allowRoot ? "0" : "1") + "\n"
        "ro.adb.secure=" + std::string(allowRoot ? "0" : "1") + "\n"
        "persist.sys.usb.config=" + std::string(allowRoot ? "adb" : "none") + "\n"
        "ro.debuggable=" + std::string(allowRoot ? "1" : "0") + "\n"
        "service.adb.root=" + std::string(allowRoot ? "1" : "0") + "\n"
        "service.adb.tcp.port=" + std::to_string(targetAdbPort) + "\n"
        "persist.adb.tcp.port=" + std::to_string(targetAdbPort) + "\n");

    unlink((ipcDir + "/hwcomposer.sock").c_str());
    unlink((ipcDir + "/gfxstream.sock").c_str());
    unlink((ipcDir + "/gfxstream.sock.present").c_str());
    unlink((ipcDir + "/wm_agent.sock").c_str());
    unlink((ipcDir + "/audio.sock").c_str());
    unlink((sockDir + "/binder.sock").c_str());
    unlink((sockDir + "/hwbinder.sock").c_str());
    unlink((sockDir + "/vndbinder.sock").c_str());
    unlink((sockDir + "/property_service").c_str());
    unlink((sockDir + "/adbd").c_str());
    unlink((sockDir + "/fwmarkd").c_str());
    unlink((sockDir + "/net.sock").c_str());
    unlink((sockDir + "/mdns").c_str());
    unlink((sockDir + "/input_touch.sock").c_str());
    unlink((sockDir + "/input_kbd.sock").c_str());
    for (int i = 1; i <= InputBridge::kMaxSecondaryDisplays; ++i) {
        unlink((sockDir + "/input_touch_" + std::to_string(i) + ".sock").c_str());
    }
    unlink((runBase_ + "/proctab.bin").c_str());
    MkdirP(ipcDir + "/icons");
    MkdirP(dataBase_ + "/icons");
    chmod(ipcDir.c_str(), 0777);
    chmod((dataBase_ + "/icons").c_str(), 0777);
    {
        std::lock_guard<std::mutex> lk(mu_);
        wmSockPath_ = ipcDir + "/wm_agent.sock";
        iconsHostDir_ = dataBase_ + "/icons";
    }
    wmAgentReady_.store(false);

    const std::string logBase = FileExists(androidDir_)
        ? (androidDir_ + "/hap_logs")
        : (sandboxFiles_ + "/hap_logs");
    const std::string logDir = (instanceTag_.empty() || instanceTag_ == "inst_0")
        ? logBase
        : (logBase + "/" + instanceTag_);
    MkdirP(logDir);
    unlink((logDir + "/fault.log").c_str());
    int bootLogFd = open((logDir + "/boot.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    struct ScopedFd { int fd; ~ScopedFd() { if (fd >= 0) close(fd); } } bootLogGuard{bootLogFd};
    auto logLine = [&](const std::string& s) {
        if (bootLogFd >= 0) {
            std::string line = s + "\n";
            (void)write(bootLogFd, line.data(), line.size());
        }
        OH_LOG_INFO(LOG_APP, "%{public}s", s.c_str());
    };
    const bool useSignedHsp = svbox_phone::ShouldUseSignedHspNative();
    const auto tierInfo = svbox_phone::DetectExecutionTier();
    // Prepare strict/hybrid exec_deny.log and optional Host HybridJitServer (FORT OH_JSVM)
    {
        const std::string logBase = FileExists(androidDir_)
            ? (androidDir_ + "/hap_logs")
            : (sandboxFiles_ + "/hap_logs");
        const std::string denyDir = (instanceTag_.empty() || instanceTag_ == "inst_0")
            ? logBase
            : (logBase + "/" + instanceTag_);
        MkdirP(denyDir);
        const std::string denyPath = denyDir + "/exec_deny.log";
        (void)unlink(denyPath.c_str());
        {
            std::lock_guard<std::mutex> lk(mu_);
            execDenyLogPath_ = denyPath;
            hybridRpcSockPath_.clear();
        }
        activeHybridJit_.store(false);
        activeHybridInterpreterOnly_.store(false);
        hybridJitServer_.Stop();
        if (useSignedHsp && tierInfo.hybridInterpreterOnly) {
            activeHybridInterpreterOnly_.store(true);
            OH_LOG_WARN(LOG_APP, "Hybrid No-Accel mode active: in-process interpreter only (FORT JIT disabled)");
        } else if (useSignedHsp && tierInfo.hybridJitActive) {
            MkdirP(runBase_ + "/ipc");
            MkdirP(dataBase_ + "/cache/hybrid_wcache");
            MkdirP(dataBase_ + "/cache/aot_decrypted_snapshots");
            svbox_hybrid::HybridJitConfig hcfg;
            hcfg.sockPath = runBase_ + "/ipc/hybrid_jit.sock";
            hcfg.aotCtlSockPath = runBase_ + "/ipc/aot_ctl.sock";
            hcfg.aotStatusPath = runBase_ + "/ipc/aot_status.json";
            hcfg.wasmLibsDir = sandboxFiles_ + "/wasm_libs";
            hcfg.wasmCacheDir = dataBase_ + "/cache/hybrid_wcache";
            hcfg.aotSnapshotDir = dataBase_ + "/cache/aot_decrypted_snapshots";
            hcfg.androidDataDir = dataBase_ + "/data";
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (gmsMode_ == "microg" && !microgLayerDir_.empty()) {
                    hcfg.gmsLayerDir = microgLayerDir_;
                } else if (enableGms_.load() && gmsMode_ != "microg" && !gmsLayerDir_.empty()) {
                    hcfg.gmsLayerDir = gmsLayerDir_;
                }
            }
            hcfg.signedManifestPath = signedManifestSrc_;
            hcfg.execDenyLogPath = denyPath;
            hcfg.inProcess = false;
            if (hybridJitServer_.Start(hcfg)) {
                auto hs = hybridJitServer_.GetStats();
                if (hs.fortAvailable) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        hybridRpcSockPath_ = hcfg.sockPath;
                    }
                    activeHybridJit_.store(true);
                    OH_LOG_WARN(LOG_APP, "Hybrid JIT FORT active (l2b=%{public}d, sock=%{public}s, detail=%{public}s)",
                                hs.l2bReady ? 1 : 0, hcfg.sockPath.c_str(), hs.detail.c_str());
                } else {
                    OH_LOG_WARN(LOG_APP, "Hybrid JIT FORT probe negative -> falling back to in-process hybrid interpreter (%{public}s)",
                                hs.detail.c_str());
                    hybridJitServer_.Stop();
                    if (FileExists("/data/storage/el1/bundle/libs/arm64/libsvbox_hybrid_bridge.so")) {
                        activeHybridInterpreterOnly_.store(true);
                    }
                }
            } else if (FileExists("/data/storage/el1/bundle/libs/arm64/libsvbox_hybrid_bridge.so")) {
                OH_LOG_WARN(LOG_APP, "Hybrid JIT server failed to start -> falling back to in-process hybrid interpreter");
                activeHybridInterpreterOnly_.store(true);
            }
        }
    }
    if (useSignedHsp && !signedHspLibsDir_.empty() && FileExists(signedManifestSrc_)) {
        const std::string mapDst = runBase_ + "/signed_ro_file_map.tsv";
        std::ifstream mfIn(signedManifestSrc_);
        std::string mapOut;
        mapOut.reserve(256 * 1024);
        std::string line;
        size_t mappedCount = 0;
        size_t missingCount = 0;
        while (std::getline(mfIn, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            auto tab = line.find('\t');
            if (tab == std::string::npos || tab == 0 || tab + 1 >= line.size()) continue;
            std::string guestPath = line.substr(0, tab);
            auto tab2 = line.find('\t', tab + 1);
            std::string soName = (tab2 == std::string::npos)
                ? line.substr(tab + 1)
                : line.substr(tab + 1, tab2 - (tab + 1));
            std::string sliceSuffix = (tab2 == std::string::npos) ? std::string() : line.substr(tab2);
            std::string hostSo = signedHspLibsDir_ + "/" + soName;
            // Allow entry-HAP pre-signed overrides for updated vendor GPU/HAL libs
            if (guestPath == "/vendor/lib64/hw/gralloc.ranchu.so") {
                const std::string ov = "/data/storage/el1/bundle/libs/arm64/libsvbox_gralloc_ranchu.so";
                if (FileExists(ov)) hostSo = ov;
            } else if (guestPath == "/vendor/lib64/lib_renderControl_enc.so") {
                const std::string ov = "/data/storage/el1/bundle/libs/arm64/libsvbox_renderControl_enc.so";
                if (FileExists(ov)) hostSo = ov;
            }
            if (FileExists(hostSo)) {
                mapOut += guestPath;
                mapOut.push_back('\t');
                mapOut += hostSo;
                if (!sliceSuffix.empty()) {
                    mapOut += sliceSuffix;
                }
                mapOut.push_back('\n');
                ++mappedCount;
                static const std::string kVndkCur = "/apex/com.android.vndk.current/";
                if (sliceSuffix.empty() && guestPath.rfind(kVndkCur, 0) == 0) {
                    mapOut += "/apex/com.android.vndk.v34/";
                    mapOut += guestPath.substr(kVndkCur.size());
                    mapOut.push_back('\t');
                    mapOut += hostSo;
                    mapOut.push_back('\n');
                    ++mappedCount;
                }
            } else {
                ++missingCount;
            }
        }
        const std::string benchHostSo = "/data/storage/el1/bundle/libs/arm64/libsvbox_bench_guest.so";
        if (FileExists(benchHostSo)) {
            mapOut += "/data/local/tmp/svbox_bench_guest\t";
            mapOut += benchHostSo;
            mapOut.push_back('\n');
            ++mappedCount;
        }
        const std::string codec2HostSo = "/data/storage/el1/bundle/libs/arm64/libsvbox_codec2_service.so";
        if (FileExists(codec2HostSo)) {
            mapOut += "/vendor/bin/hw/svbox-codec2-service\t";
            mapOut += codec2HostSo;
            mapOut.push_back('\n');
            ++mappedCount;
        }
        if (mappedCount > 0) {
            WriteFile(mapDst, mapOut);
            if (FileExists(mapDst)) {
                signedRoFileMapPath_ = mapDst;
                OH_LOG_WARN(LOG_APP,
                            "Tier 1S Signed-HSP map ready: entries=%{public}zu missing=%{public}zu dir=%{public}s",
                            mappedCount, missingCount, signedHspLibsDir_.c_str());
            } else {
                OH_LOG_ERROR(LOG_APP, "Tier 1S Signed-HSP map write failed: %{public}s", mapDst.c_str());
            }
        } else {
            OH_LOG_ERROR(LOG_APP,
                         "Tier 1S Signed-HSP map generation failed (mapped=%{public}zu missing=%{public}zu)",
                         mappedCount, missingCount);
        }
    } else if (useSignedHsp) {
        OH_LOG_ERROR(LOG_APP,
                     "Tier 1S Signed-HSP map skipped: dir=%{public}s manifest=%{public}s exists=%{public}d",
                     signedHspLibsDir_.c_str(), signedManifestSrc_.c_str(),
                     FileExists(signedManifestSrc_) ? 1 : 0);
    }
    // Always stage the 8 KB static-PIE bench binary into /data/local/tmp so vfs_exec reads valid
    // ELF headers in both Tier 1 and Tier 1S (on Tier 1S, ro_file_map redirects exec_host to the
    // officially signed bundle .so for zero-WCM execution).
    {
        const std::string benchHostSo = "/data/storage/el1/bundle/libs/arm64/libsvbox_bench_guest.so";
        if (FileExists(benchHostSo)) {
            MkdirP(dataBase_ + "/data/local/tmp");
            const std::string dstBench = dataBase_ + "/data/local/tmp/svbox_bench_guest";
            std::ifstream src(benchHostSo, std::ios::binary);
            std::ofstream dst(dstBench, std::ios::binary | std::ios::trunc);
            if (src && dst) {
                dst << src.rdbuf();
                dst.close();
                chmod(dstBench.c_str(), 0755);
            }
        }
    }
    logLine("BootWorker start: tier=" + tierInfo.id + " (" + tierInfo.detail + ")" +
            " runBase=" + runBase_ + " dataBase=" + dataBase_ +
            " mode=" + mode + " gpu=" + gpuModeSnap + " syscall=" + syscallModeSnap +
            " svbox=" + svboxPath_ + " binderd=" + binderd + " rootfs=" + rootfs_ +
            " gpuGuest=" + gpuGuestDir_ + " shareHost=" + shareHostDir_);
    if (!useSignedHsp) {
        // Empirical probe of anonymous executable memory WITHOUT calling prctl(PR_HM_JIT)
        int rwxErr = 0, rxErr = 0, execOk = 0;
        void* pRwx = mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (pRwx == MAP_FAILED) {
            rwxErr = errno;
        } else {
            munmap(pRwx, 4096);
        }
        void* pRx = mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (pRx == MAP_FAILED) {
            rxErr = errno;
        } else {
            uint32_t retInsn = 0xd65f03c0u; // aarch64: ret
            std::memcpy(pRx, &retInsn, sizeof(retInsn));
            __builtin___clear_cache(static_cast<char*>(pRx),
                                    static_cast<char*>(pRx) + 4);
            if (mprotect(pRx, 4096, PROT_READ | PROT_EXEC) != 0) {
                rxErr = errno;
            } else {
                reinterpret_cast<void (*)()>(pRx)();
                execOk = 1;
            }
            munmap(pRx, 4096);
        }
        OH_LOG_WARN(LOG_APP,
                    "AnonExecProbe (no PR_HM_JIT): mmap_rwx_err=%{public}d mprotect_rx_err=%{public}d exec_ok=%{public}d",
                    rwxErr, rxErr, execOk);
    }
    SchedQos::NotifyForegroundBurst(true);
    const std::string rootfsTar = androidDir_ + "/rootfs14.tar";
    if (rootfs_ == sandboxFiles_ + "/rootfs14" &&
        !FileExists(rootfs_ + "/.imported_a14_v2") && FileExists(rootfsTar)) {
        logLine("Importing Android 14 rootfs into sandbox from " + rootfsTar + " ...");
        SetStatus("Importing Android 14 rootfs into sandbox (0%)...");
        std::string errMsg, diagMsg;
        bool ok = ExtractTarToDir(
            rootfsTar, rootfs_, running_,
            [&](int pct) {
                SetStatus("Importing Android 14 rootfs into sandbox (" + std::to_string(pct) + "%)...");
            },
            errMsg, diagMsg);
        if (!ok) {
            logLine("Rootfs14 import failed: " + errMsg);
            SetStatus("Rootfs14 import failed: " + errMsg);
            running_.store(false);
            return;
        }
        WriteFile(rootfs_ + "/.imported_a14_v2", "ok\n");
        logLine("Rootfs14 import complete -> " + rootfs_ + " (" + diagMsg + ")");
    }
    const std::string img3264Dir = sandboxFiles_ + "/images/redroid14_3264";
    const std::string rootfs3264TarGz = androidDir_ + "/rootfs14_3264.tar.gz";
    if (rootfs_ == img3264Dir + "/rootfs" &&
        (!FileExists(img3264Dir + "/.ready") ||
         !EntryExists(rootfs_ + "/system/bin/linker64") ||
         !EntryExists(rootfs_ + "/system/bin/linker")) &&
        FileExists(rootfs3264TarGz)) {
        logLine("Importing Redroid 14 (32/64-bit) rootfs into sandbox from " + rootfs3264TarGz + " ...");
        SetStatus("正在导入 Redroid 14 (32/64位) 镜像到应用沙盒（约 10 秒）...");
        RemoveDirRecursive(rootfs_);
        MkdirP(rootfs_);
        std::string extRes = ExtractTarGzSync(rootfs3264TarGz, rootfs_);
        if (extRes.rfind("OK:", 0) != 0 ||
            !EntryExists(rootfs_ + "/system/bin/linker64") ||
            !EntryExists(rootfs_ + "/system/bin/linker") ||
            !FileExists(rootfs_ + "/system/bin/app_process32")) {
            logLine("Rootfs14_3264 import failed: " + extRes);
            SetStatus("Redroid 14 (32/64位) 镜像导入失败: " + extRes);
            running_.store(false);
            return;
        }
        WriteFile(img3264Dir + "/.ready", "image=redroid/redroid:14.0.0-latest\n");
        logLine("Rootfs14_3264 import complete -> " + rootfs_ + " (" + extRes + ")");
    }

    static const char* kGuestGpuLibs[] = {
        "libandroidemu.so",
        "libOpenglCodecCommon.so",
        "lib_renderControl_enc.so",
        "libGLESv1_enc.so",
        "libGLESv2_enc.so",
        "libvulkan_enc.so",
        "libOpenglSystemCommon.so",
        "libGoldfishProfiler.so",
        "egl/libEGL_emulation.so",
        "egl/libGLESv1_CM_emulation.so",
        "egl/libGLESv2_emulation.so",
        "hw/gralloc.ranchu.so",
        "hw/hwcomposer.ranchu.so",
        "hw/vulkan.ranchu.so",
    };

    // Generate ephemeral /apex/apex-info-list.xml for Android 14 linkerconfig & apexd consumers
    WriteApexInfoListXml(rootfs_ + "/system/apex", runBase_ + "/apex-info-list.xml");

    SetStatus("Starting propd & binder daemons...");

    // Stage sanitized partition build.prop / default.prop copies into injectLayer_ FIRST
    // so both propd (getprop) and on-disk partition build.prop files share a single clean source
    // (never modifying read-only rootfs_).
    const char* propRelPaths[] = {
        "system/etc/prop.default",
        "default.prop",
        "system/build.prop",
        "system/system_ext/etc/build.prop",
        "system/product/etc/build.prop",
        "vendor/build.prop",
        "vendor/default.prop",
        "vendor/odm/etc/build.prop",
    };
    {
        std::vector<std::pair<std::string, std::string>> propOverrides;
        {
            std::ifstream ov(overrideProp);
            std::string line;
            while (std::getline(ov, line)) {
                if (line.empty() || line[0] == '#') continue;
                auto eq = line.find('=');
                if (eq == std::string::npos || eq == 0) continue;
                std::string k = line.substr(0, eq);
                std::string v = line.substr(eq + 1);
                if (!v.empty() && v.back() == '\r') v.pop_back();
                bool found = false;
                for (auto& kv : propOverrides) {
                    if (kv.first == k) { kv.second = v; found = true; break; }
                }
                if (!found) propOverrides.emplace_back(std::move(k), std::move(v));
            }
        }
        for (const char* rel : propRelPaths) {
            std::string src = rootfs_ + "/" + rel;
            if (!FileExists(src)) continue;
            std::string dst = injectLayer_ + "/" + rel;
            auto slash = dst.rfind('/');
            if (slash != std::string::npos) MkdirP(dst.substr(0, slash));
            std::ifstream in(src);
            std::string outBuf;
            std::string line;
            while (std::getline(in, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty() && line[0] == '#') {
                    if (line.find("redroid") != std::string::npos) continue;
                } else if (!line.empty()) {
                    auto eq = line.find('=');
                    if (eq != std::string::npos && eq > 0) {
                        std::string k = line.substr(0, eq);
                        if (k == "ro.boot.use_redroid_c2" || k == "ro.boot.redroid_width" ||
                            k == "ro.boot.redroid_height" || k == "ro.boot.redroid_fps" ||
                            k == "ro.boot.redroid_dpi") {
                            continue;
                        }
                        for (const auto& kv : propOverrides) {
                            if (kv.first == k) {
                                line = k + "=" + kv.second;
                                break;
                            }
                        }
                    }
                }
                outBuf += line;
                outBuf.push_back('\n');
            }
            WriteFile(dst, outBuf);
            chmod(dst.c_str(), 0644);
        }
    }

    // 1. Start propd (load sanitized partition build.props + persisted persist.* + override.prop)
    std::vector<std::string> propArgs = {
        propd, "--dir", propDir, "--sock", sockDir + "/property_service",
        "--persist", dataBase_ + "/persist.prop"
    };
    for (const char* rel : propRelPaths) {
        std::string staged = injectLayer_ + "/" + rel;
        if (FileExists(staged)) propArgs.push_back(staged);
    }
    propArgs.push_back(overrideProp);
    pid_t pidPropd = Spawn(propArgs, false, logDir + "/propd.log");

    // 2. Start userspace Binder routers & generic virtual network stack (svbox-net)
    pid_t pidBinder = Spawn({ binderd, sockDir + "/binder.sock" }, false, logDir + "/binderd.log");
    Spawn({ binderd, sockDir + "/hwbinder.sock" }, false, logDir + "/hwbinderd.log");
    Spawn({ binderd, sockDir + "/vndbinder.sock" }, false, logDir + "/vndbinderd.log");
    netSockPath_.clear();
    if (useSignedHsp || FileExists(svboxNet)) {
        std::string netCmd = (useSignedHsp && !FileExists(svboxNet)) ? "svbox-net" : svboxNet;
        Spawn({ netCmd,
                "--sock", sockDir + "/net.sock",
                "--iface", "eth0:192.168.100.15/24:192.168.100.1:" + ethMac,
                "--dns", "223.5.5.5",
                "--log-level", "2" },
              false, logDir + "/svbox_net.log");
        if (WaitForFile(sockDir + "/net.sock", 2000)) {
            netSockPath_ = sockDir + "/net.sock";
        }
    }

    bool okBinder = WaitForFile(sockDir + "/binder.sock", 2000);
    bool okHwBinder = WaitForFile(sockDir + "/hwbinder.sock", 2000);
    bool okProp = WaitForFile(sockDir + "/property_service", 2000);
    logLine("Sockets ready: binder=" + std::to_string(okBinder) +
            " hwbinder=" + std::to_string(okHwBinder) +
            " prop=" + std::to_string(okProp) +
            " net=" + std::to_string(!netSockPath_.empty()));
    if (!running_.load()) return;

    if (!okBinder || !okProp) {
        int stB = 0, stP = 0;
        pid_t rB = pidBinder > 0 ? waitpid(pidBinder, &stB, WNOHANG) : 0;
        pid_t rP = pidPropd > 0 ? waitpid(pidPropd, &stP, WNOHANG) : 0;
        std::string errMsg = "Daemon startup failed (binder=" + std::to_string(okBinder) +
                             ", prop=" + std::to_string(okProp) +
                             ", bExit=" + std::to_string(rB > 0 ? WEXITSTATUS(stB) : -1) +
                             ", pExit=" + std::to_string(rP > 0 ? WEXITSTATUS(stP) : -1) +
                             ") — see hap_logs/";
        logLine(errMsg);
        SetStatus(errMsg);
        return;
    }

    // Stage all Android-compat injected HALs/services/configs into ephemeral injectLayer_
    // (mounted as svbox --lower #1 above strictly read-only rootfs_ as --lower #2).
    {
        // Populate sysfs mountpoint skeleton so `ls /sys` and `ls /sys/class` enumerate cleanly.
        for (const char* sysSub : {
                 "/sys/class/power_supply", "/sys/class/thermal", "/sys/class/net",
                 "/sys/devices/system/cpu", "/sys/fs/cgroup", "/sys/fs/bpf", "/sys/power" }) {
            MkdirP(injectLayer_ + sysSub);
        }

        // Expose standard handheld features (including Bluetooth/BLE, multitouch, camera, GPS,
        // gyroscope, USB host) so Google Play's implicit <uses-feature> filtering delivers native
        // arm64-v8a Android 14 builds (Chrome 131+, Edge, Brave, etc.) instead of rejecting them or
        // falling back to pre-2022 legacy APKs. Keep Bluetooth radio OFF via settings_global
        // (bluetooth_on=0) so stock rootfs14 bluetooth@1.1-service.sim never starts or crash-loops.
        MkdirP(injectLayer_ + "/vendor/etc/permissions");
        WriteFile(injectLayer_ + "/vendor/etc/permissions/svbox-handheld-features.xml",
                  "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                  "<permissions>\n"
                  "    <feature name=\"android.hardware.bluetooth\" />\n"
                  "    <feature name=\"android.hardware.bluetooth_le\" />\n"
                  "    <feature name=\"android.hardware.touchscreen.multitouch\" />\n"
                  "    <feature name=\"android.hardware.touchscreen.multitouch.distinct\" />\n"
                  "    <feature name=\"android.hardware.touchscreen.multitouch.jazzhand\" />\n"
                  "    <feature name=\"android.hardware.camera.any\" />\n"
                  "    <feature name=\"android.hardware.camera.front\" />\n"
                  "    <feature name=\"android.hardware.camera.autofocus\" />\n"
                  "    <feature name=\"android.hardware.location.gps\" />\n"
                  "    <feature name=\"android.hardware.sensor.gyroscope\" />\n"
                  "    <feature name=\"android.hardware.sensor.light\" />\n"
                  "    <feature name=\"android.hardware.usb.host\" />\n"
                  "</permissions>\n");
        chmod((injectLayer_ + "/vendor/etc/permissions/svbox-handheld-features.xml").c_str(), 0644);

        MkdirP(injectLayer_ + "/system/usr/idc");
        const std::string idcDst = injectLayer_ + "/system/usr/idc/svbox-touchscreen.idc";
        WriteFile(idcDst,
            "touch.deviceType = touchScreen\n"
            "touch.orientationAware = 1\n"
            "device.internal = 1\n");
        chmod(idcDst.c_str(), 0644);
        for (int slot = 1; slot <= 8; ++slot) {
            const std::string secIdc = injectLayer_ + "/system/usr/idc/svbox-touchscreen-" +
                                       std::to_string(slot) + ".idc";
            WriteFile(secIdc,
                "touch.deviceType = touchScreen\n"
                "touch.orientationAware = 1\n"
                "device.internal = 0\n");
            chmod(secIdc.c_str(), 0644);
        }

        if (!audioHalPath_.empty() && FileExists(audioHalPath_)) {
            MkdirP(injectLayer_ + "/vendor/lib64/hw");
            const std::string dst = injectLayer_ + "/vendor/lib64/hw/audio.primary.default.so";
            if (CopyRegularFile(audioHalPath_, dst)) {
                chmod(dst.c_str(), 0644);
            }
        }
        if (has32Bit_ && !audioHal32Path_.empty() && FileExists(audioHal32Path_)) {
            MkdirP(injectLayer_ + "/vendor/lib/hw");
            const std::string dst = injectLayer_ + "/vendor/lib/hw/audio.primary.default.so";
            if (CopyRegularFile(audioHal32Path_, dst)) {
                chmod(dst.c_str(), 0644);
            }
        }
        if (!sensorsSvcPath_.empty() && FileExists(sensorsSvcPath_)) {
            MkdirP(injectLayer_ + "/vendor/bin/hw");
            const std::string dst = injectLayer_ + "/vendor/bin/hw/svbox-sensors-service";
            if (CopyRegularFile(sensorsSvcPath_, dst)) {
                chmod(dst.c_str(), 0755);
            }
            MkdirP(injectLayer_ + "/vendor/etc/vintf/manifest");
            const std::string xml = injectLayer_ + "/vendor/etc/vintf/manifest/svbox-sensors.xml";
            WriteFile(xml,
                      "<manifest version=\"1.0\" type=\"device\">\n"
                      "    <hal format=\"aidl\">\n"
                      "        <name>android.hardware.sensors</name>\n"
                      "        <version>2</version>\n"
                      "        <fqname>ISensors/default</fqname>\n"
                      "    </hal>\n"
                      "</manifest>\n");
            chmod(xml.c_str(), 0644);
        }
        // Keep overlayfs copies of entry-HAP GPU overrides in sync with ro_file_map
        {
            const std::string grOv = "/data/storage/el1/bundle/libs/arm64/libsvbox_gralloc_ranchu.so";
            if (FileExists(grOv)) {
                MkdirP(injectLayer_ + "/vendor/lib64/hw");
                const std::string dst = injectLayer_ + "/vendor/lib64/hw/gralloc.ranchu.so";
                if (CopyRegularFile(grOv, dst)) chmod(dst.c_str(), 0644);
            }
            const std::string rcOv = "/data/storage/el1/bundle/libs/arm64/libsvbox_renderControl_enc.so";
            if (FileExists(rcOv)) {
                MkdirP(injectLayer_ + "/vendor/lib64");
                const std::string dst = injectLayer_ + "/vendor/lib64/lib_renderControl_enc.so";
                if (CopyRegularFile(rcOv, dst)) chmod(dst.c_str(), 0644);
            }
        }
        // Android 14 Hardware Codec2 HAL -> HarmonyOS AVCodec Kit (OH_VideoDecoder)
        {
            const std::string codec2HostSo = "/data/storage/el1/bundle/libs/arm64/libsvbox_codec2_service.so";
            if (FileExists(codec2HostSo)) {
                MkdirP(injectLayer_ + "/vendor/bin/hw");
                const std::string dst = injectLayer_ + "/vendor/bin/hw/svbox-codec2-service";
                if (CopyRegularFile(codec2HostSo, dst)) {
                    chmod(dst.c_str(), 0755);
                }
                MkdirP(injectLayer_ + "/vendor/etc/vintf/manifest");
                const std::string vintfXml = injectLayer_ + "/vendor/etc/vintf/manifest/svbox-codec2.xml";
                WriteFile(vintfXml,
                          "<manifest version=\"1.0\" type=\"device\">\n"
                          "    <hal format=\"hidl\">\n"
                          "        <name>android.hardware.media.c2</name>\n"
                          "        <transport>hwbinder</transport>\n"
                          "        <fqname>@1.2::IComponentStore/default</fqname>\n"
                          "    </hal>\n"
                          "</manifest>\n");
                chmod(vintfXml.c_str(), 0644);
                const std::string codecsXml = injectLayer_ + "/vendor/etc/media_codecs.xml";
                WriteFile(codecsXml,
                          "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                          "<MediaCodecs>\n"
                          "    <Settings>\n"
                          "        <Setting name=\"max-video-encoder-input-buffers\" value=\"11\" />\n"
                          "    </Settings>\n"
                          "    <Decoders>\n"
                          "        <MediaCodec name=\"c2.svbox.avc.decoder\" type=\"video/avc\" rank=\"1\">\n"
                          "            <Alias name=\"OMX.hisi.video.decoder.avc\" />\n"
                          "            <Limit name=\"size\" min=\"16x16\" max=\"4096x2304\" />\n"
                          "            <Limit name=\"alignment\" value=\"2x2\" />\n"
                          "            <Limit name=\"block-size\" value=\"16x16\" />\n"
                          "            <Limit name=\"block-count\" range=\"1-36864\" />\n"
                          "            <Limit name=\"blocks-per-second\" range=\"1-2211840\" />\n"
                          "            <Limit name=\"bitrate\" range=\"1-120000000\" />\n"
                          "            <Limit name=\"concurrent-instances\" max=\"16\" />\n"
                          "            <Feature name=\"adaptive-playback\" />\n"
                          "        </MediaCodec>\n"
                          "        <MediaCodec name=\"c2.svbox.hevc.decoder\" type=\"video/hevc\" rank=\"1\">\n"
                          "            <Alias name=\"OMX.hisi.video.decoder.hevc\" />\n"
                          "            <Limit name=\"size\" min=\"16x16\" max=\"4096x2304\" />\n"
                          "            <Limit name=\"alignment\" value=\"2x2\" />\n"
                          "            <Limit name=\"block-size\" value=\"8x8\" />\n"
                          "            <Limit name=\"block-count\" range=\"1-147456\" />\n"
                          "            <Limit name=\"blocks-per-second\" range=\"1-8847360\" />\n"
                          "            <Limit name=\"bitrate\" range=\"1-120000000\" />\n"
                          "            <Limit name=\"concurrent-instances\" max=\"16\" />\n"
                          "            <Feature name=\"adaptive-playback\" />\n"
                          "        </MediaCodec>\n"
                          "    </Decoders>\n"
                          "</MediaCodecs>\n");
                chmod(codecsXml.c_str(), 0644);
            }
        }
        int gpuCopied = 0;
        if (useGfx) {
            if (gpuGuestDir_.empty()) {
                logLine("Missing gpu_guest libraries for hardware GPU mode!");
                SetStatus("Missing gpu_guest libraries in HNP");
                running_.store(false);
                return;
            }
            MkdirP(injectLayer_ + "/vendor/lib64/egl");
            MkdirP(injectLayer_ + "/vendor/lib64/hw");
            for (const char* rel : kGuestGpuLibs) {
                const std::string src = gpuGuestDir_ + "/" + rel;
                const std::string dst = injectLayer_ + "/vendor/lib64/" + rel;
                if (!FileExists(src)) {
                    logLine("Missing guest GPU lib: " + src);
                    SetStatus("Missing guest GPU lib: " + std::string(rel));
                    running_.store(false);
                    return;
                }
                if (!CopyRegularFile(src, dst)) {
                    logLine("Failed copying guest GPU lib: " + src + " -> " + dst);
                    SetStatus("Failed staging guest GPU lib");
                    running_.store(false);
                    return;
                }
                chmod(dst.c_str(), 0644);
                ++gpuCopied;
            }
            if (has32Bit_ && !gpuGuest32Dir_.empty()) {
                MkdirP(injectLayer_ + "/vendor/lib/egl");
                MkdirP(injectLayer_ + "/vendor/lib/hw");
                int gpu32Copied = 0;
                for (const char* rel : kGuestGpuLibs) {
                    const std::string src = gpuGuest32Dir_ + "/" + rel;
                    const std::string dst = injectLayer_ + "/vendor/lib/" + rel;
                    if (!FileExists(src)) {
                        logLine("Warning: missing 32-bit guest GPU lib: " + src);
                        continue;
                    }
                    if (CopyRegularFile(src, dst)) {
                        chmod(dst.c_str(), 0644);
                        ++gpu32Copied;
                    }
                }
                logLine("Staged 32-bit guest GPU libs: " + std::to_string(gpu32Copied) + "/14");
            }
        }
        if (!allowRoot) {
            MkdirP(injectLayer_ + "/system/xbin");
            WriteFile(injectLayer_ + "/system/xbin/.wh.su", "");
        }
        // Stage headless WSA-style Host IME APK into /system/app/SvboxHostIme (zero edits to rootfs14)
        bool hasHostIme = false;
        {
            const std::string imeApkSrc =
                pickFirst3(guestBin + "/SvboxHostIme.apk", hnpBin + "/SvboxHostIme.apk",
                           androidDir_ + "/ime_bridge/SvboxHostIme.apk");
            if (FileExists(imeApkSrc)) {
                MkdirP(injectLayer_ + "/system/app/SvboxHostIme");
                const std::string imeDst = injectLayer_ + "/system/app/SvboxHostIme/SvboxHostIme.apk";
                if (CopyRegularFile(imeApkSrc, imeDst)) {
                    chmod(imeDst.c_str(), 0644);
                    hasHostIme = true;
                }
            }
        }
        logLine("Staged injectLayer=" + injectLayer_ + " (gpuLibs=" + std::to_string(gpuCopied) +
                ", audioHal=" + std::to_string(!audioHalPath_.empty()) +
                ", cameraStub=" + std::to_string(!cameraSvcPath_.empty()) +
                ", hostIme=" + std::to_string(hasHostIme) +
                ", root=" + std::to_string(allowRoot) + ")");
    }

    // Start Layer 2 ohos_bridge services (display, evdev touch/kbd/gamepad, OHAudio, USB/serial)
    const std::string logcatPath = (!shareHostDir_.empty() && FileExists(shareHostDir_ + "/enable_fault_log"))
        ? (shareHostDir_ + "/logcat.txt")
        : (logDir + "/logcat.txt");
    logdwThread_ = std::thread(&AndroidRuntime::LogdwLoop, this, sockDir + "/logdw", logcatPath);
    InputBridge::Instance().Start(sockDir + "/input_touch.sock", sockDir + "/input_kbd.sock",
                                  width, height, sockDir + "/input_gamepad.sock", true);
    for (int i = 1; i <= InputBridge::kMaxSecondaryDisplays; ++i) {
        InputBridge::Instance().StartSecondaryTouch(i, sockDir + "/input_touch_" + std::to_string(i) + ".sock");
    }
    {
        std::lock_guard<std::mutex> lk(scrollMu_);
        scrollThreadStop_ = false;
        for (int i = 0; i <= 8; ++i) pendingScroll_[i] = PendingScroll{};
    }
    scrollThread_ = std::thread(&AndroidRuntime::ScrollInjectLoop, this);
    InputBridge::Instance().SetScrollInjectCallback(
        [this](int slot, float nx, float ny, float vscroll, float hscroll) {
            QueueScrollInject(slot, nx, ny, vscroll, hscroll);
        });
    if (enableAudio_.load()) {
        AudioBridge::Instance().Start(ipcDir + "/audio.sock");
    }
    ohos_bridge::AvcodecBridge::Instance().Start(ipcDir + "/avcodec.sock", ipcDir + "/avcodec_status.json");
    UsbBridge::Instance().Start(sockDir + "/usb_001_002.sock", sockDir + "/ttyusb0.sock");
    if (useGfx) {
        HwcRenderer::Instance().ClearWindow();
        if (winSnap) {
            GfxstreamBridge::Instance().SetWindow(winSnap, winWSnap, winHSnap);
        }
        GfxstreamBridge::Instance().SetRefreshRate(targetHz);
        const SvboxGfxMode gfxMode = useVk ? SVBOX_GFX_MODE_VULKAN : SVBOX_GFX_MODE_GLES;
        if (!GfxstreamBridge::Instance().Start(ipcDir + "/gfxstream.sock", width, height, gfxMode)) {
            const std::string err = GfxstreamBridge::Instance().LastError();
            logLine("GfxstreamBridge start failed: " + err);
            SetStatus("GPU init failed: " + err);
            running_.store(false);
            return;
        }
        logLine("GfxstreamBridge started: " + GfxstreamBridge::Instance().RendererName() +
                " (mode=" + gpuModeSnap + ", " + std::to_string(width) + "x" + std::to_string(height) +
                "@" + std::to_string(targetHz) + "Hz)");
    } else {
        GfxstreamBridge::Instance().ClearWindow();
        if (winSnap) {
            HwcRenderer::Instance().SetWindow(winSnap, winWSnap, winHSnap);
        }
        HwcRenderer::Instance().Start(ipcDir + "/hwcomposer.sock", width, height);
    }
    WaitForFile(sockDir + "/input_touch.sock", 500);
    WaitForFile(sockDir + "/input_kbd.sock", 500);
    WaitForFile(sockDir + "/input_gamepad.sock", 500);
    WaitForFile(sockDir + "/usb_001_002.sock", 500);
    WaitForFile(sockDir + "/ttyusb0.sock", 500);
    {
        char vaDiag[960] = {};
        FormatSvboxVaMapsDiag(vaDiag, sizeof(vaDiag));
        OH_LOG_WARN(LOG_APP, "Pre-spawn VA diag (pid=%{public}d): %{public}s",
                    static_cast<int>(getpid()), vaDiag);
    }

    // 3. Start servicemanager & hwservicemanager
    auto runSvbox = [&](const std::string& tag,
                        const std::vector<std::string>& guestCmd,
                        bool nullStdio = false,
                        const std::vector<int>& keepFds = {}) {
        auto args = BaseSvboxArgs();
        // Separate leading svbox flags (e.g. "-e", "K=V") from guest binary with "--"
        // so svbox's /proc/<pid>/cmdline virtualizer strips loader flags cleanly.
        size_t i = 0;
        bool hasSep = false;
        while (i < guestCmd.size()) {
            if (guestCmd[i] == "--") {
                hasSep = true;
                break;
            }
            if (guestCmd[i] == "-e" && i + 1 < guestCmd.size()) {
                args.push_back(guestCmd[i]);
                args.push_back(guestCmd[i + 1]);
                i += 2;
                continue;
            }
            if (guestCmd[i] == "--no-inline-patch") {
                args.push_back(guestCmd[i]);
                i += 1;
                continue;
            }
            if (guestCmd[i] == "--no-inline-patch-prefix" && i + 1 < guestCmd.size()) {
                args.push_back(guestCmd[i]);
                args.push_back(guestCmd[i + 1]);
                i += 2;
                continue;
            }
            break;
        }
        if (!hasSep && i < guestCmd.size()) {
            args.push_back("--");
        }
        args.insert(args.end(), guestCmd.begin() + static_cast<std::ptrdiff_t>(i), guestCmd.end());
        return Spawn(args, nullStdio, nullStdio ? "" : (logDir + "/" + tag + ".log"), keepFds);
    };

    // Persistent cross-boot SVC-site scan cache symlinked into mount_scratch
    {
        const std::string persistCacheDir = dataBase_ + "/cache";
        MkdirP(persistCacheDir);
        const std::string persistSvcCache = persistCacheDir + "/svbox_svc_cache";
        const std::string scratchSvcCache = runBase_ + "/tmpfs/.svbox_svc_cache";
        struct stat st = {};
        if (lstat(scratchSvcCache.c_str(), &st) != 0) {
            (void)symlink(persistSvcCache.c_str(), scratchSvcCache.c_str());
        }
    }

    // Sanitize persistent owner.db against host-recycled inodes in runBase_ (especially
    // /dev/__properties__/*, /dev/socket/*, inject_layer/*, sys_fs_bpf/*) and linkerconfig cache.
    {
        int cleared = ForgetOwnerDbTree(dataBase_ + "/owner.db",
                                        { runBase_, dataBase_ + "/cache/linkerconfig_a14" });
        if (cleared > 0) {
            logLine("OwnerDb sanitized: cleared " + std::to_string(cleared) + " stale ephemeral inode records");
        }
    }

    // Enable Launcher3 Home/App-Drawer rotation so landscape emulator mode renders full-width
    // 16:9 Home & App Drawer instead of Android 14 orientation-letterboxing Launcher3 into a
    // narrow 405px portrait pillar. Patch existing XML in-place to preserve owner.db inode/UID.
    {
        const std::string lPrefsDir = dataBase_ + "/data/data/com.android.launcher3/shared_prefs";
        for (const char* fn : { "com.android.launcher3.prefs.xml", "com.android.launcher3.device.prefs.xml" }) {
            const std::string p = lPrefsDir + "/" + fn;
            if (!FileExists(p)) continue;
            std::ifstream in(p);
            if (!in) continue;
            std::string xml((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            in.close();
            if (xml.find("name=\"pref_allowRotation\" value=\"true\"") != std::string::npos) continue;
            size_t posFalse = xml.find("name=\"pref_allowRotation\" value=\"false\"");
            if (posFalse != std::string::npos) {
                xml.replace(posFalse, std::strlen("name=\"pref_allowRotation\" value=\"false\""),
                            "name=\"pref_allowRotation\" value=\"true\"");
            } else {
                size_t closeTag = xml.rfind("</map>");
                if (closeTag == std::string::npos) continue;
                xml.insert(closeTag, "    <boolean name=\"pref_allowRotation\" value=\"true\" />\n");
            }
            int fd = open(p.c_str(), O_WRONLY | O_TRUNC);
            if (fd >= 0) {
                (void)write(fd, xml.data(), xml.size());
                close(fd);
            }
        }
    }

    // 2.5 Generate Android 14 /linkerconfig/* directly into persistent cache dir (all files + apex.libraries.config.txt)
    {
        const std::string lcDir = dataBase_ + "/cache/linkerconfig_a14";
        const std::string lcFile = lcDir + "/ld.config.txt";
        const std::string lcApex = lcDir + "/apex.libraries.config.txt";
        const std::string lcSig = lcDir + "/.sig";
        MkdirP(lcDir);
        struct stat bpSt = {}, apSt = {};
        stat((rootfs_ + "/system/build.prop").c_str(), &bpSt);
        stat((runBase_ + "/apex-info-list.xml").c_str(), &apSt);
        const std::string curSig = std::to_string(bpSt.st_size) + ":" +
                                   std::to_string(bpSt.st_mtime) + ":" +
                                   std::to_string(apSt.st_size) + "\n";
        std::string savedSig;
        {
            int sfd = open(lcSig.c_str(), O_RDONLY);
            if (sfd >= 0) {
                char buf[128] = {};
                ssize_t n = read(sfd, buf, sizeof(buf) - 1);
                if (n > 0) savedSig.assign(buf, static_cast<size_t>(n));
                close(sfd);
            }
        }
        bool cacheHit = (savedSig == curSig && FileExists(lcFile) && FileExists(lcApex));
        if (!cacheHit) {
            SetStatus("Generating Android 14 linkerconfig...");
            pid_t lcPid = runSvbox("linkerconfig",
                                   { "apex/com.android.runtime/bin/linkerconfig", "--target", "/linkerconfig" });
            if (lcPid > 0) {
                int st = 0;
                waitpid(lcPid, &st, 0);
            }
            if (FileExists(lcFile) && FileExists(lcApex)) {
                WriteFile(lcSig, curSig);
            }
        }
        chmod(lcDir.c_str(), 0755);
        chmod(lcFile.c_str(), 0644);
        chmod(lcApex.c_str(), 0644);
        // Diagnostic: check whether sandbox rootfs preserves symlinks for linker64/libc.so
        {
            struct stat lst1 = {}, lst2 = {};
            int r1 = lstat((rootfs_ + "/system/bin/linker64").c_str(), &lst1);
            int r2 = lstat((rootfs_ + "/system/lib64/libc.so").c_str(), &lst2);
            std::string linkDiag = "Rootfs link check: linker64(r=" + std::to_string(r1) + ",islnk=" +
                    std::to_string(r1 == 0 && S_ISLNK(lst1.st_mode)) + ",mode=" +
                    std::to_string(r1 == 0 ? static_cast<int>(lst1.st_mode & 0777) : 0) +
                    ") libc64(r=" + std::to_string(r2) +
                    ",islnk=" + std::to_string(r2 == 0 && S_ISLNK(lst2.st_mode)) + ")";
            if (has32Bit_) {
                struct stat lst3 = {}, lst4 = {};
                int r3 = lstat((rootfs_ + "/system/bin/linker").c_str(), &lst3);
                int r4 = lstat((rootfs_ + "/system/lib/libc.so").c_str(), &lst4);
                linkDiag += " linker32(r=" + std::to_string(r3) + ",islnk=" +
                            std::to_string(r3 == 0 && S_ISLNK(lst3.st_mode)) + ",mode=" +
                            std::to_string(r3 == 0 ? static_cast<int>(lst3.st_mode & 0777) : 0) +
                            ") libc32(r=" + std::to_string(r4) + ",islnk=" +
                            std::to_string(r4 == 0 && S_ISLNK(lst4.st_mode)) + ")";
            }
            logLine(linkDiag);
            // If sandbox extracted symlinks as regular files, ensure linker64 resolves
            // libc/libdl/libm from canonical /apex/com.android.runtime/${LIB}/bionic first.
            if (r2 == 0 && !S_ISLNK(lst2.st_mode)) {
                std::ifstream lin(lcFile);
                std::string lcontent((std::istreambuf_iterator<char>(lin)), std::istreambuf_iterator<char>());
                lin.close();
                const std::string needle = "namespace.default.search.paths = /system/${LIB}";
                const std::string repl =
                    "namespace.default.search.paths = /apex/com.android.runtime/${LIB}/bionic\n"
                    "namespace.default.search.paths += /system/${LIB}";
                if (lcontent.find("/apex/com.android.runtime/${LIB}/bionic\nnamespace.default.search.paths += /system/${LIB}") == std::string::npos) {
                    size_t p = 0;
                    int patched = 0;
                    while ((p = lcontent.find(needle, p)) != std::string::npos) {
                        lcontent.replace(p, needle.size(), repl);
                        p += repl.size();
                        patched++;
                    }
                    if (patched > 0) {
                        WriteFile(lcFile, lcontent);
                        chmod(lcFile.c_str(), 0644);
                        logLine("Patched ld.config.txt default search.paths -> /apex/com.android.runtime/${LIB}/bionic first (" +
                                std::to_string(patched) + " sections)");
                    }
                }
            }
        }
        struct stat lcSt = {};
        int r = stat(lcFile.c_str(), &lcSt);
        logLine("Android 14 linkerconfig " + std::string(cacheHit ? "cached" : "generated") +
                ": stat=" + std::to_string(r) +
                " size=" + std::to_string(lcSt.st_size) + " mode=" + std::to_string(lcSt.st_mode));
    }

    SetStatus("Starting servicemanager & graphics HALs...");
    runSvbox("servicemanager", { "system/bin/servicemanager" });
    if (!SleepCancelableMs(40)) return;
    runSvbox("hwservicemanager", { "system/bin/hwservicemanager" });
    if (!SleepCancelableMs(80)) return;

    const std::string sfLdPath =
        "LD_LIBRARY_PATH=/system/lib64:/system_ext/lib64:/product/lib64:"
        "/vendor/lib64:/vendor/lib64/egl:/vendor/lib64/hw:"
        "/apex/com.android.vndk.v34/lib64:/apex/com.android.vndk.current/lib64:"
        "/apex/com.android.art/lib64:/apex/com.android.adbd/lib64:"
        "/apex/com.android.runtime/lib64:/apex/com.android.runtime/lib64/bionic:"
        "/apex/com.android.os.statsd/lib64:/apex/com.android.conscrypt/lib64:"
        "/apex/com.android.i18n/lib64:/apex/com.android.media/lib64:"
        "/apex/com.android.media.swcodec/lib64:/apex/com.android.neuralnetworks/lib64:"
        "/apex/com.android.resolv/lib64:/apex/com.android.tethering/lib64";
    const std::string sfLdPath32 =
        "LD_LIBRARY_PATH=/system/lib:/system_ext/lib:/product/lib:"
        "/vendor/lib:/vendor/lib/egl:/vendor/lib/hw:"
        "/apex/com.android.vndk.v34/lib:/apex/com.android.vndk.current/lib:"
        "/apex/com.android.art/lib:/apex/com.android.adbd/lib:"
        "/apex/com.android.runtime/lib:/apex/com.android.runtime/lib/bionic:"
        "/apex/com.android.os.statsd/lib:/apex/com.android.conscrypt/lib:"
        "/apex/com.android.i18n/lib:/apex/com.android.media/lib:"
        "/apex/com.android.media.swcodec/lib:/apex/com.android.neuralnetworks/lib:"
        "/apex/com.android.resolv/lib:/apex/com.android.tethering/lib";

    // 4. Graphics HALs
    runSvbox("hidl_alloc", { "-e", sfLdPath, "system/bin/hw/android.hidl.allocator@1.0-service" });
    if (!SleepCancelableMs(20)) return;
    runSvbox("gralloc", { "-e", sfLdPath, "vendor/bin/hw/android.hardware.graphics.allocator@2.0-service" });
    if (!SleepCancelableMs(30)) return;
    runSvbox("hwcomposer", { "-e", sfLdPath, "vendor/bin/hw/android.hardware.graphics.composer@2.1-service" });
    if (useGfx) {
        if (!SleepCancelableMs(100)) return;
    } else {
        WaitForFile(ipcDir + "/hwcomposer.sock", 1500);
    }
    if (!running_.load()) return;

    // 5. SurfaceFlinger
    SetStatus("Starting SurfaceFlinger (" + gpuModeSnap + " · " +
              std::to_string(width) + "x" + std::to_string(height) + "@" +
              std::to_string(targetHz) + "Hz)...");
    runSvbox("surfaceflinger", { "-e", sfLdPath, "system/bin/surfaceflinger" });
    if (useGfx) {
        WaitForConditionMs(3000, []() { return GfxstreamBridge::Instance().IsConnected(); });
    } else {
        WaitForConditionMs(1500, []() { return HwcRenderer::Instance().IsConnected(); });
    }
    if (!running_.load()) return;

    if (mode == "bootanim") {
        SetStatus("Running Android 14 BootAnimation -> XComponent");
        runSvbox("bootanimation", { "-e", sfLdPath, "system/bin/bootanimation" });
    } else {
        SetStatus("Starting Android 14 services + Zygote64...");
        lmkdThread_ = std::thread(&AndroidRuntime::LmkdLoop, this, sockDir + "/lmkd");
        int dnsFd = MakeListenUnix(sockDir + "/dnsproxyd");
        int mdnsFd = MakeListenUnix(sockDir + "/mdns");
        {
            std::lock_guard<std::mutex> lk(procMu_);
            if (dnsFd >= 0) {
                ownedFds_.push_back(dnsFd);
                dnsListenFd_ = dnsFd;
            }
            if (mdnsFd >= 0) ownedFds_.push_back(mdnsFd);
        }
        if (dnsFd >= 0) {
            dnsThread_ = std::thread(&AndroidRuntime::DnsProxyLoop, this, dnsFd);
        }
        const bool useRealAudio = !audioHalPath_.empty() && FileExists(audioHalPath_) &&
                                  FileExists(rootfs_ + "/vendor/bin/hw/android.hardware.audio.service");
        if (useSignedHsp || FileExists(netd)) {
            std::string netdCmd = (useSignedHsp && !FileExists(netd)) ? "svbox-netd" : netd;
            std::vector<std::string> netdArgs = { netdCmd, sockDir + "/binder.sock", "--data-dir", dataBase_ };
            if (!netSockPath_.empty()) {
                netdArgs.push_back("--net-sock");
                netdArgs.push_back(netSockPath_);
                netdArgs.push_back("--fwmark-sock");
                netdArgs.push_back(sockDir + "/fwmarkd");
            }
            if (useRealAudio) netdArgs.push_back("--no-audio-stubs");
            Spawn(netdArgs, false, logDir + "/netd.log");
            if (!netSockPath_.empty()) {
                WaitForFile(sockDir + "/fwmarkd", 1000);
            }
        }
        auto launchPaced = [&](const std::string& tag, const std::vector<std::string>& cmd) {
            runSvbox(tag, cmd);
            SleepCancelableMs(8);
        };
        if (useRealAudio) {
            const bool audioHalIs32 = IsElf32Binary(rootfs_ + "/vendor/bin/hw/android.hardware.audio.service");
            launchPaced("audio_hal", { "-e", audioHalIs32 ? sfLdPath32 : sfLdPath,
                                       "vendor/bin/hw/android.hardware.audio.service" });
            SleepCancelableMs(audioHalIs32 ? 200 : 80);
            launchPaced("audioserver", { "-e", sfLdPath, "system/bin/audioserver" });
        }
        if (FileExists(rootfs_ + "/system/bin/cameraserver")) {
            launchPaced("cameraserver", { "-e", sfLdPath, "system/bin/cameraserver" });
        }
        if (FileExists(rootfs_ + "/system/bin/mediaextractor")) {
            launchPaced("mediaextractor", { "system/bin/mediaextractor" });
        }
        if (FileExists(rootfs_ + "/vendor/bin/hw/android.hardware.media.omx@1.0-service")) {
            const bool omxIs32 = IsElf32Binary(rootfs_ + "/vendor/bin/hw/android.hardware.media.omx@1.0-service");
            launchPaced("media_omx", { "-e", omxIs32 ? sfLdPath32 : sfLdPath,
                                       "vendor/bin/hw/android.hardware.media.omx@1.0-service" });
            SleepCancelableMs(omxIs32 ? 120 : 40);
        }
        if (FileExists(rootfs_ + "/system/bin/mediaserver")) {
            launchPaced("mediaserver", { "system/bin/mediaserver" });
        }
        {
            const std::string wvFlags = dataBase_ + "/data/local/tmp/webview-command-line";
            if (useSignedHsp) {
                MkdirP(dataBase_ + "/data/local/tmp");
                WriteFile(wvFlags, "chrome --js-flags=--jitless\n");
                chmod(wvFlags.c_str(), 0644);
            } else {
                unlink(wvFlags.c_str());
            }
        }
        // Native Android 14 64-bit adbd on TCP 127.0.0.1:5555 (only when root/debug is enabled)
        if (allowRoot && FileExists(rootfs_ + "/system/apex/com.android.adbd/bin/adbd")) {
            int adbdFd = MakeListenUnix(sockDir + "/adbd", SOCK_SEQPACKET, 0666);
            if (adbdFd >= 0) {
                std::lock_guard<std::mutex> lk(procMu_);
                ownedFds_.push_back(adbdFd);
            }
            ForgetOwnerDbTree(dataBase_ + "/owner.db", { sockDir });
            std::vector<std::string> adbdCmd;
            if (adbdFd >= 0) {
                adbdCmd.push_back("-e");
                adbdCmd.push_back("ANDROID_SOCKET_adbd=" + std::to_string(adbdFd));
            }
            adbdCmd.push_back("--");
            adbdCmd.push_back("system/bin/sh");
            adbdCmd.push_back("-c");
            adbdCmd.push_back("exec /apex/com.android.adbd/bin/adbd --root_seclabel=u:r:su:s0");
            runSvbox("adbd", adbdCmd, false,
                     adbdFd >= 0 ? std::vector<int>{ adbdFd } : std::vector<int>{});
            SleepCancelableMs(30);
        }
        // Android 14 ART Service daemon (artd) for PackageManager / dexopt / pm install.
        // artd uses AServiceManager_registerLazyService and self-exits when idle if no client holds
        // a binder reference; supervise it so it stays available until SvboxWmAgent pins "artd".
        if (FileExists(rootfs_ + "/system/apex/com.android.art/bin/artd")) {
            pid_t artdPid = runSvbox("artd", { "-e", sfLdPath, "apex/com.android.art/bin/artd" });
            SleepCancelableMs(8);
            if (artdThread_.joinable()) {
                artdThread_.join();
            }
            artdThread_ = std::thread([this, artdPid, sfLdPath, logDir]() {
                pid_t curPid = artdPid;
                int respawns = 0;
                while (running_.load() && curPid > 0) {
                    if (!SleepCancelableMs(500)) break;
                    if (!running_.load()) break;
                    int st = 0;
                    pid_t r = waitpid(curPid, &st, WNOHANG);
                    if (r == curPid || (r < 0 && errno == ECHILD)) {
                        if (!running_.load()) break;
                        if (respawns >= 20) {
                            OH_LOG_WARN(LOG_APP, "artd exited too many times (%d); stopping supervisor", respawns);
                            break;
                        }
                        ++respawns;
                        if (!SleepCancelableMs(1000)) break;
                        if (!running_.load()) break;
                        std::vector<std::string> argv = BaseSvboxArgs();
                        argv.push_back("-e");
                        argv.push_back(sfLdPath);
                        argv.push_back("--");
                        argv.push_back("apex/com.android.art/bin/artd");
                        curPid = Spawn(argv, true, logDir + "/artd.log");
                        if (curPid <= 0) {
                            OH_LOG_ERROR(LOG_APP, "artd respawn failed");
                            break;
                        }
                    }
                }
            });
        }
        // Android 14 Hardware Codec2 HAL (android.hardware.media.c2@1.2::IComponentStore/default -> HarmonyOS AVCodec VPU).
        if (FileExists(injectLayer_ + "/vendor/bin/hw/svbox-codec2-service")) {
            const std::string c2LdPath =
                "LD_LIBRARY_PATH=/system/lib64:/vendor/lib64:/apex/com.android.media.swcodec/lib64";
            pid_t hwPid = runSvbox("svbox_codec2", { "-e", c2LdPath, "vendor/bin/hw/svbox-codec2-service" });
            SleepCancelableMs(15);
            if (hwcodecThread_.joinable()) {
                hwcodecThread_.join();
            }
            hwcodecThread_ = std::thread([this, hwPid, logDir, c2LdPath]() {
                pid_t curPid = hwPid;
                int respawns = 0;
                while (running_.load() && curPid > 0) {
                    if (!SleepCancelableMs(300)) break;
                    if (!running_.load()) break;
                    int st = 0;
                    pid_t r = waitpid(curPid, &st, WNOHANG);
                    if (r == curPid || (r < 0 && errno == ECHILD)) {
                        if (!running_.load()) break;
                        if (respawns >= 10) {
                            OH_LOG_WARN(LOG_APP, "svbox-codec2-service exited too many times (%d); stopping supervisor", respawns);
                            break;
                        }
                        ++respawns;
                        OH_LOG_WARN(LOG_APP, "svbox-codec2-service (pid=%{public}d, status=0x%{public}x) exited; respawning (#%{public}d)",
                                    static_cast<int>(curPid), st, respawns);
                        if (!SleepCancelableMs(500)) break;
                        if (!running_.load()) break;
                        std::vector<std::string> argv = BaseSvboxArgs();
                        argv.push_back("-e");
                        argv.push_back(c2LdPath);
                        argv.push_back("--");
                        argv.push_back("vendor/bin/hw/svbox-codec2-service");
                        curPid = Spawn(argv, true, logDir + "/svbox_codec2.log");
                        if (curPid <= 0) break;
                    }
                }
            });
        }
        // Android 14 software Codec2 HAL (android.hardware.media.c2@1.0::IComponentStore/software).
        // Prevents StorageManagerService's MediaCodecList init from deadlocking its Handler thread
        // before H_BOOT_COMPLETED / H_COMPLETE_UNLOCK_USER / emulated;0 auto-mount.
        // Supervised like Android init so any unexpected codec crash recovers cleanly within 1s.
        if (FileExists(rootfs_ + "/system/apex/com.android.media.swcodec/bin/mediaswcodec")) {
            pid_t swPid = runSvbox("mediaswcodec", { "apex/com.android.media.swcodec/bin/mediaswcodec" });
            SleepCancelableMs(8);
            if (swcodecThread_.joinable()) {
                swcodecThread_.join();
            }
            swcodecThread_ = std::thread([this, swPid, logDir]() {
                pid_t curPid = swPid;
                int respawns = 0;
                while (running_.load() && curPid > 0) {
                    if (!SleepCancelableMs(300)) break;
                    if (!running_.load()) break;
                    int st = 0;
                    pid_t r = waitpid(curPid, &st, WNOHANG);
                    if (r == curPid || (r < 0 && errno == ECHILD)) {
                        if (!running_.load()) break;
                        if (respawns >= 10) {
                            OH_LOG_WARN(LOG_APP, "mediaswcodec exited too many times (%d); stopping supervisor", respawns);
                            break;
                        }
                        ++respawns;
                        OH_LOG_WARN(LOG_APP, "mediaswcodec (pid=%{public}d, status=0x%{public}x) exited; respawning (#%{public}d)",
                                    static_cast<int>(curPid), st, respawns);
                        if (!SleepCancelableMs(500)) break;
                        if (!running_.load()) break;
                        std::vector<std::string> argv = BaseSvboxArgs();
                        argv.push_back("--");
                        argv.push_back("apex/com.android.media.swcodec/bin/mediaswcodec");
                        curPid = Spawn(argv, true, logDir + "/mediaswcodec.log");
                        if (curPid <= 0) {
                            OH_LOG_ERROR(LOG_APP, "mediaswcodec respawn failed");
                            break;
                        }
                    }
                }
            });
        }
        launchPaced("installd", { "-e", sfLdPath, "system/bin/installd" });
        launchPaced("storaged", { "-e", sfLdPath, "system/bin/storaged" });
        launchPaced("idmap2d", { "-e", sfLdPath, "system/bin/idmap2d" });
        if (FileExists(rootfs_ + "/system/bin/gpuservice")) {
            launchPaced("gpuservice", { "-e", sfLdPath, "system/bin/gpuservice" });
        }
        if (FileExists(rootfs_ + "/system/bin/keystore2")) {
            // Auto-heal corrupted keystore2 SQLite DB left by abrupt force-stop/power-loss,
            // which otherwise causes keystore2 panic (SQLITE3 Error 26) and hangs TrustManagerService on boot.
            const std::string ksDb = dataBase_ + "/data/misc/keystore/persistent.sqlite";
            struct stat ksSt{};
            if (stat(ksDb.c_str(), &ksSt) == 0 && ksSt.st_size > 0) {
                char hdr[16] = {};
                int kfd = open(ksDb.c_str(), O_RDONLY | O_CLOEXEC);
                ssize_t kr = (kfd >= 0) ? read(kfd, hdr, sizeof(hdr)) : -1;
                if (kfd >= 0) close(kfd);
                if (kr != 16 || std::memcmp(hdr, "SQLite format 3\0", 16) != 0) {
                    OH_LOG_WARN(LOG_APP, "Corrupted keystore2 DB detected (%s, size=%lld); resetting for clean boot",
                                ksDb.c_str(), static_cast<long long>(ksSt.st_size));
                    unlink(ksDb.c_str());
                    unlink((ksDb + "-wal").c_str());
                    unlink((ksDb + "-shm").c_str());
                    unlink((ksDb + "-journal").c_str());
                }
            }
            launchPaced("keystore2", { "-e", sfLdPath, "system/bin/keystore2", "/data/misc/keystore" });
        }
        if (FileExists(rootfs_ + "/system/bin/credstore")) {
            launchPaced("credstore", { "-e", sfLdPath, "system/bin/credstore", "/data/misc/credstore" });
        }
        // Note: 'vold' (android.os.IVold) is served FUSE-less by svbox-netd directly over
        // svbox's bind-mounted /storage/emulated/0 <-> /data/media/0 (HarmonyOS PC kernel
        // has no /dev/fuse, which caused stock system/bin/vold to fail mounting emulated;0).
        // Note: android.system.suspend.ISystemSuspend/default is also served by svbox-netd
        // (avoids Scudo double-free in stock android.system.suspend-service on virtual /sys/power).
        launchPaced("power", { "-e", sfLdPath, "vendor/bin/hw/android.hardware.power-service.example" });
        launchPaced("health", { "-e", sfLdPath, "vendor/bin/hw/android.hardware.health-service.example" });
        launchPaced("gatekeeper", { "-e", sfLdPath, "vendor/bin/hw/android.hardware.gatekeeper@1.0-service.software" });
        launchPaced("gatekeeperd", { "-e", sfLdPath, "system/bin/gatekeeperd", "/data/misc/gatekeeper" });
        launchPaced("keymaster", { "-e", sfLdPath, "vendor/bin/hw/android.hardware.keymaster@4.1-service" });
        if (FileExists(rootfs_ + "/vendor/bin/hw/android.hardware.thermal@2.0-service.mock")) {
            launchPaced("thermal", { "-e", sfLdPath, "vendor/bin/hw/android.hardware.thermal@2.0-service.mock" });
        }
        if (FileExists(injectLayer_ + "/vendor/bin/hw/svbox-sensors-service")) {
            launchPaced("sensors", { "-e", sfLdPath, "vendor/bin/hw/svbox-sensors-service" });
        }
        // Note: stock vendor/bin/hw/android.hardware.bluetooth@1.1-service.sim has an upstream
        // compile-time ABI bug in initialize_impl() (optional<Address> offset 16 vs 32) causing
        // unconditional SIGABRT; Bluetooth feature is cleanly declared unavailable above.
        bootanimPid_.store(runSvbox("bootanimation", { "-e", sfLdPath, "system/bin/bootanimation" }));
        if (!SleepCancelableMs(40)) return;

        int zfd = MakeListenUnix(sockDir + "/zygote");
        int ufd = MakeListenUnix(sockDir + "/usap_pool_primary");
        int z32fd = has32Bit_ ? MakeListenUnix(sockDir + "/zygote_secondary") : -1;
        int u32fd = has32Bit_ ? MakeListenUnix(sockDir + "/usap_pool_secondary") : -1;
        {
            std::lock_guard<std::mutex> lk(procMu_);
            if (zfd >= 0) ownedFds_.push_back(zfd);
            if (ufd >= 0) ownedFds_.push_back(ufd);
            if (z32fd >= 0) ownedFds_.push_back(z32fd);
            if (u32fd >= 0) ownedFds_.push_back(u32fd);
        }
        ForgetOwnerDbTree(dataBase_ + "/owner.db", { sockDir, propDir });

        // Keep adaptive contract (EXPERIENCE_LOG §11.10): system daemons keep inline-patch speed
        // while zygote64 and all forked Android apps run with --no-inline-patch (pure seccomp,
        // zero code-segment patching of libc/libhwui/libskia/app .so) so apps like Bilibili
        // never render blank/incomplete UI or trip integrity checks.
        std::vector<std::string> zygCmd;
        if (syscallModeSnap == "adaptive") {
            zygCmd.push_back("--no-inline-patch");
        }
        zygCmd.insert(zygCmd.end(), {
            "-e", "ANDROID_SOCKET_zygote=" + std::to_string(zfd),
            "-e", "ANDROID_SOCKET_usap_pool_primary=" + std::to_string(ufd),
            "system/bin/app_process64",
            "-Xzygote", "/system/bin",
            "--zygote", "--start-system-server", "--socket-name=zygote"
        });
        pid_t zygPid = runSvbox("zygote64", zygCmd, true, { zfd, ufd });
        zygotePid_.store(zygPid);
        if (has32Bit_ && z32fd >= 0 && u32fd >= 0) {
            std::vector<std::string> zyg32Cmd;
            // Let svbox choose inline-patching automatically: qemu-arm stays
            // inline-patched for fast syscall dispatch, while compat32
            // translators (which rely on exact svc PCs for signal restart
            // tables) automatically opt into seccomp-backstop in Layer 1.
            zyg32Cmd.insert(zyg32Cmd.end(), {
                "-e", "ANDROID_SOCKET_zygote_secondary=" + std::to_string(z32fd),
                "-e", "ANDROID_SOCKET_usap_pool_secondary=" + std::to_string(u32fd),
                "system/bin/app_process32",
                "-Xzygote", "/system/bin",
                "--zygote", "--socket-name=zygote_secondary", "--enable-lazy-preload"
            });
            pid_t zyg32Pid = runSvbox("zygote32", zyg32Cmd, true, { z32fd, u32fd });
            zygote32Pid_.store(zyg32Pid);
            logLine("Spawned zygote32 (pid=" + std::to_string(zyg32Pid) + ") via " +
                    qemuArmPath_ + " (" + arm32BinfmtFlags_ + ")");
        }
        SetStatus("Booting Full Android 14 (" + std::to_string(width) + "x" + std::to_string(height) +
                  "@" + std::to_string(targetHz) + "Hz · Zygote64 -> system_server -> Launcher3)...");

        // Stage svbox-wm-agent.jar + libsvbox_wm_jni.so under /data/local/tmp/svbox_wm
        // (permitted by Android 14 libnativeloader clns-1 namespace) and launch once system_server is up.
        const std::string wmJarSrc =
            pickFirst3(guestBin + "/svbox-wm-agent.jar", hnpBin + "/svbox-wm-agent.jar",
                       androidDir_ + "/wm_agent/svbox-wm-agent.jar");
        const std::string wmJniSrc =
            pickFirst3(guestBin + "/libsvbox_wm_jni.so", hnpBin + "/libsvbox_wm_jni.so",
                       androidDir_ + "/wm_agent/libsvbox_wm_jni.so");
        const std::string wmGuestHostDir = dataBase_ + "/data/local/tmp/svbox_wm";
        MkdirP(wmGuestHostDir);
        bool hasWmAgent = false;
        if (FileExists(wmJarSrc) && FileExists(wmJniSrc)) {
            if (CopyRegularFile(wmJarSrc, wmGuestHostDir + "/svbox-wm-agent.jar") &&
                CopyRegularFile(wmJniSrc, wmGuestHostDir + "/libsvbox_wm_jni.so")) {
                chmod((wmGuestHostDir + "/svbox-wm-agent.jar").c_str(), 0644);
                chmod((wmGuestHostDir + "/libsvbox_wm_jni.so").c_str(), 0755);
                ForgetOwnerDbTree(dataBase_ + "/owner.db", { wmGuestHostDir });
                hasWmAgent = true;
            }
        }
        const std::string wmSockCopy = ipcDir + "/wm_agent.sock";
        const std::string postGmsMode = GmsMode();
        const bool gmsActive = (postGmsMode == "microg")
            ? !microgLayerDir_.empty()
            : (enableGms_.load() && !gmsLayerDir_.empty());
        const uint32_t memTierPost = memLimitMb_.load();
        const int maxCachedProcs = (memTierPost <= 2048) ? 8
                                 : (memTierPost <= 4096) ? 12
                                 : (memTierPost <= 6144) ? 16 : 24;
        std::thread([this, zygPid, zygCmd, zfd, ufd, targetHz, allowRoot, hasWmAgent, gmsActive, maxCachedProcs, wmSockCopy, logDir]() mutable {
            int zygRetries = 0;
            auto checkZygoteDead = [&]() -> bool {
                if (zygPid <= 0 || !running_.load()) return false;
                int zst = 0;
                pid_t wr = waitpid(zygPid, &zst, WNOHANG);
                if (wr == zygPid || (kill(zygPid, 0) != 0 && errno == ESRCH)) {
                    std::vector<std::string> hits;
                    {
                        std::ifstream lf(logDir + "/logcat.txt");
                        std::string ln;
                        int contextAfter = 0;
                        while (std::getline(lf, ln)) {
                            bool match = (ln.find("FATAL EXCEPTION") != std::string::npos ||
                                          ln.find("ZygoteFailure") != std::string::npos ||
                                          ln.find("CANNOT LINK") != std::string::npos ||
                                          ln.find("System zygote died") != std::string::npos ||
                                          ln.find("Caused by:") != std::string::npos ||
                                          ln.find("Check failed") != std::string::npos);
                            if (match) {
                                contextAfter = 18;
                            }
                            if (match || contextAfter > 0) {
                                hits.push_back(ln);
                                if (hits.size() > 40) hits.erase(hits.begin());
                                if (!match && contextAfter > 0) contextAfter--;
                            }
                        }
                    }
                    if (hits.empty()) {
                        std::ifstream lf2(logDir + "/logcat.txt");
                        std::string ln;
                        while (std::getline(lf2, ln)) {
                            if (ln.find("cutils-trace") != std::string::npos ||
                                ln.find("APM_AudioPolicyManager") != std::string::npos ||
                                ln.find("option[") != std::string::npos) {
                                continue;
                            }
                            hits.push_back(ln);
                            if (hits.size() > 30) hits.erase(hits.begin());
                        }
                    }
                    if (hits.empty()) {
                        for (const char* extraLog : {"/servicemanager.log", "/mediaswcodec.log", "/logd.log"}) {
                            std::ifstream ef(logDir + extraLog);
                            std::string eln;
                            while (std::getline(ef, eln)) {
                                if (!eln.empty()) hits.push_back(std::string(extraLog + 1) + ": " + eln);
                                if (hits.size() >= 12) break;
                            }
                            if (!hits.empty()) break;
                        }
                    }
                    OH_LOG_ERROR(LOG_APP, "Zygote64 (pid=%{public}d) exited unexpectedly during boot (status=0x%{public}x, retry=%{public}d, lines=%{public}zu)",
                                 static_cast<int>(zygPid), zst, zygRetries, hits.size());
                    {
                        std::string chunk;
                        int chunkIdx = 0;
                        for (const auto& h : hits) {
                            if (chunk.size() + h.size() + 3 > 760 && !chunk.empty()) {
                                OH_LOG_ERROR(LOG_APP, "Zygote64 crash[%d]: %{public}s", chunkIdx++, chunk.c_str());
                                chunk.clear();
                            }
                            chunk += h + " | ";
                        }
                        if (!chunk.empty()) {
                            OH_LOG_ERROR(LOG_APP, "Zygote64 crash[%d]: %{public}s", chunkIdx++, chunk.c_str());
                        }
                    }
                    if (zygRetries < 2 && running_.load() && zfd >= 0 && ufd >= 0) {
                        zygRetries++;
                        if (!SleepCancelableMs(400)) return true;
                        std::vector<std::string> retryArgv = BaseSvboxArgs();
                        bool hasDoubleDash = false;
                        for (const auto& tok : zygCmd) {
                            if (tok == "--") { hasDoubleDash = true; break; }
                        }
                        if (!hasDoubleDash) {
                            for (const auto& tok : zygCmd) {
                                if (tok == "system/bin/app_process64") {
                                    retryArgv.push_back("--");
                                }
                                retryArgv.push_back(tok);
                            }
                        } else {
                            retryArgv.insert(retryArgv.end(), zygCmd.begin(), zygCmd.end());
                        }
                        // CRITICAL: nullStdio=true ("") so Zygote's ForkCommon FD whitelist
                        // only sees /dev/null on fds 0/1/2 (an open log file triggers ZygoteFailure).
                        pid_t nextZyg = Spawn(retryArgv, true, "", { zfd, ufd });
                        if (nextZyg > 0) {
                            zygPid = nextZyg;
                            zygotePid_.store(nextZyg);
                            OH_LOG_WARN(LOG_APP, "Respawned Zygote64 (pid=%{public}d, retry=%{public}d)",
                                        static_cast<int>(nextZyg), zygRetries);
                            return false;
                        }
                    }
                    int exitCode = WIFEXITED(zst) ? WEXITSTATUS(zst) : -1;
                    bool isUexecTrampExit = hits.empty() &&
                        (exitCode == 123 || exitCode == 124 || exitCode == 125 || exitCode == 126 ||
                         (exitCode >= 159 && exitCode <= 250));
                    if (isUexecTrampExit) {
                        char tagBuf[64];
                        snprintf(tagBuf, sizeof(tagBuf), "ERR_UEXEC_RESPAWN:0x%x", zst);
                        SetStatus(tagBuf);
                    } else {
                        SetStatus("Zygote64 启动异常退出，请点击重启设备");
                    }
                    return true;
                }
                return false;
            };
            // Brief 3s head-start for servicemanager + zygote64, then spawn SvboxWmAgent immediately.
            // SvboxWmAgent itself waits until DisplayManager/ATM/AM/InputManager/WindowManager/systemContext
            // are all registered before answering PING with {"ok":true}, eliminating the old fixed-8s
            // boot race where slow cold boots left displayMgr == null permanently.
            for (int i = 0; i < 6 && running_.load(); ++i) {
                if (!SleepCancelableMs(500)) return;
                if (i >= 2 && checkZygoteDead()) return;
            }
            if (!running_.load()) return;

            auto runPostBootSettings = [&]() {
                if (!running_.load()) return;
                std::string initCmd =
                    "settings put global activity_manager_constants max_cached_processes=" +
                    std::to_string(maxCachedProcs) + "; "
                    "settings put global bluetooth_on 0; "
                    "settings put global ble_scan_always_enabled 0; "
                    "pm disable-user --user 0 com.android.bluetooth >/dev/null 2>&1 || true; "
                    "ime enable org.svbox.ime/.SvboxHostImeService >/dev/null 2>&1 || true; "
                    "ime set org.svbox.ime/.SvboxHostImeService >/dev/null 2>&1 || true; "
                    "wm fixed-to-user-rotation default >/dev/null 2>&1 || true; "
                    "LP=/data/user/0/com.android.launcher3/shared_prefs/com.android.launcher3.prefs.xml; "
                    "if [ -f \"$LP\" ] && ! grep -q 'pref_allowRotation.*true' \"$LP\"; then "
                    "  sed -i '/pref_allowRotation/d; s|</map>|    <boolean name=\"pref_allowRotation\" value=\"true\" />\\n</map>|' \"$LP\" && "
                    "  am force-stop com.android.launcher3 >/dev/null 2>&1 || true; "
                    "fi; ";
                if (!allowRoot) {
                    initCmd += "settings put global adb_enabled 0; "
                               "settings put global development_settings_enabled 0; ";
                }
                if (gmsActive) {
                    initCmd += "pm enable com.android.vending >/dev/null 2>&1 || true; ";
                } else {
                    // If Play Store previously self-updated into /data/app while GMS was ON,
                    // disable the orphaned update cleanly when booting in pure-AOSP mode.
                    initCmd += "(pm list packages -e | grep -q '^package:com.android.vending$' && "
                               "pm disable-user --user 0 com.android.vending >/dev/null 2>&1) || true; ";
                }
                if (!initCmd.empty()) {
                    std::vector<std::string> setArgv = BaseSvboxArgs();
                    setArgv.push_back("--");
                    setArgv.push_back("system/bin/sh");
                    setArgv.push_back("-c");
                    setArgv.push_back(initCmd);
                    Spawn(setArgv, true);
                }
            };

            if (hasWmAgent) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    wmAgentLogDir_ = logDir;
                }
                wmAgentRespawns_.store(0);
                SpawnWmAgentProcess(logDir);

                // Wait up to 300s (1200 * 250ms) for SvboxWmAgent + system_server core services
                // (covers Tier 1 ~12s as well as Tier 2 Wasm JIT / Tier 3 cold boots)
                for (int i = 0; i < 1200 && running_.load(); ++i) {
                    if ((i % 4) == 0 && checkZygoteDead()) return;
                    if (FileExists(wmSockCopy)) {
                        std::string resp = WmRpc("PING", 2000);
                        if (resp.find("\"ok\":true") != std::string::npos) {
                            wmAgentReady_.store(true);
                            SetStatus("Running Android 14");
                            OH_LOG_INFO(LOG_APP, "SvboxWmAgent online (%s)", wmSockCopy.c_str());
                            {
                                std::lock_guard<std::mutex> wlk(wmEventThreadMu_);
                                if (running_.load() && !wmEventThread_.joinable()) {
                                    wmEventThread_ = std::thread(&AndroidRuntime::WmEventLoop, this, wmSockCopy);
                                }
                            }
                            // Run post-boot settings / pm / IME activation once system_server is
                            // confirmed online so none of them silently fail during slow cold boot.
                            runPostBootSettings();
                            break;
                        }
                    }
                    if (!SleepCancelableMs(250)) return;
                }
            } else {
                for (int i = 0; i < 10 && running_.load(); ++i) {
                    if (!SleepCancelableMs(500)) return;
                    if (checkZygoteDead()) return;
                }
                runPostBootSettings();
            }

            // Reap bootanimation once system_server & wm_agent are online (~54 MB PSS + EGL buffers freed).
            ReapBootAnimation();

            if (targetHz != 60 && running_.load()) {
                int32_t curHz = refreshRate_.load();
                if (curHz == targetHz) {
                    SetRefreshRate(curHz);
                }
            }

            // Wait ~4s for Launcher3 / boot broadcasts to settle, then shed one-shot boot receivers
            // and settle guest processes from Boot Turbo cpuset back to activeCpuset_.
            for (int i = 0; i < 8 && running_.load(); ++i) {
                if (!SleepCancelableMs(500)) return;
            }
            if (running_.load() && !paused_.load()) {
                TrimMemory();
                std::string settleSet;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (customCpuset_.empty()) {
                        settleSet = activeCpuset_;
                    }
                }
                if (!settleSet.empty()) {
                    SchedQos::SettleGuestCpuset(settleSet);
                }
            }
        }).detach();
    }

    size_t procCount = 0;
    {
        std::lock_guard<std::mutex> lk(procMu_);
        procCount = pids_.size();
    }
    logLine("AndroidRuntime started (mode=" + mode + ", procs=" + std::to_string(procCount) + ")");
}

void AndroidRuntime::FlushGuestStateBeforeStop() {
    if (!running_.load() || !wmAgentReady_.load()) return;
    const std::string binderSock = runBase_ + "/sockets/binder.sock";
    if (svboxPath_.empty() || runBase_.empty() || !FileExists(binderSock)) return;

    // Wake paused processes first so system_server can handle synchronous flush IPCs.
    if (paused_.load()) {
        std::lock_guard<std::mutex> lk(procMu_);
        for (pid_t p : pids_) {
            if (p > 0) {
                kill(-p, SIGCONT);
                kill(p, SIGCONT);
            }
        }
    }

    // Flush Android AppOps (which otherwise delays writing /data/system/appops.xml by 10s,
    // losing "Allow installing unknown apps" / OP_REQUEST_INSTALL_PACKAGES across reboots)
    // and sync dirty buffers to host storage within a strict 800ms budget.
    std::vector<std::string> argv = BaseSvboxArgs();
    argv.push_back("--");
    argv.push_back("system/bin/sh");
    argv.push_back("-c");
    argv.push_back("/system/bin/cmd appops write-settings >/dev/null 2>&1; /system/bin/sync");

    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        std::vector<char*> cargv;
        cargv.reserve(argv.size() + 1);
        for (auto& s : argv) cargv.push_back(s.data());
        cargv.push_back(nullptr);
        execv(cargv[0], cargv.data());
        _exit(127);
    }
    if (pid < 0) return;

    int st = 0;
    bool done = false;
    for (int waitedMs = 0; waitedMs < 800; waitedMs += 25) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || r < 0) {
            done = true;
            break;
        }
        usleep(25000);
    }
    if (!done) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
    }
}

std::string AndroidRuntime::Stop() {
    std::lock_guard<std::mutex> stopLk(stopMu_);
    // Immediately stop host DisplayVk posting (lock-free) before guest teardown.
    GfxstreamBridge::Instance().SetVisible(false);
    activeHybridJit_.store(false);
    activeHybridInterpreterOnly_.store(false);
    hybridJitServer_.Stop();
    FlushGuestStateBeforeStop();
    running_.store(false);
    paused_.store(false);
    wmAgentReady_.store(false);
    wmAgentPid_.store(-1);
    wmAgentRespawns_.store(0);
    bootanimPid_.store(-1);
    zygotePid_.store(-1);
    zygote32Pid_.store(-1);
    visibleDisplayMask_.store(0);
    hideSeq_.fetch_add(1);
    display0Rotation_.store(0);
    InputBridge::Instance().SetDisplay0Rotation(0);
    {
        std::lock_guard<std::mutex> ilk(imeStateMu_);
        imeState_.seq++;
        imeState_.active = false;
        imeState_.cursorX = -1;
        imeState_.cursorY = -1;
        imeState_.pkg.clear();
    }
    for (int s = 0; s <= InputBridge::kMaxSecondaryDisplays; ++s) {
        InputBridge::Instance().SetHostImeActive(s, false);
    }

    auto killAndReapPids = [&]() {
        std::vector<pid_t> pidsCopy;
        std::vector<int> fdsCopy;
        {
            std::lock_guard<std::mutex> lk(procMu_);
            pidsCopy.swap(pids_);
            fdsCopy.swap(ownedFds_);
        }
        // Wake any SIGSTOP-paused process groups first, then SIGTERM -> SIGKILL the entire tree
        for (auto it = pidsCopy.rbegin(); it != pidsCopy.rend(); ++it) {
            if (*it > 0) {
                kill(-(*it), SIGCONT);
                kill(*it, SIGCONT);
                kill(-(*it), SIGTERM);
                kill(*it, SIGTERM);
            }
        }
        if (!pidsCopy.empty()) {
            for (int waited = 0; waited < 250; waited += 25) {
                bool anyAlive = false;
                for (pid_t p : pidsCopy) {
                    if (p <= 0) continue;
                    int st = 0;
                    if (waitpid(p, &st, WNOHANG) == 0) {
                        anyAlive = true;
                    }
                }
                if (!anyAlive) break;
                usleep(25000);
            }
        }
        for (auto it = pidsCopy.rbegin(); it != pidsCopy.rend(); ++it) {
            if (*it > 0) {
                kill(-(*it), SIGKILL);
                kill(*it, SIGKILL);
            }
        }
        // Bounded reap loop so SIGKILL'd Tier 2 / Tier 1 children (and reparented
        // grandchildren) do not remain as defunct zombies in the host process.
        if (!pidsCopy.empty()) {
            for (int waited = 0; waited < 200; waited += 10) {
                bool anyPending = false;
                for (pid_t& p : pidsCopy) {
                    if (p <= 0) continue;
                    int st = 0;
                    pid_t r = waitpid(p, &st, WNOHANG);
                    if (r == 0) {
                        anyPending = true;
                    } else {
                        p = -1;
                    }
                }
                int zst = 0;
                while (waitpid(-1, &zst, WNOHANG) > 0) {}
                if (!anyPending) break;
                usleep(10000);
            }
        }
        for (int fd : fdsCopy) {
            if (fd >= 0) close(fd);
        }
    };

    // Terminate guest processes FIRST so all IPC / bridge sockets receive immediate EOF
    // and host bridge / RenderThread workers exit without waiting on live guests.
    killAndReapPids();

    InputBridge::Instance().SetScrollInjectCallback(nullptr);
    {
        std::lock_guard<std::mutex> lk(scrollMu_);
        scrollThreadStop_ = true;
    }
    scrollCv_.notify_all();
    if (scrollThread_.joinable()) {
        scrollThread_.join();
    }
    HwcRenderer::Instance().Stop();
    InputBridge::Instance().Stop();
    AudioBridge::Instance().Stop();
    ohos_bridge::AvcodecBridge::Instance().Stop();
    UsbBridge::Instance().Stop();
    if (dnsListenFd_ >= 0) {
        shutdown(dnsListenFd_, SHUT_RDWR);
        dnsListenFd_ = -1;
    }
    if (bootThread_.joinable()) {
        bootThread_.join();
    }
    if (artdThread_.joinable()) {
        artdThread_.join();
    }
    if (swcodecThread_.joinable()) {
        swcodecThread_.join();
    }
    if (hwcodecThread_.joinable()) {
        hwcodecThread_.join();
    }
    // Reap any straggler spawned by bootThread_/swcodecThread_ right as Stop() raced with startup.
    killAndReapPids();

    {
        std::thread wmJoin;
        {
            std::lock_guard<std::mutex> wlk(wmEventThreadMu_);
            wmJoin = std::move(wmEventThread_);
        }
        if (wmJoin.joinable()) {
            wmJoin.join();
        }
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (int i = 0; i <= 8; ++i) secondaryWindow_[i] = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(slotMapMu_);
        for (int i = 0; i <= 8; ++i) slotPkg_[i].clear();
    }
    {
        std::lock_guard<std::mutex> lk(wmEventMu_);
        wmEventQueue_.clear();
    }
    if (lmkdThread_.joinable()) {
        lmkdThread_.join();
    }
    if (logdwThread_.joinable()) {
        logdwThread_.join();
    }
    if (dnsThread_.joinable()) {
        dnsThread_.join();
    }

    GfxstreamBridge::Instance().Stop();
    StopHostCtrlServer();
    StopOrphanReaper(true);
    SetStatus("Stopped");
    return "Stopped";
}

bool AndroidRuntime::RunGuestCmd(const std::string& shCmd, const std::string& outPath) {
    if (!running_.load() || shCmd.empty()) return false;
    std::vector<std::string> argv = BaseSvboxArgs();
    argv.push_back("--");
    argv.push_back("system/bin/sh");
    argv.push_back("-c");
    argv.push_back(shCmd);
    std::string logOut = outPath.empty() ? (androidDir_ + "/hap_logs/guest_cmd.log") : outPath;
    std::thread([this, argv, logOut]() {
        pid_t p = Spawn(argv, false, logOut);
        if (p > 0) {
            int st = 0;
            waitpid(p, &st, 0);
        }
    }).detach();
    return true;
}

std::string AndroidRuntime::InstallApkSync(const std::string& guestApkPath) {
    if (!running_.load()) return "ERROR: 容器未运行，请先启动设备";
    if (guestApkPath.rfind("/data/local/tmp/", 0) != 0 ||
        guestApkPath.find("..") != std::string::npos ||
        guestApkPath.size() < 20) {
        return "ERROR: 无效的临时 APK 路径";
    }
    const std::string hostApkPath = dataBase_ + guestApkPath;
    if (!FileExists(hostApkPath)) {
        return "ERROR: 找不到已暂存的 APK 文件";
    }
    chmod((dataBase_ + "/data/local").c_str(), 0755);
    chmod((dataBase_ + "/data/local/tmp").c_str(), 0771);
    chmod(hostApkPath.c_str(), 0644);
    ForgetOwnerDbTree(dataBase_ + "/owner.db", { hostApkPath });

    auto runInstall = [&](bool bypassLowSdk) -> std::string {
        std::vector<std::string> argv = BaseSvboxArgs();
        argv.push_back("--");
        // /system/bin/pm is a #!/system/bin/sh wrapper (`cmd package "$@"`);
        // svbox's initial loader expects an ELF binary, so invoke system/bin/cmd directly.
        argv.push_back("system/bin/cmd");
        argv.push_back("package");
        argv.push_back("install");
        argv.push_back("-r");
        if (bypassLowSdk) {
            argv.push_back("--bypass-low-target-sdk-block");
        }
        argv.push_back(guestApkPath);

        const std::string logDir = androidDir_ + "/hap_logs";
        MkdirP(logDir);
        const std::string logPath = logDir + "/apk_install.log";
        pid_t pid = Spawn(argv, false, logPath);
        if (pid <= 0) {
            return "";
        }
        int st = 0;
        waitpid(pid, &st, 0);
        {
            std::lock_guard<std::mutex> lk(procMu_);
            for (auto it = pids_.begin(); it != pids_.end(); ++it) {
                if (*it == pid) {
                    pids_.erase(it);
                    break;
                }
            }
        }
        std::string out;
        int fd = open(logPath.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[512];
            ssize_t n = 0;
            while ((n = read(fd, buf, sizeof(buf))) > 0 && out.size() < 4096) {
                size_t rem = 4096 - out.size();
                size_t take = static_cast<size_t>(n) < rem ? static_cast<size_t>(n) : rem;
                out.append(buf, take);
            }
            close(fd);
        }
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
            out.pop_back();
        }
        return out;
    };

    std::string output = runInstall(false);
    if (output.find("INSTALL_FAILED_DEPRECATED_SDK_VERSION") != std::string::npos) {
        output = runInstall(true);
    }
    unlink(hostApkPath.c_str());

    if (output.find("Success") != std::string::npos) {
        return "OK";
    }
    if (output.find("Can't find service: package") != std::string::npos) {
        return "ERROR: Android 系统仍在启动中，请等待桌面就绪后再安装";
    }
    if (output.find("INSTALL_FAILED_NO_MATCHING_ABIS") != std::string::npos) {
        return "ERROR: 该 APK 不含 64 位 arm64-v8a 原生库（仅含 32 位 armeabi-v7a 或 x86），当前设备为纯 64 位 ARM64，请下载 arm64-v8a / 64 位版本安装包 (INSTALL_FAILED_NO_MATCHING_ABIS)";
    }
    if (output.find("INSTALL_FAILED_VERSION_DOWNGRADE") != std::string::npos) {
        return "ERROR: 设备中已存在更高版本的同名应用，请先卸载旧版后再安装 (INSTALL_FAILED_VERSION_DOWNGRADE)";
    }
    if (output.find("INSTALL_FAILED_UPDATE_INCOMPATIBLE") != std::string::npos) {
        return "ERROR: 与已安装同名应用的签名不一致，请先卸载现有版本后再安装 (INSTALL_FAILED_UPDATE_INCOMPATIBLE)";
    }
    if (output.find("INSTALL_FAILED_INSUFFICIENT_STORAGE") != std::string::npos) {
        return "ERROR: 虚拟设备存储空间不足，请在「设备设置 → 磁盘」扩容或清理缓存 (INSTALL_FAILED_INSUFFICIENT_STORAGE)";
    }
    if (output.find("INSTALL_PARSE_FAILED_") != std::string::npos ||
        output.find("INSTALL_FAILED_INVALID_APK") != std::string::npos) {
        return "ERROR: APK 安装包解析失败或文件不完整，请重新下载完整 APK (" + output + ")";
    }
    if (output.find("INSTALL_FAILED_OLDER_SDK") != std::string::npos ||
        output.find("INSTALL_FAILED_NEWER_SDK") != std::string::npos) {
        return "ERROR: 该 APK 要求的 Android 版本与当前 Android 14 不兼容 (" + output + ")";
    }
    return output.empty() ? "ERROR: pm install 返回空结果" : ("ERROR: " + output);
}

std::string AndroidRuntime::InstallSharedPkgSync(const std::string& hostPkgDir) {
    if (!running_.load()) return "ERROR: 容器未运行";
    std::vector<std::string> apks;
    if (DIR* d = opendir(hostPkgDir.c_str())) {
        while (struct dirent* de = readdir(d)) {
            std::string nm(de->d_name);
            if (nm.size() > 4 && nm.substr(nm.size() - 4) == ".apk") {
                apks.push_back(nm);
            }
        }
        closedir(d);
    }
    if (apks.empty()) return "ERROR: 共享目录中未找到 APK";
    std::sort(apks.begin(), apks.end(), [](const std::string& a, const std::string& b) {
        if (a == "base.apk") return true;
        if (b == "base.apk") return false;
        return a < b;
    });

    const std::string tmpDir = dataBase_ + "/data/local/tmp/shared_sync_" + std::to_string(getpid());
    MkdirP(tmpDir);
    chmod((dataBase_ + "/data/local").c_str(), 0755);
    chmod((dataBase_ + "/data/local/tmp").c_str(), 0771);
    chmod(tmpDir.c_str(), 0771);

    std::vector<std::string> stagedHost;
    std::vector<std::string> stagedGuest;
    for (const auto& nm : apks) {
        std::string hDst = tmpDir + "/" + nm;
        unlink(hDst.c_str());
        if (link((hostPkgDir + "/" + nm).c_str(), hDst.c_str()) != 0) {
            if (!CopyRegularFile(hostPkgDir + "/" + nm, hDst)) continue;
        }
        chmod(hDst.c_str(), 0644);
        stagedHost.push_back(hDst);
        stagedGuest.push_back("/data/local/tmp/shared_sync_" + std::to_string(getpid()) + "/" + nm);
    }
    if (stagedGuest.empty()) {
        RemoveDirRecursive(tmpDir);
        return "ERROR: 暂存共享 APK 失败";
    }
    ForgetOwnerDbTree(dataBase_ + "/owner.db", stagedHost);

    std::string res;
    if (stagedGuest.size() == 1) {
        res = InstallApkSync(stagedGuest[0]);
    } else {
        std::ostringstream sh;
        sh << "SESS=$(cmd package install-create -r --bypass-low-target-sdk-block 2>&1 | sed -n 's/.*\\[\\([0-9]*\\)\\].*/\\1/p'); "
           << "if [ -z \"$SESS\" ]; then echo ERR_CREATE; exit 1; fi; ";
        for (size_t i = 0; i < stagedGuest.size(); ++i) {
            sh << "cmd package install-write \"$SESS\" split_" << i << ".apk \"" << stagedGuest[i] << "\" || exit 2; ";
        }
        sh << "cmd package install-commit \"$SESS\"";
        std::vector<std::string> argv = BaseSvboxArgs();
        argv.push_back("--");
        argv.push_back("system/bin/sh");
        argv.push_back("-c");
        argv.push_back(sh.str());
        const std::string logPath = runBase_ + "/shared_install.log";
        pid_t p = Spawn(argv, false, logPath);
        if (p > 0) {
            int st = 0;
            waitpid(p, &st, 0);
            std::lock_guard<std::mutex> lk(procMu_);
            for (auto it = pids_.begin(); it != pids_.end(); ++it) {
                if (*it == p) { pids_.erase(it); break; }
            }
        }
        std::ifstream lf(logPath);
        std::string out((std::istreambuf_iterator<char>(lf)), std::istreambuf_iterator<char>());
        res = (out.find("Success") != std::string::npos) ? "OK" : ("ERROR: " + out);
    }
    RemoveDirRecursive(tmpDir);
    return res;
}

void AndroidRuntime::WriteHostStateSnapshot() {
    if (hostStatePath_.empty()) return;
    std::string instId, stText;
    {
        std::lock_guard<std::mutex> lk(mu_);
        instId = activeInstanceId_;
        stText = status_;
    }
    int32_t fps = GfxstreamBridge::Instance().IsActive()
        ? GfxstreamBridge::Instance().Fps()
        : HwcRenderer::Instance().Fps();
    SchedQos::Telemetry tel = GetTelemetry(true);
    int64_t nowMs = static_cast<int64_t>(time(nullptr)) * 1000ll;

    std::ostringstream oss;
    oss << "{\"instanceId\":\"" << JsonEscapeRuntime(instId) << "\""
        << ",\"instanceTag\":\"" << JsonEscapeRuntime(instanceTag_) << "\""
        << ",\"hostPid\":" << static_cast<int>(getpid())
        << ",\"running\":" << (running_.load() ? "true" : "false")
        << ",\"paused\":" << (paused_.load() ? "true" : "false")
        << ",\"wmAgentReady\":" << (wmAgentReady_.load() ? "true" : "false")
        << ",\"fps\":" << fps
        << ",\"adbPort\":" << adbPort_.load()
        << ",\"memMb\":" << (tel.containerRssMb + tel.hostNativeRssMb)
        << ",\"configuredMemMb\":" << memLimitMb_.load()
        << ",\"cpuPct\":" << static_cast<int>(tel.appCpuPercent + 0.5)
        << ",\"activeProcs\":" << tel.activeProcs
        << ",\"statusText\":\"" << JsonEscapeRuntime(stText) << "\""
        << ",\"updatedMs\":" << nowMs << "}\n";

    std::string tmpPath = hostStatePath_ + ".tmp";
    int fd = open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        std::string body = oss.str();
        (void)write(fd, body.data(), body.size());
        close(fd);
        rename(tmpPath.c_str(), hostStatePath_.c_str());
    }
}

void AndroidRuntime::StartHostCtrlServer() {
    StopHostCtrlServer();
    MkdirP(runBase_);
    hostStatePath_ = runBase_ + "/host_state.json";
    hostCtrlSockPath_ = runBase_ + "/host_ctrl.sock";
    unlink(hostCtrlSockPath_.c_str());

    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sfd >= 0) {
        struct sockaddr_un sa = {};
        sa.sun_family = AF_UNIX;
        if (hostCtrlSockPath_.size() < sizeof(sa.sun_path)) {
            strncpy(sa.sun_path, hostCtrlSockPath_.c_str(), sizeof(sa.sun_path) - 1);
            if (bind(sfd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) == 0 &&
                listen(sfd, 16) == 0) {
                hostCtrlListenFd_ = sfd;
            } else {
                close(sfd);
            }
        } else {
            close(sfd);
        }
    }
    hostCtrlStop_.store(false);
    WriteHostStateSnapshot();
    hostCtrlThread_ = std::thread(&AndroidRuntime::HostCtrlLoop, this);
}

void AndroidRuntime::StopHostCtrlServer() {
    hostCtrlStop_.store(true);
    if (hostCtrlListenFd_ >= 0) {
        shutdown(hostCtrlListenFd_, SHUT_RDWR);
        close(hostCtrlListenFd_);
        hostCtrlListenFd_ = -1;
    }
    if (hostCtrlThread_.joinable()) {
        if (hostCtrlThread_.get_id() != std::this_thread::get_id()) {
            hostCtrlThread_.join();
        } else {
            hostCtrlThread_.detach();
        }
    }
    if (!hostCtrlSockPath_.empty()) {
        unlink(hostCtrlSockPath_.c_str());
    }
    if (!hostStatePath_.empty()) {
        unlink(hostStatePath_.c_str());
    }
}

void AndroidRuntime::HostCtrlLoop() {
    while (!hostCtrlStop_.load()) {
        WriteHostStateSnapshot();
        if (hostCtrlListenFd_ < 0) {
            for (int i = 0; i < 10 && !hostCtrlStop_.load(); ++i) usleep(80000);
            continue;
        }
        struct pollfd pfd = {};
        pfd.fd = hostCtrlListenFd_;
        pfd.events = POLLIN;
        int prc = poll(&pfd, 1, 800);
        if (prc <= 0 || hostCtrlStop_.load()) continue;
        int cfd = accept(hostCtrlListenFd_, nullptr, nullptr);
        if (cfd < 0) continue;

        struct timeval tv = { 3, 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char buf[4096] = {};
        ssize_t n = read(cfd, buf, sizeof(buf) - 1);
        std::string reply = "ERR:EMPTY";
        if (n > 0) {
            std::string cmd(buf, static_cast<size_t>(n));
            while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r')) cmd.pop_back();
            if (cmd == "PING") {
                reply = "PONG";
            } else if (cmd == "STOP") {
                stopRequestedByCtrl_.store(true);
                reply = "OK";
                (void)write(cfd, reply.data(), reply.size());
                close(cfd);
                std::thread([this]() { this->Stop(); }).detach();
                continue;
            } else if (cmd == "PAUSE") {
                reply = SetPaused(true);
            } else if (cmd == "RESUME") {
                reply = SetPaused(false);
            } else if (cmd == "TRIM") {
                reply = TrimMemory();
            } else if (cmd.rfind("WM ", 0) == 0) {
                reply = WmRpc(cmd.substr(3), 15000);
            } else if (cmd.rfind("INSTALL_SHARED_PKG ", 0) == 0) {
                reply = InstallSharedPkgSync(cmd.substr(19));
            } else if (cmd.rfind("GUEST_CMD ", 0) == 0) {
                std::string rest = cmd.substr(10);
                size_t tab = rest.find('\t');
                if (tab != std::string::npos) {
                    bool ok = RunGuestCmd(rest.substr(tab + 1), rest.substr(0, tab));
                    reply = ok ? "OK" : "ERR";
                } else {
                    bool ok = RunGuestCmd(rest, "");
                    reply = ok ? "OK" : "ERR";
                }
            } else {
                reply = "ERR:UNKNOWN_CMD";
            }
        }
        (void)write(cfd, reply.data(), reply.size());
        close(cfd);
    }
}

std::string AndroidRuntime::ListRunningInstancesJson(const std::string& sandboxTempDir) {
    std::ostringstream oss;
    oss << "[";
    bool first = true;
    DIR* d = opendir(sandboxTempDir.c_str());
    if (d) {
        while (struct dirent* de = readdir(d)) {
            std::string nm(de->d_name);
            if (nm.rfind("svbox-inst-", 0) != 0) continue;
            std::string sp = sandboxTempDir + "/" + nm + "/host_state.json";
            std::ifstream in(sp);
            if (!in) continue;
            std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            in.close();
            if (body.empty()) continue;

            // Validate hostPid is still alive; prune stale state file if process exited abnormally.
            size_t pidPos = body.find("\"hostPid\":");
            if (pidPos == std::string::npos) continue;
            long hpid = atol(body.c_str() + pidPos + 10);
            if (hpid <= 1 || kill(static_cast<pid_t>(hpid), 0) != 0) {
                unlink(sp.c_str());
                unlink((sandboxTempDir + "/" + nm + "/host_ctrl.sock").c_str());
                continue;
            }
            if (body.find("\"running\":true") == std::string::npos) continue;
            while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.pop_back();
            if (!first) oss << ",";
            oss << body;
            first = false;
        }
        closedir(d);
    }
    oss << "]";
    return oss.str();
}

std::string AndroidRuntime::SendInstanceCtrl(const std::string& sandboxTempDir,
                                             const std::string& instanceId,
                                             const std::string& cmd,
                                             int timeoutMs) {
    std::string tag = SanitizeInstanceTag(instanceId);
    std::string sockPath = sandboxTempDir + "/svbox-inst-" + tag + "/host_ctrl.sock";
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return "ERR:SOCKET";
    struct timeval tv = { timeoutMs / 1000, (timeoutMs % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    if (sockPath.size() >= sizeof(sa.sun_path)) {
        close(fd);
        return "ERR:PATH_TOO_LONG";
    }
    strncpy(sa.sun_path, sockPath.c_str(), sizeof(sa.sun_path) - 1);
    if (connect(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) != 0) {
        close(fd);
        return "ERR:NOT_RUNNING";
    }
    std::string msg = cmd + "\n";
    (void)write(fd, msg.data(), msg.size());
    shutdown(fd, SHUT_WR);

    std::string out;
    char buf[2048];
    ssize_t n = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0 && out.size() < 65536) {
        out.append(buf, static_cast<size_t>(n));
    }
    close(fd);
    return out;
}

std::string AndroidRuntime::GetGsfAndroidId(const std::string& filesDir, const std::string& dataSubdir) const {
    std::string base;
    if (!filesDir.empty() && !dataSubdir.empty() &&
        dataSubdir[0] != '/' &&
        dataSubdir.find("..") == std::string::npos) {
        base = filesDir + "/" + dataSubdir;
    } else {
        std::lock_guard<std::mutex> lk(mu_);
        base = dataBase_;
    }
    if (base.empty()) return "";

    auto scanSqliteFile = [](const std::string& path) -> std::string {
        int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return "";
        struct stat st = {};
        if (fstat(fd, &st) != 0 || st.st_size <= 16 || st.st_size > 8 * 1024 * 1024) {
            close(fd);
            return "";
        }
        std::string data(static_cast<size_t>(st.st_size), '\0');
        size_t off = 0;
        while (off < data.size()) {
            ssize_t n = read(fd, data.data() + off, data.size() - off);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
        close(fd);
        data.resize(off);

        static constexpr const char kNeedle[] = "android_id";
        static constexpr size_t kNeedleLen = 10;
        size_t searchEnd = data.size();
        while (searchEnd > kNeedleLen + 2) {
            size_t idx = data.rfind(kNeedle, searchEnd - 1);
            if (idx == std::string::npos || idx < 2) break;
            searchEnd = idx;
            const uint8_t st0 = static_cast<uint8_t>(data[idx - 2]);
            const uint8_t st1 = static_cast<uint8_t>(data[idx - 1]);
            // SQLite3 record: TEXT(10) has serial_type 0x21 (33); TEXT(vlen) has 2*vlen + 13
            if (st0 == 0x21 && st1 >= 13 && (((st1 - 13) & 1) == 0)) {
                const size_t vlen = static_cast<size_t>((st1 - 13) / 2);
                if (vlen >= 10 && vlen <= 22 && idx + kNeedleLen + vlen <= data.size()) {
                    bool allDigits = true;
                    for (size_t i = 0; i < vlen; ++i) {
                        char c = data[idx + kNeedleLen + i];
                        if (c < '0' || c > '9') {
                            allDigits = false;
                            break;
                        }
                    }
                    if (allDigits) {
                        return data.substr(idx + kNeedleLen, vlen);
                    }
                }
            }
        }
        return "";
    };

    const std::string dbDir = base + "/data/data/com.google.android.gsf/databases";
    std::string id = scanSqliteFile(dbDir + "/gservices.db-wal");
    if (!id.empty()) return id;
    return scanSqliteFile(dbDir + "/gservices.db");
}

std::string AndroidRuntime::ResetGmsPlayCacheSync() {
    if (!running_.load()) return "ERROR: 容器未运行，请先启动设备";
    const std::string logBase = FileExists(androidDir_)
        ? (androidDir_ + "/hap_logs")
        : (sandboxFiles_ + "/hap_logs");
    const std::string logDir = (instanceTag_.empty() || instanceTag_ == "inst_0")
        ? logBase
        : (logBase + "/" + instanceTag_);
    MkdirP(logDir);
    const std::string logPath = logDir + "/gms_reset.log";

    auto clearPkg = [&](const char* pkg) -> std::string {
        std::vector<std::string> argv = BaseSvboxArgs();
        argv.push_back("--");
        argv.push_back("system/bin/cmd");
        argv.push_back("package");
        argv.push_back("clear");
        argv.push_back(pkg);
        pid_t pid = Spawn(argv, false, logPath);
        if (pid <= 0) return "ERROR: spawn failed";
        int st = 0;
        waitpid(pid, &st, 0);
        {
            std::lock_guard<std::mutex> lk(procMu_);
            for (auto it = pids_.begin(); it != pids_.end(); ++it) {
                if (*it == pid) {
                    pids_.erase(it);
                    break;
                }
            }
        }
        std::string out;
        int fd = open(logPath.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[256];
            ssize_t n = 0;
            while ((n = read(fd, buf, sizeof(buf))) > 0 && out.size() < 1024) {
                out.append(buf, static_cast<size_t>(n));
            }
            close(fd);
        }
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
            out.pop_back();
        }
        return out;
    };

    // Clear Play Store & Play Services storage only; never touch com.google.android.gsf
    // so the registered GSF Android ID in gservices.db stays intact.
    std::string r1 = clearPkg("com.android.vending");
    std::string r2 = clearPkg("com.google.android.gms");
    if (r1.find("Success") != std::string::npos || r2.find("Success") != std::string::npos) {
        return "OK";
    }
    return "ERROR: " + (r2.empty() ? r1 : r2);
}

std::string AndroidRuntime::ExportGsfIdentitySync(const std::string& filesDir,
                                                  const std::string& dataSubdir,
                                                  const std::string& outTarPath) const {
    if (filesDir.empty() || dataSubdir.empty() || outTarPath.empty() ||
        dataSubdir[0] == '/' || dataSubdir.find("..") != std::string::npos) {
        return "ERR:参数无效";
    }
    const std::string base = filesDir + "/" + dataSubdir;
    const std::string gsfId = GetGsfAndroidId(filesDir, dataSubdir);
    if (gsfId.empty()) {
        return "ERR:当前设备尚未生成 GSF 设备 ID，请先开启 GMS 并启动设备联网约 1 分钟";
    }

    std::vector<std::string> relPaths;
    auto addIfExists = [&](const std::string& rel) {
        struct stat st = {};
        if (lstat((base + "/" + rel).c_str(), &st) == 0) {
            relPaths.push_back(rel);
        }
    };
    addIfExists("data/data/com.google.android.gsf/databases");
    addIfExists("data/data/com.google.android.gsf/files");
    addIfExists("data/data/com.google.android.gsf/shared_prefs");
    addIfExists("data/data/com.google.android.gms/shared_prefs/Checkin.xml");
    addIfExists("data/data/com.google.android.gms/shared_prefs/CheckinService.xml");
    addIfExists("data/data/com.google.android.gms/shared_prefs/checkin_prefs.xml");

    const std::string gmsFilesRel = "data/data/com.google.android.gms/files";
    DIR* gd = opendir((base + "/" + gmsFilesRel).c_str());
    if (gd) {
        while (struct dirent* e = readdir(gd)) {
            if (e->d_name[0] == '.') continue;
            std::string fn(e->d_name);
            std::string lower = fn;
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower.find("checkin") != std::string::npos || lower.find("token") != std::string::npos) {
                relPaths.push_back(gmsFilesRel + "/" + fn);
            }
        }
        closedir(gd);
    }

    if (relPaths.empty()) {
        return "ERR:未找到可备份的 GSF 身份文件";
    }
    auto slash = outTarPath.find_last_of('/');
    if (slash != std::string::npos) {
        MkdirP(outTarPath.substr(0, slash));
    }
    unlink(outTarPath.c_str());

    std::vector<std::string> tarArgs = { "-czf", outTarPath, "-C", base };
    for (const auto& rp : relPaths) {
        tarArgs.push_back(rp);
    }
    int rc = RunTarLocal(tarArgs);
    struct stat outSt = {};
    if (rc != 0 || stat(outTarPath.c_str(), &outSt) != 0 || outSt.st_size <= 0) {
        unlink(outTarPath.c_str());
        return "ERR:打包认证 ID 失败 (tar=" + std::to_string(rc) + ")";
    }
    return "OK:" + gsfId + ":" + outTarPath;
}

std::string AndroidRuntime::ImportGsfIdentitySync(const std::string& filesDir,
                                                  const std::string& dataSubdir,
                                                  const std::string& inTarPath) const {
    if (filesDir.empty() || dataSubdir.empty() || inTarPath.empty() ||
        dataSubdir[0] == '/' || dataSubdir.find("..") != std::string::npos) {
        return "ERR:参数无效";
    }
    if (running_.load() && DataSubdir() == dataSubdir) {
        return "ERR:请先停止当前设备，再导入已认证的 GSF ID";
    }
    struct stat inSt = {};
    if (stat(inTarPath.c_str(), &inSt) != 0 || !S_ISREG(inSt.st_mode) || inSt.st_size <= 0) {
        return "ERR:找不到有效的认证 ID 备份文件";
    }

    const std::string base = filesDir + "/" + dataSubdir;
    MkdirP(base + "/data/data");
    const std::string stageSubdir = dataSubdir + "/.gsf_import_stage";
    const std::string stageDir = base + "/.gsf_import_stage";
    RemoveDirRecursive(stageDir);
    MkdirP(stageDir);

    bool isGz = (inTarPath.size() >= 3 &&
                 inTarPath.compare(inTarPath.size() - 3, 3, ".gz") == 0);
    int rc = RunTarLocal({ isGz ? "-xzf" : "-xf", inTarPath, "-C", stageDir });
    if (rc != 0 && isGz) {
        // Fallback if archive was plain tar with .gz suffix or vice versa
        rc = RunTarLocal({ "-xf", inTarPath, "-C", stageDir });
    }
    if (rc != 0) {
        RemoveDirRecursive(stageDir);
        return "ERR:解压备份文件失败，请确认文件未损坏 (tar=" + std::to_string(rc) + ")";
    }

    const std::string stagedId = GetGsfAndroidId(filesDir, stageSubdir);
    if (stagedId.empty()) {
        RemoveDirRecursive(stageDir);
        return "ERR:备份包中未检测到有效的 GSF Android ID（gservices.db）";
    }

    const std::string ownerDb = base + "/owner.db";
    const std::string gsfDst = base + "/data/data/com.google.android.gsf";
    const std::string gmsDst = base + "/data/data/com.google.android.gms";
    uint32_t gsfUid = 0, gsfGid = 0, gmsUid = 0, gmsGid = 0;
    const bool hasGsfOwner = LookupOwnerDbUidGid(ownerDb, gsfDst, gsfUid, gsfGid);
    const bool hasGmsOwner = LookupOwnerDbUidGid(ownerDb, gmsDst, gmsUid, gmsGid);

    // Clear old SQLite WAL/SHM/DB files so stale WAL never corrupts restored gservices.db
    const std::string gsfDbDst = gsfDst + "/databases";
    const char* oldDbFiles[] = {
        "/gservices.db", "/gservices.db-wal", "/gservices.db-shm", "/gservices.db-journal"
    };
    for (const char* f : oldDbFiles) {
        unlink((gsfDbDst + f).c_str());
    }

    const std::string stagedGsf = stageDir + "/data/data/com.google.android.gsf";
    const std::string stagedGms = stageDir + "/data/data/com.google.android.gms";
    if (!CopyTreeOverwrite(stagedGsf, gsfDst)) {
        RemoveDirRecursive(stageDir);
        return "ERR:写入 GSF 身份文件失败";
    }
    struct stat gmsSt = {};
    const bool restoredGms = (stat(stagedGms.c_str(), &gmsSt) == 0 && S_ISDIR(gmsSt.st_mode));
    if (restoredGms) {
        CopyTreeOverwrite(stagedGms, gmsDst);
    }

    // Remove stale Play Protect uncertified caches so GMS re-evaluates with restored identity
    unlink((gmsDst + "/files/gmscompliance/shared/cache.pb").c_str());
    unlink((base + "/data/data/com.android.vending/cache/gmscompliance.pb").c_str());

    if (hasGsfOwner) {
        SetOwnerDbTreeUidGid(ownerDb, { gsfDst + "/databases", gsfDst + "/files", gsfDst + "/shared_prefs" }, gsfUid, gsfGid);
    } else {
        ForgetOwnerDbTree(ownerDb, { gsfDst });
        ChmodTreeOpen(gsfDst, 0777, 0666);
    }
    if (restoredGms) {
        if (hasGmsOwner) {
            SetOwnerDbTreeUidGid(ownerDb, { gmsDst + "/shared_prefs", gmsDst + "/files" }, gmsUid, gmsGid);
        } else {
            ForgetOwnerDbTree(ownerDb, { gmsDst + "/shared_prefs", gmsDst + "/files" });
            ChmodTreeOpen(gmsDst + "/shared_prefs", 0777, 0666);
            ChmodTreeOpen(gmsDst + "/files", 0777, 0666);
        }
    }

    RemoveDirRecursive(stageDir);
    const std::string finalId = GetGsfAndroidId(filesDir, dataSubdir);
    if (finalId.empty()) {
        return "ERR:导入后校验 GSF ID 失败";
    }
    return "OK:" + finalId;
}

std::string AndroidRuntime::AssembleGmsLayerSync(const std::string& stagingDir,
                                                 const std::string& outDir) const {
    if (stagingDir.empty() || outDir.empty() ||
        stagingDir.find("..") != std::string::npos ||
        outDir.find("..") != std::string::npos) {
        return "ERR:参数无效";
    }
    static const std::unordered_set<std::string> kKeepApps = {
        "priv-app/GmsCore",
        "priv-app/Phonesky",
        "priv-app/GoogleServicesFramework",
        "priv-app/GooglePartnerSetup",
        "priv-app/GoogleFeedback",
        "app/GoogleContactsSyncAdapter",
        "app/GoogleCalendarSyncAdapter",
    };
    static const std::unordered_set<std::string> kKeepOverlays = {
        "GmsOverlay.apk",
        "GmsSettingsOverlay.apk",
        "GmsSettingsProviderOverlay.apk",
    };

    auto mapDestRel = [&](const std::string& rel) -> std::string {
        std::string sub;
        if (rel.rfind("system/product/", 0) == 0) {
            sub = rel.substr(15);
        } else if (rel.rfind("system/system_ext/", 0) == 0) {
            sub = rel.substr(18);
        } else if (rel.rfind("system/", 0) == 0) {
            sub = rel.substr(7);
        } else {
            return "";
        }
        std::vector<std::string> parts;
        size_t start = 0;
        while (start < sub.size()) {
            size_t pos = sub.find('/', start);
            if (pos == std::string::npos) {
                parts.push_back(sub.substr(start));
                break;
            }
            parts.push_back(sub.substr(start, pos - start));
            start = pos + 1;
        }
        if (parts.empty()) return "";
        if (parts.size() >= 2 && (parts[0] == "priv-app" || parts[0] == "app")) {
            std::string appKey = parts[0] + "/" + parts[1];
            return kKeepApps.count(appKey) ? ("system/" + sub) : "";
        }
        if (parts.size() >= 2 && parts[0] == "overlay") {
            return kKeepOverlays.count(parts.back()) ? ("system/" + sub) : "";
        }
        if (parts[0] == "etc" && parts.size() >= 3) {
            if (parts[1] == "permissions" || parts[1] == "default-permissions" ||
                parts[1] == "sysconfig" || parts[1] == "security") {
                return "system/" + sub;
            }
            return "";
        }
        if (parts[0] == "framework" || parts[0] == "lib64") {
            return "system/" + sub;
        }
        return "";
    };

    auto replaceAll = [](std::string& s, const std::string& from, const std::string& to) {
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::string::npos) {
            s.replace(pos, from.size(), to);
            pos += to.size();
        }
    };

    RemoveDirRecursive(outDir);
    MkdirP(outDir);

    int copiedFiles = 0;
    uint64_t totalBytes = 0;
    std::vector<std::string> stack = { "" };
    while (!stack.empty()) {
        std::string curRel = std::move(stack.back());
        stack.pop_back();
        std::string curFull = curRel.empty() ? stagingDir : (stagingDir + "/" + curRel);
        DIR* d = opendir(curFull.c_str());
        if (!d) continue;
        while (struct dirent* e = readdir(d)) {
            if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
            std::string childRel = curRel.empty() ? std::string(e->d_name) : (curRel + "/" + e->d_name);
            std::string childFull = stagingDir + "/" + childRel;
            struct stat st = {};
            if (lstat(childFull.c_str(), &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) {
                stack.push_back(childRel);
            } else if (S_ISREG(st.st_mode)) {
                std::string mapped = mapDestRel(childRel);
                if (mapped.empty()) continue;
                std::string dstFull = outDir + "/" + mapped;
                auto slash = dstFull.find_last_of('/');
                if (slash != std::string::npos) MkdirP(dstFull.substr(0, slash));
                bool isXml = (mapped.size() >= 4 && mapped.compare(mapped.size() - 4, 4, ".xml") == 0);
                if (isXml) {
                    std::ifstream ifs(childFull, std::ios::binary);
                    std::ostringstream oss;
                    oss << ifs.rdbuf();
                    std::string txt = oss.str();
                    replaceAll(txt, "/product/framework/", "/system/framework/");
                    replaceAll(txt, "/system_ext/framework/", "/system/framework/");
                    WriteFile(dstFull, txt);
                    totalBytes += txt.size();
                } else {
                    if (!CopyRegularFile(childFull, dstFull)) continue;
                    totalBytes += static_cast<uint64_t>(st.st_size);
                }
                chmod(dstFull.c_str(), 0644);
                ++copiedFiles;
            }
        }
        closedir(d);
    }

    RemoveDirRecursive(stagingDir);
    if (copiedFiles == 0 || !FileExists(outDir + "/system/priv-app/GmsCore/GmsCore.apk")) {
        RemoveDirRecursive(outDir);
        return "ERR:解压内容中未找到 GmsCore.apk，请确认压缩包完整";
    }
    WriteFile(outDir + "/.gms_ready",
              "files=" + std::to_string(copiedFiles) + "\nbytes=" + std::to_string(totalBytes) + "\n");
    return "OK:" + std::to_string(copiedFiles);
}

bool AndroidRuntime::DumpProcs(const std::string& outPath) {
    std::string dest = outPath.empty() ? (androidDir_ + "/hap_logs/proc_dump.log") : outPath;
    int fd = open(dest.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    auto writeStr = [&](const std::string& s) {
        if (!s.empty()) (void)write(fd, s.data(), s.size());
    };
    auto readSmall = [](const std::string& p) -> std::string {
        int rfd = open(p.c_str(), O_RDONLY | O_CLOEXEC);
        if (rfd < 0) return "";
        char buf[4096];
        ssize_t n = read(rfd, buf, sizeof(buf) - 1);
        close(rfd);
        if (n <= 0) return "";
        buf[n] = '\0';
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == '\0') buf[i] = ' ';
        }
        return std::string(buf, static_cast<size_t>(n));
    };

    uid_t myUid = getuid();
    DIR* pd = opendir("/proc");
    if (pd) {
        while (struct dirent* de = readdir(pd)) {
            if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
            std::string pdir = std::string("/proc/") + de->d_name;
            struct stat st = {};
            if (stat(pdir.c_str(), &st) != 0 || st.st_uid != myUid) continue;
            std::string comm = readSmall(pdir + "/comm");
            while (!comm.empty() && (comm.back() == '\n' || comm.back() == ' ')) comm.pop_back();
            std::string cmd = readSmall(pdir + "/cmdline");
            if (cmd.size() > 160) cmd.resize(160);
            writeStr("=== PID " + std::string(de->d_name) + " comm=" + comm + " cmd=" + cmd + "\n");
            DIR* td = opendir((pdir + "/task").c_str());
            if (td) {
                while (struct dirent* te = readdir(td)) {
                    if (te->d_name[0] < '0' || te->d_name[0] > '9') continue;
                    std::string tdir = pdir + "/task/" + te->d_name;
                    std::string tcomm = readSmall(tdir + "/comm");
                    while (!tcomm.empty() && (tcomm.back() == '\n' || tcomm.back() == ' ')) tcomm.pop_back();
                    std::string wchan = readSmall(tdir + "/wchan");
                    while (!wchan.empty() && (wchan.back() == '\n' || wchan.back() == ' ')) wchan.pop_back();
                    std::string statStr = readSmall(tdir + "/stat");
                    char state = '?';
                    auto rp = statStr.rfind(')');
                    if (rp != std::string::npos && rp + 2 < statStr.size()) state = statStr[rp + 2];
                    std::string sysc = readSmall(tdir + "/syscall");
                    while (!sysc.empty() && (sysc.back() == '\n' || sysc.back() == ' ')) sysc.pop_back();
                    if (sysc.size() > 96) sysc.resize(96);
                    writeStr("  TID " + std::string(te->d_name) + " [" + std::string(1, state) + "] " +
                             tcomm + " wchan=" + wchan + " sys=" + sysc + "\n");
                }
                closedir(td);
            }
        }
        closedir(pd);
    }
    close(fd);
    return true;
}

std::string AndroidRuntime::ExtractZip64Sync(const std::string& zipPath,
                                             const std::string& outDir) const {
    if (zipPath.empty() || outDir.empty() ||
        zipPath.find("..") != std::string::npos ||
        outDir.find("..") != std::string::npos) {
        return "ERR:解压参数无效";
    }
    int fd = open(zipPath.c_str(), O_RDONLY);
    if (fd < 0) {
        return "ERR:无法打开压缩包 (errno=" + std::to_string(errno) + ")";
    }
    struct FdGuard { int f; ~FdGuard() { if (f >= 0) close(f); } } fdGuard{fd};

    struct stat st = {};
    if (fstat(fd, &st) != 0 || st.st_size < 22) {
        return "ERR:压缩包文件损坏或过小";
    }
    const uint64_t fileSize = static_cast<uint64_t>(st.st_size);

    auto readAt = [&](uint64_t off, void* dst, size_t n) -> bool {
        if (off > fileSize || n > fileSize - off) return false;
        char* p = static_cast<char*>(dst);
        size_t got = 0;
        while (got < n) {
            ssize_t r = pread(fd, p + got, n - got, static_cast<off_t>(off + got));
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    };
    auto rd16 = [](const uint8_t* p) -> uint16_t {
        return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
    };
    auto rd32 = [](const uint8_t* p) -> uint32_t {
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    };
    auto rd64 = [&](const uint8_t* p) -> uint64_t {
        return static_cast<uint64_t>(rd32(p)) | (static_cast<uint64_t>(rd32(p + 4)) << 32);
    };

    const size_t tailLen = static_cast<size_t>(std::min<uint64_t>(fileSize, 65557ull));
    std::vector<uint8_t> tail(tailLen);
    if (!readAt(fileSize - tailLen, tail.data(), tailLen)) {
        return "ERR:读取 ZIP 文件尾失败";
    }
    int64_t eocdPosInTail = -1;
    for (int64_t i = static_cast<int64_t>(tailLen) - 22; i >= 0; --i) {
        if (rd32(tail.data() + i) == 0x06054b50u) {
            uint16_t commentLen = rd16(tail.data() + i + 20);
            if (static_cast<uint64_t>(i + 22 + commentLen) == tailLen) {
                eocdPosInTail = i;
                break;
            }
        }
    }
    if (eocdPosInTail < 0) {
        return "ERR:未找到有效 ZIP 目录结构";
    }
    const uint64_t eocdOff = (fileSize - tailLen) + static_cast<uint64_t>(eocdPosInTail);
    const uint8_t* eocd = tail.data() + eocdPosInTail;
    uint64_t cdEntries = rd16(eocd + 10);
    uint64_t cdSize = rd32(eocd + 12);
    uint64_t cdOffset = rd32(eocd + 16);

    // Check optional ZIP64 EOCD locator right before EOCD
    if (eocdOff >= 20) {
        uint8_t loc[20];
        if (readAt(eocdOff - 20, loc, 20) && rd32(loc) == 0x07064b50u) {
            uint64_t z64Off = rd64(loc + 8);
            uint8_t z64[56];
            if (readAt(z64Off, z64, 56) && rd32(z64) == 0x06064b50u) {
                cdEntries = rd64(z64 + 32);
                cdSize = rd64(z64 + 40);
                cdOffset = rd64(z64 + 48);
            }
        }
    }
    if (cdOffset > fileSize || cdSize > fileSize - cdOffset) {
        return "ERR:ZIP 中央目录越界";
    }

    std::vector<uint8_t> cd(static_cast<size_t>(cdSize));
    if (!readAt(cdOffset, cd.data(), cd.size())) {
        return "ERR:读取 ZIP 中央目录失败";
    }

    MkdirP(outDir);
    std::vector<uint8_t> inBuf(262144);
    std::vector<uint8_t> outBuf(262144);
    uint64_t pos = 0;
    uint64_t extracted = 0;

    for (uint64_t idx = 0; idx < cdEntries && pos + 46 <= cd.size(); ++idx) {
        const uint8_t* ent = cd.data() + pos;
        if (rd32(ent) != 0x02014b50u) {
            return "ERR:ZIP 中央目录签名异常";
        }
        uint16_t verMade = rd16(ent + 4);
        uint16_t method = rd16(ent + 10);
        uint64_t compSize = rd32(ent + 20);
        uint64_t uncompSize = rd32(ent + 24);
        uint16_t nameLen = rd16(ent + 28);
        uint16_t extraLen = rd16(ent + 30);
        uint16_t commentLen = rd16(ent + 32);
        uint32_t extAttr = rd32(ent + 38);
        uint64_t lfhOff = rd32(ent + 42);

        if (pos + 46 + nameLen + extraLen + commentLen > cd.size()) {
            return "ERR:ZIP 条目截断";
        }
        std::string rawName(reinterpret_cast<const char*>(ent + 46), nameLen);
        const uint8_t* extra = ent + 46 + nameLen;
        size_t epos = 0;
        while (epos + 4 <= extraLen) {
            uint16_t eid = rd16(extra + epos);
            uint16_t esz = rd16(extra + epos + 2);
            epos += 4;
            if (epos + esz > extraLen) break;
            if (eid == 0x0001u) {
                size_t zp = 0;
                if (uncompSize == 0xffffffffull && zp + 8 <= esz) { uncompSize = rd64(extra + epos + zp); zp += 8; }
                if (compSize == 0xffffffffull && zp + 8 <= esz) { compSize = rd64(extra + epos + zp); zp += 8; }
                if (lfhOff == 0xffffffffull && zp + 8 <= esz) { lfhOff = rd64(extra + epos + zp); zp += 8; }
            }
            epos += esz;
        }
        pos += 46 + nameLen + extraLen + commentLen;

        bool isDir = !rawName.empty() && rawName.back() == '/';
        std::string rel = CleanTarPath(rawName);
        if (rel.empty()) continue;
        std::string full = outDir + "/" + rel;
        if (isDir) {
            MkdirP(full);
            continue;
        }
        auto slash = full.rfind('/');
        if (slash != std::string::npos) {
            MkdirP(full.substr(0, slash));
        }

        uint8_t lfh[30];
        if (!readAt(lfhOff, lfh, 30) || rd32(lfh) != 0x04034b50u) {
            return "ERR:读取本地文件头失败: " + rel;
        }
        uint16_t lfhNameLen = rd16(lfh + 26);
        uint16_t lfhExtraLen = rd16(lfh + 28);
        uint64_t dataOff = lfhOff + 30 + lfhNameLen + lfhExtraLen;
        if (dataOff > fileSize || compSize > fileSize - dataOff) {
            return "ERR:压缩数据越界: " + rel;
        }

        uint32_t unixMode = ((verMade >> 8) == 3) ? ((extAttr >> 16) & 0xffffu) : 0;
        bool isSymlink = (unixMode != 0) && ((unixMode & 0170000u) == 0120000u);

        auto writeAllFd = [](int wfd, const uint8_t* data, size_t len) -> bool {
            size_t off = 0;
            while (off < len) {
                ssize_t w = write(wfd, data + off, len - off);
                if (w <= 0) return false;
                off += static_cast<size_t>(w);
            }
            return true;
        };

        std::string symTarget;
        int outFd = -1;
        if (!isSymlink) {
            unlink(full.c_str());
            mode_t fmode = (unixMode & 0111u) ? 0755 : 0644;
            outFd = open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, fmode);
            if (outFd < 0) {
                return "ERR:创建解压文件失败: " + rel + " (errno=" + std::to_string(errno) + ")";
            }
        }

        bool ok = true;
        if (method == 0) {
            uint64_t rem = compSize;
            uint64_t curOff = dataOff;
            while (rem > 0) {
                size_t chunk = static_cast<size_t>(std::min<uint64_t>(rem, inBuf.size()));
                if (!readAt(curOff, inBuf.data(), chunk)) { ok = false; break; }
                if (isSymlink) symTarget.append(reinterpret_cast<const char*>(inBuf.data()), chunk);
                else if (!writeAllFd(outFd, inBuf.data(), chunk)) { ok = false; break; }
                curOff += chunk;
                rem -= chunk;
            }
        } else if (method == 8) {
            z_stream zs = {};
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
                if (outFd >= 0) close(outFd);
                return "ERR:zlib 初始化失败";
            }
            uint64_t rem = compSize;
            uint64_t curOff = dataOff;
            int zrc = Z_OK;
            while (zrc != Z_STREAM_END) {
                if (zs.avail_in == 0) {
                    if (rem == 0) break;
                    size_t chunk = static_cast<size_t>(std::min<uint64_t>(rem, inBuf.size()));
                    if (!readAt(curOff, inBuf.data(), chunk)) { ok = false; break; }
                    curOff += chunk;
                    rem -= chunk;
                    zs.next_in = inBuf.data();
                    zs.avail_in = static_cast<uInt>(chunk);
                }
                zs.next_out = outBuf.data();
                zs.avail_out = static_cast<uInt>(outBuf.size());
                zrc = inflate(&zs, Z_NO_FLUSH);
                if (zrc != Z_OK && zrc != Z_STREAM_END) {
                    ok = false;
                    break;
                }
                size_t have = outBuf.size() - zs.avail_out;
                if (have > 0) {
                    if (isSymlink) symTarget.append(reinterpret_cast<const char*>(outBuf.data()), have);
                    else if (!writeAllFd(outFd, outBuf.data(), have)) { ok = false; break; }
                }
            }
            inflateEnd(&zs);
            if (zrc != Z_STREAM_END) ok = false;
        } else {
            ok = false;
        }

        if (outFd >= 0) {
            mode_t fmode = (unixMode & 0111u) ? 0755 : 0644;
            fchmod(outFd, fmode);
            close(outFd);
        }
        if (!ok) {
            return "ERR:解压条目失败: " + rel;
        }
        if (isSymlink && !symTarget.empty()) {
            unlink(full.c_str());
            (void)symlink(symTarget.c_str(), full.c_str());
        }
        extracted++;
    }

    return "OK:" + std::to_string(extracted);
}

std::string AndroidRuntime::ExtractTarGzSync(const std::string& tarGzPath,
                                             const std::string& outDir) const {
    if (tarGzPath.empty() || outDir.empty() ||
        tarGzPath.find("..") != std::string::npos ||
        outDir.find("..") != std::string::npos) {
        return "ERR:解压参数无效";
    }
    gzFile gz = gzopen(tarGzPath.c_str(), "rb");
    if (!gz) {
        return "ERR:无法打开镜像包 (errno=" + std::to_string(errno) + ")";
    }
    gzbuffer(gz, 262144);
    struct GzGuard { gzFile f; ~GzGuard() { if (f) gzclose(f); } } gzGuard{gz};

    MkdirP(outDir);
    std::vector<char> buf(262144);
    std::string nextLongName;
    std::string nextLongLink;
    int64_t nextPaxSize = -1;
    std::vector<std::pair<std::string, std::string>> deferredSymlinks;
    int filesExtracted = 0;

    auto readExact = [&](void* dst, size_t n) -> bool {
        char* p = static_cast<char*>(dst);
        size_t got = 0;
        while (got < n) {
            int chunk = static_cast<int>(std::min<size_t>(n - got, 1u << 20));
            int r = gzread(gz, p + got, static_cast<unsigned>(chunk));
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    };
    auto skipExact = [&](uint64_t n) -> bool {
        while (n > 0) {
            size_t chunk = n > buf.size() ? buf.size() : static_cast<size_t>(n);
            if (!readExact(buf.data(), chunk)) return false;
            n -= chunk;
        }
        return true;
    };

    char hdr[512];
    while (readExact(hdr, 512)) {
        bool allZero = true;
        for (int i = 0; i < 512; ++i) {
            if (hdr[i] != 0) { allZero = false; break; }
        }
        if (allZero) break;

        char type = hdr[156];
        uint64_t size = nextPaxSize >= 0 ? static_cast<uint64_t>(nextPaxSize) : ParseOctal(hdr + 124, 12);
        nextPaxSize = -1;
        mode_t mode = static_cast<mode_t>(ParseOctal(hdr + 100, 8));
        uint64_t padded = (size + 511ull) & ~511ull;

        std::string name;
        if (!nextLongName.empty()) {
            name.swap(nextLongName);
        } else {
            std::string prefix(hdr + 345, strnlen(hdr + 345, 155));
            std::string base(hdr, strnlen(hdr, 100));
            name = prefix.empty() ? base : (prefix + "/" + base);
        }
        std::string linkName;
        if (!nextLongLink.empty()) {
            linkName.swap(nextLongLink);
        } else {
            linkName.assign(hdr + 157, strnlen(hdr + 157, 100));
        }

        if (type == 'L' || type == 'K') {
            std::string payload(size, '\0');
            if (!readExact(payload.data(), size) || !skipExact(padded - size)) {
                return "ERR:读取 TAR 扩展名失败";
            }
            while (!payload.empty() && payload.back() == '\0') payload.pop_back();
            if (type == 'L') nextLongName = std::move(payload);
            else nextLongLink = std::move(payload);
            continue;
        }
        if (type == 'x' || type == 'g') {
            std::string payload(size, '\0');
            if (!readExact(payload.data(), size) || !skipExact(padded - size)) {
                return "ERR:读取 TAR PAX 头失败";
            }
            if (type == 'x') {
                size_t p = 0;
                while (p < payload.size()) {
                    size_t sp = payload.find(' ', p);
                    if (sp == std::string::npos) break;
                    size_t recLen = static_cast<size_t>(std::strtoull(payload.c_str() + p, nullptr, 10));
                    if (recLen == 0 || p + recLen > payload.size()) break;
                    std::string kv = payload.substr(sp + 1, p + recLen - sp - 2);
                    size_t eq = kv.find('=');
                    if (eq != std::string::npos) {
                        std::string k = kv.substr(0, eq);
                        std::string v = kv.substr(eq + 1);
                        if (k == "path") nextLongName = v;
                        else if (k == "linkpath") nextLongLink = v;
                        else if (k == "size") nextPaxSize = std::strtoll(v.c_str(), nullptr, 10);
                    }
                    p += recLen;
                }
            }
            continue;
        }

        std::string rel = CleanTarPath(name);
        if (rel.empty()) {
            if (!skipExact(padded)) return "ERR:TAR 流提前结束";
            continue;
        }
        // Handle OCI layer whiteouts (.wh.<name>)
        auto slashPos = rel.rfind('/');
        std::string baseName = (slashPos == std::string::npos) ? rel : rel.substr(slashPos + 1);
        std::string parentRel = (slashPos == std::string::npos) ? "" : rel.substr(0, slashPos);
        if (baseName == ".wh..wh..opq") {
            if (!skipExact(padded)) return "ERR:TAR 流提前结束";
            continue;
        }
        if (baseName.rfind(".wh.", 0) == 0) {
            std::string victim = outDir + "/" + (parentRel.empty() ? baseName.substr(4) : (parentRel + "/" + baseName.substr(4)));
            RemoveDirRecursive(victim);
            if (!skipExact(padded)) return "ERR:TAR 流提前结束";
            continue;
        }

        std::string full = outDir + "/" + rel;
        size_t fslash = full.rfind('/');
        if (fslash != std::string::npos) {
            MkdirP(full.substr(0, fslash));
        }

        if (type == '5') {
            MkdirP(full);
            if (mode) chmod(full.c_str(), (mode | 0700) & ~static_cast<mode_t>(0022));
            if (!skipExact(padded)) return "ERR:TAR 目录跳过失败";
        } else if (type == '2') {
            unlink(full.c_str());
            if (symlink(linkName.c_str(), full.c_str()) != 0) {
                deferredSymlinks.emplace_back(rel, linkName);
            }
            if (!skipExact(padded)) return "ERR:TAR 软链跳过失败";
        } else if (type == '1') {
            std::string targetRel = CleanTarPath(linkName);
            if (!targetRel.empty()) {
                unlink(full.c_str());
                const std::string targetFull = outDir + "/" + targetRel;
                if (link(targetFull.c_str(), full.c_str()) != 0) {
                    if (!CopyRegularFile(targetFull, full)) {
                        deferredSymlinks.emplace_back(rel, "/" + targetRel);
                    }
                }
            }
            if (!skipExact(padded)) return "ERR:TAR 硬链跳过失败";
        } else if (type == '0' || type == '\0') {
            unlink(full.c_str());
            int outFd = open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, (mode & 0777) ? (mode & 0777) : 0644);
            uint64_t rem = size;
            while (rem > 0) {
                size_t chunk = rem > buf.size() ? buf.size() : static_cast<size_t>(rem);
                if (!readExact(buf.data(), chunk)) {
                    if (outFd >= 0) close(outFd);
                    return "ERR:读取 TAR 文件数据失败: " + rel;
                }
                if (outFd >= 0) {
                    size_t woff = 0;
                    while (woff < chunk) {
                        ssize_t w = write(outFd, buf.data() + woff, chunk - woff);
                        if (w <= 0) break;
                        woff += static_cast<size_t>(w);
                    }
                }
                rem -= chunk;
            }
            if (outFd >= 0) {
                fchmod(outFd, ((mode & 0755) | 0644) & ~static_cast<mode_t>(0022));
                close(outFd);
            }
            if (!skipExact(padded - size)) return "ERR:TAR 填充跳过失败";
            filesExtracted++;
        } else {
            if (!skipExact(padded)) return "ERR:TAR 特殊条目跳过失败";
        }
    }

    int matOk = 0;
    for (int pass = 0; pass < 3 && !deferredSymlinks.empty(); ++pass) {
        std::vector<std::pair<std::string, std::string>> stillPending;
        for (const auto& kv : deferredSymlinks) {
            std::string dstFull = outDir + "/" + kv.first;
            std::string srcFull = ResolveAndroidTarget(outDir, kv.first, kv.second);
            struct stat tst = {};
            if (!srcFull.empty() && stat(srcFull.c_str(), &tst) == 0 && S_ISREG(tst.st_mode)) {
                size_t dslash = dstFull.rfind('/');
                if (dslash != std::string::npos) {
                    MkdirP(dstFull.substr(0, dslash));
                }
                unlink(dstFull.c_str());
                if (link(srcFull.c_str(), dstFull.c_str()) == 0 || CopyRegularFile(srcFull, dstFull)) {
                    matOk++;
                } else {
                    stillPending.push_back(kv);
                }
            } else {
                stillPending.push_back(kv);
            }
        }
        if (stillPending.size() == deferredSymlinks.size()) break;
        deferredSymlinks.swap(stillPending);
    }

    return "OK:" + std::to_string(filesExtracted) + ":mat=" + std::to_string(matOk);
}

namespace {

// Minimal self-contained SHA-256 (FIPS 180-4) for translator fingerprint display
static std::string Sha256HexShort(const uint8_t* data, size_t len, size_t hexChars = 12) {
    static constexpr uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    auto rotr = [](uint32_t x, uint32_t n) -> uint32_t { return (x >> n) | (x << (32u - n)); };
    auto compress = [&](const uint8_t blk[64]) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(blk[i * 4]) << 24) |
                   (static_cast<uint32_t>(blk[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(blk[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(blk[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + kK[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    };

    size_t off = 0;
    while (off + 64 <= len) {
        compress(data + off);
        off += 64;
    }
    uint8_t tail[128] = {};
    size_t rem = len - off;
    if (rem > 0) std::memcpy(tail, data + off, rem);
    tail[rem] = 0x80u;
    size_t padBlocks = (rem < 56) ? 1 : 2;
    uint64_t bits = static_cast<uint64_t>(len) * 8ull;
    for (int i = 0; i < 8; ++i) {
        tail[padBlocks * 64 - 1 - i] = static_cast<uint8_t>((bits >> (i * 8)) & 0xFFu);
    }
    for (size_t b = 0; b < padBlocks; ++b) {
        compress(tail + b * 64);
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (int i = 0; i < 8; ++i) {
        for (int s = 28; s >= 0; s -= 4) {
            out.push_back(kHex[(h[i] >> s) & 0xFu]);
        }
    }
    if (hexChars < out.size()) out.resize(hexChars);
    return out;
}

static bool IsValidAarch64ElfFile(const std::string& p, int64_t* outSize = nullptr) {
    struct stat st = {};
    if (stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 65536 || st.st_size > 64 * 1024 * 1024) {
        return false;
    }
    int fd = open(p.c_str(), O_RDONLY);
    if (fd < 0) return false;
    unsigned char hdr[20] = {};
    ssize_t n = read(fd, hdr, sizeof(hdr));
    close(fd);
    if (n != 20) return false;
    bool ok = (hdr[0] == 0x7f && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F' &&
               hdr[4] == 2 && hdr[5] == 1 && hdr[18] == 0xb7 && hdr[19] == 0x00);
    if (ok && outSize) *outSize = static_cast<int64_t>(st.st_size);
    return ok;
}

static bool ReadSmallBinaryFile(const std::string& p, std::vector<uint8_t>& out, size_t maxBytes = 16u * 1024u * 1024u) {
    int fd = open(p.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st = {};
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || static_cast<size_t>(st.st_size) > maxBytes) {
        close(fd);
        return false;
    }
    out.resize(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < out.size()) {
        ssize_t r = read(fd, out.data() + got, out.size() - got);
        if (r <= 0) {
            close(fd);
            return false;
        }
        got += static_cast<size_t>(r);
    }
    close(fd);
    return true;
}

static bool ContainsSubstrBytes(const std::vector<uint8_t>& buf, const char* needle) {
    size_t nlen = std::strlen(needle);
    if (nlen == 0 || buf.size() < nlen) return false;
    const uint8_t* p = buf.data();
    const uint8_t* end = p + buf.size() - nlen + 1;
    while (p < end) {
        const void* found = std::memchr(p, static_cast<unsigned char>(needle[0]), static_cast<size_t>(end - p));
        if (!found) return false;
        const uint8_t* fp = static_cast<const uint8_t*>(found);
        if (std::memcmp(fp, needle, nlen) == 0) return true;
        p = fp + 1;
    }
    return false;
}

static void ParseTranslatorMetadata(const std::vector<uint8_t>& buf,
                                    std::string& versionOut,
                                    std::string& licenseOut) {
    versionOut.clear();
    licenseOut.clear();
    // Look for "v2.x.y" version marker in Tango ELF
    for (size_t i = 0; i + 6 < buf.size(); ++i) {
        if (buf[i] == 'v' && (buf[i + 1] == '1' || buf[i + 1] == '2' || buf[i + 1] == '3') &&
            buf[i + 2] == '.' && buf[i + 3] >= '0' && buf[i + 3] <= '9') {
            size_t j = i + 3;
            int dots = 1;
            while (j < buf.size() && j - i < 20) {
                uint8_t c = buf[j];
                if (c >= '0' && c <= '9') { ++j; continue; }
                if (c == '.' && dots < 2) { ++dots; ++j; continue; }
                break;
            }
            if (dots == 2 && j - i >= 6 && (i == 0 || buf[i - 1] == 0 || buf[i - 1] == ' ' || buf[i - 1] == '-')) {
                versionOut.assign(reinterpret_cast<const char*>(buf.data() + i), j - i);
                break;
            }
        }
    }
    // Look for "Licensed to ..."
    const char* licKey = "Licensed to ";
    size_t klen = std::strlen(licKey);
    for (size_t i = 0; i + klen < buf.size(); ++i) {
        if (buf[i] == 'L' && std::memcmp(buf.data() + i, licKey, klen) == 0) {
            size_t j = i + klen;
            while (j < buf.size() && j - i < 64 && buf[j] >= 0x20 && buf[j] < 0x7f) ++j;
            if (j > i + klen) {
                licenseOut.assign(reinterpret_cast<const char*>(buf.data() + i + klen), j - (i + klen));
                break;
            }
        }
    }
}

static std::string FindTranslatorInDir(const std::string& dir) {
    DIR* d = opendir(dir.c_str());
    if (!d) return "";
    std::vector<std::string> subdirs;
    std::string found;
    while (struct dirent* ent = readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        std::string full = dir + "/" + ent->d_name;
        struct stat st = {};
        if (lstat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            subdirs.push_back(full);
        } else if (S_ISREG(st.st_mode)) {
            std::string nm(ent->d_name);
            if ((nm == "tango_translator" || nm == "ubt_a32a64") && IsValidAarch64ElfFile(full)) {
                found = full;
                break;
            }
        }
    }
    closedir(d);
    if (!found.empty()) return found;
    for (const auto& sd : subdirs) {
        found = FindTranslatorInDir(sd);
        if (!found.empty()) return found;
    }
    return "";
}

} // namespace

AndroidRuntime::Arm32TranslatorInfo AndroidRuntime::GetArm32TranslatorInfo(const std::string& filesDir) const {
    Arm32TranslatorInfo info;
    const std::string guestQemu = filesDir.empty() ? "" : (filesDir + "/guest_bundle/bin/qemu-arm");
    const std::string hnpQemu = "/data/app/svbox.org/svbox_0.1.0/bin/qemu-arm";
    const std::string activeQemu =
        (!guestQemu.empty() && FileExists(guestQemu)) ? guestQemu : (FileExists(hnpQemu) ? hnpQemu : "");
    info.builtinQemuReady = !activeQemu.empty();

    const std::string transDir = filesDir.empty() ? "" : (filesDir + "/translators");
    const std::string sharedDir = shareHostDir_.empty()
        ? ResolveWritableShareDir(filesDir)
        : shareHostDir_;
    static const char* kNames[] = { "tango_translator", "ubt_a32a64" };

    std::string chosenPath;
    std::string chosenName;
    int64_t chosenSize = 0;

    for (const char* name : kNames) {
        if (!transDir.empty()) {
            std::string p = transDir + "/" + name;
            if (IsValidAarch64ElfFile(p, &chosenSize)) {
                chosenPath = p;
                chosenName = name;
                break;
            }
        }
    }
    if (chosenPath.empty()) {
        for (const char* name : kNames) {
            std::string p = sharedDir + "/" + name;
            if (IsValidAarch64ElfFile(p, &chosenSize)) {
                chosenPath = p;
                chosenName = name;
                break;
            }
        }
    }

    if (!chosenPath.empty()) {
        info.installed = true;
        info.name = chosenName;
        info.kind = (chosenName == "ubt_a32a64") ? "exagear" : "tango";
        info.path = chosenPath;
        info.sizeBytes = chosenSize;
        std::vector<uint8_t> bytes;
        if (ReadSmallBinaryFile(chosenPath, bytes)) {
            info.sha256Short = Sha256HexShort(bytes.data(), bytes.size(), 12);
            ParseTranslatorMetadata(bytes, info.version, info.license);
        }
    } else {
        info.installed = false;
        info.kind = "qemu";
        info.name = "qemu-arm";
        if (info.builtinQemuReady) {
            struct stat st = {};
            if (stat(activeQemu.c_str(), &st) == 0) {
                info.sizeBytes = static_cast<int64_t>(st.st_size);
            }
            info.path = activeQemu;
        }
    }
    return info;
}

std::string AndroidRuntime::InstallArm32TranslatorSync(const std::string& filesDir,
                                                       const std::string& srcPath,
                                                       const std::string& preferredName) const {
    if (filesDir.empty() || srcPath.empty() ||
        filesDir.find("..") != std::string::npos ||
        srcPath.find("..") != std::string::npos) {
        return "ERR:无效的文件路径参数";
    }
    if (!FileExists(srcPath)) {
        return "ERR:源文件不存在";
    }

    std::string candidatePath = srcPath;
    std::string tempExtractDir;
    // If the user selected a ZIP archive (e.g. Tango.zip), extract and search inside
    {
        int fd = open(srcPath.c_str(), O_RDONLY);
        unsigned char magic[4] = {};
        if (fd >= 0) {
            ssize_t n = read(fd, magic, 4);
            close(fd);
            if (n == 4 && magic[0] == 'P' && magic[1] == 'K' && magic[2] == 3 && magic[3] == 4) {
                tempExtractDir = filesDir + "/translators/.zip_stage_" + std::to_string(getpid());
                RemoveDirRecursive(tempExtractDir);
                MkdirP(tempExtractDir);
                std::string zr = ExtractZip64Sync(srcPath, tempExtractDir);
                if (zr.rfind("OK:", 0) != 0) {
                    RemoveDirRecursive(tempExtractDir);
                    return "ERR:解压 ZIP 失败（" + zr + "）";
                }
                candidatePath = FindTranslatorInDir(tempExtractDir);
                if (candidatePath.empty()) {
                    RemoveDirRecursive(tempExtractDir);
                    return "ERR:压缩包中未找到有效的 AArch64 tango_translator 或 ubt_a32a64 二进制";
                }
            }
        }
    }

    struct CleanupGuard {
        std::string dir;
        ~CleanupGuard() {
            if (!dir.empty()) RemoveDirRecursive(dir);
        }
    } guard{tempExtractDir};

    int64_t sz = 0;
    if (!IsValidAarch64ElfFile(candidatePath, &sz)) {
        return "ERR:不是有效的 AArch64 ELF64 可执行文件（需导入 tango_translator 或 ubt_a32a64）";
    }
    std::vector<uint8_t> bytes;
    if (!ReadSmallBinaryFile(candidatePath, bytes)) {
        return "ERR:读取翻译器二进制失败";
    }

    // Decide canonical target filename
    std::string targetName;
    if (preferredName == "tango_translator" || preferredName == "ubt_a32a64") {
        targetName = preferredName;
    } else if (ContainsSubstrBytes(bytes, "/dev/tango32") || ContainsSubstrBytes(bytes, "tango_translator")) {
        targetName = "tango_translator";
    } else if (candidatePath.find("ubt_a32a64") != std::string::npos ||
               ContainsSubstrBytes(bytes, "ubt_a32a64") || ContainsSubstrBytes(bytes, "exagear")) {
        targetName = "ubt_a32a64";
    } else {
        targetName = "tango_translator";
    }

    const std::string transDir = filesDir + "/translators";
    MkdirP(transDir);
    const std::string otherName = (targetName == "tango_translator") ? "ubt_a32a64" : "tango_translator";
    unlink((transDir + "/" + otherName).c_str());

    const std::string dstPath = transDir + "/" + targetName;
    const std::string tmpDst = dstPath + ".new";
    if (!CopyRegularFile(candidatePath, tmpDst)) {
        unlink(tmpDst.c_str());
        return "ERR:写入应用私有目录失败";
    }
    chmod(tmpDst.c_str(), 0755);
    if (rename(tmpDst.c_str(), dstPath.c_str()) != 0) {
        unlink(tmpDst.c_str());
        return "ERR:替换翻译器文件失败";
    }

    std::string ver, lic;
    ParseTranslatorMetadata(bytes, ver, lic);
    const std::string kind = (targetName == "ubt_a32a64") ? "exagear" : "tango";
    return "OK:" + kind + ":" + ver;
}

std::string AndroidRuntime::RemoveArm32TranslatorSync(const std::string& filesDir) const {
    const std::string transDir = filesDir.empty() ? "" : (filesDir + "/translators");
    const std::string sharedDir = shareHostDir_.empty()
        ? ResolveWritableShareDir(filesDir)
        : shareHostDir_;
    static const char* kNames[] = { "tango_translator", "ubt_a32a64" };
    for (const char* name : kNames) {
        if (!transDir.empty()) {
            unlink((transDir + "/" + name).c_str());
        }
        unlink((sharedDir + "/" + name).c_str());
    }
    return "OK";
}
