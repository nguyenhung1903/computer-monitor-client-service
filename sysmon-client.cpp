#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <locale>
#include <netdb.h>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace {

volatile std::sig_atomic_t g_running = 1;

void handleSignal(int) {
    g_running = 0;
}

std::string trim(const std::string& s) {
    const auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    const auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

std::string jsonEscape(const std::string& s) {
    std::ostringstream oss;
    for (unsigned char c : s) {
        switch (c) {
            case '"':  oss << "\\\""; break;
            case '\\': oss << "\\\\"; break;
            case '\b': oss << "\\b";  break;
            case '\f': oss << "\\f";  break;
            case '\n': oss << "\\n";  break;
            case '\r': oss << "\\r";  break;
            case '\t': oss << "\\t";  break;
            default:
                if (c < 0x20) {
                    oss << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                        << static_cast<int>(c) << std::dec;
                } else {
                    oss << static_cast<char>(c);
                }
        }
    }
    return oss.str();
}

std::string formatBytes(double bytes, int precision = 2) {
    if (bytes < 0.0) bytes = 0.0;
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    int unit_idx = 0;
    while (bytes >= 1024.0 && unit_idx < 4) {
        bytes /= 1024.0;
        ++unit_idx;
    }
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::fixed << std::setprecision(precision) << bytes << " " << units[unit_idx];
    return oss.str();
}

struct Config {
    std::string server;
    int port = 9001;
    std::string esp_ip;
    bool has_device_id = false;
    int device_id = 0;
    std::string token;
    std::string iface;
    int interval_sec = 2;
    int reconnect_sec = 3;
    bool allow_shutdown = false;
};

void printUsage(const char* prog) {
    std::cout
        << "Usage: " << prog << " --server <host> (--esp-ip <ip> | --device-id <id>) [options]\n\n"
        << "Options:\n"
        << "  --server <host>     FastAPI server IP or hostname (required)\n"
        << "  --port <port>       Socket server port (default: 9001)\n"
        << "  --esp-ip <ip>       Paired ESP32 IP registered in dashboard\n"
        << "  --device-id <id>    Device ID in SQLite (optional)\n"
        << "  --token <token>     Auth token matching socketParams.AUTH_TOKEN\n"
        << "  --iface <name>      Network interface filter (e.g. enp3s0, eth0)\n"
        << "  --interval <sec>    Send interval in seconds (default: 2)\n"
        << "  --reconnect <sec>   Reconnect delay in seconds (default: 3)\n"
        << "  --allow-shutdown    Execute poweroff when receiving {\"cmd\":\"shutdown\"}\n"
        << "  -h, --help          Show this help\n";
}

bool parseIntStrict(const char* text, int& out) {
    if (!text || *text == '\0') return false;
    char* end = nullptr;
    errno = 0;
    long val = std::strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || val < -2147483648L || val > 2147483647L) {
        return false;
    }
    out = static_cast<int>(val);
    return true;
}

bool parseArgs(int argc, char* argv[], Config& cfg, bool& show_help) {
    show_help = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto needValue = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << name << "\n";
                return nullptr;
            }
            return argv[++i];
        };

        if (arg == "-h" || arg == "--help") {
            show_help = true;
            return true;
        } else if (arg == "--server") {
            const char* v = needValue("--server");
            if (!v) return false;
            cfg.server = v;
        } else if (arg == "--port") {
            const char* v = needValue("--port");
            if (!v || !parseIntStrict(v, cfg.port) || cfg.port < 1 || cfg.port > 65535) {
                std::cerr << "Invalid --port value\n";
                return false;
            }
        } else if (arg == "--esp-ip") {
            const char* v = needValue("--esp-ip");
            if (!v) return false;
            cfg.esp_ip = trim(v);
        } else if (arg == "--device-id") {
            const char* v = needValue("--device-id");
            if (!v || !parseIntStrict(v, cfg.device_id) || cfg.device_id < 1) {
                std::cerr << "Invalid --device-id value\n";
                return false;
            }
            cfg.has_device_id = true;
        } else if (arg == "--token") {
            const char* v = needValue("--token");
            if (!v) return false;
            cfg.token = v;
        } else if (arg == "--iface") {
            const char* v = needValue("--iface");
            if (!v) return false;
            cfg.iface = trim(v);
        } else if (arg == "--interval") {
            const char* v = needValue("--interval");
            if (!v || !parseIntStrict(v, cfg.interval_sec) || cfg.interval_sec < 1) {
                std::cerr << "Invalid --interval value (must be >= 1)\n";
                return false;
            }
        } else if (arg == "--reconnect") {
            const char* v = needValue("--reconnect");
            if (!v || !parseIntStrict(v, cfg.reconnect_sec) || cfg.reconnect_sec < 1) {
                std::cerr << "Invalid --reconnect value (must be >= 1)\n";
                return false;
            }
        } else if (arg == "--allow-shutdown") {
            cfg.allow_shutdown = true;
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            return false;
        }
    }

    if (cfg.server.empty()) {
        std::cerr << "Error: --server is required\n";
        return false;
    }
    if (cfg.esp_ip.empty() && !cfg.has_device_id) {
        std::cerr << "Error: specify --esp-ip and/or --device-id\n";
        return false;
    }
    return true;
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

