#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace vise_vfs {

// Checks stream files on helper threads between the plugin's scan and the game's first
// archive mount, which otherwise opens every file one after another while the game waits.
// On Windows the first open of a file waits for its antivirus scan, several milliseconds
// each time, and scans of different files run side by side.
class StreamPreflight {
public:
    struct File {
        std::string path;
        std::string ext;
    };
    // True when the file may be used.
    using Check = bool (*)(std::string_view utf8_path, std::string_view ext);

    StreamPreflight() = default;
    ~StreamPreflight() { stop(); }
    StreamPreflight(const StreamPreflight&) = delete;
    StreamPreflight& operator=(const StreamPreflight&) = delete;

    // The helpers take the files in the given order. `generation` names this list for
    // accepted(). If not every helper can be started, this throws, and those that run do
    // the work.
    void start(uint64_t generation, std::vector<File> files, unsigned helpers, Check check) {
        stop();
        if (check == nullptr) {
            return;
        }
        std::vector<State> states(files.size(), State::Unchecked);
        {
            std::lock_guard lock(mutex_);
            states_.swap(states);
            generation_ = generation;
            next_ = 0u;
            accepted_ = 0u;
            stopping_ = false;
        }
        changed_.notify_all();
        files_ = std::move(files);
        check_ = check;
        const auto count = std::min<std::size_t>(helpers, files_.size());
        while (helpers_.size() < count) {
            helpers_.emplace_back([this] { run(); });
        }
    }

    // Each helper ends after the file it is checking. The rest is left to the caller.
    void request_stop() noexcept {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }

    // Also waits until the helpers have ended.
    void stop() noexcept {
        request_stop();
        for (auto& helper : helpers_) {
            helper.join();
        }
        helpers_.clear();
    }

    // True if a helper has accepted the file, after waiting if it is being checked now.
    // Otherwise the caller has to check it. No helper will take it then.
    [[nodiscard]] bool accepted(uint64_t generation, std::size_t i) {
        std::unique_lock lock(mutex_);
        if (generation != generation_ || i >= states_.size()) {
            return false;
        }
        if (states_[i] == State::Unchecked) {
            states_[i] = State::LeftToCaller;
        }
        // start() may have put a new list in place by then.
        changed_.wait(lock, [&] { return generation != generation_ || states_[i] != State::Checking; });
        return generation == generation_ && states_[i] == State::Accepted;
    }

    // How many files of this list the helpers have accepted so far.
    [[nodiscard]] std::size_t accepted_count(uint64_t generation) const {
        std::lock_guard lock(mutex_);
        return generation == generation_ ? accepted_ : 0u;
    }

private:
    enum class State : uint8_t { Unchecked, Checking, Accepted, LeftToCaller };

    void run() noexcept {
        std::unique_lock lock(mutex_);
        while (!stopping_ && next_ < files_.size()) {
            const std::size_t i = next_++;
            if (states_[i] != State::Unchecked) {
                continue;
            }
            states_[i] = State::Checking;
            lock.unlock();
            bool accepted = false;
            try {
                accepted = check_(files_[i].path, files_[i].ext);
            } catch (...) {
            }
            lock.lock();
            states_[i] = accepted ? State::Accepted : State::LeftToCaller;
            accepted_ += accepted ? 1u : 0u;
            changed_.notify_all();
        }
    }

    std::vector<std::thread> helpers_{}; // Only start() and stop() use these.
    std::vector<File> files_{};          // Not changed while helpers run, like check_.
    Check check_ = nullptr;

    mutable std::mutex mutex_{}; // Guards everything below.
    std::condition_variable changed_{};
    std::vector<State> states_{};
    std::size_t next_ = 0u;
    std::size_t accepted_ = 0u;
    bool stopping_ = false;
    uint64_t generation_ = 0u;
};

} // namespace vise_vfs
