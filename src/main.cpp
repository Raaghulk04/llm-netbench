#include <iostream>

#include "PcapLiveDeviceList.h"
#include "PcapPlusPlusVersion.h"

int main() {
    std::cout << "llm-netbench (PcapPlusPlus " << pcpp::getPcapPlusPlusVersionFull() << ")\n";
    std::cout << "Available capture interfaces:\n";

    const auto& devices = pcpp::PcapLiveDeviceList::getInstance().getPcapLiveDevicesList();
    for (const auto* dev : devices) {
        std::cout << "  - " << dev->getName();
        if (const auto ip = dev->getIPv4Address(); ip != pcpp::IPv4Address::Zero) {
            std::cout << " (" << ip.toString() << ")";
        }
        std::cout << '\n';
    }

    return 0;
}
