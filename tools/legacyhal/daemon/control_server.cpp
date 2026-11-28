// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "control_server.hpp"

#include "../shared/asfw_hal_proto.h"

#include <cstdio>
#include <cstring>

#include <CoreFoundation/CoreFoundation.h>
// mach.h's C panic() collides with the legacy mockroot's C++ panic() stub.
#define panic asfw_mach_h_panic
#include <mach/mach.h>
#undef panic
#include <mach/notify.h>
#include <servers/bootstrap.h>
#include <unistd.h>

namespace asfwhal {
namespace {

void ControlPortCallback(CFMachPortRef /*port*/, void* msg, CFIndex size, void* info) {
    auto* self = static_cast<ControlServer*>(info);
    if (self != nullptr) {
        self->HandleMessage(msg, static_cast<long>(size));
    }
}

} // namespace

ControlServer::ControlServer() {}

ControlServer::~ControlServer() { Stop(); }

bool ControlServer::Start(const std::string& serviceName, ShmPlane& plane, std::string& error) {
    plane_ = &plane;
    serviceName_ = serviceName;
    daemonEpoch_ = static_cast<uint32_t>(getpid()) ^ static_cast<uint32_t>(time(nullptr));
    if (daemonEpoch_ == 0) {
        daemonEpoch_ = 1;
    }
    plane_->Control()->daemon_epoch = daemonEpoch_;

    mach_port_t port = MACH_PORT_NULL;
    kern_return_t kr = bootstrap_check_in(bootstrap_port, serviceName.c_str(), &port);
    if (kr != KERN_SUCCESS) {
        // Not launched by launchd with a MachServices entry: register in
        // this process's bootstrap namespace (manual / development runs).
        // bootstrap_register is deprecated since 10.5 but works on both
        // targets; a LaunchDaemon plist is the supported installation.
        kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
        if (kr != KERN_SUCCESS) {
            error = std::string("mach_port_allocate: ") + mach_error_string(kr);
            return false;
        }
        kr = mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
        if (kr != KERN_SUCCESS) {
            error = std::string("mach_port_insert_right: ") + mach_error_string(kr);
            return false;
        }
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        kr = bootstrap_register(bootstrap_port, const_cast<char*>(serviceName.c_str()), port);
#pragma GCC diagnostic pop
        if (kr != KERN_SUCCESS) {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "bootstrap_check_in and bootstrap_register both failed for %s (%s) "
                          "-- run from launchd, or no other instance may hold the name",
                          serviceName.c_str(), bootstrap_strerror(kr));
            error = buf;
            return false;
        }
        registeredManually_ = true;
        std::printf("control: registered %s in this session's bootstrap namespace "
                    "(manual run; LaunchDaemon install is the supported way)\n",
                    serviceName.c_str());
    } else {
        std::printf("control: checked in %s with launchd\n", serviceName.c_str());
    }
    servicePort_ = port;

    CFMachPortContext context;
    std::memset(&context, 0, sizeof(context));
    context.info = this;
    Boolean shouldFree = false;
    CFMachPortRef cfPort = CFMachPortCreateWithPort(kCFAllocatorDefault, port,
                                                    &ControlPortCallback, &context, &shouldFree);
    if (cfPort == nullptr) {
        error = "CFMachPortCreateWithPort failed";
        return false;
    }
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, cfPort, 0);
    if (source == nullptr) {
        CFRelease(cfPort);
        error = "CFMachPortCreateRunLoopSource failed";
        return false;
    }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopDefaultMode);
    cfPort_ = cfPort;
    cfSource_ = source;
    return true;
}

void ControlServer::Stop() {
    for (Client& c : clients_) {
        if (c.port != 0) {
            (void)mach_port_deallocate(mach_task_self(), static_cast<mach_port_t>(c.port));
        }
    }
    clients_.clear();
    ioOwner_ = 0;
    ioCount_ = 0;
    if (parked_.active) {
        CompleteRateChange(parked_.rateHz, false, "daemon stopping");
    }
    if (cfSource_ != nullptr) {
        CFRunLoopRemoveSource(CFRunLoopGetCurrent(), static_cast<CFRunLoopSourceRef>(cfSource_),
                              kCFRunLoopDefaultMode);
        CFRelease(static_cast<CFRunLoopSourceRef>(cfSource_));
        cfSource_ = nullptr;
    }
    if (cfPort_ != nullptr) {
        CFMachPortInvalidate(static_cast<CFMachPortRef>(cfPort_));
        CFRelease(static_cast<CFMachPortRef>(cfPort_));
        cfPort_ = nullptr;
    }
    if (servicePort_ != 0) {
        (void)mach_port_mod_refs(mach_task_self(), static_cast<mach_port_t>(servicePort_),
                                 MACH_PORT_RIGHT_RECEIVE, -1);
        servicePort_ = 0;
    }
}

