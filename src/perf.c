/*
 *  Copyright (c) 2018, INRIA
 *  Copyright (c) 2018, University of Lille
 *  All rights reserved.
 *
 *  Redistribution and use in source and binary forms, with or without
 *  modification, are permitted provided that the following conditions are met:
 *
 *  * Redistributions of source code must retain the above copyright notice, this
 *    list of conditions and the following disclaimer.
 *
 *  * Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 *  * Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 *  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 *  AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 *  IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 *  DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
 *  FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 *  DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 *  SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 *  CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 *  OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 *  OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <czmq.h>
#include <errno.h>
#include <linux/perf_event.h>
#include <linux/hw_breakpoint.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <stdbool.h>
#include <unistd.h>
#include <string.h>
#include <cmath>
#include <time.h>

static int
read_u64_sysfs(const char *path, uint64_t *out)
{
    FILE *f = fopen(path, "r");
    unsigned long long v = 0;
    if (!f)
        return -1;
    int rc = (fscanf(f, "%llu", &v) == 1) ? 0 : -1;
    fclose(f);
    if (rc == 0)
        *out = (uint64_t) v;
    return rc;
}

static uint64_t
monotonic_ns(void)
{
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

#include "target.h"
#include "hwinfo.h"
#include "events.h"
#include "payload.h"
#include "perf.h"
#include "util.h"
#include "report.h"

struct perf_config *
perf_config_create(struct hwinfo *hwinfo, zhashx_t *events_groups, struct target *target)
{
    struct perf_config *config = (struct perf_config *) malloc(sizeof(struct perf_config));
    
    if (!config)
        return NULL;

    config->hwinfo = hwinfo_dup(hwinfo);
    config->events_groups = zhashx_dup(events_groups);
    config->target = target;

    return config;
}

void
perf_config_destroy(struct perf_config *config)
{
    if (!config)
        return;

    hwinfo_destroy(config->hwinfo);
    zhashx_destroy(&config->events_groups);
    target_destroy(config->target);
    free(config);
}

static void
perf_event_fd_destroy(int **fd_ptr)
{
    if (!*fd_ptr)
        return;

    close(**fd_ptr);
    free(*fd_ptr);
    *fd_ptr = NULL;
}

static struct perf_group_cpu_context *
perf_group_cpu_context_create(size_t event_count)
{
    struct perf_group_cpu_context *ctx = (struct perf_group_cpu_context *) malloc(sizeof(struct perf_group_cpu_context));

    if (!ctx)
        return NULL;

    ctx->perf_fds = zlistx_new();
    zlistx_set_duplicator(ctx->perf_fds, (zlistx_duplicator_fn *) intptrdup);
    zlistx_set_destructor(ctx->perf_fds, (zlistx_destructor_fn *) perf_event_fd_destroy);

    ctx->sample_size = offsetof(struct perf_read_format, values) + sizeof(struct perf_counter_value) * event_count;
    ctx->baseline_sample = (struct perf_read_format *) malloc(ctx->sample_size);
    ctx->scratch_sample = (struct perf_read_format *) malloc(ctx->sample_size);

    if (!ctx->baseline_sample || !ctx->scratch_sample)
        goto error;

    memset(ctx->baseline_sample, 0, ctx->sample_size);
    memset(ctx->scratch_sample, 0, ctx->sample_size);
    ctx->is_powercap_rapl = false;
    ctx->powercap_path[0] = '\0';
    ctx->powercap_max_uj = 0;

    return ctx;

error:
    zlistx_destroy(&ctx->perf_fds);
    free(ctx->baseline_sample);
    free(ctx->scratch_sample);
    free(ctx);
    return NULL;
}

static void
perf_group_cpu_context_destroy(struct perf_group_cpu_context **ctx)
{
    if (!*ctx)
        return;

    zlistx_destroy(&(*ctx)->perf_fds);
    free((*ctx)->baseline_sample);
    free((*ctx)->scratch_sample);
    free(*ctx);
    *ctx = NULL;
}

static struct perf_group_pkg_context *
perf_group_pkg_context_create(void)
{
    struct perf_group_pkg_context *ctx = (struct perf_group_pkg_context *) malloc(sizeof(struct perf_group_pkg_context));

    if (!ctx)
        return NULL;

    ctx->cpus_ctx = zhashx_new();
    zhashx_set_destructor(ctx->cpus_ctx, (zhashx_destructor_fn *) perf_group_cpu_context_destroy);

    return ctx;
}

static void
perf_group_pkg_context_destroy(struct perf_group_pkg_context **ctx)
{
    if (!*ctx)
        return;

    zhashx_destroy(&(*ctx)->cpus_ctx);
    free(*ctx);
    *ctx = NULL;
}

static struct perf_group_context *
perf_group_context_create(struct events_group *group)
{
    struct perf_group_context *ctx = (struct perf_group_context *) malloc(sizeof(struct perf_group_context));

    if (!ctx)
        return NULL;

    ctx->config = group;
    ctx->pkgs_ctx = zhashx_new();
    zhashx_set_destructor(ctx->pkgs_ctx, (zhashx_destructor_fn *) perf_group_pkg_context_destroy);

    return ctx;
}

static void
perf_group_context_destroy(struct perf_group_context **ctx)
{
    if (!*ctx)
        return;

    zhashx_destroy(&(*ctx)->pkgs_ctx);
    free(*ctx);
    *ctx = NULL;
}

static struct perf_context *
perf_context_create(struct perf_config *config, zsock_t *pipe, const char *target_name)
{
    struct perf_context *ctx = (struct perf_context *) malloc(sizeof(struct perf_context));

    if (!ctx)
        return NULL;

    ctx->config = config;
    ctx->target_name = target_name;
    ctx->terminated = false;
    ctx->pipe = pipe;
    ctx->ticker = zsock_new_sub("inproc://ticker", "CLOCK_TICK");
    ctx->poller = zpoller_new(ctx->pipe, ctx->ticker, NULL);
    ctx->reporting = zsock_new_push("inproc://reporting");
    ctx->cgroup_fd = -1; /* by default, system wide monitoring */
    ctx->groups_ctx = zhashx_new();
    zhashx_set_destructor(ctx->groups_ctx, (zhashx_destructor_fn *) perf_group_context_destroy);

    return ctx;
}

