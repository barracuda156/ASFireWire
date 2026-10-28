// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// control_server.hpp -- the daemon's Mach control service (BUILD_PLAN.md
// "M2.8 plan", decision 8; wire format in shared/asfw_hal_proto.h). Receives
// on a CFMachPort source attached to the main run loop -- the same loop the
// session pumps, so every request is handled between filler-monitor
// iterations on the run-loop thread, never concurrently with the session.
// Requests that need the device (SET_RATE) are parked: the session polls
// PendingCommand() each monitor iteration, performs the change, and the
// reply goes out from CompleteRateChange(). Everything else replies inline.
//
// Client lifetime: ATTACH carries a send right to the client's session port;
// a dead-name notification on it (requested here, delivered on the service
// port) detaches the client and releases its IO -- no protocol needed when
// a client dies (coreaudiod restart, app crash). Mac-only.

#pragma once

#include "shm_plane.hpp"

#include "../../legacyaudio/audio_session.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace asfwhal {

class ControlServer {
  public:
    ControlServer();
    ~ControlServer();

    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;

    /// Checks the service in with launchd (bootstrap_check_in); when not
    /// launched by launchd, registers it in the caller's bootstrap namespace
    /// instead (manual runs). Attaches the receive source to the current run
    /// loop.
    [[nodiscard]] bool Start(const std::string& serviceName, ShmPlane& plane, std::string& error);
    void Stop();

    /// Polled by the session (SessionHooks::pollCommand): a parked SET_RATE
    /// becomes kSetRate once; kStop never originates here (SIGTERM does it).
    legacyaudio::session::SessionCommand PendingCommand();

    /// The session reports the outcome; the parked requester gets its reply.
    void CompleteRateChange(uint32_t rateHz, bool ok, const std::string& failure);

    /// Daemon state for replies / the control page.
    void SetState(uint32_t state, uint32_t nominalRate, bool haveDevice);

    [[nodiscard]] bool IoActive() const { return ioOwner_ != 0; }
    [[nodiscard]] uint32_t Clients() const { return static_cast<uint32_t>(clients_.size()); }

    /// Invoked (run-loop thread) when IO becomes active / inactive.
    std::function<void(bool active)> onIoActiveChanged;

    // Internal: the CFMachPort callback trampoline needs it.
    void HandleMessage(void* msg, long size);

  private:
    struct Client {
        uint32_t port{0}; ///< send right to the client's session port
        uint32_t pid{0};
        uint32_t kind{0};
        bool holdsIo{false};
    };
    struct ParkedRateChange {
        bool active{false};
        uint32_t rateHz{0};
        uint32_t replyPort{0};
        uint32_t replyBits{0};
        uint32_t clientPort{0};
    };

    Client* FindClient(uint32_t port);
    void DetachClient(uint32_t port, const char* why);
    void ReleaseIo(Client& c);
    void ReplySimple(const void* request, uint32_t status);
    void ReplyAttach(const void* request, uint32_t status);
    void FillReplyWords(uint32_t* words, uint32_t status);

    ShmPlane* plane_{nullptr};
    uint32_t servicePort_{0};
    void* cfPort_{nullptr};   // CFMachPortRef
    void* cfSource_{nullptr}; // CFRunLoopSourceRef
    bool registeredManually_{false};
    std::string serviceName_;
    std::vector<Client> clients_;
    uint32_t ioOwner_{0};
    uint32_t ioCount_{0};
    ParkedRateChange parked_;
    uint32_t state_{0};
    uint32_t nominalRate_{0};
    bool haveDevice_{false};
    uint32_t daemonEpoch_{0};
};

} // namespace asfwhal
