#define _POSIX_C_SOURCE 200809L

#include "flagsmith.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BENCH_ITERATIONS 1000000ULL

static volatile sig_atomic_t g_keep_running = 1;

static void on_signal(int sig) {
    (void)sig;
    g_keep_running = 0;
}

static uint64_t now_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int run_benchmark(const char *flag_name) {
    char val_buf[FLAGSMITH_MAX_VAL_LEN];
    volatile bool sink_bool = false;
    volatile size_t sink_len = 0;

    /* Warm up CPU caches & TLB */
    for (uint64_t i = 0; i < 10000ULL; ++i) {
        sink_bool ^= flagsmith_is_enabled(flag_name, false);
    }

    uint64_t t0 = now_monotonic_ns();
    for (uint64_t i = 0; i < BENCH_ITERATIONS; ++i) {
        sink_bool ^= flagsmith_is_enabled(flag_name, false);
    }
    uint64_t t1 = now_monotonic_ns();

    uint64_t t2 = now_monotonic_ns();
    for (uint64_t i = 0; i < BENCH_ITERATIONS; ++i) {
        if (flagsmith_get_value(flag_name, val_buf, sizeof(val_buf))) {
            sink_len += (size_t)(unsigned char)val_buf[0];
        }
    }
    uint64_t t3 = now_monotonic_ns();

    double bool_total_ms = (double)(t1 - t0) / 1e6;
    double bool_ns_per_op = (double)(t1 - t0) / (double)BENCH_ITERATIONS;
    double bool_ops_per_sec = (double)BENCH_ITERATIONS / ((double)(t1 - t0) / 1e9);

    double val_total_ms = (double)(t3 - t2) / 1e6;
    double val_ns_per_op = (double)(t3 - t2) / (double)BENCH_ITERATIONS;
    double val_ops_per_sec = (double)BENCH_ITERATIONS / ((double)(t3 - t2) / 1e9);

    (void)sink_bool;
    (void)sink_len;

    printf("================================================================\n"
           " libflagsmith-c Zero-Allocation SHM Benchmark (%llu lookups)\n"
           " Target Flag : %s\n"
           "----------------------------------------------------------------\n"
           " flagsmith_is_enabled() : %7.2f ms total | %6.2f ns/op | %.2f M ops/sec\n"
           " flagsmith_get_value()  : %7.2f ms total | %6.2f ns/op | %.2f M ops/sec\n"
           "================================================================\n",
           (unsigned long long)BENCH_ITERATIONS,
           flag_name,
           bool_total_ms, bool_ns_per_op, bool_ops_per_sec / 1e6,
           val_total_ms, val_ns_per_op, val_ops_per_sec / 1e6);

    return 0;
}

static int run_live_monitor(const char *flag_name) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    printf("================================================================\n"
           " libflagsmith-c Live Application Client\n"
           " Watching primary flag : '%s' (plus 'maintenance_mode')\n"
           " Toggle in Flagsmith UI (:8000) or via flagsmithd CLI.\n"
           " Press Ctrl+C to exit.\n"
           "================================================================\n",
           flag_name);

    bool prev_primary = false;
    bool prev_maint = false;
    bool prev_online = false;
    char prev_val[FLAGSMITH_MAX_VAL_LEN] = {0};
    bool first_pass = true;

    while (g_keep_running) {
        bool primary_on = flagsmith_is_enabled(flag_name, false);
        bool maint_on = flagsmith_is_enabled("maintenance_mode", false);
        bool online = flagsmith_is_server_reachable();

        char cur_val[FLAGSMITH_MAX_VAL_LEN];
        bool has_val = flagsmith_get_value(flag_name, cur_val, sizeof(cur_val));
        if (!has_val) {
            snprintf(cur_val, sizeof(cur_val), "(unset)");
        }

        if (first_pass || primary_on != prev_primary || maint_on != prev_maint ||
            online != prev_online || strcmp(cur_val, prev_val) != 0) {

            time_t now = time(NULL);
            struct tm tm_now;
            localtime_r(&now, &tm_now);
            char ts_buf[32];
            strftime(ts_buf, sizeof(ts_buf), "%H:%M:%S", &tm_now);

            printf("[%s] link=%-7s | %s=%-8s (value=%s) | maintenance_mode=%s\n",
                   ts_buf,
                   online ? "ONLINE" : "CACHED",
                   flag_name,
                   primary_on ? "ENABLED" : "DISABLED",
                   cur_val,
                   maint_on ? "ACTIVE" : "OFF");
            fflush(stdout);

            prev_primary = primary_on;
            prev_maint = maint_on;
            prev_online = online;
            snprintf(prev_val, sizeof(prev_val), "%s", cur_val);
            first_pass = false;
        }

        struct timespec ts = {0, 100000000L}; /* 100 ms */
        nanosleep(&ts, NULL);
    }

    printf("\n[demo] Detached from shared memory.\n");
    return 0;
}

int main(int argc, char **argv) {
    bool bench_mode = false;
    const char *flag_name = "fast_mode";

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--bench") == 0) {
            bench_mode = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: %s [--bench] [flag_name]\n", argv[0]);
            return EXIT_SUCCESS;
        } else {
            flag_name = argv[i];
        }
    }

    if (flagsmith_init() != 0) {
        perror("flagsmith_init (is flagsmithd running?)");
        return EXIT_FAILURE;
    }

    int rc = bench_mode ? run_benchmark(flag_name) : run_live_monitor(flag_name);

    flagsmith_close();
    return rc;
}
