#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>

namespace {

std::string trim(const std::string& s) {
    const auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    const auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

std::string formatBytes(double bytes) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    int unit_idx = 0;
    while (bytes >= 1024.0 && unit_idx < 4) {
        bytes /= 1024.0;
        ++unit_idx;
    }
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2) << bytes << " " << units[unit_idx];
    return oss.str();
}

struct CpuInfo {
    std::string model = "Unknown";
    int cores = 0;
};

CpuInfo getCpuInfo() {
    CpuInfo info;
    std::ifstream file("/proc/cpuinfo");
    if (!file.is_open()) return info;

    std::string line;
    while (std::getline(file, line)) {
        const auto pos = line.find(':');
        if (pos == std::string::npos) continue;

        const std::string key = trim(line.substr(0, pos));
        const std::string value = trim(line.substr(pos + 1));

        if (key == "processor") {
            ++info.cores;
        } else if (info.model == "Unknown" &&
                   (key == "model name" || key == "Hardware" || key == "Model")) {
            info.model = value;
        }
    }

    if (info.cores == 0) {
        info.cores = static_cast<int>(std::thread::hardware_concurrency());
    }
    return info;
}

struct CpuTimes {
    uint64_t idle = 0;
    uint64_t total = 0;
    bool valid = false;
};

CpuTimes readCpuStat() {
    CpuTimes t;
    std::ifstream file("/proc/stat");
    if (!file.is_open()) return t;

    std::string line;
    if (std::getline(file, line)) {
        std::istringstream iss(line);
        std::string label;
        uint64_t user = 0, nice = 0, system = 0, idle = 0;
        uint64_t iowait = 0, irq = 0, softirq = 0, steal = 0;

        if (iss >> label >> user >> nice >> system >> idle && label == "cpu") {
            iss >> iowait >> irq >> softirq >> steal;
            t.idle = idle + iowait;
            const uint64_t non_idle = user + nice + system + irq + softirq + steal;
            t.total = t.idle + non_idle;
            t.valid = true;
        }
    }
    return t;
}

struct MemInfo {
    uint64_t total_kb = 0;
    uint64_t used_kb = 0;
    double usage_percent = 0.0;
    bool valid = false;
};

MemInfo getMemInfo() {
    MemInfo mem;
    std::ifstream file("/proc/meminfo");
    if (!file.is_open()) return mem;

    uint64_t total = 0, free_mem = 0, available = 0, buffers = 0, cached = 0;
    bool has_available = false;

    std::string line;
    while (std::getline(file, line)) {
        std::istringstream iss(line);
        std::string key;
        uint64_t value = 0;
        if (!(iss >> key >> value)) continue;

        if (key == "MemTotal:") {
            total = value;
        } else if (key == "MemAvailable:") {
            available = value;
            has_available = true;
        } else if (key == "MemFree:") {
            free_mem = value;
        } else if (key == "Buffers:") {
            buffers = value;
        } else if (key == "Cached:") {
            cached = value;
        }
    }

    if (total > 0) {
        if (!has_available) {
            available = free_mem + buffers + cached;
        }
        mem.total_kb = total;
        mem.used_kb = (total > available) ? (total - available) : 0;
        mem.usage_percent = static_cast<double>(mem.used_kb) * 100.0 / static_cast<double>(total);
        mem.valid = true;
    }
    return mem;
}

struct NetBytes {
    uint64_t rx = 0;
    uint64_t tx = 0;
};

std::unordered_map<std::string, NetBytes> readNetStats(const std::string& filter_iface) {
    std::unordered_map<std::string, NetBytes> stats;
    std::ifstream file("/proc/net/dev");
    if (!file.is_open()) return stats;

    std::string line;
    // Bỏ qua 2 dòng tiêu đề đầu tiên
    std::getline(file, line);
    std::getline(file, line);

    while (std::getline(file, line)) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;

        const std::string iface = trim(line.substr(0, colon));
        if (iface.empty() || iface == "lo") continue;
        if (!filter_iface.empty() && iface != filter_iface) continue;

        std::istringstream iss(line.substr(colon + 1));
        uint64_t rx_bytes = 0, tx_bytes = 0, dummy = 0;
        if (!(iss >> rx_bytes)) continue;

        // Bỏ qua 7 cột sau rx_bytes: packets, errs, drop, fifo, frame, compressed, multicast
        bool ok = true;
        for (int i = 0; i < 7; ++i) {
            if (!(iss >> dummy)) {
                ok = false;
                break;
            }
        }
        if (ok && (iss >> tx_bytes)) {
            stats[iface] = {rx_bytes, tx_bytes};
        }
    }
    return stats;
}

}  // namespace

