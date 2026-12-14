/* SPDX-License-Identifier: MIT */
/* HarmonyOS AVCodec Kit (OH_VideoDecoder) hardware video decoder bridge server. */
#include "ohos_bridge/avcodec_bridge.h"
#include "ohos_bridge/avcodec_proto.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <errno.h>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#if !defined(OHOS_BRIDGE_HEADLESS)
#include <hilog/log.h>
#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avcapability.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avcodec_videodecoder.h>
#include <multimedia/player_framework/native_avformat.h>
#define VDEC_LOGW(fmt, ...) OH_LOG_WARN(LOG_APP, "[AvcodecBridge] " fmt, ##__VA_ARGS__)
#define VDEC_LOGE(fmt, ...) OH_LOG_ERROR(LOG_APP, "[AvcodecBridge] " fmt, ##__VA_ARGS__)
#else
#define VDEC_LOGW(fmt, ...) fprintf(stderr, "[AvcodecBridge] " fmt "\n", ##__VA_ARGS__)
#define VDEC_LOGE(fmt, ...) fprintf(stderr, "[AvcodecBridge] ERR: " fmt "\n", ##__VA_ARGS__)
#endif

namespace ohos_bridge {

namespace {

bool ReadFull(int fd, void* buf, size_t len) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool WriteFull(int fd, const void* buf, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool SendRespWithFd(int fd, const SvboxAvRespHdr& resp, int passFd) {
    if (passFd < 0) {
        return WriteFull(fd, &resp, sizeof(resp));
    }
    struct iovec iov{};
    iov.iov_base = const_cast<SvboxAvRespHdr*>(&resp);
    iov.iov_len = sizeof(resp);
    char cbuf[CMSG_SPACE(sizeof(int))];
    std::memset(cbuf, 0, sizeof(cbuf));
    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    struct cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(cm), &passFd, sizeof(int));
    for (;;) {
        ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (static_cast<size_t>(n) < sizeof(resp)) {
            return WriteFull(fd, reinterpret_cast<const uint8_t*>(&resp) + n,
                             sizeof(resp) - static_cast<size_t>(n));
        }
        return true;
    }
}

int CreateSharedFrameFile(const std::string& dir, size_t bytes, uint8_t** outMap) {
    *outMap = nullptr;
    static std::atomic<uint64_t> seq{1};
    uint64_t id = seq.fetch_add(1, std::memory_order_relaxed);
    std::string path = dir + "/vdec_shm_" + std::to_string(getpid()) + "_" + std::to_string(id);
    int fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        VDEC_LOGE("CreateSharedFrameFile open(%s) failed: errno=%d", path.c_str(), errno);
        return -1;
    }
    unlink(path.c_str()); // anonymous file-backed shared memory
    if (ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
        VDEC_LOGE("CreateSharedFrameFile ftruncate(%zu) failed: errno=%d", bytes, errno);
        close(fd);
        return -1;
    }
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        VDEC_LOGE("CreateSharedFrameFile mmap(%zu) failed: errno=%d", bytes, errno);
        close(fd);
        return -1;
    }
    *outMap = static_cast<uint8_t*>(p);
    return fd;
}

#if !defined(OHOS_BRIDGE_HEADLESS)

struct InputSlot {
    uint32_t index = 0;
    OH_AVBuffer* buffer = nullptr;
};

struct DecoderSession {
    OH_AVCodec* codec = nullptr;
    int shmFd = -1;
    uint8_t* shmMap = nullptr;
    size_t shmBytes = 0;
    uint32_t nextSlot = 0;

    std::mutex mu;
    std::condition_variable cvIn;
    std::condition_variable cvOut;
    std::deque<InputSlot> freeInputs;
    std::deque<SvboxAvFrameDesc> readyOutputs;
    bool errorSeen = false;
    int32_t lastErr = 0;
    bool eosSeen = false;
    bool closed = false;

    uint32_t picW = 0;
    uint32_t picH = 0;
    uint32_t stride = 0;
    uint32_t sliceH = 0;
    int32_t ohPixFmt = AV_PIXEL_FORMAT_NV12;
    bool reconfigPending = false;
    bool isHw = false;
    std::string hwName;

