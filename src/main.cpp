// VOMP Pro: VM + TLB + MLFQ (per-core levels) + async swap + COW + shared + Winsock Web UI
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
  #include <io.h>
  #include <fcntl.h>
  #include <sys/stat.h>
  #ifndef O_BINARY
    #define O_BINARY 0
  #endif
  #include "webui_win.hpp"
#else
  #include <unistd.h>
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <sys/types.h>
  #include <cerrno>
#endif

using namespace std;
using namespace std::chrono;

static constexpr size_t kPageSize = 4096;

#ifdef _WIN32
static const string kDefaultSwapPath = "vomp.swap";
#else
static const string kDefaultSwapPath = "/tmp/vomp.swap";
#endif

// ---------------- Cross-platform file ----------------
class XFile {
public:
    XFile() = default;
    ~XFile() { close(); }

    bool open_rw_create(const string& path) {
        path_ = path;
    #ifdef _WIN32
        fd_ = _open(path.c_str(), _O_CREAT | _O_RDWR | O_BINARY, _S_IREAD | _S_IWRITE);
        if (fd_ < 0) { perror("open"); return false; }
        if (_chsize_s(fd_, 0) != 0) { perror("_chsize_s"); return false; }
    #else
        fd_ = ::open(path.c_str(), O_CREAT | O_RDWR, 0644);
        if (fd_ < 0) { perror("open"); return false; }
        if (::ftruncate(fd_, 0) != 0) { perror("ftruncate"); return false; }
    #endif
        return true;
    }

    bool resize(uint64_t new_size) {
    #ifdef _WIN32
        if (_chsize_s(fd_, static_cast<long long>(new_size)) != 0) { perror("_chsize_s"); return false; }
    #else
        if (::ftruncate(fd_, static_cast<off_t>(new_size)) != 0) { perror("ftruncate"); return false; }
    #endif
        return true;
    }

    bool write_at(uint64_t off, const void* buf, size_t len) {
    #ifdef _WIN32
        if (_lseeki64(fd_, static_cast<long long>(off), SEEK_SET) < 0) { perror("_lseeki64"); return false; }
        int n = _write(fd_, buf, static_cast<unsigned int>(len));
        if (n != static_cast<int>(len)) { perror("_write"); return false; }
    #else
        ssize_t n = ::pwrite(fd_, buf, len, static_cast<off_t>(off));
        if (n != static_cast<ssize_t>(len)) { perror("pwrite"); return false; }
    #endif
        return true;
    }

    bool read_at(uint64_t off, void* buf, size_t len) {
    #ifdef _WIN32
        if (_lseeki64(fd_, static_cast<long long>(off), SEEK_SET) < 0) { perror("_lseeki64"); return false; }
        int n = _read(fd_, buf, static_cast<unsigned int>(len));
        if (n != static_cast<int>(len)) { perror("_read"); return false; }
    #else
        ssize_t n = ::pread(fd_, buf, len, static_cast<off_t>(off));
        if (n != static_cast<ssize_t>(len)) { perror("pread"); return false; }
    #endif
        return true;
    }

    void close() {
        if (fd_ >= 0) {
        #ifdef _WIN32
            _close(fd_);
        #else
            ::close(fd_);
        #endif
            fd_ = -1;
        }
    }

private:
    string path_;
    int fd_ = -1;
};

// ---------------- Stats ----------------
struct Stats {
    atomic<uint64_t> page_faults{0};
    atomic<uint64_t> evictions{0};
    atomic<uint64_t> writebacks{0};
    // TLB
    atomic<uint64_t> tlb_hits{0};
    atomic<uint64_t> tlb_misses{0};
    // Policy scans
    atomic<uint64_t> sc_passes{0};
    atomic<uint64_t> clock_scans{0};
    // I/O
    atomic<uint64_t> io_reads{0};
    atomic<uint64_t> io_writes{0};
    atomic<uint64_t> io_read_ns{0};
    atomic<uint64_t> io_write_ns{0};
    void reset() {
        page_faults = 0; evictions = 0; writebacks = 0;
        tlb_hits = 0; tlb_misses = 0;
        sc_passes = 0; clock_scans = 0;
        io_reads = 0; io_writes = 0; io_read_ns = 0; io_write_ns = 0;
    }
};

static inline double ns_to_ms(uint64_t ns) { return static_cast<double>(ns) / 1e6; }

// ---------------- Async pager ----------------
class AsyncPager {
public:
    enum class Op { READ, WRITE };
    struct Req {
        Op op;
        int slot;
        uint8_t* dest = nullptr;            // READ dest buffer
        vector<uint8_t> data;               // WRITE buffer
    };
    struct Done {
        Op op;
        int slot;
        bool ok;
    };

    AsyncPager(XFile* file, size_t page_size, Stats* stats)
        : file_(file), page_size_(page_size), stats_(stats) {
        worker_ = thread([this]{ loop(); });
    }
    ~AsyncPager() { stop(); }

    void set_latencies_ms(uint32_t read_ms, uint32_t write_ms) {
        lock_guard<mutex> lk(mu_);
        read_ms_ = read_ms;
        write_ms_ = write_ms;
    }

    void read_async(int slot, uint8_t* dest) {
        lock_guard<mutex> lk(mu_);
        auto r = make_unique<Req>();
        r->op = Op::READ; r->slot = slot; r->dest = dest;
        q_.push_back(std::move(r));
        cv_.notify_one();
    }

    void write_async(int slot, const vector<uint8_t>& data) {
        lock_guard<mutex> lk(mu_);
        auto r = make_unique<Req>();
        r->op = Op::WRITE; r->slot = slot; r->data = data;
        q_.push_back(std::move(r));
        cv_.notify_one();
    }

    vector<Done> drain_done() {
        lock_guard<mutex> lk(mu_done_);
        vector<Done> out;
        out.swap(done_);
        return out;
    }

    size_t queue_depth() const {
        lock_guard<mutex> lk(mu_);
        return q_.size();
    }