legacyaudio::session::SessionCommand ControlServer::PendingCommand() {
    legacyaudio::session::SessionCommand cmd;
    if (parked_.active) {
        cmd.kind = legacyaudio::session::SessionCommand::Kind::kSetRate;
        cmd.rateHz = parked_.rateHz;
    }
    return cmd;
}

void ControlServer::SetState(uint32_t state, uint32_t nominalRate, bool haveDevice) {
    state_ = state;
    nominalRate_ = nominalRate;
    haveDevice_ = haveDevice;
}

void ControlServer::FillReplyWords(uint32_t* words, uint32_t status) {
    std::memset(words, 0, ASFW_HAL_MSG_WORDS * sizeof(uint32_t));
    words[0] = status;
    words[1] = plane_ != nullptr ? plane_->Bytes() : 0;
    words[2] = daemonEpoch_;
    words[3] = nominalRate_;
    words[4] = state_;
}

// On receive the kernel swaps the port fields: msgh_remote_port is the
// sender's reply port (the send-once right made for us), and the remote
// bits are that right's type -- the MIG server convention.
void ControlServer::ReplySimple(const void* request, uint32_t status) {
    const auto* req = static_cast<const mach_msg_header_t*>(request);
    if (req->msgh_remote_port == MACH_PORT_NULL) {
        return;
    }
    asfw_hal_msg_t reply;
    std::memset(&reply, 0, sizeof(reply));
    reply.head.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(req->msgh_bits), 0);
    reply.head.msgh_size = sizeof(reply);
    reply.head.msgh_remote_port = req->msgh_remote_port;
    reply.head.msgh_local_port = MACH_PORT_NULL;
    reply.head.msgh_id = req->msgh_id + ASFW_HAL_REPLY_ID_OFFSET;
    FillReplyWords(reply.words, status);
    const kern_return_t kr = mach_msg(&reply.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                                      sizeof(reply), 0, MACH_PORT_NULL, 100, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS) {
        std::fprintf(stderr, "control: reply send failed (%s)\n", mach_error_string(kr));
        if (kr == MACH_SEND_TIMED_OUT) {
            mach_msg_destroy(&reply.head);
        }
    }
}

void ControlServer::ReplyAttach(const void* request, uint32_t status) {
    const auto* req = static_cast<const mach_msg_header_t*>(request);
    if (req->msgh_remote_port == MACH_PORT_NULL) {
        return;
    }
    asfw_hal_port_msg_t reply;
    std::memset(&reply, 0, sizeof(reply));
    reply.head.msgh_bits =
        MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(req->msgh_bits), 0) | MACH_MSGH_BITS_COMPLEX;
    reply.head.msgh_size = sizeof(reply);
    reply.head.msgh_remote_port = req->msgh_remote_port;
    reply.head.msgh_local_port = MACH_PORT_NULL;
    reply.head.msgh_id = req->msgh_id + ASFW_HAL_REPLY_ID_OFFSET;
    reply.body.msgh_descriptor_count = 1;
    reply.port.name = status == ASFW_HAL_OK ? static_cast<mach_port_t>(plane_->MemoryEntryPort())
                                            : MACH_PORT_NULL;
    reply.port.disposition = MACH_MSG_TYPE_COPY_SEND;
    reply.port.type = MACH_MSG_PORT_DESCRIPTOR;
    FillReplyWords(reply.words, status);
    const kern_return_t kr = mach_msg(&reply.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                                      sizeof(reply), 0, MACH_PORT_NULL, 100, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS) {
        std::fprintf(stderr, "control: attach reply send failed (%s)\n", mach_error_string(kr));
        if (kr == MACH_SEND_TIMED_OUT) {
            mach_msg_destroy(&reply.head);
        }
    }
}

ControlServer::Client* ControlServer::FindClient(uint32_t port) {
    for (Client& c : clients_) {
        if (c.port == port) {
            return &c;
        }
    }
    return nullptr;
}

void ControlServer::ReleaseIo(Client& c) {
    if (!c.holdsIo) {
        return;
    }
    c.holdsIo = false;
    if (ioOwner_ == c.port) {
        ioCount_ = 0;
        ioOwner_ = 0;
        plane_->Control()->io_active = 0;
        if (onIoActiveChanged) {
            onIoActiveChanged(false);
        }
        std::printf("control: IO stopped (client pid %u)\n", c.pid);
    }
}

