# sysmon-client

Lightweight C++17 Linux system monitoring client that reads host metrics directly from `/proc` (CPU info and usage, current/total memory and usage, and network download/upload traffic) and sends them over a TCP socket to the **Computer Management** FastAPI dashboard.

## Features

- Reads CPU model/cores, CPU usage, RAM usage (`MemTotal - MemAvailable`), and network RX/TX rates from `/proc` with zero external C++ dependencies.
- Connects to the FastAPI TCP socket server (default port `9001`) with automatic reconnect.
- Pairs each host to a dashboard entry via `--esp-ip` or `--device-id`.
- Supports filtering by a specific network interface to avoid double-counting virtual bridges (such as `docker0` or `veth*`).
- Optional remote shutdown support when receiving `{"cmd":"shutdown"}` from the server.

## Requirements

- Linux host with `/proc` filesystem (`/proc/cpuinfo`, `/proc/stat`, `/proc/meminfo`, `/proc/net/dev`).
- **Ubuntu / Debian:** `build-essential` (`g++` with C++17 and POSIX threads support).
- **NixOS / Nix:** Nix with flakes enabled.

## Build

### Ubuntu / Debian

```bash
sudo apt install build-essential
g++ -std=c++17 -O2 -Wall -Wextra -pthread ./sysmon-client.cpp -o sysmon-client
```

### NixOS

```bash
# Enter the development shell (if compiling manually or debugging)
nix develop

# Build the package
nix build
```

When using Nix flakes inside a Git repository, make sure `flake.nix` and `sysmon-client.cpp` are tracked with `git add` before running `nix build`. After building, the binary is available at `./result/bin/sysmon-client` (or runnable directly via `nix run . -- ...` if `apps.default` is configured in `flake.nix`).

## Command Usage

```text
Usage: ./sysmon-client --server <host> (--esp-ip <ip> | --device-id <id>) [options]

Options:
  --server <host>     FastAPI server IP or hostname (required)
  --port <port>       Socket server port (default: 9001)
  --esp-ip <ip>       Paired ESP32 IP registered in dashboard
  --device-id <id>    Device ID in SQLite (optional)
  --token <token>     Auth token matching socketParams.AUTH_TOKEN
  --iface <name>      Network interface filter (e.g. enp3s0, eth0)
  --interval <sec>    Send interval in seconds (default: 2)
  --reconnect <sec>   Reconnect delay in seconds (default: 3)
  --allow-shutdown    Execute poweroff when receiving {"cmd":"shutdown"}
  -h, --help          Show this help
```

## Examples

### Basic run (paired by ESP32 IP)

```bash
./sysmon-client --server 192.168.1.10 --esp-ip 192.168.1.50
```

### Full configuration with auth token and interface filter

```bash
./sysmon-client \
  --server 192.168.1.10 \
  --port 9001 \
  --esp-ip 192.168.1.50 \
  --token my-shared-secret \
  --iface enp3s0 \
  --interval 2 \
  --reconnect 3
```

### Pair by SQLite device ID

```bash
./sysmon-client --server 192.168.1.10 --device-id 1 --token my-shared-secret --iface eth0
```

### Enable remote shutdown

```bash
sudo ./sysmon-client \
  --server 192.168.1.10 \
  --esp-ip 192.168.1.50 \
  --token my-shared-secret \
  --allow-shutdown
```

> **Note:** Check available network interface names on your machine with `ip -br link`. Filtering to your physical NIC (for example `enp3s0` or `eth0`) usually gives more accurate traffic totals on hosts running Docker or virtual bridges.

## Security Notes

- Pass `--token` to match `socketParams.AUTH_TOKEN` configured on the FastAPI server, especially before enabling `--allow-shutdown`.
- Keep `--allow-shutdown` disabled unless you explicitly need remote `poweroff` control over a trusted LAN. Executing `poweroff` typically requires root privileges or equivalent systemd/polkit permissions.

## Optional: Run as a systemd Service

Create `/etc/systemd/system/sysmon-client.service` (adjust the binary path and flags to match your environment):

```ini
[Unit]
Description=sysmon-client system monitoring agent
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
ExecStart=/usr/local/bin/sysmon-client --server 192.168.1.10 --port 9001 --esp-ip 192.168.1.50 --token my-shared-secret --iface enp3s0
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
```

Enable and start the service:

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now sysmon-client
sudo systemctl status sysmon-client
```