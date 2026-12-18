#include "control_server.h"
#include <iostream>
#include <sstream>
#include <thread>
#include <chrono>
#include <algorithm>
#include <cstdio>
#include "relay.h"
#include "system_monitor.h"
#include <vector>
#include <cstdlib>
#include "json.h"

struct ReloadSummary {
    std::vector<std::string> added;
    std::vector<std::string> removed;
    std::vector<std::string> modified;
    bool success = true;
};
#include <mutex>
#include <map>
#include <cctype>
#include <cstring>
// arpa/inet.h is already pulled in transitively via control_server.h →
// relay_platform.h (POSIX: <arpa/inet.h>, Windows: <ws2tcpip.h>).

// GATEKEEPER_VERSION is injected by xmake for the gatekeeper targets; the
// test target compiles control_server.cpp without it, so provide a fallback.
#ifndef GATEKEEPER_VERSION
#define GATEKEEPER_VERSION "unknown"
#endif

// 请求体上限: 防御超大 Content-Length / slow-body DoS (N9)
static const int kMaxRequestBody = 1 << 20;  // 1MB

extern ReloadSummary reloadFromFile();
extern ReloadSummary reloadFromJson(const std::string& json);
extern std::mutex g_relaysMutex;
extern std::vector<std::unique_ptr<PortRelay>> g_relays;

// Helper: trim whitespace from both ends
static std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end-1]))) --end;
    return s.substr(start, end-start);
}

