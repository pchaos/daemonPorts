# Gatekeeper 配置说明

## 配置文件结构

配置文件是一个 JSON 文件，顶层包含一个 `ports` 数组，每个元素定义一个端口的行为。

```json
{
  "ports": [
    {
      "name": "my-service",
      "listen": ":3000",
      "command": "./app --port 3000",
      "mode": "simple",
      ...
    }
  ]
}
```

## 全局配置项

每个端口条目支持以下字段：

| 字段 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `name` | string | `listen` 值 | 端口名称，用于日志标识和"xxx 启动中"页面 |
| `enabled` | bool | `true` | 是否启用此端口，设为 `false` 可临时关闭而不删除配置 |
| `listen` | string | **必填** | 监听地址，见[地址格式与 IPv6 支持](#地址格式与-ipv6-支持) |
| `mode` | string | `"simple"` | 工作模式：`"simple"` / `"mixed"` / `"proxy"` |
| `command` | string | - | 启动后端程序的 shell 命令（`hold_port: true` 模式下可选，由协议各自提供） |
| `stop_command` | string | `""` | 优雅关闭后端的命令，gatekeeper 收到 SIGTERM/SIGINT 时执行 |
| `group` | string | `""` | 端口组名，同组端口共享后端启动状态，避免重复启动 |
| `delay` | number | `5000` | 等待后端就绪的超时时间(毫秒)，超时后视为启动失败 |
| `refresh_seconds` | number | `5` | 启动页的 `<meta refresh>` 刷新间隔(秒) |
| `retry_seconds` | number | `10` | 绑定失败后的初始重试间隔(秒)（需 `auto_restart: true`） |
| `max_retry_seconds` | number | `300` | 重试惩罚机制的上限(秒)，超过此值不再增加 |
| `auto_restart` | bool | `false` | 后端退出后，下次访问时是否自动重新启动 |
| `launch_on_start` | bool | `false` | gatekeeper 启动时立即启动后端（首启一次性，热加载不触发） |
| `stack_size` | number | `512` | 该端口的监听线程栈大小(KB)，默认 512KB |
| `idle_minutes` | number | `20` | 空闲超时分钟数，启用 TCP 监控后，超过此时间无活跃连接则关闭后端 |
| `hold_port` | bool | `false` | `mixed` 模式下是否持住端口：`false`=引导后释放，`true`=gatekeeper 常驻做代理转发 |
| `protocols` | array | `[]` | `mixed` 模式的协议列表，详见 [mixed 模式协议配置](#mixed-模式-protocols-配置) |
| `auth` | object | `{}` | `proxy` 模式的认证配置，详见 [认证配置](#认证配置) |
| `http_target` | string | `""` | `proxy` 模式下 SOCKS5 转发目标地址，如 `"127.0.0.1:8080"` |
| `monitor` | object | - | TCP 连接监控配置，详见 [TCP 监控配置](#tcp-监控配置) |

---
## 地址格式与 IPv6 支持

`listen` 字段同时用于监听地址和就绪探测目标地址，地址格式决定 socket 的协议族（family），由 `parseSockaddr` 判定，无独立开关字段。

### 支持的写法

| 写法 | 协议族 | 说明 |
|------|--------|------|
| `":3000"` | IPv4 | 监听 `0.0.0.0:3000`，**默认形式** |
| `"127.0.0.1:3000"` | IPv4 | 监听本机 IPv4 回环 |
| `"localhost:3000"` | IPv4 | 等价 `127.0.0.1:3000` |
| `"[::]:3000"` | IPv6 | 监听 `::`（IPv6 通配），**同时接受 IPv4 客户端**（dual-stack） |
| `"[::1]:3000"` | IPv6 | 监听 IPv6 回环 |

判定规则：字符串以 `[` 开头，或 host 部分含 `:` → IPv6；否则按 IPv4 解析。例外：`localhost` 不带方括号，按 IPv4 处理（等价 `127.0.0.1`）。端口范围 `1-65535`，非法返回错误并跳过该端口。

### 监听 IPv6

```json
{
  "ports": [
    { "listen": "[::]:3000", "command": "./app --port 3000" }
  ]
}
```

### ✅ 一条 `[::]:端口` 即双栈（IPv4 + IPv6 同端口）

`"listen": "[::]:3000"` 会同时接受 IPv4 和 IPv6 客户端，**不需要**为两个协议族声明两条条目。

原理：本机 `net.ipv6.bindv6only` 为 `0`（Linux 默认）时，内核把 `[::]` 监听 socket 作为 dual-stack 处理，IPv4 客户端经 v4-mapped 地址投递到同一 socket。因此单端口即可服务两族流量。

**同一端口号声明两条条目**是否可行，取决于地址组合（本机 `bindv6only=0` 实测）：

| 第一条 | 第二条 | 同端口双监听 |
|--------|--------|------|
| `0.0.0.0:3000` | `[::]:3000` | ❌ 后者 `bind` 失败 |
| `127.0.0.1:3000` | `[::]:3000` | ❌ 后者 `bind` 失败 |
| `0.0.0.0:3000` | `[::1]:3000` | ✅ 可共存 |
| `127.0.0.1:3000` | `[::1]:3000` | ✅ 可共存 |

规律：只要有一侧是**通配**地址（`0.0.0.0` / `::`）就与另一侧任何同端口监听冲突（内核视通配已覆盖该端口）；只有两侧都是**具体**地址（回环 / 具体 IP）才可共存。

gatekeeper 对 bind 失败的那条会反复报"端口被占用"并退避重试，直到 `max_retry_seconds` 上限，因此**避免通配 + 任何同端口条目**的组合。

### 单独监听 IPv4 或 IPv6（两族分流到不同后端）

不想双栈、想按协议族分流到不同后端时：

- **仅 IPv4**：`":3000"` / `"0.0.0.0:3000"` / `"127.0.0.1:3000"` —— IPv6 客户端连不上
- **仅 IPv6 回环**：`"[::1]:3000"` —— 仅本机 IPv6 流量。**注意**：`[::]:3000` 在 `bindv6only=0` 时是双栈而非纯 IPv6 通配
- **两族分流**：`127.0.0.1:3000` + `[::1]:3000` 两条条目、各自 `command`，实测可共存，v4 流量走 A、v6 走 B

> ⚠️ 此行为依赖内核值。gatekeeper 调用 `socket()`/`bind()` 后**未**显式 `setsockopt(IPV6_V6ONLY, 0)`。若目标机器把 `net.ipv6.bindv6only` 设为 `1`，`[::]` 将退回纯 IPv6，IPv4 客户端连不上。需在 `/etc/sysctl.conf` 显式固定 `net.ipv6.bindv6only = 0`，或在 `createListener()` 中补上该 socket option 以保证可移植性。

> ⚠️ 监听 IPv6 时**外部占用回收失效**。`findPidUsingPort`（`relay_linux.cpp`）仅读 `/proc/net/tcp`，不含 IPv6 条目。若 `[::]:3000` 被外部进程（如 `docker-proxy`）占用，gatekeeper 只能反复退避重试，不会转入外部占用监控，也不会执行 `stop_command` 回收。见[外部占用回收](#外部占用回收绑定失败--放弃管理)。

### 后端目标地址（`http_target` / `protocols[].proxyTo`）

沿用同一套 `parseSockaddr` 解析，因此同样支持 IPv6：

```json
{
  "ports": [
    {
      "listen": ":1080",
      "mode": "proxy",
      "http_target": "[::1]:8080"
    }
  ]
}
```

### 控制端口不支持 IPv6

`control.listen` 使用独立的 IPv4-only 解析器（`sockaddr_in`），写 `"[::]:29999"` 会解析失败且不启动控制端口。当前无计划支持。

### TCP 监控的 IPv6

`monitor.ipv6`（默认 `true`）控制的是**连接采样**是否查询 `AF_INET6` 家族，与 `listen` 的协议族相互独立：

- 监听 `[::]:端口`（双栈）→ **必须保持 `monitor.ipv6: true`**（默认即如此）。IPv4 客户端的连接以 v4-mapped 地址出现在 `AF_INET6` 家族下，关掉此项会让采样完全看不到这些连接
- 监听 `:端口`（纯 IPv4）→ `monitor.ipv6: true` 仍会额外查询该端口的 IPv6 连接，通常为 0 条，无副作用
- 监听 `[::]:端口` 且 `monitor.ipv6: false` → 采样漏掉**所有**连接（包括 v4-mapped 的 IPv4 流量），`idle_minutes` 空闲超时判定会失效

结论：除非确定目标机器完全没有 IPv6，否则不要关闭 `monitor.ipv6`。

---

## 工作模式详解

### simple 模式（默认）

最简单的模式。gatekeeper 监听端口，收到连接后启动后端，释放端口让后端接管。

**适用场景：** 单端口单后端，后端启动后独立运行。

```json
{
  "ports": [
    {
      "name": "web-service",
      "listen": ":3000",
      "command": "./web-app --port 3000",
      "delay": 5000,
      "auto_restart": true,
      "monitor": {
        "enabled": true,
        "interval_seconds": 60
      }
    }
  ]
}
```

**执行流程：**
1. gatekeeper 监听 `:3000`，内存占用极小
2. 客户端连接 → 返回含 `<meta http-equiv="refresh">` 的启动页
3. 同时 fork+exec 执行 `command`（监听 socket 带 `SOCK_CLOEXEC`，不会被继承）
4. 关闭自己的监听 socket，释放端口
5. 不断尝试连接 `:3000`，直到后端就绪或超时（`delay`）
6. 浏览器自动刷新 → 直连后端

**注意事项：**
- `command` 中的后端程序必须监听同一个端口（`listen` 指定的端口）
- 后端启动后 gatekeeper 不再介入，流量直通后端
- `auto_restart: true` 时后端退出后 gatekeeper 会重新监听，下次访问再次引导

---

### mixed 模式

mixed 模式让一个端口同时支持多种协议（HTTP / SOCKS5 / SOCKS4），根据 `hold_port` 设置有两种行为。

#### hold_port: false — 协议感知引导（释放模式）

gatekeeper 检测连接协议类型，发送对应的引导响应，然后启动后端并释放端口（与 simple 模式一致）。

**适用场景：** 后端自身支持多协议（如 sing-box mixed、v2ray 等）。

```json
{
  "ports": [
    {
      "name": "mixed-release",
      "listen": ":3128",
      "command": "./sing-box run",
      "mode": "mixed",
      "protocols": ["http", "socks5", "socks4"]
    }
  ]
}
```

**协议检测与引导响应：**

| 连接类型 | 首字节特征 | 引导响应 |
|---------|-----------|---------|
| HTTP | `GET` / `POST` / `PUT` / `DELETE` 等 | 启动页 HTML（`<meta refresh>` 自动刷新） |
| HTTPS | `0x16`（TLS ClientHello） | **不支持** — 静默关闭连接 |
| SOCKS5 | `0x05` | `0x05 0xFF`（无可用认证方法） |
| SOCKS4 | `0x04` | 连接被拒 |
| 未知 | 不匹配以上 | 静默关闭 |

> **HTTPS 限制：** TLS 流量经过加密，gatekeeper 无法在 TCP 层解密或识别 HTTP 请求内容。如需 HTTPS 支持，建议在后端使用 TLS 终止代理（如 nginx/caddy），或使用 simple 模式让 HTTPS 后端直接接管端口。

#### hold_port: true — 协议路由代理（持住模式）

gatekeeper **常驻端口不释放**，检测协议后按需启动对应的后端程序，然后建立 TCP 隧道将流量转发给后端。

**适用场景：** 聚合多个独立后端服务到同一个端口。

```json
{
  "ports": [
    {
      "name": "mixed-gateway",
      "listen": ":3128",
      "mode": "mixed",
      "hold_port": true,
      "protocols": [
        {
          "type": "http",
          "command": "./web-app --port 8080",
          "proxy_to": "127.0.0.1:8080"
        },
        {
          "type": "socks5",
          "command": "./socks-app --port 1080",
          "proxy_to": "127.0.0.1:1080",
          "delay": 3000
        }
      ]
    }
  ]
}
```

**执行流程：**
```
gatekeeper 常驻 :3128（不释放）
  │
  ├─ HTTP 请求 → web-app 没启动？启动 → 就绪后 TCP 隧道 :3128 ↔ :8080
  ├─ SOCKS5 请求 → socks-app 没启动？启动 → 就绪后 TCP 隧道 :3128 ↔ :1080
  └─ 后端启动中 → 发送协议对应临时响应（HTTP 启动页 / SOCKS 拒绝）
```

**注意事项：**
- `hold_port: true` 时顶级 `command` 字段可选，每个协议需要各自提供 `command`
- 每个协议后端需要监听不同的端口（`proxy_to`），避免冲突
- 后端启动后通过 TCP 隧道转发，gatekeeper 有少量转发开销

---

### proxy 模式（SOCKS5 代理）

gatekeeper 作为 SOCKS5 代理服务器运行，**常驻端口不释放**。客户端通过 SOCKS5 协议连接，gatekeeper 完成握手后建立 TCP 隧道将流量转发到指定的 HTTP 后端。

**适用场景：**
- 将 SOCKS5 代理请求转发到本地 HTTP 服务
- 在受限网络环境下通过 SOCKS5 代理访问内部服务
- 配合认证机制控制代理访问权限

```json
{
  "ports": [
    {
      "name": "socks5-proxy",
      "listen": ":1080",
      "mode": "proxy",
      "auth": {
        "type": "userpass",
        "username": "admin",
        "password": "secret123"
      },
      "http_target": "127.0.0.1:8080"
    }
  ]
}
```

**执行流程：**
```
gatekeeper 常驻 :1080（SOCKS5 代理）
  │
  ├─ 客户端连接
  │   ├─ 未配置 userpass → 免密 (NO_AUTH) 直接放行
  │   │   └─ 建立 TCP 隧道 → http_target
  │   └─ 配置了 userpass (auth.type="userpass")
  │       ├─ 客户端声明 NO_AUTH → 拒绝 (0x05 0xFF, 无可用方法)
  │       ├─ 客户端声明 USER/PASS → 验证用户名密码
  │       │   ├─ 失败 → 返回 AUTH_FAILED
  │       │   └─ 成功 → 建立 TCP 隧道 → http_target
  │       └─ 注: 配置 userpass 时绝不接受免密连接（认证绕过防护, 见 AUDIT_SECURITY.md N1）
  └─ 客户端发送 SOCKS5 请求 (CONNECT)
      └─ 转发到 http_target
```

**注意事项：**
- `http_target` 必须设置为有效的后端地址（如 `127.0.0.1:8080`）
- 支持 IPv4、IPv6 地址解析
- 支持域名解析（通过 `getaddrinfo`）
- 不支持 UDP ASSOCIATE（SOCKS5 UDP 功能）

---

## 认证配置

proxy 模式下的 SOCKS5 认证配置：

| 字段 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `auth.type` | string | `"none"` | 认证类型：`"none"`（无认证）或 `"userpass"`（用户名密码） |
| `auth.username` | string | `""` | USERPASS 认证的用户名（`type` 为 `"userpass"` 时必填） |
| `auth.password` | string | `""` | USERPASS 认证的密码（`type` 为 `"userpass"` 时必填） |

**无认证示例：**
```json
{
  "listen": ":1080",
  "mode": "proxy",
  "http_target": "127.0.0.1:8080"
}
```

**USER/PASS 认证示例：**
```json
{
  "listen": ":1080",
  "mode": "proxy",
  "auth": {
    "type": "userpass",
    "username": "admin",
    "password": "secret123"
  },
  "http_target": "127.0.0.1:8080"
}
```

---

## mixed 模式 protocols 配置

`protocols` 数组有两种写法：

### 简写形式（仅声明类型，hold_port: false 时使用）

```json
"protocols": ["http", "socks5", "socks4"]
```

### 完整对象形式（hold_port: true 时使用）

```json
"protocols": [
  {
    "type": "http",
    "command": "./web-app --port 8080",
    "proxy_to": "127.0.0.1:8080",
    "delay": 5000,
    "enabled": true
  }
]
```

| 字段 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `type` | string | **必填** | 协议类型：`"http"` / `"socks5"` / `"socks4"` |
| `command` | string | - | 启动该协议后端的 shell 命令（`hold_port=true` 时必填） |
| `proxy_to` | string | - | 后端监听地址，如 `"127.0.0.1:8080"`（`hold_port=true` 时必填） |
| `delay` | number | 顶级 `delay` | 等待该后端就绪的超时时间(毫秒)，覆盖全局 `delay` |
| `enabled` | bool | `true` | 是否启用此协议 |

---

## TCP 监控配置

gatekeeper 支持通过 NETLINK_INET_DIAG 实时采样端口的 TCP 连接状态（仅 Linux 平台）。

```json
{
  "ports": [
    {
      "listen": ":3000",
      "command": "./app",
      "monitor": {
        "enabled": true,
        "interval_seconds": 60,
        "log_dedup": "skip",
        "ipv6": true
      }
    }
  ]
}
```

| 字段 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `monitor.enabled` | bool | `false` | 是否启用 TCP 连接监控 |
| `monitor.interval_seconds` | number | `60` | 采样间隔（秒） |
| `monitor.log_dedup` | string | `"skip"` | 日志去重模式 |
| `monitor.ipv6` | bool | `true` | 是否同时采样 IPv6 连接（`false` 时仅查 IPv4）。仅影响连接监控，与监听地址无关 |

**日志去重模式说明：**

| 值 | 行为 |
|----|------|
| `"skip"` | 连接数不变时不打印日志，避免重复刷屏 |
| `"throttle"` | 每 5 轮采样打印一次，适合调试时观察趋势 |
| `"off"` | 每次采样都打印，最详细的日志输出 |

**监控日志示例：**
```
TCP 连接监控已启动，轮询间隔 60 秒
  [web-service] ACTIVE=1  connections=3  non-listen=2
  [api-service] ACTIVE=0  connections=1  non-listen=0 (idle)
```

**监控的实际用途：**
- 更新 `lastActiveTime` 时间戳，用于空闲超时判定
- 当 `idle_minutes` 内无活跃连接时，自动关闭后端以节省资源
- 日志输出便于排查端口连接问题

---

## 端口分组（group）

`group` 字段将多个端口归入同一组，用于协调启动逻辑：

```json
{
  "ports": [
    {
      "name": "redis-node-1",
      "listen": ":6379",
      "command": "./redis-server --port 6379",
      "group": "redis-cluster"
    },
    {
      "name": "redis-node-2",
      "listen": ":6380",
      "command": "./redis-server --port 6380",
      "group": "redis-cluster"
    }
  ]
}
```

**行为：**
- 同组端口共享后端启动状态，不会重复启动同一组
- 当组内任一端口被访问时，该组标记为"启动中"，其他端口立即返回启动页
- 适合需要同时启动多个关联后端的场景

---

## 优雅关闭（stop_command）

`stop_command` 在 gatekeeper 收到 SIGTERM/SIGINT 时执行，用于优雅关闭后端：

```json
{
  "ports": [
    {
      "name": "node-app",
      "listen": ":3000",
      "command": "node server.js --port 3000",
      "stop_command": "node server.js --stop"
    }
  ]
}
```

**行为：**
- gatekeeper 退出时先执行 `stop_command`，等待后端进程退出
- 超时后（默认 5 秒）强制终止后端
- 如果未设置 `stop_command`，gatekeeper 直接向后端进程发送 SIGTERM

---

## 重试与惩罚机制

当 `auto_restart: true` 且端口绑定失败时，gatekeeper 使用指数退避重试：

```
第 1 次失败 → 等待 retry_seconds (10s)
第 2 次失败 → 等待 retry_seconds × 2 (20s)
第 3 次失败 → 等待 retry_seconds × 4 (40s)
...
上限 → max_retry_seconds (300s)
```

- 每次失败后重试间隔翻倍，直到达到 `max_retry_seconds` 上限
- 后端成功绑定后重置为 `retry_seconds`
- 收到 SIGTERM 或端口释放成功时停止重试

### 外部占用回收（绑定失败 ≠ 放弃管理）

当端口**绑定失败**（例如端口已被 docker-proxy 等其他进程监听）时，gatekeeper 不会放弃该条目：

- **流量监控照常**：连接采样走内核态 `inet_diag`（netlink），不依赖绑定，绑定失败期间依然统计连接活跃度并更新空闲时间戳
- **空闲超时照常回收**：若该条目配置了 `stop_command`，空闲超过 `idle_minutes` 后 gatekeeper 执行 `stop_command`（如 `docker stop deeptutor`）尝试停掉外部占用者，然后轮询端口（最多 30 秒）验证是否释放
  - **端口释放** → gatekeeper 重新绑定接管该端口，之后按需启动后端（`auto_restart: true` 时）
  - **端口仍被占用** → 放弃接管，本次运行内该条目只监控不回收（不反复执行 `stop_command`；重启进程或 `/reload` 后重新武装）
- **未配置 `stop_command`** → 只监控不回收，绝不动外部进程

典型场景：后端容器（如 `deeptutor`）由 Docker 端口映射对外服务，`docker-proxy` 占住端口导致 gatekeeper 无法绑定；启用 TCP 监控后，gatekeeper 仍统计该端口流量，容器空闲 `idle_minutes` 后自动执行 `docker stop <容器>` 回收资源。

---

## 系统资源监控配置（system_monitor）

gatekeeper 可监控**整台宿主机**的 CPU 与内存（物理内存 + 虚拟内存/swap），并通过配置段启用。采样在独立线程运行，与端口级 TCP 连接监控互不干扰。

> 该段**启动时生效**（与 `control` 段一致），热加载 `/reload` 不触碰；启用或改参数需重启进程。

```json
{
  "system_monitor": {
    "enabled": true,
    "interval_seconds": 300,
    "fast_interval_seconds": 60,
    "memory_high_threshold": 0.66,
    "swap_high_threshold": 0.5,
    "emergency_commands": ["reboot", "shutdown"],
    "eviction": {
      "enabled": true,
      "memory_critical": 0.90,
      "swap_critical": 0.90,
      "sustain_seconds": 900,
      "relaunch_memory_below": 0.60,
      "relaunch_swap_below": 0.60
    }
  }
}
```

### 字段说明

**system_monitor**

| 字段 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `enabled` | bool | `false` | 是否启用系统资源监控（默认关闭，开启才采样/打日志/暴露端点） |
| `interval_seconds` | int | `300` | 常规采样周期（秒） |
| `fast_interval_seconds` | int | `60` | 高负载采样周期（秒）；物理内存使用率超过 `memory_high_threshold` 时切换 |
| `memory_high_threshold` | float | `0.66` | 物理内存 used/total 超过此值 → 切换到快周期采样 |
| `swap_high_threshold` | float | `0.5` | swap used/total 超过此值 → 进入应急态（免 PIN 名单生效） |
| `emergency_commands` | string[] | `["reboot","shutdown"]` | 应急态下可免 PIN 执行的 ad-hoc 命令（按首词匹配） |

**eviction（可选子段）**

| 字段 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `enabled` | bool | `false` | 是否启用自动驱逐 |
| `memory_critical` | float | `0.90` | 物理内存近满载阈值（可配） |
| `swap_critical` | float | `0.90` | 虚拟内存/swap 近满载阈值（可配） |
| `sustain_seconds` | int | `900` | 物理 ∧ swap 双满载**持续**此秒数后触发驱逐（默认 15 分钟） |
| `relaunch_memory_below` | float | `0.60` | 驱逐后允许重新拉起后端的内存占用上限（used/total，低于此值才允许） |
| `relaunch_swap_below` | float | `0.60` | 驱逐后允许重新拉起后端的 swap 占用上限（低于此值才允许） |

### 采样行为

- 采样周期随物理内存使用率自适应：超过 `memory_high_threshold` 用 `fast_interval_seconds`，否则 `interval_seconds`。
- `used` 口径 = 总量 − 可用（Linux `MemAvailable`），避免把 page cache 误算为已用。
- CPU 占用率为上一采样间隔的区间差值；首拍无基线输出 `null`。
- 指标读不到的平台/容器环境（如无 swap）→ 对应字段返回 `null`，采样器不崩溃。

### 控制接口

启用后，控制服务器新增两个端点（复用 `control.auth` 的 token 认证）：

- `GET /sysinfo` — 系统资源快照：

  ```json
  {
    "enabled": true,
    "cpu_percent": 12.3,
    "memory":  { "total": 17179869184, "available": 9448928051, "used": 7730941133, "percent": 45.0 },
    "swap":   { "total": 8589934592, "used": 858993459, "percent": 10.0 },
    "mode": "normal",
    "emergency": false
  }
  ```

  `mode` 为 `"normal"|"fast"`（当前采样周期），`emergency` 表示当前是否处于应急态。

- `GET /procs?limit=N` — 按 RSS 降序返回前 N 个进程的内存占用（过滤 gatekeeper 自身），默认 10，上限 100：

  ```json
  { "procs": [ { "pid": 1234, "name": "node", "rss": 536870912, "vms": 2147483648 } ] }
  ```

系统监控**未启用**时，两个端点均返回 `{"enabled":false}`。

### 应急免密

当 swap 使用率超过 `swap_high_threshold` 进入应急态时，`POST /run` 的 ad-hoc 裸命令（`command` 字段）若**首词**命中 `emergency_commands` 名单，可**免 PIN** 执行——用于在 swap 打满、记不起 PIN 时紧急 `reboot`/`shutdown` 恢复机器。

- 匹配规则：剥掉前导 `sudo`/`doas` 后取首词精确比对。`sudo reboot`、`reboot --force`、`shutdown -h now` 均命中；`echo reboot` 不命中。
- 白名单预设（presets）不受影响，本就不需 PIN。
- 系统无 swap、或采样未启用时**永不进入应急态** → 免密永不生效。
- 该豁免全局生效（不限回环）。这是**主动接受的安全削弱**：能触达控制端口的客户端可自行打满 swap 后免密 reboot/shutdown（DoS 面）。见 `docs/adr/0001`。

当**物理内存 ∧ 虚拟内存(swap)** 双双超过各自 `memory_critical`/`swap_critical`，并**持续** `sustain_seconds`（默认 15 分钟）后，gatekeeper 自动关闭"端口无数据流量最久"的运行中子配置项，防止系统进入内核 OOM。

- 选型：所有运行中的子配置项里，取 `now − 最近活跃时间` 最大者（即闲置最久）；并列取 RSS 较大者。全活跃时仍驱逐"最不活跃"者（受控驱逐优于失控 OOM）。
- 驱逐**不会让端口失效**：`evict()` 关闭后端后立即重新监听该端口，下次客户端连接到来时按需重启后端（与 `idle_minutes` 空闲自停同一路径）。与旧版"本次运行内粘性禁用"（重启进程或 `/reload` 才重新武装）行为不同。
- 拉起闸门：驱逐后的端口遇客户端连接时，若当前物理内存 ≥ `relaunch_memory_below` 或 swap ≥ `relaunch_swap_below`，gatekeeper **暂不启动后端**，向客户端返回 503 "资源不足，暂缓启动"页面并继续监听；资源回落到阈值以下后，下一次连接正常拉起。避免刚腾出的内存立刻被拉起的大后端重新吃满（防止驱逐-拉起循环）。
- 每次触发最多驱逐一个；若 15 分钟后仍满载，再驱逐下一个最闲置者。
- 这是保活优先策略：杀最闲置 ≠ 杀最大内存，释放可能较少，收敛是分钟级渐进的。见 `docs/adr/0002`。

---

## 控制端口配置

gatekeeper 支持通过 HTTP 控制端口进行运行时配置热加载，无需重启进程。

### 配置方式

```json
{
  "control": {
    "listen": ":29999",
    "auth": {
      "type": "token",
      "token": "my-secret-token"
    },
    "pin": "123456",
    "commands": [
      { "name": "disk-usage",  "command": "df -h" },
      { "name": "restart-app", "command": "systemctl restart my-app" }
    ]
  },
  "ports": []
}
```

### 配置字段

| 字段 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `control.listen` | string | `""` | 控制端口监听地址，如 `":29999"`。为空时不启动控制端口。**仅支持 IPv4**，不支持 `[::]:port` 写法 |
| `control.auth.type` | string | `"none"` | 认证方式：`"none"`（无认证）或 `"token"`（Token 认证） |
| `control.pin` | string | `""` | 第二重认证 PIN 码（6-8 位）。仅用于 `/run` 接口的执行**未在白名单内**的命令时（ad-hoc），采用**常量时间比较**防时序攻击 |
| `control.commands` | array | `[]` | 可执行命令白名单，元素为 `{ "name": "标识名", "command": "shell 命令" }`。白名单内的命令通过 `/run` 执行时**只需 Token**，无需 PIN |
| `ports[].listen` | string | **必填** | 监听地址，如 `":3000"` |
| `ports[].command` | string | **必填** | 启动命令。**注意**：gatekeeper 使用 `execvp` 直接执行，**不支持** `VAR=val` 环境变量前缀。需改用 `/usr/bin/env VAR=val ...` 写法，如 `/usr/bin/env DATA_DIR=/data node app.js` |
| `ports[].stop_command` | string | `""` | 停止命令，同 `command`，需用 `/usr/bin/env` 包装环境变量 |
| `ports[].delay` | integer | `3000` | 端口释放后等待后端就绪的毫秒数，建议设为后端冷启动耗时的 1.5-2 倍 |
| `ports[].idle_minutes` | integer | `20` | 空闲超时分钟数，超时后自动停止后端 |
| `ports[].auto_restart` | boolean | `true` | 后端退出后是否自动重启 |
| `ports[].enabled` | boolean | `true` | 是否启用该端口 |

### CLI 快捷方式

也可以通过命令行参数 `--control-port` 指定控制端口地址，优先级高于 config.json：

```bash
./gatekeeper --control-port :29999 gatekeeper-config.json
```

### HTTP 端点

| 端点 | 方法 | 说明 |
|------|------|------|
| `GET /health` | GET | 健康检查，返回 `{"status":"ok"}` |
| `GET /version` | GET | 返回 gatekeeper 版本号 JSON，如 `{"version":"1.1.19"}` |
| `GET /status` | GET | 返回当前端口运行状态 JSON |
| `POST /run` | POST | 执行命令。白名单命令用 `{"name":"..."}` 指定（仅需 Token）；ad-hoc 命令用 `{"command":"...","pin":"..."}`（需 Token+PIN）。支持 `"stream":true` 流式输出 |
| `POST /reload` | POST | 重新读取配置文件并应用变更 |
| `POST /port/stop` | POST | 按监听地址停止指定端口条目的后端：`{"listen": ":20128"}`。返回 `{"status":"stopping","listen":"...","name":"..."}`，后台异步执行优雅停止（`stop_command` → SIGTERM → SIGKILL），端口保持监听、下次连接按需重启 |
| `POST /program/stop` | POST | 按程序名停止后端：`{"name": "9router"}`。名称不唯一时返回 `409` 并附 `matches` 列表（含各条目的 `listen`），未知名称返回 `404` |
| `GET /__set_refresh?name=&listen=&secs=&token=` | GET | **等待页专用**：运行期调整指定端口的 `refresh_seconds`（同等待页「快速调整等待延时」按钮）。使用独立能力令牌 `token` 自鉴权（非管理 token），响应带 `Access-Control-Allow-Origin: *` 供等待页跨端口调用；`secs≤0` 表示停用自动重试 |
| `POST /config` | POST | 接收请求体中的新配置 JSON 并应用 |

### 认证

当 `auth.type` 为 `"token"` 时，所有请求需要在 HTTP 头中携带 Token：

```bash
curl -X POST http://127.0.0.1:29999/reload \
  -H "X-Auth-Token: my-secret-token"
```

> `GET /__set_refresh` 例外：不使用管理 Token，而使用**专用能力令牌**——每次启动由 CSPRNG
> 生成、只内嵌在等待页中、只授权该项调整，绝不打印或写入配置。该令牌随等待页公开，攻击面
> 与等待页本身一致（只能改重试延时，不能执行任何管理操作）。

运行期调整 `refresh_seconds` 需要**写回配置文件**：gatekeeper（systemd `ProtectSystem=full`）
必须能写 `/usr/local/etc/gatekeeper/config.json`。安装脚本会将该文件属主改为 service 用户，
service 模板把该目录加入 `ReadWritePaths`；手动部署时需同样处理，否则等待页按钮会报
`调整失败`（`{"ok":false,"error":"persist failed"}`）。

无认证或 Token 错误时返回 `401 Unauthorized`。

### 停止后端（POST /port/stop、POST /program/stop）

两种寻址方式分别对应监听端口（唯一主键）与程序名（`name`，可能为空或重复）：

```bash
curl -X POST http://127.0.0.1:29999/port/stop \
  -H "Content-Type: application/json" -H "X-Auth-Token: my-secret-token" \
  -d '{"listen": ":20128"}'

curl -X POST http://127.0.0.1:29999/program/stop \
  -H "Content-Type: application/json" -H "X-Auth-Token: my-secret-token" \
  -d '{"name": "9router"}'
```

- 响应立即返回 `200 {"status":"stopping",...}`；实际停止在后台线程执行，不阻塞控制端口。
- 停止流程与驱逐一致：`stop_command`（若有）→ SIGTERM（等 10s）→ SIGKILL 兜底。
- 停完后端口**保持监听**，下次客户端连接按需重新拉起后端（与 `idle_minutes` / 驱逐同一路径）。
- `GET /status` 的每个条目含 `name`、`listen`、`running`，可用于确定目标。

### 命令执行（POST /run）

`POST /run` 提供两种执行方式：

1. **白名单预设命令**：命令在 `control.commands` 中预配置。请求体 `{"name": "disk-usage"}`，仅需 Token 认证。
2. **临时 ad-hoc 命令**：请求体携带完整命令 `{"command": "echo hi", "pin": "123456"}`，需 Token + PIN 双重认证（PIN 做常量时间比较防时序攻击；目前无失败冷却，暴力受限依赖 `control.max_connections` 的按 IP 限流）。

同步响应（默认）以 JSON 返回退出码与输出：

```json
{"exit_code":0,"stdout":"...","truncated":false}
```

`"stream": true` 时切换为 HTTP chunked 流式输出，适合 `tail -f`、日志观察等长任务，最终以 `[exit=N]` 结束：

```bash
curl -X POST http://127.0.0.1:29999/run \
  -H "Content-Type: application/json" \
  -H "X-Auth-Token: my-secret-token" \
  -d '{"name":"disk-usage","stream":true}'
```

> **安全提示**：ad-hoc 命令会在 gatekeeper 进程所在用户下以 `/bin/sh -c`（POSIX）/ `cmd.exe /c`（Windows）执行，权限等同 gatekeeper 本身。建议仅在受信内网启用，并优先使用白名单预设命令。

### 热加载行为

`POST /reload` 触发配置重新加载，gatekeeper 会：

1. 按 `listenAddr` 对比新旧配置
2. **新增端口**：自动创建并启动新的监听线程
3. **删除端口**：旧端口标记为 `pendingRemoval`，停止接受新连接，等待后端空闲后自动停止
4. **修改端口**：旧端口标记为 `pendingRemoval`，同时创建并启动新端口
5. **未变化端口**：保持不变

> **⚠️ 注意：修改端口配置会导致后端关停再重启**

对被判定为"修改"的端口（`configsEqual` 返回 `false`，即 `listen`、`command`、`mode`、`hold_port`、`delay`、`refresh_seconds`、`retry_seconds`、`max_retry_seconds`、`auto_restart`、`enabled`、`stop_command`、`idle_minutes`、`stack_size`、`http_target`、`monitor` 等任一字段变化），
gatekeeper 会关停旧后端并启动新的后端，具体流程：

1. 旧端口移入 `pendingRemoval`，从活跃列表移除，不再接受新连接
2. 等待 `idle_minutes` 空闲超时后执行 `gracefulStop()`
3. `gracefulStop()` 顺序：先执行 `stop_command` → 等待最多 30 秒 → 超时则 fallback `SIGTERM`
4. 端口释放后，新后端启动

对于**仅影响启动引导**的字段（如 `refresh_seconds`），新值在下一次后端重启时才生效，
已有活跃连接不受影响。如果仅为此类字段热重载，等同于白白关停再启动一次已运行的服务，
建议评估是否需要立即生效，或等待下次后端自然退出后再改配置。

> **注意**：删除/修改端口时，旧后端不会立即停止，而是等待空闲超时（`idle_minutes`）后自动 `gracefulStop()`，确保活跃连接不受影响。

### 示例

```bash
# 以下示例假设 control.auth.type = "none"（无认证）
# 若 auth.type = "token"，每条请求需加: -H "X-Auth-Token: <token>"

# 健康检查
curl http://127.0.0.1:29999/health

# 查询版本
curl http://127.0.0.1:29999/version

# 触发配置重新加载
curl -X POST http://127.0.0.1:29999/reload

# 直接发送新配置
curl -X POST http://127.0.0.1:29999/config \
  -H "Content-Type: application/json" \
  -d '{"ports":[{"listen":":3000","command":"./app"}]}'
```

## 配置加载方式

### 从文件加载

```bash
./gatekeeper /path/to/config.json
```

### 从 stdin 加载

适用于动态生成配置的场景：

```bash
echo '{"ports":[{"listen":":3000","command":"./app"}]}' | ./gatekeeper -
```

### 加载顺序

1. 命令行参数指定的配置文件路径
2. 参数为 `-` 时从标准输入读取
3. 配置解析失败时输出错误信息并退出

---

## 配置文件示例

### 最小配置

```json
{
  "ports": [
    {
      "listen": ":3000",
      "command": "python3 -m http.server 3000"
    }
  ]
}
```

### 单端口完整配置

```json
{
  "ports": [
    {
      "name": "web-service",
      "enabled": true,
      "listen": ":3000",
      "command": "./web-app --port 3000",
      "stop_command": "./web-app --stop",
      "group": "web-group",
      "mode": "simple",
      "delay": 5000,
      "refresh_seconds": 3,
      "retry_seconds": 10,
      "max_retry_seconds": 300,
      "auto_restart": true,
      "stack_size": 512,
      "idle_minutes": 20,
      "monitor": {
        "enabled": true,
        "interval_seconds": 60,
        "log_dedup": "skip"
      }
    }
  ]
}
```

### 多端口配置

```json
{
  "ports": [
    {
      "name": "docs",
      "listen": ":8000",
      "command": "mkdocs serve -a 127.0.0.1:8000",
      "auto_restart": true
    },
    {
      "name": "api",
      "listen": ":9000",
      "command": "node server.js --port 9000"
    }
  ]
}
```

### mixed 模式（hold_port: false）

```json
{
  "ports": [
    {
      "name": "sing-box-mixed",
      "listen": ":3128",
      "command": "./sing-box run",
      "mode": "mixed",
      "protocols": ["http", "socks5", "socks4"]
    }
  ]
}
```

### mixed 模式（hold_port: true）

```json
{
  "ports": [
    {
      "name": "multi-protocol-gateway",
      "listen": ":3128",
      "mode": "mixed",
      "hold_port": true,
      "protocols": [
        {
          "type": "http",
          "command": "./web-app --port 8080",
          "proxy_to": "127.0.0.1:8080"
        },
        {
          "type": "socks5",
          "command": "./socks-app --port 1080",
          "proxy_to": "127.0.0.1:1080",
          "delay": 3000
        }
      ],
      "monitor": {
        "enabled": true,
        "interval_seconds": 30
      }
    }
  ]
}
```

### proxy 模式（无认证）

```json
{
  "ports": [
    {
      "name": "socks5-proxy",
      "listen": ":1080",
      "mode": "proxy",
      "http_target": "127.0.0.1:8080"
    }
  ]
}
```

### proxy 模式（USER/PASS 认证）

```json
{
  "ports": [
    {
      "name": "socks5-proxy-auth",
      "listen": ":1080",
      "mode": "proxy",
      "auth": {
        "type": "userpass",
        "username": "admin",
        "password": "secret123"
      },
      "http_target": "127.0.0.1:8080"
    }
  ]
}
```

## 常见问题

### 端口被占用怎么办？

gatekeeper 启动时如果端口已被占用，会输出错误日志并跳过该端口。如果 `auto_restart: true`，gatekeeper 会按指数退避重试（参见 [重试机制](#重试与惩罚机制)）。

### 后端启动超时怎么办？

如果后端在 `delay` 毫秒内没有就绪，gatekeeper 会放弃等待并关闭监听 socket。此时：
- 端口处于无人监听状态，客户端连接会失败
- 如果 `auto_restart: true`，下次连接会重新触发引导流程
- 建议检查后端启动日志，适当增加 `delay` 值

### HTTPS 端口可以用吗？

HTTPS 流量经过 TLS 加密，gatekeeper 无法解密。在 `mixed` 模式下 HTTPS 连接会被静默关闭。建议：
- 使用 `simple` 模式让 HTTPS 后端直接接管端口
- 在后端前置 nginx/caddy 做 TLS 终止

### 如何禁用某个端口而不删除配置？

将 `enabled` 设为 `false`：

```json
{
  "name": "temp-disabled",
  "listen": ":3000",
  "command": "./app",
  "enabled": false
}
```

gatekeeper 启动时会跳过该端口，输出日志："xxx 已禁用，跳过"。

### 多个端口共享同一个后端如何避免重复启动？

使用 `group` 字段将端口分组，同组端口共享启动状态：

```json
{
  "ports": [
    { "name": "port-1", "listen": ":3000", "command": "./app", "group": "my-app" },
    { "name": "port-2", "listen": ":3001", "command": "./app", "group": "my-app" }
  ]
}
```

### 线程栈大小应该设多少？

默认 512KB 适用于绝大多数场景。如果后端是内存密集型应用，可适当降低（最低 64KB）。如果线程栈溢出（罕见），可增大到 1024KB。注意这个值影响的是 gatekeeper 的监听线程，不是后端的栈大小。