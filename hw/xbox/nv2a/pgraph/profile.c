/*
 * QEMU Geforce NV2A profiling helpers
 *
 * Copyright (c) 2020-2024 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "hw/xbox/nv2a/nv2a_int.h"

NV2AStats g_nv2a_stats;

/* Developer-only capture: never wait for the writer on an emulation thread. */
#define PROFILE_LOG_CAPACITY 8192
#define PROFILE_LOG_BATCH 64
#define PROFILE_LOG_STOPPED (1U << 31)
#define PROFILE_LOG_MAX_SEGMENTS 1024
#define PROFILE_LOG_FLUSH_NS 50000000

typedef struct ProfileLogSegment {
    uint64_t number;
    uint64_t first_sequence;
    uint64_t last_sequence;
    dev_t device;
    ino_t inode;
} ProfileLogSegment;

typedef enum ProfileLogEvent {
    PROFILE_LOG_START,
    PROFILE_LOG_GUEST_FLIP,
    PROFILE_LOG_GUEST_FRAME_END,
    PROFILE_LOG_PRESENT_BEGIN,
    PROFILE_LOG_PRESENT_END,
    PROFILE_LOG_END,
} ProfileLogEvent;

typedef struct ProfileLogSample {
    int64_t timestamp_ns;
    uint64_t sequence;
    uint64_t dropped;
    ProfileLogEvent event;
    int renderer;
    int counters[NV2A_PROF__COUNT];
} ProfileLogSample;

static struct {
    unsigned int producers;
    bool started;
    bool stopping;
    int renderer;
    unsigned long dropped;
    uint64_t sequence;
    QemuSpin lock;
    QemuSemaphore wakeup;
    QemuThread writer;
    FILE *file;
    ProfileLogSample *samples;
    unsigned int head;
    unsigned int count;
    char *path;
    ProfileLogSegment *segments;
    unsigned int rotate_files;
    uint64_t rotate_bytes;
    uint64_t file_bytes;
    uint64_t segment_number;
    uint64_t first_sequence;
    uint64_t last_sequence;
    uint64_t discarded_rows;
    bool file_has_samples;
    int64_t sync_ns;
    int64_t last_flush_ns;
    int64_t last_sync_ns;
} profile_log = { .producers = PROFILE_LOG_STOPPED, .renderer = -1 };

static bool profile_log_env_uint(const char *name, uint64_t *value)
{
    const char *text = getenv(name);
    char *end;

    *value = 0;
    if (!text || !*text) {
        return true;
    }
    errno = 0;
    if (*text < '0' || *text > '9') {
        return false;
    }
    *value = g_ascii_strtoull(text, &end, 10);
    return errno == 0 && *end == '\0';
}

static bool profile_log_write_header(void)
{
    FILE *file = profile_log.file;
    int length = fprintf(file, "timestamp_ns,event,renderer,sequence,dropped");

    if (length < 0) {
        return false;
    }
    profile_log.file_bytes = length;
    for (unsigned int i = 0; i < NV2A_PROF__COUNT; i++) {
        length = fprintf(file, ",%s", nv2a_profile_get_counter_name(i));
        if (length < 0) {
            return false;
        }
        profile_log.file_bytes += length;
    }
    profile_log.file_bytes++;
    return fputc('\n', file) != EOF && fflush(file) == 0;
}

static bool profile_log_flush(bool sync)
{
    if (fflush(profile_log.file) != 0) {
        return false;
    }
    return !sync || qemu_fdatasync(fileno(profile_log.file)) == 0;
}

#ifndef _WIN32
static char *profile_log_segment_path(uint64_t number)
{
    size_t length = strlen(profile_log.path);
    bool csv = g_str_has_suffix(profile_log.path, ".csv");

    return g_strdup_printf("%.*s.%06" PRIu64 ".csv",
                           (int)(csv ? length - 4 : length), profile_log.path,
                           number);
}