// URL 解码（%XX）与查询串参数提取（供等待页专用 /__set_refresh 路由使用）
static std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int h = hexVal(s[i+1]), l = hexVal(s[i+2]);
            if (h >= 0 && l >= 0) { out.push_back(static_cast<char>((h << 4) | l)); i += 2; continue; }
        }
        out.push_back(s[i]);
    }
    return out;
}
static std::string queryValue(const std::string& path, const std::string& key) {
    size_t q = path.find('?');
    if (q == std::string::npos) return "";
    size_t pos = q + 1;
    while (pos <= path.size()) {
        size_t amp = path.find('&', pos);
        std::string kv = path.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        size_t eq = kv.find('=');
        std::string k = (eq == std::string::npos) ? kv : kv.substr(0, eq);
        if (k == key) return urlDecode((eq == std::string::npos) ? std::string() : kv.substr(eq + 1));
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return "";
}
// Simple address parser (host:port) – same logic as relay.cpp
static bool parseSockaddr(const std::string& addr, sockaddr_in& out) {
    auto pos = addr.find(':');
    if (pos == std::string::npos) return false;
    std::string host = addr.substr(0, pos);
    int port = 0;
    try {
        port = std::stoi(addr.substr(pos+1));
    } catch (...) { return false; }
    if (port <= 0 || port > 65535) return false;
    std::memset(&out, 0, sizeof(out));
    out.sin_family = AF_INET;
    out.sin_port = htons(port);
    if (host.empty() || host == "0.0.0.0") out.sin_addr.s_addr = INADDR_ANY;
    else if (host == "localhost" || host == "127.0.0.1") out.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    else platform::inet_pton_wrap(AF_INET, host.c_str(), &out.sin_addr);
    return true;
}

ControlServer::ControlServer(const ControlConfig& cfg) : config_(cfg) {}

void ControlServer::start() {
    if (!isEnabled()) return;
    platform::createThread(thread_, [] (void* arg) -> void* {
        static_cast<ControlServer*>(arg)->serverLoop();
        return nullptr;
    }, this, 256); // small stack is fine for control server
}

ControlServer::~ControlServer() { stop(); }

void ControlServer::stop() {
    if (stop_.exchange(true)) return;
    int fd = listenFd_.load();
    if (fd >= 0) platform::close_fd(fd);
    if (platform::threadValid(thread_)) platform::joinThread(thread_);
    // 回收流式输出线程:它们引用本对象并检查 stop_,listener 关闭后
    // 客户端连接断裂,流线程的 write 会立即失败退出,join 不会长期阻塞
    std::vector<PlatformThread> streams;
    {
        std::lock_guard<std::mutex> lk(streamThreadsMtx_);
        streams.swap(streamThreads_);
    }
    for (auto& t : streams)
        if (platform::threadValid(t)) platform::joinThread(t);
}

void ControlServer::serverLoop() {
    // create listener
    sockaddr_in sa;
    if (!parseSockaddr(config_.listen, sa)) {
        std::cerr << "[ControlServer] invalid listen address: " << config_.listen << std::endl;
        return;
    }
    int fd = platform::socket_ai(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { std::cerr << "[ControlServer] socket error: " << platform::last_error_str() << std::endl; return; }
    int opt = 1;
    platform::set_sockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    if (platform::bind_fd(fd, (struct sockaddr*)&sa, sizeof(sa)) < 0) { platform::close_fd(fd); return; }
    if (platform::listen_fd(fd, 128) < 0) { platform::close_fd(fd); return; }
    // Non-blocking listener so accept() returns immediately when no connection
    if (platform::set_nonblock(fd, 1) < 0) { platform::close_fd(fd); return; }
    listenFd_.store(fd);
    while (!stop_.load()) {
        sockaddr_in cli; int len = sizeof(cli);
        int client = platform::accept_fd(listenFd_.load(), (struct sockaddr*)&cli, &len);
        if (client < 0) {
            if (stop_.load()) break;
            // 非阻塞监听口:无连接时 accept 返回 EAGAIN,休眠再试,避免空转烧 CPU
            if (platform::last_error() == EAGAIN || platform::last_error() == EWOULDBLOCK) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            continue;
        }
        try {
            // Get client IP for rate limiting
            char clientIp[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &cli.sin_addr, clientIp, sizeof(clientIp));

            // Per-IP sliding-window rate limiter
            if (!rateLimiter_.allow(clientIp)) {
                sendError(client, 429, "Too Many Requests");
                platform::close_fd(client);
                continue;
            }
            // Set recv timeout so slow/idle clients don't hold the connection
            platform::set_recv_timeout(client, 15);

            bool closeClient = handleRequest(client);
            if (closeClient) platform::close_fd(client);
            else client = -1;  // ownership handed to streaming thread
        } catch (const std::exception& e) {
            std::cerr << "[ControlServer] 异常: " << e.what() << std::endl;
            sendError(client, 400, "Bad Request");
            if (client >= 0) platform::close_fd(client);
        } catch (...) {
            std::cerr << "[ControlServer] 未知异常" << std::endl;
            sendError(client, 400, "Bad Request");
            if (client >= 0) platform::close_fd(client);
        }
    }
    // cleanup
    int lfd = listenFd_.exchange(-1);
}
bool ControlServer::parseHttpRequest(int fd, HttpRequest& req) {
    // read up to 8KB
    char buf[4096];
    std::string data;
    while (true) {
        ssize_t n = platform::read_fd(fd, buf, sizeof(buf));
        if (n <= 0) break;
        data.append(buf, static_cast<size_t>(n));
        if (data.find("\r\n\r\n") != std::string::npos) break;
        if (data.size() > 8192) break; // safety
    }
    // split header/body
    size_t pos = data.find("\r\n\r\n");
    std::string header = (pos == std::string::npos) ? data : data.substr(0, pos);
    std::string body = (pos == std::string::npos) ? "" : data.substr(pos+4);
    std::istringstream hs(header);
    std::string line;
    if (!std::getline(hs, line)) return false;
    // request line e.g. "GET /path HTTP/1.1"
    std::istringstream rl(line);
    rl >> req.method >> req.path; // ignore version
    // headers
    while (std::getline(hs, line)) {
        if (line.empty() || line == "\r") break;
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string name = trim(line.substr(0, colon));
        std::string value = trim(line.substr(colon+1));
        // lower-case header name for lookup
        std::transform(name.begin(), name.end(), name.begin(), ::tolower);
        req.headers[name] = value;
    }
    // handle Content-Length if present and body incomplete
    auto it = req.headers.find("content-length");
    if (it != req.headers.end()) {
        int cl = 0;
        try {
            cl = std::stoi(it->second);   // 畸形值(非数字/溢出) → 400, 不再让异常上抛
        } catch (...) {
            return false;
        }
        if (cl < 0) return false;
        if (cl > kMaxRequestBody) return false;   // 拒绝超大 body (N9)
        while ((int)body.size() < cl) {
            ssize_t n = platform::read_fd(fd, buf, sizeof(buf));
            if (n <= 0) break;
            body.append(buf, static_cast<size_t>(n));
        }
    }
    req.body = body;
    return true;
}

bool ControlServer::checkAuth(const HttpRequest& req) {
    if (config_.auth.type != "token") return true; // no auth needed
    auto it = req.headers.find("x-auth-token");
    if (it == req.headers.end()) return false;
    return it->second == config_.auth.token;
}

bool ControlServer::handleRequest(int clientFd) {
    HttpRequest req;
    if (!parseHttpRequest(clientFd, req)) {
        sendError(clientFd, 400, "Bad Request");
        return true;
    }
    // 等待页专用路由：使用独立能力令牌 g_refreshToken 自鉴权，
    // 不经过管理 token/PIN 校验（该令牌只授权调整 refresh_seconds）。
    if (req.method == "GET" && (req.path == "/__set_refresh" || req.path.rfind("/__set_refresh?", 0) == 0)) {
        handleRefresh(clientFd, req);
        return true;
    }
    if (!checkAuth(req)) {
        sendError(clientFd, 401, "Unauthorized");
        return true;
    }
    // route dispatch
    if (req.method == "GET" && req.path == "/health") {
        handleHealth(clientFd, req);
        return true;
    } else if (req.method == "GET" && req.path == "/version") {
        handleVersion(clientFd, req);
        return true;
    } else if (req.method == "GET" && req.path == "/status") {
        handleStatus(clientFd, req);
        return true;
    } else if (req.method == "GET" && req.path == "/sysinfo") {
        handleSysInfo(clientFd, req);
        return true;
    } else if (req.method == "GET" && (req.path == "/procs" || req.path.rfind("/procs?", 0) == 0)) {
        handleProcs(clientFd, req);
        return true;
    } else if (req.method == "POST" && req.path == "/reload") {
        handleReload(clientFd, req);
        return true;
    } else if (req.method == "POST" && req.path == "/run") {
        return handleRun(clientFd, req);
    } else if (req.method == "POST" && req.path == "/port/stop") {
        handlePortStop(clientFd, req);
        return true;
    } else if (req.method == "POST" && req.path == "/program/stop") {
        handleProgramStop(clientFd, req);
        return true;
    } else {
        sendError(clientFd, 404, "Not Found");
        return true;
    }
}

// ── 停止后端：POST /port/stop、POST /program/stop ──────────────────────
// /port/stop    body: {"listen": ":20128"}
// /program/stop body: {"name": "9router"}
// 锁内移出目标 relay → 立即响应 → 后台线程执行 evict()（优雅停止后端并
// 重新武装监听线程，下次客户端连接按需重启）。避免 stop_command/SIGTERM
// 宽限阻塞控制端口（最长数十秒）。完成后再放回 g_relays；若期间热加载已
// 创建同地址实例则丢弃旧实例（与 system_monitor 驱逐路径一致）。
static void evictRelayInBackground(std::unique_ptr<PortRelay> victim) {
    victim->evict();
    std::lock_guard<std::mutex> lock(g_relaysMutex);
    for (auto& r : g_relays) {
        if (r->listenAddr() == victim->listenAddr()) {
            std::cout << "[ControlServer] 停止期间 [" << victim->name()
                      << "] 已被热加载替换，丢弃旧实例" << std::endl;
            victim->stop();
            return;
        }
    }
    g_relays.push_back(std::move(victim));
}

void ControlServer::handlePortStop(int fd, const HttpRequest& req) {
    JsonValue body = parse_json(req.body);
    if (!body.is_obj()) { sendError(fd, 400, "invalid JSON body"); return; }
    const JsonValue* lv = body.get("listen");
    std::string listen = lv ? lv->as_str() : "";
    if (listen.empty()) { sendError(fd, 400, "missing 'listen'"); return; }

    std::unique_ptr<PortRelay> victim;
    {
        std::lock_guard<std::mutex> lock(g_relaysMutex);
        for (auto it = g_relays.begin(); it != g_relays.end(); ++it) {
            if ((*it)->listenAddr() == listen) {
                victim = std::move(*it);
                g_relays.erase(it);
                break;
            }
        }
    }
    if (!victim) { sendError(fd, 404, "relay not found"); return; }

    std::string name = victim->name();
    std::cout << "[ControlServer] /port/stop listen=" << listen << " (" << name << ")" << std::endl;
    std::string resp = "{\"status\":\"stopping\",\"listen\":\"" + jsonEscape(listen)
                     + "\",\"name\":\"" + jsonEscape(name) + "\"}";
    sendResponse(fd, 200, "application/json", resp);
    std::thread(evictRelayInBackground, std::move(victim)).detach();
}

void ControlServer::handleProgramStop(int fd, const HttpRequest& req) {
    JsonValue body = parse_json(req.body);
    if (!body.is_obj()) { sendError(fd, 400, "invalid JSON body"); return; }
    const JsonValue* nv = body.get("name");
    std::string name = nv ? nv->as_str() : "";
    if (name.empty()) { sendError(fd, 400, "missing 'name'"); return; }

    std::unique_ptr<PortRelay> victim;
    std::string matchesJson;
    {
        std::lock_guard<std::mutex> lock(g_relaysMutex);
        std::vector<size_t> idxs;
        for (size_t i = 0; i < g_relays.size(); ++i) {
            if (g_relays[i]->name() == name) idxs.push_back(i);
        }
        if (idxs.size() == 1) {
            victim = std::move(g_relays[idxs[0]]);
            g_relays.erase(g_relays.begin() + (long)idxs[0]);
        } else if (idxs.size() > 1) {
            matchesJson = "[";
            for (size_t k = 0; k < idxs.size(); ++k) {
                if (k) matchesJson += ",";
                matchesJson += "{\"name\":\"" + jsonEscape(g_relays[idxs[k]]->name())
                             + "\",\"listen\":\"" + jsonEscape(g_relays[idxs[k]]->listenAddr()) + "\"}";
            }
            matchesJson += "]";
        }
    }
    if (!victim) {
        if (!matchesJson.empty()) {
            sendResponse(fd, 409, "application/json",
                         "{\"error\":\"ambiguous program name\",\"matches\":" + matchesJson + "}");
        } else {
            sendError(fd, 404, "relay not found");
        }
        return;
    }

    std::string listen = victim->listenAddr();
    std::cout << "[ControlServer] /program/stop name=" << name << " listen=" << listen << std::endl;
    std::string resp = "{\"status\":\"stopping\",\"name\":\"" + jsonEscape(name)
                     + "\",\"listen\":\"" + jsonEscape(listen) + "\"}";
    sendResponse(fd, 200, "application/json", resp);
    std::thread(evictRelayInBackground, std::move(victim)).detach();
}

void ControlServer::sendResponse(int fd, int status, const std::string& contentType, const std::string& body) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << " OK\r\n"
        << "Content-Type: " << contentType << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n"
        << "\r\n"
        << body;
    std::string resp = oss.str();
    platform::write_fd(fd, resp.data(), resp.size());
}


void ControlServer::handleVersion(int fd, const HttpRequest&) {
    sendResponse(fd, 200, "application/json", "{\"version\":\"" GATEKEEPER_VERSION "\"}");
}
// 等待页专用：GET /__set_refresh?name=&listen=&secs=&token=
// 独立能力令牌自鉴权 → 找到 relay → setRefreshSeconds（更新内存 + 持久化配置）。
// 响应带 CORS 头，供等待页（本端口已移交后端时）跨端口 fetch 读取。
void ControlServer::handleRefresh(int fd, const HttpRequest& req) {
    std::string token = queryValue(req.path, "token");
    if (g_refreshToken.empty() || token.empty() || token != g_refreshToken) {
        sendCorsJson(fd, 401, "{\"error\":\"Unauthorized\"}");
        return;
    }
    std::string secsStr = queryValue(req.path, "secs");
    char* endp = nullptr;
    long v = std::strtol(secsStr.c_str(), &endp, 10);
    if (endp == secsStr.c_str() || *endp != '\0') {
        sendCorsJson(fd, 400, "{\"error\":\"invalid secs\"}");
        return;
    }
    if (v > 3600) v = 3600;
    if (v < -3600) v = -3600;
    int secs = static_cast<int>(v);

    std::string listen = queryValue(req.path, "listen");
    std::string name = queryValue(req.path, "name");
    PortRelay* relay = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_relaysMutex);
        if (!listen.empty()) {
            for (auto& r : g_relays)
                if (r->listenAddr() == listen) { relay = r.get(); break; }
        }
        if (!relay && !name.empty()) {
            for (auto& r : g_relays)
                if (r->name() == name) { relay = r.get(); break; }
        }
    }
    if (!relay) {
        sendCorsJson(fd, 404, "{\"error\":\"relay not found\"}");
        return;
    }
    bool ok = relay->setRefreshSeconds(secs);
    std::string body = ok
        ? "{\"ok\":true,\"refresh_seconds\":" + std::to_string(secs) + "}"
        : "{\"ok\":false,\"error\":\"persist failed\"}";
    sendCorsJson(fd, 200, body);
}
void ControlServer::sendCorsJson(int fd, int status, const std::string& body) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << " OK\r\n"
        << "Content-Type: application/json; charset=utf-8\r\n"
        << "Access-Control-Allow-Origin: *\r\n"
        << "Cache-Control: no-store\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n"
        << "\r\n"
        << body;
    std::string resp = oss.str();
    platform::write_fd(fd, resp.data(), resp.size());
}
void ControlServer::sendError(int fd, int status, const std::string& message) {
    std::string body = "{\"error\":\"" + message + "\"}";
    sendResponse(fd, status, "application/json", body);
}