static void
perf_context_destroy(struct perf_context *ctx)
{
    if (!ctx)
        return;

    zpoller_destroy(&ctx->poller);
    zsock_destroy(&ctx->ticker);
    zsock_destroy(&ctx->reporting);
    close(ctx->cgroup_fd);
    zhashx_destroy(&ctx->groups_ctx);
    free(ctx);
}

static int
perf_events_group_setup_cpu(struct perf_context *ctx, struct perf_group_cpu_context *cpu_ctx, struct events_group *group, unsigned long perf_flags, const char *pkg_id, const char *cpu_id)
{
    int group_fd = -1;
    int perf_fd;
    char *cpu_id_endp = NULL;
    long cpu;
    struct event_config *event = NULL;

    struct event_config *first_ev = (struct event_config *) zlistx_first(group->events);
    if (first_ev && first_ev->is_powercap_rapl) {
        char max_path[PATH_MAX] = {0};
        uint64_t max_uj = 0;
        snprintf(cpu_ctx->powercap_path, sizeof(cpu_ctx->powercap_path),
                 "/sys/class/powercap/intel-rapl:%s/energy_uj", pkg_id);
        snprintf(max_path, sizeof(max_path),
                 "/sys/class/powercap/intel-rapl:%s/max_energy_range_uj", pkg_id);
        if (read_u64_sysfs(cpu_ctx->powercap_path, &cpu_ctx->baseline_sample->values[0].value)) {
            zsys_error("perf<%s>: failed reading powercap %s", ctx->target_name, cpu_ctx->powercap_path);
            return -1;
        }
        if (read_u64_sysfs(max_path, &max_uj))
            max_uj = 262143328850ULL;
        cpu_ctx->powercap_max_uj = max_uj;
        cpu_ctx->is_powercap_rapl = true;
        uint64_t t = monotonic_ns();
        cpu_ctx->baseline_sample->nr = 1;
        cpu_ctx->baseline_sample->time_enabled = t;
        cpu_ctx->baseline_sample->time_running = t;
        return 0;
    }

    errno = 0;
    cpu = strtol(cpu_id, &cpu_id_endp, 0);
    if (*cpu_id == '\0' || *cpu_id_endp != '\0' || errno) {
        zsys_error("perf<%s>: failed convert cpu id for group=%s cpu=%s", ctx->target_name, group->name, cpu_id);
        return -1;
    }
    if (cpu > INT_MAX || cpu < INT_MIN) {
        zsys_error("perf<%s>: cpu id is out of range for group=%s cpu=%s", ctx->target_name, group->name, cpu_id);
        return -1;
    }

    for (event = (struct event_config *) zlistx_first(group->events); event; event = (struct event_config *) zlistx_next(group->events)) {
        errno = 0;
        perf_fd = perf_event_open(&event->attr, ctx->cgroup_fd, (int) cpu, group_fd, perf_flags);
        if (perf_fd < 1) {
            zsys_error("perf<%s>: failed opening perf event for group=%s cpu=%d event=%s errno=%d", ctx->target_name, group->name, (int) cpu, event->name, errno);
            return -1;
        }

        /* the first event is the group leader */
        if (group_fd == -1)
            group_fd = perf_fd;

        zlistx_add_end(cpu_ctx->perf_fds, &perf_fd);
    }

    return 0;
}