    std::atomic<uint64_t>* globalFramesOut = nullptr;

    ~DecoderSession() {
        Close();
    }

    void Close() {
        {
            std::lock_guard<std::mutex> lk(mu);
            closed = true;
        }
        cvIn.notify_all();
        cvOut.notify_all();
        if (codec) {
            OH_VideoDecoder_Stop(codec);
            OH_VideoDecoder_Destroy(codec);
            codec = nullptr;
        }
        if (shmMap) {
            munmap(shmMap, shmBytes);
            shmMap = nullptr;
        }
        if (shmFd >= 0) {
            close(shmFd);
            shmFd = -1;
        }
    }

    static void OnError(OH_AVCodec*, int32_t errorCode, void* userData) {
        auto* s = static_cast<DecoderSession*>(userData);
        if (!s) return;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            s->errorSeen = true;
            s->lastErr = errorCode;
        }
        VDEC_LOGE("OH_VideoDecoder OnError code=%d (%s)", errorCode, s->hwName.c_str());
        s->cvIn.notify_all();
        s->cvOut.notify_all();
    }

    static void OnStreamChanged(OH_AVCodec*, OH_AVFormat* format, void* userData) {
        auto* s = static_cast<DecoderSession*>(userData);
        if (!s || !format) return;
        int32_t w = 0, h = 0, pw = 0, ph = 0, st = 0, sh = 0, pf = 0;
        OH_AVFormat_GetIntValue(format, OH_MD_KEY_WIDTH, &w);
        OH_AVFormat_GetIntValue(format, OH_MD_KEY_HEIGHT, &h);
        OH_AVFormat_GetIntValue(format, OH_MD_KEY_VIDEO_PIC_WIDTH, &pw);
        OH_AVFormat_GetIntValue(format, OH_MD_KEY_VIDEO_PIC_HEIGHT, &ph);
        OH_AVFormat_GetIntValue(format, OH_MD_KEY_VIDEO_STRIDE, &st);
        OH_AVFormat_GetIntValue(format, OH_MD_KEY_VIDEO_SLICE_HEIGHT, &sh);
        OH_AVFormat_GetIntValue(format, OH_MD_KEY_PIXEL_FORMAT, &pf);
        std::lock_guard<std::mutex> lk(s->mu);
        uint32_t newW = static_cast<uint32_t>(pw > 0 ? pw : (w > 0 ? w : static_cast<int32_t>(s->picW)));
        uint32_t newH = static_cast<uint32_t>(ph > 0 ? ph : (h > 0 ? h : static_cast<int32_t>(s->picH)));
        if (newW != s->picW || newH != s->picH) {
            s->reconfigPending = true;
        }
        s->picW = newW;
        s->picH = newH;
        s->stride = static_cast<uint32_t>(st > 0 ? st : static_cast<int32_t>(newW));
        s->sliceH = static_cast<uint32_t>(sh > 0 ? sh : static_cast<int32_t>(newH));
        if (pf == AV_PIXEL_FORMAT_NV12 || pf == AV_PIXEL_FORMAT_YUVI420) {
            s->ohPixFmt = pf;
        }
        VDEC_LOGW("OnStreamChanged: %ux%u stride=%u sliceH=%u fmt=%d",
                  s->picW, s->picH, s->stride, s->sliceH, s->ohPixFmt);
    }

    static void OnNeedInputBuffer(OH_AVCodec*, uint32_t index, OH_AVBuffer* buffer, void* userData) {
        auto* s = static_cast<DecoderSession*>(userData);
        if (!s) return;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            if (s->closed) return;
            s->freeInputs.push_back(InputSlot{index, buffer});
        }
        s->cvIn.notify_one();
    }

    static void OnNewOutputBuffer(OH_AVCodec* codec, uint32_t index, OH_AVBuffer* buffer, void* userData) {
        auto* s = static_cast<DecoderSession*>(userData);
        if (!s) return;
        OH_AVCodecBufferAttr attr{};
        if (buffer) {
            OH_AVBuffer_GetBufferAttr(buffer, &attr);
        }
        uint8_t* src = buffer ? OH_AVBuffer_GetAddr(buffer) : nullptr;
        int32_t cap = buffer ? OH_AVBuffer_GetCapacity(buffer) : 0;

        SvboxAvFrameDesc desc{};
        desc.pts_us = attr.pts;
        if (attr.flags & AVCODEC_BUFFER_FLAGS_EOS) {
            desc.flags |= SVBOX_AVFLAG_EOS;
        }

        {
            std::lock_guard<std::mutex> lk(s->mu);
            if (s->closed) {
                OH_VideoDecoder_FreeOutputBuffer(codec, index);
                return;
            }
            const uint32_t w = s->picW;
            const uint32_t h = s->picH;
            const uint32_t st = (s->stride >= w) ? s->stride : w;
            const uint32_t sh = (s->sliceH >= h) ? s->sliceH : h;
            const uint32_t slot = s->nextSlot % SVBOX_AVCODEC_RING_SLOTS;
            s->nextSlot++;
            desc.slot_idx = slot;
            desc.width = w;
            desc.height = h;
            desc.stride = w;
            desc.slice_h = h;
            desc.pixfmt = (s->ohPixFmt == AV_PIXEL_FORMAT_YUVI420) ? SVBOX_PIXFMT_I420 : SVBOX_PIXFMT_NV12;
            if (s->reconfigPending) {
                desc.flags |= SVBOX_AVFLAG_RECONFIG;
                s->reconfigPending = false;
            }

            if (src && attr.size > 0 && w > 0 && h > 0 && s->shmMap) {
                const uint8_t* base = src + attr.offset;
                const size_t avail = (cap > attr.offset) ? static_cast<size_t>(cap - attr.offset) : 0;
                uint8_t* dst = s->shmMap + static_cast<size_t>(slot) * SVBOX_AVCODEC_SLOT_BYTES;
                const size_t yBytes = static_cast<size_t>(w) * h;
                const size_t uvBytes = yBytes / 2;
                if (yBytes + uvBytes <= SVBOX_AVCODEC_SLOT_BYTES) {
                    if (s->ohPixFmt == AV_PIXEL_FORMAT_YUVI420) {
                        const uint32_t cw = w / 2, ch = h / 2;
                        const uint32_t cst = st / 2, csh = sh / 2;
                        const size_t need = static_cast<size_t>(st) * sh + static_cast<size_t>(cst) * csh * 2;
                        if (avail >= need) {
                            if (st == w && sh == h) {
                                std::memcpy(dst, base, yBytes + uvBytes);
                            } else {
                                for (uint32_t y = 0; y < h; ++y) {
                                    std::memcpy(dst + static_cast<size_t>(y) * w,
                                                base + static_cast<size_t>(y) * st, w);
                                }
                                const uint8_t* srcU = base + static_cast<size_t>(st) * sh;
                                uint8_t* dstU = dst + yBytes;
                                for (uint32_t y = 0; y < ch; ++y) {
                                    std::memcpy(dstU + static_cast<size_t>(y) * cw,
                                                srcU + static_cast<size_t>(y) * cst, cw);
                                }
                                const uint8_t* srcV = srcU + static_cast<size_t>(cst) * csh;
                                uint8_t* dstV = dstU + (yBytes / 4);
                                for (uint32_t y = 0; y < ch; ++y) {
                                    std::memcpy(dstV + static_cast<size_t>(y) * cw,
                                                srcV + static_cast<size_t>(y) * cst, cw);
                                }
                            }
                            desc.data_bytes = static_cast<uint32_t>(yBytes + uvBytes);
                        }
                    } else {
                        // NV12: Y plane (st * sh) + interleaved UV plane (st * (h/2))
                        const uint32_t uvH = h / 2;
                        const size_t uvOff = static_cast<size_t>(st) * sh;
                        const size_t need = uvOff + static_cast<size_t>(st) * uvH;
                        if (avail >= need) {
                            if (st == w && sh == h) {
                                std::memcpy(dst, base, yBytes + uvBytes);
                            } else {
                                for (uint32_t y = 0; y < h; ++y) {
                                    std::memcpy(dst + static_cast<size_t>(y) * w,
                                                base + static_cast<size_t>(y) * st, w);
                                }
                                const uint8_t* srcUV = base + uvOff;
                                uint8_t* dstUV = dst + yBytes;
                                for (uint32_t y = 0; y < uvH; ++y) {
                                    std::memcpy(dstUV + static_cast<size_t>(y) * w,
                                                srcUV + static_cast<size_t>(y) * st, w);
                                }
                            }
                            desc.data_bytes = static_cast<uint32_t>(yBytes + uvBytes);
                        }
                    }
                }
            }

            if (attr.flags & AVCODEC_BUFFER_FLAGS_EOS) {
                s->eosSeen = true;
            }
            if (desc.data_bytes > 0 || (desc.flags & SVBOX_AVFLAG_EOS)) {
                s->readyOutputs.push_back(desc);
                if (desc.data_bytes > 0 && s->globalFramesOut) {
                    s->globalFramesOut->fetch_add(1, std::memory_order_relaxed);
                }
            }
        }

        // Release hardware VPU output surface immediately so VPU stays 100% pipelined!
        OH_VideoDecoder_FreeOutputBuffer(codec, index);
        s->cvOut.notify_one();
    }
};