void ControlServer::DetachClient(uint32_t port, const char* why) {
    for (std::size_t i = 0; i < clients_.size(); ++i) {
        if (clients_[i].port == port) {
            ReleaseIo(clients_[i]);
            std::printf("control: client pid %u detached (%s)\n", clients_[i].pid, why);
            (void)mach_port_deallocate(mach_task_self(), static_cast<mach_port_t>(port));
            clients_.erase(clients_.begin() + static_cast<long>(i));
            return;
        }
    }
}

void ControlServer::CompleteRateChange(uint32_t rateHz, bool ok, const std::string& failure) {
    if (!parked_.active) {
        return;
    }
    if (!ok) {
        std::printf("control: rate change to %u Hz failed: %s\n", parked_.rateHz,
                    failure.c_str());
    }
    asfw_hal_msg_t reply;
    std::memset(&reply, 0, sizeof(reply));
    reply.head.msgh_bits = MACH_MSGH_BITS(parked_.replyBits, 0);
    reply.head.msgh_size = sizeof(reply);
    reply.head.msgh_remote_port = static_cast<mach_port_t>(parked_.replyPort);
    reply.head.msgh_local_port = MACH_PORT_NULL;
    reply.head.msgh_id = ASFW_HAL_OP_SET_RATE + ASFW_HAL_REPLY_ID_OFFSET;
    nominalRate_ = rateHz;
    FillReplyWords(reply.words, ok ? ASFW_HAL_OK : ASFW_HAL_ERR_RATE);
    parked_.active = false;
    const kern_return_t kr = mach_msg(&reply.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                                      sizeof(reply), 0, MACH_PORT_NULL, 100, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS) {
        std::fprintf(stderr, "control: set-rate reply failed (%s)\n", mach_error_string(kr));
        if (kr == MACH_SEND_TIMED_OUT) {
            mach_msg_destroy(&reply.head);
        }
    }
}

