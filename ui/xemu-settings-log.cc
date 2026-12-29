/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "xemu-settings-log.h"
#include "xemu-settings-runtime.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace {
using nlohmann::json;

constexpr size_t queue_size = 128;
constexpr size_t max_record_bytes = 1024 * 1024;
static size_t segment_bytes = 64 * 1024 * 1024;
constexpr size_t retained_segments = 4;

struct ClosedSegment {
    std::string path;
    dev_t device;
    ino_t inode;
};

struct SettingsLog {
    std::atomic<bool> enabled{ false };
    std::atomic<uint64_t> dropped{ 0 };
    uint64_t sequence = 0;
    std::string path;
    std::array<std::string, queue_size> queue;
    size_t head = 0;
    size_t count = 0;
    std::string ending;
    bool stopping = false;
    std::mutex mutex;
    std::condition_variable ready;
    std::thread thread;
    json settings;
    json runtime;
};

/* Explicit shutdown avoids C++ destructor ordering against QEMU/SDL cleanup. */
static SettingsLog *logger;

static std::string basename(const std::string &path)
{
    return path.size() >= 6 && path.substr(path.size() - 6) == ".jsonl" ?
               path.substr(0, path.size() - 6) :
               path;
}

static int create_output(const std::string &path)
{
    int flags = O_WRONLY | O_CREAT | O_EXCL | O_BINARY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int fd = qemu_open_old(path.c_str(), flags, 0600);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
            close(fd);
            errno = EINVAL;
            return -1;
        }
    }
    return fd;
}

static bool write_record(int fd, const std::string &row)
{
    size_t offset = 0;
    while (offset < row.size()) {
        ssize_t n = write(fd, row.data() + offset, row.size() - offset);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            if (!n) {
                errno = EIO;
            }
            return false;
        }
        offset += n;
    }
    while (qemu_fdatasync(fd)) {
        if (errno != EINTR) {
            return false;
        }
    }
    return true;
}

static bool sync_parent(const std::string &path)
{
#ifdef _WIN32
    return true;
#else
    g_autofree char *parent = g_path_get_dirname(path.c_str());
    int fd = qemu_open_old(parent, O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        return false;
    }
    int result;
    do {
        result = fsync(fd);
    } while (result && errno == EINTR);
    int saved_errno = errno;
    close(fd);
    errno = saved_errno;
    return !result;
#endif
}

static bool rotate_output(int &fd, const std::string &path, uint64_t &index,
                          std::deque<ClosedSegment> &closed)
{
#ifdef _WIN32
    errno = ENOTSUP;
    return false;
#else
    struct stat st;
    struct stat current;
    if (fstat(fd, &st) || lstat(path.c_str(), &current) ||
        !S_ISREG(current.st_mode) || current.st_dev != st.st_dev ||
        current.st_ino != st.st_ino) {
        errno = ESTALE;
        return false;
    }
    char suffix[32];
    snprintf(suffix, sizeof(suffix), ".%06" PRIu64 ".jsonl", ++index);
    std::string archived = basename(path) + suffix;
    if (link(path.c_str(), archived.c_str())) {
        return false;
    }
    if (lstat(path.c_str(), &current) || !S_ISREG(current.st_mode) ||
        current.st_dev != st.st_dev || current.st_ino != st.st_ino) {
        errno = ESTALE;
        return false;
    }
    if (unlink(path.c_str())) {
        return false;
    }
    close(fd);
    fd = create_output(path);
    if (fd < 0) {
        return false;
    }
    closed.push_back({ archived, st.st_dev, st.st_ino });
    if (closed.size() > retained_segments) {
        const auto &old = closed.front();
        struct stat old_st;
        if (lstat(old.path.c_str(), &old_st) || old_st.st_dev != old.device ||
            old_st.st_ino != old.inode || !S_ISREG(old_st.st_mode) ||
            unlink(old.path.c_str())) {
            errno = ESTALE;
            return false;
        }
        fprintf(stderr, "xemu-settings-log: retention removed %s\n",
                old.path.c_str());
        closed.pop_front();
    }
    return sync_parent(path);
#endif
}

static void writer_loop(SettingsLog *log, int &fd)
{
    if (!g_path_is_absolute(log->path.c_str())) {
        fprintf(stderr,
                "xemu-settings-log: capture disabled: path must be absolute\n");
        log->enabled.store(false);
        return;
    }
    fd = create_output(log->path);
    if (fd < 0) {
        fprintf(stderr, "xemu-settings-log: cannot create %s: %s\n",
                log->path.c_str(), strerror(errno));
        log->enabled.store(false);
        return;
    }
    if (!sync_parent(log->path)) {
        fprintf(stderr,
                "xemu-settings-log: capture stopped: directory sync: %s\n",
                strerror(errno));
        log->enabled.store(false);
        return;
    }
    uint64_t index = 0;
    uint64_t reported_dropped = 0;
    size_t written = 0;
    bool first = true;
    int failure = 0;
    std::deque<ClosedSegment> closed;
    for (;;) {
        std::string row;
        {
            std::unique_lock<std::mutex> lock(log->mutex);
            log->ready.wait_for(lock, std::chrono::milliseconds(100),
                                [&] { return log->count || log->stopping; });
            if (log->count) {
                row.swap(log->queue[log->head]);
                log->head = (log->head + 1) % queue_size;
                log->count--;
            } else if (log->stopping) {
                if (log->ending.empty()) {
                    break;
                }
                row.swap(log->ending);
            }
        }
        uint64_t dropped = log->dropped.load();
        if (dropped != reported_dropped) {
            fprintf(stderr, "xemu-settings-log: dropped=%" PRIu64 "\n",
                    dropped);
            reported_dropped = dropped;
        }
        if (row.empty()) {
            continue;
        }
        if (written && written + row.size() > segment_bytes) {
            if (!rotate_output(fd, log->path, index, closed)) {
                failure = errno;
                break;
            }
            written = 0;
        }
        if (!write_record(fd, row)) {
            failure = errno;
            break;
        }
        written += row.size();
        if (first) {
            first = false;
            std::string initial_path = basename(log->path) + ".initial.json";
            int initial = create_output(initial_path);
            if (initial >= 0) {
                if (!write_record(initial, row) || !sync_parent(initial_path)) {
                    fprintf(stderr,
                            "xemu-settings-log: initial snapshot failed: %s\n",
                            strerror(errno));
                }
                close(initial);
            } else {
                fprintf(stderr,
                        "xemu-settings-log: initial snapshot unavailable: %s\n",
                        strerror(errno));
            }
        }
    }
    if (failure) {
        fprintf(stderr, "xemu-settings-log: capture stopped: %s\n",
                strerror(failure));
    }
    log->enabled.store(false);
}