static int
perf_events_groups_initialize(struct perf_context *ctx)
{
    unsigned long perf_flags = 0;
    struct events_group *events_group = NULL;
    const char *events_group_name = NULL;
    struct perf_group_context *group_ctx = NULL;
    struct hwinfo_pkg *pkg = NULL;
    const char *pkg_id = NULL;
    struct perf_group_pkg_context *pkg_ctx = NULL;
    const char *cpu_id = NULL;
    struct perf_group_cpu_context *cpu_ctx = NULL;

    if (ctx->config->target->cgroup_path) {
        perf_flags |= PERF_FLAG_PID_CGROUP;
        errno = 0;
        ctx->cgroup_fd = open(ctx->config->target->cgroup_path, O_RDONLY); 
        if (ctx->cgroup_fd < 1) {
            zsys_error("perf<%s>: cannot open cgroup dir path=%s errno=%d", ctx->target_name, ctx->config->target->cgroup_path, errno);
            goto error;
        }
    }

    for (events_group = (struct events_group *) zhashx_first(ctx->config->events_groups); events_group; events_group = (struct events_group *) zhashx_next(ctx->config->events_groups)) {
        events_group_name = (const char *) zhashx_cursor(ctx->config->events_groups);

        /* create group context */
        group_ctx = perf_group_context_create(events_group);
        if (!group_ctx) {
            zsys_error("perf<%s>: failed to create context for group=%s", ctx->target_name, events_group_name);
            goto error;
        }

        for (pkg = (struct hwinfo_pkg *) zhashx_first(ctx->config->hwinfo->pkgs); pkg; pkg = (struct hwinfo_pkg *) zhashx_next(ctx->config->hwinfo->pkgs)) {
            pkg_id = (const char *) zhashx_cursor(ctx->config->hwinfo->pkgs);

            /* create package context */
            pkg_ctx = perf_group_pkg_context_create();
            if (!pkg_ctx) {
                zsys_error("perf<%s>: failed to create pkg context for group=%s pkg=%s", ctx->target_name, events_group_name, pkg_id);
                goto error;
            }

            for (cpu_id = (const char *) zlistx_first(pkg->cpus_id); cpu_id; cpu_id = (const char *) zlistx_next(pkg->cpus_id)) {
                /* create cpu context */
                cpu_ctx = perf_group_cpu_context_create(zlistx_size(events_group->events));
                if (!cpu_ctx) {
                    zsys_error("perf<%s>: failed to create cpu context for group=%s pkg=%s cpu=%s", ctx->target_name, events_group_name, pkg_id, cpu_id);
                    goto error;
                }

                /* open events of the group for the cpu */
                if (perf_events_group_setup_cpu(ctx, cpu_ctx, events_group, perf_flags, pkg_id, cpu_id)) {
                    zsys_error("perf<%s>: failed to setup perf for group=%s pkg=%s cpu=%s", ctx->target_name, events_group_name, pkg_id, cpu_id);
                    goto error;
                }

                /* store cpu context */
                zhashx_insert(pkg_ctx->cpus_ctx, cpu_id, cpu_ctx);

                if (events_group->type == MONITOR_ONE_CPU_PER_SOCKET)
                    break;
            }

            /* store pkg context */
            zhashx_insert(group_ctx->pkgs_ctx, pkg_id, pkg_ctx);
        }

        /* stores per-cpu events fd for group */
        zhashx_insert(ctx->groups_ctx, events_group_name, group_ctx);
    }

    return 0;

error:
    close(ctx->cgroup_fd);
    perf_group_context_destroy(&group_ctx);
    perf_group_pkg_context_destroy(&pkg_ctx);
    perf_group_cpu_context_destroy(&cpu_ctx);
    return -1;
}