void ControlServer::HandleMessage(void* msg, long size) {
    auto* head = static_cast<mach_msg_header_t*>(msg);
    if (head == nullptr || size < static_cast<long>(sizeof(mach_msg_header_t))) {
        return;
    }

    // Dead-name notification: a client's session port died with it.
    if (head->msgh_id == MACH_NOTIFY_DEAD_NAME) {
        if (size >= static_cast<long>(sizeof(mach_dead_name_notification_t))) {
            auto* n = static_cast<mach_dead_name_notification_t*>(msg);
            DetachClient(static_cast<uint32_t>(n->not_port), "process died");
            // The notification carries a reference on the dead name.
            (void)mach_port_deallocate(mach_task_self(), n->not_port);
        }
        return;
    }

    const bool complex = (head->msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0;
    uint32_t* words = nullptr;
    mach_port_t carried = MACH_PORT_NULL;
    if (complex) {
        if (size < static_cast<long>(sizeof(asfw_hal_port_msg_t))) {
            mach_msg_destroy(head);
            return;
        }
        auto* m = static_cast<asfw_hal_port_msg_t*>(msg);
        if (m->body.msgh_descriptor_count != 1 || m->port.type != MACH_MSG_PORT_DESCRIPTOR) {
            mach_msg_destroy(head);
            return;
        }
        carried = m->port.name;
        words = m->words;
    } else {
        if (size < static_cast<long>(sizeof(asfw_hal_msg_t))) {
            ReplySimple(msg, ASFW_HAL_ERR_INVALID);
            return;
        }
        words = static_cast<asfw_hal_msg_t*>(msg)->words;
    }
    if (words[0] != ASFW_HAL_PROTO_VERSION) {
        if (carried != MACH_PORT_NULL) {
            (void)mach_port_deallocate(mach_task_self(), carried);
        }
        complex ? ReplyAttach(msg, ASFW_HAL_ERR_VERSION) : ReplySimple(msg, ASFW_HAL_ERR_VERSION);
        return;
    }
    const uint32_t pid = words[1];
    const uint32_t kind = words[2];
    const uint32_t arg = words[3];
    // The requester's identity for non-attach ops is the client session
    // port it registered -- carried in words[5] as the name the DAEMON
    // knows it by is impossible for the client to know, so clients send
    // their pid and we match on pid + kind (one shim per process).
    Client* client = nullptr;
    for (Client& c : clients_) {
        if (c.pid == pid && c.kind == kind) {
            client = &c;
            break;
        }
    }

    switch (head->msgh_id) {
    case ASFW_HAL_OP_PING:
        ReplySimple(msg, ASFW_HAL_OK);
        break;

    case ASFW_HAL_OP_ATTACH: {
        if (!complex || carried == MACH_PORT_NULL) {
            ReplyAttach(msg, ASFW_HAL_ERR_INVALID);
            break;
        }
        if (client != nullptr) {
            // Re-attach from the same process (e.g. after a daemon-side
            // detach): replace the session port.
            DetachClient(client->port, "re-attach");
        }
        Client c;
        c.port = static_cast<uint32_t>(carried);
        c.pid = pid;
        c.kind = kind;
        mach_port_t previous = MACH_PORT_NULL;
        const kern_return_t kr = mach_port_request_notification(
            mach_task_self(), carried, MACH_NOTIFY_DEAD_NAME, 0,
            static_cast<mach_port_t>(servicePort_), MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous);
        if (kr != KERN_SUCCESS) {
            std::fprintf(stderr, "control: dead-name notification request failed (%s)\n",
                         mach_error_string(kr));
        }
        if (previous != MACH_PORT_NULL) {
            (void)mach_port_deallocate(mach_task_self(), previous);
        }
        clients_.push_back(c);
        std::printf("control: client pid %u (%s) attached\n", pid,
                    kind == ASFW_HAL_CLIENT_ASP   ? "AudioServerPlugIn"
                    : kind == ASFW_HAL_CLIENT_AHP ? "AudioHardwarePlugIn"
                                                  : "tool");
        ReplyAttach(msg, ASFW_HAL_OK);
        break;
    }

    case ASFW_HAL_OP_DETACH:
        if (client != nullptr) {
            DetachClient(client->port, "detach");
        }
        ReplySimple(msg, ASFW_HAL_OK);
        break;

    case ASFW_HAL_OP_START_IO: {
        if (client == nullptr) {
            ReplySimple(msg, ASFW_HAL_ERR_INVALID);
            break;
        }
        if (ioOwner_ != 0 && ioOwner_ != client->port) {
            ReplySimple(msg, ASFW_HAL_ERR_BUSY); // decision 11: one IO client
            break;
        }
        if (ioOwner_ == 0) {
            ioOwner_ = client->port;
            ioCount_ = 0;
            plane_->ClearOutputRing();
            volatile asfw_hal_control* ctl = plane_->Control();
            ctl->io_generation = ctl->io_generation + 1;
            ctl->counters.io_starts = ctl->counters.io_starts + 1;
            ctl->io_active = 1;
            if (onIoActiveChanged) {
                onIoActiveChanged(true);
            }
            std::printf("control: IO started (client pid %u)\n", pid);
        }
        ++ioCount_;
        client->holdsIo = true;
        ReplySimple(msg, ASFW_HAL_OK);
        break;
    }

    case ASFW_HAL_OP_STOP_IO: {
        if (client == nullptr || !client->holdsIo) {
            ReplySimple(msg, ASFW_HAL_ERR_INVALID);
            break;
        }
        if (ioCount_ > 0) {
            --ioCount_;
        }
        if (ioCount_ == 0) {
            ReleaseIo(*client);
        }
        ReplySimple(msg, ASFW_HAL_OK);
        break;
    }

    case ASFW_HAL_OP_SET_RATE: {
        if (client == nullptr) {
            ReplySimple(msg, ASFW_HAL_ERR_INVALID);
            break;
        }
        if (arg == nominalRate_ && haveDevice_) {
            ReplySimple(msg, ASFW_HAL_OK);
            break;
        }
        if (!haveDevice_) {
            // No session to reconfigure: remember the wish as the nominal
            // rate for the next bring-up and acknowledge.
            nominalRate_ = arg;
            ReplySimple(msg, ASFW_HAL_OK);
            break;
        }
        if (parked_.active) {
            ReplySimple(msg, ASFW_HAL_ERR_BUSY);
            break;
        }
        // Park: the session performs the change and CompleteRateChange()
        // answers. Keep the reply right (a send-once right we own now).
        parked_.active = true;
        parked_.rateHz = arg;
        parked_.replyPort = static_cast<uint32_t>(head->msgh_remote_port);
        parked_.replyBits = MACH_MSGH_BITS_REMOTE(head->msgh_bits);
        parked_.clientPort = client->port;
        head->msgh_remote_port = MACH_PORT_NULL; // ownership moved to parked_
        std::printf("control: rate change to %u Hz requested by pid %u\n", arg, pid);
        break;
    }

    default:
        ReplySimple(msg, ASFW_HAL_ERR_INVALID);
        break;
    }
}

} // namespace asfwhal
