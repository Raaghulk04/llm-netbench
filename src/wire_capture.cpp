#include "netbench/wire_capture.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <thread>

#include "IPv4Layer.h"
#include "Packet.h"
#include "PcapLiveDevice.h"
#include "PcapLiveDeviceList.h"
#include "RawPacket.h"

namespace netbench {

namespace {

// Asks the OS which local IP address it would use to reach `peer_ip:port`.
// Calling connect() on a UDP socket does NOT send any packets on the network;
// it just lets us read the chosen outgoing interface IP with getsockname().
std::string find_local_ipv4_for_peer(const std::string& peer_ip, uint16_t port) {
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        return "";
    }

    sockaddr_in remote{};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(port);
    if (inet_pton(AF_INET, peer_ip.c_str(), &remote.sin_addr) != 1) {
        close(sock);
        return "";
    }

    std::string local_ip;
    if (connect(sock, reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)) == 0) {
        sockaddr_in local{};
        socklen_t len = sizeof(local);
        if (getsockname(sock, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            char text[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &local.sin_addr, text, sizeof(text)) != nullptr) {
                local_ip = text;
            }
        }
    }

    close(sock);
    return local_ip;
}

pcpp::PcapLiveDevice* pick_interface(const std::string& peer_ip, uint16_t port,
                                     const std::string& interface_override) {
    pcpp::PcapLiveDeviceList& devices = pcpp::PcapLiveDeviceList::getInstance();

    if (!interface_override.empty()) {
        return devices.getDeviceByName(interface_override);
    }

    // First try the interface matching our outgoing local IP (e.g., eth0).
    std::string local_ip = find_local_ipv4_for_peer(peer_ip, port);
    if (!local_ip.empty()) {
        pcpp::PcapLiveDevice* dev = devices.getDeviceByIp(local_ip);
        if (dev != nullptr) {
            return dev;
        }
    }

    // Fall back to Linux's pseudo-interface "any".
    return devices.getDeviceByName("any");
}

}  // namespace

std::string resolve_ipv4(const std::string& host) {
    addrinfo hints{};
    hints.ai_family = AF_INET;        // IPv4 only
    hints.ai_socktype = SOCK_STREAM;  // TCP

    addrinfo* result_list = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result_list) != 0 || result_list == nullptr) {
        return "";
    }

    sockaddr_in* ipv4_addr = reinterpret_cast<sockaddr_in*>(result_list->ai_addr);
    char text[INET_ADDRSTRLEN] = {};
    std::string ip_string;
    if (inet_ntop(AF_INET, &ipv4_addr->sin_addr, text, sizeof(text)) != nullptr) {
        ip_string = text;
    }

    freeaddrinfo(result_list);
    return ip_string;
}

WireCapture::~WireCapture() {
    if (capturing_ || device_ != nullptr) {
        stop();
    }
}

void WireCapture::on_packet(pcpp::RawPacket* packet, pcpp::PcapLiveDevice* /*dev*/,
                            void* user_data) {
    WireCapture* self = static_cast<WireCapture*>(user_data);
    uint64_t packet_bytes = static_cast<uint64_t>(packet->getRawDataLen());

    // Decide whether this packet came from the API server (RX) or from us (TX).
    pcpp::Packet parsed(packet);
    pcpp::IPv4Layer* ipv4 = parsed.getLayerOfType<pcpp::IPv4Layer>();
    if (ipv4 != nullptr && ipv4->getSrcIPv4Address().toString() != self->peer_ip_) {
        self->packets_tx_++;
        self->bytes_tx_ += packet_bytes;
    } else {
        self->packets_rx_++;
        self->bytes_rx_ += packet_bytes;
    }
}

bool WireCapture::start(const std::string& peer_ip, uint16_t port,
                        const std::string& interface_override) {
    peer_ip_ = peer_ip;
    error_.clear();
    packets_tx_ = 0;
    packets_rx_ = 0;
    bytes_tx_ = 0;
    bytes_rx_ = 0;

    if (peer_ip_.empty()) {
        error_ = "Could not resolve peer IPv4 address for packet capture";
        return false;
    }

    device_ = pick_interface(peer_ip_, port, interface_override);
    if (device_ == nullptr) {
        error_ = interface_override.empty()
                     ? "Could not auto-detect a capture interface (try --iface <name>)"
                     : "Capture interface not found: " + interface_override;
        return false;
    }

    interface_name_ = device_->getName();

    pcpp::PcapLiveDevice::DeviceConfiguration config;
    config.mode = pcpp::PcapLiveDevice::Normal;
    config.packetBufferTimeoutMs = 10;

    if (!device_->open(config)) {
        error_ = "Failed to open '" + interface_name_ +
                 "' for capture (run with sudo or grant CAP_NET_RAW via setcap)";
        device_ = nullptr;
        return false;
    }

    // Only capture TCP packets going to or from this exact API server IP and port.
    std::string filter = "tcp and host " + peer_ip_ + " and port " + std::to_string(port);
    if (!device_->setFilter(filter)) {
        error_ = "Failed to apply BPF filter: " + filter;
        device_->close();
        device_ = nullptr;
        return false;
    }

    if (!device_->startCapture(on_packet, this)) {
        error_ = "Failed to start packet capture on '" + interface_name_ + "'";
        device_->close();
        device_ = nullptr;
        return false;
    }

    capturing_ = true;
    // Brief pause so the capture thread is listening before the first packet leaves.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return true;
}

WireMetrics WireCapture::stop() {
    WireMetrics metrics;
    metrics.interface_name = interface_name_;
    metrics.peer_ip = peer_ip_;

    if (capturing_ && device_ != nullptr) {
        // Brief pause so final TCP FIN/ACK packets finish arriving.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        device_->stopCapture();
        capturing_ = false;
        metrics.captured = true;
    }

    if (device_ != nullptr) {
        device_->close();
        device_ = nullptr;
    }

    metrics.packets_tx = packets_tx_.load();
    metrics.packets_rx = packets_rx_.load();
    metrics.bytes_tx = bytes_tx_.load();
    metrics.bytes_rx = bytes_rx_.load();
    metrics.error = error_;
    return metrics;
}

}  // namespace netbench
