#include "doctest.h"
#include "control_server.h"
#include <sstream>
#include <iostream>
#include <cstring>
#include <thread>
#include <chrono>
#include "relay.h"
// 测试注册 relay 用（定义于 test_stubs.cpp）
extern std::mutex g_relaysMutex;
extern std::vector<std::unique_ptr<PortRelay>> g_relays;
#include "relay_platform.h"

static int httpRequestPath(int fd, uint16_t port, const char* path) {
    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (platform::connect_fd(fd, &addr, sizeof(addr)) < 0) {
        platform::close_fd(fd);
        return -1;
    }
    platform::set_recv_timeout(fd, 3);

    std::string req = std::string("GET ") + path + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ssize_t wn = platform::write_fd(fd, req.c_str(), req.size());
    if (wn <= 0) { platform::close_fd(fd); return -1; }

    char buf[4096];
    ssize_t n = platform::read_fd(fd, buf, sizeof(buf));
    platform::close_fd(fd);
    if (n <= 0) return -1;

    std::string resp(buf, static_cast<size_t>(n));
    if (resp.find("HTTP/1.1 200") != std::string::npos) return 200;
    if (resp.find("HTTP/1.1 429") != std::string::npos) return 429;
    return -1;
}

static int httpRequest(int fd, uint16_t port) {
    return httpRequestPath(fd, port, "/health");
}