void ControlServer::handleHealth(int fd, const HttpRequest&) {
    sendResponse(fd, 200, "application/json", "{\"status\":\"ok\"}");
}

void ControlServer::handleStatus(int fd, const HttpRequest&) {
    std::string body = "{\"ports\":[";
    bool first = true;
    {
        std::lock_guard<std::mutex> lock(g_relaysMutex);
        for (auto& r : g_relays) {
            if (!first) body += ",";
            first = false;
            body += "{\"name\":\"" + jsonEscape(r->name()) + "\",\"listen\":\"" + jsonEscape(r->listenAddr()) + "\",\"running\":" + (r->isBackendRunning() ? "true" : "false") + "}";
        }
    }
    body += "]}";
    sendResponse(fd, 200, "application/json", body);
}

// GET /sysinfo — 系统资源监控快照（采样器未启用时返回 enabled:false）
void ControlServer::handleSysInfo(int fd, const HttpRequest&) {
    if (!g_sysMon || !g_sysMon->enabled()) {
        sendResponse(fd, 200, "application/json", "{\"enabled\":false}");
        return;
    }
    auto f = [](double v) {
        char buf[24];
        std::snprintf(buf, sizeof buf, "%.2f", v);
        return std::string(buf);
    };
    std::ostringstream os;
    os << "{\"enabled\":true"
       << ",\"cpu_percent\":";
    double cpu = g_sysMon->cpuPercent.load();
    if (cpu < 0) os << "null"; else os << f(cpu);
    os << ",\"memory\":{\"total\":" << g_sysMon->memTotal.load()
       << ",\"available\":" << g_sysMon->memAvailable.load()
       << ",\"used\":" << g_sysMon->memUsed.load()
       << ",\"percent\":" << f(g_sysMon->memPercent.load()) << "}";
    double sp = g_sysMon->swapPercent.load();
    if (sp < 0) {
        os << ",\"swap\":null";
    } else {
        os << ",\"swap\":{\"total\":" << g_sysMon->swapTotal.load()
           << ",\"used\":" << g_sysMon->swapUsed.load()
           << ",\"percent\":" << f(sp) << "}";
    }
    os << ",\"mode\":\"" << (g_sysMon->inFastMode() ? "fast" : "normal") << "\""
       << ",\"emergency\":" << (g_sysMon->inEmergency() ? "true" : "false")
       << "}";
    sendResponse(fd, 200, "application/json", os.str());
}