#endif // !OHOS_BRIDGE_HEADLESS

} // namespace

AvcodecBridge& AvcodecBridge::Instance() {
    static AvcodecBridge inst;
    return inst;
}

AvcodecBridge::~AvcodecBridge() {
    Stop();
}

void AvcodecBridge::ProbeCapabilities() {
#if !defined(OHOS_BRIDGE_HEADLESS)
    auto probe = [](const char* mime, bool& outAvail, std::string& outName) {
        OH_AVCapability* hw = OH_AVCodec_GetCapabilityByCategory(mime, false, HARDWARE);
        if (hw) {
            const char* n = OH_AVCapability_GetName(hw);
            outAvail = true;
            outName = n ? n : "";
            OH_AVRange wr{}, hr{}, fr{};
            OH_AVCapability_GetVideoWidthRange(hw, &wr);
            OH_AVCapability_GetVideoHeightRange(hw, &hr);
            OH_AVCapability_GetVideoFrameRateRange(hw, &fr);
            VDEC_LOGW("HW Decoder %-14s: name=%s W=[%d..%d] H=[%d..%d] FPS=[%d..%d]",
                      mime, outName.c_str(), wr.minVal, wr.maxVal, hr.minVal, hr.maxVal, fr.minVal, fr.maxVal);
        } else {
            outAvail = false;
            outName.clear();
            VDEC_LOGW("HW Decoder %-14s: unavailable", mime);
        }
    };
    probe(OH_AVCODEC_MIMETYPE_VIDEO_AVC, hwAvcAvailable_, hwAvcName_);
    probe(OH_AVCODEC_MIMETYPE_VIDEO_HEVC, hwHevcAvailable_, hwHevcName_);
#endif
}