TEST_CASE("ControlServer - rate limiter blocks after maxConnections") {
    ControlConfig cfg;
    cfg.listen = ":19997";
    cfg.auth.type = "none";  // explicit no-auth for rate-limit testing
    ControlServer server(cfg);
    server.setRateLimit(2, 60);
    server.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    int r0 = -1;
    {
        int fd = platform::socket_ai(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) r0 = httpRequest(fd, 19997);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    int r1 = -1;
    {
        int fd = platform::socket_ai(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) r1 = httpRequest(fd, 19997);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    int r2 = -1;
    {
        int fd = platform::socket_ai(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) r2 = httpRequest(fd, 19997);
    }

    server.stop();

    CHECK(r0 == 200);
    CHECK(r1 == 200);
    CHECK(r2 == 429);
}

TEST_CASE("ControlServer - rate limiter window expiry") {
    ControlConfig cfg;
    cfg.listen = ":19996";
    cfg.auth.type = "none";  // explicit no-auth for rate-limit testing
    ControlServer server(cfg);
    server.setRateLimit(2, 1);
    server.start();

    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    // 2 allowed
    int a = -1;
    {
        int fd = platform::socket_ai(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) a = httpRequest(fd, 19996);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    int b = -1;
    {
        int fd = platform::socket_ai(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) b = httpRequest(fd, 19996);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    int c = -1;
    {
        int fd = platform::socket_ai(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) c = httpRequest(fd, 19996);
    }
    CHECK(c == 429);

    // Wait for window
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));

    int d = -1;
    {
        int fd = platform::socket_ai(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) d = httpRequest(fd, 19996);
    }
    CHECK(d == 200);

    server.stop();
}

TEST_CASE("ControlServer - /version returns version JSON") {
    ControlConfig cfg;
    cfg.listen = ":19995";
    cfg.auth.type = "none";
    ControlServer server(cfg);
    server.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    std::string body;
    {
        int fd = platform::socket_ai(AF_INET, SOCK_STREAM, 0);
        REQUIRE(fd >= 0);
        sockaddr_in addr;
        std::memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(19995);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(platform::connect_fd(fd, &addr, sizeof(addr)) >= 0);
        platform::set_recv_timeout(fd, 3);
        const char* req = "GET /version HTTP/1.1\r\nHost: localhost\r\n\r\n";
        platform::write_fd(fd, req, strlen(req));
        char buf[4096];
        ssize_t n = platform::read_fd(fd, buf, sizeof(buf));
        platform::close_fd(fd);
        REQUIRE(n > 0);
        body = std::string(buf, static_cast<size_t>(n));
    }

    // HTTP 200 + version JSON with a non-empty version value.
    // The test target compiles without GATEKEEPER_VERSION, so the value is
    // "unknown"; the real gatekeeper target injects the actual version.
    CHECK(body.find("HTTP/1.1 200") != std::string::npos);
    CHECK(body.find("\"version\":\"") != std::string::npos);
    std::string val = body.substr(body.find("\"version\":\"") + 11);
    val = val.substr(0, val.find('"'));
    CHECK(!val.empty());

    server.stop();
}
static std::string rawHttpRequest(uint16_t port, const char* path) {
    int fd = platform::socket_ai(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return "";
    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (platform::connect_fd(fd, &addr, sizeof(addr)) < 0) {
        platform::close_fd(fd);
        return "";
    }
    platform::set_recv_timeout(fd, 3);
    std::string req = std::string("GET ") + path + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
    platform::write_fd(fd, req.c_str(), req.size());
    char buf[4096];
    ssize_t n = platform::read_fd(fd, buf, sizeof(buf));
    platform::close_fd(fd);
    if (n <= 0) return "";
    return std::string(buf, static_cast<size_t>(n));
}

TEST_CASE("ControlServer - /__set_refresh 专用令牌与路由") {
    g_refreshToken = "0123456789abcdef0123456789abcdef";
    {
        PortConfig pcfg;
        pcfg.name = "rtsvc";
        pcfg.listenAddr = ":19333";
        pcfg.command = "";
        g_relays.push_back(std::unique_ptr<PortRelay>(new PortRelay(pcfg)));
    }
    {
        ControlConfig cfg;
        cfg.listen = ":19994";
        cfg.auth.type = "token";
        cfg.auth.token = "admin-secret";
        ControlServer server(cfg);
        server.start();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));

        std::string r;
        // 1) 无令牌 / 错误令牌 → 401 + CORS 头（管理 token 不能替代专用令牌）
        r = rawHttpRequest(19994, "/__set_refresh?name=rtsvc&secs=5&token=wrong-token");
        CHECK(r.find("HTTP/1.1 401") != std::string::npos);
        CHECK(r.find("Access-Control-Allow-Origin: *") != std::string::npos);
        r = rawHttpRequest(19994, "/__set_refresh?name=rtsvc&secs=5&token=admin-secret");
        CHECK(r.find("HTTP/1.1 401") != std::string::npos);

        // 2) 正确专用令牌、未知 relay → 404
        r = rawHttpRequest(19994, "/__set_refresh?name=nope&secs=5&token=0123456789abcdef0123456789abcdef");
        CHECK(r.find("HTTP/1.1 404") != std::string::npos);
        CHECK(r.find("relay not found") != std::string::npos);

        // 3) 正确专用令牌、非法 secs → 400
        r = rawHttpRequest(19994, "/__set_refresh?name=rtsvc&secs=abc&token=0123456789abcdef0123456789abcdef");
        CHECK(r.find("HTTP/1.1 400") != std::string::npos);

        // 4) 正确令牌 + 有效 relay → 200 JSON；stub persist 返回 false → persist failed
        r = rawHttpRequest(19994, "/__set_refresh?name=rtsvc&secs=5&token=0123456789abcdef0123456789abcdef");
        CHECK(r.find("HTTP/1.1 200") != std::string::npos);
        CHECK(r.find("Access-Control-Allow-Origin: *") != std::string::npos);
        CHECK(r.find("{\"ok\":false,\"error\":\"persist failed\"}") != std::string::npos);

        // 5) 按 listen 匹配同样生效
        r = rawHttpRequest(19994, "/__set_refresh?listen=%3A19333&secs=0&token=0123456789abcdef0123456789abcdef");
        CHECK(r.find("HTTP/1.1 200") != std::string::npos);

        // 6) 健康路由仍走管理 token 校验，不受影响
        r = rawHttpRequest(19994, "/health");
        CHECK(r.find("HTTP/1.1 401") != std::string::npos);

        server.stop();
    }
    g_refreshToken.clear();
    g_relays.clear();
}

// ── N9 回归: 畸形/超大 Content-Length 被拒绝, 不抛异常、不慢连灌 body。
TEST_CASE("ControlServer - malformed and oversized Content-Length rejected") {
    ControlConfig cfg;
    cfg.listen = ":19993";
    cfg.auth.type = "none";
    ControlServer server(cfg);
    server.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    auto sendRaw = [&](const std::string& req) -> std::string {
        int fd = platform::socket_ai(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return "";
        sockaddr_in addr;
        std::memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(19993);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (platform::connect_fd(fd, &addr, sizeof(addr)) < 0) { platform::close_fd(fd); return ""; }
        platform::set_recv_timeout(fd, 3);
        platform::write_fd(fd, req.data(), req.size());
        char buf[4096];
        ssize_t n = platform::read_fd(fd, buf, sizeof(buf));
        platform::close_fd(fd);
        return n > 0 ? std::string(buf, static_cast<size_t>(n)) : "";
    };

    // 1) 非数字 Content-Length → 旧实现 std::stoi 抛异常; 现在返回 400
    std::string r1 = sendRaw(
        "POST /run HTTP/1.1\r\nHost: localhost\r\nContent-Length: abc\r\n\r\n{}");
    CHECK(r1.find("HTTP/1.1 400") != std::string::npos);

    // 2) 超大 Content-Length (>1MB) → 立即拒绝, 不等 body
    std::string r2 = sendRaw(
        "POST /run HTTP/1.1\r\nHost: localhost\r\nContent-Length: 99999999\r\n\r\n{}");
    CHECK(r2.find("HTTP/1.1 400") != std::string::npos);

    // 3) 负值 Content-Length → 拒绝
    std::string r3 = sendRaw(
        "POST /run HTTP/1.1\r\nHost: localhost\r\nContent-Length: -5\r\n\r\n{}");
    CHECK(r3.find("HTTP/1.1 400") != std::string::npos);

    // 4) 正常小 body 正常解析并进入路由(未知命令名 → 404, 而非 CL 拒绝的 400)
    std::string r4 = sendRaw(
        "POST /run HTTP/1.1\r\nHost: localhost\r\nContent-Length: 12\r\n\r\n{\"name\":\"x\"}");
    CHECK(r4.find("HTTP/1.1 404") != std::string::npos);

    server.stop();
}

// ── 按端口 / 程序名停止后端 ────────────────────────────────────────────
TEST_CASE("ControlServer - /port/stop 与 /program/stop") {
    g_relays.clear();
    auto addRelay = [](const std::string& name, const std::string& listen) {
        PortConfig c;
        c.name = name;
        c.listenAddr = listen;
        g_relays.push_back(std::unique_ptr<PortRelay>(new PortRelay(c)));
    };
    addRelay("alpha", ":19401");
    addRelay("beta", ":19402");
    addRelay("dup", ":19403");
    addRelay("dup", ":19404");

    ControlConfig cfg;
    cfg.listen = ":19992";
    cfg.auth.type = "none";
    ControlServer server(cfg);
    server.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    auto post = [&](const std::string& path, const std::string& body) -> std::string {
        int fd = platform::socket_ai(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return "";
        sockaddr_in addr;
        std::memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(19992);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (platform::connect_fd(fd, &addr, sizeof(addr)) < 0) { platform::close_fd(fd); return ""; }
        platform::set_recv_timeout(fd, 3);
        std::string req = "POST " + path + " HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: "
                        + std::to_string(body.size()) + "\r\n\r\n" + body;
        platform::write_fd(fd, req.c_str(), req.size());
        char buf[4096];
        ssize_t n = platform::read_fd(fd, buf, sizeof(buf));
        platform::close_fd(fd);
        return n > 0 ? std::string(buf, static_cast<size_t>(n)) : "";
    };

    // 1) /port/stop: 参数校验与未知端口
    CHECK(post("/port/stop", "{}").find("HTTP/1.1 400") != std::string::npos);
    CHECK(post("/port/stop", "{\"listen\":\":1\"}").find("HTTP/1.1 404") != std::string::npos);
    CHECK(post("/port/stop", "not json").find("HTTP/1.1 400") != std::string::npos);

    // 2) /port/stop 成功: 200 + listen 从 g_relays 移除
    std::string rp = post("/port/stop", "{\"listen\":\":19401\"}");
    CHECK(rp.find("HTTP/1.1 200") != std::string::npos);
    CHECK(rp.find("\"name\":\"alpha\"") != std::string::npos);
    {
        std::lock_guard<std::mutex> lock(g_relaysMutex);
        bool found = false;
        for (auto& r : g_relays) if (r->listenAddr() == ":19401") found = true;
        CHECK(!found);
    }

    // 3) /program/stop: 重名 → 409 并列出候选；未知 → 404；缺 name → 400
    std::string ra = post("/program/stop", "{\"name\":\"dup\"}");
    CHECK(ra.find("HTTP/1.1 409") != std::string::npos);
    CHECK(ra.find(":19403") != std::string::npos);
    CHECK(ra.find(":19404") != std::string::npos);
    CHECK(post("/program/stop", "{\"name\":\"nope\"}").find("HTTP/1.1 404") != std::string::npos);
    CHECK(post("/program/stop", "{}").find("HTTP/1.1 400") != std::string::npos);

    // 4) /program/stop 唯一命中 → 200 + 从 g_relays 移除
    std::string rb = post("/program/stop", "{\"name\":\"beta\"}");
    CHECK(rb.find("HTTP/1.1 200") != std::string::npos);
    CHECK(rb.find("\"listen\":\":19402\"") != std::string::npos);
    {
        std::lock_guard<std::mutex> lock(g_relaysMutex);
        bool found = false;
        for (auto& r : g_relays) if (r->name() == "beta") found = true;
        CHECK(!found);
    }

    // 等后台 evict 线程完成后再清理，避免 detach 线程访问已析构对象
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    server.stop();
    // evict 后的 relay 已重新武装监听线程, 析构前先 stop()
    {
        std::lock_guard<std::mutex> lock(g_relaysMutex);
        for (auto& r : g_relays) r->stop();
    }
    g_relays.clear();
}
