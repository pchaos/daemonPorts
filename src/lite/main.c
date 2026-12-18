#define _GNU_SOURCE

#include "lite.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef GATEKEEPER_VERSION
#define GATEKEEPER_VERSION "dev"
#endif

#define IDLE_SAMPLE_MS 30000
#define KILL_GRACE_MS 10000
#define PROBE_INTERVAL_MS 100
#define CHILD_POLL_MS 500

typedef enum {
    ST_BIND_WAIT,
    ST_LISTENING,
    ST_STARTING,
    ST_RUNNING,
    ST_STOPPING,
    ST_DORMANT
} PortState;

typedef struct {
    char *name;
    int launched;
} Group;

typedef struct {
    LitePortConfig cfg;
    struct sockaddr_storage addr;
    socklen_t addrlen;
    int family;
    int local_port;
    int group_idx;
    int listen_fd;
    PortState state;
    pid_t pid;
    long long next_action_ms;
    int retry_cur;
    int bind_fail_count;
    long long start_deadline_ms;
    long long next_probe_ms;
    long long last_active_ms;
    long long next_idle_sample_ms;
    long long stop_deadline_ms;
    int stop_kill_sent;
} Port;

static volatile sig_atomic_t g_stop = 0;

static Port *g_ports = NULL;
static size_t g_port_count = 0;
static Group *g_groups = NULL;
static size_t g_group_count = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + (long long)ts.tv_nsec / 1000000LL;
}

/* ── Address parsing (same forms as gatekeeper) ─────────────────────── */

static int parse_addr(const char *addr, struct sockaddr_storage *out,
                      socklen_t *outlen, int *out_port) {
    char host[128];
    char port_str[16];
    size_t alen = strlen(addr);
    if (alen == 0) return 0;

    if (addr[0] == '[') {
        const char *close = strchr(addr, ']');
        if (!close) return 0;
        size_t hl = (size_t)(close - addr - 1);
        if (hl >= sizeof(host)) return 0;
        memcpy(host, addr + 1, hl);
        host[hl] = '\0';
        if (close[1] != ':') return 0;
        if (strlen(close + 2) >= sizeof(port_str)) return 0;
        strcpy(port_str, close + 2);
    } else {
        const char *c = strrchr(addr, ':');
        if (!c) return 0;
        size_t hl = (size_t)(c - addr);
        if (hl >= sizeof(host)) return 0;
        memcpy(host, addr, hl);
        host[hl] = '\0';
        if (strlen(c + 1) >= sizeof(port_str)) return 0;
        strcpy(port_str, c + 1);
    }

    char *end = NULL;
    long port = strtol(port_str, &end, 10);
    if (end == port_str || *end != '\0' || port <= 0 || port > 65535) return 0;

    memset(out, 0, sizeof(*out));
    if (strchr(host, ':') != NULL || addr[0] == '[') {
        struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)out;
        sa6->sin6_family = AF_INET6;
        sa6->sin6_port = htons((uint16_t)port);
        if (host[0] == '\0' || strcmp(host, "::") == 0 || strcmp(host, "*") == 0) {
            sa6->sin6_addr = in6addr_any;
        } else if (strcmp(host, "localhost") == 0 || strcmp(host, "::1") == 0) {
            sa6->sin6_addr = in6addr_loopback;
        } else if (inet_pton(AF_INET6, host, &sa6->sin6_addr) != 1) {
            return 0;
        }
        *outlen = sizeof(struct sockaddr_in6);
        *out_port = (int)port;
        return AF_INET6;
    }

    struct sockaddr_in *sa = (struct sockaddr_in *)out;
    sa->sin_family = AF_INET;
    sa->sin_port = htons((uint16_t)port);
    if (host[0] == '\0' || strcmp(host, "0.0.0.0") == 0) {
        sa->sin_addr.s_addr = INADDR_ANY;
    } else if (strcmp(host, "localhost") == 0 || strcmp(host, "127.0.0.1") == 0) {
        sa->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    } else if (inet_pton(AF_INET, host, &sa->sin_addr) != 1) {
        return 0;
    }
    *outlen = sizeof(struct sockaddr_in);
    *out_port = (int)port;
    return AF_INET;
}