// GET /procs?limit=N — 按 RSS 降序返回前 N 个进程（过滤自身），默认 10，上限 100
void ControlServer::handleProcs(int fd, const HttpRequest& req) {
    if (!g_sysMon || !g_sysMon->enabled()) {
        sendResponse(fd, 200, "application/json", "{\"enabled\":false}");
        return;
    }
    int limit = 10;
    auto q = req.path.find('?');
    if (q != std::string::npos) {
        std::string qs = req.path.substr(q + 1);
        auto eq = qs.find('=');
        if (eq != std::string::npos && qs.substr(0, eq) == "limit") {
            try { limit = std::stoi(qs.substr(eq + 1)); } catch (...) {}
        }
    }
    if (limit < 1) limit = 1;
    if (limit > 100) limit = 100;
    auto list = readProcessList();
    std::sort(list.begin(), list.end(), [](const ProcMemInfo& a, const ProcMemInfo& b) {
        return a.rss > b.rss;
    });
    if ((int)list.size() > limit) list.resize(limit);
    std::ostringstream os;
    os << "{\"procs\":[";
    for (size_t i = 0; i < list.size(); ++i) {
        if (i) os << ",";
        os << "{\"pid\":" << list[i].pid
           << ",\"name\":\"" << jsonEscape(list[i].name) << "\""
           << ",\"rss\":" << list[i].rss
           << ",\"vms\":" << list[i].vms << "}";
    }
    os << "]}";
    sendResponse(fd, 200, "application/json", os.str());
}