static void writer(SettingsLog *log)
{
    int fd = -1;
    try {
        writer_loop(log, fd);
    } catch (...) {
        log->enabled.store(false);
        fprintf(stderr,
                "xemu-settings-log: capture stopped: writer exception\n");
    }
    if (fd >= 0) {
        close(fd);
    }
}

static void enqueue(json record, bool terminal = false)
{
    auto *log = logger;
    uint64_t sequence = log->sequence++;
    try {
        record["schema_version"] = 1;
        record["timestamp_ns"] = xemu_settings_log_timestamp_ns();
        record["sequence"] = sequence;
        record["dropped"] = log->dropped.load();
        record["startup_settings_sequence"] = 0;
        std::string row =
            record.dump(-1, ' ', false, json::error_handler_t::replace);
        row += '\n';
        std::unique_lock<std::mutex> lock(log->mutex, std::defer_lock);
        if (terminal) {
            lock.lock();
        } else if (!lock.try_lock()) {
            log->dropped.fetch_add(1);
            return;
        }
        if (row.size() > max_record_bytes || !lock ||
            (!terminal && log->count == queue_size)) {
            log->dropped.fetch_add(1);
            return;
        }
        if (terminal) {
            log->ending.swap(row);
        } else {
            log->queue[(log->head + log->count) % queue_size].swap(row);
            log->count++;
        }
        log->ready.notify_one();
    } catch (...) {
        log->dropped.fetch_add(1);
    }
}
} // namespace

void xemu_settings_log_init(void)
{
    const char *path = getenv("XEMU_SETTINGS_LOG");
    if (!path || !*path || logger) {
        return;
    }
    try {
        logger = new SettingsLog;
        logger->path = path;
        logger->enabled.store(true);
        logger->settings = xemu_settings_log_capture(false, true);
        logger->runtime = xemu_settings_log_runtime(false);
        enqueue(
            { { "event", "startup" },
              { "settings", logger->settings },
              { "runtime", logger->runtime },
              { "defaults", xemu_settings_log_capture(true) },
              { "observability",
                { { "scope", "schema_config_and_reported_runtime" },
                  { "observation", "UI_pass_under_BQL" },
                  { "settings", "requested_values_not_proof_of_applied_state" },
                  { "crash_tail",
                    "last_durable_snapshot; queued_changes_may_be_lost" },
                  { "secrets", "general.user_token_redacted_with_sha256" },
                  { "retention",
                    { { "segment_bytes", segment_bytes },
                      { "closed_segments", retained_segments },
                      { "initial_snapshot",
                        "settings.initial.json" } } } } } });
        logger->thread = std::thread(writer, logger);
        atexit(xemu_settings_log_shutdown);
    } catch (...) {
        if (logger) {
            logger->enabled.store(false);
        }
    }
}

void xemu_settings_log_observe(bool initialized)
{
    if (!logger || !logger->enabled.load()) {
        return;
    }
    try {
        json settings = xemu_settings_log_capture(false);
        const json &runtime = xemu_settings_log_runtime(initialized);
        if (settings.is_null() && runtime == logger->runtime) {
            return;
        }
        if (!settings.is_null()) {
            logger->settings = std::move(settings);
        }
        logger->runtime = runtime;
        enqueue({ { "event", "change" },
                  { "settings", logger->settings },
                  { "runtime", logger->runtime } });
    } catch (...) {
        logger->dropped.fetch_add(1);
    }
}

bool xemu_settings_log_enabled(void)
{
    return logger && logger->enabled.load();
}

void xemu_settings_log_request(const char *key, const char *value)
{
    if (!logger || !logger->enabled.load()) {
        return;
    }
    try {
        logger->settings = xemu_settings_log_capture(false, true);
        logger->runtime = xemu_settings_log_runtime(true);
        enqueue({ { "event", "change" },
                  { "reason", "request_before_apply" },
                  { "request", { { "key", key }, { "value", value } } },
                  { "settings", logger->settings },
                  { "runtime", logger->runtime } });
    } catch (...) {
        logger->dropped.fetch_add(1);
    }
}

void xemu_settings_log_shutdown(void)
{
    if (!logger || !logger->thread.joinable()) {
        return;
    }
    if (logger->enabled.load()) {
        enqueue({ { "event", "log_end" },
                  { "settings", logger->settings },
                  { "runtime", logger->runtime } },
                true);
    }
    {
        std::lock_guard<std::mutex> lock(logger->mutex);
        logger->stopping = true;
    }
    logger->ready.notify_one();
    logger->thread.join();
}