/* ── Shell-free command line parsing (same rules as gatekeeper) ─────── */

typedef struct {
    char **argv;
    int argc;
    char **envs;
    int envc;
} CmdLine;

static void cmdline_free(CmdLine *cl) {
    if (!cl) return;
    for (int i = 0; i < cl->argc; i++) free(cl->argv[i]);
    free(cl->argv);
    for (int i = 0; i < cl->envc; i++) free(cl->envs[i]);
    free(cl->envs);
    memset(cl, 0, sizeof(*cl));
}

static int is_env_assign(const char *s) {
    const char *eq = strchr(s, '=');
    if (!eq || eq == s) return 0;
    for (const char *p = s; p < eq; p++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_')) return 0;
        if (p == s && c >= '0' && c <= '9') return 0;
    }
    return 1;
}

static char *dup_n(const char *s, size_t n) {
    char *p = malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static int cmd_push(char ***arr, int *count, char *s) {
    char **na = realloc(*arr, (size_t)(*count + 1) * sizeof(char *));
    if (!na) return 0;
    *arr = na;
    na[(*count)++] = s;
    return 1;
}

static int parse_command_line(const char *cmd, CmdLine *out) {
    memset(out, 0, sizeof(*out));
    size_t i = 0, n = strlen(cmd);
    while (i < n) {
        while (i < n && (cmd[i] == ' ' || cmd[i] == '\t' || cmd[i] == '\n' || cmd[i] == '\r')) i++;
        if (i >= n) break;
        size_t cap = 16, len = 0;
        char *arg = malloc(cap);
        if (!arg) goto fail;
        while (i < n) {
            char c = cmd[i];
            if (c == '\'' || c == '"') {
                char quote = c;
                i++;
                int term = 0;
                while (i < n) {
                    if (quote == '"' && cmd[i] == '\\' && i + 1 < n) {
                        char nx = cmd[i + 1];
                        if (nx == '"' || nx == '\\') {
                            if (len + 2 > cap) {
                                cap *= 2;
                                char *na = realloc(arg, cap);
                                if (!na) { free(arg); goto fail; }
                                arg = na;
                            }
                            arg[len++] = nx;
                            i += 2;
                            continue;
                        }
                    }
                    if (cmd[i] == quote) { term = 1; i++; break; }
                    if (len + 2 > cap) {
                        cap *= 2;
                        char *na = realloc(arg, cap);
                        if (!na) { free(arg); goto fail; }
                        arg = na;
                    }
                    arg[len++] = cmd[i++];
                }
                if (!term) { free(arg); goto fail; }
                continue;
            }
            if (c == '\\' && i + 1 < n) {
                if (len + 2 > cap) {
                    cap *= 2;
                    char *na = realloc(arg, cap);
                    if (!na) { free(arg); goto fail; }
                    arg = na;
                }
                arg[len++] = cmd[i + 1];
                i += 2;
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') break;
            if (len + 2 > cap) {
                cap *= 2;
                char *na = realloc(arg, cap);
                if (!na) { free(arg); goto fail; }
                arg = na;
            }
            arg[len++] = c;
            i++;
        }
        arg[len] = '\0';
        if (!cmd_push(&out->argv, &out->argc, arg)) {
            free(arg);
            goto fail;
        }
    }

    /* Prefix VAR=value tokens become child environment assignments. */
    int prefix = 0;
    while (prefix < out->argc && is_env_assign(out->argv[prefix])) {
        if (!cmd_push(&out->envs, &out->envc, out->argv[prefix])) goto fail;
        prefix++;
    }
    if (prefix > 0) {
        for (int k = 0; k + prefix < out->argc; k++) {
            out->argv[k] = out->argv[k + prefix];
        }
        out->argc -= prefix;
    }
    if (out->argc == 0) goto fail;
    return 1;

fail:
    cmdline_free(out);
    return 0;
}

static pid_t launch_process(const CmdLine *cl) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        for (int i = 0; i < cl->envc; i++) {
            const char *eq = strchr(cl->envs[i], '=');
            if (!eq) continue;
            char *name = dup_n(cl->envs[i], (size_t)(eq - cl->envs[i]));
            if (name) {
                setenv(name, eq + 1, 1);
                free(name);
            }
        }
        /* Do not inherit the daemon's signal handlers across exec. */
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        char **argv = malloc((size_t)(cl->argc + 1) * sizeof(char *));
        if (!argv) _exit(127);
        for (int i = 0; i < cl->argc; i++) argv[i] = cl->argv[i];
        argv[cl->argc] = NULL;
        execvp(argv[0], argv);
        _exit(127);
    }
    return pid;
}

