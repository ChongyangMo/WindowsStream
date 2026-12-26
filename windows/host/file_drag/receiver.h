#pragma once

#include "../../shared/file_drag.h"
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

class HostChannel;

namespace filedrag {
class Receiver {
public:
    explicit Receiver(HostChannel& channel);
    ~Receiver();
    bool Start();
    bool Handle(uint8_t type, const std::vector<uint8_t>& payload);

private:
    struct Batch;
    struct Task {
        uint8_t type = 0;
        std::vector<uint8_t> payload;
    };
    void WorkerLoop();
    void Process(uint8_t type, const std::vector<uint8_t>& payload);
    void Offer(const std::vector<uint8_t>& payload, uint32_t id);
    void Write(const std::vector<uint8_t>& payload);
    void Finish(DWORD error);
    void Reply(uint32_t id, UploadStatus status, uint16_t completed = 0, DWORD error = 0);

    HostChannel& channel_;
    bool enabled_ = false;
    std::unique_ptr<Batch> batch_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Task> queue_;
    bool stopping_ = false;
    std::thread worker_;
};
}