static void
perf_events_groups_enable(struct perf_context *ctx)
{
    struct perf_group_context *group_ctx = NULL;
    const char *group_name = NULL;
    struct perf_group_pkg_context *pkg_ctx = NULL;
    const char *pkg_id = NULL;
    struct perf_group_cpu_context *cpu_ctx = NULL;
    const char *cpu_id = NULL;
    const int *group_leader_fd = NULL;

    for (group_ctx = (struct perf_group_context *) zhashx_first(ctx->groups_ctx); group_ctx; group_ctx = (struct perf_group_context *) zhashx_next(ctx->groups_ctx)) {
        group_name = (const char *) zhashx_cursor(ctx->groups_ctx);

        for (pkg_ctx = (struct perf_group_pkg_context *) zhashx_first(group_ctx->pkgs_ctx); pkg_ctx; pkg_ctx = (struct perf_group_pkg_context *) zhashx_next(group_ctx->pkgs_ctx)) {
            pkg_id = (const char *) zhashx_cursor(group_ctx->pkgs_ctx);

            for (cpu_ctx = (struct perf_group_cpu_context *) zhashx_first(pkg_ctx->cpus_ctx); cpu_ctx; cpu_ctx = (struct perf_group_cpu_context *) zhashx_next(pkg_ctx->cpus_ctx)) {
                cpu_id = (const char *) zhashx_cursor(pkg_ctx->cpus_ctx);
                if (cpu_ctx->is_powercap_rapl) {
                    read_u64_sysfs(cpu_ctx->powercap_path, &cpu_ctx->baseline_sample->values[0].value);
                    uint64_t t = monotonic_ns();
                    cpu_ctx->baseline_sample->time_enabled = t;
                    cpu_ctx->baseline_sample->time_running = t;
                    continue;
                }
                group_leader_fd = (int *) zlistx_first(cpu_ctx->perf_fds);
                if (!group_leader_fd) {
                    zsys_error("perf<%s>: no group leader fd for group=%s pkg=%s cpu=%s", ctx->target_name, group_name, pkg_id, cpu_id);
                    continue;
                }

                errno = 0;
                if (ioctl(*group_leader_fd, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP))
                    zsys_error("perf<%s>: cannot reset events for group=%s pkg=%s cpu=%s errno=%d", ctx->target_name, group_name, pkg_id, cpu_id, errno);

                errno = 0;
                if (ioctl(*group_leader_fd, PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP))
                    zsys_error("perf<%s>: cannot enable events for group=%s pkg=%s cpu=%s errno=%d", ctx->target_name, group_name, pkg_id, cpu_id, errno);
            }
        }
    }
}