/* ── Networking helpers ─────────────────────────────────────────────── */

static int create_listener(const Port *p) {
    int fd = socket(p->family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    if (bind(fd, (const struct sockaddr *)&p->addr, p->addrlen) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    if (listen(fd, 128) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}


static int probe_ready(const Port *p) {
    int fd = socket(p->family, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, (const struct sockaddr *)&p->addr, p->addrlen);
    int ready = 0;
    if (rc == 0) {
        ready = 1;
    } else if (errno == EINPROGRESS) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        if (poll(&pfd, 1, 50) > 0) {
            int soerr = 0;
            socklen_t sl = sizeof(soerr);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0) {
                ready = 1;
            }
        }
    }
    close(fd);
    return ready;
}

static void send_all(int fd, const char *buf, size_t len) {
    while (len > 0) {
        ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        buf += n;
        len -= (size_t)n;
    }
}

static char *html_escape(const char *s) {
    size_t n = strlen(s);
    char *out = malloc(n * 6 + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        const char *rep = NULL;
        switch (c) {
            case '&': rep = "&amp;"; break;
            case '<': rep = "&lt;"; break;
            case '>': rep = "&gt;"; break;
            case '"': rep = "&quot;"; break;
            case '\'': rep = "&#39;"; break;
            default: out[o++] = c; break;
        }
        if (rep) {
            size_t rl = strlen(rep);
            memcpy(out + o, rep, rl);
            o += rl;
        }
    }
    out[o] = '\0';
    return out;
}

static void send_wait_page(const Port *p, int cfd) {
    /* Drain the request briefly so close() does not turn into RST. */
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 50000;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char reqebuf[512];
    (void)recv(cfd, reqebuf, sizeof(reqebuf), 0);

    char *esc = html_escape(p->cfg.name);
    if (!esc) return;

    char meta[96];
    if (p->cfg.refresh_seconds > 0) {
        snprintf(meta, sizeof(meta),
                 "<meta http-equiv=\"refresh\" content=\"%d\">",
                 p->cfg.refresh_seconds);
    } else {
        meta[0] = '\0';
    }

    char *body = NULL;
    int blen = asprintf(&body,
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\">%s"
        "<title>%s 启动中</title></head><body>"
        "<h1>%s 启动中...</h1></body></html>",
        meta, esc, esc);
    free(esc);
    if (blen < 0 || !body) {
        free(body);
        return;
    }

    char head[256];
    int hlen = snprintf(head, sizeof(head),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n\r\n", blen);
    if (hlen > 0) send_all(cfd, head, (size_t)hlen);
    send_all(cfd, body, (size_t)blen);
    free(body);
}

/* ── Idle detection via /proc/net/tcp{,6} ───────────────────────────── */

#ifdef __linux__
static int scan_proc_port(const char *file, int port) {
    FILE *f = fopen(file, "r");
    if (!f) return 0;
    char *line = NULL;
    size_t cap = 0;
    int active = 0;
    int first = 1;
    while (getline(&line, &cap, f) > 0) {
        if (first) {
            first = 0;
            continue;
        }
        char *save = NULL;
        char *t0 = strtok_r(line, " \t\r\n", &save);
        if (!t0) continue;
        char *local = strtok_r(NULL, " \t\r\n", &save);
        if (!local) continue;
        char *rem = strtok_r(NULL, " \t\r\n", &save);
        if (!rem) continue;
        char *st = strtok_r(NULL, " \t\r\n", &save);
        if (!st) continue;
        char *colon = strrchr(local, ':');
        if (!colon) continue;
        unsigned long lport = strtoul(colon + 1, NULL, 16);
        unsigned long state = strtoul(st, NULL, 16);
        /* LISTEN(0A), TIME_WAIT(06) and CLOSE(07) are not live traffic. */
        if ((int)lport == port && state != 0x0AUL && state != 0x06UL && state != 0x07UL)
            active++;
    }
    free(line);
    fclose(f);
    return active;
}
#endif

static int port_has_active_connections(int port) {
#ifdef __linux__
    if (scan_proc_port("/proc/net/tcp", port) > 0) return 1;
    if (scan_proc_port("/proc/net/tcp6", port) > 0) return 1;
#else
    (void)port;
#endif
    return 0;
}

/* ── Lifecycle ──────────────────────────────────────────────────────── */

static void log_port(const Port *p, const char *fmt, ...) {
    va_list ap;
    char buf[512];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(stderr, "  [%s] %s\n", p->cfg.name, buf);
}

static void reset_group_for(size_t idx) {
    int gi = g_ports[idx].group_idx;
    if (gi >= 0 && (size_t)gi < g_group_count) g_groups[gi].launched = 0;
}

static int clamp_retry(int v) {
    return v < 1 ? 1 : v;
}

static int clamp_max_retry(const Port *p) {
    int r = clamp_retry(p->cfg.retry_seconds);
    int m = p->cfg.max_retry_seconds;
    return m < r ? r : m;
}

static void close_listener(Port *p) {
    if (p->listen_fd >= 0) {
        close(p->listen_fd);
        p->listen_fd = -1;
    }
}

static const char *describe_status(int status) {
    static char buf[64];
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 127) snprintf(buf, sizeof(buf), "退出码 127 (exec 失败)");
        else if (code == 126) snprintf(buf, sizeof(buf), "退出码 126 (exec 失败)");
        else snprintf(buf, sizeof(buf), "退出码 %d", code);
        return buf;
    }
    if (WIFSIGNALED(status)) {
        snprintf(buf, sizeof(buf), "被信号 %d 终止", WTERMSIG(status));
        return buf;
    }
    snprintf(buf, sizeof(buf), "退出状态 %d", status);
    return buf;
}