int main(int argc, char* argv[]) {
    const std::string filter_iface = (argc > 1) ? argv[1] : "";
    const CpuInfo cpu_info = getCpuInfo();

    CpuTimes prev_cpu = readCpuStat();
    auto prev_net = readNetStats(filter_iface);
    auto prev_time = std::chrono::steady_clock::now();

    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(1));

        const auto curr_time = std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(curr_time - prev_time).count();
        if (elapsed <= 0.0) elapsed = 1.0;

        const CpuTimes curr_cpu = readCpuStat();
        const MemInfo mem = getMemInfo();
        const auto curr_net = readNetStats(filter_iface);

        double cpu_usage = 0.0;
        if (prev_cpu.valid && curr_cpu.valid && curr_cpu.total > prev_cpu.total) {
            const uint64_t total_delta = curr_cpu.total - prev_cpu.total;
            uint64_t idle_delta = (curr_cpu.idle >= prev_cpu.idle) ? (curr_cpu.idle - prev_cpu.idle) : 0;
            if (idle_delta > total_delta) idle_delta = total_delta;
            cpu_usage = static_cast<double>(total_delta - idle_delta) * 100.0 / static_cast<double>(total_delta);
        }

        uint64_t rx_delta = 0, tx_delta = 0;
        uint64_t total_rx = 0, total_tx = 0;
        for (const auto& [iface, cur] : curr_net) {
            total_rx += cur.rx;
            total_tx += cur.tx;
            const auto it = prev_net.find(iface);
            if (it != prev_net.end()) {
                if (cur.rx >= it->second.rx) rx_delta += (cur.rx - it->second.rx);
                if (cur.tx >= it->second.tx) tx_delta += (cur.tx - it->second.tx);
            }
        }

        // Xóa màn hình terminal và đưa con trỏ về góc trên bên trái
        std::cout << "\033[2J\033[H";
        std::cout << "=== LINUX SYSTEM MONITOR (Ctrl+C de thoat) ===\n\n";

        std::cout << "CPU Model    : " << cpu_info.model << "\n";
        std::cout << "Logical Cores: " << cpu_info.cores << "\n";
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "CPU Usage    : " << cpu_usage << " %\n\n";

        if (mem.valid) {
            std::cout << "Current Mem  : " << formatBytes(static_cast<double>(mem.used_kb) * 1024.0) << "\n";
            std::cout << "Total Mem    : " << formatBytes(static_cast<double>(mem.total_kb) * 1024.0) << "\n";
            std::cout << "Mem Usage    : " << mem.usage_percent << " %\n\n";
        } else {
            std::cout << "Memory Info  : Khong doc duoc /proc/meminfo\n\n";
        }

        std::cout << "Network (" << (filter_iface.empty() ? "tat ca tru lo" : filter_iface) << "):\n";
        if (curr_net.empty() && !filter_iface.empty()) {
            std::cout << "  Khong tim thay interface: " << filter_iface << "\n";
        } else {
            std::cout << "  Download   : " << formatBytes(static_cast<double>(rx_delta) / elapsed)
                      << "/s (Tong: " << formatBytes(static_cast<double>(total_rx)) << ")\n";
            std::cout << "  Upload     : " << formatBytes(static_cast<double>(tx_delta) / elapsed)
                      << "/s (Tong: " << formatBytes(static_cast<double>(total_tx)) << ")\n";
        }
        std::cout << std::flush;

        prev_cpu = curr_cpu;
        prev_net = curr_net;
        prev_time = curr_time;
    }

    return 0;
}