static int
perf_events_group_read_cpu(struct perf_group_cpu_context *cpu_ctx)
{
    int *group_leader_fd = NULL;

    if (cpu_ctx->is_powercap_rapl) {
        if (read_u64_sysfs(cpu_ctx->powercap_path, &cpu_ctx->scratch_sample->values[0].value))
            return -1;
        uint64_t t = monotonic_ns();
        cpu_ctx->scratch_sample->nr = 1;
        cpu_ctx->scratch_sample->time_enabled = t;
        cpu_ctx->scratch_sample->time_running = t;
        return 0;
    }

    group_leader_fd = (int *) zlistx_first(cpu_ctx->perf_fds);
    if (!group_leader_fd)
        return -1;

    if (read(*group_leader_fd, cpu_ctx->scratch_sample, cpu_ctx->sample_size) != (ssize_t) cpu_ctx->sample_size)
        return -1;

    return 0;
}

static void
perf_group_cpu_context_advance_baseline(struct perf_group_cpu_context *cpu_ctx)
{
    struct perf_read_format *old_baseline = NULL;

    old_baseline = cpu_ctx->baseline_sample;
    cpu_ctx->baseline_sample = cpu_ctx->scratch_sample;
    cpu_ctx->scratch_sample = old_baseline;
}

static void
handle_pipe(struct perf_context *ctx)
{
    char *command = zstr_recv(ctx->pipe);
    
    if (streq(command, "$TERM")) {
        ctx->terminated = true;
        zsys_info("perf<%s>: shutting down actor", ctx->target_name);
    }
    else
        zsys_error("perf<%s>: invalid pipe command: %s", ctx->target_name, command);

    zstr_free(&command);
}

#if 0
static inline double
compute_perf_multiplexing_ratio(struct perf_read_format *report)
{
    return (!report->time_enabled) ? 1.0 : (double) report->time_running / (double) report->time_enabled;
}
#endif

static int
payload_cpu_data_insert_delta(struct payload_cpu_data *cpu_data, struct events_group *group, struct perf_group_cpu_context *cpu_ctx)
{
    const struct perf_read_format *current = cpu_ctx->baseline_sample;
    const struct perf_read_format *previous = cpu_ctx->scratch_sample;
    struct event_config *event = NULL;
    uint64_t delta_time_enabled = 0;
    uint64_t delta_time_running = 0;
    uint64_t delta_event_value = 0;
    size_t event_i = 0;

    delta_time_enabled = current->time_enabled - previous->time_enabled;
    if (zhashx_insert(cpu_data->events, "time_enabled", &delta_time_enabled))
        return -1;

    delta_time_running = current->time_running - previous->time_running;
    if (zhashx_insert(cpu_data->events, "time_running", &delta_time_running))
        return -1;

    for (event = (struct event_config *) zlistx_first(group->events), event_i = 0; event; event = (struct event_config *) zlistx_next(group->events), event_i++) {
        if (event->is_powercap_rapl) {
            uint64_t cur = current->values[event_i].value;
            uint64_t prev = previous->values[event_i].value;
            uint64_t delta_uj = (cur >= prev) ? (cur - prev) : (cur + cpu_ctx->powercap_max_uj - prev);
            /* Convert microjoules to Intel RAPL perf ticks (2^-32 J) expected by SmartWatts ldexp(v, -32). */
            delta_event_value = (uint64_t) std::llround((double) delta_uj * 4294.967296);
        } else {
            delta_event_value = current->values[event_i].value - previous->values[event_i].value;
        }
        if (zhashx_insert(cpu_data->events, event->name, &delta_event_value))
            return -1;
    }

    return 0;
}

