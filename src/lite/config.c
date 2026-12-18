#define _POSIX_C_SOURCE 200809L

#include "lite.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *s;
    size_t len;
    size_t pos;
} Parser;

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static void skip_ws(Parser *p) {
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->s[p->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') p->pos++;
        else break;
    }
}

static bool buf_append(char **buf, size_t *len, size_t *cap, char c) {
    if (*len + 2 > *cap) {
        size_t nc = (*cap) * 2;
        char *nb = realloc(*buf, nc);
        if (!nb) return false;
        *buf = nb;
        *cap = nc;
    }
    (*buf)[(*len)++] = c;
    return true;
}

static bool append_utf8(char **buf, size_t *len, size_t *cap, unsigned long cp) {
    if (cp <= 0x7F) {
        return buf_append(buf, len, cap, (char)cp);
    }
    if (cp <= 0x7FF) {
        return buf_append(buf, len, cap, (char)(0xC0 | (cp >> 6))) &&
               buf_append(buf, len, cap, (char)(0x80 | (cp & 0x3F)));
    }
    if (cp <= 0xFFFF) {
        return buf_append(buf, len, cap, (char)(0xE0 | (cp >> 12))) &&
               buf_append(buf, len, cap, (char)(0x80 | ((cp >> 6) & 0x3F))) &&
               buf_append(buf, len, cap, (char)(0x80 | (cp & 0x3F)));
    }
    if (cp <= 0x10FFFF) {
        return buf_append(buf, len, cap, (char)(0xF0 | (cp >> 18))) &&
               buf_append(buf, len, cap, (char)(0x80 | ((cp >> 12) & 0x3F))) &&
               buf_append(buf, len, cap, (char)(0x80 | ((cp >> 6) & 0x3F))) &&
               buf_append(buf, len, cap, (char)(0x80 | (cp & 0x3F)));
    }
    return false;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_hex4(const char *s, size_t pos, size_t len, unsigned long *out) {
    if (pos + 4 > len) return false;
    unsigned long v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hex_val(s[pos + (size_t)i]);
        if (h < 0) return false;
        v = (v << 4) | (unsigned long)h;
    }
    *out = v;
    return true;
}

/* Parse a JSON string at the current position (must be '"'). Returns false on error. */
static bool parse_string_raw(Parser *p, char **out) {
    skip_ws(p);
    if (p->pos >= p->len || p->s[p->pos] != '"') return false;
    p->pos++;

    size_t cap = 32, n = 0;
    char *buf = malloc(cap);
    if (!buf) return false;

    while (p->pos < p->len) {
        char c = p->s[p->pos++];
        if (c == '"') {
            buf[n] = '\0';
            *out = buf;
            return true;
        }
        if (c == '\\') {
            if (p->pos >= p->len) break;
            char e = p->s[p->pos++];
            switch (e) {
                case '"': c = '"'; break;
                case '\\': c = '\\'; break;
                case '/': c = '/'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                case 'u': {
                    unsigned long cp = 0;
                    if (!parse_hex4(p->s, p->pos, p->len, &cp)) {
                        free(buf);
                        return false;
                    }
                    p->pos += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF &&
                        p->pos + 6 <= p->len &&
                        p->s[p->pos] == '\\' && p->s[p->pos + 1] == 'u') {
                        unsigned long lo = 0;
                        if (parse_hex4(p->s, p->pos + 2, p->len, &lo) &&
                            lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000UL + ((cp - 0xD800UL) << 10) + (lo - 0xDC00UL);
                            p->pos += 6;
                        }
                    }
                    if (!append_utf8(&buf, &n, &cap, cp)) {
                        free(buf);
                        return false;
                    }
                    continue;
                }
                default: c = e; break;
            }
        }
        if (!buf_append(&buf, &n, &cap, c)) {
            free(buf);
            return false;
        }
    }
    free(buf);
    return false;
}

/* 1 = string parsed, 0 = not a string (not consumed), -1 = malformed string */
static int parse_str_field(Parser *p, char **out) {
    skip_ws(p);
    if (p->pos >= p->len || p->s[p->pos] != '"') return 0;
    if (!parse_string_raw(p, out)) return -1;
    return 1;
}