static bool profile_log_unlink_owned(const char *path, dev_t device, ino_t inode)
{
    struct stat statbuf;

    if (lstat(path, &statbuf) != 0) {
        return false;
    }
    if (!S_ISREG(statbuf.st_mode) || statbuf.st_dev != device ||
        statbuf.st_ino != inode) {
        errno = EEXIST;
        return false;
    }
    return unlink(path) == 0;
}

static bool profile_log_rotate(void)
{
    struct stat statbuf, path_stat;
    uint64_t number = profile_log.segment_number + 1;
    ProfileLogSegment *slot =
        &profile_log.segments[(number - 1) % profile_log.rotate_files];
    g_autofree char *next = profile_log_segment_path(number);

    if (!profile_log_flush(profile_log.sync_ns != 0) ||
        fstat(fileno(profile_log.file), &statbuf) != 0 ||
        lstat(profile_log.path, &path_stat) != 0) {
        return false;
    }
    if (!S_ISREG(path_stat.st_mode) || path_stat.st_dev != statbuf.st_dev ||
        path_stat.st_ino != statbuf.st_ino) {
        errno = EEXIST;
        return false;
    }
    if (slot->number) {
        g_autofree char *old = profile_log_segment_path(slot->number);
        if (!profile_log_unlink_owned(old, slot->device, slot->inode)) {
            return false;
        }
        profile_log.discarded_rows +=
            slot->last_sequence - slot->first_sequence + 1;
        error_report("XEMU_PERF_LOG: retention discarded '%s' sequences=%"
                     PRIu64 "..%" PRIu64 " discarded_rows=%" PRIu64,
                     old, slot->first_sequence, slot->last_sequence,
                     profile_log.discarded_rows);
    }
    /* link() fails if any destination already exists, including a symlink. */
    if (link(profile_log.path, next) != 0) {
        return false;
    }
    *slot = (ProfileLogSegment){
        .number = number,
        .first_sequence = profile_log.first_sequence,
        .last_sequence = profile_log.last_sequence,
        .device = statbuf.st_dev,
        .inode = statbuf.st_ino,
    };
    profile_log.segment_number = number;
    if (!profile_log_unlink_owned(profile_log.path, statbuf.st_dev,
                                  statbuf.st_ino)) {
        return false;
    }
    int fd = qemu_open_old(profile_log.path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        return false;
    }
    FILE *file = fdopen(fd, "w");
    if (!file) {
        qemu_close(fd);
        return false;
    }
    if (fclose(profile_log.file) != 0) {
        int saved_errno = errno;
        profile_log.file = file;
        errno = saved_errno;
        return false;
    }
    profile_log.file = file;
    setvbuf(file, NULL, _IOFBF, 64 * 1024);
    profile_log.file_has_samples = false;
    return profile_log_write_header();
}
#endif

static const char *profile_log_renderer_name(int renderer)
{
    switch (renderer) {
    case CONFIG_DISPLAY_RENDERER_NULL:
        return "NULL";
    case CONFIG_DISPLAY_RENDERER_OPENGL:
        return "OPENGL";
    case CONFIG_DISPLAY_RENDERER_VULKAN:
        return "VULKAN";
    default:
        return "UNKNOWN";
    }
}

/* Caller holds the queue lock. Only the PFIFO thread supplies counters. */
static void profile_log_fill_sample(ProfileLogSample *sample,
                                    ProfileLogEvent event, const int *counters)
{
    sample->timestamp_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    sample->sequence = profile_log.sequence++;
    sample->dropped = qatomic_read(&profile_log.dropped);
    sample->event = event;
    sample->renderer = qatomic_read(&profile_log.renderer);
    if (counters) {
        memcpy(sample->counters, counters, sizeof(sample->counters));
    }
}