void ControlServer::handleReload(int fd, const HttpRequest&) {
    auto result = reloadFromFile();
    if (result.success) {
        std::string body = "{\"result\":\"reload completed\",\"added\":" + std::to_string(result.added.size()) + ",\"removed\":" + std::to_string(result.removed.size()) + ",\"modified\":" + std::to_string(result.modified.size()) + "}";
        sendResponse(fd, 200, "application/json", body);
    } else {
        sendError(fd, 400, "Reload failed");
    }
}

void ControlServer::handleConfig(int fd, const HttpRequest& req) {
    auto result = reloadFromJson(req.body);
    if (result.success) {
        std::string body = "{\"result\":\"config accepted\",\"added\":" + std::to_string(result.added.size()) + ",\"removed\":" + std::to_string(result.removed.size()) + ",\"modified\":" + std::to_string(result.modified.size()) + "}";
        sendResponse(fd, 200, "application/json", body);
    } else {
        sendError(fd, 400, "Invalid config");
    }
}


// ── Command execution: POST /run ───────────────────────────────────────
// Body: {"name":"preset-name"}           // whitelist hit (token only)
//    or {"command":"...","pin":"..."}    // ad-hoc (token + PIN second factor)
//    or {"name":"preset-name","stream":true}  // streaming output
// Sync response: {"exit_code":N,"stdout":"...","truncated":bool}
// Stream response: HTTP chunked text/plain, [exit=N] terminator