void AvcodecBridge::WriteStatusJson() {
    if (statusJsonPath_.empty()) return;
    std::string tmp = statusJsonPath_ + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    fprintf(f,
            "{\"running\":%s,\"hwAvc\":%s,\"hwAvcName\":\"%s\","
            "\"hwHevc\":%s,\"hwHevcName\":\"%s\","
            "\"sessionsOpened\":%llu,\"activeSessions\":%llu,"
            "\"packetsIn\":%llu,\"framesOut\":%llu,\"totalDecodeUs\":%llu}\n",
            running_.load() ? "true" : "false",
            hwAvcAvailable_ ? "true" : "false", hwAvcName_.c_str(),
            hwHevcAvailable_ ? "true" : "false", hwHevcName_.c_str(),
            static_cast<unsigned long long>(sessionsOpened_.load()),
            static_cast<unsigned long long>(activeSessions_.load()),
            static_cast<unsigned long long>(packetsIn_.load()),
            static_cast<unsigned long long>(framesOut_.load()),
            static_cast<unsigned long long>(totalDecodeUs_.load()));
    fclose(f);
    rename(tmp.c_str(), statusJsonPath_.c_str());
    chmod(statusJsonPath_.c_str(), 0644);
}

bool AvcodecBridge::Start(const std::string& sockPath, const std::string& statusJsonPath) {
    if (running_.load()) return true;
    sockPath_ = sockPath;
    statusJsonPath_ = statusJsonPath;
    size_t slash = sockPath.rfind('/');
    ipcDir_ = (slash != std::string::npos) ? sockPath.substr(0, slash) : "/tmp";

    ProbeCapabilities();

    unlink(sockPath_.c_str());
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        VDEC_LOGE("socket() failed: errno=%d", errno);
        return false;
    }
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (sockPath_.size() >= sizeof(addr.sun_path)) {
        close(fd);
        return false;
    }
    std::strncpy(addr.sun_path, sockPath_.c_str(), sizeof(addr.sun_path) - 1);
    if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        VDEC_LOGE("bind(%s) failed: errno=%d", sockPath_.c_str(), errno);
        close(fd);
        return false;
    }
    chmod(sockPath_.c_str(), 0666);
    if (listen(fd, 16) != 0) {
        VDEC_LOGE("listen() failed: errno=%d", errno);
        close(fd);
        return false;
    }
    listenFd_ = fd;
    running_.store(true);
    WriteStatusJson();
    acceptThread_ = std::thread(&AvcodecBridge::AcceptLoop, this);
    VDEC_LOGW("Started AvcodecBridge on %s (hwAvc=%d hwHevc=%d)",
              sockPath_.c_str(), hwAvcAvailable_ ? 1 : 0, hwHevcAvailable_ ? 1 : 0);
    return true;
}