static void profile_log_record(ProfileLogEvent event, const int *counters)
{
    if (qatomic_read(&profile_log.producers) & PROFILE_LOG_STOPPED) {
        return;
    }
    /* Atomic admission with the stop flag closes the shutdown race. */
    if (qatomic_fetch_inc(&profile_log.producers) & PROFILE_LOG_STOPPED) {
        qatomic_dec(&profile_log.producers);
        return;
    }
    if (qemu_spin_trylock(&profile_log.lock)) {
        qatomic_inc(&profile_log.dropped);
        goto done;
    }
    if (profile_log.count < PROFILE_LOG_CAPACITY) {
        unsigned int index =
            (profile_log.head + profile_log.count) % PROFILE_LOG_CAPACITY;
        profile_log_fill_sample(&profile_log.samples[index], event, counters);
        profile_log.count++;
    } else {
        qatomic_inc(&profile_log.dropped);
    }
    qemu_spin_unlock(&profile_log.lock);
done:
    qatomic_dec(&profile_log.producers);
}

static bool profile_log_write_sample(const ProfileLogSample *sample)
{
    static const char *const names[] = {
        "log_start",     "guest_flip",  "guest_frame_end",
        "present_begin", "present_end", "log_end",
    };
    if (profile_log.rotate_bytes && profile_log.file_has_samples &&
        profile_log.file_bytes >= profile_log.rotate_bytes) {
#ifndef _WIN32
        if (!profile_log_rotate()) {
            return false;
        }
#endif
    }
    FILE *file = profile_log.file;

    int length = fprintf(file, "%" PRId64 ",%s,%s,%" PRIu64 ",%" PRIu64,
            sample->timestamp_ns, names[sample->event],
            profile_log_renderer_name(sample->renderer), sample->sequence,
            sample->dropped);
    if (length < 0) {
        return false;
    }
    profile_log.file_bytes += length;
    for (unsigned int i = 0; i < NV2A_PROF__COUNT; i++) {
        if (sample->event == PROFILE_LOG_GUEST_FRAME_END) {
            length = fprintf(file, ",%d", sample->counters[i]);
            if (length < 0) {
                return false;
            }
            profile_log.file_bytes += length;
        } else {
            fputc(',', file);
            profile_log.file_bytes++;
        }
    }
    fputc('\n', file);
    profile_log.file_bytes++;
    if (!profile_log.file_has_samples) {
        profile_log.first_sequence = sample->sequence;
        profile_log.file_has_samples = true;
    }
    profile_log.last_sequence = sample->sequence;
    return !ferror(file);
}

static void *profile_log_writer(void *opaque)
{
    ProfileLogSample batch[PROFILE_LOG_BATCH];

    for (;;) {
        qemu_spin_lock(&profile_log.lock);
        unsigned int count = MIN(profile_log.count, PROFILE_LOG_BATCH);
        for (unsigned int i = 0; i < count; i++) {
            batch[i] = profile_log.samples[profile_log.head];
            profile_log.head = (profile_log.head + 1) % PROFILE_LOG_CAPACITY;
        }
        profile_log.count -= count;
        bool finished = profile_log.stopping && profile_log.count == 0;
        qemu_spin_unlock(&profile_log.lock);

        for (unsigned int i = 0; i < count; i++) {
            if (!profile_log_write_sample(&batch[i])) {
                goto write_error;
            }
        }
        if (finished) {
            ProfileLogSample end;
            qemu_spin_lock(&profile_log.lock);
            profile_log_fill_sample(&end, PROFILE_LOG_END, NULL);
            qemu_spin_unlock(&profile_log.lock);
            if (!profile_log_write_sample(&end)) {
                goto write_error;
            }
            break;
        }
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        bool sync = profile_log.sync_ns &&
                    now - profile_log.last_sync_ns >= profile_log.sync_ns;
        if (sync || count == 0 ||
            (profile_log.sync_ns &&
             now - profile_log.last_flush_ns >= PROFILE_LOG_FLUSH_NS)) {
            if (!profile_log_flush(sync)) {
                goto write_error;
            }
            profile_log.last_flush_ns = now;
            if (sync) {
                profile_log.last_sync_ns = now;
            }
        }
        if (count == 0) {
            qemu_sem_timedwait(&profile_log.wakeup, 50);
        }
    }
    if (!profile_log_flush(profile_log.sync_ns != 0)) {
        goto write_error;
    }
    return NULL;

write_error:
    qatomic_or(&profile_log.producers, PROFILE_LOG_STOPPED);
    error_report("XEMU_PERF_LOG: write failed; capture disabled: %s",
                 strerror(errno));
    return NULL;
}