static int
populate_payload(struct perf_context *ctx, struct payload *payload)
{
    struct perf_group_context *group_ctx = NULL;
    const char *group_name = NULL;
    struct payload_group_data *group_data = NULL;
    struct perf_group_pkg_context *pkg_ctx = NULL;
    const char *pkg_id = NULL;
    struct payload_pkg_data *pkg_data = NULL;
    struct perf_group_cpu_context *cpu_ctx = NULL;
    const char *cpu_id = NULL;
    struct payload_cpu_data *cpu_data = NULL;
    // double perf_multiplexing_ratio;

    for (group_ctx = (struct perf_group_context *) zhashx_first(ctx->groups_ctx); group_ctx; group_ctx = (struct perf_group_context *) zhashx_next(ctx->groups_ctx)) {
        group_name = (const char *) zhashx_cursor(ctx->groups_ctx);
        group_data = payload_group_data_create();
        if (!group_data) {
            zsys_error("perf<%s>: failed to allocate group data for group=%s", ctx->target_name, group_name);
            goto error;
        }

        for (pkg_ctx = (struct perf_group_pkg_context *) zhashx_first(group_ctx->pkgs_ctx); pkg_ctx; pkg_ctx = (struct perf_group_pkg_context *) zhashx_next(group_ctx->pkgs_ctx)) {
            pkg_id = (const char *) zhashx_cursor(group_ctx->pkgs_ctx);
            pkg_data = payload_pkg_data_create();
            if (!pkg_data) {
                zsys_error("perf<%s>: failed to allocate pkg data for group=%s pkg=%s", ctx->target_name, group_name, pkg_id);
                goto error;
            }

            for (cpu_ctx = (struct perf_group_cpu_context *) zhashx_first(pkg_ctx->cpus_ctx); cpu_ctx; cpu_ctx = (struct perf_group_cpu_context *) zhashx_next(pkg_ctx->cpus_ctx)) {
                cpu_id = (const char *) zhashx_cursor(pkg_ctx->cpus_ctx);
                cpu_data = payload_cpu_data_create();
                if (!cpu_data) {
                    zsys_error("perf<%s>: failed to allocate cpu data for group=%s pkg=%s cpu=%s", ctx->target_name, group_name, pkg_id, cpu_id);
                    goto error;
                }

                if (perf_events_group_read_cpu(cpu_ctx)) {
                    zsys_error("perf<%s>: cannot read perf values for group=%s pkg=%s cpu=%s", ctx->target_name, group_name, pkg_id, cpu_id);
                    goto error;
                }

                perf_group_cpu_context_advance_baseline(cpu_ctx);

#if 0
                /* warn if PMU multiplexing is happening */
                perf_multiplexing_ratio = compute_perf_multiplexing_ratio(cpu_ctx->baseline_sample);
                if (perf_multiplexing_ratio < 1.0) {
                    zsys_warning("perf<%s>: perf multiplexing for group=%s pkg=%s cpu=%s ratio=%f", ctx->target_name, group_name, pkg_id, cpu_id, perf_multiplexing_ratio);
                }
#endif

                if (payload_cpu_data_insert_delta(cpu_data, group_ctx->config, cpu_ctx)) {
                    zsys_error("perf<%s>: failed to store perf values for group=%s pkg=%s cpu=%s", ctx->target_name, group_name, pkg_id, cpu_id);
                    goto error;
                }

                if (zhashx_insert(pkg_data->cpus, cpu_id, cpu_data)) {
                    zsys_error("perf<%s>: failed to store cpu data for group=%s pkg=%s cpu=%s", ctx->target_name, group_name, pkg_id, cpu_id);
                    goto error;
                }

                cpu_data = NULL;
            }

            if (zhashx_insert(group_data->pkgs, pkg_id, pkg_data)) {
                zsys_error("perf<%s>: failed to store pkg data for group=%s pkg=%s", ctx->target_name, group_name, pkg_id);
                goto error;
            }

            pkg_data = NULL;
        }

        if (zhashx_insert(payload->groups, group_name, group_data)) {
            zsys_error("perf<%s>: failed to store group data for group=%s", ctx->target_name, group_name);
            goto error;
        }

        group_data = NULL;
    }

    return 0;

error:
    payload_cpu_data_destroy(&cpu_data);
    payload_pkg_data_destroy(&pkg_data);
    payload_group_data_destroy(&group_data);
    return -1;
}

