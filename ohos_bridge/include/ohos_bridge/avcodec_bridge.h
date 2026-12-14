/* SPDX-License-Identifier: MIT */
/* HarmonyOS AVCodec Kit (OH_VideoDecoder) hardware video decoder bridge server.
 * Listens on AF_UNIX (<runBase>/ipc/avcodec.sock) and serves Android 14 Codec2
 * HAL decoder instances using native HarmonyOS hardware VPU acceleration. */
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace ohos_bridge {

struct AvcodecBridgeStats {
    uint64_t sessionsOpened = 0;
    uint64_t activeSessions = 0;
    uint64_t packetsIn = 0;
    uint64_t framesOut = 0;
    uint64_t totalDecodeUs = 0;
    bool hwAvcAvailable = false;
    bool hwHevcAvailable = false;
    std::string hwAvcName;
    std::string hwHevcName;
};

class AvcodecBridge {
public:
    static AvcodecBridge& Instance();

    bool Start(const std::string& sockPath, const std::string& statusJsonPath = "");
    void Stop();
    bool IsRunning() const { return running_.load(); }
    AvcodecBridgeStats GetStats() const;

private:
    AvcodecBridge() = default;
    ~AvcodecBridge();

    void AcceptLoop();
    void HandleClient(int clientFd);
    void ProbeCapabilities();
    void WriteStatusJson();

    std::atomic<bool> running_{false};
    int listenFd_ = -1;
    std::string sockPath_;
    std::string ipcDir_;
    std::string statusJsonPath_;
    std::thread acceptThread_;

    std::atomic<uint64_t> sessionsOpened_{0};
    std::atomic<uint64_t> activeSessions_{0};
    std::atomic<uint64_t> packetsIn_{0};
    std::atomic<uint64_t> framesOut_{0};
    std::atomic<uint64_t> totalDecodeUs_{0};
    bool hwAvcAvailable_ = false;
    bool hwHevcAvailable_ = false;
    std::string hwAvcName_;
    std::string hwHevcName_;
};

} // namespace ohos_bridge