void nv2a_profile_log_init(void)
{
    const char *path = getenv("XEMU_PERF_LOG");
    uint64_t rotate_files, sync_seconds;
    if (!path || !*path || profile_log.started) {
        return;
    }
    if (!g_path_is_absolute(path)) {
        error_report("XEMU_PERF_LOG: capture path must be absolute");
        return;
    }
#ifndef _WIN32
    if (!use_rt_clock) {
        error_report("XEMU_PERF_LOG: a monotonic host clock is required");
        return;
    }
#endif
    if (!profile_log_env_uint("XEMU_PERF_LOG_ROTATE_BYTES",
                               &profile_log.rotate_bytes) ||
        !profile_log_env_uint("XEMU_PERF_LOG_ROTATE_FILES", &rotate_files) ||
        !profile_log_env_uint("XEMU_PERF_LOG_SYNC_SECONDS", &sync_seconds) ||
        rotate_files > PROFILE_LOG_MAX_SEGMENTS ||
        (!!profile_log.rotate_bytes != !!rotate_files) ||
        sync_seconds > INT64_MAX / 1000000000) {
        error_report("XEMU_PERF_LOG: invalid rotation or sync configuration");
        return;
    }
#ifdef _WIN32
    if (rotate_files) {
        error_report("XEMU_PERF_LOG: rotation requires POSIX hard links");
        return;
    }
#endif
    profile_log.rotate_files = rotate_files;
    profile_log.sync_ns = sync_seconds * 1000000000;
    if (rotate_files) {
        profile_log.segments = g_try_new0(ProfileLogSegment, rotate_files);
        if (!profile_log.segments) {
            error_report("XEMU_PERF_LOG: cannot allocate rotation metadata");
            return;
        }
    }
    int fd = qemu_open_old(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        error_report("XEMU_PERF_LOG: cannot create '%s': %s", path,
                     strerror(errno));
        g_clear_pointer(&profile_log.segments, g_free);
        return;
    }
    profile_log.file = fdopen(fd, "w");
    if (!profile_log.file) {
        error_report("XEMU_PERF_LOG: cannot open capture stream: %s",
                     strerror(errno));
        qemu_close(fd);
        g_clear_pointer(&profile_log.segments, g_free);
        return;
    }
    profile_log.samples = g_try_new0(ProfileLogSample, PROFILE_LOG_CAPACITY);
    if (!profile_log.samples) {
        error_report("XEMU_PERF_LOG: cannot allocate capture buffer");
        fclose(profile_log.file);
        profile_log.file = NULL;
        g_clear_pointer(&profile_log.segments, g_free);
        return;
    }
    setvbuf(profile_log.file, NULL, _IOFBF, 64 * 1024);
    if (!profile_log_write_header()) {
        error_report("XEMU_PERF_LOG: cannot write capture header: %s",
                     strerror(errno));
        g_clear_pointer(&profile_log.samples, g_free);
        fclose(profile_log.file);
        profile_log.file = NULL;
        g_clear_pointer(&profile_log.segments, g_free);
        return;
    }
    profile_log.path = g_strdup(path);
    profile_log.last_flush_ns = profile_log.last_sync_ns =
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    qemu_spin_init(&profile_log.lock);
    qemu_sem_init(&profile_log.wakeup, 0);
    profile_log.started = true;
    qemu_spin_lock(&profile_log.lock);
    profile_log_fill_sample(&profile_log.samples[0], PROFILE_LOG_START, NULL);
    profile_log.count = 1;
    qemu_spin_unlock(&profile_log.lock);
    qatomic_store_release(&profile_log.producers, 0);
    qemu_thread_create(&profile_log.writer, "xemu-perf-log", profile_log_writer,
                       NULL, QEMU_THREAD_JOINABLE);
}