    void stop() {
        {
            lock_guard<mutex> lk(mu_);
            stopping_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

private:
    void loop() {
        while (true) {
            unique_ptr<Req> r;
            {
                unique_lock<mutex> lk(mu_);
                cv_.wait(lk, [&]{ return stopping_ || !q_.empty(); });
                if (stopping_ && q_.empty()) break;
                r = std::move(q_.front()); q_.pop_front();
            }

            auto t0 = high_resolution_clock::now();
            bool ok = true;
            if (r->op == Op::READ) {
                this_thread::sleep_for(chrono::milliseconds(read_ms_));
                ok = file_->read_at(static_cast<uint64_t>(r->slot) * page_size_,
                                    r->dest, page_size_);
                auto t1 = high_resolution_clock::now();
                stats_->io_reads++;
                stats_->io_read_ns += duration_cast<nanoseconds>(t1 - t0).count();
            } else {
                this_thread::sleep_for(chrono::milliseconds(write_ms_));
                ok = file_->write_at(static_cast<uint64_t>(r->slot) * page_size_,
                                     r->data.data(), page_size_);
                auto t1 = high_resolution_clock::now();
                stats_->io_writes++;
                stats_->io_write_ns += duration_cast<nanoseconds>(t1 - t0).count();
            }

            {
                lock_guard<mutex> lk(mu_done_);
                done_.push_back({r->op, r->slot, ok});
            }
        }
    }

private:
    XFile* file_;
    size_t page_size_;
    Stats* stats_;
    mutable mutex mu_;
    condition_variable cv_;
    deque<unique_ptr<Req>> q_;
    bool stopping_ = false;
    thread worker_;

    mutable mutex mu_done_;
    vector<Done> done_;
    // Default to 0ms latency for smoother demos (you can change via 'io latency')
    uint32_t read_ms_ = 0;
    uint32_t write_ms_ = 0;
};

// ---------------- Swap space ----------------
class SwapSpace {
public:
    SwapSpace(const string& path, size_t page_size, Stats* stats)
        : page_size_(page_size), stats_(stats) {
        if (!file_.open_rw_create(path)) throw runtime_error("Failed to open swap");
        pager_ = make_unique<AsyncPager>(&file_, page_size_, stats_);
    }

    int alloc_slot() {
        for (size_t i = 0; i < free_.size(); ++i) {
            if (free_[i]) { free_[i] = false; return static_cast<int>(i); }
        }
        uint64_t ns = free_.size() + 1;
        if (!file_.resize(ns * page_size_)) throw runtime_error("Failed to extend swap");
        free_.push_back(false);
        return static_cast<int>(ns - 1);
    }

    void free_slot(int slot) {
        if (slot < 0) return;
        if (slot >= static_cast<int>(free_.size())) return;
        free_[slot] = true;
    }

    void read_async(int slot, uint8_t* dest) { pager_->read_async(slot, dest); }
    void write_async(int slot, const vector<uint8_t>& data) { pager_->write_async(slot, data); }
    vector<AsyncPager::Done> drain_done() { return pager_->drain_done(); }
    size_t queue_depth() const { return pager_->queue_depth(); }
    void set_latencies_ms(uint32_t r, uint32_t w) { pager_->set_latencies_ms(r,w); }

private:
    XFile file_;
    size_t page_size_;
    vector<bool> free_;
    Stats* stats_;
    unique_ptr<AsyncPager> pager_;
};

// ---------------- VM core ----------------
enum class Policy { FIFO, SECOND_CHANCE, CLOCK };
enum class ReplMode { GLOBAL, LOCAL };

struct PTE {
    bool present = false;
    bool loading = false;
    bool dirty = false;
    bool referenced = false;
    bool cow = false;
    int  frame = -1;
    int  swap_slot = -1;
    bool in_swap = false;
    int  shared_key = -1;
};

struct Process {
    int pid = -1;
    string name;
    size_t pages = 0;
    vector<PTE> pt;
};

struct Frame {
    int id = -1;
    bool used = false;
    bool loading = false;
    int pid = -1;
    int vpn = -1;
    bool dirty = false;
    int refcnt = 0;
};

// TLB: set-associative with ASID=pid
class TLB {
public:
    struct Entry {
        bool valid = false;
        int pid = -1;
        int vpn = -1;
        int frame = -1;
        uint64_t age = 0;
    };

    TLB(size_t sets = 64, size_t ways = 4) { config(sets, ways); }

    void config(size_t sets, size_t ways) {
        sets_ = max<size_t>(1, sets);
        ways_ = max<size_t>(1, ways);
        table_.assign(sets_, vector<Entry>(ways_));
        time_ = 0;
    }

    bool lookup(int pid, int vpn, int& frame_out) {
        size_t set = static_cast<size_t>(vpn) % sets_;
        auto& vec = table_[set];
        for (auto& e : vec) {
            if (e.valid && e.pid == pid && e.vpn == vpn) {
                e.age = ++time_;
                frame_out = e.frame;
                return true;
            }
        }
        return false;
    }

    void insert(int pid, int vpn, int frame) {
        size_t set = static_cast<size_t>(vpn) % sets_;
        auto& vec = table_[set];
        // Update if exists
        for (auto& e : vec) {
            if (e.valid && e.pid == pid && e.vpn == vpn) {
                e.frame = frame; e.age = ++time_; return;
            }
        }
        // Empty slot
        for (auto& e : vec) {
            if (!e.valid) { e = {true, pid, vpn, frame, ++time_}; return; }
        }
        // Evict LRU
        auto it = min_element(vec.begin(), vec.end(), [](const Entry& a, const Entry& b){ return a.age < b.age; });
        *it = {true, pid, vpn, frame, ++time_};
    }

    void invalidate(int pid, int vpn) {
        size_t set = static_cast<size_t>(vpn) % sets_;
        for (auto& e : table_[set]) if (e.valid && e.pid == pid && e.vpn == vpn) { e.valid = false; return; }
    }

    void flush() { for (auto& set : table_) for (auto& e : set) e.valid = false; time_ = 0; }

    void dump(size_t max_sets = 4) const {
        cout << "TLB: sets=" << sets_ << " ways=" << ways_
             << " entries=" << sets_*ways_ << "\n";
        size_t shown = min(max_sets, sets_);
        for (size_t s = 0; s < shown; ++s) {
            cout << "  set[" << s << "]: ";
            for (size_t w = 0; w < ways_; ++w) {
                const auto& e = table_[s][w];
                if (e.valid) cout << "{pid=" << e.pid << " vpn=" << e.vpn << "->F" << e.frame << "} ";
                else cout << "{.} ";
            }
            cout << "\n";
        }
        if (sets_ > shown) cout << "  ... (" << (sets_-shown) << " more)\n";
    }

    size_t sets() const { return sets_; }
    size_t ways() const { return ways_; }

private:
    size_t sets_ = 64, ways_ = 4;
    vector<vector<Entry>> table_;
    uint64_t time_ = 0;
};

// Shared mapping backing
struct SharedRegion {
    string name;
    size_t pages;
    vector<vector<uint8_t>> data;
};

struct VMEvent {
    enum Type { PageInReady } type;
    int pid;
    int vpn;
};

class VM {
public:
    VM(size_t frames, const string& swap_path)
        : frames_count_(frames), swap_(swap_path, kPageSize, &stats_) {
        frames_.resize(frames_count_);
        for (size_t i = 0; i < frames_count_; ++i) {
            frames_[i].id = static_cast<int>(i);
            free_list_.push_back(static_cast<int>(i));
        }
        phys_mem_.assign(frames_count_, vector<uint8_t>(kPageSize, 0));

        // CLOCK state
        clock_ring_.resize(frames_count_);
        for (size_t i = 0; i < frames_count_; ++i) clock_ring_[i] = static_cast<int>(i);
        clock_hand_ = 0;
    }

    // -------- Process mgmt --------
    int create_process(const string& name, size_t pages) {
        lock_guard<mutex> lk(mu_);
        Process p;
        p.pid = ++next_pid_; p.name = name; p.pages = pages;
        p.pt.resize(pages);
        processes_[p.pid] = std::move(p);
        cout << "Created process PID=" << next_pid_ << " name=" << name << " pages=" << pages << "\n";
        return next_pid_;
    }

    int fork_process(int parent_pid) {
        lock_guard<mutex> lk(mu_);
        auto it = processes_.find(parent_pid);
        if (it == processes_.end()) return -1;
        const Process& parent = it->second;

        Process child;
        child.pid = ++next_pid_;
        child.name = parent.name + "_child";
        child.pages = parent.pages;
        child.pt.resize(parent.pages);

        for (size_t vpn = 0; vpn < parent.pages; ++vpn) {
            const PTE& pp = parent.pt[vpn];
            PTE cp = pp;
            if (pp.present) {
                int fid = pp.frame;
                frames_[fid].refcnt++;
                cp.cow = true;
                cp.present = true;
                cp.frame = fid;
            }
            child.pt[vpn] = cp;
        }
        processes_[child.pid] = child;

        for (size_t vpn = 0; vpn < parent.pages; ++vpn) {
            PTE& pp = processes_[parent_pid].pt[vpn];
            if (pp.present) { pp.cow = true; }
        }
        cout << "Forked PID " << parent_pid << " -> child " << child.pid << "\n";
        return child.pid;
    }

    bool map_shared(int pid, const string& name, size_t pages, int* out_start_vpn = nullptr) {
        lock_guard<mutex> lk(mu_);
        auto pit = processes_.find(pid);
        if (pit == processes_.end()) return false;
        Process& proc = pit->second;
        int key = ensure_shared_region(name, pages);
        size_t base = proc.pt.size();
        proc.pt.resize(base + pages);
        proc.pages = proc.pt.size();
        for (size_t i = 0; i < pages; ++i) {
            PTE e; e.present = false; e.loading = false; e.shared_key = key; e.cow = true;
            proc.pt[base + i] = e;
        }
        if (out_start_vpn) *out_start_vpn = static_cast<int>(base);
        return true;
    }

    // -------- TLB controls --------
    void tlb_config(size_t sets, size_t ways) { lock_guard<mutex> lk(mu_); tlb_.config(sets, ways); }
    void tlb_flush() { lock_guard<mutex> lk(mu_); tlb_.flush(); }
    void tlb_dump() { lock_guard<mutex> lk(mu_); tlb_.dump(); }

    // -------- Policy/mode --------
    void set_policy(Policy p) { lock_guard<mutex> lk(mu_); policy_ = p; }
    string policy_name() const {
        switch (policy_) {
            case Policy::FIFO: return "fifo";
            case Policy::SECOND_CHANCE: return "second";
            case Policy::CLOCK: return "clock";
        }
        return "unknown";
    }
    void set_repl_mode(ReplMode m) { lock_guard<mutex> lk(mu_); repl_mode_ = m; }
    ReplMode repl_mode() const { return repl_mode_; }
    void io_latency(uint32_t r, uint32_t w) { swap_.set_latencies_ms(r,w); }

    // -------- Access API --------
    enum class AccessRC { OK, FaultQueued, SegFault, Busy };

    AccessRC access_nb(int pid, uint64_t vaddr, bool is_write) {
        lock_guard<mutex> lk(mu_);
        Process* proc = get_process_nolock(pid);
        if (!proc) return AccessRC::SegFault;

        uint64_t vpn = vaddr / kPageSize;
        uint64_t off = vaddr % kPageSize;
        if (vpn >= proc->pages) return AccessRC::SegFault;

        int frame_id;
        if (tlb_.lookup(pid, static_cast<int>(vpn), frame_id)) {
            stats_.tlb_hits++;
            if (is_write) cow_check_on_write(*proc, static_cast<int>(vpn));
        } else {
            stats_.tlb_misses++;
            PTE& pte = proc->pt[vpn];
            if (!pte.present) {
                if (!handle_fault_nb(*proc, static_cast<int>(vpn))) {
                    if (!pte.present) return AccessRC::FaultQueued;
                }
            }
            frame_id = proc->pt[vpn].frame;
            if (frame_id < 0) return AccessRC::FaultQueued;
            tlb_.insert(pid, static_cast<int>(vpn), frame_id);
            if (is_write) cow_check_on_write(*proc, static_cast<int>(vpn));
        }

        PTE& pte = proc->pt[vpn];
        pte.referenced = true;
        frames_[pte.frame].dirty |= is_write;
        pte.dirty |= is_write;

        if (is_write) {
            phys_mem_[pte.frame][off] = static_cast<uint8_t>((pid ^ pte.frame ^ vpn) & 0xFF);
        } else {
            volatile uint8_t sink = phys_mem_[pte.frame][off]; (void)sink;
        }
        return AccessRC::OK;
    }

    bool access_blocking(int pid, uint64_t vaddr, bool is_write) {
        auto rc = access_nb(pid, vaddr, is_write);
        if (rc == AccessRC::OK) return true;
        if (rc == AccessRC::SegFault) {
            cerr << "SegFault pid=" << pid << " vaddr=0x" << hex << vaddr << dec << "\n"; return false;
        }
        for (int i = 0; i < 10000; ++i) {
            poll_io();
            this_thread::sleep_for(chrono::milliseconds(1));
            rc = access_nb(pid, vaddr, is_write);
            if (rc == AccessRC::OK) return true;
            if (rc == AccessRC::SegFault) return false;
        }
        cerr << "Timeout waiting for page-in\n";
        return false;
    }

    // -------- I/O + events --------
    vector<VMEvent> poll_events() {
        lock_guard<mutex> lk(mu_);
        vector<VMEvent> out; out.swap(events_); return out;
    }

    void poll_io() {
        lock_guard<mutex> lk(mu_);
        auto done = swap_.drain_done();
        for (auto& d : done) {
            if (d.op == AsyncPager::Op::READ) {
                auto it = pending_reads_.find(d.slot);
                if (it != pending_reads_.end()) {
                    auto [pid, vpn, fid] = it->second;
                    if (d.ok) {
                        PTE& pte = processes_[pid].pt[vpn];
                        pte.present = true; pte.loading = false; pte.frame = fid;
                        frames_[fid].loading = false; frames_[fid].used = true; frames_[fid].pid = pid; frames_[fid].vpn = vpn;
                        if (policy_ == Policy::FIFO || policy_ == Policy::SECOND_CHANCE) repl_queue_.push_back(fid);
                        events_.push_back({VMEvent::PageInReady, pid, vpn});
                    } else {
                        frames_[fid].loading = false; frames_[fid].used = false;
                        free_list_.push_back(fid);
                    }
                    pending_reads_.erase(it);
                }
            } else {
                // WRITE completed (we already counted stats on enqueue)
            }
        }
    }

    // -------- Inspection --------
    struct FrameView { int id; bool used; bool loading; int pid; int vpn; bool dirty; };
    struct ProcView { int pid; string name; size_t pages; size_t rss; };
    struct Snapshot {
        vector<FrameView> frames;
        vector<ProcView> procs;
        string policy;
        string mode;
        size_t io_depth;
        size_t tlb_sets, tlb_ways;
        uint64_t tlb_hits, tlb_misses;
        uint64_t faults, evict, writebacks, sc_passes, clock_scans;
    };

    Snapshot snapshot() {
        lock_guard<mutex> lk(mu_);
        Snapshot s;
        for (const auto& f : frames_) s.frames.push_back({f.id, f.used, f.loading, f.pid, f.vpn, f.dirty});
        for (auto& [pid, p] : processes_) {
            size_t rss = 0; for (auto& e : p.pt) if (e.present) rss++;
            s.procs.push_back({pid, p.name, p.pages, rss});
        }
        s.policy = policy_name();
        s.mode = (repl_mode_ == ReplMode::GLOBAL ? "global" : "local");
        s.io_depth = swap_.queue_depth();
        s.tlb_sets = tlb_.sets(); s.tlb_ways = 4;
        s.tlb_hits = stats_.tlb_hits.load(); s.tlb_misses = stats_.tlb_misses.load();
        s.faults = stats_.page_faults.load(); s.evict = stats_.evictions.load();
        s.writebacks = stats_.writebacks.load(); s.sc_passes = stats_.sc_passes.load();
        s.clock_scans = stats_.clock_scans.load();
        return s;
    }

    void show_pt(int pid, size_t limit = 64) {
        lock_guard<mutex> lk(mu_);
        auto it = processes_.find(pid); if (it == processes_.end()) { cerr << "No such PID\n"; return; }
        const Process& p = it->second;
        cout << "PageTable PID=" << pid << " (" << p.name << "), pages=" << p.pages << "\n";
        size_t shown = min(limit, p.pages);
        for (size_t i = 0; i < shown; ++i) {
            const PTE& e = p.pt[i];
            cout << "  VPN " << i
                 << " pres=" << e.present
                 << " load=" << e.loading
                 << " frame=" << e.frame
                 << " dirty=" << e.dirty
                 << " ref=" << e.referenced
                 << " swap=" << e.swap_slot
                 << " in_swap=" << e.in_swap
                 << " cow=" << e.cow
                 << " shared=" << e.shared_key
                 << "\n";
        }
        if (p.pages > shown) cout << "  ... (" << (p.pages - shown) << " more)\n";
    }

    void show_policy_state(size_t max_items = 32) {
        lock_guard<mutex> lk(mu_);
        cout << "Policy: " << policy_name() << " | Replacement mode: " << (repl_mode_ == ReplMode::GLOBAL ? "global" : "local") << "\n";
        if (policy_ == Policy::FIFO || policy_ == Policy::SECOND_CHANCE) {
            cout << "Queue (front->back): ";
            size_t c = 0;
            for (int fid : repl_queue_) {
                if (c++ >= max_items) { cout << " ..."; break; }
                const Frame& f = frames_[fid];
                cout << "F" << fid << (f.used ? "(pid=" + to_string(f.pid) + " vpn=" + to_string(f.vpn) + ")" : "(free)") << " ";
            }
            cout << "\n";
        } else {
            cout << "CLOCK hand at " << clock_hand_ << "\n";
        }
    }

    Stats& stats() { return stats_; }

private:
    Process* get_process_nolock(int pid) {
        auto it = processes_.find(pid);
        if (it == processes_.end()) return nullptr;
        return &it->second;
    }

    int ensure_shared_region(const string& name, size_t pages) {
        auto it = shared_regions_index_.find(name);
        if (it != shared_regions_index_.end()) return it->second;
        int id = static_cast<int>(shared_regions_.size());
        SharedRegion r; r.name = name; r.pages = pages; r.data.assign(pages, vector<uint8_t>(kPageSize, 0));
        shared_regions_.push_back(std::move(r));
        shared_regions_index_[name] = id;
        return id;
    }

    // Replacement helpers
    int evict_victim_locked(int current_pid) {
        switch (policy_) {
            case Policy::FIFO: return evict_victim_fifo_locked(current_pid);
            case Policy::SECOND_CHANCE: return evict_victim_second_locked(current_pid);
            case Policy::CLOCK: return evict_victim_clock_locked(current_pid);
        }
        return evict_victim_fifo_locked(current_pid);
    }

    int evict_any_locked() {
        for (auto& f : frames_) if (f.used && !f.loading && f.refcnt <= 1) return evict_and_unmap_locked(f.id);
        return evict_and_unmap_locked(0);
    }

    int evict_and_unmap_locked(int fid) {
        if (fid < 0 || fid >= static_cast<int>(frames_.size())) return 0;
        Frame& f = frames_[fid];
        if (!f.used || f.loading) return fid;

        Process* victim_proc = get_process_nolock(f.pid);
        if (victim_proc) {
            PTE& vpte = victim_proc->pt[f.vpn];
            tlb_.invalidate(f.pid, f.vpn);
            if ((f.dirty || vpte.dirty) && !vpte.loading) {
                if (vpte.swap_slot < 0) vpte.swap_slot = swap_.alloc_slot();
                swap_.write_async(vpte.swap_slot, phys_mem_[fid]);
                stats_.writebacks++;
                vpte.in_swap = true;
            }
            vpte.present = false; vpte.frame = -1;
        }
        f.used = false; f.pid = -1; f.vpn = -1; f.dirty = false;
        stats_.evictions++;
        return fid;
    }

    int evict_victim_fifo_locked(int current_pid) {
        size_t limit = repl_queue_.size() + frames_count_;
        size_t scanned = 0;
        while (!repl_queue_.empty() && scanned++ < limit) {
            int fid = repl_queue_.front(); repl_queue_.pop_front();
            if (fid < 0 || fid >= static_cast<int>(frames_.size())) continue;
            Frame& f = frames_[fid];
            if (!f.used || f.loading) continue;
            return evict_and_unmap_locked(fid);
        }
        return evict_any_locked();
    }

    int evict_victim_second_locked(int current_pid) {
        size_t limit = repl_queue_.size() * 4 + frames_count_;
        size_t scanned = 0;
        while (!repl_queue_.empty() && scanned++ < limit) {
            int fid = repl_queue_.front(); repl_queue_.pop_front();
            if (fid < 0 || fid >= static_cast<int>(frames_.size())) continue;
            Frame& f = frames_[fid]; if (!f.used || f.loading) continue;
            Process* p = get_process_nolock(f.pid); if (!p) return evict_and_unmap_locked(fid);
            PTE& e = p->pt[f.vpn];
            if (e.referenced) { e.referenced = false; repl_queue_.push_back(fid); stats_.sc_passes++; }
            else return evict_and_unmap_locked(fid);
        }
        return evict_victim_clock_locked(current_pid);
    }

    int evict_victim_clock_locked(int current_pid) {
        size_t n = clock_ring_.size();
        size_t scanned = 0;
        while (scanned++ < n * 4) {
            int fid = clock_ring_[clock_hand_];
            clock_hand_ = (clock_hand_ + 1) % n;
            stats_.clock_scans++;
            if (fid < 0 || fid >= static_cast<int>(frames_.size())) continue;
            Frame& f = frames_[fid]; if (!f.used || f.loading) continue;
            Process* p = get_process_nolock(f.pid); if (!p) return evict_and_unmap_locked(fid);
            PTE& e = p->pt[f.vpn];
            if (e.referenced) { e.referenced = false; continue; }
            return evict_and_unmap_locked(fid);
        }
        return evict_any_locked();
    }

    // Fault handling (nonblocking)
    bool handle_fault_nb(Process& proc, int vpn) {
        stats_.page_faults++;
        PTE& pte = proc.pt[vpn];
        if (pte.loading) return false;

        int frame_id = -1;
        if (!free_list_.empty()) { frame_id = free_list_.back(); free_list_.pop_back(); }
        else { frame_id = evict_victim_locked(proc.pid); }

        auto& buf = phys_mem_[frame_id];

        if (pte.shared_key >= 0) {
            SharedRegion& reg = shared_regions_[pte.shared_key];
            size_t idx = static_cast<size_t>(vpn % (int)reg.data.size());
            copy(reg.data[idx].begin(), reg.data[idx].end(), buf.begin());
            finalize_map_after_fill(proc, vpn, frame_id);
            return true;
        }

        if (pte.in_swap && pte.swap_slot >= 0) {
            frames_[frame_id].used = true; frames_[frame_id].loading = true; frames_[frame_id].pid = proc.pid; frames_[frame_id].vpn = vpn; frames_[frame_id].dirty = false;
            pte.loading = true; pte.present = false; pte.frame = -1;
            pending_reads_[pte.swap_slot] = {proc.pid, vpn, frame_id};
            swap_.read_async(pte.swap_slot, buf.data());
            return false;
        } else {
            fill(buf.begin(), buf.end(), 0);
            finalize_map_after_fill(proc, vpn, frame_id);
            return true;
        }
    }

    void finalize_map_after_fill(Process& proc, int vpn, int frame_id) {
        frames_[frame_id].used = true; frames_[frame_id].loading = false;
        frames_[frame_id].pid = proc.pid; frames_[frame_id].vpn = vpn; frames_[frame_id].dirty = false; frames_[frame_id].refcnt = 1;
        PTE& pte = proc.pt[vpn];
        pte.present = true; pte.loading = false; pte.frame = frame_id; pte.referenced = true;
        if (policy_ == Policy::FIFO || policy_ == Policy::SECOND_CHANCE) { repl_queue_.push_back(frame_id); }
    }

    void cow_check_on_write(Process& proc, int vpn) {
        PTE& pte = proc.pt[vpn];
        if (!pte.cow) return;
        int oldf = pte.frame;
        if (oldf < 0) { pte.cow = false; return; }
        if (frames_[oldf].refcnt <= 1) { pte.cow = false; return; }

        int nf = -1;
        if (!free_list_.empty()) { nf = free_list_.back(); free_list_.pop_back(); }
        else { nf = evict_victim_locked(proc.pid); }

        phys_mem_[nf] = phys_mem_[oldf];

        frames_[oldf].refcnt--;
        frames_[nf].used = true; frames_[nf].pid = proc.pid; frames_[nf].vpn = vpn; frames_[nf].dirty = false; frames_[nf].refcnt = 1;

        pte.frame = nf; pte.cow = false;
        tlb_.insert(proc.pid, vpn, nf);

        if (policy_ == Policy::FIFO || policy_ == Policy::SECOND_CHANCE) repl_queue_.push_back(nf);
    }

private:
    mutable mutex mu_;
    size_t frames_count_;
    vector<Frame> frames_;
    vector<vector<uint8_t>> phys_mem_;
    deque<int> repl_queue_;
    vector<int> free_list_;
    // CLOCK
    vector<int> clock_ring_;
    size_t clock_hand_ = 0;

    unordered_map<int, Process> processes_;
    int next_pid_ = 0;

    Policy policy_ = Policy::FIFO;
    ReplMode repl_mode_ = ReplMode::GLOBAL;
    TLB tlb_{64, 4};
    SwapSpace swap_;
    Stats stats_;

    vector<SharedRegion> shared_regions_;
    unordered_map<string,int> shared_regions_index_;

    map<int, tuple<int,int,int>> pending_reads_; // slot -> (pid,vpn,frame)
    vector<VMEvent> events_;
};

// ---------------- Scheduler (MLFQ levels bound to cores) ----------------
struct GenConfig {
    enum Pattern { SEQ, RAND, STRIDE, ZIPF } pattern = SEQ;
    uint64_t start_addr = 0;
    uint64_t end_addr = 0;         // inclusive
    uint64_t stride = kPageSize;
    double write_ratio = 0.1;      // 0..1
    double ops_per_ms = 1.0;       // operations per millisecond
    size_t ws_pages = 32;          // working-set window (pages) to avoid thrash
};

struct PCB {
    int pid;
    int core = 0;                   // pinned core id
    bool runnable = true;
    bool blocked = false;
    bool running = false;
    bool exist = true;
    GenConfig gen;
    uint64_t cur_addr = 0;
    uint64_t ws_start = 0, ws_end = 0; // inclusive
    std::chrono::steady_clock::time_point last_enq;
};

class Scheduler {
public:
    explicit Scheduler(VM* vm) : vm_(vm) {
        set_cores(4);
        slices_ms_.assign(cores_, 20);
    }

    void set_cores(int n) {
        if (n < 1) n = 1;
        std::unique_lock<std::mutex> lk(mu_);
        if (!stopping_) { std::cout << "Stop scheduler first (sched stop)\n"; return; }
        cores_ = n;
        rq_.assign(cores_, std::deque<int>{});
        cursor_.assign(cores_, 0);
        running_.assign(cores_, -1);
        if (slices_ms_.empty()) slices_ms_.assign(cores_, 20);
        else if ((int)slices_ms_.size() < cores_) slices_ms_.resize(cores_, slices_ms_.back());
        else if ((int)slices_ms_.size() > cores_) slices_ms_.resize(cores_);
        rr_pick_ = 0;
        // keep existing PCBs pinned but rebuild rings
        rebuild_rings_locked();
        std::cout << "Cores set to " << cores_ << "\n";
    }

    void set_timeslices(const std::vector<int>& ms) {
        std::lock_guard<std::mutex> lk(mu_);
        if (ms.empty()) return;
        slices_ms_ = ms;
        if ((int)slices_ms_.size() < cores_) slices_ms_.resize(cores_, slices_ms_.back());
        if ((int)slices_ms_.size() > cores_) slices_ms_.resize(cores_);
    }

    void set_ops_per_ms(double v) {
        std::lock_guard<std::mutex> lk(mu_);
        global_ops_per_ms_ = v;
    }

    void attach_process(int pid, const GenConfig& gen) {
        std::lock_guard<std::mutex> lk(mu_);
        PCB pcb;
        pcb.pid = pid;
        pcb.exist = true;
        pcb.runnable = true;
        pcb.blocked = false;
        pcb.running = false;
        pcb.gen = gen;
        pcb.cur_addr = gen.start_addr;
        pcb.ws_start = gen.start_addr;
        pcb.ws_end = (gen.ws_pages > 0)
                     ? std::min<uint64_t>(gen.end_addr, gen.start_addr + gen.ws_pages * kPageSize - kPageSize)
                     : gen.end_addr;

        int c = pick_least_loaded_core_locked();
        pcb.core = c;
        pcb.last_enq = std::chrono::steady_clock::now();
        pcbs_[pid] = pcb;

        // add to core ring if not already present
        auto& ring = rq_[c];
        if (std::find(ring.begin(), ring.end(), pid) == ring.end()) ring.push_back(pid);

        cv_.notify_all();
    }

    void remove_process(int pid) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = pcbs_.find(pid);
        if (it != pcbs_.end()) {
            it->second.exist = false;
            it->second.runnable = false;
            it->second.blocked = true;
        }
        for (int c = 0; c < cores_; ++c) {
            auto& ring = rq_[c];
            auto it2 = std::find(ring.begin(), ring.end(), pid);
            if (it2 != ring.end()) {
                size_t idx = std::distance(ring.begin(), it2);
                ring.erase(it2);
                if (cursor_[c] > idx && cursor_[c] > 0) cursor_[c]--;
            }
            if (running_[c] == pid) running_[c] = -1;
        }
    }

    void start() {
        stop();
        { std::lock_guard<std::mutex> lk(mu_); stopping_ = false; std::fill(running_.begin(), running_.end(), -1); }
        // I/O completion manager (unblocks processes)
        manager_ = std::thread([this]{ manager_loop(); });
        // one worker per core
        for (int i = 0; i < cores_; ++i) workers_.emplace_back([this,i]{ worker_loop(i); });
        std::cout << "Scheduler started with " << cores_ << " cores\n";
    }

    void stop() {
        { std::lock_guard<std::mutex> lk(mu_); stopping_ = true; }
        cv_.notify_all();
        for (auto& t : workers_) if (t.joinable()) t.join();
        workers_.clear();
        if (manager_.joinable()) manager_.join();
        { std::lock_guard<std::mutex> lk(mu_); for (auto& r : running_) r = -1; }
    }

    // UI snapshots
    std::vector<std::deque<int>> queues_snapshot() {
        std::lock_guard<std::mutex> lk(mu_);
        return rq_;
    }
    std::vector<int> running_snapshot() {
        std::lock_guard<std::mutex> lk(mu_);
        return running_;
    }

private:
    // RNG helpers
    static double rand01() {
        thread_local std::mt19937_64 rng(
            static_cast<uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count())
            ^ reinterpret_cast<uintptr_t>(&rng));
        thread_local std::uniform_real_distribution<double> dist(0.0, 1.0);
        return dist(rng);
    }
    static void busy_sleep_ns(uint64_t ns) {
        auto s = std::chrono::high_resolution_clock::now();
        while (std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::high_resolution_clock::now() - s).count() < ns) {}
    }

    uint64_t next_addr(PCB& pcb) {
        auto& g = pcb.gen;
        uint64_t lo = pcb.ws_start, hi = pcb.ws_end;
        switch (g.pattern) {
            case GenConfig::SEQ: {
                uint64_t a = pcb.cur_addr; pcb.cur_addr += kPageSize; if (pcb.cur_addr > hi) pcb.cur_addr = lo; return a;
            }
            case GenConfig::STRIDE: {
                uint64_t a = pcb.cur_addr; pcb.cur_addr += std::max<uint64_t>(kPageSize, g.stride); if (pcb.cur_addr > hi) pcb.cur_addr = lo; return a;
            }
            case GenConfig::RAND: {
                thread_local std::mt19937_64 rng(
                    static_cast<uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count())
                    ^ reinterpret_cast<uintptr_t>(&rng));
                std::uniform_int_distribution<uint64_t> dist(lo, hi);
                return (dist(rng) / kPageSize) * kPageSize;
            }
            case GenConfig::ZIPF: {
                uint64_t hot_end = lo + (hi - lo) / 5;
                thread_local std::mt19937_64 rng(
                    static_cast<uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count())
                    ^ reinterpret_cast<uintptr_t>(&rng));
                if (rand01() < 0.8) { std::uniform_int_distribution<uint64_t> dist(lo, hot_end); return (dist(rng)/kPageSize)*kPageSize; }
                else { std::uniform_int_distribution<uint64_t> dist(hot_end+1, hi); return (dist(rng)/kPageSize)*kPageSize; }
            }
        }
        return lo;
    }

    // manager: finalize page-ins and unblock (stay on same core)
    void manager_loop() {
        while (true) {
            { std::lock_guard<std::mutex> lk(mu_); if (stopping_) break; }
            vm_->poll_io();
            auto evs = vm_->poll_events();
            if (!evs.empty()) {
                std::lock_guard<std::mutex> lk(mu_);
                for (auto& e : evs) {
                    auto it = pcbs_.find(e.pid);
                    if (it == pcbs_.end()) continue;
                    PCB& pcb = it->second;
                    if (!pcb.exist) continue;
                    pcb.blocked = false;
                    pcb.runnable = true;
                }
                cv_.notify_all();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    void worker_loop(int core_id) {
        while (true) {
            int pid = -1;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait_for(lk, std::chrono::milliseconds(5), [&]{
                    return stopping_ || has_runnable_unlocked(core_id);
                });
                if (stopping_) break;
                pid = pick_next_unlocked(core_id);
                if (pid < 0) continue;
            }

            int slice_ms = 20;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (core_id >= 0 && core_id < (int)slices_ms_.size()) slice_ms = slices_ms_[core_id];
            }

            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(slice_ms);
            bool blocked = false;
            double ops_per_ms;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = pcbs_.find(pid);
                ops_per_ms = (it != pcbs_.end() && it->second.gen.ops_per_ms > 0) ? it->second.gen.ops_per_ms : global_ops_per_ms_;
            }

            while (std::chrono::steady_clock::now() < deadline) {
                uint64_t addr; bool is_write;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    auto it = pcbs_.find(pid);
                    if (it == pcbs_.end()) { blocked = true; break; }
                    addr = next_addr(it->second);
                    is_write = (rand01() < it->second.gen.write_ratio);
                }
                auto rc = vm_->access_nb(pid, addr, is_write);
                if (rc == VM::AccessRC::FaultQueued || rc == VM::AccessRC::SegFault) { blocked = true; break; }
                if (ops_per_ms > 0) {
                    auto target_ns = static_cast<uint64_t>(1e6 / ops_per_ms);
                    busy_sleep_ns(target_ns);
                }
            }

            {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = pcbs_.find(pid);
                if (it != pcbs_.end()) {
                    PCB& pcb = it->second;
                    pcb.running = false;
                    running_[core_id] = -1;
                    if (blocked) {
                        pcb.blocked = true; pcb.runnable = false;
                    } else {
                        pcb.runnable = true; // stays in same core's ring
                    }
                }
                cv_.notify_all();
            }
        }
    }

    bool has_runnable_unlocked(int core_id) {
        if (rq_[core_id].empty()) return false;
        auto& ring = rq_[core_id];
        for (int pid : ring) {
            auto it = pcbs_.find(pid);
            if (it == pcbs_.end()) continue;
            const PCB& p = it->second;
            if (p.exist && !p.blocked && !p.running && p.runnable && p.core == core_id) return true;
        }
        return false;
    }

    int pick_next_unlocked(int core_id) {
        auto& ring = rq_[core_id];
        if (ring.empty()) { running_[core_id] = -1; return -1; }
        size_t n = ring.size();
        size_t start = cursor_[core_id] % std::max<size_t>(1, n);
        for (size_t k = 0; k < n; ++k) {
            size_t idx = (start + k) % n;
            int pid = ring[idx];
            auto it = pcbs_.find(pid);
            if (it == pcbs_.end()) continue;
            PCB& pcb = it->second;
            if (!pcb.exist || pcb.blocked || pcb.running || !pcb.runnable || pcb.core != core_id) continue;
            pcb.running = true; pcb.last_enq = std::chrono::steady_clock::now();
            running_[core_id] = pid;
            cursor_[core_id] = (idx + 1) % n;
            return pid;
        }
        running_[core_id] = -1;
        return -1;
    }

    int pick_least_loaded_core_locked() {
        if (cores_ <= 1) return 0;
        std::vector<size_t> load(cores_, 0);
        for (int i = 0; i < cores_; ++i) {
            load[i] = rq_[i].size() + ((i < (int)running_.size() && running_[i] != -1) ? 1 : 0);
        }
        size_t minl = *std::min_element(load.begin(), load.end());
        int choice = -1;
        for (int pass = 0; pass < 2; ++pass) {
            int s = (pass == 0) ? (int)rr_pick_ : 0;
            int e = (pass == 0) ? cores_ : (int)rr_pick_;
            for (int i = s; i < e; ++i) if (load[i] == minl) { choice = i; break; }
            if (choice != -1) break;
        }
        if (choice == -1) choice = 0;
        rr_pick_ = (choice + 1) % cores_;
        return choice;
    }

    void rebuild_rings_locked() {
        for (auto& ring : rq_) ring.clear();
        for (auto& [pid, pcb] : pcbs_) {
            if (!pcb.exist) continue;
            int c = (std::min)(std::max(0, pcb.core), cores_-1);
            pcb.core = c;
            rq_[c].push_back(pid);
        }
        std::fill(cursor_.begin(), cursor_.end(), 0);
    }

