#define _POSIX_C_SOURCE 200809L

#include "flagsmith.h"

#include <ctype.h>
#include <curl/curl.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>

#define DEFAULT_API_URL     "http://localhost:8000/api/v1/flags/"
#define MAX_HTTP_BODY_BYTES (512U * 1024U)
#define POLL_INTERVAL_SEC   1

typedef struct {
    char *data;
    size_t size;
    size_t capacity;
} HttpBuffer;

typedef struct {
    char name[FLAGSMITH_MAX_NAME_LEN];
    char value[FLAGSMITH_MAX_VAL_LEN];
    bool enabled;
} ParsedFlag;

static FlagsmithShmRegion *g_shm = NULL;
static pthread_mutex_t g_write_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool g_running = true;
static atomic_bool g_force_offline = false;

static char g_api_url[512];
static char g_env_key[256];

/* --- Signal Handling --- */

static void handle_sigint(int sig) {
    (void)sig;
    atomic_store_explicit(&g_running, false, memory_order_release);
}

/* --- Minimal .env Loader (if env vars aren't already exported) --- */

static void trim_whitespace(char *str) {
    char *start = str;
    while (*start && isspace((unsigned char)*start)) {
        start++;
    }
    if (start != str) {
        memmove(str, start, strlen(start) + 1);
    }
    size_t len = strlen(str);
    while (len > 0 && isspace((unsigned char)str[len - 1])) {
        str[--len] = '\0';
    }
}

static void load_dotenv_fallback(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) {
        return;
    }

    char line[1024];
    while (fgets(line, sizeof(line), fp) != NULL) {
        trim_whitespace(line);
        if (line[0] == '\0' || line[0] == '#') {
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim_whitespace(key);
        trim_whitespace(val);

        size_t vlen = strlen(val);
        if (vlen >= 2 && ((val[0] == '"' && val[vlen - 1] == '"') ||
                          (val[0] == '\'' && val[vlen - 1] == '\''))) {
            val[vlen - 1] = '\0';
            val++;
        }

        if (getenv(key) == NULL) {
            setenv(key, val, 0);
        }
    }
    fclose(fp);
}

/* --- Zero-Dependency Bounded JSON Parser for Flagsmith /api/v1/flags/ --- */

static const char *skip_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
        p++;
    }
    return p;
}

static const char *parse_json_string(const char *p, const char *end, char *out, size_t out_sz) {
    if (p >= end || *p != '"') {
        return NULL;
    }
    p++; /* skip opening quote */

    size_t idx = 0;
    while (p < end) {
        char c = *p++;
        if (c == '"') {
            if (out && out_sz > 0) {
                out[idx] = '\0';
            }
            return p;
        }
        if (c == '\\') {
            if (p >= end) {
                return NULL;
            }
            char esc = *p++;
            switch (esc) {
                case '"':  c = '"';  break;
                case '\\': c = '\\'; break;
                case '/':  c = '/';  break;
                case 'b':  c = '\b'; break;
                case 'f':  c = '\f'; break;
                case 'n':  c = '\n'; break;
                case 'r':  c = '\r'; break;
                case 't':  c = '\t'; break;
                case 'u':
                    if (end - p < 4) {
                        return NULL;
                    }
                    p += 4;
                    c = '?';
                    break;
                default:
                    c = esc;
                    break;
            }
        }
        if (out && out_sz > 1 && idx < out_sz - 1) {
            out[idx++] = c;
        }
    }
    return NULL;
}