void nv2a_profile_log_shutdown(void)
{
    if (!profile_log.started || !profile_log.file) {
        return;
    }
    qatomic_or(&profile_log.producers, PROFILE_LOG_STOPPED);
    while (qatomic_read(&profile_log.producers) & ~PROFILE_LOG_STOPPED) {
        g_usleep(1000);
    }
    qemu_spin_lock(&profile_log.lock);
    profile_log.stopping = true;
    qemu_spin_unlock(&profile_log.lock);
    qemu_sem_post(&profile_log.wakeup);
    qemu_thread_join(&profile_log.writer);
    if (fclose(profile_log.file) != 0) {
        error_report("XEMU_PERF_LOG: closing capture failed: %s",
                     strerror(errno));
    }
    profile_log.file = NULL;
    g_clear_pointer(&profile_log.samples, g_free);
    g_clear_pointer(&profile_log.segments, g_free);
    g_clear_pointer(&profile_log.path, g_free);
    qemu_sem_destroy(&profile_log.wakeup);
    qemu_spin_destroy(&profile_log.lock);
}

void nv2a_profile_set_renderer(unsigned int renderer)
{
    qatomic_set(&profile_log.renderer, renderer);
}

void nv2a_profile_guest_flip(void)
{
    profile_log_record(PROFILE_LOG_GUEST_FLIP, NULL);
}

void nv2a_profile_present(bool begin)
{
    profile_log_record(
        begin ? PROFILE_LOG_PRESENT_BEGIN : PROFILE_LOG_PRESENT_END, NULL);
}

void nv2a_profile_increment(void)
{
    int64_t now = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    const int64_t fps_update_interval = 250000;
    g_nv2a_stats.last_flip_time = now;

    static int64_t frame_count = 0;
    frame_count++;

    static int64_t ts = 0;
    int64_t delta = now - ts;
    if (delta >= fps_update_interval) {
        g_nv2a_stats.increment_fps = frame_count * 1000000 / delta;
        ts = now;
        frame_count = 0;
    }
}

void nv2a_profile_flip_stall(void)
{
    int64_t now = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    int64_t render_time = (now-g_nv2a_stats.last_flip_time)/1000;

    g_nv2a_stats.frame_working.mspf = render_time;
    g_nv2a_stats.frame_history[g_nv2a_stats.frame_ptr] =
        g_nv2a_stats.frame_working;
    g_nv2a_stats.frame_ptr =
        (g_nv2a_stats.frame_ptr + 1) % NV2A_PROF_NUM_FRAMES;
    g_nv2a_stats.frame_count++;
    profile_log_record(PROFILE_LOG_GUEST_FRAME_END,
                       g_nv2a_stats.frame_working.counters);
    memset(&g_nv2a_stats.frame_working, 0, sizeof(g_nv2a_stats.frame_working));
}

const char *nv2a_profile_get_counter_name(unsigned int cnt)
{
    const char *default_names[NV2A_PROF__COUNT] = {
        #define _X(x) stringify(x),
        NV2A_PROF_COUNTERS_XMAC
        #undef _X
    };

    assert(cnt < NV2A_PROF__COUNT);
    return default_names[cnt] + 10; /* 'NV2A_PROF_' */
}

int nv2a_profile_get_counter_value(unsigned int cnt)
{
    assert(cnt < NV2A_PROF__COUNT);
    unsigned int idx = (g_nv2a_stats.frame_ptr + NV2A_PROF_NUM_FRAMES - 1) %
                       NV2A_PROF_NUM_FRAMES;
    return g_nv2a_stats.frame_history[idx].counters[cnt];
}
