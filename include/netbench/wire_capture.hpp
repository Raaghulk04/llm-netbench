#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "netbench/types.hpp"

// Wraps PcapPlusPlus to count TCP packets and total bytes ("on the wire")
// exchanged with one server IP and port while a request is running.

namespace pcpp {
class PcapLiveDevice;
class RawPacket;
}  // namespace pcpp

namespace netbench {

// Resolves a hostname (like "api.openai.com") to an IPv4 address string.
// Returns "" if lookup fails.
std::string resolve_ipv4(const std::string& host);

class WireCapture {
public:
    WireCapture() = default;
    ~WireCapture();

    // Copying a live capture object would be a bug, so disable copy.
    WireCapture(const WireCapture&) = delete;
    WireCapture& operator=(const WireCapture&) = delete;

    // Begins capturing TCP traffic to `peer_ip:port`.
    // Returns false if capture could not start (for example, missing sudo/CAP_NET_RAW).
    bool start(const std::string& peer_ip, uint16_t port,
               const std::string& interface_override = "");

    // Stops capturing and returns the counted packets/bytes.
    WireMetrics stop();

private:
    // Callback invoked by PcapPlusPlus on a background thread for each packet.
    static void on_packet(pcpp::RawPacket* packet, pcpp::PcapLiveDevice* dev, void* user_data);

    pcpp::PcapLiveDevice* device_ = nullptr;
    bool capturing_ = false;
    std::string interface_name_;
    std::string peer_ip_;
    std::string error_;

    // std::atomic makes these counters safe to update from the capture thread
    // while the main thread runs the HTTP request.
    std::atomic<uint64_t> packets_tx_{0};
    std::atomic<uint64_t> packets_rx_{0};
    std::atomic<uint64_t> bytes_tx_{0};
    std::atomic<uint64_t> bytes_rx_{0};
};

}  // namespace netbench
