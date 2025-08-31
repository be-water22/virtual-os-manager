#include "webui.hpp"
#include <sstream>
#include <iostream>

// Forward declarations
class VM;
class Scheduler;

// Check if we can use httplib - only define if not already defined
#if !defined(HTTPLIB_AVAILABLE) && defined(_WIN32) && defined(_WIN32_WINNT) && _WIN32_WINNT >= 0x0A00
#define HTTPLIB_AVAILABLE
#endif

#if !defined(HTTPLIB_AVAILABLE) && !defined(_WIN32)
#define HTTPLIB_AVAILABLE
#endif

#ifdef HTTPLIB_AVAILABLE
#include "../third_party/httplib.h"

class WebUIImpl {
public:
    WebUIImpl(VM* vm, Scheduler* sched, CommandBus* bus) : vm_(vm), sched_(sched), bus_(bus) {}
    ~WebUIImpl() { stop(); }

    bool start(int port = 8080) {
        if (running_) return true;
        running_ = true;
        srv_.set_keep_alive_max_count(1000);
        srv_.Get("/", [&](const httplib::Request&, httplib::Response& res) {
            res.set_content(index_html_, "text/html");
        });
        srv_.Get("/snap", [&](const httplib::Request&, httplib::Response& res) {
            res.set_content(build_snapshot_json(), "application/json");
        });
        srv_.Post("/cmd", [&](const httplib::Request& req, httplib::Response& res) {
            std::string line = req.body;
            if (!line.empty() && bus_) bus_->push(line);
            res.set_content("{\"ok\":true}", "application/json");
        });
        th_ = std::thread([&, port]{
            srv_.listen("0.0.0.0", port);
        });
        return true;
    }

    void stop() {
        if (!running_) return;
        running_ = false;
        srv_.stop();
        if (th_.joinable()) th_.join();
    }

private:
    std::string build_snapshot_json() {
        // Note: This function will be implemented by the main.cpp file
        // We can't call vm_->snapshot() here because VM is only forward-declared
        return "{\"error\":\"not_implemented\"}";
    }

private:
    VM* vm_;
    Scheduler* sched_;
    CommandBus* bus_;
    std::atomic<bool> running_{false};
    httplib::Server srv_;
    std::thread th_;
    const char* index_html_ = R"HTML(
<!doctype html><html><head><meta charset="utf-8"/>
<title>VOMP Pro Dashboard</title>
<style>
body{font-family:system-ui,Segoe UI,Arial;margin:16px}
h1{margin:0 0 8px 0}
#grid{white-space:pre;font-family:Consolas,monospace;background:#111;color:#ddd;padding:8px;border-radius:6px}
.q{display:inline-block;margin-right:16px}
.run{margin:8px 0}
small{color:#666}
input[type=text]{width:420px}
</style></head><body>
<h1>VOMP Pro Dashboard</h1>
<div id="top"></div>
<div class="run" id="run"></div>
<div id="queues"></div>
<h3>Frames</h3>
<div id="grid"></div>
<h3>Processes</h3>
<div id="procs"></div>
<h3>Send command</h3>
<input id="cmd" type="text" placeholder="e.g., proc new A 256 pattern seq ws 32 rate 2"/>
<button onclick="sendCmd()">Send</button> <small>(terminal input still works)</small>
<script>
async function snap(){
  const r = await fetch('/snap'); const j = await r.json();
  document.getElementById('top').innerText =
    `Policy=${j.policy} Mode=${j.mode} | Frames=${j.frames} | IO depth=${j.io_depth} | `
    + `TLB ${j.tlb.sets}x${j.tlb.ways} H/M=${j.tlb.hits}/${j.tlb.misses}\n`
    + `faults=${j.stats.faults} evict=${j.stats.evict} writebacks=${j.stats.writebacks}`;
  let run = `Cores(${j.running.length}) running: `;
  for(let i=0;i<j.running.length;i++){ run += `C${i}=`+(j.running[i]>=0?('PID'+j.running[i]):'idle')+' '; }
  document.getElementById('run').innerText = run;
  let qs = '';
  for(let i=0;i<j.queues.length;i++){
    qs += `<div class="q">[Q${i}: ${j.queues[i].join(',')}]</div>`;
  }
  document.getElementById('queues').innerHTML = qs || '<small>(no queues)</small>';
  document.getElementById('grid').innerText = (j.frows||[]).join('\\n') + "\\n(# used, . free, D dirty, L loading)";
  document.getElementById('procs').innerText = (j.procs||[]).map(p=>`PID=${p.pid} (${p.name}) RSS=${p.rss}`).join('  ');
}
async function sendCmd(){
  const v = document.getElementById('cmd').value.trim();
  if(!v) return;
  await fetch('/cmd',{method:'POST',headers:{'Content-Type':'text/plain'},body:v});
  document.getElementById('cmd').value='';
}
setInterval(snap, 400); snap();
</script>
</body></html>
)HTML";
};

// WebUI wrapper
WebUI::WebUI(VM* vm, Scheduler* sched, CommandBus* bus) {
    impl_ = new WebUIImpl(vm, sched, bus);
}

WebUI::~WebUI() {
    delete impl_;
}

bool WebUI::start(int port) {
    return impl_->start(port);
}

void WebUI::stop() {
    impl_->stop();
}

#else
// Stub implementation when httplib not available
WebUI::WebUI(VM* vm, Scheduler* sched, CommandBus* bus) : impl_(nullptr) {}
WebUI::~WebUI() {}
bool WebUI::start(int port) { 
    std::cout << "Web UI not available on this platform (requires Windows 10 or later)\n";
    return false; 
}
void WebUI::stop() {}
#endif