bool isShutdownCommand(const std::string& line) {
    std::size_t i = 0;
    const std::size_t n = line.size();

    auto skipWs = [&]() {
        while (i < n && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\n')) {
            ++i;
        }
    };

    auto readJsonString = [&](std::string& out) -> bool {
        skipWs();
        if (i >= n || line[i] != '"') return false;
        ++i;
        out.clear();
        while (i < n) {
            char c = line[i++];
            if (c == '\\') {
                if (i >= n) return false;
                char esc = line[i++];
                if (esc == '"' || esc == '\\' || esc == '/') out.push_back(esc);
                else if (esc == 'n') out.push_back('\n');
                else if (esc == 'r') out.push_back('\r');
                else if (esc == 't') out.push_back('\t');
                else if (esc == 'b') out.push_back('\b');
                else if (esc == 'f') out.push_back('\f');
                else out.push_back(esc);
            } else if (c == '"') {
                return true;
            } else {
                out.push_back(c);
            }
        }
        return false;
    };

    skipWs();
    if (i >= n || line[i] != '{') return false;
    ++i;
    skipWs();
    if (i < n && line[i] == '}') return false;

    while (i < n) {
        std::string key;
        if (!readJsonString(key)) return false;
        skipWs();
        if (i >= n || line[i] != ':') return false;
        ++i;
        skipWs();

        if (key == "cmd") {
            std::string val;
            if (!readJsonString(val)) return false;
            return val == "shutdown";
        }

        if (i < n && line[i] == '"') {
            std::string ignored;
            if (!readJsonString(ignored)) return false;
        } else {
            int depth = 0;
            while (i < n) {
                char c = line[i];
                if (c == '{' || c == '[') ++depth;
                else if (c == '}' || c == ']') {
                    if (depth == 0) break;
                    --depth;
                } else if (c == ',' && depth == 0) {
                    break;
                } else if (c == '"') {
                    std::string ignored;
                    if (!readJsonString(ignored)) return false;
                    continue;
                }
                ++i;
            }
        }

        skipWs();
        if (i >= n || line[i] != ',') break;
        ++i;
    }
    return false;
}

void handleServerLine(const std::string& line, const Config& cfg) {
    if (isShutdownCommand(line)) {
        if (cfg.allow_shutdown) {
            std::cout << "[cmd] Shutdown command received -> powering off\n" << std::flush;
            int rc = std::system("systemctl poweroff");
            if (rc != 0) {
                std::cerr << "[cmd] systemctl poweroff failed (rc=" << rc
                          << "), trying 'shutdown -h now'\n";
                int rc2 = std::system("shutdown -h now");
                if (rc2 != 0) {
                    std::cerr << "[cmd] shutdown command failed (rc=" << rc2 << ")\n";
                }
            }
        } else {
            std::cout << "[cmd] Shutdown command received (ignored; pass --allow-shutdown to enable)\n"
                      << std::flush;
        }
    } else {
        std::cout << "[cmd] Server message: " << line << "\n" << std::flush;
    }
}