static void schedule_relisten_or_dormant(Port *p, long long now, long long wait_ms) {
    if (p->cfg.auto_restart && !g_stop) {
        p->state = ST_BIND_WAIT;
        p->next_action_ms = now + wait_ms;
        p->retry_cur = clamp_retry(p->cfg.retry_seconds);
    } else {
        p->state = ST_DORMANT;
    }
}

static void launch_port(size_t idx) {
    Port *p = &g_ports[idx];
    close_listener(p);
    CmdLine cl;
    if (!parse_command_line(p->cfg.command, &cl)) {
        log_port(p, "命令解析失败: %s", p->cfg.command);
        reset_group_for(idx);
        schedule_relisten_or_dormant(p, now_ms(), p->cfg.delay_ms > 0 ? p->cfg.delay_ms : 1000);
        return;
    }
    pid_t pid = launch_process(&cl);
    cmdline_free(&cl);
    if (pid < 0) {
        log_port(p, "fork 失败: %s", strerror(errno));
        reset_group_for(idx);
        schedule_relisten_or_dormant(p, now_ms(), p->cfg.delay_ms > 0 ? p->cfg.delay_ms : 1000);
        return;
    }
    long long now = now_ms();
    p->pid = pid;
    p->state = ST_STARTING;
    p->last_active_ms = now;
    p->next_idle_sample_ms = now + IDLE_SAMPLE_MS;
    p->start_deadline_ms = now + (p->cfg.delay_ms > 0 ? p->cfg.delay_ms : 0);
    p->next_probe_ms = now;
    log_port(p, "后端已启动 (PID=%d)", (int)pid);
}

