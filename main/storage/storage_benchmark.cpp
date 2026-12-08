#include "storage_benchmark.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <fcntl.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_flash.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "internal_storage.h"
#include "sd_storage.h"
#include "op_guard.h"
#include "flash_io_profile.h"
#include "nor_erase_batch.h"

namespace {
using Buffer = std::unique_ptr<char, decltype(&std::free)>;

struct Guard {
    bool held = op_guard_try_acquire(OP_GUARD_OTA, nullptr);
    ~Guard() { if (held) op_guard_release(OP_GUARD_OTA); }
};

struct StorageLock {
    bool held = internal_storage_lock(pdMS_TO_TICKS(1000));
    ~StorageLock() { if (held) internal_storage_unlock(); }
};

// O_EXCL and RAII ensure we only remove the file created by this request.
struct TestFile {
    char path[96] = {};
    int fd = -1;
    bool created = false;
    ~TestFile() {
        if (fd >= 0) close(fd);
        if (created) unlink(path);
    }
};

struct FlashProfile {
    FlashProfile() { flash_io_profile_begin(); }
    ~FlashProfile() { flash_io_profile_end(); }
};

esp_err_t fail(httpd_req_t *req, const char *message)
{
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, message);
    return ESP_FAIL;
}

bool number(const char *query, const char *key, size_t &value)
{
    char text[24];
    if (httpd_query_key_value(query, key, text, sizeof(text)) != ESP_OK ||
        text[0] < '0' || text[0] > '9') return false;
    char *end;
    errno = 0;
    const unsigned long parsed = std::strtoul(text, &end, 10);
    if (errno || *end) return false;
    value = parsed;
    return true;
}

esp_err_t local_test(httpd_req_t *req, const char *volume, size_t bytes, size_t chunk,
                     char *buffer, bool bulk)
{
    StorageLock lock;
    if (!lock.held) return fail(req, "Storage busy");
    const bool sd = std::strcmp(volume, "sd") == 0;
    NorEraseBatchScope batching(!sd && bulk);
    const char *root = sd ? sd_storage_root() : INTERNAL_STORAGE_ROOT;
    uint32_t flash_id = 0;
    if (!sd && esp_flash_read_id(nullptr, &flash_id) != ESP_OK) return fail(req, "Flash identification failed");
    const esp_err_t mounted = sd ? sd_storage_mount() : internal_storage_mount();
    if (mounted != ESP_OK) return fail(req, "Mount failed; no format attempted");
    uint64_t free_bytes;
    if (esp_vfs_fat_info(root, nullptr, &free_bytes) != ESP_OK || free_bytes < bytes + 128 * 1024)
        return fail(req, "Not enough free space (128 KiB reserve required)");

    Buffer expected(static_cast<char *>(heap_caps_malloc(chunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)), &std::free);
    if (!expected) return fail(req, "Out of memory");
    uint32_t random = esp_random();
    for (size_t i = 0; i < chunk; ++i) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        expected.get()[i] = static_cast<char>(random);
    }
    TestFile file;
    std::snprintf(file.path, sizeof(file.path), "%s/.bench-%08lx.tmp", root, (unsigned long)esp_random());
    FlashProfile profiling;
    const int64_t write_start = esp_timer_get_time();
    file.fd = open(file.path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (file.fd < 0) return fail(req, "Create failed");
    file.created = true;
    int64_t write_io = 0;
    for (size_t offset = 0; offset < bytes; offset += chunk) {
        const uint32_t marker = offset;
        std::memcpy(expected.get(), &marker, sizeof(marker));
        const int64_t start = esp_timer_get_time();
        const auto actual = write(file.fd, expected.get(), chunk);
        write_io += esp_timer_get_time() - start;
        if (actual != static_cast<ssize_t>(chunk)) return fail(req, "Write failed");
    }
    const int64_t sync_start = esp_timer_get_time();
    if (fsync(file.fd) != 0) return fail(req, "Sync failed");
    const int64_t sync_us = esp_timer_get_time() - sync_start;
    const int closed = close(file.fd);
    file.fd = -1;
    if (closed != 0) return fail(req, "Close failed");
    const int64_t write_total = esp_timer_get_time() - write_start;
    const flash_io_profile_t profile = flash_io_profile_end();

    const int64_t read_start = esp_timer_get_time();
    file.fd = open(file.path, O_RDONLY);
    if (file.fd < 0) return fail(req, "Reopen failed");
    int64_t read_io = 0;
    for (size_t offset = 0; offset < bytes; offset += chunk) {
        const int64_t start = esp_timer_get_time();
        const auto actual = read(file.fd, buffer, chunk);
        read_io += esp_timer_get_time() - start;
        const uint32_t marker = offset;
        std::memcpy(expected.get(), &marker, sizeof(marker));
        if (actual != static_cast<ssize_t>(chunk) || std::memcmp(buffer, expected.get(), chunk) != 0)
            return fail(req, "Readback verification failed");
    }
    char extra;
    if (read(file.fd, &extra, 1) != 0) return fail(req, "File length mismatch");
    const int read_closed = close(file.fd);
    file.fd = -1;
    if (read_closed != 0) return fail(req, "Read close failed");
    const int64_t read_total = esp_timer_get_time() - read_start;
    if (unlink(file.path) != 0) return fail(req, "Temporary file cleanup failed");
    file.created = false;
    char json[1024];
    std::snprintf(json, sizeof(json),
        "{\"mode\":\"local\",\"volume\":\"%s\",\"bytes\":%u,\"chunk\":%u,"
        "\"write_io_us\":%.0f,\"sync_us\":%.0f,\"write_total_us\":%.0f,"
        "\"read_io_us\":%.0f,\"read_verify_total_us\":%.0f,\"verified\":true,\"cleaned\":true,"
        "\"wl_erase_us\":%.0f,\"wl_write_us\":%.0f,\"wl_erase_calls\":%u,\"wl_write_calls\":%u,"
        "\"wl_erase_bytes\":%u,\"wl_write_bytes\":%u,\"flash_jedec_id\":%u,\"bulk\":%s,"
        "\"physical_erase_calls\":%u,\"physical_erase_max_bytes\":%u,\"block64k_eligible\":%u,\"sector4k_eligible\":%u}",
        volume, (unsigned)bytes, (unsigned)chunk, (double)write_io, (double)sync_us,
        (double)write_total, (double)read_io, (double)read_total,
        (double)profile.erase_us, (double)profile.write_us, (unsigned)profile.erase_calls,
        (unsigned)profile.write_calls, (unsigned)profile.erase_bytes, (unsigned)profile.write_bytes, (unsigned)flash_id,
        bulk ? "true" : "false", (unsigned)profile.physical_erase_calls, (unsigned)profile.physical_erase_max_bytes,
        (unsigned)profile.block64k_eligible, (unsigned)profile.sector4k_eligible);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}
} // namespace