static const int kRunSyncTimeoutMs   = 10000;  // 10s hard ceiling
static const int kRunStreamTimeoutMs = 30000;  // 30s for tail -f style
static const int kRunMaxOutput       = 65536;  // 64KB cap for sync capture

std::string ControlServer::jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else out += c;
        }
    }
    return out;
}

bool ControlServer::verifyPin(const std::string& pin) {
    // Constant-time compare to avoid timing side-channels
    const std::string& expected = config_.pin;
    if (expected.empty()) return false; // PIN not configured → ad-hoc disabled
    if (pin.empty()) return false;
    size_t n = std::max(pin.size(), expected.size());
    volatile bool ok = true;
    volatile char diff = 0;
    for (size_t i = 0; i < n; i++) {
        char a = i < pin.size() ? pin[i] : 0;
        char b = i < expected.size() ? expected[i] : 0;
        diff |= static_cast<char>(a ^ b);
    }
    ok = (diff == 0) && (pin.size() == expected.size());
    return ok;
}

ControlServer::RunResolution ControlServer::resolveRun(const HttpRequest& req) {
    RunResolution r;
    JsonValue body = parse_json(req.body);
    if (!body.is_obj()) {
        r.httpStatus = 400; r.errMsg = "invalid JSON body";
        return r;
    }
    std::string name = body.get("name") ? body.get("name")->as_str() : "";
    std::string cmd  = body.get("command") ? body.get("command")->as_str() : "";
    bool wantStream = body.get("stream") ? body.get("stream")->as_bool() : false;

    if (!name.empty()) {
        // Whitelist lookup by name
        for (auto& c : config_.commands) {
            if (c.name == name) {
                r.command = c.command;
                r.isPreset = true;
                // Presets may opt into streaming; ad-hoc PIN path cannot be a preset
                if (wantStream) r.command = "\x01STREAM\x01" + c.command;
                return r;
            }
        }
        r.httpStatus = 404; r.errMsg = "unknown command name: " + name;
        return r;
    }
    if (cmd.empty()) {
        r.httpStatus = 400; r.errMsg = "missing 'name' or 'command'";
        return r;
    }
    // Ad-hoc path: requires PIN — 除非系统处于应急态且命令命中应急免密名单
    std::string pin = body.get("pin") ? body.get("pin")->as_str() : "";
    if (!verifyPin(pin)) {
        if (sysMonEmergencyPinBypass(cmd)) {
            /* 应急免密放行（swap 超阈值 + 命令首词命中 emergency_commands） */
        } else {
            r.httpStatus = 401; r.errMsg = "PIN required or incorrect";
            return r;
        }
    }
    r.command = wantStream ? ("\x01STREAM\x01" + cmd) : cmd;
    return r;
}