int connectWithTimeout(const std::string& host, int port, int timeout_ms) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    const std::string port_str = std::to_string(port);
    if (getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) != 0) {
        return -1;
    }

    int connected_fd = -1;
    for (struct addrinfo* rp = res; rp != nullptr && g_running; rp = rp->ai_next) {
        int fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;

        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            close(fd);
            continue;
        }

        int rc = connect(fd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) {
            connected_fd = fd;
            break;
        }
        if (errno != EINPROGRESS) {
            close(fd);
            continue;
        }

        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        bool ok = false;
        while (g_running) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            int wait_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()
            );
            if (wait_ms > 250) wait_ms = 250;

            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            int pr = poll(&pfd, 1, wait_ms);
            if (pr > 0) {
                int err = 0;
                socklen_t len = sizeof(err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) {
                    ok = true;
                }
                break;
            }
            if (pr < 0 && errno != EINTR) break;
        }

        if (ok) {
            connected_fd = fd;
            break;
        }
        close(fd);
    }

    freeaddrinfo(res);
    return connected_fd;
}

bool sendAll(int fd, const std::string& data) {
    std::size_t sent = 0;
    while (sent < data.size() && g_running) {
        ssize_t n = send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            int pr = poll(&pfd, 1, 2000);
            if (pr <= 0) return false;
            continue;
        }
        return false;
    }
    return sent == data.size();
}

bool waitAndProcessIncoming(int fd, std::string& recv_buf, const Config& cfg, int wait_total_ms) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_total_ms);
    constexpr std::size_t MAX_BUF = 65536;

    while (g_running) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return true;

        int timeout_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()
        );
        if (timeout_ms > 250) timeout_ms = 250;

        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) continue;

        if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
            char tmp[2048];
            while (g_running) {
                ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
                if (n > 0) {
                    recv_buf.append(tmp, static_cast<std::size_t>(n));
                    if (recv_buf.size() > MAX_BUF) {
                        std::cerr << "[socket] Receive buffer exceeded 64 KiB, reconnecting\n";
                        return false;
                    }
                    std::size_t pos;
                    while ((pos = recv_buf.find('\n')) != std::string::npos) {
                        std::string line = trim(recv_buf.substr(0, pos));
                        recv_buf.erase(0, pos + 1);
                        if (!line.empty()) {
                            handleServerLine(line, cfg);
                        }
                    }
                } else if (n == 0) {
                    std::cout << "[socket] Server closed connection\n" << std::flush;
                    return false;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    if (errno == EINTR) continue;
                    return false;
                }
            }
            if (pfd.revents & (POLLHUP | POLLERR)) return false;
        }
    }
    return false;
}

void sleepInterruptible(int seconds) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (g_running && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

std::string buildTelemetryJson(
    const Config& cfg,
    const CpuInfo& cpu_info,
    double cpu_usage,
    const MemInfo& mem,
    double rx_rate,
    double tx_rate
) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << "{";
    bool first = true;
    auto sep = [&]() {
        if (!first) oss << ",";
        first = false;
    };

    if (!cfg.esp_ip.empty()) {
        sep();
        oss << "\"esp_ip\":\"" << jsonEscape(cfg.esp_ip) << "\"";
    }
    if (cfg.has_device_id) {
        sep();
        oss << "\"device_id\":" << cfg.device_id;
    }
    if (!cfg.token.empty()) {
        sep();
        oss << "\"token\":\"" << jsonEscape(cfg.token) << "\"";
    }

    const std::string cpu_label = cpu_info.model + " (" + std::to_string(cpu_info.cores) + "T)";
    sep();
    oss << "\"cpu_info\":\"" << jsonEscape(cpu_label) << "\"";

    oss << std::fixed << std::setprecision(1);
    sep();
    oss << "\"cpu_load\":" << cpu_usage;

    if (mem.valid) {
        sep();
        oss << "\"total_ram\":\"" << jsonEscape(formatBytes(static_cast<double>(mem.total_kb) * 1024.0, 2)) << "\"";
        sep();
        oss << "\"mem_load\":\"" << jsonEscape(formatBytes(static_cast<double>(mem.used_kb) * 1024.0, 2)) << "\"";
    } else {
        sep();
        oss << "\"total_ram\":null";
        sep();
        oss << "\"mem_load\":null";
    }

    sep();
    oss << "\"network_traffic\":{"
        << "\"up\":\"" << jsonEscape(formatBytes(tx_rate, 1) + "/s") << "\","
        << "\"down\":\"" << jsonEscape(formatBytes(rx_rate, 1) + "/s") << "\""
        << "}}\n";

    return oss.str();
}

}  // namespace