static void
handle_ticker(struct perf_context *ctx)
{
    uint64_t timestamp;
    struct payload *payload = NULL;
    
    /* get tick timestamp */
    zsock_recv(ctx->ticker, "s8", NULL, &timestamp);

    payload = payload_create(timestamp, ctx->target_name);
    if (!payload) {
        zsys_error("perf<%s>: failed to allocate payload for timestamp=%lu", ctx->target_name, timestamp);
        return;
    }

    if (populate_payload(ctx, payload)) {
        zsys_error("perf<%s>: failed to populate payload for timestamp=%lu", ctx->target_name, timestamp);
        payload_destroy(payload);
        return;
    }

    /* send payload to reporting socket */
    zsock_send(ctx->reporting, "p", payload);
}

void
perf_monitoring_actor(zsock_t *pipe, void *args)
{
    struct perf_config *config = (struct perf_config *) args;
    char *target_name = NULL;
    struct perf_context *ctx = NULL;
    zsock_t *which = NULL;

    zsock_signal(pipe, 0);

    target_name = target_resolve_real_name(config->target);
    if (!target_name) {
        zsys_error("perf: failed to resolve name of target for cgroup '%s'", config->target->cgroup_path);
        goto cleanup;
    }

    ctx = perf_context_create((struct perf_config *) args, pipe, target_name);
    if (!ctx) {
        zsys_error("perf<%s>: cannot create perf context", target_name);
        goto cleanup;
    }

    if (perf_events_groups_initialize(ctx)) {
        zsys_error("perf<%s>: cannot initialize perf monitoring", target_name);
        goto cleanup;
    }

    perf_events_groups_enable(ctx);

    zsys_info("perf<%s>: monitoring actor started", target_name);

    while (!ctx->terminated) {
        which = (zsock_t *) zpoller_wait(ctx->poller, -1);

        if (zpoller_terminated(ctx->poller))
            break;

        if (which == ctx->pipe)
            handle_pipe(ctx);
        else if (which == ctx->ticker)
            handle_ticker(ctx);
    }

cleanup:
    free(target_name);
    perf_config_destroy(config);
    perf_context_destroy(ctx);
}

int
perf_try_global_counting_event_open(void)
{
    struct perf_event_attr pe = {};
    int fd;

    /* check support of perf_event by the kernel */
    if (access("/proc/sys/kernel/perf_event_paranoid", F_OK) == -1) {
        zsys_error("perf: kernel doesn't have perf_event support");
        return -1;
    }

    /* configure basic event that should be available on most CPUs */
    pe.type = PERF_TYPE_HARDWARE;
    pe.size = sizeof(pe);
    pe.config = PERF_COUNT_HW_INSTRUCTIONS;
    pe.disabled = 1;

    errno = 0;
    fd = perf_event_open(&pe, -1, 0, -1, 0);
    if (fd == -1) {
        zsys_error("perf: perf_event_open failed with error: %s", strerror(errno));
        if (errno == EACCES || errno == EPERM) {
            zsys_error("perf: perf_event requires the CAP_PERFMON or CAP_SYS_ADMIN capability to work");
        }
        return -1;
    }

    close(fd);
    return 0;
}