private:
    VM* vm_;
    std::atomic<bool> stopping_{true};
    std::thread manager_;
    std::vector<std::thread> workers_;
    mutable std::mutex mu_;
    std::condition_variable cv_;

    std::unordered_map<int, PCB> pcbs_;
    std::vector<std::deque<int>> rq_;  // per-core rings
    std::vector<size_t> cursor_;       // per-core scan pointers
    std::vector<int> running_;         // per-core running pid
    std::vector<int> slices_ms_;
    int cores_ = 4;
    size_t rr_pick_ = 0;
    double global_ops_per_ms_ = 1.0;
};

// ---------------- CLI helpers ----------------
static inline vector<string> split(const string& s) {
    vector<string> out; istringstream iss(s); string t; while (iss >> t) out.push_back(t); return out;
}
static inline uint64_t parse_u64(const string& s) {
#ifdef _WIN32
    return _strtoui64(s.c_str(), nullptr, 0);
#else
    return strtoull(s.c_str(), nullptr, 0);
#endif
}

static void print_help() {
    cout << "Commands:\n"
         << "  help | help tlb | help io | help sched | help trace\n"
         << "  proc new <name> <pages> [pattern seq|rand|stride|zipf] [rate <ops/ms>] [wr <0..1>] [stride <pages>] [ws <pages>]\n"
         << "  proc fork <pid>\n"
         << "  map share <pid> <name> <pages>\n"
         << "  touch <pid> <addr> <r|w>\n"
         << "  show frames | show pt <pid> | show policy | tlb show\n"
         << "  algo list | algo set <fifo|second|clock>\n"
         << "  mem mode <global|local>\n"
         << "  tlb config <sets> <ways> | tlb flush\n"
         << "  io latency <read_ms> <write_ms>\n"
         << "  stats | stats reset\n"
         << "  sched start | sched stop | sched cores <N> | sched qcfg a,b,c,d | sched ops <ops/ms>\n"
         << "  web start [port] | web stop\n"
         << "  exit\n";
}
static void print_help_tlb() {
    cout << "TLB:\n"
         << "  tlb config <sets> <ways>  - set-associative TLB with ASID=PID tagging\n"
         << "  tlb show                  - dump a few sets\n"
         << "  tlb flush                 - invalidate all entries\n";
}
static void print_help_io() {
    cout << "I/O:\n"
         << "  io latency <READ_MS> <WRITE_MS> - simulated swap latencies (default 0,0 for smooth demo)\n";
}
static void print_help_sched() {
    cout << "Scheduler (MLFQ levels bound to cores):\n"
         << "  sched start|stop\n"
         << "  sched cores <N>       - number of CPU cores/levels\n"
         << "  sched qcfg a,b,c,d    - per-core timeslices in ms\n"
         << "  sched ops <ops/ms>    - default ops per ms\n";
}

