# VOMP Pro - Virtual Memory Manager with MLFQ Scheduler

A virtual memory manager with TLB, async I/O, MLFQ scheduler, and web dashboard.

## Features

- **4-level MLFQ Scheduler**: Each level bound to a core with promotion/demotion
- **TLB**: Set-associative with ASID tagging
- **Async I/O**: Non-blocking page-ins with configurable latency
- **COW & Shared Memory**: Copy-on-write and shared mappings
- **Web Dashboard**: Live browser-based monitoring
- **Terminal UI**: Real-time console dashboard

## Quick Start

### 1. Build

```bash
mkdir build && cd build
cmake ..
make
```

### 2. Optional: Enable Web UI

Download httplib header:
```bash
mkdir -p third_party
curl -o third_party/httplib.h https://github.com/yhirose/cpp-httplib/raw/master/httplib.h
```

Rebuild to enable web UI.

### 3. Run Demo

```bash
./vomp 128  # 128 frames

# In the terminal:
web start 8080          # Start web UI at http://localhost:8080
sched stop
sched cores 4
sched qcfg 20,20,20,20
io latency 0 0          # Fast I/O for demo
algo set clock
mem mode global

# Create processes with working sets
proc new A 256 pattern seq ws 32 rate 2 wr 0.2
proc new B 256 pattern rand ws 32 rate 2 wr 0.1  
proc new C 256 pattern stride ws 32 stride 8 rate 2
proc new D 256 pattern zipf ws 32 rate 2

sched start
ui start 200            # Terminal dashboard
```

Open http://localhost:8080 in your browser to see the live dashboard.

## Key Commands

- `proc new <name> <pages> [ws <pages>]` - Create process with working set
- `sched start/stop` - Control MLFQ scheduler
- `web start [port]` - Start web dashboard
- `ui start [ms]` - Start terminal dashboard
- `io latency <read_ms> <write_ms>` - Set I/O delays
- `algo set <fifo|second|clock>` - Set replacement policy

## MLFQ Behavior

- **New processes** → Least-loaded level (Q0-Q3)
- **CPU-bound** (full slice) → Demote one level
- **I/O-bound** (blocked early) → Promote one level
- Each level runs on its own core

## Working Sets

Use `ws <pages>` to limit process memory access patterns and reduce thrashing:
- `ws 32` = 32-page working set window
- `ws 0` = full address space (default: 16 pages)

## Troubleshooting

If cores show idle while queues have processes:
1. Lower I/O latency: `io latency 0 0`
2. Use working sets: `ws 32` 
3. Increase frames: `./vomp 256`