void AvcodecBridge::Stop() {
    if (!running_.exchange(false)) return;
    if (listenFd_ >= 0) {
        shutdown(listenFd_, SHUT_RDWR);
        close(listenFd_);
        listenFd_ = -1;
    }
    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }
    if (!sockPath_.empty()) {
        unlink(sockPath_.c_str());
    }
    WriteStatusJson();
}

AvcodecBridgeStats AvcodecBridge::GetStats() const {
    AvcodecBridgeStats st;
    st.sessionsOpened = sessionsOpened_.load();
    st.activeSessions = activeSessions_.load();
    st.packetsIn = packetsIn_.load();
    st.framesOut = framesOut_.load();
    st.totalDecodeUs = totalDecodeUs_.load();
    st.hwAvcAvailable = hwAvcAvailable_;
    st.hwHevcAvailable = hwHevcAvailable_;
    st.hwAvcName = hwAvcName_;
    st.hwHevcName = hwHevcName_;
    return st;
}

void AvcodecBridge::AcceptLoop() {
    while (running_.load()) {
        struct pollfd pfd{};
        pfd.fd = listenFd_;
        pfd.events = POLLIN;
        int rc = poll(&pfd, 1, 250);
        if (rc <= 0) continue;
        int cfd = accept4(listenFd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) continue;
        std::thread([this, cfd]() {
            HandleClient(cfd);
            close(cfd);
        }).detach();
    }
}