// ---------------- Web UI JSON builder ----------------
#ifdef _WIN32
string WebUIWin::build_snapshot_json() {
    auto s = vm_->snapshot();
    auto qs = sched_->queues_snapshot();
    auto rn = sched_->running_snapshot();
    ostringstream o;
    o << "{";
    o << "\"policy\":\"" << s.policy << "\",\"mode\":\"" << s.mode << "\",";
    o << "\"frames\":" << s.frames.size() << ",\"io_depth\":" << s.io_depth << ",";
    o << "\"tlb\":{\"sets\":" << s.tlb_sets << ",\"ways\":" << s.tlb_ways
      << ",\"hits\":" << s.tlb_hits << ",\"misses\":" << s.tlb_misses << "},";
    o << "\"stats\":{\"faults\":" << s.faults << ",\"evict\":" << s.evict
      << ",\"writebacks\":" << s.writebacks << ",\"sc_passes\":" << s.sc_passes
      << ",\"clock_scans\":" << s.clock_scans << "},";
    o << "\"running\":[";
    for (size_t i = 0; i < rn.size(); ++i) { if (i) o<<","; o << rn[i]; }
    o << "],\"queues\":[";
    for (size_t i = 0; i < qs.size(); ++i) {
        if (i) o<<","; o<<"[";
        for (size_t j=0;j<qs[i].size();++j){ if(j)o<<","; o<<qs[i][j]; }
        o<<"]";
    }
    o << "],\"procs\":[";
    for (size_t i=0;i<s.procs.size();++i){ auto&p=s.procs[i]; if(i)o<<","; o<<"{\"pid\":"<<p.pid<<",\"name\":\""<<p.name<<"\",\"rss\":"<<p.rss<<"}"; }
    o << "],\"frows\":[";
    const int cols=64; int n=(int)s.frames.size(); int rows=(n+cols-1)/cols;
    for (int r=0;r<rows;++r){ if(r)o<<","; string row; for(int c=0;c<cols;++c){ int idx=r*cols+c; if(idx>=n)break; auto&x=s.frames[idx]; char ch='.'; if(x.used) ch=(x.loading?'L':(x.dirty?'D':'#')); row.push_back(ch);} o<<"\""<<row<<"\""; }
    o << "]}";
    return o.str();
}
#endif

