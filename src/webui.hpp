#pragma once
#include <string>
#include <thread>
#include <atomic>
#include <mutex>
#include <deque>

struct CommandBus {
    std::mutex mu;
    std::deque<std::string> q;
    void push(const std::string& s) { std::lock_guard<std::mutex> lk(mu); q.push_back(s); }
    bool try_pop(std::string& out) { std::lock_guard<std::mutex> lk(mu); if (q.empty()) return false; out = q.front(); q.pop_front(); return true; }
};

class VM;
class Scheduler;
class WebUIImpl;

class WebUI {
public:
    WebUI(VM* vm, Scheduler* sched, CommandBus* bus);
    ~WebUI();
    bool start(int port = 8080);
    void stop();
private:
    WebUIImpl* impl_;
};