static const char *skip_json_value(const char *p, const char *end) {
    p = skip_ws(p, end);
    if (p >= end) {
        return NULL;
    }

    if (*p == '"') {
        return parse_json_string(p, end, NULL, 0);
    }
    if (*p == '{' || *p == '[') {
        char open_ch = *p;
        char close_ch = (open_ch == '{') ? '}' : ']';
        int depth = 1;
        p++;
        while (p < end && depth > 0) {
            if (*p == '"') {
                p = parse_json_string(p, end, NULL, 0);
                if (!p) {
                    return NULL;
                }
                continue;
            }
            if (*p == open_ch) {
                depth++;
            } else if (*p == close_ch) {
                depth--;
            }
            p++;
        }
        return (depth == 0) ? p : NULL;
    }

    /* Primitive (number, boolean, null) */
    while (p < end && *p != ',' && *p != '}' && *p != ']' &&
           !isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

static const char *parse_feature_object(const char *p, const char *end,
                                        char *name_out, size_t name_sz) {
    p = skip_ws(p, end);
    if (p >= end || *p != '{') {
        return skip_json_value(p, end);
    }
    p++; /* skip '{' */

    while (p < end) {
        p = skip_ws(p, end);
        if (p < end && *p == '}') {
            return p + 1;
        }

        char key[64];
        p = parse_json_string(p, end, key, sizeof(key));
        if (!p) {
            return NULL;
        }

        p = skip_ws(p, end);
        if (p >= end || *p != ':') {
            return NULL;
        }
        p = skip_ws(p + 1, end);

        if (strcmp(key, "name") == 0 && p < end && *p == '"') {
            p = parse_json_string(p, end, name_out, name_sz);
        } else {
            p = skip_json_value(p, end);
        }
        if (!p) {
            return NULL;
        }

        p = skip_ws(p, end);
        if (p < end && *p == ',') {
            p++;
        } else if (p < end && *p == '}') {
            return p + 1;
        } else {
            return NULL;
        }
    }
    return NULL;
}

static const char *parse_flag_item(const char *p, const char *end, ParsedFlag *out_flag) {
    memset(out_flag, 0, sizeof(*out_flag));

    p = skip_ws(p, end);
    if (p >= end || *p != '{') {
        return NULL;
    }
    p++; /* skip '{' */

    while (p < end) {
        p = skip_ws(p, end);
        if (p < end && *p == '}') {
            return p + 1;
        }

        char key[64];
        p = parse_json_string(p, end, key, sizeof(key));
        if (!p) {
            return NULL;
        }

        p = skip_ws(p, end);
        if (p >= end || *p != ':') {
            return NULL;
        }
        p = skip_ws(p + 1, end);

        if (strcmp(key, "feature") == 0) {
            p = parse_feature_object(p, end, out_flag->name, sizeof(out_flag->name));
        } else if (strcmp(key, "enabled") == 0) {
            if ((size_t)(end - p) >= 4 && strncmp(p, "true", 4) == 0) {
                out_flag->enabled = true;
                p += 4;
            } else if ((size_t)(end - p) >= 5 && strncmp(p, "false", 5) == 0) {
                out_flag->enabled = false;
                p += 5;
            } else {
                p = skip_json_value(p, end);
            }
        } else if (strcmp(key, "feature_state_value") == 0) {
            if ((size_t)(end - p) >= 4 && strncmp(p, "null", 4) == 0) {
                out_flag->value[0] = '\0';
                p += 4;
            } else if (p < end && *p == '"') {
                p = parse_json_string(p, end, out_flag->value, sizeof(out_flag->value));
            } else {
                const char *start = p;
                p = skip_json_value(p, end);
                if (p && p > start) {
                    size_t len = (size_t)(p - start);
                    if (len >= sizeof(out_flag->value)) {
                        len = sizeof(out_flag->value) - 1;
                    }
                    memcpy(out_flag->value, start, len);
                    out_flag->value[len] = '\0';
                }
            }
        } else {
            p = skip_json_value(p, end);
        }

        if (!p) {
            return NULL;
        }

        p = skip_ws(p, end);
        if (p < end && *p == ',') {
            p++;
        } else if (p < end && *p == '}') {
            return p + 1;
        } else {
            return NULL;
        }
    }
    return NULL;
}

static int parse_flags_array(const char *json, size_t len, ParsedFlag *out_flags,
                             uint32_t max_flags, uint32_t *out_count) {
    const char *p = json;
    const char *end = json + len;
    *out_count = 0;

    p = skip_ws(p, end);
    if (p >= end || *p != '[') {
        return -1;
    }
    p++; /* skip '[' */

    while (p < end) {
        p = skip_ws(p, end);
        if (p < end && *p == ']') {
            return 0;
        }

        ParsedFlag item;
        p = parse_flag_item(p, end, &item);
        if (!p) {
            return -1;
        }

        if (item.name[0] != '\0' && *out_count < max_flags) {
            out_flags[*out_count] = item;
            (*out_count)++;
        }

        p = skip_ws(p, end);
        if (p < end && *p == ',') {
            p++;
        } else if (p < end && *p == ']') {
            return 0;
        } else {
            return -1;
        }
    }
    return -1;
}

/* --- Shared Memory Seqlock Writers --- */

static inline bool compute_effective_state(bool remote_enabled, int8_t override_state) {
    if (override_state == FLAGSMITH_OVERRIDE_ON) {
        return true;
    }
    if (override_state == FLAGSMITH_OVERRIDE_OFF) {
        return false;
    }
    return remote_enabled;
}

static void shm_begin_write(void) {
    uint64_t seq = atomic_load_explicit(&g_shm->seq, memory_order_relaxed);
    atomic_store_explicit(&g_shm->seq, seq + 1ULL, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);
}

static void shm_end_write(void) {
    atomic_thread_fence(memory_order_release);
    uint64_t seq = atomic_load_explicit(&g_shm->seq, memory_order_relaxed);
    atomic_store_explicit(&g_shm->seq, seq + 1ULL, memory_order_release);
}

static void shm_apply_remote_flags(const ParsedFlag *flags, uint32_t count) {
    pthread_mutex_lock(&g_write_lock);

    /* Preserve any active local developer overrides across sync cycles */
    char old_names[FLAGSMITH_MAX_FLAGS][FLAGSMITH_MAX_NAME_LEN];
    int8_t old_overrides[FLAGSMITH_MAX_FLAGS];
    uint32_t old_count = g_shm->count;
    if (old_count > FLAGSMITH_MAX_FLAGS) {
        old_count = FLAGSMITH_MAX_FLAGS;
    }
    for (uint32_t i = 0; i < old_count; ++i) {
        memcpy(old_names[i], g_shm->entries[i].name, FLAGSMITH_MAX_NAME_LEN);
        old_overrides[i] = g_shm->entries[i].override_state;
    }

    shm_begin_write();

    uint32_t new_count = (count > FLAGSMITH_MAX_FLAGS) ? FLAGSMITH_MAX_FLAGS : count;
    g_shm->count = new_count;

    for (uint32_t i = 0; i < new_count; ++i) {
        FlagEntry *dst = &g_shm->entries[i];
        memset(dst, 0, sizeof(*dst));

        memcpy(dst->name, flags[i].name, FLAGSMITH_MAX_NAME_LEN);
        dst->name[FLAGSMITH_MAX_NAME_LEN - 1] = '\0';

        memcpy(dst->value, flags[i].value, FLAGSMITH_MAX_VAL_LEN);
        dst->value[FLAGSMITH_MAX_VAL_LEN - 1] = '\0';

        dst->remote_enabled = flags[i].enabled;
        dst->override_state = FLAGSMITH_OVERRIDE_NONE;

        for (uint32_t j = 0; j < old_count; ++j) {
            if (strncmp(old_names[j], dst->name, FLAGSMITH_MAX_NAME_LEN) == 0) {
                dst->override_state = old_overrides[j];
                break;
            }
        }

        dst->effective_enabled = compute_effective_state(dst->remote_enabled, dst->override_state);
    }

    shm_end_write();

    atomic_store_explicit(&g_shm->last_sync_ts, (uint64_t)time(NULL), memory_order_release);
    atomic_store_explicit(&g_shm->server_reachable, true, memory_order_release);

    pthread_mutex_unlock(&g_write_lock);
}

static bool shm_set_override(const char *flag_name, int8_t override_state) {
    bool found = false;
    pthread_mutex_lock(&g_write_lock);
    shm_begin_write();

    uint32_t count = g_shm->count;
    for (uint32_t i = 0; i < count; ++i) {
        if (strncmp(g_shm->entries[i].name, flag_name, FLAGSMITH_MAX_NAME_LEN) == 0) {
            g_shm->entries[i].override_state = override_state;
            g_shm->entries[i].effective_enabled =
                compute_effective_state(g_shm->entries[i].remote_enabled, override_state);
            found = true;
            break;
        }
    }

    shm_end_write();
    pthread_mutex_unlock(&g_write_lock);
    return found;
}

static void shm_reset_all_overrides(void) {
    pthread_mutex_lock(&g_write_lock);
    shm_begin_write();

    uint32_t count = g_shm->count;
    for (uint32_t i = 0; i < count; ++i) {
        g_shm->entries[i].override_state = FLAGSMITH_OVERRIDE_NONE;
        g_shm->entries[i].effective_enabled = g_shm->entries[i].remote_enabled;
    }

    shm_end_write();
    pthread_mutex_unlock(&g_write_lock);
}

/* --- libcurl Polling Thread --- */

static size_t curl_write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    size_t realsize = size * nmemb;
    HttpBuffer *buf = (HttpBuffer *)userp;

    if (buf->size + realsize + 1 > MAX_HTTP_BODY_BYTES) {
        return 0; /* Abort oversized payload */
    }

    if (buf->size + realsize + 1 > buf->capacity) {
        size_t new_cap = (buf->capacity == 0) ? 8192 : buf->capacity * 2;
        while (new_cap < buf->size + realsize + 1) {
            new_cap *= 2;
        }
        char *ptr = realloc(buf->data, new_cap);
        if (!ptr) {
            return 0;
        }
        buf->data = ptr;
        buf->capacity = new_cap;
    }

    memcpy(buf->data + buf->size, contents, realsize);
    buf->size += realsize;
    buf->data[buf->size] = '\0';
    return realsize;
}

static void *poller_thread_fn(void *arg) {
    (void)arg;

    CURL *curl = curl_easy_init();
    if (!curl) {
        fprintf(stderr, "[flagsmithd] FATAL: curl_easy_init failed\n");
        atomic_store_explicit(&g_running, false, memory_order_release);
        return NULL;
    }

    char auth_header[320];
    snprintf(auth_header, sizeof(auth_header), "X-Environment-Key: %s", g_env_key);

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, auth_header);
    headers = curl_slist_append(headers, "Accept: application/json");

    HttpBuffer body = {0};
    ParsedFlag parsed[FLAGSMITH_MAX_FLAGS];
    bool prev_reachable = true;

    curl_easy_setopt(curl, CURLOPT_URL, g_api_url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 800L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 1500L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    while (atomic_load_explicit(&g_running, memory_order_acquire)) {
        if (atomic_load_explicit(&g_force_offline, memory_order_acquire)) {
            atomic_store_explicit(&g_shm->server_reachable, false, memory_order_release);
        } else {
            body.size = 0;
            if (body.data) {
                body.data[0] = '\0';
            }

            CURLcode res = curl_easy_perform(curl);
            long http_code = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

            if (res == CURLE_OK && http_code == 200 && body.data != NULL) {
                uint32_t count = 0;
                if (parse_flags_array(body.data, body.size, parsed,
                                      FLAGSMITH_MAX_FLAGS, &count) == 0) {
                    shm_apply_remote_flags(parsed, count);
                    if (!prev_reachable) {
                        printf("\n[sync] Connection to Flagsmith restored (%u flags synced).\n> ", count);
                        fflush(stdout);
                        prev_reachable = true;
                    }
                }
            } else {
                atomic_store_explicit(&g_shm->server_reachable, false, memory_order_release);
                if (prev_reachable) {
                    printf("\n[sync] WARNING: Flagsmith unreachable (%s, HTTP %ld). Serving cached SHM state.\n> ",
                           curl_easy_strerror(res), http_code);
                    fflush(stdout);
                    prev_reachable = false;
                }
            }
        }

        for (int i = 0; i < POLL_INTERVAL_SEC * 10; ++i) {
            if (!atomic_load_explicit(&g_running, memory_order_acquire)) {
                break;
            }
            struct timespec ts = {0, 100000000L}; /* 100 ms */
            nanosleep(&ts, NULL);
        }
    }

    free(body.data);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return NULL;
}

/* --- Interactive CLI --- */

static void print_help(void) {
    printf("Commands:\n"
           "  list               Show synced flags, remote states, overrides, and active values\n"
           "  on <flag_name>     Force-enable a flag locally in /dev/shm\n"
           "  off <flag_name>    Force-disable a flag locally in /dev/shm\n"
           "  reset <flag_name>  Clear local override and revert to Flagsmith state\n"
           "  reset all          Clear all local overrides\n"
           "  offline            Simulate Flagsmith server outage (test SHM resilience)\n"
           "  online             Resume live Flagsmith API polling\n"
           "  help               Show this command list\n"
           "  quit               Clean shutdown and unlink /dev/shm%s\n",
           FLAGSMITH_SHM_NAME);
}

static void print_flags_table(void) {
    pthread_mutex_lock(&g_write_lock);

    uint64_t last_sync = atomic_load_explicit(&g_shm->last_sync_ts, memory_order_acquire);
    bool reachable = atomic_load_explicit(&g_shm->server_reachable, memory_order_acquire);
    bool sim_offline = atomic_load_explicit(&g_force_offline, memory_order_acquire);

    printf("\nStatus: %s | Last Sync Epoch: %llu | Total Flags: %u\n",
           sim_offline ? "SIMULATED_OFFLINE" : (reachable ? "ONLINE" : "DEGRADED_CACHED"),
           (unsigned long long)last_sync,
           g_shm->count);

    printf("%-28s %-10s %-12s %-10s %s\n",
           "FLAG_NAME", "REMOTE", "OVERRIDE", "ACTIVE", "VALUE");
    printf("--------------------------------------------------------------------------------\n");

    for (uint32_t i = 0; i < g_shm->count; ++i) {
        const FlagEntry *e = &g_shm->entries[i];
        const char *ovr = "NONE";
        if (e->override_state == FLAGSMITH_OVERRIDE_ON) {
            ovr = "FORCED_ON";
        } else if (e->override_state == FLAGSMITH_OVERRIDE_OFF) {
            ovr = "FORCED_OFF";
        }

        printf("%-28s %-10s %-12s %-10s %s\n",
               e->name,
               e->remote_enabled ? "true" : "false",
               ovr,
               e->effective_enabled ? "ENABLED" : "DISABLED",
               e->value[0] != '\0' ? e->value : "(null)");
    }
    printf("\n");

    pthread_mutex_unlock(&g_write_lock);
}

int main(void) {
    load_dotenv_fallback(".env");

    const char *env_url = getenv("FLAGSMITH_API_URL");
    const char *env_key = getenv("FLAGSMITH_ENV_KEY");

    if (env_key == NULL || env_key[0] == '\0') {
        fprintf(stderr, "ERROR: FLAGSMITH_ENV_KEY is not set.\n"
                        "Export FLAGSMITH_ENV_KEY or add it to .env (see .env.example).\n");
        return EXIT_FAILURE;
    }

    snprintf(g_api_url, sizeof(g_api_url), "%s",
             (env_url && env_url[0] != '\0') ? env_url : DEFAULT_API_URL);
    snprintf(g_env_key, sizeof(g_env_key), "%s", env_key);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigint;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    curl_global_init(CURL_GLOBAL_DEFAULT);

    int shm_fd = shm_open(FLAGSMITH_SHM_NAME, O_CREAT | O_RDWR, 0644);
    if (shm_fd < 0) {
        perror("shm_open");
        curl_global_cleanup();
        return EXIT_FAILURE;
    }

    if (ftruncate(shm_fd, (off_t)sizeof(FlagsmithShmRegion)) < 0) {
        perror("ftruncate");
        close(shm_fd);
        shm_unlink(FLAGSMITH_SHM_NAME);
        curl_global_cleanup();
        return EXIT_FAILURE;
    }

    void *addr = mmap(NULL, sizeof(FlagsmithShmRegion), PROT_READ | PROT_WRITE,
                      MAP_SHARED, shm_fd, 0);
    close(shm_fd);

    if (addr == MAP_FAILED) {
        perror("mmap");
        shm_unlink(FLAGSMITH_SHM_NAME);
        curl_global_cleanup();
        return EXIT_FAILURE;
    }

    g_shm = (FlagsmithShmRegion *)addr;
    memset(g_shm, 0, sizeof(FlagsmithShmRegion));
    g_shm->magic = FLAGSMITH_SHM_MAGIC;
    g_shm->version = FLAGSMITH_SHM_VERSION;
    atomic_init(&g_shm->seq, 0ULL);
    atomic_init(&g_shm->last_sync_ts, 0ULL);
    atomic_init(&g_shm->server_reachable, false);

    pthread_t poller_tid;
    if (pthread_create(&poller_tid, NULL, poller_thread_fn, NULL) != 0) {
        perror("pthread_create");
        munmap(g_shm, sizeof(FlagsmithShmRegion));
        shm_unlink(FLAGSMITH_SHM_NAME);
        curl_global_cleanup();
        return EXIT_FAILURE;
    }

    printf("================================================================\n"
           " flagsmithd sidecar daemon running\n"
           " Endpoint : %s\n"
           " SHM Path : /dev/shm%s (%zu bytes)\n"
           "================================================================\n",
           g_api_url, FLAGSMITH_SHM_NAME, sizeof(FlagsmithShmRegion));
    print_help();

    char line[256];
    while (atomic_load_explicit(&g_running, memory_order_acquire)) {
        printf("> ");
        fflush(stdout);

        if (fgets(line, sizeof(line), stdin) == NULL) {
            break;
        }
        trim_whitespace(line);
        if (line[0] == '\0') {
            continue;
        }

        if (strcmp(line, "list") == 0) {
            print_flags_table();
        } else if (strcmp(line, "help") == 0) {
            print_help();
        } else if (strcmp(line, "offline") == 0) {
            atomic_store_explicit(&g_force_offline, true, memory_order_release);
            atomic_store_explicit(&g_shm->server_reachable, false, memory_order_release);
            printf("[cli] Simulated offline mode ENABLED. Serving last-known-good SHM state.\n");
        } else if (strcmp(line, "online") == 0) {
            atomic_store_explicit(&g_force_offline, false, memory_order_release);
            printf("[cli] Live Flagsmith polling RESUMED.\n");
        } else if (strcmp(line, "quit") == 0 || strcmp(line, "exit") == 0) {
            atomic_store_explicit(&g_running, false, memory_order_release);
            break;
        } else if (strncmp(line, "on ", 3) == 0) {
            char *flag = line + 3;
            trim_whitespace(flag);
            if (shm_set_override(flag, FLAGSMITH_OVERRIDE_ON)) {
                printf("[cli] Override set: '%s' -> FORCED_ON\n", flag);
            } else {
                printf("[cli] Flag '%s' not found in SHM.\n", flag);
            }
        } else if (strncmp(line, "off ", 4) == 0) {
            char *flag = line + 4;
            trim_whitespace(flag);
            if (shm_set_override(flag, FLAGSMITH_OVERRIDE_OFF)) {
                printf("[cli] Override set: '%s' -> FORCED_OFF\n", flag);
            } else {
                printf("[cli] Flag '%s' not found in SHM.\n", flag);
            }
        } else if (strncmp(line, "reset ", 6) == 0) {
            char *arg = line + 6;
            trim_whitespace(arg);
            if (strcmp(arg, "all") == 0) {
                shm_reset_all_overrides();
                printf("[cli] All local overrides cleared.\n");
            } else if (shm_set_override(arg, FLAGSMITH_OVERRIDE_NONE)) {
                printf("[cli] Override cleared for '%s'. Reverted to Flagsmith state.\n", arg);
            } else {
                printf("[cli] Flag '%s' not found in SHM.\n", arg);
            }
        } else {
            printf("[cli] Unknown command '%s'. Type 'help' for options.\n", line);
        }
    }

    atomic_store_explicit(&g_running, false, memory_order_release);
    pthread_join(poller_tid, NULL);

    munmap(g_shm, sizeof(FlagsmithShmRegion));
    shm_unlink(FLAGSMITH_SHM_NAME);
    curl_global_cleanup();

    printf("\n[flagsmithd] Shutdown complete. Removed /dev/shm%s.\n", FLAGSMITH_SHM_NAME);
    return EXIT_SUCCESS;
}
