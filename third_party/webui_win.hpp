#pragma once
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <thread>
#include <atomic>
#include <mutex>
#include <deque>
#include <string>
#include <sstream>
#include <vector>
#include <iostream>

#pragma comment(lib, "ws2_32.lib")

class VM;        // implemented in main.cpp
class Scheduler; // implemented in main.cpp

// Browser->app command queue
struct CommandBus {
    std::mutex mu;
    std::deque<std::string> q;
    void push(const std::string& s) {
        std::lock_guard<std::mutex> lk(mu);
        q.push_back(s);
    }
    bool try_pop(std::string& out) {
        std::lock_guard<std::mutex> lk(mu);
        if (q.empty()) return false;
        out = q.front();
        q.pop_front();
        return true;
    }
};

class WebUIWin {
public:
    WebUIWin(VM* vm, Scheduler* sched, CommandBus* bus)
        : vm_(vm), sched_(sched), bus_(bus) {}
    ~WebUIWin() { stop(); }

    bool start(int port = 8080) {
        if (running_) return true;
        port_ = port;
        running_ = true;
        th_ = std::thread([this]{ this->loop(); });
        return true;
    }

    void stop() {
        if (!running_) return;
        running_ = false;
        // poke listener to exit accept()
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s != INVALID_SOCKET) {
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons((u_short)port_);
            inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
            connect(s, (sockaddr*)&a, sizeof(a));
            closesocket(s);
        }
        if (th_.joinable()) th_.join();
        if (listen_ != INVALID_SOCKET) { closesocket(listen_); listen_ = INVALID_SOCKET; }
        WSACleanup();
    }

private:
    void loop() {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2,2), &wsa) != 0) {
            std::cerr << "WSAStartup failed\n";
            running_ = false;
            return;
        }
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_ == INVALID_SOCKET) {
            std::cerr << "socket failed\n";
            running_ = false;
            return;
        }
        int opt = 1;
        setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons((u_short)port_);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(listen_, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
            std::cerr << "bind failed (port in use?)\n";
            running_ = false;
            return;
        }
        if (listen(listen_, 16) == SOCKET_ERROR) {
            std::cerr << "listen failed\n";
            running_ = false;
            return;
        }
        while (running_) {
            sockaddr_in caddr{};
            int clen = sizeof(caddr);
            SOCKET cs = accept(listen_, (sockaddr*)&caddr, &clen);
            if (cs == INVALID_SOCKET) continue;
            std::thread(&WebUIWin::handle_client, this, cs).detach();
        }
    }

    void handle_client(SOCKET cs) {
        std::string req;
        if (!read_http(cs, req)) { closesocket(cs); return; }

        // Parse request line
        std::string method, path;
        size_t sp1 = req.find(' ');
        if (sp1 == std::string::npos) { closesocket(cs); return; }
        method = req.substr(0, sp1);
        size_t sp2 = req.find(' ', sp1 + 1);
        if (sp2 == std::string::npos) { closesocket(cs); return; }
        path = req.substr(sp1 + 1, sp2 - sp1 - 1);

        // Parse body if present
        std::string body;
        size_t clpos = req.find("Content-Length:");
        size_t hdr_end = req.find("\r\n\r\n");
        if (hdr_end != std::string::npos) {
            size_t content_len = 0;
            if (clpos != std::string::npos) {
                size_t line_end = req.find("\r\n", clpos);
                std::string val = req.substr(clpos + 15, line_end - (clpos + 15));
                content_len = (size_t)strtoull(val.c_str(), nullptr, 10);
            }
            body = req.substr(hdr_end + 4);
            while (body.size() < content_len) {
                char buf[4096];
                int n = recv(cs, buf, sizeof(buf), 0);
                if (n <= 0) break;
                body.append(buf, buf + n);
            }
        }

        if (method == "GET" && (path == "/" || path == "/index.html")) {
            send_http(cs, "200 OK", "text/html", index_html_);
        } else if (method == "GET" && path == "/snap") {
            send_http(cs, "200 OK", "application/json", build_snapshot_json());
        } else if (method == "POST" && path == "/cmd") {
            if (!body.empty() && bus_) bus_->push(body);
            send_http(cs, "200 OK", "application/json", "{\"ok\":true}");
        } else {
            send_http(cs, "404 Not Found", "text/plain", "not found");
        }
        closesocket(cs);
    }

    static bool read_http(SOCKET s, std::string& out) {
        char buf[4096];
        std::string data;
        for (;;) {
            int n = recv(s, buf, sizeof(buf), 0);
            if (n <= 0) break;
            data.append(buf, buf + n);
            if (data.find("\r\n\r\n") != std::string::npos) { out.swap(data); return true; }
            if (data.size() > (1<<20)) break;
        }
        out.swap(data);
        return !out.empty();
    }

    static bool send_http(SOCKET s, const std::string& status, const std::string& mime, const std::string& body) {
        std::ostringstream o;
        o << "HTTP/1.1 " << status << "\r\n"
          << "Content-Type: " << mime << "\r\n"
          << "Content-Length: " << body.size() << "\r\n"
          << "Connection: close\r\n\r\n" << body;
        std::string msg = o.str();
        size_t sent = 0;
        while (sent < msg.size()) {
            int n = send(s, msg.data() + sent, (int)(msg.size() - sent), 0);
            if (n <= 0) break;
            sent += (size_t)n;
        }
        return sent == msg.size();
    }

    // Implemented in main.cpp
    std::string build_snapshot_json();

private:
    VM* vm_;
    Scheduler* sched_;
    CommandBus* bus_;
    std::atomic<bool> running_{false};
    SOCKET listen_ = INVALID_SOCKET;
    std::thread th_;
    int port_ = 8080;

    // Stable raw string (custom delimiter) to avoid accidental termination
    const std::string index_html_ = R"WEB(<!doctype html><html><head><meta charset="utf-8"/>
<title>VOMP Pro Dashboard</title>
<style>
body{font-family:system-ui,Segoe UI,Arial;margin:16px}
#grid{white-space:pre;font-family:Consolas,monospace;background:#111;color:#ddd;padding:8px;border-radius:6px}
.q{display:inline-block;margin-right:14px}
small{color:#666}
input[type=text]{width:480px}
</style></head><body>
<h2>VOMP Pro Dashboard</h2>
<div id="top"></div>
<div id="run"></div>
<div id="queues"></div>
<h3>Frames</h3><div id="grid"></div>
<h3>Processes</h3><div id="procs"></div>
<h3>Send command</h3>
<input id="cmd" type="text" placeholder="e.g., proc new A 256 pattern seq ws 32 rate 2"/><button onclick="sendCmd()">Send</button>
<script>
async function snap(){
  const r = await fetch('/snap'); const j = await r.json();
  document.getElementById('top').innerText =
    `Policy=${j.policy} Mode=${j.mode} | Frames=${j.frames} | IO depth=${j.io_depth} | ` +
    `TLB ${j.tlb.sets}x${j.tlb.ways} H/M=${j.tlb.hits}/${j.tlb.misses} | faults=${j.stats.faults} evict=${j.stats.evict} writebacks=${j.stats.writebacks}`;
  let run = `Cores(${j.running.length}) running: `;
  for(let i=0;i<j.running.length;i++){ run += `C${i}=`+(j.running[i]>=0?('PID'+j.running[i]):'idle')+' '; }
  document.getElementById('run').innerText = run;
  let qs = '';
  for(let i=0;i<j.queues.length;i++){ qs += `<span class="q">[Q${i}: ${j.queues[i].join(',')}]</span>`; }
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
</script></body></html>)WEB";
};
#endif // _WIN32