static void launch_group(size_t gi) {
    if (gi >= g_group_count || g_groups[gi].launched) return;
    g_groups[gi].launched = 1;
    for (size_t i = 0; i < g_port_count; i++) {
        Port *p = &g_ports[i];
        if (p->group_idx == (int)gi && p->pid == 0) launch_port(i);
    }
}

static void handle_backend_gone(size_t idx, int status) {
    Port *p = &g_ports[idx];
    log_port(p, "后端已退出 (%s)", describe_status(status));
    p->pid = 0;
    reset_group_for(idx);
    schedule_relisten_or_dormant(p, now_ms(), p->cfg.delay_ms > 0 ? p->cfg.delay_ms : 0);
}

static void begin_idle_stop(size_t idx) {
    Port *p = &g_ports[idx];
    log_port(p, "已空闲 %d 分钟，关闭后端 (PID=%d)", p->cfg.idle_minutes, (int)p->pid);
    if (p->pid > 0) kill(p->pid, SIGTERM);
    p->state = ST_STOPPING;
    p->stop_deadline_ms = now_ms() + KILL_GRACE_MS;
    p->stop_kill_sent = 0;
    reset_group_for(idx);
}

static void handle_connection(size_t idx) {
    Port *p = &g_ports[idx];
    int cfd = accept(p->listen_fd, NULL, NULL);
    if (cfd < 0) return;
    send_wait_page(p, cfd);
    close(cfd);

    if (p->group_idx >= 0) {
        size_t gi = (size_t)p->group_idx;
        if (!g_groups[gi].launched) {
            launch_group(gi);
        } else {
            close_listener(p);
        }
        return;
    }
    close_listener(p);
    launch_port(idx);
}

static void process_port_timers(size_t idx, long long now) {
    Port *p = &g_ports[idx];

    switch (p->state) {
        case ST_BIND_WAIT:
            if (now < p->next_action_ms) break;
            {
                int fd = create_listener(p);
                if (fd < 0) {
                    int e = errno;
                    p->bind_fail_count++;
                    int retry = clamp_retry(p->retry_cur);
                    log_port(p, "绑定 %s 失败（%s），%d 秒后重试",
                             p->cfg.listen_addr, strerror(e), retry);
                    p->next_action_ms = now + (long long)retry * 1000LL;
                    int next = retry * 2;
                    int max = clamp_max_retry(p);
                    if (next > max) next = max;
                    p->retry_cur = next;
                    break;
                }
                p->listen_fd = fd;
                p->bind_fail_count = 0;
                p->retry_cur = clamp_retry(p->cfg.retry_seconds);
                p->state = ST_LISTENING;
                log_port(p, "监听 %s", p->cfg.listen_addr);
                if (p->cfg.launch_on_start) {
                    p->cfg.launch_on_start = false;
                    close_listener(p);
                    launch_port(idx);
                }
            }
            break;

        case ST_LISTENING:
            break;

        case ST_STARTING:
            {
                int status = 0;
                pid_t r = waitpid(p->pid, &status, WNOHANG);
                if (r == p->pid) {
                    handle_backend_gone(idx, status);
                    break;
                }
                if (r < 0 && errno != EINTR) {
                    handle_backend_gone(idx, 0);
                    break;
                }
                if (now >= p->next_probe_ms) {
                    p->next_probe_ms = now + PROBE_INTERVAL_MS;
                    if (probe_ready(p)) {
                        log_port(p, "后端就绪，端口已移交");
                        p->state = ST_RUNNING;
                        p->last_active_ms = now;
                        p->next_idle_sample_ms = now + IDLE_SAMPLE_MS;
                    } else if (now >= p->start_deadline_ms) {
                        log_port(p, "警告: 后端可能未就绪");
                        p->state = ST_RUNNING;
                        p->last_active_ms = now;
                        p->next_idle_sample_ms = now + IDLE_SAMPLE_MS;
                    }
                }
            }
            break;

        case ST_RUNNING:
            {
                int status = 0;
                pid_t r = waitpid(p->pid, &status, WNOHANG);
                if (r == p->pid) {
                    handle_backend_gone(idx, status);
                    break;
                }
                if (r < 0 && errno != EINTR) {
                    handle_backend_gone(idx, 0);
                    break;
                }
                if (p->cfg.idle_minutes > 0) {
                    if (now >= p->next_idle_sample_ms) {
                        if (port_has_active_connections(p->local_port)) {
                            p->last_active_ms = now;
                        }
                        p->next_idle_sample_ms = now + IDLE_SAMPLE_MS;
                    }
                    long long idle_ms = (long long)p->cfg.idle_minutes * 60000LL;
                    if (now - p->last_active_ms >= idle_ms) {
                        begin_idle_stop(idx);
                    }
                }
            }
            break;

        case ST_STOPPING:
            {
                int status = 0;
                pid_t r = waitpid(p->pid, &status, WNOHANG);
                if (r == p->pid) {
                    log_port(p, "后端已退出 (%s)", describe_status(status));
                    p->pid = 0;
                    reset_group_for(idx);
                    schedule_relisten_or_dormant(p, now, 0);
                    break;
                }
                if (r < 0 && errno != EINTR) {
                    p->pid = 0;
                    reset_group_for(idx);
                    schedule_relisten_or_dormant(p, now, 0);
                    break;
                }
                if (!p->stop_kill_sent && now >= p->stop_deadline_ms) {
                    log_port(p, "SIGTERM 后 %d 秒未退出，发送 SIGKILL (PID=%d)",
                             KILL_GRACE_MS / 1000, (int)p->pid);
                    kill(p->pid, SIGKILL);
                    p->stop_kill_sent = 1;
                    p->stop_deadline_ms = now + 5000;
                } else if (p->stop_kill_sent && now >= p->stop_deadline_ms) {
                    log_port(p, "SIGKILL 后仍未回收 (PID=%d)，继续重试", (int)p->pid);
                    kill(p->pid, SIGKILL);
                    p->stop_deadline_ms = now + 5000;
                }
            }
            break;

        case ST_DORMANT:
            break;
    }
}

