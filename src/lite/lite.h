#ifndef GATEKEEPER_LITE_H
#define GATEKEEPER_LITE_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char *name;
    char *listen_addr;
    char *command;
    char *group;
    int delay_ms;
    int refresh_seconds;
    int retry_seconds;
    int max_retry_seconds;
    int idle_minutes;
    bool auto_restart;
    bool launch_on_start;
} LitePortConfig;

typedef struct {
    LitePortConfig *ports;
    size_t count;
    size_t capacity;
} LiteConfig;

/* Load config from a file path, or "-" for stdin. */
bool lite_config_load(const char *path, LiteConfig *out);
void lite_config_free(LiteConfig *cfg);

#endif /* GATEKEEPER_LITE_H */