int main(int argc, char* argv[]) {
    Config cfg;
    bool show_help = false;
    if (!parseArgs(argc, argv, cfg, show_help)) {
        printUsage(argv[0]);
        return 1;
    }
    if (show_help) {
        printUsage(argv[0]);
        return 0;
    }

    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);
    std::signal(SIGPIPE, SIG_IGN);

    const CpuInfo cpu_info = getCpuInfo();
    CpuTimes prev_cpu = readCpuStat();
    auto prev_net = readNetStats(cfg.iface);
    auto prev_time = std::chrono::steady_clock::now();

    sleepInterruptible(1);

    std::cout << "[agent] Started | target=" << cfg.server << ":" << cfg.port
              << " | interval=" << cfg.interval_sec << "s"
              << " | iface=" << (cfg.iface.empty() ? "all-except-lo" : cfg.iface)
              << " | allow_shutdown=" << (cfg.allow_shutdown ? "yes" : "no") << "\n"
              << std::flush;

    while (g_running) {
        int fd = connectWithTimeout(cfg.server, cfg.port, 5000);
        if (fd < 0) {
            if (!g_running) break;
            std::cerr << "[socket] Cannot connect to " << cfg.server << ":" << cfg.port
                      << ", retrying in " << cfg.reconnect_sec << "s...\n" << std::flush;
            sleepInterruptible(cfg.reconnect_sec);
            continue;
        }

        std::cout << "[socket] Connected to " << cfg.server << ":" << cfg.port << "\n" << std::flush;
        std::string recv_buf;

        while (g_running) {
            const auto curr_time = std::chrono::steady_clock::now();
            double elapsed = std::chrono::duration<double>(curr_time - prev_time).count();
            if (elapsed <= 0.0) elapsed = 1.0;

            const CpuTimes curr_cpu = readCpuStat();
            const MemInfo mem = getMemInfo();
            const auto curr_net = readNetStats(cfg.iface);

            double cpu_usage = 0.0;
            if (prev_cpu.valid && curr_cpu.valid && curr_cpu.total > prev_cpu.total) {
                const uint64_t total_delta = curr_cpu.total - prev_cpu.total;
                uint64_t idle_delta = (curr_cpu.idle >= prev_cpu.idle) ? (curr_cpu.idle - prev_cpu.idle) : 0;
                if (idle_delta > total_delta) idle_delta = total_delta;
                cpu_usage = static_cast<double>(total_delta - idle_delta) * 100.0 / static_cast<double>(total_delta);
            }

            uint64_t rx_delta = 0, tx_delta = 0;
            for (const auto& [iface, cur] : curr_net) {
                const auto it = prev_net.find(iface);
                if (it != prev_net.end()) {
                    if (cur.rx >= it->second.rx) rx_delta += (cur.rx - it->second.rx);
                    if (cur.tx >= it->second.tx) tx_delta += (cur.tx - it->second.tx);
                }
            }

            const double rx_rate = static_cast<double>(rx_delta) / elapsed;
            const double tx_rate = static_cast<double>(tx_delta) / elapsed;

            prev_cpu = curr_cpu;
            prev_net = curr_net;
            prev_time = curr_time;

            const std::string line = buildTelemetryJson(cfg, cpu_info, cpu_usage, mem, rx_rate, tx_rate);
            if (!sendAll(fd, line)) {
                std::cerr << "[socket] Send failed, reconnecting...\n" << std::flush;
                break;
            }

            if (!waitAndProcessIncoming(fd, recv_buf, cfg, cfg.interval_sec * 1000)) {
                break;
            }
        }

        close(fd);
        if (g_running) {
            sleepInterruptible(cfg.reconnect_sec);
        }
    }

    std::cout << "[agent] Stopped.\n";
    return 0;
}