/* ── CLI / startup / shutdown ───────────────────────────────────────── */

static void print_version(void) {
    printf("gatekeeper-lite v%s\n", GATEKEEPER_VERSION);
}

static void print_help(void) {
    printf(
        "Usage: gatekeeper-lite [options] <config.json>\n"
        "       gatekeeper-lite -                  # read config from stdin\n\n"
        "Options:\n"
        "  -h, --help      show this help\n"
        "  --version       show version\n\n"
        "Litecore supports simple mode only: listens, serves a wait page,\n"
        "launches the backend on first connection, then releases the port.\n"
        "Supported fields: name, enabled, listen, command, group, delay,\n"
        "refresh_seconds, retry_seconds, max_retry_seconds, auto_restart,\n"
        "launch_on_start, idle_minutes. Other fields are ignored with a warning.\n\n"
        "Example:\n"
        "{\n"
        "  \"ports\": [\n"
        "    { \"listen\": \":3000\", \"command\": \"./app --port 3000\" }\n"
        "  ]\n"
        "}\n");
}

/* Separate simpler group builder used by main (kept explicit). */
static int build_groups(LiteConfig *cfg) {
    /* count groups */
    size_t ng = 0;
    for (size_t i = 0; i < cfg->count; i++) {
        if (!cfg->ports[i].group || !cfg->ports[i].group[0]) continue;
        ng++;
    }
    if (ng == 0) return 1;
    g_groups = calloc(ng, sizeof(Group));
    if (!g_groups) return 0;
    char **group_cmds = calloc(ng, sizeof(char *));
    if (!group_cmds) return 0;

    for (size_t i = 0; i < cfg->count; i++) {
        const char *gname = cfg->ports[i].group;
        if (!gname || !gname[0]) continue;
        int found = -1;
        for (size_t k = 0; k < g_group_count; k++) {
            if (strcmp(g_groups[k].name, gname) == 0) {
                found = (int)k;
                break;
            }
        }
        if (found < 0) {
            if (g_group_count >= ng) break;
            g_groups[g_group_count].name = strdup(gname);
            if (!g_groups[g_group_count].name) return 0;
            group_cmds[g_group_count] = strdup(cfg->ports[i].command);
            if (!group_cmds[g_group_count]) return 0;
            g_groups[g_group_count].launched = 0;
            found = (int)g_group_count;
            g_group_count++;
        } else if (strcmp(group_cmds[found], cfg->ports[i].command) != 0) {
            fprintf(stderr, "错误: 组 '%s' 中的端口 command 不一致\n", gname);
            for (size_t k = 0; k < g_group_count; k++) free(group_cmds[k]);
            free(group_cmds);
            return 0;
        }
    }
    for (size_t k = 0; k < g_group_count; k++) free(group_cmds[k]);
    free(group_cmds);
    return 1;
}