// ---------------- Main ----------------
int main(int argc, char** argv) {
    ios::sync_with_stdio(false);
    cin.tie(nullptr);

    size_t frames = 128;
    if (argc >= 2) frames = static_cast<size_t>(strtoull(argv[1], nullptr, 10));

    cout << "VOMP Pro - VM + TLB + MLFQ + COW + Shared + Web (Windows)\n";
    cout << "Page size: " << kPageSize << " bytes, Frames: " << frames << "\n";
#ifdef _WIN32
    cout << "Swap file: vomp.swap\n";
#else
    cout << "Swap file: /tmp/vomp.swap\n";
#endif
    cout << "Type 'help' for commands. Start the Web UI with 'web start'.\n";

    VM vm(frames, kDefaultSwapPath);
    Scheduler sched(&vm);

#ifdef _WIN32
    CommandBus bus;
    WebUIWin web(&vm, &sched, &bus);
#endif

    // unified handler
    function<void(const string&)> handle_line;
    handle_line = [&](const string& line){
        auto a = split(line);
        if (a.empty()) return;
        string cmd = a[0];

        if (cmd == "exit" || cmd == "quit") {
            // handled in main loop
        }
        else if (cmd == "help") {
            if (a.size() == 1) print_help();
            else if (a[1] == "tlb") print_help_tlb();
            else if (a[1] == "io") print_help_io();
            else if (a[1] == "sched") print_help_sched();
            else print_help();
        }
        else if (cmd == "proc" && a.size() >= 3 && a[1] == "fork") {
            int pid = stoi(a[2]); vm.fork_process(pid);
        }
        else if (cmd == "proc" && a.size() >= 4 && a[1] == "new") {
            string name = a[2]; size_t pages = stoull(a[3]);
            int pid = vm.create_process(name, pages);
            GenConfig g; g.start_addr = 0; g.end_addr = (pages * kPageSize) - kPageSize; g.ws_pages = 32;
            for (size_t i = 4; i < a.size(); ++i) {
                if (a[i] == "pattern" && i+1 < a.size()) {
                    string p = a[++i];
                    if (p == "seq") g.pattern = GenConfig::SEQ;
                    else if (p == "rand") g.pattern = GenConfig::RAND;
                    else if (p == "stride") g.pattern = GenConfig::STRIDE;
                    else if (p == "zipf") g.pattern = GenConfig::ZIPF;
                } else if (a[i] == "rate" && i+1 < a.size()) {
                    g.ops_per_ms = stod(a[++i]);
                } else if (a[i] == "wr" && i+1 < a.size()) {
                    g.write_ratio = stod(a[++i]);
                } else if (a[i] == "stride" && i+1 < a.size()) {
                    g.stride = max<uint64_t>(kPageSize, stoull(a[++i]) * kPageSize);
                } else if (a[i] == "ws" && i+1 < a.size()) {
                    g.ws_pages = stoull(a[++i]);
                }
            }
            sched.attach_process(pid, g);
        }
        else if (cmd == "map" && a.size() >= 5 && a[1] == "share") {
            int pid = stoi(a[2]); string name = a[3]; size_t pages = stoull(a[4]);
            int base = -1; if (vm.map_shared(pid, name, pages, &base)) cout << "Shared '" << name << "' mapped at VPN base " << base << "\n";
            else cout << "Map failed\n";
        }
        else if (cmd == "touch" && a.size() >= 4) {
            int pid = stoi(a[1]); uint64_t addr = parse_u64(a[2]); bool w = (a[3]=="w"||a[3]=="W");
            vm.access_blocking(pid, addr, w);
        }
        else if (cmd == "show" && a.size() >= 2 && a[1] == "frames") {
            auto s = vm.snapshot();
            cout << "Frames (total=" << s.frames.size() << "):\n";
            for (auto& f : s.frames) {
                if (f.used) cout << "  [F" << f.id << "] PID=" << f.pid << " VPN=" << f.vpn << " " << (f.dirty?"DIRTY":"clean") << (f.loading?" LOADING":"") << "\n";
                else cout << "  [F" << f.id << "] (free)\n";
            }
        }
        else if (cmd == "show" && a.size() >= 3 && a[1] == "pt") {
            int pid = stoi(a[2]); vm.show_pt(pid);
        }
        else if (cmd == "show" && a.size() >= 2 && a[1] == "policy") {
            vm.show_policy_state();
        }
        else if (cmd == "algo" && a.size() >= 2 && a[1] == "list") {
            cout << "Available: fifo, second, clock\n";
        }
        else if (cmd == "algo" && a.size() >= 3 && a[1] == "set") {
            string name = a[2];
            if (name == "fifo") vm.set_policy(Policy::FIFO);
            else if (name == "second") vm.set_policy(Policy::SECOND_CHANCE);
            else if (name == "clock") vm.set_policy(Policy::CLOCK);
            else cout << "Unknown policy\n";
        }
        else if (cmd == "mem" && a.size() >= 3 && a[1] == "mode") {
            string m = a[2]; if (m=="global") vm.set_repl_mode(ReplMode::GLOBAL); else if (m=="local") vm.set_repl_mode(ReplMode::LOCAL); else cout << "Unknown mode\n";
        }
        else if (cmd == "tlb" && a.size() >= 2 && a[1] == "show") { vm.tlb_dump(); }
        else if (cmd == "tlb" && a.size() >= 2 && a[1] == "flush") { vm.tlb_flush(); cout << "TLB flushed\n"; }
        else if (cmd == "tlb" && a.size() >= 4 && a[1] == "config") {
            size_t sets = stoull(a[2]); size_t ways = stoull(a[3]); vm.tlb_config(sets, ways); cout << "TLB " << sets << "x" << ways << "\n";
        }
        else if (cmd == "io" && a.size() >= 4 && a[1] == "latency") {
            uint32_t r = static_cast<uint32_t>(stoul(a[2])); uint32_t w = static_cast<uint32_t>(stoul(a[3])); vm.io_latency(r,w);
            cout << "I/O latency read=" << r << "ms write=" << w << "ms\n";
        }
        else if (cmd == "stats") {
            auto s = vm.snapshot();
            cout << "Stats: faults=" << s.faults << " evictions=" << s.evict << " writebacks=" << s.writebacks
                 << " tlb(H/M)=" << s.tlb_hits << "/" << s.tlb_misses
                 << " sc_passes=" << s.sc_passes << " clock_scans=" << s.clock_scans << "\n";
        }
        else if (cmd == "sched" && a.size() >= 2 && a[1] == "start") { sched.start(); }
        else if (cmd == "sched" && a.size() >= 2 && a[1] == "stop") { sched.stop(); }
        else if (cmd == "sched" && a.size() >= 3 && a[1] == "cores") {
            int n = stoi(a[2]); sched.stop(); sched.set_cores(n); cout << "Cores set to " << n << "\n";
        }
        else if (cmd == "sched" && a.size() >= 3 && a[1] == "qcfg") {
            vector<int> ms; string s = a[2]; string tmp; stringstream ss(s); while (getline(ss, tmp, ',')) ms.push_back(stoi(tmp));
            if (!ms.empty()) { sched.set_timeslices(ms); cout << "qcfg set\n"; } else cout << "Invalid qcfg\n";
        }
        else if (cmd == "sched" && a.size() >= 3 && a[1] == "ops") {
            double v = stod(a[2]); sched.set_ops_per_ms(v); cout << "ops/ms set\n";
        }
#ifdef _WIN32
        else if (cmd == "web" && a.size() >= 2 && a[1] == "start") {
            int port = (a.size() >= 3) ? stoi(a[2]) : 8080; web.start(port); cout << "Web UI on http://localhost:" << port << "\n";
        }
        else if (cmd == "web" && a.size() >= 2 && a[1] == "stop") { web.stop(); cout << "Web UI stopped\n"; }
#else
        else if (cmd == "web") { cout << "Web UI only implemented for Windows in this variant.\n"; }
#endif
        else {
            cout << "Unknown. Try 'help'\n";
        }
    };

#ifdef _WIN32
    atomic<bool> pump_stop{false};
    thread pump([&]{
        while (!pump_stop) {
            string ln;
            if (bus.try_pop(ln)) handle_line(ln);
            else this_thread::sleep_for(chrono::milliseconds(20));
        }
    });
#endif

    string line;
    while (true) {
        cout << "> " << flush;
        if (!getline(cin, line)) break;
        auto args = split(line);
        if (!args.empty() && (args[0] == "exit" || args[0] == "quit")) break;
        handle_line(line);
    }

#ifdef _WIN32
    pump_stop = true; pump.join(); web.stop();
#endif
    cout << "Bye.\n";
    return 0;
}