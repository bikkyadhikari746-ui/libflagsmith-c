# `libflagsmith-c` -- Lock-Free POSIX Shared-Memory Feature Flag SDK for C11

A zero-allocation, single-header C11 client library (`flagsmith.h`) paired with a lightweight sidecar sync daemon (`flagsmithd`) for [self-hosted Flagsmith](https://www.flagsmith.com/). Built for **Toggle Wars -- Track 03 (*Build on Open Source Flagsmith*)**.

## Architecture
Flagsmith has no official C SDK because pure C lacks a built-in HTTPS/TLS/JSON stack, and blocking HTTP calls on the hot path introduce millisecond tail latency in proxies, game engines, and embedded Linux services.

`libflagsmith-c` decouples network I/O from flag evaluation using POSIX shared memory (`/dev/shm/flagsmith_flags`):

- **Control Plane (`flagsmithd`):** Polls self-hosted Flagsmith (`GET /api/v1/flags/`) every 1s in a background `pthread` via `libcurl`, parses flags with a bounded zero-dependency JSON parser, and writes updates into `/dev/shm/flagsmith_flags`.
- **Shared-Memory IPC (`/dev/shm/flagsmith_flags`):** Fixed `24,992`-byte `tmpfs` region synchronized via a **C11 atomic seqlock** (`atomic_uint_fast64_t`, odd during write, even when committed).
- **Data Plane (`flagsmith.h`):** Maps `/dev/shm/flagsmith_flags` read-only (`PROT_READ | MAP_SHARED`) and evaluates flags in **9.96 ns** with **zero `malloc()` calls** and **zero syscalls** on the hot path.

---

## Benchmark (`./demo --bench`)
Measured over **1,000,000 consecutive lookups** on Fedora Linux (`/dev/shm` tmpfs, `-O2 -std=c11`):

| Function | Operation | Total (1M ops) | Latency (`ns/op`) | Throughput (`M ops/sec`) |
| :--- | :--- | :---: | :---: | :---: |
| `flagsmith_is_enabled()` | Lock-free boolean flag check | 9.96 ms | **9.96 ns** | **100.44 M ops/sec** |
| `flagsmith_get_value()` | Lock-free remote config string copy | 24.67 ms | **24.67 ns** | **40.54 M ops/sec** |

---

## Key Features
- **Sub-10ns Lock-Free Reads:** C11 atomic seqlock guarantees tear-free reads across multiple worker processes without mutex contention.
- **Zero-Allocation Hot Path:** Fixed-size shared-memory region (`24,992` bytes for up to 128 flags) prevents heap fragmentation.
- **Local Developer & QA Overrides (`flagsmithd` CLI):** Force-enable (`on <flag>`), force-disable (`off <flag>`), or `reset` flags locally in `/dev/shm` without mutating the shared Flagsmith database.
- **Graceful Outage Degradation:** If the Flagsmith server becomes unreachable (or during simulated `offline` mode), client processes continue reading the last-known-good state from `/dev/shm` with zero downtime.

---

## Quick Start (Fedora / Ubuntu Linux)

### 1. Start Self-Hosted Flagsmith
```bash
mkdir -p ~/flagsmith-server && cd ~/flagsmith-server
curl -O [https://raw.githubusercontent.com/Flagsmith/flagsmith/main/docker-compose.yml](https://raw.githubusercontent.com/Flagsmith/flagsmith/main/docker-compose.yml)
docker compose up -d
```
Open `http://localhost:8000`, create a project, add flags (e.g. `fast_mode`, `maintenance_mode`), and copy your **Client-Side Environment Key** from **Environment -> Settings -> SDK Keys**.

### 2. Build `flagsmithd` and `demo`
```bash
# Fedora dependencies (Ubuntu/Debian: sudo apt install build-essential libcurl4-openssl-dev)
sudo dnf install -y gcc make libcurl-devel

# Configure environment (never commit .env)
cp .env.example .env
# Edit .env and set FLAGSMITH_ENV_KEY=<your_client_side_key>

# Compile
make
```

### 3. Run the Sidecar & Sample Application
**Terminal 1 -- Start the sidecar daemon:**
```bash
./flagsmithd
```

**Terminal 2 -- Run the live client & latency benchmark:**
```bash
./demo          # Live updates from Flagsmith UI or flagsmithd CLI
./demo --bench  # 1,000,000-lookup nanosecond benchmark
```

*(Optional)* Install `flagsmith.h` and `flagsmithd` system-wide:
```bash
sudo make install
```

---

## C11 Public API (`#include "flagsmith.h"`)

```c
int      flagsmith_init(void);
bool     flagsmith_is_enabled(const char *flag_name, bool default_val);
bool     flagsmith_get_value(const char *flag_name, char *out_buf, size_t buf_size);
uint64_t flagsmith_last_sync_epoch(void);
bool     flagsmith_is_server_reachable(void);
void     flagsmith_close(void);
```

### Minimal Integration Example
```c
#include "flagsmith.h"
#include <stdio.h>

int main(void) {
    if (flagsmith_init() != 0) {
        perror("flagsmith_init");
        return 1;
    }

    if (flagsmith_is_enabled("fast_mode", false)) {
        char version[128];
        if (flagsmith_get_value("fast_mode", version, sizeof(version))) {
            printf("fast_mode enabled (version=%s)\n", version);
        }
    }

    flagsmith_close();
    return 0;
}
```
Compile any C11 client application against `flagsmith.h` using only `-lrt`:
```bash
gcc -O2 -std=c11 app.c -lrt -o app
```

---

## Sidecar Interactive CLI Commands
| Command | Description |
| :--- | :--- |
| `list` | Print synced flags, remote states, local overrides, and active values |
| `on <flag_name>` | Force-enable a flag locally in `/dev/shm` |
| `off <flag_name>` | Force-disable a flag locally in `/dev/shm` |
| `reset <flag_name>` / `reset all` | Clear local overrides and revert to Flagsmith state |
| `offline` / `online` | Simulate a Flagsmith outage to test cached `/dev/shm` resilience |
| `quit` | Clean shutdown and `shm_unlink("/flagsmith_flags")` |

---

## Production v2 Roadmap
- **Local Percentage Rollouts:** Sync `/api/v1/environment-document/` and evaluate `user_id + flag_id` hashes locally in `flagsmith.h` for deterministic `%` segment rollouts.
- **O(1) SHM Hash Table:** Upgrade linear array lookup (`<= 128` flags) to an open-addressed hash table in `/dev/shm` for deployments with thousands of flags.
- **Systemd Unit & Group Permissions:** Add `--daemon` background mode with a `systemd` service file and `0640` group-restricted `/dev/shm/flagsmith_flags` permissions.