static int group_index_of(const char *name) {
    if (!name || !name[0]) return -1;
    for (size_t k = 0; k < g_group_count; k++) {
        if (strcmp(g_groups[k].name, name) == 0) return (int)k;
    }
    return -1;
}

static void shutdown_backends(void) {
    long long deadline = now_ms() + KILL_GRACE_MS;
    int any = 0;
    for (size_t i = 0; i < g_port_count; i++) {
        if (g_ports[i].pid > 0) {
            kill(g_ports[i].pid, SIGTERM);
            any = 1;
        }
    }
    while (any && now_ms() < deadline) {
        any = 0;
        for (size_t i = 0; i < g_port_count; i++) {
            if (g_ports[i].pid > 0) {
                int st = 0;
                if (waitpid(g_ports[i].pid, &st, WNOHANG) == g_ports[i].pid) {
                    g_ports[i].pid = 0;
                } else {
                    any = 1;
                }
            }
        }
        if (any) usleep(50000);
    }
    for (size_t i = 0; i < g_port_count; i++) {
        if (g_ports[i].pid > 0) {
            kill(g_ports[i].pid, SIGKILL);
        }
    }
    long long kill_deadline = now_ms() + 5000;
    for (;;) {
        any = 0;
        for (size_t i = 0; i < g_port_count; i++) {
            if (g_ports[i].pid > 0) {
                int st = 0;
                if (waitpid(g_ports[i].pid, &st, WNOHANG) == g_ports[i].pid) {
                    g_ports[i].pid = 0;
                } else {
                    any = 1;
                }
            }
        }
        if (!any || now_ms() >= kill_deadline) break;
        usleep(20000);
    }
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    const char *config_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_help();
            return 0;
        }
        if (strcmp(argv[i], "--version") == 0) {
            print_version();
            return 0;
        }
        if (argv[i][0] != '-') {
            if (!config_path) config_path = argv[i];
            continue;
        }
        if (strcmp(argv[i], "-") == 0) {
            config_path = "-";
            continue;
        }
        fprintf(stderr, "错误: 未知选项 %s\n", argv[i]);
        print_help();
        return 1;
    }
    if (!config_path) {
        print_help();
        return 1;
    }

    LiteConfig cfg;
    if (!lite_config_load(config_path, &cfg)) return 1;
    if (cfg.count == 0) {
        fprintf(stderr, "错误: 没有有效的端口配置\n");
        lite_config_free(&cfg);
        return 1;
    }

    if (!build_groups(&cfg)) {
        lite_config_free(&cfg);
        return 1;
    }

    g_ports = calloc(cfg.count, sizeof(Port));
    if (!g_ports) {
        lite_config_free(&cfg);
        return 1;
    }

    size_t kept = 0;
    for (size_t i = 0; i < cfg.count; i++) {
        LitePortConfig *pc = &cfg.ports[i];
        Port tmp;
        memset(&tmp, 0, sizeof(tmp));
        int fam = parse_addr(pc->listen_addr, &tmp.addr, &tmp.addrlen, &tmp.local_port);
        if (fam == 0) {
            fprintf(stderr, "警告: 端口[%zu] 无效地址: %s，跳过\n", i, pc->listen_addr);
            continue;
        }
        tmp.cfg = *pc;
        tmp.family = fam;
        tmp.group_idx = group_index_of(pc->group);
        tmp.listen_fd = -1;
        tmp.state = ST_BIND_WAIT;
        tmp.next_action_ms = now_ms();
        tmp.retry_cur = clamp_retry(pc->retry_seconds);
        g_ports[kept++] = tmp;
        /* Ownership of strings moved into g_ports[kept-1]; detach from cfg. */
        pc->name = NULL;
        pc->listen_addr = NULL;
        pc->command = NULL;
        pc->group = NULL;
    }
    g_port_count = kept;
    lite_config_free(&cfg);

    if (g_port_count == 0) {
        fprintf(stderr, "错误: 没有有效的端口配置\n");
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    fprintf(stderr, "门卫程序启动，管理 %zu 个端口:\n", g_port_count);
    for (size_t i = 0; i < g_port_count; i++) {
        fprintf(stderr, "  %s -> \"%s\"\n",
                g_ports[i].cfg.listen_addr, g_ports[i].cfg.command);
    }

    struct pollfd *pfds = calloc(g_port_count, sizeof(struct pollfd));
    size_t *pfd_idx = calloc(g_port_count, sizeof(size_t));
    if (!pfds || !pfd_idx) {
        fprintf(stderr, "错误: 内存不足\n");
        return 1;
    }

    while (!g_stop) {
        long long now = now_ms();
        long long wake = now + 1000;
        size_t nfds = 0;

        for (size_t i = 0; i < g_port_count; i++) {
            Port *p = &g_ports[i];
            if (p->state == ST_LISTENING && p->listen_fd >= 0) {
                pfds[nfds].fd = p->listen_fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                pfd_idx[nfds] = i;
                nfds++;
            }
            switch (p->state) {
                case ST_BIND_WAIT:
                    if (p->next_action_ms < wake) wake = p->next_action_ms;
                    break;
                case ST_STARTING:
                    if (p->next_probe_ms < wake) wake = p->next_probe_ms;
                    if (p->start_deadline_ms < wake) wake = p->start_deadline_ms;
                    break;
                case ST_RUNNING:
                    if (now + CHILD_POLL_MS < wake) wake = now + CHILD_POLL_MS;
                    if (p->cfg.idle_minutes > 0 && p->next_idle_sample_ms < wake)
                        wake = p->next_idle_sample_ms;
                    break;
                case ST_STOPPING:
                    if (now + 200 < wake) wake = now + 200;
                    if (p->stop_deadline_ms < wake) wake = p->stop_deadline_ms;
                    break;
                default:
                    break;
            }
        }
        int timeout = (int)(wake - now);
        if (timeout < 0) timeout = 0;
        if (timeout > 1000) timeout = 1000;

        int rc = poll(pfds, (nfds_t)nfds, timeout);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc > 0) {
            for (size_t k = 0; k < nfds; k++) {
                if (!(pfds[k].revents & POLLIN)) continue;
                size_t idx = pfd_idx[k];
                Port *p = &g_ports[idx];
                if (p->state == ST_LISTENING && p->listen_fd == pfds[k].fd) {
                    handle_connection(idx);
                }
            }
        }

        now = now_ms();
        for (size_t i = 0; i < g_port_count; i++) {
            if (g_stop) break;
            process_port_timers(i, now);
        }
    }

    for (size_t i = 0; i < g_port_count; i++) close_listener(&g_ports[i]);
    shutdown_backends();
    fprintf(stderr, "门卫程序退出\n");

    free(pfds);
    free(pfd_idx);
    for (size_t i = 0; i < g_port_count; i++) {
        free(g_ports[i].cfg.name);
        free(g_ports[i].cfg.listen_addr);
        free(g_ports[i].cfg.command);
        free(g_ports[i].cfg.group);
    }
    free(g_ports);
    for (size_t k = 0; k < g_group_count; k++) free(g_groups[k].name);
    free(g_groups);
    return 0;
}