extern "C" esp_err_t storage_benchmark_http(httpd_req_t *req)
{
    char source[2], query[160], mode[16], volume[16];
    size_t bytes = 0, chunk = 0;
    if (httpd_req_get_hdr_value_str(req, "X-Storage-Request", source, sizeof(source)) != ESP_OK ||
        std::strcmp(source, "1") != 0 ||
        httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "mode", mode, sizeof(mode)) != ESP_OK ||
        !number(query, "bytes", bytes) || !number(query, "chunk", chunk) ||
        bytes < 65536 || bytes > 8 * 1024 * 1024 || chunk < 512 || chunk > 512 * 1024 ||
        chunk % 512 || bytes % chunk)
        return fail(req, "Invalid benchmark parameters");
    const bool local = std::strcmp(mode, "local") == 0;
    const bool rx = std::strcmp(mode, "rx") == 0;
    const bool tx = std::strcmp(mode, "tx") == 0;
    if ((!local && !rx && !tx) || req->content_len != (rx ? bytes : 0))
        return fail(req, "Invalid mode or content length");
    if (local && (httpd_query_key_value(query, "v", volume, sizeof(volume)) != ESP_OK ||
                  (std::strcmp(volume, "sd") != 0 && std::strcmp(volume, "internal") != 0)))
        return fail(req, "Invalid volume");

    Guard guard;
    if (!guard.held) return fail(req, "Stop recording/playback/programming before benchmarking");
    Buffer buffer(static_cast<char *>(heap_caps_malloc(chunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)), &std::free);
    if (!buffer) return fail(req, "Out of memory");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char bulk_text[4] = {};
    const bool bulk = httpd_query_key_value(query, "bulk", bulk_text, sizeof(bulk_text)) == ESP_OK &&
                      std::strcmp(bulk_text, "1") == 0;
    if (local) return local_test(req, volume, bytes, chunk, buffer.get(), bulk);

    std::memset(buffer.get(), 0x5a, chunk);
    const int64_t start = esp_timer_get_time();
    const uint32_t dma_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    const size_t dma_before = heap_caps_get_free_size(dma_caps);
    size_t dma_min = dma_before;
    size_t calls = 0;
    if (rx) {
        for (size_t remaining = bytes; remaining;) {
            const int actual = httpd_req_recv(req, buffer.get(), std::min(chunk, remaining));
            if (actual <= 0) return fail(req, "Network receive failed");
            remaining -= actual;
            ++calls;
            dma_min = std::min(dma_min, heap_caps_get_free_size(dma_caps));
        }
        char json[384];
        std::snprintf(json, sizeof(json),
            "{\"mode\":\"rx\",\"bytes\":%u,\"elapsed_us\":%.0f,\"recv_calls\":%u,"
            "\"dma_free_before\":%u,\"dma_min_free_sampled\":%u,\"dma_free_after\":%u,\"dma_largest_after\":%u}",
            (unsigned)bytes, (double)(esp_timer_get_time() - start), (unsigned)calls,
            (unsigned)dma_before, (unsigned)dma_min, (unsigned)heap_caps_get_free_size(dma_caps),
            (unsigned)heap_caps_get_largest_free_block(dma_caps));
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, json);
    }
    httpd_resp_set_type(req, "application/octet-stream");
    for (size_t remaining = bytes; remaining; remaining -= chunk) {
        if (httpd_resp_send_chunk(req, buffer.get(), chunk) != ESP_OK) return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}