static int parse_num_field(Parser *p, double *out) {
    skip_ws(p);
    if (p->pos >= p->len) return 0;
    char c = p->s[p->pos];
    if (c != '-' && !(c >= '0' && c <= '9')) return 0;
    char *end = NULL;
    errno = 0;
    double v = strtod(p->s + p->pos, &end);
    if (end == p->s + p->pos) return 0;
    p->pos = (size_t)(end - p->s);
    *out = v;
    return 1;
}

static int parse_bool_field(Parser *p, bool *out) {
    skip_ws(p);
    if (p->len - p->pos >= 4 && memcmp(p->s + p->pos, "true", 4) == 0) {
        p->pos += 4;
        *out = true;
        return 1;
    }
    if (p->len - p->pos >= 5 && memcmp(p->s + p->pos, "false", 5) == 0) {
        p->pos += 5;
        *out = false;
        return 1;
    }
    return 0;
}

/* Skip over a JSON string without allocating. */
static bool skip_string_raw(Parser *p) {
    skip_ws(p);
    if (p->pos >= p->len || p->s[p->pos] != '"') return false;
    p->pos++;
    while (p->pos < p->len) {
        char c = p->s[p->pos++];
        if (c == '\\') {
            if (p->pos >= p->len) return false;
            p->pos++;
        } else if (c == '"') {
            return true;
        }
    }
    return false;
}

static bool skip_number(Parser *p) {
    size_t start = p->pos;
    if (p->pos < p->len && p->s[p->pos] == '-') p->pos++;
    if (p->pos >= p->len || !isdigit((unsigned char)p->s[p->pos])) return false;
    while (p->pos < p->len && isdigit((unsigned char)p->s[p->pos])) p->pos++;
    if (p->pos < p->len && p->s[p->pos] == '.') {
        p->pos++;
        if (p->pos >= p->len || !isdigit((unsigned char)p->s[p->pos])) return false;
        while (p->pos < p->len && isdigit((unsigned char)p->s[p->pos])) p->pos++;
    }
    if (p->pos < p->len && (p->s[p->pos] == 'e' || p->s[p->pos] == 'E')) {
        p->pos++;
        if (p->pos < p->len && (p->s[p->pos] == '+' || p->s[p->pos] == '-')) p->pos++;
        if (p->pos >= p->len || !isdigit((unsigned char)p->s[p->pos])) return false;
        while (p->pos < p->len && isdigit((unsigned char)p->s[p->pos])) p->pos++;
    }
    return p->pos > start;
}

static bool skip_value(Parser *p, int depth) {
    if (depth > 64) return false;
    skip_ws(p);
    if (p->pos >= p->len) return false;
    char c = p->s[p->pos];
    if (c == '"') return skip_string_raw(p);
    if (c == '{') {
        p->pos++;
        skip_ws(p);
        if (p->pos < p->len && p->s[p->pos] == '}') {
            p->pos++;
            return true;
        }
        for (;;) {
            if (!skip_string_raw(p)) return false;
            skip_ws(p);
            if (p->pos >= p->len || p->s[p->pos] != ':') return false;
            p->pos++;
            if (!skip_value(p, depth + 1)) return false;
            skip_ws(p);
            if (p->pos >= p->len) return false;
            if (p->s[p->pos] == ',') {
                p->pos++;
                continue;
            }
            if (p->s[p->pos] == '}') {
                p->pos++;
                return true;
            }
            return false;
        }
    }
    if (c == '[') {
        p->pos++;
        skip_ws(p);
        if (p->pos < p->len && p->s[p->pos] == ']') {
            p->pos++;
            return true;
        }
        for (;;) {
            if (!skip_value(p, depth + 1)) return false;
            skip_ws(p);
            if (p->pos >= p->len) return false;
            if (p->s[p->pos] == ',') {
                p->pos++;
                continue;
            }
            if (p->s[p->pos] == ']') {
                p->pos++;
                return true;
            }
            return false;
        }
    }
    if (p->len - p->pos >= 4 && memcmp(p->s + p->pos, "true", 4) == 0) {
        p->pos += 4;
        return true;
    }
    if (p->len - p->pos >= 5 && memcmp(p->s + p->pos, "false", 5) == 0) {
        p->pos += 5;
        return true;
    }
    if (p->len - p->pos >= 4 && memcmp(p->s + p->pos, "null", 4) == 0) {
        p->pos += 4;
        return true;
    }
    if (c == '-' || isdigit((unsigned char)c)) return skip_number(p);
    return false;
}