void AvcodecBridge::HandleClient(int clientFd) {
#if defined(OHOS_BRIDGE_HEADLESS)
    (void)clientFd;
    return;
#else
    DecoderSession sess;
    sess.globalFramesOut = &framesOut_;
    bool sessionActive = false;
    std::vector<uint8_t> payloadBuf;

    auto sendError = [&](int32_t code) {
        SvboxAvRespHdr r{};
        r.magic = SVBOX_AVCODEC_MAGIC;
        r.status = code;
        WriteFull(clientFd, &r, sizeof(r));
    };

    auto collectFrames = [&](uint32_t waitMs, bool waitForOne, SvboxAvRespHdr& resp,
                             std::vector<SvboxAvFrameDesc>& outFrames) {
        std::unique_lock<std::mutex> lk(sess.mu);
        if (waitForOne && sess.readyOutputs.empty() && !sess.errorSeen && !sess.eosSeen && waitMs > 0) {
            sess.cvOut.wait_for(lk, std::chrono::milliseconds(waitMs), [&]() {
                return !sess.readyOutputs.empty() || sess.errorSeen || sess.eosSeen || sess.closed;
            });
        }
        while (!sess.readyOutputs.empty() && outFrames.size() < SVBOX_AVCODEC_MAX_BATCH) {
            outFrames.push_back(sess.readyOutputs.front());
            sess.readyOutputs.pop_front();
        }
        resp.magic = SVBOX_AVCODEC_MAGIC;
        resp.status = sess.errorSeen ? -5 : 0;
        resp.frame_count = static_cast<uint32_t>(outFrames.size());
    };

    while (running_.load()) {
        SvboxAvReqHdr req{};
        if (!ReadFull(clientFd, &req, sizeof(req))) break;
        if (req.magic != SVBOX_AVCODEC_MAGIC) {
            sendError(-EINVAL);
            break;
        }
        if (req.payload_len > 16u * 1024u * 1024u) {
            sendError(-E2BIG);
            break;
        }
        if (req.payload_len > 0) {
            payloadBuf.resize(req.payload_len);
            if (!ReadFull(clientFd, payloadBuf.data(), req.payload_len)) break;
        }

        if (req.cmd == SVBOX_AVCMD_OPEN) {
            sess.Close();
            sess.closed = false;
            sess.errorSeen = false;
            sess.eosSeen = false;
            sess.freeInputs.clear();
            sess.readyOutputs.clear();

            const char* mime = OH_AVCODEC_MIMETYPE_VIDEO_AVC;
            if (req.arg0 == SVBOX_CODEC_HEVC) mime = OH_AVCODEC_MIMETYPE_VIDEO_HEVC;
            else if (req.arg0 == SVBOX_CODEC_VP9) mime = "video/x-vnd.on2.vp9";
            else if (req.arg0 == SVBOX_CODEC_AV1) mime = "video/av01";

            uint32_t w = (req.arg1 >= 16u && req.arg1 <= 8192u) ? req.arg1 : 1280u;
            uint32_t h = (req.arg2 >= 16u && req.arg2 <= 8192u) ? req.arg2 : 720u;

            OH_AVCapability* hwCap = OH_AVCodec_GetCapabilityByCategory(mime, false, HARDWARE);
            if (hwCap) {
                const char* name = OH_AVCapability_GetName(hwCap);
                if (name && name[0]) {
                    sess.codec = OH_VideoDecoder_CreateByName(name);
                    if (sess.codec) {
                        sess.isHw = true;
                        sess.hwName = name;
                    }
                }
            }
            if (!sess.codec) {
                sess.codec = OH_VideoDecoder_CreateByMime(mime);
                sess.isHw = false;
                sess.hwName = "ohos.sw.fallback";
            }
            if (!sess.codec) {
                VDEC_LOGE("OPEN failed: unable to create decoder for %s", mime);
                sendError(-ENODEV);
                continue;
            }

            sess.shmBytes = SVBOX_AVCODEC_SHM_BYTES;
            sess.shmFd = CreateSharedFrameFile(ipcDir_, sess.shmBytes, &sess.shmMap);
            if (sess.shmFd < 0) {
                sess.Close();
                sendError(-ENOMEM);
                continue;
            }

            sess.picW = w;
            sess.picH = h;
            sess.stride = w;
            sess.sliceH = h;
            sess.ohPixFmt = AV_PIXEL_FORMAT_NV12;

            OH_AVCodecCallback cb{};
            cb.onError = &DecoderSession::OnError;
            cb.onStreamChanged = &DecoderSession::OnStreamChanged;
            cb.onNeedInputBuffer = &DecoderSession::OnNeedInputBuffer;
            cb.onNewOutputBuffer = &DecoderSession::OnNewOutputBuffer;
            OH_AVErrCode err = OH_VideoDecoder_RegisterCallback(sess.codec, cb, &sess);
            if (err != AV_ERR_OK) {
                VDEC_LOGE("RegisterCallback failed: %d", static_cast<int>(err));
                sess.Close();
                sendError(-EIO);
                continue;
            }

            auto tryConfigure = [&](int32_t pixFmt) -> OH_AVErrCode {
                OH_AVFormat* fmt = OH_AVFormat_Create();
                OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_WIDTH, static_cast<int32_t>(w));
                OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_HEIGHT, static_cast<int32_t>(h));
                OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_PIXEL_FORMAT, pixFmt);
                OH_AVErrCode rc = OH_VideoDecoder_Configure(sess.codec, fmt);
                OH_AVFormat_Destroy(fmt);
                return rc;
            };
            err = tryConfigure(AV_PIXEL_FORMAT_NV12);
            if (err != AV_ERR_OK) {
                sess.ohPixFmt = AV_PIXEL_FORMAT_YUVI420;
                err = tryConfigure(AV_PIXEL_FORMAT_YUVI420);
            }
            if (err == AV_ERR_OK) err = OH_VideoDecoder_Prepare(sess.codec);
            if (err == AV_ERR_OK) err = OH_VideoDecoder_Start(sess.codec);
            if (err != AV_ERR_OK) {
                VDEC_LOGE("Configure/Prepare/Start failed for %s (%ux%u): err=%d", mime, w, h, static_cast<int>(err));
                sess.Close();
                sendError(-EIO);
                continue;
            }

            if (!sessionActive) {
                sessionActive = true;
                sessionsOpened_.fetch_add(1, std::memory_order_relaxed);
                activeSessions_.fetch_add(1, std::memory_order_relaxed);
                WriteStatusJson();
            }

            VDEC_LOGW("OPEN OK: mime=%s %ux%u hw=%d name=%s pixfmt=%d",
                      mime, w, h, sess.isHw ? 1 : 0, sess.hwName.c_str(), sess.ohPixFmt);

            SvboxAvRespHdr resp{};
            resp.magic = SVBOX_AVCODEC_MAGIC;
            resp.status = 0;
            resp.is_hw = sess.isHw ? 1u : 0u;
            resp.shm_bytes = static_cast<uint32_t>(sess.shmBytes);
            resp.pixfmt = (sess.ohPixFmt == AV_PIXEL_FORMAT_YUVI420) ? SVBOX_PIXFMT_I420 : SVBOX_PIXFMT_NV12;
            std::strncpy(resp.hw_name, sess.hwName.c_str(), sizeof(resp.hw_name) - 1);
            if (!SendRespWithFd(clientFd, resp, sess.shmFd)) break;

        } else if (req.cmd == SVBOX_AVCMD_DECODE) {
            if (!sess.codec) {
                sendError(-EINVAL);
                continue;
            }
            auto t0 = std::chrono::steady_clock::now();
            InputSlot slot{};
            bool gotIn = false;
            {
                std::unique_lock<std::mutex> lk(sess.mu);
                gotIn = sess.cvIn.wait_for(lk, std::chrono::milliseconds(2000), [&]() {
                    return !sess.freeInputs.empty() || sess.errorSeen || sess.closed;
                });
                if (gotIn && !sess.freeInputs.empty()) {
                    slot = sess.freeInputs.front();
                    sess.freeInputs.pop_front();
                } else {
                    gotIn = false;
                }
            }
            if (!gotIn || !slot.buffer) {
                sendError(-ETIMEDOUT);
                continue;
            }

            uint8_t* dst = OH_AVBuffer_GetAddr(slot.buffer);
            int32_t cap = OH_AVBuffer_GetCapacity(slot.buffer);
            uint32_t copyLen = req.payload_len;
            if (copyLen > 0 && (!dst || cap < static_cast<int32_t>(copyLen))) {
                VDEC_LOGE("Input buffer too small: need=%u cap=%d", copyLen, cap);
                copyLen = (dst && cap > 0) ? static_cast<uint32_t>(cap) : 0u;
            }
            if (copyLen > 0) {
                std::memcpy(dst, payloadBuf.data(), copyLen);
            }

            OH_AVCodecBufferAttr attr{};
            attr.pts = req.pts_us;
            attr.size = static_cast<int32_t>(copyLen);
            attr.offset = 0;
            attr.flags = AVCODEC_BUFFER_FLAGS_NONE;
            if (req.flags & SVBOX_AVFLAG_EOS) attr.flags |= AVCODEC_BUFFER_FLAGS_EOS;
            if (req.flags & SVBOX_AVFLAG_SYNC) attr.flags |= AVCODEC_BUFFER_FLAGS_SYNC_FRAME;
            if (req.flags & SVBOX_AVFLAG_CSD) attr.flags |= AVCODEC_BUFFER_FLAGS_CODEC_DATA;

            OH_AVBuffer_SetBufferAttr(slot.buffer, &attr);
            OH_AVErrCode err = OH_VideoDecoder_PushInputBuffer(sess.codec, slot.index);
            if (err != AV_ERR_OK) {
                VDEC_LOGE("PushInputBuffer(%u) failed: %d", slot.index, static_cast<int>(err));
                sendError(-EIO);
                continue;
            }
            uint64_t pkts = packetsIn_.fetch_add(1, std::memory_order_relaxed) + 1;

            SvboxAvRespHdr resp{};
            std::vector<SvboxAvFrameDesc> frames;
            uint32_t waitMs = req.arg0;
            bool needWait = (waitMs > 0) || ((req.flags & SVBOX_AVFLAG_EOS) != 0);
            if ((req.flags & SVBOX_AVFLAG_EOS) && waitMs == 0) waitMs = 200;
            collectFrames(waitMs, needWait, resp, frames);

            auto t1 = std::chrono::steady_clock::now();
            totalDecodeUs_.fetch_add(
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()),
                std::memory_order_relaxed);
            if ((pkts & 63u) == 1u) WriteStatusJson();

            if (!WriteFull(clientFd, &resp, sizeof(resp))) break;
            if (!frames.empty() && !WriteFull(clientFd, frames.data(), frames.size() * sizeof(SvboxAvFrameDesc))) break;

        } else if (req.cmd == SVBOX_AVCMD_POLL) {
            if (!sess.codec) {
                sendError(-EINVAL);
                continue;
            }
            SvboxAvRespHdr resp{};
            std::vector<SvboxAvFrameDesc> frames;
            uint32_t waitMs = (req.arg0 > 0) ? req.arg0 : 20u;
            collectFrames(waitMs, true, resp, frames);
            if (!WriteFull(clientFd, &resp, sizeof(resp))) break;
            if (!frames.empty() && !WriteFull(clientFd, frames.data(), frames.size() * sizeof(SvboxAvFrameDesc))) break;

        } else if (req.cmd == SVBOX_AVCMD_FLUSH) {
            if (sess.codec) {
                OH_AVErrCode err = OH_VideoDecoder_Flush(sess.codec);
                {
                    std::lock_guard<std::mutex> lk(sess.mu);
                    sess.freeInputs.clear();
                    sess.readyOutputs.clear();
                    sess.eosSeen = false;
                    sess.errorSeen = false;
                }
                if (err == AV_ERR_OK) {
                    err = OH_VideoDecoder_Start(sess.codec);
                }
                SvboxAvRespHdr resp{};
                resp.magic = SVBOX_AVCODEC_MAGIC;
                resp.status = (err == AV_ERR_OK) ? 0 : -EIO;
                if (!WriteFull(clientFd, &resp, sizeof(resp))) break;
            } else {
                sendError(-EINVAL);
            }

        } else if (req.cmd == SVBOX_AVCMD_CLOSE) {
            sess.Close();
            SvboxAvRespHdr resp{};
            resp.magic = SVBOX_AVCODEC_MAGIC;
            resp.status = 0;
            WriteFull(clientFd, &resp, sizeof(resp));
            break;
        } else {
            sendError(-ENOSYS);
        }
    }

    sess.Close();
    if (sessionActive) {
        activeSessions_.fetch_sub(1, std::memory_order_relaxed);
        WriteStatusJson();
    }
#endif
}

} // namespace ohos_bridge