bool ControlServer::handleRun(int fd, const HttpRequest& req) {
    RunResolution r = resolveRun(req);
    if (r.httpStatus != 0) {
        sendError(fd, r.httpStatus, r.errMsg);
        return true;  // caller closes fd
    }
    std::string cmd = r.command;
    bool wantStream = false;
    if (cmd.size() > 8 && cmd.compare(0, 8, "\x01STREAM\x01") == 0) {
        wantStream = true;
        cmd.erase(0, 8);
    }
    std::cout << "[ControlServer] /run " << (wantStream ? "stream" : "sync")
              << " " << (r.isPreset ? "preset" : "adhoc")
              << " exec: " << cmd << std::endl;
    if (wantStream) return !runStream(fd, cmd);  // runStream=true → thread owns fd
    runSync(fd, cmd);
    return true;  // caller closes fd
}

void ControlServer::runSync(int fd, const std::string& command) {
    std::string output;
    int exitCode = platform::runShellCommand(command, kRunSyncTimeoutMs, kRunMaxOutput, output);
    bool truncated = (int)output.size() >= kRunMaxOutput;
    std::string body = "{\"exit_code\":" + std::to_string(exitCode)
                      + ",\"stdout\":\"" + jsonEscape(output) + "\""
                      + ",\"truncated\":" + (truncated ? "true" : "false")
                      + "}";
    sendResponse(fd, 200, "application/json", body);
}

bool ControlServer::runStream(int fd, const std::string& command) {
    // Send chunked-transfer-encoding response header
    std::string header = "HTTP/1.1 200 OK\r\n"
                         "Content-Type: text/plain; charset=utf-8\r\n"
                         "Transfer-Encoding: chunked\r\n"
                         "Connection: close\r\n"
                         "\r\n";
    if (platform::write_fd(fd, header.data(), header.size()) <= 0)
        return false;  // connection dead; caller closes fd

    // Run the streaming shell command on a per-request thread.
    // The thread owns the fd from here on and closes it when done.
    struct StreamArg { ControlServer* self; int fd; std::string command; };
    StreamArg* arg = new StreamArg{this, fd, command};
    PlatformThread th;
    platform::createThread(th, [](void* a) -> void* {
        StreamArg* sa = static_cast<StreamArg*>(a);
        int ec = platform::runShellStream(sa->command, sa->fd, kRunStreamTimeoutMs, sa->self->stop_);
        // Terminator chunk: [exit=N] or [timeout]
        std::string term = (ec == -2) ? "[timeout]\r\n" : ("[exit=" + std::to_string(ec) + "]\r\n");
        std::string lenHex;
        size_t L = term.size();
        const char* hexc = "0123456789abcdef";
        for (size_t i = L;;) { lenHex += hexc[i & 0xf]; if (!(i >>= 4)) break; }
        std::reverse(lenHex.begin(), lenHex.end());
        std::string frame = lenHex + "\r\n" + term + "\r\n0\r\n\r\n";
        platform::write_fd(sa->fd, frame.data(), frame.size());
        platform::close_fd(sa->fd);
        delete sa;
        return nullptr;
    }, arg, 512);
    std::lock_guard<std::mutex> lk(streamThreadsMtx_);
    streamThreads_.push_back(std::move(th));
    return true;  // thread owns the fd
}