static void free_port_fields(LitePortConfig *c) {
    free(c->name);
    free(c->listen_addr);
    free(c->command);
    free(c->group);
    c->name = NULL;
    c->listen_addr = NULL;
    c->command = NULL;
    c->group = NULL;
}

static bool warn_ignored(size_t index, const char *key) {
    fprintf(stderr, "警告: 端口[%zu] 字段 '%s' 在 litecore 中不受支持，已忽略\n",
            index, key);
    return true;
}

/* Returns 1 = accepted (out filled), 0 = skipped, -1 = malformed JSON/OOM */
static int parse_port_object(Parser *p, size_t index, LitePortConfig *out) {
    skip_ws(p);
    if (p->pos >= p->len || p->s[p->pos] != '{') return -1;
    p->pos++;

    LitePortConfig c;
    memset(&c, 0, sizeof(c));
    c.delay_ms = 5000;
    c.refresh_seconds = 5;
    c.retry_seconds = 10;
    c.max_retry_seconds = 300;
    c.idle_minutes = 20;

    bool enabled = true;
    bool skip_entry = false;
    char *key = NULL;

    skip_ws(p);
    if (p->pos < p->len && p->s[p->pos] == '}') {
        p->pos++;
        goto done;
    }

    for (;;) {
        key = NULL;
        int kr = parse_str_field(p, &key);
        if (kr != 1) return -1;

        skip_ws(p);
        if (p->pos >= p->len || p->s[p->pos] != ':') {
            free(key);
            free_port_fields(&c);
            return -1;
        }
        p->pos++;

        int r;
        double num = 0;
        bool bv = false;
        char *sv = NULL;

        if (strcmp(key, "name") == 0) {
            r = parse_str_field(p, &sv);
            if (r == 1) {
                free(c.name);
                c.name = sv;
            } else if (r == 0) {
                if (!skip_value(p, 1)) goto malformed;
            } else goto malformed;
        } else if (strcmp(key, "listen") == 0) {
            r = parse_str_field(p, &sv);
            if (r == 1) {
                free(c.listen_addr);
                c.listen_addr = sv;
            } else if (r == 0) {
                if (!skip_value(p, 1)) goto malformed;
            } else goto malformed;
        } else if (strcmp(key, "command") == 0) {
            r = parse_str_field(p, &sv);
            if (r == 1) {
                free(c.command);
                c.command = sv;
            } else if (r == 0) {
                if (!skip_value(p, 1)) goto malformed;
            } else goto malformed;
        } else if (strcmp(key, "group") == 0) {
            r = parse_str_field(p, &sv);
            if (r == 1) {
                free(c.group);
                c.group = sv;
            } else if (r == 0) {
                if (!skip_value(p, 1)) goto malformed;
            } else goto malformed;
        } else if (strcmp(key, "enabled") == 0) {
            r = parse_bool_field(p, &bv);
            if (r == 1) enabled = bv;
            else if (!skip_value(p, 1)) goto malformed;
        } else if (strcmp(key, "auto_restart") == 0) {
            r = parse_bool_field(p, &bv);
            if (r == 1) c.auto_restart = bv;
            else if (!skip_value(p, 1)) goto malformed;
        } else if (strcmp(key, "launch_on_start") == 0) {
            r = parse_bool_field(p, &bv);
            if (r == 1) c.launch_on_start = bv;
            else if (!skip_value(p, 1)) goto malformed;
        } else if (strcmp(key, "delay") == 0) {
            r = parse_num_field(p, &num);
            if (r == 1) c.delay_ms = (int)num;
            else if (!skip_value(p, 1)) goto malformed;
        } else if (strcmp(key, "refresh_seconds") == 0) {
            r = parse_num_field(p, &num);
            if (r == 1) c.refresh_seconds = (int)num;
            else if (!skip_value(p, 1)) goto malformed;
        } else if (strcmp(key, "retry_seconds") == 0) {
            r = parse_num_field(p, &num);
            if (r == 1) c.retry_seconds = (int)num;
            else if (!skip_value(p, 1)) goto malformed;
        } else if (strcmp(key, "max_retry_seconds") == 0) {
            r = parse_num_field(p, &num);
            if (r == 1) c.max_retry_seconds = (int)num;
            else if (!skip_value(p, 1)) goto malformed;
        } else if (strcmp(key, "idle_minutes") == 0) {
            r = parse_num_field(p, &num);
            if (r == 1) c.idle_minutes = (int)num;
            else if (!skip_value(p, 1)) goto malformed;
        } else if (strcmp(key, "mode") == 0) {
            r = parse_str_field(p, &sv);
            if (r == 1) {
                if (strcmp(sv, "simple") != 0) {
                    fprintf(stderr, "警告: 端口[%zu] mode='%s' 不受 litecore 支持，跳过该条目\n",
                            index, sv);
                    skip_entry = true;
                }
                free(sv);
            } else if (r == 0) {
                if (!skip_value(p, 1)) goto malformed;
            } else goto malformed;
        } else if (strcmp(key, "hold_port") == 0) {
            r = parse_bool_field(p, &bv);
            if (r == 1) {
                if (bv) {
                    fprintf(stderr, "警告: 端口[%zu] hold_port=true 不受 litecore 支持，跳过该条目\n",
                            index);
                    skip_entry = true;
                }
            } else if (!skip_value(p, 1)) goto malformed;
        } else if (strcmp(key, "stop_command") == 0 ||
                   strcmp(key, "stack_size") == 0 ||
                   strcmp(key, "monitor") == 0 ||
                   strcmp(key, "protocols") == 0 ||
                   strcmp(key, "auth") == 0 ||
                   strcmp(key, "http_target") == 0) {
            warn_ignored(index, key);
            if (!skip_value(p, 1)) goto malformed;
        } else {
            warn_ignored(index, key);
            if (!skip_value(p, 1)) goto malformed;
        }
        free(key);
        key = NULL;

        skip_ws(p);
        if (p->pos >= p->len) goto malformed_nokey;
        if (p->s[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->s[p->pos] == '}') {
            p->pos++;
            break;
        }
        goto malformed_nokey;
    }

done:
    if (skip_entry || !enabled) {
        if (!skip_entry && !enabled) {
            const char *label = (c.name && c.name[0]) ? c.name : (c.listen_addr ? c.listen_addr : "?");
            fprintf(stderr, "  %s 已禁用，跳过\n", label);
        }
        free_port_fields(&c);
        return 0;
    }
    if (!c.listen_addr || !c.listen_addr[0] || !c.command || !c.command[0]) {
        fprintf(stderr, "警告: 端口[%zu] 配置不完整（缺少 listen 或 command），跳过\n", index);
        free_port_fields(&c);
        return 0;
    }
    if (!c.name || !c.name[0]) {
        free(c.name);
        c.name = xstrdup(c.listen_addr);
        if (!c.name) {
            free_port_fields(&c);
            return -1;
        }
    }
    if (c.group && !c.group[0]) {
        free(c.group);
        c.group = NULL;
    }
    if (c.idle_minutes < 0) c.idle_minutes = 20;
    *out = c;
    return 1;

malformed:
    free(key);
malformed_nokey:
    free_port_fields(&c);
    return -1;
}

static bool config_push(LiteConfig *cfg, const LitePortConfig *c) {
    if (cfg->count == cfg->capacity) {
        size_t nc = cfg->capacity ? cfg->capacity * 2 : 4;
        LitePortConfig *np = realloc(cfg->ports, nc * sizeof(*np));
        if (!np) return false;
        cfg->ports = np;
        cfg->capacity = nc;
    }
    cfg->ports[cfg->count++] = *c;
    return true;
}

static bool parse_ports_array(Parser *p, LiteConfig *cfg) {
    skip_ws(p);
    if (p->pos >= p->len || p->s[p->pos] != '[') return false;
    p->pos++;
    skip_ws(p);
    if (p->pos < p->len && p->s[p->pos] == ']') {
        p->pos++;
        return true;
    }
    size_t index = 0;
    for (;;) {
        LitePortConfig c;
        int r = parse_port_object(p, index++, &c);
        if (r < 0) return false;
        if (r == 1) {
            if (!config_push(cfg, &c)) {
                free_port_fields(&c);
                return false;
            }
        }
        skip_ws(p);
        if (p->pos >= p->len) return false;
        if (p->s[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->s[p->pos] == ']') {
            p->pos++;
            return true;
        }
        return false;
    }
}

static bool parse_root(const char *buf, size_t len, LiteConfig *cfg) {
    Parser p;
    p.s = buf;
    p.len = len;
    p.pos = 0;
    skip_ws(&p);
    if (p.pos >= p.len || p.s[p.pos] != '{') {
        fprintf(stderr, "错误: 配置 JSON 顶层不是对象\n");
        return false;
    }
    p.pos++;
    skip_ws(&p);
    if (p.pos < p.len && p.s[p.pos] == '}') {
        p.pos++;
        return true;
    }
    for (;;) {
        char *key = NULL;
        if (parse_str_field(&p, &key) != 1) {
            fprintf(stderr, "错误: 配置 JSON 格式无效\n");
            return false;
        }
        skip_ws(&p);
        if (p.pos >= p.len || p.s[p.pos] != ':') {
            free(key);
            fprintf(stderr, "错误: 配置 JSON 格式无效\n");
            return false;
        }
        p.pos++;
        skip_ws(&p);
        if (strcmp(key, "ports") == 0) {
            if (!parse_ports_array(&p, cfg)) {
                free(key);
                fprintf(stderr, "错误: 解析 ports 数组失败\n");
                return false;
            }
        } else if (strcmp(key, "control") == 0 || strcmp(key, "system_monitor") == 0) {
            fprintf(stderr, "警告: 顶层字段 '%s' 在 litecore 中不受支持，已忽略\n", key);
            if (!skip_value(&p, 1)) {
                free(key);
                fprintf(stderr, "错误: 配置 JSON 格式无效\n");
                return false;
            }
        } else {
            fprintf(stderr, "警告: 顶层字段 '%s' 未知，已忽略\n", key);
            if (!skip_value(&p, 1)) {
                free(key);
                fprintf(stderr, "错误: 配置 JSON 格式无效\n");
                return false;
            }
        }
        free(key);

        skip_ws(&p);
        if (p.pos >= p.len) {
            fprintf(stderr, "错误: 配置 JSON 格式无效\n");
            return false;
        }
        if (p.s[p.pos] == ',') {
            p.pos++;
            continue;
        }
        if (p.s[p.pos] == '}') {
            p.pos++;
            break;
        }
        fprintf(stderr, "错误: 配置 JSON 格式无效\n");
        return false;
    }
    return true;
}

static char *read_all(FILE *f, size_t *out_len) {
    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        if (len + 1025 > cap) {
            size_t nc = cap * 2;
            char *nb = realloc(buf, nc);
            if (!nb) {
                free(buf);
                return NULL;
            }
            buf = nb;
            cap = nc;
        }
        size_t n = fread(buf + len, 1, 1024, f);
        len += n;
        if (n < 1024) {
            if (ferror(f)) {
                free(buf);
                return NULL;
            }
            break;
        }
    }
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

bool lite_config_load(const char *path, LiteConfig *out) {
    memset(out, 0, sizeof(*out));
    FILE *f = NULL;
    bool is_stdin = (strcmp(path, "-") == 0);
    if (is_stdin) {
        f = stdin;
    } else {
        f = fopen(path, "rb");
        if (!f) {
            fprintf(stderr, "错误: 无法打开配置文件 %s: %s\n", path, strerror(errno));
            return false;
        }
    }
    size_t len = 0;
    char *buf = read_all(f, &len);
    if (!is_stdin) fclose(f);
    if (!buf) {
        fprintf(stderr, "错误: 读取配置失败\n");
        return false;
    }
    bool ok = parse_root(buf, len, out);
    free(buf);
    if (!ok) lite_config_free(out);
    return ok;
}

void lite_config_free(LiteConfig *cfg) {
    if (!cfg) return;
    for (size_t i = 0; i < cfg->count; i++) {
        free_port_fields(&cfg->ports[i]);
    }
    free(cfg->ports);
    cfg->ports = NULL;
    cfg->count = 0;
    cfg->capacity = 0;
}
